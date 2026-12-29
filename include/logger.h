#ifndef LOGGER_H
#define LOGGER_H

#define LOG_DIR  "logs"
#define LOG_PATH LOG_DIR "/stacja.log"

#define LOG_NO_TIME (-1) /* czas symulacji nieznany: wpis z [--:--] */

/* Hak blokady: 0 = sukces, -1 = błąd (zgłasza go sam hak) */
typedef int (*LogSyncFn)(void *ctx);

/* Otwiera plik logu; role musi istnieć do log_close(). Przy błędzie kończy proces */
void log_open(const char *role);

/* Podpina blokadę wokół zapisu; NULL wyłącza synchronizację */
void log_set_sync(LogSyncFn lock, LogSyncFn unlock, void *ctx);

/* Dopisuje wpis "[HH:MM] [ROLA pid=PID] treść"; bez otwartego logu nic nie robi. Zachowuje errno */
void log_event(int sim_minutes, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

/* Zamyka plik logu; można wołać wielokrotnie */
void log_close(void);

#endif
