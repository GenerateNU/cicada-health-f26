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
    ERROR_CHARGER_FAULT,    /* nPM13xx charger fault that restarting didn't clear */
    ERROR_AFE_INIT,
    ERROR_BLE_CONNECTION,
    ERROR_FLASH,
    ERROR_UNDOCKED,         /* removed from the case while PAIRING / CONNECTED */
}   error_code_t;

/*
 * Events posted to the state thread. Only the state thread reads the queue
 * and changes state; every other thread/callback just posts with
 * k_msgq_put(&event_queue, &evt, K_NO_WAIT).
 */
typedef enum {
    EVT_IN_CASE = 0,          /* VBUS present: device placed in the case  */
    EVT_REMOVED_FROM_CASE,    /* VBUS gone (debounced): removed from case */
    EVT_CHARGER_FAULT,        /* charging thread: charger fault persisted after CHG_FAULT_MAX_RETRIES restarts */
    EVT_AFE_READY,            /* AFE: sensor contact detected (PREP)      */
    EVT_DEVICE_REMOVED,       /* AFE: sensor removal detected (COLLECT)   */
    EVT_AFE_ERROR,            /* AFE: init failed / sensor not responding -> ERROR_AFE_INIT */
    EVT_FLASH_ERROR,          /* AFE: storage_write() failed -> ERROR_FLASH */
    EVT_BLE_CONNECTED,        /* BLE: phone connected (PAIRING)           */
    EVT_BLE_DISCONNECTED,     /* BLE: link dropped (CONNECTED -> PAIRING, ERROR after BLE_RECONNECT_MAX) */
    EVT_PAIRING_TIMEOUT,      /* pairing timer expired / advertising failed (PAIRING retry, ERROR after BLE_RECONNECT_MAX) */
    EVT_TRANSFER_COMPLETE,    /* data thread: all records sent (CONNECTED -> CHARGING) */
    EVT_TRANSFER_ERROR,       /* data thread: sending failed              */
    EVT_DATA_CLEARED,         /* data thread: storage_clear() done (DONE) */
    EVT_DATA_CLEAR_FAILED,    /* data thread: storage_clear() failed      */
    EVT_PREP_TIMEOUT,         /* prep timer: no sensor contact -> IDLE (not an error) */
    EVT_BATT_REPORTED,        /* UART thread: battery frame sent for a REPORT_ACK request (PAIRING: start advertising) */
    EVT_BATT_FULL,            /* charging thread: battery at 100% (posted only in CHARGING) */
    EVT_BATT_REPORT_TIMEOUT,  /* batt report timer: no EVT_BATT_REPORTED within BATT_REPORT_TIMEOUT_MS (PAIRING: advertise anyway) */
} system_event_t;

/* Defined in main.c */
extern struct k_msgq event_queue;

/* Case reporting (UART thread) runs in every state, COLLECT included (the
 * case needs a frame to turn VBUS on). The semaphore wakes the UART thread for case link status
 * changes (case_link_init()) and for battery_report_request(). Defined in
 * main.c. */
extern struct k_sem batt_report_sem;

/* Ask the charging thread to read the PMIC now and update the case link.
 * REPORT_FORCE: the UART thread then sends a frame even if nothing changed.
 * REPORT_ACK:   as FORCE, and the UART thread posts EVT_BATT_REPORTED once
 *               that frame is sent. Never blocks. Defined in main.c. */
#define REPORT_FORCE  BIT(0)
#define REPORT_ACK    BIT(1)
void battery_report_request(atomic_val_t flags);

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
    atomic_t       current;     /* system_state_t; written only under sm_mutex, read lock-free */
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

/*
 * Thread-safe access to the state machine. All calls except sm_get_state()
 * take sm_mutex and may block while a transition runs: call them only from
 * threads, never from BT callbacks/work, PMIC callbacks, timer expiry, ISRs
 * or the system workqueue (those only post events; see sm_mutex in states.c).
 */
system_state_t sm_get_state(void);      /* lock-free (atomic), never blocks */
system_state_t sm_get_previous(void);
void           sm_set_flag(sm_flag_t flag);
bool           sm_get_flag(sm_flag_t flag);
error_code_t   sm_get_error(void);
void           sm_raise_error(error_code_t code);   /* sets code + goes to ERROR */
void           sm_clear_error(void);
/* EVT_BLE_DISCONNECTED in CONNECTED: back to PAIRING (stored data kept).
 * EVT_PAIRING_TIMEOUT in PAIRING: advertise again.
 * Both share one budget of BLE_RECONNECT_MAX retries per upload, then
 * ERROR_BLE_CONNECTION (upload error, ERR_BLE on the case). */
void           sm_ble_link_lost(void);
void           sm_pairing_retry(void);

/* EVT_BATT_REPORTED (or EVT_BATT_REPORT_TIMEOUT) in PAIRING: the case has
 * the battery level and BLE_INIT (or it never got sent), start advertising
 * (once per PAIRING attempt). If the BLE_INIT flash check found no stored
 * data, goes to CHARGING instead. Also stops the battery report timer. */
void           sm_pairing_start_adv(void);

/* True from CONNECTED -> CHARGING (upload done) until DONE clears storage. */
bool           sm_upload_awaiting_clear(void);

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