/*
 * brewsafety - independent safety monitor (highest priority, 200 Hz).
 *
 * Runs in its own address space and talks to the hardware directly, so a
 * crash, hang or bug in the controller cannot disable it.
 *
 *   heartbeat lost > 50 ms   -> outputs forced to zero (safe state)
 *   heartbeat lost > 500 ms  -> controller is hung: SIGKILL it so the
 *                               supervisor restarts it from checkpoint
 *   water > limit (98.5 C)   -> latched e-stop (opens "contactor")
 *   heater on, kettle < 60 g -> latched e-stop (dry boil)
 *   sensor frozen while heating -> latched e-stop (plausibility check)
 *
 * Copyright (c) 2026 FRONTIERA SpA. Licensed under the Apache License 2.0.
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/neutrino.h>
#include <sys/dispatch.h>
#include <sys/slog2.h>
#include <devctl.h>

#include "brewipc.h"

#define SAFETY_PRIO   50
#define PERIOD_NS     5000000LL
#define HB_SAFE_MS    50.0
#define HB_KILL_MS    500.0
#define LIMIT_C       98.5
#define DRY_G         60.0

typedef union {
    struct _pulse   pulse;
    uint16_t        type;
    brew_msg_hdr_t  hdr;
    brew_msg_u32_t  u32;
} safety_msg_t;

static int                  hw_fd = -1;
static brew_safety_status_t st;
static int64_t              last_hb_ns;
static int                  outputs_forced;
static double               last_temp = -1;
static int64_t              temp_change_ns;
static slog2_buffer_t       slog_buf;
static int                  slog_ok;

static int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void event(const char *fmt, ...)
{
    char line[96];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    memmove(st.events[1], st.events[0], sizeof(st.events[0]) * (BREW_EVENTS - 1));
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    snprintf(st.events[0], sizeof(st.events[0]), "[%6ld.%03ld] %.78s", (long)ts.tv_sec,
             ts.tv_nsec / 1000000, line);
    printf("brewsafety: %s\n", line);
    fflush(stdout);
    if (slog_ok) slog2c(slog_buf, 0, SLOG2_CRITICAL, line);
}

static void latch_estop(const char *why)
{
    uint32_t on = 1;
    devctl(hw_fd, DCMD_BREW_ESTOP, &on, sizeof(on), NULL);
    if (!st.estop) { st.estop = 1; st.trips++; event("E-STOP: %s", why); }
}

static void check(void)
{
    brew_hw_state_t hw;
    if (devctl(hw_fd, DCMD_BREW_GET, &hw, sizeof(hw), NULL) != EOK) return;
    int64_t n = now_ns();
    st.estop = hw.estop;
    st.hb_age_ms = st.armed ? (n - last_hb_ns) / 1e6 : 0;
    st.ctl_alive = st.armed && st.hb_age_ms < HB_SAFE_MS;

    /* 1. hard limits, independent of the controller */
    if (hw.temp_c > LIMIT_C) latch_estop("over-temperature");
    if (hw.heater_duty > 0.05 && hw.kettle_water_g < DRY_G) latch_estop("dry boil: kettle empty");

    /* 2. plausibility: heater on but sensor value frozen for 3 s */
    if (fabs(hw.temp_c - last_temp) > 1e-6) { last_temp = hw.temp_c; temp_change_ns = n; }
    else if (hw.heater_duty > 0.3 && (n - temp_change_ns) > 3000000000LL) latch_estop("temperature sensor frozen");

    /* 3. controller liveness */
    if (st.armed && st.hb_age_ms > HB_SAFE_MS) {
        if (!outputs_forced && (hw.heater_duty > 0 || hw.pump_duty > 0)) {
            brew_hw_out_t zero = { 0, 0 };
            devctl(hw_fd, DCMD_BREW_SET, &zero, sizeof(zero), NULL);
            event("controller silent %.0f ms: outputs forced OFF", st.hb_age_ms);
        }
        outputs_forced = 1;
        if (st.hb_age_ms > HB_KILL_MS && st.ctl_pid > 0) {
            if (kill(st.ctl_pid, SIGKILL) == 0) {
                st.kills++;
                event("controller pid %d hung: killed for restart", st.ctl_pid);
            }
            st.ctl_pid = 0;
            st.armed = 0;      /* re-arms on next register/heartbeat */
        }
    }
}

int main(void)
{
    struct sched_param sp = { .sched_priority = SAFETY_PRIO };
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);

    slog2_buffer_set_config_t cfg = { 0 };
    cfg.buffer_set_name = "brewsafety";
    cfg.num_buffers = 1;
    cfg.verbosity_level = SLOG2_INFO;
    cfg.buffer_config[0].buffer_name = "events";
    cfg.buffer_config[0].num_pages = 2;
    slog_ok = slog2_register(&cfg, &slog_buf, 0) == 0;

    while ((hw_fd = open(BREW_DEV_KETTLE, O_RDWR)) == -1) sleep(1);

    name_attach_t *att = name_attach(NULL, BREW_SAFETY_NAME, 0);
    if (!att) { perror("brewsafety: name_attach"); return 1; }

    int self = ConnectAttach(0, 0, att->chid, _NTO_SIDE_CHANNEL, 0);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, self, SAFETY_PRIO, BREW_PULSE_TICK, 0);
    timer_t tid;
    timer_create(CLOCK_MONOTONIC, &ev, &tid);
    struct itimerspec its = { { 0, PERIOD_NS }, { 0, PERIOD_NS } };
    timer_settime(tid, 0, &its, NULL);

    st.limit_c = LIMIT_C;
    event("online: limit %.1f C, heartbeat timeout %.0f ms", LIMIT_C, HB_SAFE_MS);

    safety_msg_t m;
    struct _msg_info info;
    for (;;) {
        int rcvid = MsgReceive(att->chid, &m, sizeof(m), &info);
        if (rcvid == -1) continue;
        if (rcvid == 0) {
            switch (m.pulse.code) {
            case BREW_PULSE_TICK:      check(); break;
            case BREW_PULSE_HEARTBEAT:
                last_hb_ns = now_ns();
                if (!st.armed) { st.armed = 1; }
                if (outputs_forced) { outputs_forced = 0; event("controller heartbeat back"); }
                break;
            case _PULSE_CODE_DISCONNECT: ConnectDetach(m.pulse.scoid); break;
            default: break;
            }
            continue;
        }
        if (m.type == _IO_CONNECT) { MsgReply(rcvid, EOK, NULL, 0); continue; }
        switch (m.hdr.type) {
        case BREW_MSG_SAFETY_REGISTER:
            st.ctl_pid = info.pid;       /* kernel-verified sender pid */
            st.armed = 1;
            last_hb_ns = now_ns();
            event("controller pid %d registered", info.pid);
            MsgReply(rcvid, EOK, NULL, 0);
            break;
        case BREW_MSG_SAFETY_STATUS:
            MsgReply(rcvid, EOK, &st, sizeof(st));
            break;
        case BREW_MSG_SAFETY_RESET: {
            brew_hw_state_t hw;
            devctl(hw_fd, DCMD_BREW_GET, &hw, sizeof(hw), NULL);
            if (hw.temp_c > LIMIT_C - 1.0) { MsgError(rcvid, EBUSY); break; }  /* must cool first */
            uint32_t off = 0;
            devctl(hw_fd, DCMD_BREW_ESTOP, &off, sizeof(off), NULL);
            st.estop = 0;
            event("e-stop reset by operator");
            MsgReply(rcvid, EOK, NULL, 0);
            break;
        }
        default:
            MsgError(rcvid, ENOSYS);
        }
    }
}
