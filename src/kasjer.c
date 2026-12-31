#include "common.h"
#include "ipc.h"
#include "logger.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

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

/* Czas do wpisu w logu; po usunięciu IPC nieznany (wykryje to następna operacja) */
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

/* Wpisuje kasę do pamięci dzielonej i zgłasza jej gotowość kierownikowi */
static IpcResult register_cashier(StationState *state, int cashier_idx)
{
    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    state->cashiers[cashier_idx].pid = getpid();
    /* Stanu Kas 2 i 3 nie wolno nadpisać: ktoś mógł je już otworzyć */
    if (cashier_idx == 0)
        state->cashiers[cashier_idx].status = CS_OPEN;
    if (ipc_mutex_unlock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    return ipc_sem_post(SEM_READY, 1);
}

static IpcResult read_status(const StationState *state, int cashier_idx, CashierStatus *out)
{
    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    *out = state->cashiers[cashier_idx].status;
    return ipc_mutex_unlock(SEM_SHM_MUTEX);
}

/* Tymczasowo tylko wpis w logu: polecenia wykona krok 3.6 */
static void handle_station_commands(const StationState *state)
{
    StationCommand commands[NUM_STATIONS];

    if (take_station_commands(commands) == 0)
        return;
    for (int i = 0; i < NUM_STATIONS; i++) {
        if (commands[i] != CMD_NONE)
            log_event(log_time(state), "odebrano polecenie: %s stanowisko %d",
                      commands[i] == CMD_CLOSE ? "zamknij" : "otwórz", i + 1);
    }
}

/* Pętla główna; wraca dopiero przy pożarze lub po usunięciu IPC. Sygnał, który trafi między
 * sprawdzenie flagi a zaśnięcie, nie zginie: kierownik wysyła po nim komunikat wewnętrzny,
 * a przy pożarze usuwa semafory i kolejki */
static void run_cashier(const StationState *state, int cashier_idx)
{
    while (!fire_requested) {
        CashierStatus status;
        CashierMsg msg;
        IpcResult rc;

        if (cashier_idx == 0)
            handle_station_commands(state);
        if (read_status(state, cashier_idx, &status) != IPC_OK)
            return;
        /* Czekanie na muteks ponawia się po EINTR, więc pożar mógł przyjść w jego trakcie */
        if (fire_requested)
            return;

        if (status == CS_CLOSED) {
            /* Pobudka mogła zostać z wcześniejszego otwarcia, więc decyduje ponowny odczyt stanu */
            if (ipc_sem_wait(SEM_CASHIER_WAKE_BASE + cashier_idx) == IPC_REMOVED)
                return;
            continue;
        }

        rc = ipc_recv_cashier(cashier_idx, &msg);
        if (rc == IPC_REMOVED)
            return;
        if (rc == IPC_INTR || fire_requested || msg.mtype == MSG_TYPE_INTERNAL)
            continue;
        /* Tymczasowo tylko wpis w logu: obsługa klienta w kroku 3.4 */
        log_event(log_time(state), "odebrano klienta pid=%ld", (long)msg.driver_pid);
    }
}

int main(int argc, char **argv)
{
    StationState *state;
    char role[16];
    long id;
    int cashier_idx;

    err_init("kasjer", ipc_detach);
    if (argc != 2)
        die_msg("użycie: kasjer <id>, gdzie id = 1..%d", NUM_CASHIERS);
    if (parse_long(argv[1], 1, NUM_CASHIERS, &id) == -1)
        die_msg("nieprawidłowy numer kasy '%s' (oczekiwano 1..%d)",
                argv[1], NUM_CASHIERS);
    cashier_idx = (int)id - 1;

    /* Jak najwcześniej: domyślna reakcja na SIGRTMIN i SIGUSR1/2 zabiłaby proces */
    setup_signals(cashier_idx);

    /* Przed otwarciem logu: bez kierownika proces kończy się tutaj i nie tworzy logs/ */
    state = ipc_attach();
    snprintf(role, sizeof(role), "KASJER%ld", id);
    log_open(role);
    log_set_sync(ipc_log_lock, ipc_log_unlock, NULL);
    log_event(log_time(state), "start: kasa %ld", id);

    if (!fire_requested && register_cashier(state, cashier_idx) == IPC_OK)
        run_cashier(state, cashier_idx);

    /* Od tej chwili kasa nie zmienia już StationState */
    log_event(log_time(state), "ewakuacja: %s, koniec pracy kasy %ld",
              fire_requested ? "pożar (Sygnał 4)" : "zasoby IPC usunięte", id);

    log_set_sync(NULL, NULL, NULL);
    log_close();
    ipc_detach();

    return EXIT_SUCCESS;
}
