#include "common.h"
#include "ipc.h"
#include "logger.h"

#include <signal.h>
#include <stdlib.h>

#define DRIVER_ARGC 7 /* nazwa programu + 6 argumentów */

/* Indeksy stanowisk specjalnych; 0..STATION_LPG mają też paliwa E5, E10, B7 i B10 */
enum { STATION_LPG = 6, STATION_HEAVY = 7, STATION_EV_FIRST = 8 };

/* Wynik wjazdu klienta SHOP na parking */
typedef enum { PARK_TAKEN = 0, PARK_QUEUED, PARK_REFUSED } ParkResult;

static volatile sig_atomic_t fire_requested = 0; /* Sygnał 4 */

static void handle_fire(int signo)
{
    (void)signo;
    fire_requested = 1;
}

static void set_action(int signo, const struct sigaction *sa, const char *what)
{
    if (sigaction(signo, sa, NULL) == -1)
        die_syscall(what);
}

/* Kierowca reaguje tylko na pożar: Sygnały 1-3 wykonuje Kasa 1 i budzi go semaforami,
 * a Ctrl+C trafia do całej grupy, której zamykaniem kieruje kierownik */
static void setup_signals(void)
{
    struct sigaction ignore = { .sa_handler = SIG_IGN };
    struct sigaction fire = { .sa_handler = handle_fire }; /* bez SA_RESTART */
    sigset_t empty;

    if (sigemptyset(&empty) == -1)
        die_syscall("sigemptyset");
    ignore.sa_mask = fire.sa_mask = empty;

    set_action(SIGINT, &ignore, "sigaction(SIGINT)");
    set_action(SIGTERM, &ignore, "sigaction(SIGTERM)");
    set_action(SIGUSR1, &ignore, "sigaction(SIGUSR1)");
    set_action(SIGUSR2, &ignore, "sigaction(SIGUSR2)");
    set_action(SIGRTMIN, &fire, "sigaction(SIGRTMIN)");

    /* exec() zachowuje maskę kierownika z zablokowanym SIGRTMIN. Odblokowanie dopiero
     * po rejestracji: pożar czekający od startu trafi do handlera, a nie zabije procesu */
    if (sigprocmask(SIG_SETMASK, &empty, NULL) == -1)
        die_syscall("sigprocmask(SIG_SETMASK)");
}

static int parse_flag(const char *name, const char *arg)
{
    long value;

    if (parse_long(arg, 0, 1, &value) == -1)
        die_msg("%s: nieprawidłowa flaga '%s' (oczekiwano 0 lub 1)", name, arg);
    return (int)value;
}

/* Czas do wpisu w logu; LOG_NO_TIME oznacza usunięte zasoby IPC */
static int log_time(const StationState *state)
{
    int now;

    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return LOG_NO_TIME;
    now = state->sim_minutes;
    if (ipc_mutex_unlock(SEM_SHM_MUTEX) != IPC_OK)
        return LOG_NO_TIME;
    return now;
}

/* Czy pojazd może tankować lub ładować na stanowisku 0..9, niezależnie od jego statusu */
static int station_fits(VehicleType vehicle, FuelType fuel, int station_idx)
{
    switch (fuel) {
    case FUEL_E5:
    case FUEL_E10:
        return station_idx <= STATION_LPG;
    case FUEL_B7:
    case FUEL_B10:
        return station_idx <= (vehicle == VEHICLE_CAR ? STATION_LPG : STATION_HEAVY);
    case FUEL_LPG:
        return station_idx == STATION_LPG;
    case FUEL_EV:
        return station_idx >= STATION_EV_FIRST;
    case FUEL_CNG:
    case FUEL_LNG:
    case FUEL_H2:
    case FUEL_NONE:
    case FUEL_COUNT:
        break;
    }
    return 0;
}

static int fuel_available(VehicleType vehicle, FuelType fuel)
{
    for (int i = 0; i < NUM_STATIONS; i++) {
        if (station_fits(vehicle, fuel, i))
            return 1;
    }
    return 0;
}

/* Odjazd pojazdu, którego paliwa stacja nie ma. Po Sygnale 3 powodem jest zamknięcie stacji,
 * więc licznik odrzuconych się nie zmienia; IPC_INTR oznacza pożar, stan też bez zmian */
static IpcResult reject_fuel(StationState *state, const char *fuel_name)
{
    IpcResult rc;
    int now, closing;

    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    /* Czekanie na muteks ponawia się po EINTR, więc pożar mógł przyjść w jego trakcie */
    if (fire_requested)
        return ipc_mutex_unlock(SEM_SHM_MUTEX) == IPC_OK ? IPC_INTR : IPC_REMOVED;
    now = state->sim_minutes;
    closing = state->station_closing;
    if (!closing)
        state->total_rejected_fuel++;
    rc = ipc_mutex_unlock(SEM_SHM_MUTEX);

    /* Także po usunięciu IPC, żeby liczba wpisów zgadzała się z total_rejected_fuel */
    if (closing)
        log_event(now, "odjazd bez obsługi: stacja jest zamykana (Sygnał 3)");
    else
        log_event(now, "odjazd bez obsługi: paliwo %s jest niedostępne na stacji", fuel_name);
    return rc;
}

/* P na semaforze pass-the-baton, ponawiane po każdym sygnale poza pożarem (IPC_INTR) */
static IpcResult wait_for_turn(int sem_num)
{
    IpcResult rc = IPC_INTR;

    while (rc == IPC_INTR && !fire_requested)
        rc = ipc_sem_wait(sem_num);
    return rc;
}

/* Oddaje miejsce parkingowe: najpierw kierowcom po tankowaniu, potem klientom SHOP.
 * Wymaga SEM_SHM_MUTEX */
static IpcResult release_parking(StationState *state)
{
    if (state->park_wait_prio > 0) {
        state->park_wait_prio--;
        return ipc_sem_post(SEM_PARK_PRIO, 1);
    }
    if (state->park_wait_norm > 0) {
        state->park_wait_norm--;
        state->park_granted_norm++;
        return ipc_sem_post(SEM_PARK_NORM, 1);
    }
    state->parking_free++;
    return IPC_OK;
}

/* Zajmuje wolne miejsce albo ustawia klienta SHOP w zwykłej kolejce (PARK_QUEUED).
 * IPC_INTR oznacza pożar, po którym stan się nie zmienia */
static IpcResult request_parking(StationState *state, ParkResult *result, int *now)
{
    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    if (fire_requested)
        return ipc_mutex_unlock(SEM_SHM_MUTEX) == IPC_OK ? IPC_INTR : IPC_REMOVED;
    *now = state->sim_minutes;
    if (state->station_closing) {
        *result = PARK_REFUSED;
    } else if (state->parking_free > 0) {
        /* Nikogo tu nie wyprzedza: zwalniane miejsce trafia najpierw do czekających */
        state->parking_free--;
        *result = PARK_TAKEN;
    } else {
        state->park_wait_norm++;
        *result = PARK_QUEUED;
    }
    return ipc_mutex_unlock(SEM_SHM_MUTEX);
}

/* Po obudzeniu z SEM_PARK_NORM: przejmuje przekazane miejsce albo odjeżdża po Sygnale 3.
 * park_wait_norm zmniejszył już budzący. IPC_INTR oznacza pożar, stan bez zmian */
static IpcResult accept_parking(StationState *state, ParkResult *result, int *now)
{
    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    if (fire_requested)
        return ipc_mutex_unlock(SEM_SHM_MUTEX) == IPC_OK ? IPC_INTR : IPC_REMOVED;
    *now = state->sim_minutes;
    *result = PARK_REFUSED;
    /* Bez przekazanego miejsca obudził go Sygnał 3, więc nie ma czego oddawać */
    if (state->park_granted_norm > 0) {
        state->park_granted_norm--;
        if (!state->station_closing)
            *result = PARK_TAKEN;
        else if (release_parking(state) != IPC_OK)
            return IPC_REMOVED;
    }
    return ipc_mutex_unlock(SEM_SHM_MUTEX);
}

/* Odjazd z parkingu; IPC_INTR oznacza pożar, po którym miejsce zostaje zajęte */
static IpcResult leave_parking(StationState *state)
{
    int now;

    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    if (fire_requested)
        return ipc_mutex_unlock(SEM_SHM_MUTEX) == IPC_OK ? IPC_INTR : IPC_REMOVED;
    now = state->sim_minutes;
    if (release_parking(state) != IPC_OK || ipc_mutex_unlock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    log_event(now, "odjazd: miejsce parkingowe zwolnione");
    return IPC_OK;
}

/* Wizyta klienta SHOP; wynik inny niż IPC_OK oznacza ewakuację */
static IpcResult visit_shop(StationState *state)
{
    ParkResult result;
    IpcResult rc;
    int now;

    rc = request_parking(state, &result, &now);
    if (rc == IPC_OK && result == PARK_QUEUED) {
        log_event(now, "parking pełny: czeka na miejsce w zwykłej kolejce");
        rc = wait_for_turn(SEM_PARK_NORM);
        if (rc == IPC_OK)
            rc = accept_parking(state, &result, &now);
    }
    if (rc != IPC_OK)
        return rc;
    if (result == PARK_REFUSED) {
        log_event(now, "odjazd bez obsługi: stacja jest zamykana (Sygnał 3)");
        return IPC_OK;
    }
    log_event(now, "zaparkowano: klient sklepu zajął miejsce parkingowe");
    /* Tymczasowo bez zakupów: wizytę w Kasie 1 doda krok 4.5 */
    return leave_parking(state);
}

int main(int argc, char **argv)
{
    StationState *state;
    FuelType fuel;
    VehicleType vehicle;
    DriverMode mode;
    IpcResult rc = IPC_OK;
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
    if (mode == MODE_SHOP && !bistro)
        die_msg("tryb SHOP wymaga bistro=1");

    /* Przed ipc_attach(), żeby pożar z chwili startu skończył się ewakuacją */
    setup_signals();

    /* Przed otwarciem logu: bez kierownika proces kończy się tutaj i nie tworzy logs/ */
    state = ipc_attach();
    log_open("KIEROWCA");
    log_set_sync(ipc_log_lock, ipc_log_unlock, NULL);

    now = log_time(state);
    log_event(now, "start: paliwo=%s typ=%s tryb=%s vip=%d bistro=%d early_leave=%d",
              argv[1], argv[2], argv[3], vip, bistro, early_leave);

    if (fire_requested || now == LOG_NO_TIME)
        rc = fire_requested ? IPC_INTR : IPC_REMOVED;
    else if (mode == MODE_SHOP)
        rc = visit_shop(state);
    else if (!fuel_available(vehicle, fuel))
        rc = reject_fuel(state, argv[1]);

    /* Ewakuowany kierowca niczego nie zwalnia i nie zmienia już StationState */
    if (rc != IPC_OK)
        log_event(log_time(state), "ewakuacja: %s, koniec pracy kierowcy",
                  fire_requested ? "pożar (Sygnał 4)" : "zasoby IPC usunięte");

    log_set_sync(NULL, NULL, NULL);
    log_close();
    ipc_detach();

    return EXIT_SUCCESS;
}
