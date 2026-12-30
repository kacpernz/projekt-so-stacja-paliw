#include "ipc.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

#define IPC_CREATE_FLAGS (IPC_CREAT | IPC_EXCL | IPC_PERMS)

/* Kolejki kas mają indeksy 0..NUM_CASHIERS-1, za nimi kolejka potwierdzeń */
enum { QUEUE_REPLY = NUM_CASHIERS, QUEUE_COUNT };

static const int queue_proj[QUEUE_COUNT] = {
    PROJ_MSG_CASHIER_1, PROJ_MSG_CASHIER_2, PROJ_MSG_CASHIER_3,
    [QUEUE_REPLY] = PROJ_MSG_REPLY,
};

/* Uchwyt różny od -1 (lub NULL) to zasób utworzony przez owner_pid albo, gdy owner_pid = 0,
 * tylko dołączony przez ipc_attach() */
static pid_t owner_pid = 0;
static int key_file_created = 0;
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

/* PID kierownika zapisany w istniejącym SHM; 0, gdy segmentu nie ma */
static pid_t read_manager_pid(key_t shm_key)
{
    struct shmid_ds info;
    const StationState *old;
    pid_t pid;
    /* Rozmiar 0 pasuje też do segmentu z innej wersji StationState */
    int id = shmget(shm_key, 0, 0);

    if (id == -1) {
        if (errno == ENOENT)
            return 0;
        die_syscall("shmget(istniejący)");
    }
    if (shmctl(id, IPC_STAT, &info) == -1) {
        if (resource_gone())
            return 0;
        die_syscall("shmctl(IPC_STAT)");
    }
    /* Przy innym rozmiarze manager_pid leży gdzie indziej, a twórcę segmentu zna jądro */
    if (info.shm_segsz != sizeof(StationState))
        return info.shm_cpid;

    old = shmat(id, NULL, SHM_RDONLY);
    if (old == (void *)-1) {
        if (resource_gone())
            return 0;
        die_syscall("shmat(SHM_RDONLY)");
    }
    pid = old->manager_pid;
    if (shmdt(old) == -1)
        die_syscall("shmdt");
    return pid;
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

/* Usuwa pozostałości po zabitym kierowniku; gdy kierownik działa, kończy proces.
 * Nie zmienia uchwytów właściciela, więc ipc_destroy() nie ruszy cudzych zasobów */
static void recover_stale_ipc(void)
{
    key_t shm_key = make_key(PROJ_SHM);
    key_t sem_key = make_key(PROJ_SEM);
    key_t queue_keys[QUEUE_COUNT];
    pid_t pid;

    for (int i = 0; i < QUEUE_COUNT; i++)
        queue_keys[i] = make_key(queue_proj[i]);

    pid = read_manager_pid(shm_key);
    if (manager_alive(pid))
        die_msg("kierownik już działa (pid=%ld), drugi nie może wystartować", (long)pid);

    for (int i = 0; i < QUEUE_COUNT; i++)
        remove_stale_queue(queue_keys[i]);
    remove_stale_semaphores(sem_key);
    remove_stale_shm(shm_key);

    /* Plik na końcu: bez niego nie dałoby się odtworzyć kluczy po przerwanym sprzątaniu */
    if (unlink(IPC_KEY_PATH) == -1 && errno != ENOENT)
        die_syscall("unlink(" IPC_KEY_PATH ")");
}

static int open_new_key_file(void)
{
    int fd;

    do {
        fd = open(IPC_KEY_PATH, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, IPC_PERMS);
    } while (fd == -1 && errno == EINTR);
    return fd;
}

static void create_key_file(void)
{
    int fd = open_new_key_file();

    /* Tylko jedna ponowna próba: kolejne EEXIST to równoległy start innego kierownika */
    if (fd == -1 && errno == EEXIST) {
        recover_stale_ipc();
        fd = open_new_key_file();
    }
    if (fd == -1)
        die_syscall("open(" IPC_KEY_PATH ")");
    /* Dopiero po udanym O_EXCL plik jest nasz i wolno go usunąć */
    key_file_created = 1;

    /* Na Linuksie po EINTR deskryptor jest już zamknięty, więc nie wolno ponawiać */
    if (close(fd) == -1 && errno != EINTR)
        die_syscall("close(" IPC_KEY_PATH ")");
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
    create_key_file();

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
    /* Plik na końcu: dopóki istnieje, O_EXCL nie wpuści drugiego kierownika */
    if (key_file_created) {
        if (unlink(IPC_KEY_PATH) == -1)
            warn_syscall("unlink(" IPC_KEY_PATH ")");
        key_file_created = 0;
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
