/* Host closed-loop simulation: prints a brew trace and the result. */
#include "../lib/brew.h"
#include <stdio.h>
#include <stdlib.h>
int main(int argc, char **argv)
{
    brew_recipe_t r; brew_recipe_default(&r);
    if (argc > 1) r.grind_um = atof(argv[1]);
    if (argc > 2) r.temp_c = atof(argv[2]);
    if (argc > 3) r.ratio = atof(argv[3]);
    double start_temp = argc > 4 ? atof(argv[4]) : 85;
    brew_plant_t p; brew_plant_init(&p, 700, r.dose_g, r.grind_um);
    p.kettle_temp_c = p.sensor_temp_c = start_temp;
    brew_profile_t b; brew_profile_init(&b, &r); brew_profile_start(&b);
    double dt = 0.01, t = 0, maxT = 0, maxOver = 0; brew_state_t last = -1;
    while (t < 900 && b.state != BS_DONE) {
        brew_profile_step(&b, p.sensor_temp_c, p.scale_g, p.cup_g, dt);
        p.heater_duty = b.heater_cmd; p.pump_duty = b.pump_cmd;
        brew_plant_step(&p, dt); t += dt;
        if (p.kettle_temp_c > maxT) maxT = p.kettle_temp_c;
        if (b.state >= BS_BLOOM_POUR && p.kettle_temp_c - r.temp_c > maxOver) maxOver = p.kettle_temp_c - r.temp_c;
        if (b.state != last) { printf("t=%6.1f %-10s temp=%.2f scale=%.1f cup=%.1f\n", t, brew_state_name(b.state), p.sensor_temp_c, p.scale_g, p.cup_g); last = b.state; }
    }
    double ey = brew_plant_ey_pct(&p), tds = brew_plant_tds_pct(&p);
    printf("DONE t=%.1f brew_t=%.1f poured=%.1f target=%.1f cup=%.1f EY=%.2f TDS=%.3f taste=%s maxT=%.2f overshoot_during_brew=%.2f\n",
           t, b.brew_t, p.pumped_g, brew_recipe_water_g(&r), p.cup_g, ey, tds, brew_taste_name(brew_predict_taste(ey, tds)), maxT, maxOver);
    return 0;
}
