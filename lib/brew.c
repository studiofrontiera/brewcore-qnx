/*
 * BrewCore portable core.
 * Copyright (c) 2026 FRONTIERA SpA. Licensed under the Apache License 2.0.
 */
#include "brew.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

static double clampd(double v, double lo, double hi) { return v < lo ? lo : (v > hi ? hi : v); }

/* ================================================================ recipe */
void brew_recipe_default(brew_recipe_t *r)
{
    r->dose_g       = 15.0;
    r->ratio        = 16.0;
    r->temp_c       = 93.0;
    r->grind_um     = 700.0;
    r->bloom_ratio  = 2.5;
    r->bloom_s      = 40.0;
    r->pours        = 3;
    r->pour_flow_gs = 5.0;
    r->pause_s      = 12.0;
}

double brew_recipe_water_g(const brew_recipe_t *r) { return r->dose_g * r->ratio; }

int brew_recipe_validate(const brew_recipe_t *r, const char **why)
{
    const char *w = NULL;
    if (r->dose_g < 8 || r->dose_g > 40)              w = "dose must be 8..40 g";
    else if (r->ratio < 10 || r->ratio > 20)          w = "ratio must be 1:10..1:20";
    else if (r->temp_c < 80 || r->temp_c > 98)        w = "temperature must be 80..98 C";
    else if (r->grind_um < 300 || r->grind_um > 1400) w = "grind must be 300..1400 um";
    else if (r->bloom_ratio < 0 || r->bloom_ratio > 4) w = "bloom must be 0..4 x dose";
    else if (r->bloom_s < 0 || r->bloom_s > 120)      w = "bloom time must be 0..120 s";
    else if (r->pours < 1 || r->pours > 8)            w = "pours must be 1..8";
    else if (r->pour_flow_gs < 1 || r->pour_flow_gs > 10) w = "flow must be 1..10 g/s";
    else if (r->pause_s < 0 || r->pause_s > 60)       w = "pause must be 0..60 s";
    if (why) *why = w;
    return w == NULL;
}

/* ================================================================= plant */
#define WATER_CP     4.186   /* J/(g K)                           */
#define KETTLE_LOSS  1.8     /* W/K                               */
#define SENSOR_TAU   1.5     /* s, thermistor lag                 */
#define ABSORB_RATIO 2.0     /* g water retained per g coffee     */
#define SOLUBLE_MAX  0.30    /* max extractable fraction of dose  */

static double rng_unit(brew_plant_t *p)
{
    /* xorshift32, deterministic so tests are reproducible */
    uint32_t x = p->rng ? p->rng : 0x9e3779b9u;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    p->rng = x;
    return (double)x / 4294967295.0;
}

void brew_plant_init(brew_plant_t *p, double kettle_water_g, double dose_g, double grind_um)
{
    memset(p, 0, sizeof(*p));
    p->kettle_water_g = kettle_water_g;
    p->ambient_c      = 22.0;
    p->kettle_temp_c  = p->sensor_temp_c = 22.0;
    p->bed_temp_c     = 22.0;
    p->heater_w       = 1500.0;
    p->pump_max_gs    = 8.0;
    p->dose_g         = dose_g;
    p->grind_um       = grind_um;
    p->rng            = 12345u;
}

void brew_plant_step(brew_plant_t *p, double dt)
{
    p->t_s += dt;

    /* ---- kettle thermal model */
    double duty  = p->heater_fault_stuck ? 1.0 : clampd(p->heater_duty, 0, 1);
    double mass  = p->kettle_water_g < 30 ? 30 : p->kettle_water_g; /* near-dry: element heats fast */
    double power = duty * p->heater_w - KETTLE_LOSS * (p->kettle_temp_c - p->ambient_c);
    p->kettle_temp_c += power * dt / (mass * WATER_CP);
    if (p->kettle_water_g >= 30 && p->kettle_temp_c > 100.0) p->kettle_temp_c = 100.0;
    if (p->kettle_temp_c > 180.0) p->kettle_temp_c = 180.0;
    p->sensor_temp_c += (p->kettle_temp_c - p->sensor_temp_c) * (dt / SENSOR_TAU);

    /* ---- pump */
    double flow = 0;
    if (p->kettle_water_g > 40) flow = clampd(p->pump_duty, 0, 1) * p->pump_max_gs;
    double in = flow * dt;
    if (in > p->kettle_water_g) in = p->kettle_water_g;
    p->kettle_water_g -= in;
    p->pumped_g       += in;

    /* ---- dripper: water lands on the bed, ~1.5 C lost in the stream */
    double in_temp = p->kettle_temp_c - 1.5;
    double bed_mass = p->bed_water_g + p->absorbed_g;
    if (bed_mass + in > 0)
        p->bed_temp_c = (p->bed_temp_c * bed_mass + in_temp * in) / (bed_mass + in);
    p->bed_temp_c -= (p->bed_temp_c - p->ambient_c) * 0.004 * dt;

    double cap_left = ABSORB_RATIO * p->dose_g - p->absorbed_g;
    double absorb   = in < cap_left ? in : (cap_left > 0 ? cap_left : 0);
    p->absorbed_g  += absorb;
    p->bed_water_g += in - absorb;

    /* ---- extraction: first-order towards the soluble limit, faster when
     * hotter and finer. Solubles live in the liquid in the bed.          */
    double wet = p->absorbed_g / (ABSORB_RATIO * p->dose_g);
    double extracted_total = p->dissolved_g + p->bed_solubles_g;
    double remaining = SOLUBLE_MAX * p->dose_g - extracted_total;
    if (remaining < 0) remaining = 0;
    double ke = 0.0125 * exp(0.045 * (p->bed_temp_c - 93.0)) * pow(700.0 / p->grind_um, 1.3);
    double ex = ke * wet * remaining * dt;
    p->bed_solubles_g += ex;

    /* ---- drawdown through the filter: finer grind drains slower */
    double k_drain = 0.055 * pow(p->grind_um / 700.0, 2.0);
    double out = k_drain * p->bed_water_g * dt;
    if (out > p->bed_water_g) out = p->bed_water_g;
    double liquid = p->bed_water_g + p->absorbed_g;
    double conc = liquid > 0 ? p->bed_solubles_g / liquid : 0;
    double sol_out = conc * out;
    p->bed_water_g    -= out;
    p->cup_g          += out;
    p->dissolved_g    += sol_out;
    p->bed_solubles_g -= sol_out;

    /* ---- scale under dripper + cup (tared with dry coffee), 0.05 g noise */
    p->scale_g = p->pumped_g + (rng_unit(p) - 0.5) * 0.1;
}

double brew_plant_tds_pct(const brew_plant_t *p)
{
    double bev = p->cup_g + p->dissolved_g;
    return bev > 1 ? 100.0 * p->dissolved_g / bev : 0;
}

double brew_plant_ey_pct(const brew_plant_t *p)
{
    return p->dose_g > 0 ? 100.0 * p->dissolved_g / p->dose_g : 0;
}

/* =================================================================== PID */
void brew_pid_init(brew_pid_t *c, double kp, double ki, double kd, double lo, double hi)
{
    memset(c, 0, sizeof(*c));
    c->kp = kp; c->ki = ki; c->kd = kd; c->out_min = lo; c->out_max = hi;
}

double brew_pid_step(brew_pid_t *c, double sp, double pv, double dt)
{
    double err = sp - pv;
    double d = 0;
    if (c->primed && dt > 0) d = (err - c->prev_err) / dt;
    c->prev_err = err; c->primed = 1;
    double p = c->kp * err;
    double out = p + c->i_term + c->kd * d;
    /* conditional integration: anti-windup */
    if ((out < c->out_max || err < 0) && (out > c->out_min || err > 0))
        c->i_term += c->ki * err * dt;
    c->i_term = clampd(c->i_term, c->out_min, c->out_max);
    return clampd(p + c->i_term + c->kd * d, c->out_min, c->out_max);
}

/* =============================================================== profile */
static const char *state_names[BS__COUNT] = {
    "idle", "heating", "ready", "bloom_pour", "bloom_wait",
    "pour", "pause", "drawdown", "done", "fault"
};

const char *brew_state_name(brew_state_t s) { return (s >= 0 && s < BS__COUNT) ? state_names[s] : "?"; }

void brew_profile_init(brew_profile_t *b, const brew_recipe_t *r)
{
    memset(b, 0, sizeof(*b));
    b->recipe = *r;
    b->state = BS_IDLE;
    b->auto_start = 1;
    b->last_scale = b->last_cup = -1;
    brew_pid_init(&b->temp_pid, 0.30, 0.004, 0.9, 0.0, 1.0);
    brew_pid_init(&b->flow_pid, 0.04, 0.05, 0.0, -0.3, 0.3);
}

static void enter(brew_profile_t *b, brew_state_t s) { b->state = s; b->state_t = 0; }

void brew_profile_start(brew_profile_t *b)
{
    b->pour_idx = 0; b->brew_t = 0; b->flow_meas = 0; b->last_scale = -1;
    b->last_cup = -1; b->cup_flow = 0; b->still_t = 0;
    b->temp_pid.i_term = 0; b->temp_pid.primed = 0;
    b->flow_pid.i_term = 0; b->flow_pid.primed = 0;
    enter(b, BS_HEATING);
}

void brew_profile_abort(brew_profile_t *b) { enter(b, BS_IDLE); b->heater_cmd = b->pump_cmd = 0; }
void brew_profile_fault(brew_profile_t *b) { enter(b, BS_FAULT); b->heater_cmd = b->pump_cmd = 0; }

static double pour_target(const brew_profile_t *b, int idx)
{
    const brew_recipe_t *r = &b->recipe;
    double total = brew_recipe_water_g(r);
    double bloom = r->bloom_ratio * r->dose_g;
    return bloom + (total - bloom) * idx / r->pours;
}

void brew_profile_step(brew_profile_t *b, double temp_c, double scale_g, double cup_g, double dt)
{
    const brew_recipe_t *r = &b->recipe;

    /* measured flow: slope over a 250 ms window (the load cell is noisy),
     * then a light low-pass                                              */
    if (b->last_scale < 0) b->hist_n = 0;
    if (dt > 0) {
        const int W = (int)(sizeof(b->scale_hist) / sizeof(b->scale_hist[0]));
        if (b->hist_n == W) {
            double f = (scale_g - b->scale_hist[b->hist_idx]) / (W * dt);
            b->flow_meas += (f - b->flow_meas) * 0.3;
        }
        b->scale_hist[b->hist_idx] = scale_g;
        b->hist_idx = (b->hist_idx + 1) % W;
        if (b->hist_n < W) b->hist_n++;
    }
    b->last_scale = scale_g;
    if (b->last_cup >= 0 && dt > 0) b->cup_flow += ((cup_g - b->last_cup) / dt - b->cup_flow) * 0.1;
    b->last_cup = cup_g;

    b->state_t += dt;
    if (b->state >= BS_BLOOM_POUR && b->state <= BS_DRAWDOWN) b->brew_t += dt;

    b->flow_target = 0;
    switch (b->state) {
    case BS_IDLE: case BS_DONE: case BS_FAULT:
        break;
    case BS_HEATING:
        if (fabs(temp_c - r->temp_c) < 0.7) { if (b->state_t > 3.0) enter(b, BS_READY); }
        else b->state_t = 0;
        break;
    case BS_READY:
        if (b->auto_start) { b->target_g = r->bloom_ratio * r->dose_g; enter(b, BS_BLOOM_POUR); }
        break;
    case BS_BLOOM_POUR:
        b->target_g = r->bloom_ratio * r->dose_g;
        b->flow_target = r->pour_flow_gs;
        if (scale_g >= b->target_g - b->flow_meas * 0.12) enter(b, BS_BLOOM_WAIT);
        break;
    case BS_BLOOM_WAIT:
        if (b->state_t >= r->bloom_s) { b->pour_idx = 1; b->target_g = pour_target(b, 1); enter(b, BS_POUR); }
        break;
    case BS_POUR:
        b->target_g = pour_target(b, b->pour_idx);
        b->flow_target = r->pour_flow_gs;
        if (scale_g >= b->target_g - b->flow_meas * 0.12) {
            if (b->pour_idx >= r->pours) { b->still_t = 0; enter(b, BS_DRAWDOWN); }
            else enter(b, BS_PAUSE);
        }
        break;
    case BS_PAUSE:
        if (b->state_t >= r->pause_s) { b->pour_idx++; b->target_g = pour_target(b, b->pour_idx); enter(b, BS_POUR); }
        break;
    case BS_DRAWDOWN:
        if (b->cup_flow < 0.15) b->still_t += dt; else b->still_t = 0;
        if (b->still_t > 3.0 && b->state_t > 10.0) enter(b, BS_DONE);
        break;
    default: break;
    }

    /* actuators */
    if (b->state == BS_IDLE || b->state == BS_FAULT || b->state == BS_DONE) {
        b->heater_cmd = 0;
    } else {
        b->heater_cmd = brew_pid_step(&b->temp_pid, r->temp_c, temp_c, dt);
    }
    if (b->flow_target > 0) {
        double ff = b->flow_target / 8.0;  /* feed-forward from pump curve */
        b->pump_cmd = clampd(ff + brew_pid_step(&b->flow_pid, b->flow_target, b->flow_meas, dt), 0, 1);
    } else {
        b->pump_cmd = 0;
        b->flow_pid.i_term = 0;
    }
}

/* ============================================================ evaluation */
static const char *taste_names[TASTE__COUNT] = { "balanced", "sour", "bitter", "weak", "strong" };
const char *brew_taste_name(brew_taste_t t) { return (t >= 0 && t < TASTE__COUNT) ? taste_names[t] : "?"; }

int brew_taste_parse(const char *s, brew_taste_t *out)
{
    for (int i = 0; i < TASTE__COUNT; i++)
        if (s && strcasecmp(s, taste_names[i]) == 0) { *out = (brew_taste_t)i; return 1; }
    return 0;
}

brew_taste_t brew_predict_taste(double ey, double tds)
{
    /* SCA brewing control chart: ideal box EY 18-22 %, TDS 1.15-1.45 % */
    if (ey < 18.0) return TASTE_SOUR;
    if (ey > 22.0) return TASTE_BITTER;
    if (tds < 1.15) return TASTE_WEAK;
    if (tds > 1.45) return TASTE_STRONG;
    return TASTE_BALANCED;
}

/* ================================================================= coach */
#define G_LO 400.0
#define G_HI 1100.0
#define T_LO 85.0
#define T_HI 98.0
#define R_LO 13.0
#define R_HI 18.0

static void norm(const brew_recipe_t *r, double x[3])
{
    x[0] = (r->grind_um - G_LO) / (G_HI - G_LO);
    x[1] = (r->temp_c   - T_LO) / (T_HI - T_LO);
    x[2] = (r->ratio    - R_LO) / (R_HI - R_LO);
}

void brew_coach_init(brew_coach_t *c) { memset(c, 0, sizeof(*c)); }

void brew_coach_observe(brew_coach_t *c, const brew_recipe_t *r, double score)
{
    if (c->n == COACH_MAX_OBS) { /* drop oldest */
        memmove(c->x[0], c->x[1], sizeof(c->x[0]) * (COACH_MAX_OBS - 1));
        memmove(&c->y[0], &c->y[1], sizeof(c->y[0]) * (COACH_MAX_OBS - 1));
        c->n--;
    }
    norm(r, c->x[c->n]);
    c->y[c->n] = clampd(score, 1, 5);
    c->n++;
}

static double kern(const double a[3], const double b[3])
{
    const double l = 0.30;
    double d = 0;
    for (int i = 0; i < 3; i++) d += (a[i] - b[i]) * (a[i] - b[i]);
    return exp(-d / (2 * l * l));
}

/* GP posterior via Cholesky. n <= 32, so O(n^3) is trivial. */
static int gp_fit(const brew_coach_t *c, double L[COACH_MAX_OBS][COACH_MAX_OBS], double alpha[COACH_MAX_OBS])
{
    int n = c->n;
    const double noise = 0.25;
    for (int i = 0; i < n; i++)
        for (int j = 0; j <= i; j++) {
            double s = kern(c->x[i], c->x[j]) + (i == j ? noise : 0);
            for (int k = 0; k < j; k++) s -= L[i][k] * L[j][k];
            if (i == j) { if (s <= 0) return 0; L[i][i] = sqrt(s); }
            else L[i][j] = s / L[j][j];
        }
    double z[COACH_MAX_OBS];
    for (int i = 0; i < n; i++) {           /* L z = y - prior */
        double s = c->y[i] - 3.0;
        for (int k = 0; k < i; k++) s -= L[i][k] * z[k];
        z[i] = s / L[i][i];
    }
    for (int i = n - 1; i >= 0; i--) {      /* L^T alpha = z */
        double s = z[i];
        for (int k = i + 1; k < n; k++) s -= L[k][i] * alpha[k];
        alpha[i] = s / L[i][i];
    }
    return 1;
}

static void gp_predict(const brew_coach_t *c, double L[COACH_MAX_OBS][COACH_MAX_OBS], const double alpha[COACH_MAX_OBS],
                       const double x[3], double *mu, double *sd)
{
    int n = c->n;
    double kv[COACH_MAX_OBS], v[COACH_MAX_OBS];
    double m = 3.0;
    for (int i = 0; i < n; i++) { kv[i] = kern(x, c->x[i]); m += kv[i] * alpha[i]; }
    double var = 1.0;
    for (int i = 0; i < n; i++) {
        double s = kv[i];
        for (int k = 0; k < i; k++) s -= L[i][k] * v[k];
        v[i] = s / L[i][i];
        var -= v[i] * v[i];
    }
    *mu = m; *sd = var > 0 ? sqrt(var) : 0;
}

void brew_coach_advise(const brew_coach_t *c, const brew_recipe_t *last,
                       const brew_result_t *res, brew_taste_t felt, double score,
                       brew_advice_t *out)
{
    memset(out, 0, sizeof(*out));
    out->next = *last;

    /* 1. barista rules give the direction of change */
    double dg = 0, dt = 0, dr = 0;
    const char *why = "";
    switch (felt) {
    case TASTE_SOUR:   dg = -60; dt = +1.5; why = "Sour means under-extracted: grind finer and brew hotter."; break;
    case TASTE_BITTER: dg = +60; dt = -1.5; why = "Bitter means over-extracted: grind coarser and brew cooler."; break;
    case TASTE_WEAK:   dr = -1.0; if (res && res->ey_pct < 19) dg = -30;
                       why = "Weak means too little coffee per water: tighten the ratio."; break;
    case TASTE_STRONG: dr = +1.0; why = "Strong means too concentrated: open the ratio."; break;
    default:           why = "Balanced: small exploratory step to find your personal best."; break;
    }

    /* 2. the GP model of this drinker's scores refines the step size
     *    inside a trust region around the last recipe                  */
    double best_mu = 0, best_sd = 0, best_ucb = -1e9;
    double bg = dg, bt = dt, br = dr;
    double L[COACH_MAX_OBS][COACH_MAX_OBS];
    double alpha[COACH_MAX_OBS];
    int have_gp = c->n >= 2 && gp_fit(c, L, alpha);
    if (have_gp) {
        for (int ig = -3; ig <= 3; ig++)
        for (int it = -3; it <= 3; it++)
        for (int ir = -3; ir <= 3; ir++) {
            double cg = ig * 40.0, ct = it * 1.0, cr = ir * 0.5;
            /* respect the rule direction when the cup was off */
            if (dg * cg < 0 || dt * ct < 0 || dr * cr < 0) continue;
            brew_recipe_t cand = *last;
            cand.grind_um = clampd(last->grind_um + cg, G_LO, G_HI);
            cand.temp_c   = clampd(last->temp_c + ct, T_LO, T_HI);
            cand.ratio    = clampd(last->ratio + cr, R_LO, R_HI);
            double x[3], mu, sd;
            norm(&cand, x);
            gp_predict(c, L, alpha, x, &mu, &sd);
            /* rule prior: prefer candidates near the rule step */
            double dist = fabs(cg - dg) / 120.0 + fabs(ct - dt) / 3.0 + fabs(cr - dr) / 1.5;
            double ucb = mu + 0.5 * sd - 0.35 * dist;
            if (ucb > best_ucb) { best_ucb = ucb; best_mu = mu; best_sd = sd; bg = cg; bt = ct; br = cr; }
        }
    }

    out->next.grind_um = clampd(last->grind_um + bg, G_LO, G_HI);
    out->next.temp_c   = clampd(last->temp_c + bt, T_LO, T_HI);
    out->next.ratio    = clampd(last->ratio + br, R_LO, R_HI);
    out->d_grind_um = out->next.grind_um - last->grind_um;
    out->d_temp_c   = out->next.temp_c - last->temp_c;
    out->d_ratio    = out->next.ratio - last->ratio;
    out->expected_score = have_gp ? best_mu : score;
    out->uncertainty    = have_gp ? best_sd : 1.0;

    char meas[160] = "";
    if (res)
        snprintf(meas, sizeof(meas), " Measured: EY %.1f%%, TDS %.2f%%, %.0f s (model predicts %s).",
                 res->ey_pct, res->tds_pct, res->time_s, brew_taste_name(res->predicted));
    snprintf(out->advice, sizeof(out->advice),
             "%s%s Next: grind %.0f um (%+.0f), %.1f C (%+.1f), 1:%.1f (%+.1f).%s",
             why, meas, out->next.grind_um, out->d_grind_um, out->next.temp_c, out->d_temp_c,
             out->next.ratio, out->d_ratio,
             have_gp ? " Your taste model learned from previous cups shaped this step." : "");
}
