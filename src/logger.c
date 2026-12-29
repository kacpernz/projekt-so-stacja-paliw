#include "logger.h"
#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define LOG_LINE_SIZE   512
#define MINUTES_PER_DAY (24 * 60)

static int log_fd = -1;
static const char *log_role = "?";
static LogSyncFn log_lock = NULL;
static LogSyncFn log_unlock = NULL;
static void *log_sync_ctx = NULL;

void log_open(const char *role)
{
    log_close();
    if (role != NULL)
        log_role = role;

    if (mkdir(LOG_DIR, 0700) == -1 && errno != EEXIST)
        die_syscall("mkdir(" LOG_DIR ")");

    do {
        log_fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    } while (log_fd == -1 && errno == EINTR);
    if (log_fd == -1)
        die_syscall("open(" LOG_PATH ")");
}

void log_set_sync(LogSyncFn lock, LogSyncFn unlock, void *ctx)
{
    log_lock = lock;
    log_unlock = unlock;
    log_sync_ctx = ctx;
}

/* Po EINTR zawsze ponawia, żeby sygnał (np. pożar) nie uciął wpisu w połowie */
static int write_all(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, buf, len);

        if (n == -1) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

/* Składa wpis zakończony '\n' (za długi obcina); zwraca długość lub -1 */
static int format_line(char *buf, size_t size, int sim_minutes,
                       const char *fmt, va_list args)
{
    char when[] = "--:--";
    int len, msg_len;

    if (sim_minutes >= 0) {
        int minutes = sim_minutes % MINUTES_PER_DAY;

        when[0] = (char)('0' + minutes / 60 / 10);
        when[1] = (char)('0' + minutes / 60 % 10);
        when[3] = (char)('0' + minutes % 60 / 10);
        when[4] = (char)('0' + minutes % 60 % 10);
    }

    len = snprintf(buf, size, "[%s] [%s pid=%ld] ", when, log_role, (long)getpid());
    if (len < 0)
        return -1;
    if ((size_t)len < size) {
        msg_len = vsnprintf(buf + len, size - (size_t)len, fmt, args);
        if (msg_len < 0)
            return -1;
        len += msg_len;
    }
    /* Ostatni bajt bufora zajmuje '\0', więc '\n' trafia najdalej w jego miejsce */
    if ((size_t)len > size - 1)
        len = (int)size - 1;
    buf[len++] = '\n';
    return len;
}

void log_event(int sim_minutes, const char *fmt, ...)
{
    int saved_errno = errno;
    char line[LOG_LINE_SIZE];
    va_list args;
    int len, locked;

    if (log_fd == -1)
        return;

    va_start(args, fmt);
    len = format_line(line, sizeof(line), sim_minutes, fmt, args);
    va_end(args);

    if (len == -1) {
        warn_syscall("snprintf(log)");
    } else {
        /* Bez blokady (np. IPC już usunięte) wpis i tak powstaje: O_APPEND dopisuje na końcu */
        locked = log_lock != NULL && log_lock(log_sync_ctx) == 0;
        if (write_all(log_fd, line, (size_t)len) == -1)
            warn_syscall("write(" LOG_PATH ")");
        if (locked && log_unlock != NULL)
            log_unlock(log_sync_ctx);
    }
    errno = saved_errno;
}

void log_close(void)
{
    int fd = log_fd;

    if (fd == -1)
        return;
    log_fd = -1;
    /* Na Linuksie po EINTR deskryptor jest już zamknięty, więc nie wolno ponawiać */
    if (close(fd) == -1 && errno != EINTR)
        warn_syscall("close(" LOG_PATH ")");
}
