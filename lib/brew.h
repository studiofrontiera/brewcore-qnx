/*
 * BrewCore - deterministic pour-over brewing on QNX
 * Copyright (c) 2026 FRONTIERA SpA. Licensed under the Apache License 2.0.
 *
 * Portable core: plant model, PID, pour-profile state machine, extraction
 * estimate and the on-device taste coach. No OS dependencies, so the same
 * code runs inside the QNX processes and in the host unit tests.
 */
#ifndef BREW_H
#define BREW_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- recipe */
typedef struct {
    double dose_g;        /* ground coffee                    */
    double ratio;         /* water : coffee (e.g. 16.0)       */
    double temp_c;        /* brew water temperature           */
    double grind_um;      /* burr setting as particle size    */
    double bloom_ratio;   /* bloom water as multiple of dose  */
    double bloom_s;       /* bloom wait                       */
    int    pours;         /* main pours after bloom           */
    double pour_flow_gs;  /* target pour flow g/s             */
    double pause_s;       /* pause between pours              */
} brew_recipe_t;

void brew_recipe_default(brew_recipe_t *r);
double brew_recipe_water_g(const brew_recipe_t *r);
int  brew_recipe_validate(const brew_recipe_t *r, const char **why);

/* ----------------------------------------------------------------- plant */
/* Physical simulation of kettle + pump + dripper + scale. On real hardware
 * these values come from sensors; the simulator lets the full stack run in
 * QEMU with no special hardware.                                          */
typedef struct {
    /* kettle */
    double kettle_water_g;
    double kettle_temp_c;      /* true water temperature        */
    double sensor_temp_c;      /* thermistor (lagged)           */
    double heater_duty;        /* 0..1 commanded                */
    double heater_w;           /* rated power                   */
    double ambient_c;
    int    heater_fault_stuck; /* fault injection: relay welded */
    /* pump */
    double pump_duty;          /* 0..1                          */
    double pump_max_gs;
    double pumped_g;           /* total water out of kettle     */
    /* dripper */
    double dose_g;
    double grind_um;
    double bed_water_g;        /* free water above/in the bed   */
    double absorbed_g;         /* retained by grounds           */
    double bed_temp_c;
    double cup_g;              /* beverage in cup               */
    double bed_solubles_g;     /* extracted, still in the bed   */
    double dissolved_g;        /* solubles in the cup           */
    /* scale (sits under dripper + cup, tared after dose) */
    double scale_g;
    uint32_t rng;
    double t_s;
} brew_plant_t;

void   brew_plant_init(brew_plant_t *p, double kettle_water_g, double dose_g, double grind_um);
void   brew_plant_step(brew_plant_t *p, double dt);
double brew_plant_tds_pct(const brew_plant_t *p);
double brew_plant_ey_pct(const brew_plant_t *p);

/* ------------------------------------------------------------------- PID */
typedef struct {
    double kp, ki, kd;
    double i_term, prev_err;
    double out_min, out_max;
    int    primed;
} brew_pid_t;

void   brew_pid_init(brew_pid_t *c, double kp, double ki, double kd, double lo, double hi);
double brew_pid_step(brew_pid_t *c, double setpoint, double measured, double dt);

/* --------------------------------------------------------------- profile */
typedef enum {
    BS_IDLE = 0, BS_HEATING, BS_READY, BS_BLOOM_POUR, BS_BLOOM_WAIT,
    BS_POUR, BS_PAUSE, BS_DRAWDOWN, BS_DONE, BS_FAULT, BS__COUNT
} brew_state_t;

const char *brew_state_name(brew_state_t s);

typedef struct {
    brew_recipe_t recipe;
    brew_state_t  state;
    int           pour_idx;      /* 1..pours                        */
    double        state_t;       /* time in current state           */
    double        brew_t;        /* time since first water          */
    double        target_g;      /* scale target for current pour   */
    double        flow_target;   /* g/s requested from pump         */
    double        last_scale;
    double        flow_meas;     /* filtered measured flow          */
    double        last_cup, cup_flow, still_t; /* drawdown detector  */
    double        scale_hist[25];             /* 250 ms flow window  */
    int           hist_idx, hist_n;
    brew_pid_t    temp_pid;
    brew_pid_t    flow_pid;
    double        heater_cmd;
    double        pump_cmd;
    int           auto_start;    /* begin pouring when temp ready   */
} brew_profile_t;

void brew_profile_init(brew_profile_t *b, const brew_recipe_t *r);
void brew_profile_start(brew_profile_t *b);   /* heat then brew        */
void brew_profile_abort(brew_profile_t *b);
void brew_profile_fault(brew_profile_t *b);
/* One control tick: sensor inputs -> actuator commands in b->heater_cmd/pump_cmd */
void brew_profile_step(brew_profile_t *b, double temp_c, double scale_g, double cup_g, double dt);

/* ------------------------------------------------------------ evaluation */
typedef enum { TASTE_BALANCED = 0, TASTE_SOUR, TASTE_BITTER, TASTE_WEAK, TASTE_STRONG, TASTE__COUNT } brew_taste_t;
const char *brew_taste_name(brew_taste_t t);
int brew_taste_parse(const char *s, brew_taste_t *out);

typedef struct {
    double ey_pct;   /* extraction yield estimate */
    double tds_pct;  /* strength estimate         */
    double time_s;   /* total brew time           */
    brew_taste_t predicted;
} brew_result_t;

brew_taste_t brew_predict_taste(double ey_pct, double tds_pct);

/* ----------------------------------------------------------------- coach */
/* On-device taste coach. Combines barista rules (direction of change) with
 * a tiny Gaussian-process model over (grind, temperature, ratio) that
 * learns the drinker's own preference from 1..5 cup scores.               */
#define COACH_MAX_OBS 32

typedef struct {
    double x[COACH_MAX_OBS][3];  /* normalised grind,temp,ratio */
    double y[COACH_MAX_OBS];     /* score 1..5                  */
    int    n;
} brew_coach_t;

typedef struct {
    brew_recipe_t next;
    double d_grind_um, d_temp_c, d_ratio;
    double expected_score;
    double uncertainty;
    char   advice[512];
} brew_advice_t;

void brew_coach_init(brew_coach_t *c);
void brew_coach_observe(brew_coach_t *c, const brew_recipe_t *r, double score);
void brew_coach_advise(const brew_coach_t *c, const brew_recipe_t *last,
                       const brew_result_t *res, brew_taste_t felt, double score,
                       brew_advice_t *out);

#ifdef __cplusplus
}
#endif
#endif
