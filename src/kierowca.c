#include "common.h"
#include "ipc.h"
#include "logger.h"

#include <signal.h>
#include <stdlib.h>

#define DRIVER_ARGC 7 /* nazwa programu + 6 argumentów */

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

    /* Przed ipc_attach(), żeby pożar z chwili startu skończył się ewakuacją */
    setup_signals();

    /* Przed otwarciem logu: bez kierownika proces kończy się tutaj i nie tworzy logs/ */
    state = ipc_attach();
    log_open("KIEROWCA");
    log_set_sync(ipc_log_lock, ipc_log_unlock, NULL);

    now = log_time(state);
    log_event(now, "start: paliwo=%s typ=%s tryb=%s vip=%d bistro=%d early_leave=%d",
              argv[1], argv[2], argv[3], vip, bistro, early_leave);

    /* Ewakuowany kierowca niczego nie zwalnia i nie zmienia już StationState */
    if (fire_requested || now == LOG_NO_TIME)
        log_event(log_time(state), "ewakuacja: %s, koniec pracy kierowcy",
                  fire_requested ? "pożar (Sygnał 4)" : "zasoby IPC usunięte");

    log_set_sync(NULL, NULL, NULL);
    log_close();
    ipc_detach();

    /* vehicle posłuży do wyboru stanowiska w Etapie 4; tu tylko walidacja */
    (void)vehicle;

    return EXIT_SUCCESS;
}
