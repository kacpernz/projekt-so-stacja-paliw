#include "common.h"
#include "ipc.h"
#include "logger.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

/* Czas obsługi klienta w minutach symulacji; zakupy w bistro wydłużają go o drugie losowanie */
#define SERVICE_MIN_MINUTES 1
#define SERVICE_MAX_MINUTES 2

#define NSEC_PER_SEC 1000000000L

typedef enum { CMD_NONE = 0, CMD_CLOSE, CMD_OPEN } StationCommand;

/* Stan kas w chwili decyzji o otwarciu lub zamknięciu, do wpisu w logu */
typedef struct {
    int now;
    int clients;    /* K: suma wszystkich kolejek */
    int open_count; /* N: liczba kas CS_OPEN */
    int longest_queue;
} CashierLoad;

/* Wynik księgowania zapłaty, do wpisu w logu */
typedef struct {
    int now;
    int booked;  /* 1 = klient doliczony do total_served, nawet gdy zaraz potem usunięto IPC */
    int cleared; /* 1 = licznik stanowiska wyzerowany */
} Payment;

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

/* Wpisuje kasę do pamięci dzielonej i zgłasza jej gotowość kierownikowi;
 * IPC_INTR oznacza pożar, po którym stan się nie zmienia */
static IpcResult register_cashier(StationState *state, int cashier_idx)
{
    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    if (fire_requested)
        return ipc_mutex_unlock(SEM_SHM_MUTEX) == IPC_OK ? IPC_INTR : IPC_REMOVED;
    state->cashiers[cashier_idx].pid = getpid();
    /* Stanu Kas 2 i 3 nie wolno nadpisać: ktoś mógł je już otworzyć */
    if (cashier_idx == 0)
        state->cashiers[cashier_idx].status = CS_OPEN;
    if (ipc_mutex_unlock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    return ipc_sem_post(SEM_READY, 1);
}

/* Wymaga SEM_SHM_MUTEX */
static CashierLoad read_load(const StationState *state)
{
    CashierLoad load = { .now = state->sim_minutes };

    for (int i = 0; i < NUM_CASHIERS; i++) {
        const CashierSlot *slot = &state->cashiers[i];

        load.clients += slot->queue_len;
        load.open_count += slot->status == CS_OPEN;
        if (slot->queue_len > load.longest_queue)
            load.longest_queue = slot->queue_len;
    }
    return load;
}

/* Po Sygnale 3 stację opuścił ostatni kierowca. Wymaga SEM_SHM_MUTEX */
static int work_finished(const StationState *state)
{
    return state->station_closing && state->active_drivers == 0;
}

/* Otwiera lub zamyka najwyżej jedną kasę; IPC_INTR oznacza pożar, po którym stan się nie zmienia */
static IpcResult adjust_cashiers(StationState *state, int cashier_idx)
{
    CashierLoad load;
    int opened, closing = -1, min_open;

    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    if (fire_requested)
        return ipc_mutex_unlock(SEM_SHM_MUTEX) == IPC_OK ? IPC_INTR : IPC_REMOVED;
    /* Kasy właśnie kończą pracę, więc nie ma po co otwierać następnej za już zakończoną */
    if (work_finished(state))
        return ipc_mutex_unlock(SEM_SHM_MUTEX);
    load = read_load(state);
    if (ipc_open_cashier(state, &opened) != IPC_OK)
        return IPC_REMOVED;
    if (opened == -1)
        closing = ipc_close_cashier(state);
    if (ipc_mutex_unlock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;

    min_open = ipc_min_open_cashiers(load.now);
    if (opened != -1 && load.open_count < min_open)
        log_event(load.now, "otwarcie kasy %d: za mało czynnych kas (minimum %d), K=%d N=%d",
                  opened + 1, min_open, load.clients, load.open_count);
    else if (opened != -1)
        log_event(load.now, "otwarcie kasy %d: za długa kolejka (%d osób), K=%d N=%d",
                  opened + 1, load.longest_queue, load.clients, load.open_count);
    if (closing == -1)
        return IPC_OK;

    log_event(load.now, "zamykanie kasy %d: za mało klientów, K=%d N=%d",
              closing + 1, load.clients, load.open_count);
    /* Inna kasa może spać na pustej kolejce i sama nie zauważyłaby CS_CLOSING */
    return closing == cashier_idx ? IPC_OK : ipc_notify_cashier(closing);
}

/* Odczytuje stan kasy, a zamykaną kasę bez klientów przełącza w CS_CLOSED. queue_len obejmuje
 * też komunikaty w drodze, więc nikt, kto już wybrał tę kasę, nie zostanie bez obsługi.
 * *finished = 1, gdy stacja jest zamknięta i pusta: kasa jest już wypisana i ma się zakończyć */
static IpcResult update_status(StationState *state, int cashier_idx, CashierStatus *out,
                               int *finished)
{
    CashierSlot *slot = &state->cashiers[cashier_idx];
    CashierLoad load;
    int closed, served;

    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    *finished = !fire_requested && work_finished(state);
    closed = !fire_requested && !*finished &&
             slot->status == CS_CLOSING && slot->queue_len == 0;
    if (closed || *finished)
        slot->status = CS_CLOSED;
    if (*finished)
        slot->pid = 0;
    *out = slot->status;
    served = slot->served_count;
    load = read_load(state);
    if (ipc_mutex_unlock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;

    if (closed)
        log_event(load.now, "kasa %d zamknięta: kolejka obsłużona, K=%d N=%d",
                  cashier_idx + 1, load.clients, load.open_count);
    if (*finished)
        log_event(load.now, "koniec pracy kasy %d: stacja zamknięta i pusta, obsłużeni klienci=%d",
                  cashier_idx + 1, served);
    return IPC_OK;
}

/* Zamyka stanowisko i budzi czekających na wjazd oraz na licznik, żeby wybrali inne.
 * Tankowania w toku nie rusza. Wymaga SEM_SHM_MUTEX */
static IpcResult close_station(StationState *state, int station_idx)
{
    StationSlot *station = &state->stations[station_idx];

    station->status = ST_CLOSED;
    /* V w tej samej sekcji co zerowanie liczników: każde czekanie dostaje jedno podniesienie */
    if (ipc_sem_post(SEM_STATION_QUEUE_BASE + station_idx, station->waiting_bay) != IPC_OK)
        return IPC_REMOVED;
    station->waiting_bay = 0;
    if (station->waiting_meter == 0)
        return IPC_OK;
    station->waiting_meter = 0;
    return ipc_sem_post(SEM_STATION_METER_BASE + station_idx, 1);
}

/* Sygnał 1; IPC_INTR oznacza pożar, po którym stan stacji zostaje bez zmian */
static IpcResult execute_close(StationState *state, int station_idx)
{
    StationSlot before;
    int now;

    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    if (fire_requested)
        return ipc_mutex_unlock(SEM_SHM_MUTEX) == IPC_OK ? IPC_INTR : IPC_REMOVED;
    now = state->sim_minutes;
    before = state->stations[station_idx];
    if (before.status == ST_OPEN && close_station(state, station_idx) != IPC_OK)
        return IPC_REMOVED;
    if (ipc_mutex_unlock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;

    if (before.status == ST_OPEN)
        log_event(now, "Sygnał 1: stanowisko %d zamknięte, obudzeni: w kolejce=%d przy liczniku=%d",
                  station_idx + 1, before.waiting_bay, before.waiting_meter);
    else
        log_event(now, "Sygnał 1: stanowisko %d było już zamknięte, bez zmian", station_idx + 1);
    return IPC_OK;
}

/* Sygnał 2; IPC_INTR oznacza pożar, po którym stan stacji zostaje bez zmian */
static IpcResult execute_open(StationState *state, int station_idx)
{
    StationStatus before;
    int now, rejected;

    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    if (fire_requested)
        return ipc_mutex_unlock(SEM_SHM_MUTEX) == IPC_OK ? IPC_INTR : IPC_REMOVED;
    now = state->sim_minutes;
    before = state->stations[station_idx].status;
    /* Sygnał 3 mógł już przyjść, ale nie zostać jeszcze wykonany */
    rejected = state->station_closing || closing_requested;
    if (!rejected)
        state->stations[station_idx].status = ST_OPEN;
    if (ipc_mutex_unlock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;

    if (rejected)
        log_event(now, "Sygnał 2: otwarcie stanowiska %d odrzucone, trwa zamykanie stacji",
                  station_idx + 1);
    else if (before == ST_CLOSED)
        log_event(now, "Sygnał 2: stanowisko %d otwarte", station_idx + 1);
    else
        log_event(now, "Sygnał 2: stanowisko %d było już otwarte, bez zmian", station_idx + 1);
    return IPC_OK;
}

/* Budzi Kasy 2 i 3 bez względu na to, czy śpią na semaforze, czy na pustej kolejce */
static IpcResult wake_other_cashiers(void)
{
    for (int i = 1; i < NUM_CASHIERS; i++) {
        if (ipc_sem_post(SEM_CASHIER_WAKE_BASE + i, 1) != IPC_OK ||
            ipc_notify_cashier(i) != IPC_OK)
            return IPC_REMOVED;
    }
    return IPC_OK;
}

/* Sygnał 3; IPC_INTR oznacza pożar, po którym stan stacji zostaje bez zmian */
static IpcResult execute_station_closing(StationState *state)
{
    int now, repeated, drivers, bay = 0, meter = 0, parking = 0;

    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    if (fire_requested)
        return ipc_mutex_unlock(SEM_SHM_MUTEX) == IPC_OK ? IPC_INTR : IPC_REMOVED;
    now = state->sim_minutes;
    drivers = state->active_drivers;
    repeated = state->station_closing;
    if (!repeated) {
        state->station_closing = 1;
        for (int i = 0; i < NUM_STATIONS; i++) {
            bay += state->stations[i].waiting_bay;
            meter += state->stations[i].waiting_meter;
            if (close_station(state, i) != IPC_OK)
                return IPC_REMOVED;
        }
        /* Bez SEM_PARK_PRIO: tam czekają kierowcy po tankowaniu, którzy muszą jeszcze zapłacić */
        parking = state->park_wait_norm;
        if (ipc_sem_post(SEM_PARK_NORM, parking) != IPC_OK)
            return IPC_REMOVED;
        state->park_wait_norm = 0;
    }
    if (ipc_mutex_unlock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;

    if (repeated) {
        log_event(now, "Sygnał 3: stacja jest już zamykana, bez zmian");
        return IPC_OK;
    }
    log_event(now, "Sygnał 3: zamykanie stacji, kierowcy na stacji=%d, obudzeni: "
              "w kolejkach=%d przy licznikach=%d czekający na parking=%d",
              drivers, bay, meter, parking);
    /* Pobudka od kierownika mogła przyjść przed station_closing i już jej nie powtórzy */
    return drivers == 0 ? wake_other_cashiers() : IPC_OK;
}

/* Wykonuje odebrane Sygnały 1-3. Tylko dla Kasy 1, bo pozostałe ignorują te sygnały.
 * Wynik inny niż IPC_OK oznacza ewakuację */
static IpcResult handle_requests(StationState *state)
{
    StationCommand commands[NUM_STATIONS];
    IpcResult rc = IPC_OK;

    if (take_station_commands(commands) > 0) {
        for (int i = 0; i < NUM_STATIONS && rc == IPC_OK; i++) {
            if (commands[i] == CMD_CLOSE)
                rc = execute_close(state, i);
            else if (commands[i] == CMD_OPEN)
                rc = execute_open(state, i);
        }
    }
    if (rc != IPC_OK || !closing_requested)
        return rc;
    closing_requested = 0;
    return execute_station_closing(state);
}

static int random_service_minutes(void)
{
    return SERVICE_MIN_MINUTES +
           (int)(random() % (SERVICE_MAX_MINUTES - SERVICE_MIN_MINUTES + 1));
}

/* Czy Sygnały 1-3 czekają na wykonanie */
static int requests_pending(void)
{
    if (closing_requested)
        return 1;
    for (int i = 0; i < NUM_STATIONS; i++) {
        if (station_commands[i] != CMD_NONE)
            return 1;
    }
    return 0;
}

/* Sygnały, które przerywają obsługę klienta w danej kasie */
static void fill_service_signals(sigset_t *set, int cashier_idx)
{
    if (sigemptyset(set) == -1)
        die_syscall("sigemptyset");
    if (sigaddset(set, SIGRTMIN) == -1)
        die_syscall("sigaddset");
    if (cashier_idx == 0 && (sigaddset(set, SIGTERM) == -1 ||
                             sigaddset(set, SIGUSR1) == -1 || sigaddset(set, SIGUSR2) == -1))
        die_syscall("sigaddset");
}

static struct timespec monotonic_now(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) == -1)
        die_syscall("clock_gettime(CLOCK_MONOTONIC)");
    return now;
}

/* Zwraca 0, gdy termin już minął; inaczej 1 i pozostały czas w *left */
static int time_left(const struct timespec *deadline, struct timespec *left)
{
    struct timespec now = monotonic_now();

    left->tv_sec = deadline->tv_sec - now.tv_sec;
    left->tv_nsec = deadline->tv_nsec - now.tv_nsec;
    if (left->tv_nsec < 0) {
        left->tv_sec--;
        left->tv_nsec += NSEC_PER_SEC;
    }
    return left->tv_sec >= 0 && (left->tv_sec > 0 || left->tv_nsec > 0);
}

/* Odczekuje czas obsługi, zawsze poza muteksem. Po Sygnałach 1-3 wykonuje polecenia
 * i czeka dalej do tego samego terminu; IPC_INTR oznacza pożar */
static IpcResult wait_service(StationState *state, int cashier_idx, int has_bistro)
{
    struct timespec deadline, left;
    sigset_t block, unblocked;
    IpcResult rc;
    long ms;

    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    ms = state->ms_per_sim_min;
    if (ipc_mutex_unlock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;

    ms *= random_service_minutes() + (has_bistro ? random_service_minutes() : 0);
    deadline = monotonic_now();
    deadline.tv_sec += ms / 1000;
    deadline.tv_nsec += ms % 1000 * 1000000L;
    if (deadline.tv_nsec >= NSEC_PER_SEC) {
        deadline.tv_sec++;
        deadline.tv_nsec -= NSEC_PER_SEC;
    }

    /* Flagi sprawdzamy przy zablokowanych sygnałach, a odblokowuje je dopiero ppoll(),
     * atomowo z zaśnięciem. Tu nie obudzi kasy ani komunikat wewnętrzny, ani usunięcie IPC */
    fill_service_signals(&block, cashier_idx);
    if (sigprocmask(SIG_BLOCK, &block, &unblocked) == -1)
        die_syscall("sigprocmask(SIG_BLOCK)");
    while (!fire_requested) {
        if (cashier_idx == 0 && requests_pending()) {
            if (sigprocmask(SIG_SETMASK, &unblocked, NULL) == -1)
                die_syscall("sigprocmask(SIG_SETMASK)");
            rc = handle_requests(state);
            if (rc != IPC_OK)
                return rc;
            if (sigprocmask(SIG_BLOCK, &block, NULL) == -1)
                die_syscall("sigprocmask(SIG_BLOCK)");
            continue;
        }
        if (!time_left(&deadline, &left))
            break;
        if (ppoll(NULL, 0, &left, &unblocked) == -1 && errno != EINTR)
            die_syscall("ppoll");
    }
    if (sigprocmask(SIG_SETMASK, &unblocked, NULL) == -1)
        die_syscall("sigprocmask(SIG_SETMASK)");
    return fire_requested ? IPC_INTR : IPC_OK;
}

/* Zeruje licznik opłaconego stanowiska i budzi czekający na nim pojazd. Wymaga SEM_SHM_MUTEX;
 * *cleared = 0, gdy stanowisko nie czeka na zapłatę od tego klienta */
static IpcResult clear_meter(StationState *state, const CashierMsg *msg, int *cleared)
{
    StationSlot *station;

    *cleared = 0;
    if (msg->station_id < 0 || msg->station_id >= NUM_STATIONS)
        return IPC_OK;
    station = &state->stations[msg->station_id];
    if (station->unpaid_pid != msg->driver_pid)
        return IPC_OK;

    station->meter_cleared = 1;
    station->unpaid_pid = 0;
    *cleared = 1;
    if (station->waiting_meter == 0)
        return IPC_OK;
    /* V w tej samej sekcji co zerowanie waiting_meter: jedno czekanie, jedno podniesienie */
    station->waiting_meter = 0;
    return ipc_sem_post(SEM_STATION_METER_BASE + msg->station_id, 1);
}

/* Księguje zapłatę; IPC_INTR oznacza pożar, po którym stan stacji zostaje bez zmian */
static IpcResult settle_payment(StationState *state, int cashier_idx,
                                const CashierMsg *msg, Payment *payment)
{
    *payment = (Payment){ .now = LOG_NO_TIME };
    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    /* Czekanie na muteks ponawia się po EINTR, więc pożar mógł przyjść w jego trakcie */
    if (fire_requested)
        return ipc_mutex_unlock(SEM_SHM_MUTEX) == IPC_OK ? IPC_INTR : IPC_REMOVED;

    if (clear_meter(state, msg, &payment->cleared) != IPC_OK)
        return IPC_REMOVED;
    state->cashiers[cashier_idx].queue_len--;
    state->cashiers[cashier_idx].served_count++;
    state->total_served++;
    payment->booked = 1;
    payment->now = state->sim_minutes;
    return ipc_mutex_unlock(SEM_SHM_MUTEX);
}

static void log_payment(int cashier_idx, const CashierMsg *msg, const Payment *payment)
{
    char station[16] = "brak";

    if (msg->station_id >= 0)
        snprintf(station, sizeof(station), "%d", msg->station_id + 1);
    log_event(payment->now,
              "obsłużono klienta: kasa=%d pid=%ld vip=%d stanowisko=%s kwota=%d.%02d zł",
              cashier_idx + 1, (long)msg->driver_pid, msg->mtype == MSG_TYPE_VIP, station,
              msg->amount_grosze / 100, msg->amount_grosze % 100);
    if (msg->station_id >= 0 && !payment->cleared)
        log_event(payment->now,
                  "uwaga: stanowisko %s nie czekało na zapłatę od pid=%ld, licznik bez zmian",
                  station, (long)msg->driver_pid);
}

/* Przy pełnej kolejce potwierdzeń blokuje; ponawia po każdym sygnale poza pożarem */
static IpcResult send_confirmation(const CashierMsg *request)
{
    CashierMsg reply = *request;
    IpcResult rc = IPC_INTR;

    reply.mtype = (long)request->driver_pid;
    reply.result = 0;
    while (rc == IPC_INTR && !fire_requested)
        rc = ipc_send_reply(&reply);
    return rc;
}

/* Obsługuje jednego klienta; wynik inny niż IPC_OK oznacza ewakuację */
static IpcResult serve_customer(StationState *state, int cashier_idx, const CashierMsg *msg)
{
    Payment payment;
    IpcResult rc;

    rc = wait_service(state, cashier_idx, msg->has_bistro);
    if (rc != IPC_OK)
        return rc;
    rc = settle_payment(state, cashier_idx, msg, &payment);
    /* Przed potwierdzeniem, żeby kierowca nie zapisał odjazdu wcześniej, i także po usunięciu
     * IPC w trakcie księgowania, żeby liczba wpisów zgadzała się z total_served */
    if (payment.booked)
        log_payment(cashier_idx, msg, &payment);
    return rc == IPC_OK ? send_confirmation(msg) : rc;
}

/* Pętla główna; IPC_OK oznacza zwykły koniec pracy po Sygnale 3, inny wynik ewakuację.
 * Sygnał, który trafi między sprawdzenie flagi a zaśnięcie, nie zginie: kierownik wysyła
 * po nim komunikat wewnętrzny, a przy pożarze usuwa semafory i kolejki */
static IpcResult run_cashier(StationState *state, int cashier_idx)
{
    /* Już przy starcie, żeby w dzień nie czekać z drugą kasą na pierwszego klienta */
    IpcResult rc = adjust_cashiers(state, cashier_idx);

    if (rc != IPC_OK)
        return rc;

    while (!fire_requested) {
        CashierStatus status;
        CashierMsg msg;
        int finished;

        /* Przed każdym zaśnięciem i po każdej pobudce, bo pętla zawsze wraca tutaj */
        rc = update_status(state, cashier_idx, &status, &finished);
        if (rc != IPC_OK || finished)
            return rc;
        /* Czekanie na muteks ponawia się po EINTR, więc pożar mógł przyjść w jego trakcie */
        if (fire_requested)
            break;

        if (status == CS_CLOSED) {
            /* Pobudka mogła zostać z wcześniejszego otwarcia, więc decyduje ponowny odczyt stanu */
            if (ipc_sem_wait(SEM_CASHIER_WAKE_BASE + cashier_idx) == IPC_REMOVED)
                return IPC_REMOVED;
            continue;
        }

        rc = ipc_recv_cashier(cashier_idx, &msg);
        if (rc == IPC_REMOVED)
            return rc;
        /* Także przed obsługą klienta, bo sygnał mógł przyjść, zanim kasa zaczęła odbierać */
        if (cashier_idx == 0) {
            IpcResult requests = handle_requests(state);

            if (requests != IPC_OK)
                return requests;
        }
        if (rc == IPC_INTR || fire_requested || msg.mtype == MSG_TYPE_INTERNAL)
            continue;
        rc = serve_customer(state, cashier_idx, &msg);
        if (rc == IPC_OK)
            rc = adjust_cashiers(state, cashier_idx);
        if (rc != IPC_OK)
            return rc;
    }
    return IPC_INTR;
}

int main(int argc, char **argv)
{
    StationState *state;
    IpcResult rc = IPC_INTR;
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

    /* PID w ziarnie, bo kasy startują w tej samej sekundzie */
    srandom((unsigned)time(NULL) ^ (unsigned)getpid());

    /* Przed otwarciem logu: bez kierownika proces kończy się tutaj i nie tworzy logs/ */
    state = ipc_attach();
    snprintf(role, sizeof(role), "KASJER%ld", id);
    log_open(role);
    log_set_sync(ipc_log_lock, ipc_log_unlock, NULL);
    log_event(log_time(state), "start: kasa %ld", id);

    if (!fire_requested)
        rc = register_cashier(state, cashier_idx);
    if (rc == IPC_OK)
        rc = run_cashier(state, cashier_idx);

    /* Od tej chwili kasa nie zmienia już StationState */
    if (rc != IPC_OK)
        log_event(log_time(state), "ewakuacja: %s, koniec pracy kasy %ld",
                  fire_requested ? "pożar (Sygnał 4)" : "zasoby IPC usunięte", id);

    log_set_sync(NULL, NULL, NULL);
    log_close();
    ipc_detach();

    return EXIT_SUCCESS;
}
