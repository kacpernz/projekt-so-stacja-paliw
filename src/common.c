#include "common.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define ERR_BUF_SIZE 512

static const char *err_proc_name = "?";
static CleanupFn err_cleanup = NULL;
static int err_cleanup_started = 0;

void err_init(const char *proc_name, CleanupFn cleanup)
{
    if (proc_name != NULL)
        err_proc_name = proc_name;
    err_cleanup = cleanup;
}

static _Noreturn void err_exit(void)
{
    /* Flaga ustawiana przed wywołaniem: błąd w trakcie sprzątania nie uruchomi go ponownie */
    if (err_cleanup != NULL && !err_cleanup_started) {
        err_cleanup_started = 1;
        err_cleanup();
    }
    exit(EXIT_FAILURE);
}

/* Cały kontekst trafia do jednego perror(), żeby wpisy różnych procesów się nie przeplatały */
static void report_syscall(const char *file, int line, const char *what, int err)
{
    char buf[ERR_BUF_SIZE];

    snprintf(buf, sizeof(buf), "%s[%ld] %s:%d: %s",
             err_proc_name, (long)getpid(), file, line, what);
    errno = err;
    perror(buf);
}

_Noreturn void die_syscall_at(const char *file, int line, const char *what)
{
    int saved_errno = errno;

    report_syscall(file, line, what, saved_errno);
    err_exit();
}

void warn_syscall_at(const char *file, int line, const char *what)
{
    int saved_errno = errno;

    report_syscall(file, line, what, saved_errno);
    errno = saved_errno;
}

_Noreturn void die_msg_at(const char *file, int line, const char *fmt, ...)
{
    char msg[ERR_BUF_SIZE];
    va_list args;

    va_start(args, fmt);
    vsnprintf(msg, sizeof(msg), fmt, args);
    va_end(args);

    fprintf(stderr, "%s[%ld] %s:%d: %s\n",
            err_proc_name, (long)getpid(), file, line, msg);
    err_exit();
}
