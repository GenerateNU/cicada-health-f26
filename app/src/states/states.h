#ifndef STATES_H
#define STATES_H

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

typedef enum {
    STATE_IDLE = 0,
    STATE_CHARGING,
    STATE_PREP,
    STATE_COLLECT,
    STATE_PAIRING,
    STATE_CONNECTED,
    STATE_DONE,
    STATE_ERROR,
} system_state_t;

typedef enum {
    ERROR_NONE = 0,
    ERROR_OVERCHARGING,
    ERROR_AFE_INIT,
    ERROR_BLE_CONNECTION,
    ERROR_FLASH,
}   error_code_t;

/*
 * Events posted to the state thread. Only the state thread reads the queue
 * and changes state; every other thread/callback just posts with
 * k_msgq_put(&event_queue, &evt, K_NO_WAIT).
 */
typedef enum {
    EVT_IN_CASE = 0,          /* VBUS present: device placed in the case  */
    EVT_REMOVED_FROM_CASE,    /* VBUS gone (debounced): removed from case */
    EVT_OVERCHARGE,           /* nPM13xx NPM13XX_EVENT_CHG_ERROR          */
    EVT_AFE_READY,            /* AFE: sensor contact detected (PREP)      */
    EVT_DEVICE_REMOVED,       /* AFE: sensor removal detected (COLLECT)   */
    EVT_AFE_ERROR,            /* AFE: init failed / sensor not responding -> ERROR_AFE_INIT */
    EVT_FLASH_ERROR,          /* AFE: storage_write() failed -> ERROR_FLASH */
    EVT_BLE_CONNECTED,        /* BLE: phone connected (PAIRING)           */
    EVT_BLE_DISCONNECTED,     /* BLE: link dropped (CONNECTED -> PAIRING, ERROR after BLE_RECONNECT_MAX) */
    EVT_PAIRING_TIMEOUT,      /* pairing timer expired / advertising failed */
    EVT_TRANSFER_COMPLETE,    /* data thread: all records sent            */
    EVT_TRANSFER_ERROR,       /* data thread: sending failed              */
    EVT_DATA_CLEARED,         /* data thread: storage_clear() done (DONE) */
    EVT_DATA_CLEAR_FAILED,    /* data thread: storage_clear() failed      */
    EVT_PREP_TIMEOUT,         /* prep timer: no sensor contact -> IDLE (not an error) */
} system_event_t;

/* Defined in main.c */
extern struct k_msgq event_queue;

/* Case reporting (UART thread) is active in every state except PREP and
 * COLLECT. sm_transition() / sm_init() set or clear the flag and give the
 * semaphore. The semaphore is also the UART thread's wake for case link
 * status changes (case_link_init()) and for docking. Defined in main.c. */
extern struct k_sem batt_report_sem;
extern atomic_t     batt_report_active;

/* Data thread jobs. connected_entry() requests TRANSFER, done_entry()
 * requests CLEAR: each sets data_job and gives data_job_sem. The data
 * thread posts EVT_TRANSFER_* / EVT_DATA_CLEAR* when done. Defined in main.c. */
enum data_job {
    DATA_JOB_NONE = 0,
    DATA_JOB_TRANSFER,
    DATA_JOB_CLEAR,
};
extern struct k_sem data_job_sem;
extern atomic_t     data_job;

/* Incremented by each TRANSFER request (before data_job_sem is given). A
 * transfer job whose generation is no longer current gives up, so an old
 * job never runs alongside a new one after a quick reconnect. */
extern atomic_t     data_job_gen;

typedef struct {
    system_state_t current;
    system_state_t previous;
    error_code_t   error_code;
    bool           placed_in_case;
    bool           afe_ready;
    bool           device_removed;
    bool           ble_connected;
    bool           data_transferred;
} sm_ctx_t;

typedef enum {
    SM_FLAG_PLACED_IN_CASE = 0,
    SM_FLAG_AFE_READY,
    SM_FLAG_DEVICE_REMOVED,
    SM_FLAG_BLE_CONNECTED,
    SM_FLAG_DATA_TRANSFERRED,
} sm_flag_t;

const char *get_state_name(system_state_t state);
void sm_init(error_code_t boot_error);  /* ERROR_NONE -> IDLE, else -> ERROR */
void sm_transition(system_state_t new_state);

/*** Thread-safe access to the state machine (all calls take the SM mutex) ***/
system_state_t sm_get_state(void);
void           sm_set_flag(sm_flag_t flag);
bool           sm_get_flag(sm_flag_t flag);
error_code_t   sm_get_error(void);
void           sm_raise_error(error_code_t code);   /* sets code + goes to ERROR */
void           sm_clear_error(void);
/* EVT_BLE_DISCONNECTED in CONNECTED: back to PAIRING (stored data kept) up to
 * BLE_RECONNECT_MAX times per session, then ERROR_BLE_CONNECTION. */
void           sm_ble_link_lost(void);

/*** Transition Entry Functions ***/
void idle_entry(void);
void charging_entry(void);
void prep_entry(void);
void collect_entry(void);
void pairing_entry(void);
void connected_entry(void);
void done_entry(void);
void error_entry(void);

/*** Transition Exit Functions ***/
void charging_exit(void);
void prep_exit(void);
void pairing_exit(system_state_t next);
void connected_exit(void);
void error_exit(void);

#endif