/*
 * brewsim - QNX resource manager that exposes the brewer hardware as
 * /dev/brew/kettle, /dev/brew/scale and /dev/brew/pump.
 *
 * In this build the hardware is a physics model (kettle thermals, pump,
 * dripper drawdown, extraction) stepped at 1 kHz by a SCHED_FIFO thread,
 * so the whole stack runs in QEMU. On a board the same devctl contract is
 * served by real drivers (thermistor ADC, SSR PWM, HX711 load cells).
 *
 *   cat /dev/brew/kettle        human readable state
 *   devctl(DCMD_BREW_GET/SET/ESTOP/LOAD/FAULT)   binary control
 *
 * Interlock: a latched e-stop forces heater and pump to zero in the
 * "hardware" itself, even if the heater relay is stuck (models a separate
 * mains contactor). Only an explicit DCMD_BREW_ESTOP(0) clears it.
 *
 * Copyright (c) 2026 FRONTIERA SpA. Licensed under the Apache License 2.0.
 */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "brewipc.h"

enum { NODE_KETTLE, NODE_SCALE, NODE_PUMP, NODE_COUNT };

static const char *node_path[NODE_COUNT] = { BREW_DEV_KETTLE, BREW_DEV_SCALE, BREW_DEV_PUMP };

static iofunc_attr_t           attrs[NODE_COUNT];
static resmgr_connect_funcs_t  connect_funcs;
static resmgr_io_funcs_t       io_funcs;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static brew_plant_t    plant;
static double          cmd_heater, cmd_pump;
static uint32_t        estop, faults;
static double          frozen_temp;

static void snapshot(brew_hw_state_t *s)
{
    s->temp_c         = (faults & BREW_FAULT_SENSOR_FREEZE) ? frozen_temp : plant.sensor_temp_c;
    s->kettle_water_g = plant.kettle_water_g;
    s->heater_duty    = plant.heater_fault_stuck ? 1.0 : plant.heater_duty;
    s->pump_duty      = plant.pump_duty;
    s->pump_flow_gs   = plant.kettle_water_g > 40 ? plant.pump_duty * plant.pump_max_gs : 0;
    s->scale_g        = plant.scale_g;
    s->cup_g          = plant.cup_g;
    s->sim_ey_pct     = brew_plant_ey_pct(&plant);
    s->sim_tds_pct    = brew_plant_tds_pct(&plant);
    s->sim_time_s     = plant.t_s;
    s->estop          = estop;
    s->faults         = faults;
}

static void apply_outputs(void)
{
    if (estop) {
        plant.heater_duty = 0;
        plant.pump_duty   = 0;
        plant.heater_fault_stuck = 0;   /* contactor opened: no power at all */
    } else {
        plant.heater_duty = cmd_heater;
        plant.pump_duty   = cmd_pump;
        plant.heater_fault_stuck = (faults & BREW_FAULT_HEATER_STUCK) != 0;
    }
}

/* ------------------------------------------------------------ physics */
static void *physics_thread(void *arg)
{
    (void)arg;
    struct sched_param sp = { .sched_priority = 45 };
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    pthread_setname_np(pthread_self(), "physics");

    /* Simulated time must track wall time even if the kernel cannot wake us
     * at exactly 1 kHz (e.g. a coarse clock tick under QEMU): after each
     * sleep, run one 1 ms physics step for every period that has elapsed
     * (capped, so a long stall cannot make the model jump).               */
    const int64_t period = 1000000;         /* 1 kHz */
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t next = (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
    for (;;) {
        next += period;
        ts.tv_sec  = next / 1000000000LL;
        ts.tv_nsec = next % 1000000000LL;
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
        clock_gettime(CLOCK_MONOTONIC, &ts);
        int64_t now = (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
        int steps = 1;
        if (now > next) {
            int64_t late = (now - next) / period;
            if (late > 50) { late = 50; next = now; }   /* resync after a stall */
            else next += late * period;
            steps += (int)late;
        }
        pthread_mutex_lock(&lock);
        apply_outputs();
        for (int i = 0; i < steps; i++) brew_plant_step(&plant, 0.001);
        pthread_mutex_unlock(&lock);
    }
    return NULL;
}

/* ------------------------------------------------------------ io_read */
static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK) return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;

    char buf[256];
    brew_hw_state_t s;
    pthread_mutex_lock(&lock);
    snapshot(&s);
    pthread_mutex_unlock(&lock);

    int len = 0;
    if (ocb->attr == &attrs[NODE_KETTLE])
        len = snprintf(buf, sizeof(buf),
                       "temp_c %.2f\nwater_g %.1f\nheater %.3f\nestop %u\nfaults 0x%x\n",
                       s.temp_c, s.kettle_water_g, s.heater_duty, s.estop, s.faults);
    else if (ocb->attr == &attrs[NODE_SCALE])
        len = snprintf(buf, sizeof(buf), "total_g %.2f\ncup_g %.2f\ntds_pct %.3f\ney_pct %.2f\n",
                       s.scale_g, s.cup_g, s.sim_tds_pct, s.sim_ey_pct);
    else
        len = snprintf(buf, sizeof(buf), "duty %.3f\nflow_gs %.2f\n", s.pump_duty, s.pump_flow_gs);

    /* each open() reads one snapshot, then EOF */
    off_t off = ocb->offset;
    if (off >= len) { _IO_SET_READ_NBYTES(ctp, 0); return _RESMGR_NPARTS(0); }
    size_t n = (size_t)(len - off);
    if (n > _IO_READ_GET_NBYTES(msg)) n = _IO_READ_GET_NBYTES(msg);
    ocb->offset += n;
    _IO_SET_READ_NBYTES(ctp, n);
    MsgReply(ctp->rcvid, n, buf + off, n);
    return _RESMGR_NOREPLY;
}

/* ---------------------------------------------------------- io_devctl */
static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_devctl_default(ctp, msg, ocb);
    if (status != _RESMGR_DEFAULT) return status;

    void *data = _DEVCTL_DATA(msg->i);
    size_t in_bytes = msg->i.nbytes;
    int nbytes = 0;

    pthread_mutex_lock(&lock);
    switch (msg->i.dcmd) {
    case DCMD_BREW_GET:
        snapshot((brew_hw_state_t *)data);
        nbytes = sizeof(brew_hw_state_t);
        break;
    case DCMD_BREW_SET: {
        if (in_bytes < sizeof(brew_hw_out_t)) { status = EINVAL; break; }
        brew_hw_out_t *o = data;
        cmd_heater = o->heater < 0 ? 0 : (o->heater > 1 ? 1 : o->heater);
        cmd_pump   = o->pump   < 0 ? 0 : (o->pump   > 1 ? 1 : o->pump);
        apply_outputs();
        break;
    }
    case DCMD_BREW_ESTOP: {
        if (in_bytes < sizeof(uint32_t)) { status = EINVAL; break; }
        uint32_t v = *(uint32_t *)data;
        estop = v ? 1 : 0;
        if (estop) cmd_heater = cmd_pump = 0;
        if (!estop) faults = 0;   /* reset also clears injected faults */
        apply_outputs();
        break;
    }
    case DCMD_BREW_LOAD: {
        if (in_bytes < sizeof(brew_hw_load_t)) { status = EINVAL; break; }
        brew_hw_load_t *l = data;
        double t = plant.kettle_temp_c, st = plant.sensor_temp_c, tm = plant.t_s;
        brew_plant_init(&plant, l->kettle_water_g, l->dose_g, l->grind_um);
        plant.kettle_temp_c = t; plant.sensor_temp_c = st; plant.t_s = tm;
        apply_outputs();
        break;
    }
    case DCMD_BREW_FAULT: {
        if (in_bytes < sizeof(uint32_t)) { status = EINVAL; break; }
        faults = *(uint32_t *)data;
        frozen_temp = plant.sensor_temp_c;
        apply_outputs();
        break;
    }
    default:
        status = ENOSYS;
    }
    pthread_mutex_unlock(&lock);
    if (status != EOK && status != _RESMGR_DEFAULT) return status;

    memset(&msg->o, 0, sizeof(msg->o));
    msg->o.ret_val = 0;
    msg->o.nbytes = nbytes;
    return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + nbytes);
}

int main(int argc, char **argv)
{
    double warm = 22.0;
    int opt;
    while ((opt = getopt(argc, argv, "w:")) != -1)
        if (opt == 'w') warm = atof(optarg);   /* start with a pre-warmed kettle */

    brew_recipe_t r;
    brew_recipe_default(&r);
    brew_plant_init(&plant, 700, r.dose_g, r.grind_um);
    plant.kettle_temp_c = plant.sensor_temp_c = warm;

    dispatch_t *dpp = dispatch_create();
    if (!dpp) { perror("dispatch_create"); return 1; }

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.read   = io_read;
    io_funcs.devctl = io_devctl;

    for (int i = 0; i < NODE_COUNT; i++) {
        iofunc_attr_init(&attrs[i], S_IFCHR | 0666, NULL, NULL);
        if (resmgr_attach(dpp, NULL, node_path[i], _FTYPE_ANY, 0,
                          &connect_funcs, &io_funcs, &attrs[i]) == -1) {
            fprintf(stderr, "brewsim: resmgr_attach %s: %s\n", node_path[i], strerror(errno));
            return 1;
        }
    }

    pthread_t th;
    pthread_create(&th, NULL, physics_thread, NULL);

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    printf("brewsim: /dev/brew/{kettle,scale,pump} online (kettle %.0f C)\n", warm);
    fflush(stdout);
    for (;;) {
        dispatch_context_t *c = dispatch_block(ctp);
        if (c == NULL) continue;
        ctp = c;
        dispatch_handler(ctp);
    }
}
