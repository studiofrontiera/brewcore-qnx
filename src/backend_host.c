/*
 * Host (Linux/macOS) backend: the same plant, controller and safety
 * rules running as threads in one process. Only for UI development and
 * CI screenshots; the real system is the multi-process QNX build.
 *
 * Copyright (c) 2026 FRONTIERA SpA. Licensed under the Apache License 2.0.
 */
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "backend.h"

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static brew_plant_t plant;
static brew_profile_t prof;
static brew_coach_t coach;
static brew_recipe_t last_recipe;
static brew_result_t result;
static int have_result, estop, hung, ctl_pid = 4101, restarts;
static uint32_t faults;
static double frozen, hb_age_ms;
static brew_rt_stats_t rt;
static brew_safety_status_t saf;

static void ev(const char *s)
{
    memmove(saf.events[1], saf.events[0], sizeof(saf.events[0]) * (BREW_EVENTS - 1));
    snprintf(saf.events[0], sizeof(saf.events[0]), "[%8.3f] %.80s", plant.t_s, s);
}

static double temp_reading(void) { return (faults & BREW_FAULT_SENSOR_FREEZE) ? frozen : plant.sensor_temp_c; }

static void *loop(void *a)
{
    (void)a;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    int k = 0, hang_ms = 0;
    double last_temp = 0, still = 0;
    for (;;) {
        next.tv_nsec += 1000000;
        if (next.tv_nsec >= 1000000000) { next.tv_nsec -= 1000000000; next.tv_sec++; }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
        pthread_mutex_lock(&mu);
        plant.heater_fault_stuck = !estop && (faults & BREW_FAULT_HEATER_STUCK);
        brew_plant_step(&plant, 0.001);
        if (++k % 10 == 0) {
            if (!hung) {
                rt.ticks++; rt.last_us = 4 + (rt.ticks % 7); rt.avg_us = 6.5; if (rt.last_us > rt.max_us) rt.max_us = rt.last_us;
                if (estop && prof.state != BS_IDLE && prof.state != BS_DONE && prof.state != BS_FAULT) brew_profile_fault(&prof);
                brew_state_t before = prof.state;
                brew_profile_step(&prof, temp_reading(), plant.scale_g, plant.cup_g, 0.01);
                if (!estop) { plant.heater_duty = prof.heater_cmd; plant.pump_duty = prof.pump_cmd; }
                if (before != BS_DONE && prof.state == BS_DONE) {
                    result.ey_pct = brew_plant_ey_pct(&plant); result.tds_pct = brew_plant_tds_pct(&plant);
                    result.time_s = prof.brew_t; result.predicted = brew_predict_taste(result.ey_pct, result.tds_pct);
                    have_result = 1;
                }
                hb_age_ms = 0;
            } else {
                hb_age_ms += 10; hang_ms += 10;
                if (hb_age_ms == 60) { plant.heater_duty = plant.pump_duty = 0; ev("controller silent 60 ms: outputs forced OFF"); }
                if (hang_ms >= 500) {
                    char b[96]; snprintf(b, sizeof b, "controller pid %d hung: killed for restart", ctl_pid); ev(b);
                    hung = 0; hang_ms = 0; ctl_pid++; restarts++; saf.kills++;
                    snprintf(b, sizeof b, "controller pid %d registered", ctl_pid); ev(b);
                }
            }
            double t = temp_reading();
            if (!estop && t > 98.5) { estop = 1; saf.trips++; ev("E-STOP: over-temperature"); plant.heater_duty = plant.pump_duty = 0; }
            if (fabs(t - last_temp) > 1e-9) { last_temp = t; still = 0; }
            else if (plant.heater_duty > 0.3) { still += 0.01; if (still > 3 && !estop) { estop = 1; saf.trips++; ev("E-STOP: temperature sensor frozen"); plant.heater_duty = plant.pump_duty = 0; } }
        }
        pthread_mutex_unlock(&mu);
    }
    return NULL;
}

int be_init(void)
{
    brew_recipe_default(&last_recipe);
    brew_plant_init(&plant, 700, last_recipe.dose_g, last_recipe.grind_um);
    plant.kettle_temp_c = plant.sensor_temp_c = 88;
    brew_profile_init(&prof, &last_recipe);
    brew_coach_init(&coach);
    saf.limit_c = 98.5;
    ev("online: limit 98.5 C, heartbeat timeout 50 ms");
    ev("controller pid 4101 registered");
    pthread_t th;
    return pthread_create(&th, NULL, loop, NULL);
}

int be_status(brew_status_t *s)
{
    pthread_mutex_lock(&mu);
    memset(s, 0, sizeof(*s));
    s->pid = ctl_pid; s->state = prof.state; s->pour_idx = prof.pour_idx; s->restarts_seen = restarts;
    s->recipe = prof.recipe;
    s->hw.temp_c = temp_reading(); s->hw.kettle_water_g = plant.kettle_water_g;
    s->hw.heater_duty = plant.heater_fault_stuck ? 1 : plant.heater_duty; s->hw.pump_duty = plant.pump_duty;
    s->hw.pump_flow_gs = plant.pump_duty * plant.pump_max_gs; s->hw.scale_g = plant.scale_g; s->hw.cup_g = plant.cup_g;
    s->hw.sim_ey_pct = brew_plant_ey_pct(&plant); s->hw.sim_tds_pct = brew_plant_tds_pct(&plant);
    s->hw.sim_time_s = plant.t_s; s->hw.estop = estop; s->hw.faults = faults;
    s->target_g = prof.target_g; s->flow_target_gs = prof.flow_target; s->flow_meas_gs = prof.flow_meas;
    s->brew_t = prof.brew_t; s->setpoint_c = prof.recipe.temp_c; s->rt = rt;
    s->have_result = have_result; s->result = result; s->coach_n = coach.n;
    pthread_mutex_unlock(&mu);
    return 0;
}

int be_safety(brew_safety_status_t *s)
{
    pthread_mutex_lock(&mu);
    saf.armed = 1; saf.estop = estop; saf.ctl_pid = ctl_pid; saf.hb_age_ms = hb_age_ms; saf.ctl_alive = !hung;
    *s = saf;
    pthread_mutex_unlock(&mu);
    return 0;
}

int be_start(const brew_recipe_t *r, brew_reply_t *rep)
{
    const char *why = NULL;
    pthread_mutex_lock(&mu);
    rep->ok = 1; rep->why[0] = 0;
    if (estop) { rep->ok = 0; snprintf(rep->why, sizeof rep->why, "e-stop latched: reset safety first"); }
    else if (prof.state != BS_IDLE && prof.state != BS_DONE && prof.state != BS_FAULT) { rep->ok = 0; snprintf(rep->why, sizeof rep->why, "a brew is running"); }
    else if (!brew_recipe_validate(r, &why)) { rep->ok = 0; snprintf(rep->why, sizeof rep->why, "%s", why); }
    if (rep->ok) {
        double t = plant.kettle_temp_c, st = plant.sensor_temp_c, tm = plant.t_s;
        brew_plant_init(&plant, 700, r->dose_g, r->grind_um);
        plant.kettle_temp_c = t; plant.sensor_temp_c = st; plant.t_s = tm;
        last_recipe = *r; brew_profile_init(&prof, r); brew_profile_start(&prof); have_result = 0;
    }
    pthread_mutex_unlock(&mu);
    return 0;
}

int be_stop(void)
{
    pthread_mutex_lock(&mu);
    brew_profile_abort(&prof); plant.heater_duty = plant.pump_duty = 0;
    pthread_mutex_unlock(&mu);
    return 0;
}

int be_feedback(int taste, int score, brew_advice_t *adv)
{
    pthread_mutex_lock(&mu);
    brew_coach_observe(&coach, &last_recipe, score);
    brew_coach_advise(&coach, &last_recipe, have_result ? &result : NULL, (brew_taste_t)taste, score, adv);
    pthread_mutex_unlock(&mu);
    return 0;
}

int be_fault(const char *kind, char *msg, size_t len)
{
    pthread_mutex_lock(&mu);
    int r = 0;
    if (!strcmp(kind, "kill")) {
        char b[96]; snprintf(b, sizeof b, "controller pid %d killed, restarted, brew resumed", ctl_pid); ev(b);
        ctl_pid++; restarts++; snprintf(msg, len, "SIGKILL sent to brewctl");
    } else if (!strcmp(kind, "hang")) { hung = 1; snprintf(msg, len, "controller loop stalled"); }
    else if (!strcmp(kind, "overheat")) { faults |= BREW_FAULT_HEATER_STUCK; snprintf(msg, len, "heater relay welded ON"); }
    else if (!strcmp(kind, "sensor")) { faults |= BREW_FAULT_SENSOR_FREEZE; frozen = plant.sensor_temp_c; snprintf(msg, len, "thermistor frozen"); }
    else { r = -1; snprintf(msg, len, "unknown fault"); }
    pthread_mutex_unlock(&mu);
    return r;
}

int be_reset(char *msg, size_t len)
{
    pthread_mutex_lock(&mu);
    int r = 0;
    if (plant.sensor_temp_c > 97.5 && !(faults & BREW_FAULT_SENSOR_FREEZE)) { r = -1; snprintf(msg, len, "kettle still too hot to reset"); }
    else { estop = 0; faults = 0; ev("e-stop reset by operator"); snprintf(msg, len, "e-stop cleared"); }
    pthread_mutex_unlock(&mu);
    return r;
}

const char *be_platform(void) { return "host simulation (not QNX)"; }
