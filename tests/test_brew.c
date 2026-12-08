/* Host unit tests for the portable core. Run: make test */
#include "../lib/brew.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

typedef struct { double ey, tds, poured, brew_t, max_dev; brew_state_t end; } run_t;

static run_t brew(brew_recipe_t r, double start_temp)
{
    run_t o = {0};
    brew_plant_t p; brew_plant_init(&p, 700, r.dose_g, r.grind_um);
    p.kettle_temp_c = p.sensor_temp_c = start_temp;
    brew_profile_t b; brew_profile_init(&b, &r); brew_profile_start(&b);
    for (double t = 0; t < 1200 && b.state != BS_DONE; t += 0.01) {
        brew_profile_step(&b, p.sensor_temp_c, p.scale_g, p.cup_g, 0.01);
        p.heater_duty = b.heater_cmd; p.pump_duty = b.pump_cmd;
        brew_plant_step(&p, 0.01);
        if (b.state >= BS_BLOOM_POUR && fabs(p.kettle_temp_c - r.temp_c) > o.max_dev) o.max_dev = fabs(p.kettle_temp_c - r.temp_c);
    }
    o.ey = brew_plant_ey_pct(&p); o.tds = brew_plant_tds_pct(&p); o.poured = p.pumped_g; o.brew_t = b.brew_t; o.end = b.state;
    return o;
}

int main(void)
{
    brew_recipe_t r; brew_recipe_default(&r);
    const char *why;
    CHECK(brew_recipe_validate(&r, &why), "default recipe valid");
    brew_recipe_t bad = r; bad.temp_c = 120;
    CHECK(!brew_recipe_validate(&bad, &why) && why, "120 C rejected");

    /* closed loop from a cold kettle */
    run_t a = brew(r, 22);
    CHECK(a.end == BS_DONE, "brew finishes");
    CHECK(fabs(a.poured - 240) < 2.0, "poured %.1f g, want 240 +-2", a.poured);
    CHECK(a.max_dev < 0.5, "temperature within 0.5 C during brew, got %.2f", a.max_dev);
    CHECK(brew_predict_taste(a.ey, a.tds) == TASTE_BALANCED, "default recipe balanced (EY %.1f TDS %.2f)", a.ey, a.tds);

    /* physics sanity: finer/hotter extracts more */
    brew_recipe_t fine = r; fine.grind_um = 500;
    brew_recipe_t coarse = r; coarse.grind_um = 950;
    run_t f = brew(fine, 85), c = brew(coarse, 85);
    CHECK(f.ey > a.ey && a.ey > c.ey, "EY ordering fine %.1f > mid %.1f > coarse %.1f", f.ey, a.ey, c.ey);
    CHECK(brew_predict_taste(c.ey, c.tds) == TASTE_SOUR, "coarse is sour");
    CHECK(f.brew_t > c.brew_t, "fine drains slower");

    /* coach: rules give direction */
    brew_coach_t coach; brew_coach_init(&coach);
    brew_advice_t adv;
    brew_result_t res = { c.ey, c.tds, c.brew_t, TASTE_SOUR };
    brew_coach_advise(&coach, &coarse, &res, TASTE_SOUR, 2, &adv);
    CHECK(adv.d_grind_um < 0 && adv.d_temp_c > 0, "sour -> finer + hotter");
    brew_coach_advise(&coach, &fine, NULL, TASTE_BITTER, 2, &adv);
    CHECK(adv.d_grind_um > 0 && adv.d_temp_c < 0, "bitter -> coarser + cooler");
    brew_coach_advise(&coach, &r, NULL, TASTE_WEAK, 3, &adv);
    CHECK(adv.d_ratio < 0, "weak -> tighter ratio");
    brew_coach_advise(&coach, &r, NULL, TASTE_STRONG, 3, &adv);
    CHECK(adv.d_ratio > 0, "strong -> wider ratio");
    CHECK(strlen(adv.advice) > 20, "advice text present");

    /* coach: GP learns a drinker who likes ~94 C and 600 um */
    for (int i = 0; i < 12; i++) {
        brew_recipe_t t = r;
        t.grind_um = 450 + (i % 4) * 150;
        t.temp_c   = 88 + (i % 3) * 3;
        double s = 5 - fabs(t.grind_um - 600) / 150 - fabs(t.temp_c - 94) / 3;
        brew_coach_observe(&coach, &t, s);
    }
    brew_recipe_t start = r; start.grind_um = 800; start.temp_c = 91;
    brew_coach_advise(&coach, &start, NULL, TASTE_BALANCED, 3, &adv);
    CHECK(adv.d_grind_um < 0 && adv.d_temp_c > 0, "GP moves towards preferred region (dg %.0f dt %.1f)", adv.d_grind_um, adv.d_temp_c);
    CHECK(adv.uncertainty < 1.0, "GP gives uncertainty");

    brew_taste_t tt;
    CHECK(brew_taste_parse("Sour", &tt) && tt == TASTE_SOUR, "parse taste");
    CHECK(!brew_taste_parse("salty", &tt), "unknown taste rejected");

    printf("%d/%d checks passed\n", checks - fails, checks);
    return fails ? 1 : 0;
}
