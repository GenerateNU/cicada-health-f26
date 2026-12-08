#include "states.h"
#include "error.h"
#include "uart.h"
#include "afe.h"
#include "ble.h"
#include "storage.h"
#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>

/* How long one PAIRING attempt advertises before it counts as a retry. */
#define PAIRING_TIMEOUT_S  300

/* How long PREP waits for sensor contact before logging that it is still
 * waiting. Not an error and not a state change: undocked, PREP keeps the AFE
 * measuring at the normal sample period (no restart, no recalibration) until
 * contact (-> COLLECT) or docking (-> CHARGING). */
#define PREP_TIMEOUT_S     (10 * 60)

/* How long PAIRING waits for EVT_BATT_REPORTED before advertising anyway. */
#define BATT_REPORT_TIMEOUT_MS  5000

/* How many retries (lost links in CONNECTED + pairing timeouts, together)
 * an upload gets before it is treated as ERROR_BLE_CONNECTION. */
#ifndef BLE_RECONNECT_MAX
#define BLE_RECONNECT_MAX  5
#endif

/* Retries used in this upload. Reset when PAIRING is entered from anything
 * but CONNECTED and when CONNECTED -> CHARGING. Only touched under sm_mutex. */
static uint8_t ble_reconnects;

/* Set once the battery frame went out and advertising was started for this
 * PAIRING attempt (a late EVT_BATT_REPORTED must not start it twice). */
static bool pairing_adv_started;

/* Flash check done in pairing_begin() (BLE_INIT): false = nothing to upload,
 * so sm_pairing_start_adv() goes to CHARGING instead of advertising. */
static bool pairing_has_data;

/* Data was sent but storage not cleared yet (CONNECTED -> CHARGING -> DONE). */
static bool upload_awaiting_clear;

/* Only reachable through the functions below, which hold sm_mutex.
 * k_mutex is recursive, so a locked function can call another one.
 *
 * RULE: sm_transition() holds sm_mutex while entry/exit functions run, and
 * those call Bluetooth APIs (ble_adv_start/stop, ble_disconnect) that can
 * wait on the Bluetooth host thread. So nothing running in a BT callback
 * (connected, disconnected, recycled, CCC changed, GATT write), BT work
 * item, PMIC callback (dock, charger fault), k_timer expiry, GPIO/AD5941
 * ISR or on the system workqueue may call any sm_* function or anything
 * else that takes sm_mutex: they only post events (K_NO_WAIT), give
 * semaphores or set atomics. sm_get_state() is the exception: it is
 * lock-free. Entry/exit functions must not add any new waits. */
K_MUTEX_DEFINE(sm_mutex);

static void post_sm_event(system_event_t evt)
{
    if (k_msgq_put(&event_queue, &evt, K_NO_WAIT) != 0) {
        printk("SM: queue full, dropped event %d\n", evt);
    }
}

/* Runs in ISR context: only post. Started by pairing_entry(), stopped by
 * pairing_exit() on every transition out of PAIRING. */
static void pairing_timer_expired(struct k_timer *timer)
{
    ARG_UNUSED(timer);
    post_sm_event(EVT_PAIRING_TIMEOUT);
}

K_TIMER_DEFINE(pairing_timer, pairing_timer_expired, NULL);

/* Runs in ISR context: only post. Started by prep_entry(), stopped by
 * prep_exit() on every transition out of PREP. */
static void prep_timer_expired(struct k_timer *timer)
{
    ARG_UNUSED(timer);
    post_sm_event(EVT_PREP_TIMEOUT);
}

K_TIMER_DEFINE(prep_timer, prep_timer_expired, NULL);

/* Runs in ISR context: only post. Started by pairing_begin() (every PAIRING
 * attempt), stopped by sm_pairing_start_adv() and pairing_exit(). */
static void batt_report_timer_expired(struct k_timer *timer)
{
    ARG_UNUSED(timer);
    post_sm_event(EVT_BATT_REPORT_TIMEOUT);
}

K_TIMER_DEFINE(batt_report_timer, batt_report_timer_expired, NULL);

/* Status LED on P0.30: blinks once every 2 s (1 s on, 1 s off) while in
 * PREP or COLLECT, off otherwise. Started by prep_entry()/collect_entry(),
 * stopped by prep_exit()/collect_exit(). */
#define STATUS_LED_TOGGLE_MS  1000

static const struct gpio_dt_spec status_led =
    GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), status_led_gpios);
static bool status_led_ok;

/* Runs in ISR context: gpio_pin_toggle_dt() is safe there on nRF. */
static void status_led_timer_expired(struct k_timer *timer)
{
    ARG_UNUSED(timer);
    gpio_pin_toggle_dt(&status_led);
}

K_TIMER_DEFINE(status_led_timer, status_led_timer_expired, NULL);

static void status_led_init(void)
{
    if (!gpio_is_ready_dt(&status_led) ||
        gpio_pin_configure_dt(&status_led, GPIO_OUTPUT_INACTIVE) != 0) {
        printk("Status LED: P0.30 not available\n");
        return;
    }
    status_led_ok = true;
}

static void status_led_blink_start(void)
{
    if (!status_led_ok) {
        return;
    }
    gpio_pin_set_dt(&status_led, 1);
    k_timer_start(&status_led_timer, K_MSEC(STATUS_LED_TOGGLE_MS),
                  K_MSEC(STATUS_LED_TOGGLE_MS));
}

static void status_led_blink_stop(void)
{
    if (!status_led_ok) {
        return;
    }
    k_timer_stop(&status_led_timer);
    gpio_pin_set_dt(&status_led, 0);
}

static void data_request(enum data_job job)
{
    if (job == DATA_JOB_TRANSFER) {
        atomic_inc(&data_job_gen);  /* makes any older transfer job stale */
    }
    atomic_set(&data_job, job);
    k_sem_give(&data_job_sem);
}

static sm_ctx_t g_sm = {
    .current            = ATOMIC_INIT(STATE_IDLE),
    .previous           = STATE_IDLE,
    .error_code         = ERROR_NONE,
    .placed_in_case     = false,
    .afe_ready          = false,
    .device_removed     = false,
    .ble_connected      = false,
    .data_transferred   = false,
};

const char *get_state_name(system_state_t state)
{
    switch (state) {
        case STATE_IDLE:        return "IDLE";
        case STATE_CHARGING:    return "CHARGING";
        case STATE_PREP:        return "PREP";
        case STATE_COLLECT:     return "COLLECT";
        case STATE_PAIRING:     return "PAIRING";
        case STATE_CONNECTED:   return "CONNECTED";
        case STATE_DONE:        return "DONE";
        case STATE_ERROR:       return "ERROR";
        default:                return "UNKNOWN";
    }
}

/* Current state. Lock-free; written only under sm_mutex (set_state()). */
static inline system_state_t cur_state(void)
{
    return (system_state_t)atomic_get(&g_sm.current);
}

static inline void set_state(system_state_t state)
{
    atomic_set(&g_sm.current, (atomic_val_t)state);
}

static bool *flag_ptr(sm_flag_t flag)
{
    switch (flag) {
        case SM_FLAG_PLACED_IN_CASE:    return &g_sm.placed_in_case;
        case SM_FLAG_AFE_READY:         return &g_sm.afe_ready;
        case SM_FLAG_DEVICE_REMOVED:    return &g_sm.device_removed;
        case SM_FLAG_BLE_CONNECTED:     return &g_sm.ble_connected;
        case SM_FLAG_DATA_TRANSFERRED:  return &g_sm.data_transferred;
        default:                        return NULL;
    }
}

void sm_transition(system_state_t new_state)
{
    k_mutex_lock(&sm_mutex, K_FOREVER);

    system_state_t old_state = cur_state();

    if (new_state == old_state) {
        k_mutex_unlock(&sm_mutex);
        return;
    }

    printk("State: %s -> %s \n", get_state_name(old_state), get_state_name(new_state));

    if (old_state == STATE_CHARGING) {
        charging_exit();
    } else if (old_state == STATE_PREP) {
        prep_exit();
    } else if (old_state == STATE_COLLECT) {
        collect_exit();
    } else if (old_state == STATE_PAIRING) {
        pairing_exit(new_state);
    } else if (old_state == STATE_CONNECTED) {
        connected_exit();
    } else if (old_state == STATE_ERROR) {
        error_exit();
    }

    g_sm.previous          = old_state;
    set_state(new_state);
    g_sm.placed_in_case    = false;
    g_sm.afe_ready         = false;
    g_sm.device_removed    = false;
    g_sm.ble_connected     = false;
    g_sm.data_transferred  = false;

    switch (new_state) {
        case STATE_IDLE:        idle_entry();       break;
        case STATE_CHARGING:    charging_entry();   break;
        case STATE_PREP:        prep_entry();       break;
        case STATE_COLLECT:     collect_entry();    break;
        case STATE_PAIRING:     pairing_entry();    break;
        case STATE_CONNECTED:   connected_entry();  break;
        case STATE_DONE:        done_entry();       break;
        case STATE_ERROR:       error_entry();      break;
        default: break;
    }

    k_mutex_unlock(&sm_mutex);
}

/*
 * Called once from main() before any thread exists. A boot-time failure
 * (e.g. PMIC rails) starts the machine directly in ERROR with that code.
 */
void sm_init(error_code_t boot_error)
{
    k_mutex_lock(&sm_mutex, K_FOREVER);

    set_state((boot_error == ERROR_NONE) ? STATE_IDLE : STATE_ERROR);
    g_sm.previous   = cur_state();
    g_sm.error_code = boot_error;

    status_led_init();

    printk("State machine intialized. Current state: %s \n", get_state_name(cur_state()));
    if (cur_state() == STATE_ERROR) {
        error_entry();
    } else {
        idle_entry();
    }

    k_mutex_unlock(&sm_mutex);
}

/* Lock-free: never blocks on sm_mutex, so the data/UART/charging threads
 * (and anything that only reads the state) can't be held up by a transition
 * that is waiting on the Bluetooth host. */
system_state_t sm_get_state(void)
{
    return cur_state();
}

system_state_t sm_get_previous(void)
{
    k_mutex_lock(&sm_mutex, K_FOREVER);
    system_state_t state = g_sm.previous;
    k_mutex_unlock(&sm_mutex);
    return state;
}

bool sm_upload_awaiting_clear(void)
{
    k_mutex_lock(&sm_mutex, K_FOREVER);
    bool val = upload_awaiting_clear;
    k_mutex_unlock(&sm_mutex);
    return val;
}

void sm_set_flag(sm_flag_t flag)
{
    k_mutex_lock(&sm_mutex, K_FOREVER);
    bool *f = flag_ptr(flag);
    if (f) {
        *f = true;
    }
    k_mutex_unlock(&sm_mutex);
}

bool sm_get_flag(sm_flag_t flag)
{
    k_mutex_lock(&sm_mutex, K_FOREVER);
    bool *f = flag_ptr(flag);
    bool val = f ? *f : false;
    k_mutex_unlock(&sm_mutex);
    return val;
}

error_code_t sm_get_error(void)
{
    k_mutex_lock(&sm_mutex, K_FOREVER);
    error_code_t code = g_sm.error_code;
    k_mutex_unlock(&sm_mutex);
    return code;
}

void sm_raise_error(error_code_t code)
{
    /* Set the code and transition under one lock so error_entry()
     * always sees the code that caused the error. */
    k_mutex_lock(&sm_mutex, K_FOREVER);
    g_sm.error_code = code;
    if (cur_state() == STATE_ERROR) {
        /* Second error while in ERROR: no transition (the hold in the state
         * thread keeps running), but report the new code to the case and
         * run its handler. */
        printk("SM: new error %d while in ERROR\n", code);
        error_entry();
    } else {
        sm_transition(STATE_ERROR);
    }
    k_mutex_unlock(&sm_mutex);
}

void sm_clear_error(void)
{
    k_mutex_lock(&sm_mutex, K_FOREVER);
    g_sm.error_code = ERROR_NONE;
    k_mutex_unlock(&sm_mutex);
}

void sm_ble_link_lost(void)
{
    k_mutex_lock(&sm_mutex, K_FOREVER);
    uint8_t reason = ble_last_disconnect_reason();

    if (ble_reconnects < BLE_RECONNECT_MAX) {
        ble_reconnects++;
        printk("BLE: link lost (reason %u), reconnect attempt %u/%u\n",
               reason, ble_reconnects, BLE_RECONNECT_MAX);
        sm_transition(STATE_PAIRING);
    } else {
        printk("BLE: link lost (reason %u), no reconnects left (%u/%u)\n",
               reason, ble_reconnects, BLE_RECONNECT_MAX);
        sm_raise_error(ERROR_BLE_CONNECTION);
    }
    k_mutex_unlock(&sm_mutex);
}

/* Send the battery level to the case, then advertise (sm_pairing_start_adv()
 * on EVT_BATT_REPORTED, or on EVT_BATT_REPORT_TIMEOUT if the report never
 * arrives). Called under sm_mutex. */
static void pairing_begin(void)
{
    pairing_adv_started = false;

    /* Data in flash: BLE_INIT goes into the battery report frame below, so
     * the case sees it before ADVERTISING (advertising waits for that frame).
     * No data: the status stays BLE_OFF and nothing is advertised. */
    pairing_has_data = storage_has_data();
    if (pairing_has_data) {
        ble_status_init();
        printk("PAIRING: flash has data, BLE_INIT\n");
    } else {
        printk("PAIRING: flash empty, BLE stays OFF, upload skipped\n");
    }

    k_timer_start(&batt_report_timer, K_MSEC(BATT_REPORT_TIMEOUT_MS), K_NO_WAIT);
    battery_report_request(REPORT_ACK);
}

void sm_pairing_retry(void)
{
    k_mutex_lock(&sm_mutex, K_FOREVER);
    if (cur_state() != STATE_PAIRING) {
        k_mutex_unlock(&sm_mutex);
        return;
    }

    if (ble_reconnects < BLE_RECONNECT_MAX) {
        ble_reconnects++;
        printk("BLE: pairing timed out, retry %u/%u\n",
               ble_reconnects, BLE_RECONNECT_MAX);
        k_timer_stop(&pairing_timer);
        ble_adv_stop();
        pairing_begin();
    } else {
        printk("BLE: pairing timed out, no retries left (%u/%u)\n",
               ble_reconnects, BLE_RECONNECT_MAX);
        sm_raise_error(ERROR_BLE_CONNECTION);
    }
    k_mutex_unlock(&sm_mutex);
}

void sm_pairing_start_adv(void)
{
    k_mutex_lock(&sm_mutex, K_FOREVER);
    k_timer_stop(&batt_report_timer);
    if (cur_state() == STATE_PAIRING && !pairing_adv_started && !pairing_has_data) {
        /* Nothing stored: no phone needed, BLE status stays OFF. */
        printk("PAIRING: no stored data, skipping upload\n");
        pairing_adv_started = true;
        sm_transition(STATE_CHARGING);
    } else if (cur_state() == STATE_PAIRING && !pairing_adv_started) {
        pairing_adv_started = true;
        k_timer_start(&pairing_timer, K_SECONDS(PAIRING_TIMEOUT_S), K_NO_WAIT);
        if (ble_adv_start() != 0) {
            /* Can't advertise: count it as a retry instead of waiting out
             * the timer. */
            k_timer_stop(&pairing_timer);
            post_sm_event(EVT_PAIRING_TIMEOUT);
        }
    }
    k_mutex_unlock(&sm_mutex);
}

/******** Transition Entry Functions ********/
/* IDLE is only "docked, waiting to be taken out" (after DONE, or briefly
 * at boot until the first dock event). Removal -> PREP. Nothing should
 * leave the retainer here while undocked. */
void idle_entry(void)
{
    printk("Entering IDLE \n");
    afe_set_mode(AFE_MODE_OFF);
    ble_status_clear();
}

void charging_entry(void)
{
    printk("Entering CHARGING \n");
    afe_set_mode(AFE_MODE_OFF);
    if (g_sm.previous == STATE_CONNECTED) {
        /* Upload done: clear storage once the battery is full (DONE). */
        upload_awaiting_clear = true;
        ble_reconnects = 0;
    }
}

void charging_exit(void)
{
}

void error_exit(void)
{
    /* Clear the error code and the bits error_entry() reported to the case
     * (lock-free, never blocks). */
    printk("Leaving ERROR - clearing code %d \n", g_sm.error_code);
    g_sm.error_code = ERROR_NONE;
    case_link_update_error(ERR_PMIC | ERR_AFE | ERR_BLE | ERR_FLASH, false);
}

/* AFE: entry functions only call afe_set_mode() (never blocks). */
void prep_entry(void)
{
    printk("Entering PREP \n");
    afe_set_mode(AFE_MODE_PREP);
    ble_status_clear();
    k_timer_start(&prep_timer, K_SECONDS(PREP_TIMEOUT_S), K_NO_WAIT);
    status_led_blink_start();
}

void prep_exit(void)
{
    k_timer_stop(&prep_timer);
    status_led_blink_stop();
}

void collect_entry(void)
{
    printk("Entering COLLECT \n");
    afe_set_mode(AFE_MODE_COLLECT);
    status_led_blink_start();
}

void collect_exit(void)
{
    status_led_blink_stop();
}

void pairing_entry(void)
{
    printk("Entering PAIRING \n");
    afe_set_mode(AFE_MODE_OFF);

    /* Docked after COLLECT: a new upload. From CONNECTED: a reconnect,
     * counted by sm_ble_link_lost(). */
    if (g_sm.previous != STATE_CONNECTED) {
        ble_reconnects = 0;
    }

    /* Battery level to the case first; advertising starts on
     * EVT_BATT_REPORTED (sm_pairing_start_adv()), which also starts the
     * pairing timer. If the report never arrives, EVT_BATT_REPORT_TIMEOUT
     * starts it after BATT_REPORT_TIMEOUT_MS. */
    pairing_begin();
}

void pairing_exit(system_state_t next)
{
    k_timer_stop(&pairing_timer);
    k_timer_stop(&batt_report_timer);
    pairing_adv_started = false;
    ble_adv_stop();
    /* A connection that came up after we gave up is not wanted. */
    if (next != STATE_CONNECTED) {
        ble_disconnect();
    }
}

void connected_entry(void)
{
    printk("Entering CONNECTED \n");
    afe_set_mode(AFE_MODE_OFF);
    data_request(DATA_JOB_TRANSFER);
}

void connected_exit(void)
{
    /* Transfer finished or failed: drop the link. The EVT_BLE_DISCONNECTED
     * this causes arrives in CHARGING / ERROR and is ignored there. On a lost
     * link (-> PAIRING) there is no connection left and this does nothing. */
    k_sleep(K_SECONDS(10)); 
    ble_disconnect();
}

void done_entry(void)
{
    printk("Entering DONE \n");
    afe_set_mode(AFE_MODE_OFF);
    upload_awaiting_clear = false;
    data_request(DATA_JOB_CLEAR);
}

void error_entry(void)
{
    printk("Entering ERROR - code: %d \n", g_sm.error_code);
    afe_set_mode(AFE_MODE_OFF);

    /* Report to the case. Best effort: lock-free, never blocks; the UART
     * thread sends it only if docked. ERROR_UNDOCKED has no case bit: the
     * retainer is out of the case, and stored data is kept for a later
     * upload. */
    switch (g_sm.error_code) {
        case ERROR_OVERCHARGING:    case_link_update_error(ERR_PMIC, true); break;
        case ERROR_AFE_INIT:        case_link_update_error(ERR_AFE, true);  break;
        case ERROR_BLE_CONNECTION:  case_link_update_error(ERR_BLE, true);  break;
        case ERROR_FLASH:           case_link_update_error(ERR_FLASH, true); break;
        default:                    break;
    }

    switch (g_sm.error_code) {
        case ERROR_OVERCHARGING:    overcharging_error();   break;
        case ERROR_AFE_INIT:        afe_error();            break;
        case ERROR_BLE_CONNECTION:  pairing_error();        break;
        case ERROR_FLASH:           flash_error();          break;
        case ERROR_UNDOCKED:        undocked_error();       break;
        default:                    break;
    }
}
