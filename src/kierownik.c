#include "common.h"
#include "logger.h"

#include <stdlib.h>

int main(int argc, char **argv)
{
    SimConfig cfg;

    err_init("kierownik", NULL);
    parse_config(argc, argv, &cfg);

    log_open("KIEROWNIK");
    log_event(cfg.start_minutes,
              "start: max_kierowcow=%d ms_na_minute=%d przyjazdy_na_godzine=%d "
              "godzina_startu=%02d:%02d limit_pojazdow=%d no_ui=%d",
              cfg.max_drivers, cfg.ms_per_sim_min, cfg.arrivals_per_hour,
              cfg.start_minutes / 60, cfg.start_minutes % 60,
              cfg.total_drivers, cfg.no_ui);
    log_close();

    return EXIT_SUCCESS;
}
