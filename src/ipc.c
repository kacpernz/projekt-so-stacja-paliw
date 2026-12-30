#include "ipc.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#define IPC_CREATE_FLAGS (IPC_CREAT | IPC_EXCL | IPC_PERMS)

/* Kolejki kas mają indeksy 0..NUM_CASHIERS-1, za nimi kolejka potwierdzeń */
enum { QUEUE_REPLY = NUM_CASHIERS, QUEUE_COUNT };

static const int queue_proj[QUEUE_COUNT] = {
    PROJ_MSG_CASHIER_1, PROJ_MSG_CASHIER_2, PROJ_MSG_CASHIER_3,
    [QUEUE_REPLY] = PROJ_MSG_REPLY,
};

/* Uchwyt różny od -1 (lub NULL) oznacza zasób utworzony przez owner_pid */
static pid_t owner_pid = 0;
static int key_file_created = 0;
static int shm_id = -1;
static int sem_id = -1;
static int queue_ids[QUEUE_COUNT] = { -1, -1, -1, -1 };
static StationState *state = NULL;

static void create_key_file(void)
{
    int fd;

    do {
        fd = open(IPC_KEY_PATH, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, IPC_PERMS);
    } while (fd == -1 && errno == EINTR);
    if (fd == -1)
        die_syscall("open(" IPC_KEY_PATH ")");
    /* Dopiero po udanym O_EXCL plik jest nasz i wolno go usunąć */
    key_file_created = 1;

    /* Na Linuksie po EINTR deskryptor jest już zamknięty, więc nie wolno ponawiać */
    if (close(fd) == -1 && errno != EINTR)
        die_syscall("close(" IPC_KEY_PATH ")");
}

static key_t make_key(int proj_id)
{
    key_t key = ftok(IPC_KEY_PATH, proj_id);

    if (key == -1)
        die_syscall("ftok(" IPC_KEY_PATH ")");
    return key;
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
