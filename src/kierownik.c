#include "common.h"
#include "ipc.h"
#include "logger.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>

static volatile sig_atomic_t stop_requested = 0;

static void handle_stop(int signo)
{
    int saved_errno = errno;

    (void)signo;
    stop_requested = 1;
    errno = saved_errno;
}

/* Rejestruje SIGINT i SIGTERM, po czym je blokuje: zostaną dostarczone dopiero
 * w sigsuspend(), więc nie zginą przed uśpieniem ani nie przerwą tworzenia IPC */
static void setup_stop_signals(sigset_t *old_mask)
{
    struct sigaction sa = { .sa_handler = handle_stop }; /* bez SA_RESTART */
    sigset_t stop_mask;

    if (sigemptyset(&sa.sa_mask) == -1 || sigemptyset(&stop_mask) == -1)
        die_syscall("sigemptyset");
    if (sigaddset(&stop_mask, SIGINT) == -1 || sigaddset(&stop_mask, SIGTERM) == -1)
        die_syscall("sigaddset");

    if (sigaction(SIGINT, &sa, NULL) == -1)
        die_syscall("sigaction(SIGINT)");
    if (sigaction(SIGTERM, &sa, NULL) == -1)
        die_syscall("sigaction(SIGTERM)");
    if (sigprocmask(SIG_BLOCK, &stop_mask, old_mask) == -1)
        die_syscall("sigprocmask(SIG_BLOCK)");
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
    SimConfig cfg;
    StationState *state;
    sigset_t old_mask;
    int now;

    err_init("kierownik", ipc_destroy);
    parse_config(argc, argv, &cfg);
    setup_stop_signals(&old_mask);

    /* Przed otwarciem logu: drugi kierownik kończy się tutaj i nie rusza cudzego pliku */
    state = ipc_create(&cfg);
    log_open("KIEROWNIK");
    log_set_sync(ipc_log_lock, ipc_log_unlock, NULL);

    if (read_sim_time(state, &now) != IPC_OK)
        die_msg("zasoby IPC zostały usunięte podczas startu");
    log_event(now,
              "start: max_kierowcow=%d ms_na_minute=%d przyjazdy_na_godzine=%d "
              "godzina_startu=%02d:%02d limit_pojazdow=%d no_ui=%d",
              cfg.max_drivers, cfg.ms_per_sim_min, cfg.arrivals_per_hour,
              cfg.start_minutes / 60, cfg.start_minutes % 60,
              cfg.total_drivers, cfg.no_ui);

    /* Tymczasowo: w Etapie 5 zastąpi to pętla epoll */
    while (!stop_requested) {
        if (sigsuspend(&old_mask) == -1 && errno != EINTR)
            die_syscall("sigsuspend");
    }

    if (read_sim_time(state, &now) != IPC_OK)
        now = LOG_NO_TIME;
    log_event(now, "zamknięcie: przerwano sygnałem, usuwanie zasobów IPC");

    log_set_sync(NULL, NULL, NULL);
    log_close();
    ipc_destroy();

    return EXIT_SUCCESS;
}
