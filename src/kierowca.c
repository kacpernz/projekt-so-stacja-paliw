#include "common.h"
#include "ipc.h"
#include "logger.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define DRIVER_ARGC 7 /* nazwa programu + 6 argumentów */

#define CASHIER_BISTRO 0 /* jedyna kasa z zakupami, czynna całą dobę */

/* Kwota zakupów w bistro: 5-60 zł */
#define BISTRO_MIN_GROSZE 500
#define BISTRO_MAX_GROSZE 6000

/* Moc ładowarki DC w kW */
#define CHARGE_MIN_KW 50
#define CHARGE_MAX_KW 100

/* Indeksy stanowisk specjalnych; 0..STATION_LPG mają też paliwa E5, E10, B7 i B10 */
enum { STATION_LPG = 6, STATION_HEAVY = 7, STATION_EV_FIRST = 8 };

typedef struct {
    int min;
    int max;
} Range;

/* Czas w minutach symulacji i ilość paliwa w litrach */
static const Range car_minutes = { 3, 6 }, heavy_minutes = { 6, 12 }, charge_minutes = { 40, 60 };
static const Range car_liters = { 20, 60 }, heavy_liters = { 100, 400 };

/* Cena w groszach za litr, a dla EV za kWh; 0 = paliwo niedostępne */
static const int fuel_prices[FUEL_COUNT] = {
    [FUEL_E5] = 629, [FUEL_E10] = 599, [FUEL_B7] = 619,
    [FUEL_B10] = 609, [FUEL_LPG] = 299, [FUEL_EV] = 279,
};

/* Wylosowany przebieg tankowania lub ładowania */
typedef struct {
    int minutes;
    int liters;   /* 0 przy ładowaniu */
    int power_kw; /* 0 przy tankowaniu */
    int cost_grosze;
} Refuel;

/* Wynik wjazdu klienta SHOP na parking */
typedef enum { PARK_TAKEN = 0, PARK_QUEUED, PARK_REFUSED } ParkResult;

/* Wynik wyboru stanowiska lub pobudki z kolejki albo sprzed licznika */
typedef enum {
    BAY_STARTED = 0,     /* licznik przejęty: kierowca kończy tankowanie mimo Sygnałów 1 i 3 */
    BAY_QUEUED,
    BAY_METER_BUSY,      /* stoi na stanowisku i czeka na zapłatę poprzednika */
    BAY_REDIRECTED,      /* stanowisko zamknięto podczas czekania: wybór od nowa */
    BAY_NONE_OPEN,       /* żadne zgodne stanowisko nie jest otwarte */
    BAY_STATION_CLOSING  /* Sygnał 3 */
} BayResult;

/* Stanowisko kierowcy i dane z chwili decyzji, do wpisów w logu */
typedef struct {
    BayResult result;
    int station_idx; /* -1, gdy żadnego nie wybrano */
    int queue_len;   /* pojazdy przed tym kierowcą, razem ze stojącym na stanowisku */
    int now;
} BayVisit;

/* Wybrana kasa i stan kas z chwili dołączenia do kolejki, do wpisów w logu */
typedef struct {
    int cashier_idx;
    int queue_len;  /* razem z tym kierowcą */
    int opened_idx; /* kasa otwarta przez tego kierowcę lub -1 */
    CashierLoad load;
} CashierChoice;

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

static int random_between(int min, int max)
{
    return min + (int)(random() % (max - min + 1));
}

static int random_bistro_grosze(void)
{
    return random_between(BISTRO_MIN_GROSZE, BISTRO_MAX_GROSZE);
}

/* Zakupy tylko w kasie bistro, pozostali do najkrótszej kolejki. Kasa bistro jest otwarta,
 * dopóki na stacji są kierowcy, więc wybór zawsze istnieje. Wymaga SEM_SHM_MUTEX */
static int choose_cashier(const StationState *state, int has_bistro)
{
    int best = CASHIER_BISTRO;

    if (has_bistro)
        return best;
    for (int i = 0; i < NUM_CASHIERS; i++) {
        if (state->cashiers[i].status == CS_OPEN &&
            state->cashiers[i].queue_len < state->cashiers[best].queue_len)
            best = i;
    }
    return best;
}

/* Wybiera kasę i dolicza kierowcę do jej kolejki; zbyt długa kolejka otwiera następną kasę.
 * queue_len zmniejsza już tylko kasa. IPC_INTR oznacza pożar, po którym stan się nie zmienia */
static IpcResult join_cashier_queue(StationState *state, int has_bistro, CashierChoice *choice)
{
    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    if (fire_requested)
        return ipc_mutex_unlock(SEM_SHM_MUTEX) == IPC_OK ? IPC_INTR : IPC_REMOVED;
    choice->cashier_idx = choose_cashier(state, has_bistro);
    choice->queue_len = ++state->cashiers[choice->cashier_idx].queue_len;
    choice->load = ipc_read_load(state);
    if (ipc_open_cashier(state, &choice->opened_idx) != IPC_OK)
        return IPC_REMOVED;
    return ipc_mutex_unlock(SEM_SHM_MUTEX);
}

static void log_cashier_choice(const CashierChoice *choice, const CashierMsg *payment)
{
    const CashierLoad *load = &choice->load;
    int min_open = ipc_min_open_cashiers(load->now);

    log_event(load->now, "wybór kasy %d: osób w kolejce=%d vip=%d do zapłaty=%d.%02d zł",
              choice->cashier_idx + 1, choice->queue_len, payment->mtype == MSG_TYPE_VIP,
              payment->amount_grosze / 100, payment->amount_grosze % 100);
    if (choice->opened_idx == -1)
        return;
    if (load->open_count < min_open)
        log_event(load->now, "otwarcie kasy %d: za mało czynnych kas (minimum %d), K=%d N=%d",
                  choice->opened_idx + 1, min_open, load->clients, load->open_count);
    else
        log_event(load->now, "otwarcie kasy %d: za długa kolejka (%d osób), K=%d N=%d",
                  choice->opened_idx + 1, load->longest_queue, load->clients, load->open_count);
}

/* Płaci w wybranej kasie i czeka na potwierdzenie; wynik inny niż IPC_OK oznacza ewakuację.
 * Blokuje, więc nie wolno wołać z zajętym SEM_SHM_MUTEX */
static IpcResult pay(StationState *state, const CashierMsg *payment)
{
    CashierChoice choice;
    CashierMsg reply;
    IpcResult rc;

    rc = join_cashier_queue(state, payment->has_bistro, &choice);
    if (rc != IPC_OK)
        return rc;
    log_cashier_choice(&choice, payment);

    /* Po sygnale innym niż pożar ponawia samo wysłanie lub odbiór, bez zmiany queue_len */
    rc = IPC_INTR;
    while (rc == IPC_INTR && !fire_requested)
        rc = ipc_send_cashier(choice.cashier_idx, payment);
    if (rc != IPC_OK)
        return rc;
    rc = IPC_INTR;
    while (rc == IPC_INTR && !fire_requested)
        rc = ipc_recv_reply(payment->driver_pid, &reply);
    if (rc != IPC_OK)
        return rc;

    /* Kasa przerwała zapłatę z powodu pożaru: dalej tak samo jak po własnym Sygnale 4 */
    if (reply.result != 0) {
        fire_requested = 1;
        return IPC_INTR;
    }
    log_event(log_time(state), "zapłata potwierdzona: kasa=%d kwota=%d.%02d zł",
              choice.cashier_idx + 1, reply.amount_grosze / 100, reply.amount_grosze % 100);
    return IPC_OK;
}

/* Wizyta klienta SHOP; wynik inny niż IPC_OK oznacza ewakuację */
static IpcResult visit_shop(StationState *state, int vip)
{
    CashierMsg payment = {
        .mtype = vip ? MSG_TYPE_VIP : MSG_TYPE_NORMAL,
        .driver_pid = getpid(),
        .station_id = -1,
        .has_bistro = 1,
    };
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

    /* Bez sprawdzania station_closing: kto zaparkował przed Sygnałem 3, kończy zakupy */
    payment.amount_grosze = random_bistro_grosze();
    rc = pay(state, &payment);
    return rc == IPC_OK ? leave_parking(state) : rc;
}

static int bay_queue_len(const StationSlot *station)
{
    return station->waiting_bay + station->bay_occupied;
}

/* Czy stanowisko a jest lepsze od b; przy pełnym remisie nie, więc wygrywa niższy indeks */
static int station_better(const StationState *state, int a, int b)
{
    const StationSlot *first = &state->stations[a], *second = &state->stations[b];

    if (bay_queue_len(first) != bay_queue_len(second))
        return bay_queue_len(first) < bay_queue_len(second);
    /* Puste stanowisko może jeszcze czekać na zapłatę kierowcy, który odjechał na parking */
    if (first->meter_cleared != second->meter_cleared)
        return first->meter_cleared;
    /* Pasuje tylko do TRUCK i BUS, które dzięki temu nie zajmują uniwersalnych */
    return a == STATION_HEAVY;
}

/* Otwarte zgodne stanowisko z najkrótszą kolejką lub -1. Wymaga SEM_SHM_MUTEX */
static int choose_station(const StationState *state, VehicleType vehicle, FuelType fuel)
{
    int best = -1;

    for (int i = 0; i < NUM_STATIONS; i++) {
        if (state->stations[i].status != ST_OPEN || !station_fits(vehicle, fuel, i))
            continue;
        if (best == -1 || station_better(state, i, best))
            best = i;
    }
    return best;
}

/* Przekazuje stanowisko następnemu z kolejki albo je zwalnia. Licznika i unpaid_pid nie rusza,
 * bo mogą czekać na zapłatę. Wymaga SEM_SHM_MUTEX */
static IpcResult release_bay(StationState *state, int station_idx)
{
    StationSlot *station = &state->stations[station_idx];

    station->current_pid = 0;
    if (station->waiting_bay > 0) {
        /* bay_occupied zostaje 1, żeby nikt nie wjechał przed obudzonym */
        station->waiting_bay--;
        return ipc_sem_post(SEM_STATION_QUEUE_BASE + station_idx, 1);
    }
    station->bay_occupied = 0;
    return IPC_OK;
}

/* Decyzja kierowcy stojącego na stanowisku: zaczyna tankować, czeka na licznik albo się
 * wycofuje (BAY_REDIRECTED). Wymaga SEM_SHM_MUTEX */
static IpcResult claim_meter(StationState *state, BayVisit *visit)
{
    StationSlot *station = &state->stations[visit->station_idx];

    if (station->status != ST_OPEN) {
        visit->result = BAY_REDIRECTED;
        return release_bay(state, visit->station_idx);
    }
    if (station->meter_cleared) {
        station->meter_cleared = 0;
        station->unpaid_pid = getpid();
        visit->result = BAY_STARTED;
    } else {
        /* Zeruje go ten, kto podnosi SEM_STATION_METER: jedno czekanie, jedno podniesienie */
        station->waiting_meter = 1;
        visit->result = BAY_METER_BUSY;
    }
    return IPC_OK;
}

/* Wybiera stanowisko i od razu je zajmuje albo staje w jego kolejce (BAY_QUEUED).
 * IPC_INTR oznacza pożar, po którym stan się nie zmienia */
static IpcResult request_bay(StationState *state, VehicleType vehicle, FuelType fuel,
                             BayVisit *visit)
{
    StationSlot *station;

    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    if (fire_requested)
        return ipc_mutex_unlock(SEM_SHM_MUTEX) == IPC_OK ? IPC_INTR : IPC_REMOVED;
    *visit = (BayVisit){ .station_idx = -1, .now = state->sim_minutes };
    if (state->station_closing) {
        visit->result = BAY_STATION_CLOSING;
        return ipc_mutex_unlock(SEM_SHM_MUTEX);
    }
    visit->station_idx = choose_station(state, vehicle, fuel);
    if (visit->station_idx == -1) {
        visit->result = BAY_NONE_OPEN;
        return ipc_mutex_unlock(SEM_SHM_MUTEX);
    }

    station = &state->stations[visit->station_idx];
    visit->queue_len = bay_queue_len(station);
    if (station->bay_occupied) {
        station->waiting_bay++;
        visit->result = BAY_QUEUED;
    } else {
        station->bay_occupied = 1;
        station->current_pid = getpid();
        if (claim_meter(state, visit) != IPC_OK)
            return IPC_REMOVED;
    }
    return ipc_mutex_unlock(SEM_SHM_MUTEX);
}

/* Po obudzeniu z SEM_STATION_QUEUE: przejmuje przekazane stanowisko albo zgłasza
 * przekierowanie. waiting_bay zmniejszył już budzący. IPC_INTR oznacza pożar, stan bez zmian */
static IpcResult accept_bay(StationState *state, BayVisit *visit)
{
    StationSlot *station = &state->stations[visit->station_idx];

    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    if (fire_requested)
        return ipc_mutex_unlock(SEM_SHM_MUTEX) == IPC_OK ? IPC_INTR : IPC_REMOVED;
    visit->now = state->sim_minutes;
    visit->result = BAY_REDIRECTED;
    /* Semafor nie mówi, dlaczego obudził: o przekazaniu świadczy tylko zajęte
     * stanowisko bez właściciela */
    if (station->bay_occupied && station->current_pid == 0) {
        station->current_pid = getpid();
        if (claim_meter(state, visit) != IPC_OK)
            return IPC_REMOVED;
    }
    return ipc_mutex_unlock(SEM_SHM_MUTEX);
}

/* Po obudzeniu z SEM_STATION_METER: kasa wyzerowała licznik albo Sygnał 1 lub 3 zamknął
 * stanowisko, a Sygnał 2 mógł je znów otworzyć. IPC_INTR oznacza pożar, stan bez zmian */
static IpcResult recheck_meter(StationState *state, BayVisit *visit)
{
    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    if (fire_requested)
        return ipc_mutex_unlock(SEM_SHM_MUTEX) == IPC_OK ? IPC_INTR : IPC_REMOVED;
    visit->now = state->sim_minutes;
    if (claim_meter(state, visit) != IPC_OK)
        return IPC_REMOVED;
    return ipc_mutex_unlock(SEM_SHM_MUTEX);
}

/* Odjazd ze stanowiska; IPC_INTR oznacza pożar, po którym stanowisko zostaje zajęte */
static IpcResult leave_bay(StationState *state, int station_idx)
{
    int now;

    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    if (fire_requested)
        return ipc_mutex_unlock(SEM_SHM_MUTEX) == IPC_OK ? IPC_INTR : IPC_REMOVED;
    now = state->sim_minutes;
    if (release_bay(state, station_idx) != IPC_OK || ipc_mutex_unlock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    log_event(now, "odjazd: stanowisko %d zwolnione", station_idx + 1);
    return IPC_OK;
}

/* Wybiera stanowisko i w razie potrzeby czeka w jego kolejce; przy IPC_OK wynik jest
 * każdy poza BAY_QUEUED */
static IpcResult enter_bay(StationState *state, VehicleType vehicle, FuelType fuel,
                           BayVisit *visit)
{
    IpcResult rc = request_bay(state, vehicle, fuel, visit);

    if (rc != IPC_OK || visit->result != BAY_QUEUED)
        return rc;
    log_event(visit->now, "stanowisko %d zajęte: czeka w kolejce, pojazdów przed nim=%d",
              visit->station_idx + 1, visit->queue_len);
    rc = wait_for_turn(SEM_STATION_QUEUE_BASE + visit->station_idx);
    if (rc == IPC_OK)
        rc = accept_bay(state, visit);
    if (rc == IPC_OK && visit->result == BAY_REDIRECTED)
        log_event(visit->now, "przekierowanie: stanowisko %d zamknięto podczas czekania",
                  visit->station_idx + 1);
    return rc;
}

/* Czeka na stanowisku, aż licznik będzie wyzerowany; przy IPC_OK wynik to BAY_STARTED
 * albo BAY_REDIRECTED, gdy stanowisko zamknięto i kierowca się z niego wycofał */
static IpcResult wait_for_meter(StationState *state, BayVisit *visit)
{
    IpcResult rc;

    while (visit->result == BAY_METER_BUSY) {
        log_event(visit->now, "stanowisko %d: czeka na wyzerowanie licznika",
                  visit->station_idx + 1);
        rc = wait_for_turn(SEM_STATION_METER_BASE + visit->station_idx);
        if (rc == IPC_OK)
            rc = recheck_meter(state, visit);
        if (rc != IPC_OK)
            return rc;
        if (visit->result == BAY_STARTED)
            log_event(visit->now, "stanowisko %d: licznik wyzerowany, można tankować",
                      visit->station_idx + 1);
        else if (visit->result == BAY_REDIRECTED)
            log_event(visit->now, "wycofanie: stanowisko %d zamknięto przed tankowaniem",
                      visit->station_idx + 1);
    }
    return IPC_OK;
}

/* Zajmuje stanowisko z wyzerowanym licznikiem; po przekierowaniu lub wycofaniu wybiera od nowa.
 * Przy IPC_OK wynik to BAY_STARTED albo powód odjazdu: BAY_NONE_OPEN, BAY_STATION_CLOSING */
static IpcResult acquire_bay(StationState *state, VehicleType vehicle, FuelType fuel,
                             BayVisit *visit)
{
    IpcResult rc;

    /* Ponowny obrót następuje tylko po pobudce z semop(), więc nie ma aktywnego czekania */
    do {
        rc = enter_bay(state, vehicle, fuel, visit);
        if (rc != IPC_OK)
            return rc;
        if (visit->result == BAY_STARTED || visit->result == BAY_METER_BUSY)
            log_event(visit->now, "wjazd na stanowisko %d", visit->station_idx + 1);
        rc = wait_for_meter(state, visit);
        if (rc != IPC_OK)
            return rc;
    } while (visit->result == BAY_REDIRECTED);
    return IPC_OK;
}

static Refuel plan_refuel(VehicleType vehicle, FuelType fuel)
{
    const Range *minutes = vehicle == VEHICLE_CAR ? &car_minutes : &heavy_minutes;
    const Range *liters = vehicle == VEHICLE_CAR ? &car_liters : &heavy_liters;
    Refuel plan = { 0 };

    if (fuel == FUEL_EV) {
        plan.minutes = random_between(charge_minutes.min, charge_minutes.max);
        plan.power_kw = random_between(CHARGE_MIN_KW, CHARGE_MAX_KW);
        /* Dzielenie na końcu, żeby nie zgubić części kWh */
        plan.cost_grosze = plan.power_kw * plan.minutes * fuel_prices[fuel] / 60;
    } else {
        plan.minutes = random_between(minutes->min, minutes->max);
        plan.liters = random_between(liters->min, liters->max);
        plan.cost_grosze = plan.liters * fuel_prices[fuel];
    }
    return plan;
}

/* Śpi do terminu, zawsze poza muteksem; przerywa to tylko pożar (IPC_INTR) */
static IpcResult wait_until(const struct timespec *deadline)
{
    struct timespec left;
    sigset_t block, unblocked;

    if (sigemptyset(&block) == -1)
        die_syscall("sigemptyset");
    if (sigaddset(&block, SIGRTMIN) == -1)
        die_syscall("sigaddset");

    /* Flagę sprawdzamy przy zablokowanym sygnale, a odblokowuje go dopiero ppoll(), atomowo
     * z zaśnięciem. Usunięcie IPC tu nie obudzi, więc pożar z tego okna nie może zginąć */
    if (sigprocmask(SIG_BLOCK, &block, &unblocked) == -1)
        die_syscall("sigprocmask(SIG_BLOCK)");
    while (!fire_requested && time_left(deadline, &left)) {
        if (ppoll(NULL, 0, &left, &unblocked) == -1 && errno != EINTR)
            die_syscall("ppoll");
    }
    if (sigprocmask(SIG_SETMASK, &unblocked, NULL) == -1)
        die_syscall("sigprocmask(SIG_SETMASK)");
    return fire_requested ? IPC_INTR : IPC_OK;
}

static void log_refuel_end(int now, int station_idx, const Refuel *refuel)
{
    int energy = refuel->power_kw * refuel->minutes * 10 / 60; /* dziesiąte części kWh */

    if (refuel->power_kw > 0)
        log_event(now, "koniec ładowania: stanowisko=%d czas=%d min moc=%d kW ilość=%d.%d kWh "
                  "kwota=%d.%02d zł", station_idx + 1, refuel->minutes, refuel->power_kw,
                  energy / 10, energy % 10, refuel->cost_grosze / 100, refuel->cost_grosze % 100);
    else
        log_event(now, "koniec tankowania: stanowisko=%d czas=%d min ilość=%d l kwota=%d.%02d zł",
                  station_idx + 1, refuel->minutes, refuel->liters,
                  refuel->cost_grosze / 100, refuel->cost_grosze % 100);
}

/* Tankuje lub ładuje na zajętym stanowisku i podaje koszt. IPC_INTR oznacza pożar: kierowca
 * nie płaci, a licznik i unpaid_pid zostają bez zmian */
static IpcResult refuel_vehicle(StationState *state, VehicleType vehicle, FuelType fuel,
                                const char *fuel_name, int station_idx, int *cost_grosze)
{
    Refuel refuel = plan_refuel(vehicle, fuel);
    struct timespec deadline;
    IpcResult rc;
    long ms;
    int now;

    if (ipc_mutex_lock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;
    if (fire_requested)
        return ipc_mutex_unlock(SEM_SHM_MUTEX) == IPC_OK ? IPC_INTR : IPC_REMOVED;
    now = state->sim_minutes;
    ms = state->ms_per_sim_min;
    if (ipc_mutex_unlock(SEM_SHM_MUTEX) != IPC_OK)
        return IPC_REMOVED;

    deadline = deadline_after_ms(ms * refuel.minutes);
    log_event(now, "początek %s: stanowisko=%d paliwo=%s czas=%d min",
              fuel == FUEL_EV ? "ładowania" : "tankowania", station_idx + 1, fuel_name,
              refuel.minutes);
    rc = wait_until(&deadline);
    if (rc != IPC_OK)
        return rc;
    log_refuel_end(log_time(state), station_idx, &refuel);
    *cost_grosze = refuel.cost_grosze;
    return IPC_OK;
}

/* Wizyta kierowcy TANK lub CHARGE; wynik inny niż IPC_OK oznacza ewakuację */
static IpcResult visit_station(StationState *state, VehicleType vehicle, FuelType fuel,
                               const char *fuel_name, int vip, int has_bistro)
{
    CashierMsg payment = {
        .mtype = vip ? MSG_TYPE_VIP : MSG_TYPE_NORMAL,
        .driver_pid = getpid(),
        .has_bistro = has_bistro,
    };
    BayVisit visit;
    IpcResult rc;

    rc = acquire_bay(state, vehicle, fuel, &visit);
    if (rc != IPC_OK)
        return rc;
    if (visit.result == BAY_STATION_CLOSING) {
        log_event(visit.now, "odjazd bez obsługi: stacja jest zamykana (Sygnał 3)");
        return IPC_OK;
    }
    if (visit.result == BAY_NONE_OPEN) {
        log_event(visit.now, "odjazd bez obsługi: brak otwartego stanowiska dla paliwa %s",
                  fuel_name);
        return IPC_OK;
    }

    /* Bez sprawdzania status i station_closing: kto zaczął tankować, kończy i płaci.
     * Pojazd stoi na stanowisku do potwierdzenia, a licznik zeruje kasa */
    rc = refuel_vehicle(state, vehicle, fuel, fuel_name, visit.station_idx,
                        &payment.amount_grosze);
    if (rc != IPC_OK)
        return rc;
    if (has_bistro)
        payment.amount_grosze += random_bistro_grosze();
    payment.station_id = visit.station_idx;
    rc = pay(state, &payment);
    return rc == IPC_OK ? leave_bay(state, visit.station_idx) : rc;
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

    /* PID w ziarnie, bo wielu kierowców startuje w tej samej sekundzie */
    srandom((unsigned)time(NULL) ^ (unsigned)getpid());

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
        rc = visit_shop(state, vip);
    else if (!fuel_available(vehicle, fuel))
        rc = reject_fuel(state, argv[1]);
    else
        rc = visit_station(state, vehicle, fuel, argv[1], vip, bistro);

    /* Ewakuowany kierowca niczego nie zwalnia i nie zmienia już StationState */
    if (rc != IPC_OK)
        log_event(log_time(state), "ewakuacja: %s, koniec pracy kierowcy",
                  fire_requested ? "pożar (Sygnał 4)" : "zasoby IPC usunięte");

    log_set_sync(NULL, NULL, NULL);
    log_close();
    ipc_detach();

    return EXIT_SUCCESS;
}
