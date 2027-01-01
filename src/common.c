#include "common.h"

#include <ctype.h>
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

#define ERR_BUF_SIZE 512

#define NSEC_PER_SEC  1000000000L
#define NSEC_PER_MSEC 1000000L

#define MAX_MS_PER_SIM_MIN    60000
#define MAX_ARRIVALS_PER_HOUR 3600

/* Kierownik, kasjerzy i zapas na inne procesy użytkownika (powłoka, ssh, edytor) */
#define NPROC_RESERVE (1 + NUM_CASHIERS + 60)
/* Maksymalna wartość semafora Systemu V: tylu czekających da się obudzić naraz */
#define MAX_DRIVERS_HARD 32767

/* Wartość spoza zakresu char, bo --no-ui nie ma krótkiego odpowiednika */
#define OPT_NO_UI 256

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

int parse_long(const char *str, long min, long max, long *out)
{
    char *endptr;
    long value;

    if (str == NULL || *str == '\0')
        return -1;

    errno = 0;
    value = strtol(str, &endptr, 10);
    if (errno == ERANGE || endptr == str || *endptr != '\0')
        return -1;
    if (value < min || value > max)
        return -1;

    *out = value;
    return 0;
}

static const char *const fuel_names[FUEL_COUNT] = {
    [FUEL_E5] = "E5",   [FUEL_E10] = "E10", [FUEL_B7] = "B7",
    [FUEL_B10] = "B10", [FUEL_LPG] = "LPG", [FUEL_CNG] = "CNG",
    [FUEL_LNG] = "LNG", [FUEL_H2] = "H2",   [FUEL_EV] = "EV",
    [FUEL_NONE] = "NONE",
};

static const char *const vehicle_names[VEHICLE_COUNT] = {
    [VEHICLE_CAR] = "CAR", [VEHICLE_TRUCK] = "TRUCK", [VEHICLE_BUS] = "BUS",
};

static const char *const mode_names[MODE_COUNT] = {
    [MODE_TANK] = "TANK", [MODE_CHARGE] = "CHARGE", [MODE_SHOP] = "SHOP",
};

/* Zwraca indeks nazwy w tablicy lub -1; wielkość liter ma znaczenie */
static int find_name(const char *str, const char *const *names, int count)
{
    for (int i = 0; i < count; i++) {
        if (strcmp(str, names[i]) == 0)
            return i;
    }
    return -1;
}

int parse_fuel(const char *str, FuelType *out)
{
    int i = find_name(str, fuel_names, FUEL_COUNT);

    if (i == -1)
        return -1;
    *out = (FuelType)i;
    return 0;
}

int parse_vehicle(const char *str, VehicleType *out)
{
    int i = find_name(str, vehicle_names, VEHICLE_COUNT);

    if (i == -1)
        return -1;
    *out = (VehicleType)i;
    return 0;
}

int parse_mode(const char *str, DriverMode *out)
{
    int i = find_name(str, mode_names, MODE_COUNT);

    if (i == -1)
        return -1;
    *out = (DriverMode)i;
    return 0;
}

static struct timespec monotonic_now(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) == -1)
        die_syscall("clock_gettime(CLOCK_MONOTONIC)");
    return now;
}

struct timespec deadline_after_ms(long ms)
{
    struct timespec deadline = monotonic_now();

    deadline.tv_sec += ms / 1000;
    deadline.tv_nsec += ms % 1000 * NSEC_PER_MSEC;
    if (deadline.tv_nsec >= NSEC_PER_SEC) {
        deadline.tv_sec++;
        deadline.tv_nsec -= NSEC_PER_SEC;
    }
    return deadline;
}

int time_left(const struct timespec *deadline, struct timespec *left)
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

static int parse_int_opt(int opt, const char *arg, int min, int max)
{
    long value;

    if (parse_long(arg, min, max, &value) == -1)
        die_msg("-%c: nieprawidłowa wartość '%s' (oczekiwano liczby całkowitej %d..%d)",
                opt, arg, min, max);
    return (int)value;
}

/* Ścisły format HH:MM; zwraca minuty od 00:00 */
static int parse_start_time(const char *arg)
{
    long hours, minutes;

    /* strtol przyjąłby też znak i spacje, stąd osobne sprawdzenie cyfr */
    if (strlen(arg) == 5 && arg[2] == ':' &&
        isdigit((unsigned char)arg[0]) && isdigit((unsigned char)arg[1]) &&
        isdigit((unsigned char)arg[3]) && isdigit((unsigned char)arg[4])) {
        char hh[3] = { arg[0], arg[1], '\0' };

        if (parse_long(hh, 0, 23, &hours) == 0 &&
            parse_long(arg + 3, 0, 59, &minutes) == 0)
            return (int)(hours * 60 + minutes);
    }
    die_msg("-s: nieprawidłowa godzina '%s' (oczekiwano HH:MM, 00:00..23:59)", arg);
}

static void check_process_limit(int max_drivers)
{
    struct rlimit lim;

    if (getrlimit(RLIMIT_NPROC, &lim) == -1)
        die_syscall("getrlimit(RLIMIT_NPROC)");

    if (lim.rlim_cur != RLIM_INFINITY) {
        rlim_t allowed = lim.rlim_cur > NPROC_RESERVE ? lim.rlim_cur - NPROC_RESERVE : 0;

        if ((rlim_t)max_drivers > allowed)
            die_msg("-m: %d kierowców przekracza bezpieczny limit %llu "
                    "(RLIMIT_NPROC = %llu, rezerwa = %d)",
                    max_drivers, (unsigned long long)allowed,
                    (unsigned long long)lim.rlim_cur, NPROC_RESERVE);
    }
    if (max_drivers > MAX_DRIVERS_HARD)
        die_msg("-m: %d kierowców przekracza maksimum programu (%d)",
                max_drivers, MAX_DRIVERS_HARD);
}

static void print_usage(const char *prog)
{
    printf("Użycie: %s [opcje]\n"
           "  -m N        maks. liczba aktywnych kierowców (domyślnie %d; ograniczone przez RLIMIT_NPROC)\n"
           "  -t MS       ms rzeczywiste na minutę symulacji, 1..%d (domyślnie %d)\n"
           "  -r N        przyjazdy na godzinę symulacji, 1..%d (domyślnie %d)\n"
           "  -s HH:MM    godzina startu, 00:00..23:59 (domyślnie %02d:%02d)\n"
           "  -d N        łączny limit pojazdów, 0 = bez limitu (domyślnie %d)\n"
           "  --no-ui     bez podglądu w terminalu\n"
           "  -h, --help  ta pomoc\n",
           prog, DEFAULT_MAX_DRIVERS,
           MAX_MS_PER_SIM_MIN, DEFAULT_MS_PER_SIM_MIN,
           MAX_ARRIVALS_PER_HOUR, DEFAULT_ARRIVALS_PER_HOUR,
           DEFAULT_START_MINUTES / 60, DEFAULT_START_MINUTES % 60,
           DEFAULT_TOTAL_DRIVERS);
}

void parse_config(int argc, char **argv, SimConfig *cfg)
{
    static const struct option long_opts[] = {
        { "no-ui", no_argument, NULL, OPT_NO_UI },
        { "help",  no_argument, NULL, 'h' },
        { NULL, 0, NULL, 0 }
    };
    int opt;

    *cfg = (SimConfig){
        .max_drivers = DEFAULT_MAX_DRIVERS,
        .ms_per_sim_min = DEFAULT_MS_PER_SIM_MIN,
        .arrivals_per_hour = DEFAULT_ARRIVALS_PER_HOUR,
        .start_minutes = DEFAULT_START_MINUTES,
        .total_drivers = DEFAULT_TOTAL_DRIVERS,
        .no_ui = 0,
    };

    /* Początkowy ':' odróżnia brak argumentu (':') od złej opcji ('?') */
    opterr = 0;
    while ((opt = getopt_long(argc, argv, ":m:t:r:s:d:h", long_opts, NULL)) != -1) {
        switch (opt) {
        case 'm':
            cfg->max_drivers = parse_int_opt(opt, optarg, 1, INT_MAX);
            break;
        case 't':
            cfg->ms_per_sim_min = parse_int_opt(opt, optarg, 1, MAX_MS_PER_SIM_MIN);
            break;
        case 'r':
            cfg->arrivals_per_hour = parse_int_opt(opt, optarg, 1, MAX_ARRIVALS_PER_HOUR);
            break;
        case 's':
            cfg->start_minutes = parse_start_time(optarg);
            break;
        case 'd':
            cfg->total_drivers = parse_int_opt(opt, optarg, 0, INT_MAX);
            break;
        case OPT_NO_UI:
            cfg->no_ui = 1;
            break;
        case 'h':
            print_usage(argv[0]);
            exit(EXIT_SUCCESS);
        case ':':
            die_msg("-%c: brak wymaganej wartości (zob. --help)", optopt);
        default:
            /* Dla długich opcji optopt nie jest znakiem */
            if (optopt > 0 && optopt < OPT_NO_UI)
                die_msg("nieprawidłowa opcja '-%c' (zob. --help)", optopt);
            die_msg("nieprawidłowa opcja '%s' (zob. --help)", argv[optind - 1]);
        }
    }
    if (optind < argc)
        die_msg("nieoczekiwany argument '%s' (zob. --help)", argv[optind]);

    /* Także wartość domyślna -m musi mieścić się w limicie */
    check_process_limit(cfg->max_drivers);
}
