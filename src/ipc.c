#include "ipc.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#define IPC_CREATE_FLAGS (IPC_CREAT | IPC_EXCL | IPC_PERMS)

/* Każda ponowna próba oznacza, że w międzyczasie inny kierownik usunął .ipc_key */
#define KEY_LOCK_ATTEMPTS 100

/* Dzienne minimum kas obowiązuje dla DAY_START <= t < DAY_END */
#define DAY_START_MINUTES  (9 * 60)
#define DAY_END_MINUTES    (18 * 60)
#define MIN_CASHIERS_DAY   2
#define MIN_CASHIERS_NIGHT 1

#define QUEUE_OPEN_LIMIT 5 /* dłuższa kolejka otwiera kolejną kasę */
#define CLOSE_LOAD_LIMIT 5 /* kasa jest zbędna, gdy K / (N - 1) < 5 */

/* Kolejki kas mają indeksy 0..NUM_CASHIERS-1, za nimi kolejka potwierdzeń */
enum { QUEUE_REPLY = NUM_CASHIERS, QUEUE_COUNT };

static const int queue_proj[QUEUE_COUNT] = {
    PROJ_MSG_CASHIER_1, PROJ_MSG_CASHIER_2, PROJ_MSG_CASHIER_3,
    [QUEUE_REPLY] = PROJ_MSG_REPLY,
};

/* Uchwyt różny od -1 (lub NULL) to zasób utworzony przez owner_pid albo, gdy owner_pid = 0,
 * tylko dołączony przez ipc_attach() */
static pid_t owner_pid = 0;
/* Otwarty .ipc_key z flock(): blokada trwa do końca życia kierownika, także po kill -9 */
static int lock_fd = -1;
static int shm_id = -1;
static int sem_id = -1;
static int queue_ids[QUEUE_COUNT] = { -1, -1, -1, -1 };
static StationState *state = NULL;

static key_t make_key(int proj_id)
{
    key_t key = ftok(IPC_KEY_PATH, proj_id);

    if (key == -1)
        die_syscall("ftok(" IPC_KEY_PATH ")");
    return key;
}

/* Zasób zniknął między *get() a operacją na nim, np. usunął go kończący się kierownik */
static int resource_gone(void)
{
    return errno == EINVAL || errno == EIDRM;
}

/* EPERM: PID przejął proces innego użytkownika, więc to nie jest nasz kierownik */
static int manager_alive(pid_t pid)
{
    if (pid <= 0)
        return 0;
    if (kill(pid, 0) == 0)
        return 1;
    if (errno != ESRCH && errno != EPERM)
        die_syscall("kill(manager_pid, 0)");
    return 0;
}

static void remove_stale_queue(key_t key)
{
    int id = msgget(key, 0);

    if (id == -1) {
        if (errno != ENOENT)
            die_syscall("msgget(osierocona)");
    } else if (msgctl(id, IPC_RMID, NULL) == -1 && !resource_gone()) {
        die_syscall("msgctl(IPC_RMID, osierocona)");
    }
}

static void remove_stale_semaphores(key_t key)
{
    int id = semget(key, 0, 0);

    if (id == -1) {
        if (errno != ENOENT)
            die_syscall("semget(osierocone)");
    } else if (semctl(id, 0, IPC_RMID) == -1 && !resource_gone()) {
        die_syscall("semctl(IPC_RMID, osierocone)");
    }
}

static void remove_stale_shm(key_t key)
{
    int id = shmget(key, 0, 0);

    if (id == -1) {
        if (errno != ENOENT)
            die_syscall("shmget(osierocony)");
    } else if (shmctl(id, IPC_RMID, NULL) == -1 && !resource_gone()) {
        die_syscall("shmctl(IPC_RMID, osierocony)");
    }
}

/* Usuwa zasoby po zabitym kierowniku. Wymaga blokady .ipc_key: dowodzi ona, że ich
 * właściciel nie żyje. Plik zostaje, bo na nim powstaną nowe zasoby */
static void remove_stale_ipc(void)
{
    for (int i = 0; i < QUEUE_COUNT; i++)
        remove_stale_queue(make_key(queue_proj[i]));
    remove_stale_semaphores(make_key(PROJ_SEM));
    remove_stale_shm(make_key(PROJ_SHM));
}

/* PID twórcy istniejącego SHM, tylko do komunikatu; 0, gdy nie da się go ustalić */
static pid_t find_manager_pid(void)
{
    struct shmid_ds info;
    key_t key = ftok(IPC_KEY_PATH, PROJ_SHM);
    int id;

    if (key == -1)
        return 0;
    id = shmget(key, 0, 0);
    if (id == -1 || shmctl(id, IPC_STAT, &info) == -1)
        return 0;
    return manager_alive(info.shm_cpid) ? info.shm_cpid : 0;
}

static _Noreturn void die_manager_running(void)
{
    pid_t pid = find_manager_pid();

    if (pid > 0)
        die_msg("kierownik już działa (pid=%ld), drugi nie może wystartować", (long)pid);
    die_msg("inny kierownik już działa albo właśnie startuje lub kończy pracę");
}

static int open_key_file(void)
{
    int fd;

    do {
        fd = open(IPC_KEY_PATH, O_RDWR | O_CREAT | O_CLOEXEC, IPC_PERMS);
    } while (fd == -1 && errno == EINTR);
    if (fd == -1)
        die_syscall("open(" IPC_KEY_PATH ")");
    return fd;
}

static void close_key_file(int fd)
{
    /* Na Linuksie po EINTR deskryptor jest już zamknięty, więc nie wolno ponawiać */
    if (close(fd) == -1 && errno != EINTR)
        warn_syscall("close(" IPC_KEY_PATH ")");
}

/* Zwraca 1 po zdobyciu blokady, 0 gdy trzyma ją inny kierownik */
static int try_lock(int fd)
{
    int rc;

    do {
        rc = flock(fd, LOCK_EX | LOCK_NB);
    } while (rc == -1 && errno == EINTR);
    if (rc == 0)
        return 1;
    if (errno != EWOULDBLOCK)
        die_syscall("flock(" IPC_KEY_PATH ")");
    return 0;
}

/* Kończący się kierownik mógł usunąć plik między open() a flock(): wtedy blokada
 * dotyczy skasowanego i-węzła i nikogo już nie zatrzyma */
static int is_current_key_file(int fd)
{
    struct stat locked, current;

    if (fstat(fd, &locked) == -1)
        die_syscall("fstat(" IPC_KEY_PATH ")");
    if (stat(IPC_KEY_PATH, &current) == -1) {
        if (errno != ENOENT)
            die_syscall("stat(" IPC_KEY_PATH ")");
        return 0;
    }
    return locked.st_dev == current.st_dev && locked.st_ino == current.st_ino;
}

/* Zajmuje .ipc_key na wyłączność; gdy trzyma go inny kierownik, kończy proces */
static void lock_key_file(void)
{
    for (int i = 0; i < KEY_LOCK_ATTEMPTS; i++) {
        int fd = open_key_file();

        if (!try_lock(fd)) {
            close_key_file(fd);
            die_manager_running();
        }
        if (is_current_key_file(fd)) {
            /* Dopiero teraz plik jest nasz i ipc_destroy() może go usunąć */
            lock_fd = fd;
            /* Plik mógł już istnieć z innymi prawami */
            if (fchmod(lock_fd, IPC_PERMS) == -1)
                die_syscall("fchmod(" IPC_KEY_PATH ")");
            return;
        }
        close_key_file(fd);
    }
    die_msg("nie udało się zablokować " IPC_KEY_PATH " w %d próbach", KEY_LOCK_ATTEMPTS);
}

/* Muteksy startują od 1, pozostałe semafory (pass-the-baton) od 0 */
static void init_semaphores(void)
{
    unsigned short values[SEM_TOTAL] = {
        [SEM_SHM_MUTEX] = 1,
        [SEM_LOG_MUTEX] = 1,
    };
    union semun arg = { .array = values };

    if (semctl(sem_id, 0, SETALL, arg) == -1)
        die_syscall("semctl(SETALL)");
}

/* Kasy zostają CS_CLOSED z pid = 0, dopóki nie wystartują procesy kasjerów */
static void init_state(const SimConfig *cfg)
{
    memset(state, 0, sizeof(*state));
    state->manager_pid = owner_pid;
    state->sim_minutes = cfg->start_minutes;
    state->ms_per_sim_min = cfg->ms_per_sim_min;
    state->parking_free = NUM_PARKING;

    for (int i = 0; i < NUM_STATIONS; i++) {
        state->stations[i].status = ST_OPEN;
        state->stations[i].meter_cleared = 1;
    }
    for (int i = 0; i < NUM_CASHIERS; i++)
        state->cashiers[i].status = CS_CLOSED;
}

StationState *ipc_create(const SimConfig *cfg)
{
    void *addr;

    /* Dziecko po fork() bez exec() przejęłoby uchwyty rodzica i usunęło jego zasoby */
    if (owner_pid != 0)
        die_msg("ipc_create: zasoby IPC są już utworzone (właściciel pid=%ld)",
                (long)owner_pid);
    /* Inaczej ipc_destroy() uznałoby dołączone zasoby za własne */
    if (state != NULL)
        die_msg("ipc_create: proces jest już dołączony do zasobów IPC");

    /* Przed pierwszym zasobem, żeby ipc_destroy() posprzątało też po błędzie w połowie */
    owner_pid = getpid();
    lock_key_file();
    remove_stale_ipc();

    shm_id = shmget(make_key(PROJ_SHM), sizeof(StationState), IPC_CREATE_FLAGS);
    if (shm_id == -1)
        die_syscall("shmget");

    sem_id = semget(make_key(PROJ_SEM), SEM_TOTAL, IPC_CREATE_FLAGS);
    if (sem_id == -1)
        die_syscall("semget");

    for (int i = 0; i < QUEUE_COUNT; i++) {
        queue_ids[i] = msgget(make_key(queue_proj[i]), IPC_CREATE_FLAGS);
        if (queue_ids[i] == -1)
            die_syscall("msgget");
    }

    init_semaphores();

    addr = shmat(shm_id, NULL, 0);
    if (addr == (void *)-1)
        die_syscall("shmat");
    state = addr;
    init_state(cfg);

    return state;
}

void ipc_destroy(void)
{
    /* Dziecko po fork() dziedziczy uchwyty i callback z err_init() */
    if (getpid() != owner_pid)
        return;

    if (state != NULL) {
        if (shmdt(state) == -1)
            warn_syscall("shmdt");
        state = NULL;
    }
    for (int i = 0; i < QUEUE_COUNT; i++) {
        if (queue_ids[i] == -1)
            continue;
        if (msgctl(queue_ids[i], IPC_RMID, NULL) == -1)
            warn_syscall("msgctl(IPC_RMID)");
        queue_ids[i] = -1;
    }
    if (sem_id != -1) {
        if (semctl(sem_id, 0, IPC_RMID) == -1)
            warn_syscall("semctl(IPC_RMID)");
        sem_id = -1;
    }
    if (shm_id != -1) {
        if (shmctl(shm_id, IPC_RMID, NULL) == -1)
            warn_syscall("shmctl(IPC_RMID)");
        shm_id = -1;
    }
    /* Najpierw unlink(), potem zwolnienie blokady: odwrotnie skasowalibyśmy plik
     * kierownika, który zdążyłby go w tej chwili zająć */
    if (lock_fd != -1) {
        if (unlink(IPC_KEY_PATH) == -1)
            warn_syscall("unlink(" IPC_KEY_PATH ")");
        close_key_file(lock_fd);
        lock_fd = -1;
    }
    owner_pid = 0;
}

/* ENOENT: nie ma .ipc_key albo zasobu, czyli kierownik nie wystartował lub już posprzątał */
static _Noreturn void die_attach(const char *what)
{
    if (errno == ENOENT)
        die_msg("brak zasobów IPC (%s): kierownik nie działa", what);
    die_syscall(what);
}

static key_t attach_key(int proj_id)
{
    key_t key = ftok(IPC_KEY_PATH, proj_id);

    if (key == -1)
        die_attach("ftok(" IPC_KEY_PATH ")");
    return key;
}

StationState *ipc_attach(void)
{
    struct shmid_ds info;
    void *addr;
    pid_t pid;

    if (state != NULL || owner_pid != 0)
        die_msg("ipc_attach: proces ma już podpięte zasoby IPC");

    /* Rozmiar 0, żeby niezgodny segment wykryło IPC_STAT, a nie ogólne EINVAL */
    shm_id = shmget(attach_key(PROJ_SHM), 0, 0);
    if (shm_id == -1)
        die_attach("shmget");

    sem_id = semget(attach_key(PROJ_SEM), SEM_TOTAL, 0);
    if (sem_id == -1)
        die_attach("semget");

    for (int i = 0; i < QUEUE_COUNT; i++) {
        queue_ids[i] = msgget(attach_key(queue_proj[i]), 0);
        if (queue_ids[i] == -1)
            die_attach("msgget");
    }

    if (shmctl(shm_id, IPC_STAT, &info) == -1)
        die_syscall("shmctl(IPC_STAT)");
    if (info.shm_segsz != sizeof(StationState))
        die_msg("zły rozmiar pamięci dzielonej: %zu B zamiast %zu B (inna wersja programu?)",
                (size_t)info.shm_segsz, sizeof(StationState));

    addr = shmat(shm_id, NULL, 0);
    if (addr == (void *)-1)
        die_syscall("shmat");
    state = addr;

    /* Po kill -9 na kierowniku zasoby zostają w systemie, ale nikt ich już nie obsługuje */
    pid = state->manager_pid;
    if (!manager_alive(pid)) {
        ipc_detach();
        die_msg("kierownik (pid=%ld) nie działa, zostały po nim osierocone zasoby IPC",
                (long)pid);
    }

    return state;
}

void ipc_detach(void)
{
    /* Właściciel sprząta przez ipc_destroy(); wyzerowanie uchwytów osierociłoby zasoby */
    if (getpid() == owner_pid)
        return;

    if (state != NULL && shmdt(state) == -1)
        warn_syscall("shmdt");
    state = NULL;
    shm_id = -1;
    sem_id = -1;
    for (int i = 0; i < QUEUE_COUNT; i++)
        queue_ids[i] = -1;
}

static int sem_change(int sem_num, int delta, int flags)
{
    struct sembuf op = {
        .sem_num = (unsigned short)sem_num,
        .sem_op = (short)delta,
        .sem_flg = (short)flags,
    };

    return semop(sem_id, &op, 1);
}

static int sem_change_retry(int sem_num, int delta, int flags)
{
    int rc;

    do {
        rc = sem_change(sem_num, delta, flags);
    } while (rc == -1 && errno == EINTR);
    return rc;
}

static IpcResult sem_result(int rc, const char *what)
{
    if (rc == 0)
        return IPC_OK;
    if (resource_gone())
        return IPC_REMOVED;
    die_syscall(what);
}

static int is_mutex(int sem_num)
{
    return sem_num == SEM_SHM_MUTEX || sem_num == SEM_LOG_MUTEX;
}

/* Pomylenie muteksu z semaforem pass-the-baton zepsułoby SEM_UNDO, więc to też błąd */
static void check_sem(const char *func, int sem_num, int want_mutex)
{
    if (sem_num < 0 || sem_num >= SEM_TOTAL)
        die_msg("%s: indeks semafora %d spoza zakresu 0..%d", func, sem_num, SEM_TOTAL - 1);
    if (is_mutex(sem_num) != want_mutex)
        die_msg("%s: semafor %d %s muteksem", func, sem_num, want_mutex ? "nie jest" : "jest");
    if (sem_id == -1)
        die_msg("%s: proces nie ma podpiętych zasobów IPC", func);
}

IpcResult ipc_mutex_lock(int sem_num)
{
    check_sem(__func__, sem_num, 1);
    return sem_result(sem_change_retry(sem_num, -1, SEM_UNDO), "semop(blokada muteksu)");
}

IpcResult ipc_mutex_unlock(int sem_num)
{
    check_sem(__func__, sem_num, 1);
    return sem_result(sem_change_retry(sem_num, 1, SEM_UNDO), "semop(zwolnienie muteksu)");
}

/* Bez SEM_UNDO: podnosi inny proces, więc cofnięcie P po śmierci dodałoby fałszywy sygnał */
IpcResult ipc_sem_wait(int sem_num)
{
    int rc;

    check_sem(__func__, sem_num, 0);
    rc = sem_change(sem_num, -1, 0);
    if (rc == -1 && errno == EINTR)
        return IPC_INTR;
    return sem_result(rc, "semop(P)");
}

IpcResult ipc_sem_post(int sem_num, int n)
{
    check_sem(__func__, sem_num, 0);
    if (n < 0 || n > SEM_VALUE_LIMIT)
        die_msg("%s: liczba budzonych %d spoza zakresu 0..%d", __func__, n, SEM_VALUE_LIMIT);
    /* semop() z sem_op = 0 czekałby, aż semafor spadnie do zera */
    if (n == 0)
        return IPC_OK;
    return sem_result(sem_change_retry(sem_num, n, 0), "semop(V)");
}

static void check_cashier(const char *func, int cashier_idx)
{
    if (cashier_idx < 0 || cashier_idx >= NUM_CASHIERS)
        die_msg("%s: indeks kasy %d spoza zakresu 0..%d", func, cashier_idx, NUM_CASHIERS - 1);
}

static void check_queue(const char *func, int queue, const CashierMsg *msg)
{
    if (msg == NULL)
        die_msg("%s: brak bufora komunikatu (NULL)", func);
    if (queue_ids[queue] == -1)
        die_msg("%s: proces nie ma podpiętych zasobów IPC", func);
}

/* EINTR wraca do wywołującego, żeby sprawdził flagi pożaru i zamknięcia */
static IpcResult msg_result(ssize_t rc, const char *what)
{
    if (rc != -1)
        return IPC_OK;
    if (errno == EINTR)
        return IPC_INTR;
    if (resource_gone())
        return IPC_REMOVED;
    die_syscall(what);
}

IpcResult ipc_send_cashier(int cashier_idx, const CashierMsg *msg)
{
    check_cashier(__func__, cashier_idx);
    check_queue(__func__, cashier_idx, msg);
    /* Innego typu kasa nigdy by nie odebrała albo msgsnd() zwróciłoby mylące EINVAL */
    if (msg->mtype != MSG_TYPE_VIP && msg->mtype != MSG_TYPE_NORMAL &&
        msg->mtype != MSG_TYPE_INTERNAL)
        die_msg("%s: nieprawidłowy typ komunikatu %ld", __func__, msg->mtype);
    return msg_result(msgsnd(queue_ids[cashier_idx], msg, CASHIER_MSG_PAYLOAD, 0),
                      "msgsnd(kasa)");
}

IpcResult ipc_recv_cashier(int cashier_idx, CashierMsg *out)
{
    check_cashier(__func__, cashier_idx);
    check_queue(__func__, cashier_idx, out);
    return msg_result(msgrcv(queue_ids[cashier_idx], out, CASHIER_MSG_PAYLOAD,
                             MSG_CASHIER_RCV_TYPE, 0),
                      "msgrcv(kasa)");
}

IpcResult ipc_send_reply(const CashierMsg *msg)
{
    check_queue(__func__, QUEUE_REPLY, msg);
    if (msg->mtype <= 0)
        die_msg("%s: nieprawidłowy PID adresata %ld", __func__, msg->mtype);
    return msg_result(msgsnd(queue_ids[QUEUE_REPLY], msg, CASHIER_MSG_PAYLOAD, 0),
                      "msgsnd(potwierdzenie)");
}

IpcResult ipc_recv_reply(pid_t driver_pid, CashierMsg *out)
{
    check_queue(__func__, QUEUE_REPLY, out);
    /* 0 odebrałoby cudze potwierdzenie, a wartość ujemna - każde z PID-em do |driver_pid| */
    if (driver_pid <= 0)
        die_msg("%s: nieprawidłowy PID kierowcy %ld", __func__, (long)driver_pid);
    return msg_result(msgrcv(queue_ids[QUEUE_REPLY], out, CASHIER_MSG_PAYLOAD,
                             (long)driver_pid, 0),
                      "msgrcv(potwierdzenie)");
}

IpcResult ipc_notify_cashier(int cashier_idx)
{
    CashierMsg msg = { .mtype = MSG_TYPE_INTERNAL, .station_id = -1 };
    int rc;

    check_cashier(__func__, cashier_idx);
    check_queue(__func__, cashier_idx, &msg);
    do {
        rc = msgsnd(queue_ids[cashier_idx], &msg, CASHIER_MSG_PAYLOAD, IPC_NOWAIT);
    } while (rc == -1 && errno == EINTR);
    if (rc == -1 && errno == EAGAIN)
        return IPC_OK;
    return msg_result(rc, "msgsnd(powiadomienie kasy)");
}

CashierLoad ipc_read_load(const StationState *st)
{
    CashierLoad load = { .now = st->sim_minutes };

    for (int i = 0; i < NUM_CASHIERS; i++) {
        const CashierSlot *slot = &st->cashiers[i];

        load.clients += slot->queue_len;
        load.open_count += slot->status == CS_OPEN;
        if (slot->queue_len > load.longest_queue)
            load.longest_queue = slot->queue_len;
    }
    return load;
}

int ipc_min_open_cashiers(int sim_minutes)
{
    if (sim_minutes >= DAY_START_MINUTES && sim_minutes < DAY_END_MINUTES)
        return MIN_CASHIERS_DAY;
    return MIN_CASHIERS_NIGHT;
}

static int any_queue_too_long(const StationState *st)
{
    for (int i = 0; i < NUM_CASHIERS; i++) {
        if (st->cashiers[i].queue_len > QUEUE_OPEN_LIMIT)
            return 1;
    }
    return 0;
}

/* Pierwsza działająca kasa dynamiczna w podanym stanie lub -1 */
static int find_dynamic_cashier(const StationState *st, CashierStatus status)
{
    for (int i = 1; i < NUM_CASHIERS; i++) {
        if (st->cashiers[i].pid != 0 && st->cashiers[i].status == status)
            return i;
    }
    return -1;
}

IpcResult ipc_open_cashier(StationState *st, int *opened_idx)
{
    int open_count = 1; /* Kasa 1 zawsze: przy starcie Kasa 2 nie może otworzyć się za nią */
    int idx;

    *opened_idx = -1;
    for (int i = 1; i < NUM_CASHIERS; i++)
        open_count += st->cashiers[i].status == CS_OPEN;
    if (open_count >= ipc_min_open_cashiers(st->sim_minutes) && !any_queue_too_long(st))
        return IPC_OK;

    /* Zamykana kasa jeszcze nie śpi: zbędne V obudziłoby ją dopiero po następnym zamknięciu */
    idx = find_dynamic_cashier(st, CS_CLOSING);
    if (idx == -1) {
        idx = find_dynamic_cashier(st, CS_CLOSED);
        if (idx == -1)
            return IPC_OK;
        if (ipc_sem_post(SEM_CASHIER_WAKE_BASE + idx, 1) != IPC_OK)
            return IPC_REMOVED;
    }
    st->cashiers[idx].status = CS_OPEN;
    *opened_idx = idx;
    return IPC_OK;
}

int ipc_close_cashier(StationState *st)
{
    int open_count = 0, clients = 0, idx = -1;

    for (int i = 0; i < NUM_CASHIERS; i++) {
        open_count += st->cashiers[i].status == CS_OPEN;
        clients += st->cashiers[i].queue_len;
    }
    /* Bez warunku o długiej kolejce kasa zamykałaby się tuż po otwarciu (np. 6 i 0 osób) */
    if (open_count <= ipc_min_open_cashiers(st->sim_minutes) ||
        clients >= CLOSE_LOAD_LIMIT * (open_count - 1) || any_queue_too_long(st))
        return -1;

    for (int i = 1; i < NUM_CASHIERS; i++) {
        if (st->cashiers[i].status != CS_OPEN)
            continue;
        /* Przy remisie zamyka dalszą kasę, bo otwierana jest najpierw bliższa */
        if (idx == -1 || st->cashiers[i].queue_len <= st->cashiers[idx].queue_len)
            idx = i;
    }
    if (idx != -1)
        st->cashiers[idx].status = CS_CLOSING;
    return idx;
}

/* Bez die_syscall(): awaria logu nie może przerwać ewakuacji ani sprzątania */
static int log_mutex_change(int delta, const char *what)
{
    if (sem_id == -1)
        return -1;
    if (sem_change_retry(SEM_LOG_MUTEX, delta, SEM_UNDO) == 0)
        return 0;
    if (!resource_gone())
        warn_syscall(what);
    return -1;
}

int ipc_log_lock(void *ctx)
{
    (void)ctx;
    return log_mutex_change(-1, "semop(blokada logu)");
}

int ipc_log_unlock(void *ctx)
{
    (void)ctx;
    return log_mutex_change(1, "semop(zwolnienie logu)");
}
