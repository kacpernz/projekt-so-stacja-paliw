#include "common.h"
#include "ipc.h"
#include "logger.h"

#include <stdio.h>
#include <stdlib.h>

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
    char role[16];
    long id;
    int now;

    err_init("kasjer", ipc_detach);
    if (argc != 2)
        die_msg("użycie: kasjer <id>, gdzie id = 1..%d", NUM_CASHIERS);
    if (parse_long(argv[1], 1, NUM_CASHIERS, &id) == -1)
        die_msg("nieprawidłowy numer kasy '%s' (oczekiwano 1..%d)",
                argv[1], NUM_CASHIERS);

    /* Przed otwarciem logu: bez kierownika proces kończy się tutaj i nie tworzy logs/ */
    state = ipc_attach();
    snprintf(role, sizeof(role), "KASJER%ld", id);
    log_open(role);
    log_set_sync(ipc_log_lock, ipc_log_unlock, NULL);

    if (read_sim_time(state, &now) == IPC_OK)
        log_event(now, "start: kasa %ld", id);
    else
        log_event(LOG_NO_TIME, "zasoby IPC usunięte przed startem, koniec pracy");

    log_set_sync(NULL, NULL, NULL);
    log_close();
    ipc_detach();

    return EXIT_SUCCESS;
}
