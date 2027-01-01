#ifndef IPC_H
#define IPC_H

#include "common.h"

#include <stddef.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/types.h>

#define IPC_KEY_PATH ".ipc_key"
#define IPC_PERMS    0600

/* Identyfikatory projektu dla ftok() */
#define PROJ_SHM           'S'
#define PROJ_SEM           'M'
#define PROJ_MSG_CASHIER_1 'A'
#define PROJ_MSG_CASHIER_2 'B'
#define PROJ_MSG_CASHIER_3 'C'
#define PROJ_MSG_REPLY     'R'

/* Indeksy w tablicy semaforów; *_BASE + indeks stanowiska lub kasy (od 0) */
enum {
    SEM_SHM_MUTEX = 0,
    SEM_LOG_MUTEX,
    SEM_STATION_QUEUE_BASE,
    SEM_STATION_METER_BASE = SEM_STATION_QUEUE_BASE + NUM_STATIONS,
    SEM_PARK_PRIO = SEM_STATION_METER_BASE + NUM_STATIONS,
    SEM_PARK_NORM,
    SEM_CASHIER_WAKE_BASE,
    SEM_READY = SEM_CASHIER_WAKE_BASE + NUM_CASHIERS,
    SEM_TOTAL
};

_Static_assert(SEM_TOTAL == 28, "tablica semaforów musi mieć 28 elementów");

/* Typy komunikatów w kolejkach kas; mniejszy mtype = wyższy priorytet */
#define MSG_TYPE_VIP      1L
#define MSG_TYPE_NORMAL   2L
#define MSG_TYPE_INTERNAL 3L /* obudzenie lub zakończenie kasy, odbierane na końcu */

/* msgtyp dla msgrcv() w kasie: -N odbiera tylko mtype <= N, od najmniejszego */
#define MSG_CASHIER_RCV_TYPE (-3L)

_Static_assert(MSG_TYPE_VIP > 0 && MSG_TYPE_VIP < MSG_TYPE_NORMAL &&
               MSG_TYPE_NORMAL < MSG_TYPE_INTERNAL,
               "zła kolejność priorytetów komunikatów");
_Static_assert(MSG_TYPE_INTERNAL <= -MSG_CASHIER_RCV_TYPE,
               "msgrcv() w kasie nie odbierze komunikatu wewnętrznego");

typedef enum { ST_OPEN = 0, ST_CLOSED = 1 } StationStatus;
typedef enum { CS_CLOSED = 0, CS_OPEN = 1, CS_CLOSING = 2 } CashierStatus;

typedef struct {
    StationStatus status;
    int bay_occupied;  /* 1 = na stanowisku stoi pojazd */
    int meter_cleared; /* 1 = licznik 0.00, 0 = czeka na zapłatę */
    int waiting_bay;   /* czekający na wjazd na stanowisko */
    int waiting_meter; /* 1 = pojazd na stanowisku czeka na 0.00 */
    pid_t current_pid; /* pojazd na stanowisku; 0 przy bay_occupied = 1 nie znaczy "wolne":
                        * stanowisko przekazano następnemu z kolejki, który je zaraz przejmie */
    pid_t unpaid_pid;  /* pojazd, który jeszcze nie zapłacił, 0 = brak */
} StationSlot;

typedef struct {
    CashierStatus status;
    pid_t pid;
    int queue_len;
    int served_count;
} CashierSlot;

/* Zawartość pamięci dzielonej; dostęp pod SEM_SHM_MUTEX */
typedef struct {
    int sim_minutes; /* minuty od 00:00 (0..1439) */
    int ms_per_sim_min;
    int sim_day;

    int station_closing; /* Sygnał 3: brak nowych wjazdów */
    int fire_alarm;      /* Sygnał 4: natychmiastowa ewakuacja */
    int active_drivers;
    int total_generated;
    int total_served;
    int total_rejected_fuel;

    StationSlot stations[NUM_STATIONS];
    CashierSlot cashiers[NUM_CASHIERS];

    int parking_free;
    int park_wait_prio;    /* czekający po tankowaniu, przed zapłatą */
    int park_wait_norm;    /* czekający klienci tylko-sklep */
    int park_granted_norm; /* miejsca przekazane przez SEM_PARK_NORM, jeszcze nieprzejęte */

    pid_t manager_pid;
} StationState;

typedef struct {
    long mtype;         /* MSG_TYPE_*, a w kolejce potwierdzeń PID kierowcy */
    pid_t driver_pid;
    int station_id;     /* 0..9 lub -1 przy samych zakupach */
    int has_bistro;
    int left_bay_early; /* 1 = odjechał na parking przed zapłatą */
    int amount_grosze;
    int result;         /* 0 = OK, -1 = przerwane (pożar) */
} CashierMsg;

/* Rozmiar dla msgsnd()/msgrcv(), czyli bez pola mtype */
#define CASHIER_MSG_PAYLOAD (sizeof(CashierMsg) - offsetof(CashierMsg, driver_pid))

_Static_assert(CASHIER_MSG_PAYLOAD <= 48, "payload CashierMsg przekracza 48 bajtów");

/* glibc nie definiuje tej unii, a wymaga jej semctl() */
union semun {
    int val;
    struct semid_ds *buf;
    unsigned short *array;
    struct seminfo *__buf;
};

/* Maksymalna wartość semafora Systemu V (SEMVMX), mieści się też w short sem_op */
#define SEM_VALUE_LIMIT 32767

/* Wynik operacji na semaforach i kolejkach; inne błędy kończą proces */
typedef enum {
    IPC_OK = 0,
    IPC_INTR = -1,   /* przerwane sygnałem: sprawdź flagi, potem ponów albo wyjdź */
    IPC_REMOVED = -2 /* zasoby IPC usunięte: koniec symulacji */
} IpcResult;

/* Tworzy .ipc_key i wszystkie zasoby IPC; zwraca podpięty, zainicjalizowany stan stacji.
 * Przy błędzie kończy proces, więc ipc_destroy() trzeba wcześniej podać do err_init() */
StationState *ipc_create(const SimConfig *cfg);

/* Usuwa zasoby utworzone przez ipc_create(); poza procesem właściciela nic nie robi.
 * Można wołać wielokrotnie */
void ipc_destroy(void);

/* Dołącza kasjera lub kierowcę do zasobów utworzonych przez kierownika i zwraca stan stacji.
 * Przy błędzie (np. kierownik nie działa) kończy proces */
StationState *ipc_attach(void);

/* Odłącza proces od zasobów, ale ich nie usuwa; w procesie właściciela nic nie robi.
 * Można wołać wielokrotnie */
void ipc_detach(void);

/* Blokada i zwolnienie muteksu (SEM_SHM_MUTEX, SEM_LOG_MUTEX) z SEM_UNDO.
 * Po EINTR ponawiają, więc zwracają tylko IPC_OK lub IPC_REMOVED */
IpcResult ipc_mutex_lock(int sem_num);
IpcResult ipc_mutex_unlock(int sem_num);

/* P na semaforze pass-the-baton; po sygnale nie ponawia, tylko zwraca IPC_INTR */
IpcResult ipc_sem_wait(int sem_num);

/* V(n) na semaforze pass-the-baton: budzi n czekających; n = 0 nic nie robi */
IpcResult ipc_sem_post(int sem_num, int n);

/* UWAGA: żadnej z poniższych funkcji ipc_send_*() i ipc_recv_*() nie wolno wołać
 * z zajętym SEM_SHM_MUTEX. Mogą zablokować proces (pusta lub pełna kolejka), a ten,
 * kto miałby go obudzić, czekałby na muteks - zakleszczenie całej stacji.
 * Po sygnale nie ponawiają, tylko zwracają IPC_INTR. cashier_idx = 0..NUM_CASHIERS-1 */

/* Wysyła komunikat do kasy; msg->mtype to jeden z MSG_TYPE_* */
IpcResult ipc_send_cashier(int cashier_idx, const CashierMsg *msg);

/* Odbiera komunikat w kasie: najpierw VIP, potem zwykłe, na końcu wewnętrzne */
IpcResult ipc_recv_cashier(int cashier_idx, CashierMsg *out);

/* Wysyła potwierdzenie do kierowcy; msg->mtype to jego PID */
IpcResult ipc_send_reply(const CashierMsg *msg);

/* Odbiera potwierdzenie przeznaczone dla kierowcy driver_pid */
IpcResult ipc_recv_reply(pid_t driver_pid, CashierMsg *out);

/* Budzi kasę komunikatem MSG_TYPE_INTERNAL. Nie blokuje: pełna kolejka to też IPC_OK, bo kasa
 * i tak ma co odebrać. Zwraca tylko IPC_OK lub IPC_REMOVED; wołać po zwolnieniu SEM_SHM_MUTEX */
IpcResult ipc_notify_cashier(int cashier_idx);

/* Stan kas w chwili decyzji o otwarciu lub zamknięciu, do wpisu w logu */
typedef struct {
    int now;
    int clients;    /* K: suma wszystkich kolejek */
    int open_count; /* N: liczba kas CS_OPEN */
    int longest_queue;
} CashierLoad;

/* Odczytuje bieżące obciążenie kas. Wymaga SEM_SHM_MUTEX */
CashierLoad ipc_read_load(const StationState *st);

/* Minimalna liczba czynnych kas o danej porze, razem z Kasą 1 */
int ipc_min_open_cashiers(int sim_minutes);

/* Obie funkcje wymagają zajętego SEM_SHM_MUTEX i zmieniają stan najwyżej jednej kasy
 * (nigdy Kasy 1). Indeks -1 oznacza brak zmiany */

/* Otwiera kasę, gdy czynnych jest za mało albo któraś kolejka jest za długa */
IpcResult ipc_open_cashier(StationState *st, int *opened_idx);

/* Przełącza zbędną kasę w CS_CLOSING i zwraca jej indeks. Po zwolnieniu muteksu trzeba ją
 * powiadomić przez ipc_notify_cashier(), bo może spać na pustej kolejce */
int ipc_close_cashier(StationState *st);

/* Haki dla log_set_sync() na SEM_LOG_MUTEX; nigdy nie kończą procesu.
 * Zwracają 0 lub -1, a po usunięciu albo odłączeniu IPC -1 bez komunikatu */
int ipc_log_lock(void *ctx);
int ipc_log_unlock(void *ctx);

#endif
