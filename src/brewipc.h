/*
 * BrewCore IPC contract between the QNX processes.
 * Copyright (c) 2026 FRONTIERA SpA. Licensed under the Apache License 2.0.
 *
 *   brewsim    resource manager, owns /dev/brew/{kettle,scale,pump}
 *              (simulated hardware; swap for real drivers on a board)
 *   brewctl    100 Hz real-time controller, server name "brewctl"
 *   brewsafety independent safety monitor, server name "brewsafety"
 *   brewsup    supervisor, restarts brewctl / brewweb if they die
 *   brewweb    HTTP dashboard on port 8080, talks to brewctl/brewsafety
 */
#ifndef BREWIPC_H
#define BREWIPC_H

#include <stdint.h>
#include <sys/types.h>
#include "../lib/brew.h"

#ifdef __QNX__
#include <devctl.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>
#else
#define _PULSE_CODE_MINAVAIL 0
#endif

/* ------------------------------------------------ hardware (devctl) */
typedef struct {
    double temp_c;        /* thermistor                         */
    double kettle_water_g;
    double heater_duty;   /* applied (after interlocks)         */
    double pump_duty;
    double pump_flow_gs;
    double scale_g;       /* dripper + cup, tared               */
    double cup_g;         /* cup load cell                      */
    double sim_ey_pct;    /* simulated refractometer reading    */
    double sim_tds_pct;
    double sim_time_s;
    uint32_t estop;       /* latched emergency stop             */
    uint32_t faults;      /* BREW_FAULT_* currently injected    */
} brew_hw_state_t;

typedef struct { double heater; double pump; } brew_hw_out_t;
typedef struct { double kettle_water_g; double dose_g; double grind_um; } brew_hw_load_t;

#define BREW_FAULT_HEATER_STUCK  0x1u   /* relay welded closed      */
#define BREW_FAULT_SENSOR_FREEZE 0x2u   /* thermistor stops updating */

#ifdef __QNX__
#define DCMD_BREW_GET     __DIOF(_DCMD_MISC, 0x31, brew_hw_state_t)
#define DCMD_BREW_SET     __DIOT(_DCMD_MISC, 0x32, brew_hw_out_t)
#define DCMD_BREW_ESTOP   __DIOT(_DCMD_MISC, 0x33, uint32_t)   /* 1 latch, 0 reset */
#define DCMD_BREW_LOAD    __DIOT(_DCMD_MISC, 0x34, brew_hw_load_t)
#define DCMD_BREW_FAULT   __DIOT(_DCMD_MISC, 0x35, uint32_t)   /* fault mask       */
#endif

#define BREW_DEV_KETTLE "/dev/brew/kettle"
#define BREW_DEV_SCALE  "/dev/brew/scale"
#define BREW_DEV_PUMP   "/dev/brew/pump"

/* --------------------------------------------- controller messages */
#define BREW_CTL_NAME    "brewctl"
#define BREW_SAFETY_NAME "brewsafety"

#ifdef __QNX__
#define BREW_MSG_BASE (_IO_MAX + 0x100)
#else
#define BREW_MSG_BASE 0x300
#endif

enum {
    BREW_MSG_STATUS = BREW_MSG_BASE,  /* -> brew_status_t              */
    BREW_MSG_START,                   /* brew_recipe_t -> brew_reply_t */
    BREW_MSG_STOP,
    BREW_MSG_FEEDBACK,                /* brew_feedback_t -> brew_advice_t */
    BREW_MSG_HANG,                    /* fault injection: stall loop   */
    BREW_MSG_SAFETY_STATUS,           /* -> brew_safety_status_t       */
    BREW_MSG_SAFETY_REGISTER,         /* controller announces its pid  */
    BREW_MSG_SAFETY_RESET,            /* clear latched e-stop          */
    BREW_MSG_FAULT                    /* uint32 mask, forwarded to hw  */
};

/* pulses */
#define BREW_PULSE_TICK      (_PULSE_CODE_MINAVAIL + 1)
#define BREW_PULSE_HEARTBEAT (_PULSE_CODE_MINAVAIL + 2)

typedef struct {
    uint16_t type;
    uint16_t subtype;
    uint32_t pad;
} brew_msg_hdr_t;

typedef struct { brew_msg_hdr_t hdr; brew_recipe_t recipe; } brew_msg_start_t;
typedef struct { brew_msg_hdr_t hdr; int32_t taste; int32_t score; } brew_msg_feedback_t;
typedef struct { brew_msg_hdr_t hdr; uint32_t value; } brew_msg_u32_t;

typedef struct { int32_t ok; char why[124]; } brew_reply_t;

typedef struct {
    double   max_us, avg_us, last_us;    /* timer-to-wakeup latency  */
    double   exec_max_us;                /* control step cost        */
    uint64_t ticks;
    uint64_t overruns;                   /* latency > 1 ms           */
} brew_rt_stats_t;

typedef struct {
    int32_t         pid;
    int32_t         state;        /* brew_state_t           */
    int32_t         pour_idx;
    int32_t         restarts_seen;/* resumed from checkpoint */
    brew_recipe_t   recipe;
    brew_hw_state_t hw;
    double          target_g;
    double          flow_target_gs;
    double          flow_meas_gs;
    double          brew_t;
    double          setpoint_c;
    brew_rt_stats_t rt;
    int32_t         have_result;
    brew_result_t   result;
    int32_t         coach_n;
} brew_status_t;

#define BREW_EVENTS 8
typedef struct {
    int32_t  armed;
    int32_t  estop;
    int32_t  ctl_pid;
    int32_t  ctl_alive;
    double   hb_age_ms;
    double   limit_c;
    uint32_t trips;
    uint32_t kills;
    char     events[BREW_EVENTS][96];   /* newest first */
} brew_safety_status_t;

#endif
