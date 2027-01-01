#ifndef COMMON_H
#define COMMON_H

#include <time.h>

/* Indeksy stanowisk: 0..5 uniwersalne, 6 z LPG, 7 dla ciężarówek i autobusów, 8..9 EV */
#define NUM_STATIONS 10
#define NUM_CASHIERS 3 /* 0 = bistro (całą dobę), 1..2 = dynamiczne */
#define NUM_PARKING  10

/* Domyślne parametry symulacji */
#define DEFAULT_MAX_DRIVERS      100
#define DEFAULT_MS_PER_SIM_MIN   50
#define DEFAULT_ARRIVALS_PER_HOUR 30
#define DEFAULT_START_MINUTES    (8 * 60 + 30)
#define DEFAULT_TOTAL_DRIVERS    0 /* 0 = bez limitu */

typedef enum {
    FUEL_E5 = 0,
    FUEL_E10,
    FUEL_B7,
    FUEL_B10,
    FUEL_LPG,
    FUEL_CNG, /* CNG, LNG i H2 są niedostępne na stacji */
    FUEL_LNG,
    FUEL_H2,
    FUEL_EV,
    FUEL_NONE,
    FUEL_COUNT
} FuelType;

typedef enum {
    VEHICLE_CAR = 0,
    VEHICLE_TRUCK,
    VEHICLE_BUS,
    VEHICLE_COUNT
} VehicleType;

typedef enum {
    MODE_TANK = 0,
    MODE_CHARGE,
    MODE_SHOP, /* tylko zakupy w pawilonie */
    MODE_COUNT
} DriverMode;

typedef struct {
    int max_drivers;       /* -m: maks. liczba aktywnych kierowców */
    int ms_per_sim_min;    /* -t: ms rzeczywiste na minutę symulacji */
    int arrivals_per_hour; /* -r: przyjazdy na godzinę symulacji */
    int start_minutes;     /* -s: start w minutach od 00:00 */
    int total_drivers;     /* -d: łączny limit pojazdów */
    int no_ui;             /* --no-ui */
} SimConfig;

typedef void (*CleanupFn)(void);

/* Ustawia nazwę procesu i opcjonalne sprzątanie wołane przed wyjściem po błędzie */
void err_init(const char *proc_name, CleanupFn cleanup);

/* Zgłasza błąd wywołania systemowego (perror) i kończy proces */
_Noreturn void die_syscall_at(const char *file, int line, const char *what);

/* Zgłasza błąd wywołania systemowego bez kończenia procesu; zachowuje errno */
void warn_syscall_at(const char *file, int line, const char *what);

/* Zgłasza błąd niezwiązany z errno i kończy proces */
_Noreturn void die_msg_at(const char *file, int line, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

#define die_syscall(what)  die_syscall_at(__FILE__, __LINE__, (what))
#define warn_syscall(what) warn_syscall_at(__FILE__, __LINE__, (what))
#define die_msg(...)       die_msg_at(__FILE__, __LINE__, __VA_ARGS__)

/* Parsuje liczbę z zakresu [min, max]; zwraca 0 lub -1 przy błędzie */
int parse_long(const char *str, long min, long max, long *out);

/* Zamieniają nazwę z argv (np. "E5", "TRUCK", "SHOP") na enum; zwracają 0 lub -1 */
int parse_fuel(const char *str, FuelType *out);
int parse_vehicle(const char *str, VehicleType *out);
int parse_mode(const char *str, DriverMode *out);

/* Zwraca termin odległy o ms >= 0 milisekund, według CLOCK_MONOTONIC */
struct timespec deadline_after_ms(long ms);

/* Zwraca 0, gdy termin już minął; inaczej 1 i pozostały czas w *left */
int time_left(const struct timespec *deadline, struct timespec *left);

/* Wypełnia konfigurację z argv; przy błędnych danych kończy proces */
void parse_config(int argc, char **argv, SimConfig *cfg);

#endif
