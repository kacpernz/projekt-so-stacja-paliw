#include "common.h"
#include "ipc.h"
#include "logger.h"

#include <stdlib.h>

#define DRIVER_ARGC 7 /* nazwa programu + 6 argumentów */

static int parse_flag(const char *name, const char *arg)
{
    long value;

    if (parse_long(arg, 0, 1, &value) == -1)
        die_msg("%s: nieprawidłowa flaga '%s' (oczekiwano 0 lub 1)", name, arg);
    return (int)value;
}

static IpcResult read_sim_time(const StationState *state, int *out)
{
    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    *out = state->sim_minutes;
    return ipc_mutex_unlock(SEM_SHM_MUTEX);
}

int main(int argc, char **argv)
{
    StationState *state;
    FuelType fuel;
    VehicleType vehicle;
    DriverMode mode;
    int vip, bistro, early_leave, now;

    err_init("kierowca", ipc_detach);
    if (argc != DRIVER_ARGC)
        die_msg("użycie: kierowca <paliwo> <typ> <tryb> <vip> <bistro> <early_leave>");

    if (parse_fuel(argv[1], &fuel) == -1)
        die_msg("nieznane paliwo '%s' (E5|E10|B7|B10|LPG|CNG|LNG|H2|EV|NONE)", argv[1]);
    if (parse_vehicle(argv[2], &vehicle) == -1)
        die_msg("nieznany typ pojazdu '%s' (CAR|TRUCK|BUS)", argv[2]);
    if (parse_mode(argv[3], &mode) == -1)
        die_msg("nieznany tryb '%s' (TANK|CHARGE|SHOP)", argv[3]);

    vip = parse_flag("vip", argv[4]);
    bistro = parse_flag("bistro", argv[5]);
    early_leave = parse_flag("early_leave", argv[6]);

    /* NONE występuje tylko z SHOP, a EV tylko z CHARGE */
    if ((mode == MODE_SHOP) != (fuel == FUEL_NONE) ||
        (mode == MODE_CHARGE) != (fuel == FUEL_EV))
        die_msg("paliwo '%s' nie pasuje do trybu '%s'", argv[1], argv[3]);
    /* Klient sklepu nie zajmuje stanowiska, więc nie może go opuścić przed zapłatą */
    if (mode == MODE_SHOP && early_leave)
        die_msg("early_leave=1 nie ma sensu w trybie SHOP");

    /* Przed otwarciem logu: bez kierownika proces kończy się tutaj i nie tworzy logs/ */
    state = ipc_attach();
    log_open("KIEROWCA");
    log_set_sync(ipc_log_lock, ipc_log_unlock, NULL);

    if (read_sim_time(state, &now) == IPC_OK)
        log_event(now,
                  "start: paliwo=%s typ=%s tryb=%s vip=%d bistro=%d early_leave=%d",
                  argv[1], argv[2], argv[3], vip, bistro, early_leave);
    else
        log_event(LOG_NO_TIME, "zasoby IPC usunięte przed startem, koniec pracy");

    log_set_sync(NULL, NULL, NULL);
    log_close();
    ipc_detach();

    /* vehicle posłuży do wyboru stanowiska w Etapie 4; tu tylko walidacja */
    (void)vehicle;

    return EXIT_SUCCESS;
}
