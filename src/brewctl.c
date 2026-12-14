/*
 * brewctl - 100 Hz real-time brew controller.
 *
 *  - periodic timer delivers a pulse at SCHED_FIFO priority 40
 *  - reads sensors / writes actuators through devctl on /dev/brew/kettle
 *  - runs the PID + pour-profile state machine from libbrew
 *  - sends a heartbeat pulse to brewsafety every tick
 *  - serves STATUS / START / STOP / FEEDBACK messages (name "brewctl");
 *    QNX priority inheritance runs each request at the client's priority,
 *    so a busy dashboard can never delay a control tick
 *  - checkpoints its state in POSIX shared memory every tick, so when the
 *    supervisor restarts it after a crash the brew resumes mid-pour
 *  - measures its own wake-up latency (timer expiry -> running)
 *
 * Copyright (c) 2026 FRONTIERA SpA. Licensed under the Apache License 2.0.
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/dispatch.h>
#include <devctl.h>

#include "brewipc.h"

#define TICK_NS     10000000LL   /* 10 ms */
#define CTL_PRIO    40
#define CKPT_NAME   "/brewcore_ckpt"
#define CKPT_MAGIC  0x42524557u  /* "BREW" */

typedef struct {
    uint32_t       magic;
    uint32_t       restarts;
    int64_t        stamp_ns;
    brew_profile_t profile;
    brew_coach_t   coach;
    int32_t        have_result;
    brew_result_t  result;
    brew_recipe_t  last_recipe;
} ckpt_t;

typedef union {
    struct _pulse        pulse;
    uint16_t             type;
    brew_msg_hdr_t       hdr;
    brew_msg_start_t     start;
    brew_msg_feedback_t  feedback;
    brew_msg_u32_t       u32;
} ctl_msg_t;

static int             hw_fd = -1;
static int             safety_coid = -1;
static ckpt_t         *ck;
static brew_hw_state_t hw;
static brew_rt_stats_t rt;
static double          lat_sum_us;
static int64_t         tick_ns = TICK_NS;  /* TICK_NS rounded to the timer resolution */

static int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void open_hw(void)
{
    while ((hw_fd = open(BREW_DEV_KETTLE, O_RDWR)) == -1) {
        fprintf(stderr, "brewctl: waiting for %s\n", BREW_DEV_KETTLE);
        sleep(1);
    }
}

static void connect_safety(void)
{
    if (safety_coid != -1) return;
    safety_coid = name_open(BREW_SAFETY_NAME, 0);
    if (safety_coid == -1) return;
    brew_msg_u32_t reg = { { BREW_MSG_SAFETY_REGISTER, 0, 0 }, (uint32_t)getpid() };
    if (MsgSend(safety_coid, &reg, sizeof(reg), NULL, 0) == -1) {
        name_close(safety_coid);
        safety_coid = -1;
    }
}

static void map_checkpoint(void)
{
    int fd = shm_open(CKPT_NAME, O_RDWR | O_CREAT, 0600);
    if (fd == -1 || ftruncate(fd, sizeof(ckpt_t)) == -1) { perror("brewctl: shm"); exit(1); }
    ck = mmap(NULL, sizeof(ckpt_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (ck == MAP_FAILED) { perror("brewctl: mmap"); exit(1); }

    int active = ck->magic == CKPT_MAGIC &&
                 ck->profile.state != BS_IDLE && ck->profile.state != BS_DONE &&
                 ck->profile.state != BS_FAULT;
    int fresh = ck->magic == CKPT_MAGIC && (now_ns() - ck->stamp_ns) < 5LL * 1000000000LL;

    if (ck->magic != CKPT_MAGIC) {
        memset(ck, 0, sizeof(*ck));
        ck->magic = CKPT_MAGIC;
        brew_recipe_default(&ck->last_recipe);
        brew_profile_init(&ck->profile, &ck->last_recipe);
        brew_coach_init(&ck->coach);
    } else if (active && fresh) {
        ck->restarts++;
        /* derivative/filters restart cleanly; integrators keep their state */
        ck->profile.last_scale = -1;
        ck->profile.last_cup = -1;
        ck->profile.temp_pid.primed = 0;
        printf("brewctl: resumed brew from checkpoint (state %s, pour %d, restart #%u)\n",
               brew_state_name(ck->profile.state), ck->profile.pour_idx, ck->restarts);
    } else if (active) {
        printf("brewctl: stale checkpoint, brew aborted for safety\n");
        brew_profile_abort(&ck->profile);
    }
}

static void hw_set(double heater, double pump)
{
    brew_hw_out_t o = { heater, pump };
    devctl(hw_fd, DCMD_BREW_SET, &o, sizeof(o), NULL);
}

static void control_tick(int64_t expected_ns)
{
    int64_t woke = now_ns();
    double lat_us = (woke - expected_ns) / 1000.0;
    if (lat_us < 0) lat_us = 0;
    rt.ticks++;
    rt.last_us = lat_us;
    if (lat_us > rt.max_us) rt.max_us = lat_us;
    if (lat_us > 1000.0) rt.overruns++;
    lat_sum_us += lat_us;
    rt.avg_us = lat_sum_us / rt.ticks;

    if (devctl(hw_fd, DCMD_BREW_GET, &hw, sizeof(hw), NULL) != EOK) return;

    brew_profile_t *b = &ck->profile;
    brew_state_t before = b->state;

    if (hw.estop && b->state != BS_IDLE && b->state != BS_DONE && b->state != BS_FAULT)
        brew_profile_fault(b);

    brew_profile_step(b, hw.temp_c, hw.scale_g, hw.cup_g, tick_ns / 1e9);
    hw_set(b->heater_cmd, b->pump_cmd);

    if (before != BS_DONE && b->state == BS_DONE) {
        ck->result.ey_pct    = hw.sim_ey_pct;
        ck->result.tds_pct   = hw.sim_tds_pct;
        ck->result.time_s    = b->brew_t;
        ck->result.predicted = brew_predict_taste(hw.sim_ey_pct, hw.sim_tds_pct);
        ck->have_result = 1;
        printf("brewctl: cup done EY %.1f%% TDS %.2f%% in %.0f s -> %s\n", ck->result.ey_pct,
               ck->result.tds_pct, ck->result.time_s, brew_taste_name(ck->result.predicted));
    }

    connect_safety();
    if (safety_coid != -1 &&
        MsgSendPulse(safety_coid, -1, BREW_PULSE_HEARTBEAT, b->state) == -1) {
        name_close(safety_coid);
        safety_coid = -1;
    }

    ck->stamp_ns = now_ns();
    double exec_us = (ck->stamp_ns - woke) / 1000.0;
    if (exec_us > rt.exec_max_us) rt.exec_max_us = exec_us;
}

static void fill_status(brew_status_t *s)
{
    memset(s, 0, sizeof(*s));
    s->pid            = getpid();
    s->state          = ck->profile.state;
    s->pour_idx       = ck->profile.pour_idx;
    s->restarts_seen  = ck->restarts;
    s->recipe         = ck->profile.recipe;
    s->hw             = hw;
    s->target_g       = ck->profile.target_g;
    s->flow_target_gs = ck->profile.flow_target;
    s->flow_meas_gs   = ck->profile.flow_meas;
    s->brew_t         = ck->profile.brew_t;
    s->setpoint_c     = ck->profile.recipe.temp_c;
    s->rt             = rt;
    s->have_result    = ck->have_result;
    s->result         = ck->result;
    s->coach_n        = ck->coach.n;
}

static void handle_msg(int rcvid, ctl_msg_t *m)
{
    switch (m->hdr.type) {
    case BREW_MSG_STATUS: {
        brew_status_t s;
        fill_status(&s);
        MsgReply(rcvid, EOK, &s, sizeof(s));
        break;
    }
    case BREW_MSG_START: {
        brew_reply_t r = { 1, "" };
        const char *why = NULL;
        brew_state_t st = ck->profile.state;
        if (hw.estop) { r.ok = 0; snprintf(r.why, sizeof(r.why), "e-stop latched: reset safety first"); }
        else if (st != BS_IDLE && st != BS_DONE && st != BS_FAULT) { r.ok = 0; snprintf(r.why, sizeof(r.why), "a brew is running"); }
        else if (!brew_recipe_validate(&m->start.recipe, &why)) { r.ok = 0; snprintf(r.why, sizeof(r.why), "%s", why); }
        if (r.ok) {
            brew_hw_load_t load = { 700.0, m->start.recipe.dose_g, m->start.recipe.grind_um };
            devctl(hw_fd, DCMD_BREW_LOAD, &load, sizeof(load), NULL);
            ck->last_recipe = m->start.recipe;
            brew_profile_init(&ck->profile, &m->start.recipe);
            brew_profile_start(&ck->profile);
            ck->have_result = 0;
            printf("brewctl: start %.1f g 1:%.1f %.1f C %.0f um\n", m->start.recipe.dose_g,
                   m->start.recipe.ratio, m->start.recipe.temp_c, m->start.recipe.grind_um);
        }
        MsgReply(rcvid, EOK, &r, sizeof(r));
        break;
    }
    case BREW_MSG_STOP:
        brew_profile_abort(&ck->profile);
        hw_set(0, 0);
        MsgReply(rcvid, EOK, NULL, 0);
        break;
    case BREW_MSG_FEEDBACK: {
        brew_advice_t adv;
        brew_taste_t felt = (brew_taste_t)m->feedback.taste;
        if (felt < 0 || felt >= TASTE__COUNT) { MsgError(rcvid, EINVAL); break; }
        double score = m->feedback.score;
        brew_coach_observe(&ck->coach, &ck->last_recipe, score);
        brew_coach_advise(&ck->coach, &ck->last_recipe, ck->have_result ? &ck->result : NULL,
                          felt, score, &adv);
        MsgReply(rcvid, EOK, &adv, sizeof(adv));
        break;
    }
    case BREW_MSG_FAULT:
        devctl(hw_fd, DCMD_BREW_FAULT, &m->u32.value, sizeof(m->u32.value), NULL);
        MsgReply(rcvid, EOK, NULL, 0);
        break;
    case BREW_MSG_HANG:
        /* fault injection: the control thread blocks forever, like a
         * deadlock. The process stays alive; heartbeats stop.          */
        MsgReply(rcvid, EOK, NULL, 0);
        printf("brewctl: HANG injected, control loop stalled\n");
        fflush(stdout);
        for (;;) pause();
    default:
        MsgError(rcvid, ENOSYS);
    }
}

int main(void)
{
    struct sched_param sp = { .sched_priority = CTL_PRIO };
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != EOK)
        fprintf(stderr, "brewctl: could not set SCHED_FIFO %d\n", CTL_PRIO);

    open_hw();
    map_checkpoint();

    name_attach_t *att = name_attach(NULL, BREW_CTL_NAME, 0);
    if (!att) { perror("brewctl: name_attach"); return 1; }

    /* periodic timer -> pulse on our own channel */
    int self = ConnectAttach(0, 0, att->chid, _NTO_SIDE_CHANNEL, 0);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, self, CTL_PRIO, BREW_PULSE_TICK, 0);
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) == -1) { perror("brewctl: timer_create"); return 1; }

    /* QNX rounds timer expiries up to a multiple of the timer resolution
     * (the clock tick, which on x86 may not be an exact 1 ms). Make both the
     * period and the first expiry exact multiples of it, otherwise every
     * wake-up carries a constant (or slowly drifting) offset of up to one
     * tick, which the latency stats would report as missed deadlines.      */
    struct timespec res;
    int64_t res_ns = 0;
    if (clock_getres(CLOCK_MONOTONIC, &res) == 0)
        res_ns = (int64_t)res.tv_sec * 1000000000LL + res.tv_nsec;
    if (res_ns > 0 && res_ns < TICK_NS) {
        tick_ns = (TICK_NS + res_ns / 2) / res_ns * res_ns;
    } else {
        res_ns = 1;
    }
    int64_t start = now_ns() + tick_ns;
    start = (start + res_ns - 1) / res_ns * res_ns;
    struct itimerspec its;
    its.it_value.tv_sec = start / 1000000000LL;
    its.it_value.tv_nsec = start % 1000000000LL;
    its.it_interval.tv_sec = tick_ns / 1000000000LL;
    its.it_interval.tv_nsec = tick_ns % 1000000000LL;
    if (timer_settime(tid, TIMER_ABSTIME, &its, NULL) == -1) { perror("brewctl: timer_settime"); return 1; }
    int64_t expected = start;

    printf("brewctl: running at %d Hz (period %lld ns, timer res %lld ns), SCHED_FIFO %d (pid %d)\n",
           (int)(1000000000LL / tick_ns), (long long)tick_ns, (long long)res_ns, CTL_PRIO, getpid());
    fflush(stdout);

    ctl_msg_t m;
    for (;;) {
        int rcvid = MsgReceive(att->chid, &m, sizeof(m), NULL);
        if (rcvid == -1) continue;
        if (rcvid == 0) {
            switch (m.pulse.code) {
            case BREW_PULSE_TICK: {
                /* if we ever fall behind, resynchronise instead of bursting */
                int64_t n = now_ns();
                if (n - expected > 5 * tick_ns) { rt.overruns++; expected = n - (n - start) % tick_ns; }
                control_tick(expected);
                expected += tick_ns;
                break;
            }
            case _PULSE_CODE_DISCONNECT:
                ConnectDetach(m.pulse.scoid);
                break;
            default:
                break;
            }
            continue;
        }
        if (m.type == _IO_CONNECT) { MsgReply(rcvid, EOK, NULL, 0); continue; }
        if (m.type > _IO_BASE && m.type <= _IO_MAX) { MsgError(rcvid, ENOSYS); continue; }
        handle_msg(rcvid, &m);
    }
}
