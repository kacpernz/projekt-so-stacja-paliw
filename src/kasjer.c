#include "common.h"
#include "logger.h"

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    char role[16];
    long id;

    err_init("kasjer", NULL);
    if (argc != 2)
        die_msg("użycie: kasjer <id>, gdzie id = 1..%d", NUM_CASHIERS);
    if (parse_long(argv[1], 1, NUM_CASHIERS, &id) == -1)
        die_msg("nieprawidłowy numer kasy '%s' (oczekiwano 1..%d)",
                argv[1], NUM_CASHIERS);

    snprintf(role, sizeof(role), "KASJER%ld", id);
    log_open(role);
    log_event(LOG_NO_TIME, "start: kasa %ld", id);
    log_close();

    return EXIT_SUCCESS;
}
