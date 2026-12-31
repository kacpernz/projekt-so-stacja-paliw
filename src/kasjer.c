#include "common.h"
#include "ipc.h"
#include "logger.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>

typedef enum { CMD_NONE = 0, CMD_CLOSE, CMD_OPEN } StationCommand;

static volatile sig_atomic_t fire_requested = 0;    /* Sygnał 4 */
static volatile sig_atomic_t closing_requested = 0; /* Sygnał 3 */
/* Sygnały 1 i 2: ostatnie nieodebrane polecenie (StationCommand) dla każdego stanowiska */
static volatile sig_atomic_t station_commands[NUM_STATIONS];

static void handle_fire(int signo)
{
    (void)signo;
    fire_requested = 1;
}

static void handle_closing(int signo)
{
    (void)signo;
    closing_requested = 1;
}

/* Numer stanowiska niesie tylko sigqueue(); zwykły kill() jest pomijany */
static void handle_station(int signo, siginfo_t *info, void *context)
{
    int id;

    (void)context;
    if (info->si_code != SI_QUEUE)
        return;
    id = info->si_value.sival_int;
    if (id < 1 || id > NUM_STATIONS)
        return;
    station_commands[id - 1] = signo == SIGUSR1 ? CMD_CLOSE : CMD_OPEN;
}

static void set_action(int signo, const struct sigaction *sa, const char *what)
{
    if (sigaction(signo, sa, NULL) == -1)
        die_syscall(what);
}

/* Sygnały 1-3 obsługuje tylko Kasa 1. Handlery bez SA_RESTART, żeby przerywały blokowanie */
static void setup_signals(int cashier_idx)
{
    struct sigaction ignore = { .sa_handler = SIG_IGN };
    struct sigaction fire = { .sa_handler = handle_fire };
    struct sigaction closing = { .sa_handler = handle_closing };
    struct sigaction station = { .sa_sigaction = handle_station, .sa_flags = SA_SIGINFO };
    int is_main = cashier_idx == 0;
    sigset_t empty;

    if (sigemptyset(&empty) == -1)
        die_syscall("sigemptyset");
    ignore.sa_mask = fire.sa_mask = closing.sa_mask = station.sa_mask = empty;
    /* Zagnieżdżony handler zapisałby nowsze polecenie, a przerwany nadpisałby je starszym */
    if (sigaddset(&station.sa_mask, SIGUSR1) == -1 ||
        sigaddset(&station.sa_mask, SIGUSR2) == -1)
        die_syscall("sigaddset");

    /* Ctrl+C trafia do całej grupy, a zamykaniem kieruje kierownik */
    set_action(SIGINT, &ignore, "sigaction(SIGINT)");
    set_action(SIGRTMIN, &fire, "sigaction(SIGRTMIN)");
    set_action(SIGTERM, is_main ? &closing : &ignore, "sigaction(SIGTERM)");
    set_action(SIGUSR1, is_main ? &station : &ignore, "sigaction(SIGUSR1)");
    set_action(SIGUSR2, is_main ? &station : &ignore, "sigaction(SIGUSR2)");

    /* exec() zachowuje maskę kierownika z zablokowanym SIGTERM. Odblokowanie dopiero
     * po rejestracji: sygnał czekający od startu trafi do handlera, a nie zabije kasy */
    if (sigprocmask(SIG_SETMASK, &empty, NULL) == -1)
        die_syscall("sigprocmask(SIG_SETMASK)");
}

/* Przenosi polecenia do out i zeruje tablicę; zwraca ich liczbę. Bez blokady sygnałów
 * polecenie nadane między odczytem a zerowaniem by zginęło */
static int take_station_commands(StationCommand out[NUM_STATIONS])
{
    sigset_t block, old;
    int count = 0;

    if (sigemptyset(&block) == -1)
        die_syscall("sigemptyset");
    if (sigaddset(&block, SIGUSR1) == -1 || sigaddset(&block, SIGUSR2) == -1)
        die_syscall("sigaddset");

    if (sigprocmask(SIG_BLOCK, &block, &old) == -1)
        die_syscall("sigprocmask(SIG_BLOCK)");
    for (int i = 0; i < NUM_STATIONS; i++) {
        out[i] = (StationCommand)station_commands[i];
        station_commands[i] = CMD_NONE;
        count += out[i] != CMD_NONE;
    }
    if (sigprocmask(SIG_SETMASK, &old, NULL) == -1)
        die_syscall("sigprocmask(SIG_SETMASK)");
    return count;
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
    StationCommand commands[NUM_STATIONS];
    StationState *state;
    char role[16];
    long id;
    int now, command_count;

    err_init("kasjer", ipc_detach);
    if (argc != 2)
        die_msg("użycie: kasjer <id>, gdzie id = 1..%d", NUM_CASHIERS);
    if (parse_long(argv[1], 1, NUM_CASHIERS, &id) == -1)
        die_msg("nieprawidłowy numer kasy '%s' (oczekiwano 1..%d)",
                argv[1], NUM_CASHIERS);

    /* Jak najwcześniej: domyślna reakcja na SIGRTMIN i SIGUSR1/2 zabiłaby proces */
    setup_signals((int)id - 1);

    /* Przed otwarciem logu: bez kierownika proces kończy się tutaj i nie tworzy logs/ */
    state = ipc_attach();
    snprintf(role, sizeof(role), "KASJER%ld", id);
    log_open(role);
    log_set_sync(ipc_log_lock, ipc_log_unlock, NULL);

    if (read_sim_time(state, &now) == IPC_OK)
        log_event(now, "start: kasa %ld", id);
    else
        log_event(LOG_NO_TIME, "zasoby IPC usunięte przed startem, koniec pracy");

    /* Tymczasowo jeden odczyt: w kroku 3.3 zastąpi go pętla główna */
    command_count = take_station_commands(commands);
    log_event(LOG_NO_TIME, "sygnały odebrane przy starcie: pożar=%d zamknięcie=%d polecenia=%d",
              (int)fire_requested, (int)closing_requested, command_count);

    log_set_sync(NULL, NULL, NULL);
    log_close();
    ipc_detach();

    return EXIT_SUCCESS;
}
