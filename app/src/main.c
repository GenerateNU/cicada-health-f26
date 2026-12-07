// #include <stdio.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/device.h>
#include <zephyr/task_wdt/task_wdt.h>
#include "states.h"
#include "error.h"
#include "pmic_rails.h"
#include "dockDetect.h"
#include "chargeStatus.h"
#include "chargeFault.h"
#include "uart.h"
#include "afe.h"
#include "storage.h"
#include "ble.h"

/* Set any of these to 1 to exercise an error path */
#ifndef SIMULATE_AFE_FAIL
#define SIMULATE_AFE_FAIL 0
#endif
#ifndef SIMULATE_PAIRING_FAIL
#define SIMULATE_PAIRING_FAIL 0
#endif

/* skip stuff for testing*/
#define SKIP_CHARGING 0
#define SKIP_DOCK 1
#define TEST_COLLECT_TIME_S  180

#define STATE_STACK_SIZE    2048
#define STATE_PRIORITY      4
#define AFE_STACK_SIZE  3072   /* ADI functions put large structs on the stack */
#define AFE_PRIORITY    5
#define DATA_STACK_SIZE    4096
#define DATA_PRIORITY      3
#define UART_STACK_SIZE  2048
#define UART_PRIORITY    6

/* How often the UART thread reports the battery while in CHARGING. */
#define BATT_REPORT_PERIOD_S  30

/* How long the device stays in ERROR before returning to IDLE. */
#define ERROR_HOLD_S  180

/******** State machine event queue ********/
K_MSGQ_DEFINE(event_queue, sizeof(system_event_t), 16, 4);

/******** Battery reporting (CHARGING only) ********/
K_SEM_DEFINE(batt_report_sem, 0, 1);
atomic_t batt_report_active = ATOMIC_INIT(0);

/******** Data thread jobs (CONNECTED / DONE) ********/
K_SEM_DEFINE(data_job_sem, 0, 1);
atomic_t data_job = ATOMIC_INIT(DATA_JOB_NONE);
atomic_t data_job_gen = ATOMIC_INIT(0);

/* True while no newer transfer has been requested since this job started. */
static bool transfer_current(atomic_val_t gen)
{
    return atomic_get(&data_job_gen) == gen &&
           sm_get_state() == STATE_CONNECTED;
}

/******** Thread Config *******/
K_THREAD_STACK_DEFINE(state_stack,   STATE_STACK_SIZE);
K_THREAD_STACK_DEFINE(afe_stack, AFE_STACK_SIZE);
K_THREAD_STACK_DEFINE(data_stack,   DATA_STACK_SIZE);
K_THREAD_STACK_DEFINE(uart_stack, UART_STACK_SIZE);

static struct k_thread state_thread_data;
static struct k_thread afe_thread_data;
static struct k_thread data_thread_data;
static struct k_thread uart_thread_data;

/* Post an event to the state thread. Never blocks: safe from callbacks and
 * workqueue context. */
static void post_event(system_event_t evt)
{
    if (k_msgq_put(&event_queue, &evt, K_NO_WAIT) != 0) {
        printk("EVT: queue full, dropped event %d\n", evt);
    }
}

#if TEST_COLLECT_TIME_S
static void test_collect_timer_expiry(struct k_timer *t)
{
    printk("TEST: collect timer done, faking EVT_IN_CASE\n");
    post_event(EVT_IN_CASE);
}
K_TIMER_DEFINE(test_collect_timer, test_collect_timer_expiry, NULL);
#endif

/* Runs in the PMIC driver / system workqueue: only post, never transition. */
static void on_dock_change(bool docked)
{
    post_event(docked ? EVT_IN_CASE : EVT_REMOVED_FROM_CASE);
}

/* Runs in the PMIC driver / system workqueue: only post, never transition. */
static void on_charger_error(void)
{
    post_event(EVT_OVERCHARGE);
}

void state_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);
    printk("State thread started\n");

    system_event_t evt;

    while (1) {
        switch (sm_get_state()) {

        /* ── IDLE: wait to be placed in the case ── */
        case STATE_IDLE:
            if (pmic_is_docked()) {
                sm_transition(STATE_CHARGING);
                break;
            }
            k_msgq_get(&event_queue, &evt, K_FOREVER);
            if (evt == EVT_IN_CASE) {
                sm_transition(STATE_CHARGING);
            }
        #if SKIP_CHARGING
            printk("SKIP_CHARGING: faking EVT_IN_CASE\n");
            k_sleep(K_SECONDS(2)); 
            sm_transition(STATE_PREP);
        #endif
            break;

        /* ── CHARGING: wait to be removed from the case, or a fault ── */
        case STATE_CHARGING:
            #if SKIP_CHARGING
                printk("SKIP_CHARGING: leaving CHARGING\n");
                k_sleep(K_SECONDS(2));
                sm_transition(STATE_PREP);
                break;
            #endif
            k_msgq_get(&event_queue, &evt, K_FOREVER);
            switch (evt) {
            case EVT_REMOVED_FROM_CASE:
                sm_transition(STATE_PREP);
                break;
            case EVT_OVERCHARGE:
                sm_raise_error(ERROR_OVERCHARGING);
                break;
            default:
                break;
            }
            break;

        /* ── PREP: AFE thread initializes and waits for sensor contact ── */
        case STATE_PREP:
            #if SIMULATE_AFE_FAIL
                sm_raise_error(ERROR_AFE_INIT);
                break;
            #endif

            k_msgq_get(&event_queue, &evt, K_FOREVER);
            switch (evt) {
            case EVT_AFE_READY:
                sm_set_flag(SM_FLAG_AFE_READY);
                sm_transition(STATE_COLLECT);
                break;
            case EVT_IN_CASE:
                /* Back in the case before recording started. */
                #if !SKIP_CHARGING
                    printk("SKIP_CHARGING: faking EVT_IN_CASE\n");
                    sm_transition(STATE_CHARGING);
                #endif
                break;
            case EVT_PREP_TIMEOUT:
                /* No sensor contact: not an error. IDLE turns the AFE off
                 * and waits there until the device is docked again. */
                printk("PREP: no contact, timed out \n");
                sm_transition(STATE_IDLE);
                break;
            case EVT_AFE_ERROR:
                sm_raise_error(ERROR_AFE_INIT);
                break;
            default:
                break;
            }
            break;

        /* ── COLLECT: AFE thread stores samples until removal ── */
        case STATE_COLLECT:
        #if TEST_COLLECT_TIME_S
            /* Start once per visit, not on every event */
            if (k_timer_remaining_get(&test_collect_timer) == 0) {
                k_timer_start(&test_collect_timer, K_SECONDS(TEST_COLLECT_TIME_S), K_NO_WAIT);
            }
        #endif

            k_msgq_get(&event_queue, &evt, K_FOREVER);
            switch (evt) {
            case EVT_DEVICE_REMOVED:
                break;

            case EVT_IN_CASE:
                sm_set_flag(SM_FLAG_DEVICE_REMOVED);
                sm_transition(STATE_PAIRING);
                break;
            case EVT_AFE_ERROR:
                sm_raise_error(ERROR_AFE_INIT);
                break;
            case EVT_FLASH_ERROR:
                sm_raise_error(ERROR_FLASH);
                break;
            default:
                break;
            }
            break;

        /* ── PAIRING: advertise until a phone connects or the timer runs out ── */
        case STATE_PAIRING:
            #if SIMULATE_PAIRING_FAIL
                sm_raise_error(ERROR_BLE_CONNECTION);
                break;
            #endif

            k_msgq_get(&event_queue, &evt, K_FOREVER);
            switch (evt) {
            case EVT_BLE_CONNECTED:
                sm_set_flag(SM_FLAG_BLE_CONNECTED);
                sm_transition(STATE_CONNECTED);
                break;
            case EVT_PAIRING_TIMEOUT:
                sm_raise_error(ERROR_BLE_CONNECTION);
                break;
            case EVT_IN_CASE:
            case EVT_REMOVED_FROM_CASE:
            default:
                break;
            }
            break;

        /* ── CONNECTED: data thread sends the stored records ── */
        case STATE_CONNECTED:
            k_msgq_get(&event_queue, &evt, K_FOREVER);
            switch (evt) {
            case EVT_TRANSFER_COMPLETE:
                sm_set_flag(SM_FLAG_DATA_TRANSFERRED);
                sm_transition(STATE_DONE);
                break;
            case EVT_BLE_DISCONNECTED:
                /* Advertise again; the next transfer resends everything. */
                sm_ble_link_lost();
                break;
            case EVT_TRANSFER_ERROR:
                /* Not posted when the link dropped (see data_thread()). */
                sm_raise_error(ERROR_BLE_CONNECTION);
                break;
            case EVT_IN_CASE:
            case EVT_REMOVED_FROM_CASE:
            default:
                break;
            }
            break;

        /* ── DONE: data thread clears storage, then back to IDLE ── */
        case STATE_DONE:
            k_msgq_get(&event_queue, &evt, K_FOREVER);
            switch (evt) {
            case EVT_DATA_CLEARED:
                sm_transition(STATE_IDLE);
                break;
            case EVT_DATA_CLEAR_FAILED:
                sm_raise_error(ERROR_FLASH);
                break;
            case EVT_BLE_DISCONNECTED:  /* late: we dropped the link on exit */
            case EVT_IN_CASE:
            case EVT_REMOVED_FROM_CASE:
            default:
                break;
            }
            break;

        /* ── ERROR: hold for ERROR_HOLD_S, then go back to IDLE ── */
        case STATE_ERROR: {
            int64_t until = k_uptime_get() + (int64_t)ERROR_HOLD_S * MSEC_PER_SEC;
            int64_t left;

            while ((left = until - k_uptime_get()) > 0) {
                if (k_msgq_get(&event_queue, &evt, K_MSEC(left)) == 0 &&
                    evt == EVT_IN_CASE) {
                    k_sem_give(&batt_report_sem);
                }
            }

            sm_transition(STATE_IDLE);

            if (pmic_is_docked()) {
                post_event(EVT_IN_CASE);
            }
            break;
        }

        default:
            printk("Unknown state: %d\n", sm_get_state());
            k_msleep(1000);
            break;
        }

        k_msleep(10);
    }
}

void data_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);
    printk("Data thread started\n");

    while (1) {
        k_sem_take(&data_job_sem, K_FOREVER);

        switch ((enum data_job)atomic_set(&data_job, DATA_JOB_NONE)) {
        case DATA_JOB_TRANSFER: {
            /* Read after taking the job: a newer request increments it first. */
            atomic_val_t gen = atomic_get(&data_job_gen);

            /* Notifications go nowhere until the phone subscribes. Give up
             * quietly if we leave CONNECTED first (disconnect -> PAIRING), or
             * if a newer transfer was requested (quick reconnect): that job
             * is already pending on data_job_sem and runs next. */
            while (ble_wait_subscribed(K_MSEC(500)) != 0) {
                if (!transfer_current(gen)) {
                    break;
                }
            }
            if (!transfer_current(gen)) {
                printk("Data: transfer job %ld dropped (stale or left CONNECTED)\n",
                       (long)gen);
                break;
            }

            int rc = send_storage_data();

            if (rc == 0) {
                post_event(EVT_TRANSFER_COMPLETE);
            } else if (rc == -ENOTCONN || sm_get_state() != STATE_CONNECTED) {
                /* The link dropped: EVT_BLE_DISCONNECTED handles it (it may
                 * still be on its way, so don't rely on the state alone). */
                printk("Data: transfer stopped, link lost (%d)\n", rc);
            } else {
                post_event(EVT_TRANSFER_ERROR);
            }
            break;
        }

        case DATA_JOB_CLEAR: {
            int rc = storage_clear();

            if (rc != 0) {
                printk("Storage: clear failed (%d)\n", rc);
            }
            post_event(rc == 0 ? EVT_DATA_CLEARED : EVT_DATA_CLEAR_FAILED);
            break;
        }

        default:
            break;
        }
    }
}

/* Map the PMIC charge state onto the case link's charge field. */
static enum charge_state case_charge_state(enum pmic_charge_state state)
{
    switch (state) {
    case PMIC_CHG_IDLE:
        return CHG_NOT_CHARGING;
    case PMIC_LESS:
    case PMIC_CHG_CC:
    case PMIC_CHG_CV:
        return CHG_CHARGING;
    case PMIC_COMPLETE:
        return CHG_FULL;
    case PMIC_CHG_NO_BATTERY:
    default:
        return CHG_ERROR;
    }
}

/* Put the battery status into the case */
static void uart_send_status(enum pmic_batt_level level, enum pmic_charge_state state)
{
    case_link_update_battery((enum batt_level)((int)level / 25));
    case_link_update_charge(case_charge_state(state));
}

void uart_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);
    printk("UART thread started\n");

    struct pmic_battery_status status;
    bool reporting = false;
    int64_t next_report = 0;

    while (1) {
        k_timeout_t wait = K_FOREVER;
        bool force = false;

        if (atomic_get(&batt_report_active)) {
            int64_t now = k_uptime_get();

            if (!reporting || now >= next_report) {
                reporting = true;
                next_report = now + (int64_t)BATT_REPORT_PERIOD_S * MSEC_PER_SEC;

                int ret = pmic_battery_update(&status);

                if (ret < 0) {
                    printk("UART: battery read failed (%d)\n", ret);
                } else {
                    uart_send_status(pmic_batt_level_get(&status), status.charge_state);
                    force = true;   /* send every period, even if unchanged */
                }
            }
            wait = K_MSEC(next_report - now);
        } else {
            reporting = false;
        }

        /* Sends only if docked and something changed (or forced). */
        case_link_flush(force);

        k_sem_take(&batt_report_sem, wait);
    }
}

int main(void)
{
    printk("--------- BOOTING CICADA ---------\n");

    error_code_t boot_error = ERROR_NONE;
    int ret;

    /* LDO1 powers the AFE (AD5941): must be up before the AFE thread starts. */
    ret = pmic_rails_init();
    if (ret < 0) {
        printk("PMIC: rail init failed (%d), starting in ERROR\n", ret);
        boot_error = ERROR_AFE_INIT;
    } else {
        printk("PMIC: rail init OK\n");
    }

#ifdef CONFIG_CICADA_PMIC_DEBUG
    i2c_scan();
    pmic_rails_print_status();
#endif

    ret = pmic_battery_init();
    if (ret < 0) {
        printk("PMIC: battery init failed (%d)\n", ret);
    } else {
        printk("PMIC: battery init OK\n");
    }

    /* Before sm_init(): a boot error's error_entry() updates the case link. */
    ret = case_link_init(&batt_report_sem);
    if (ret < 0) {
        printk("UART: case link init failed (%d)\n", ret);
    } else {
        printk("UART: case link init OK\n");
    }

    sm_init(boot_error);
    printk("SM: init OK\n");

    ret = pmic_dock_detect_init(on_dock_change);
    if (ret < 0) {
        printk("PMIC: dock detect init failed (%d)\n", ret);
    } else {
        printk("PMIC: dock detect init OK\n");
    }

    ret = pmic_fault_detect_init(on_charger_error);
    if (ret < 0) {
        printk("PMIC: fault detect init failed (%d)\n", ret);
    } else {
        printk("PMIC: fault detect init OK\n");
    }

    ret = storage_init();
    if (ret < 0) {
        printk("Storage: init failed (%d)\n", ret);
    } else {
        printk("Storage: init OK\n");
    }

    ret = ble_init();
    if (ret < 0) {
        printk("BLE: init failed (%d)\n", ret);
    } else {
        printk("BLE: init OK\n");
    }
    
    const struct device *hw_wdt = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(wdt0));

    if (hw_wdt == NULL || !device_is_ready(hw_wdt)) {
        printk("WDT: hardware watchdog not ready, no fallback\n");
        hw_wdt = NULL;
    }
    ret = task_wdt_init(hw_wdt);
    if (ret != 0) {
        printk("WDT: task_wdt_init failed (%d)\n", ret);
    } else {
        printk("WDT: task_wdt init OK%s\n", hw_wdt ? "" : " (no hw fallback)");
    }

    printk("creating state thread \n");
    k_tid_t state_tid = k_thread_create(
        &state_thread_data, state_stack,
        K_THREAD_STACK_SIZEOF(state_stack),
        state_thread, NULL, NULL, NULL,
        STATE_PRIORITY, 0, K_NO_WAIT);
    k_thread_name_set(state_tid, "state");

    printk("creating afe thread \n");
    k_tid_t afe_tid = k_thread_create(
        &afe_thread_data, afe_stack,
        K_THREAD_STACK_SIZEOF(afe_stack),
        afe_thread, NULL, NULL, NULL,
        AFE_PRIORITY, 0, K_NO_WAIT);
    k_thread_name_set(afe_tid, "afe");

    printk("creating ble data transfer thread \n");
    k_tid_t data_tid = k_thread_create(
        &data_thread_data, data_stack,
        K_THREAD_STACK_SIZEOF(data_stack),
        data_thread, NULL, NULL, NULL,
        DATA_PRIORITY, 0, K_NO_WAIT);
    k_thread_name_set(data_tid, "data");

    printk("creating uart transfer thread \n");
    k_tid_t uart_tid = k_thread_create(
        &uart_thread_data, uart_stack,
        K_THREAD_STACK_SIZEOF(uart_stack),
        uart_thread, NULL, NULL, NULL,
        UART_PRIORITY, 0, K_NO_WAIT);
    k_thread_name_set(uart_tid, "uart");

    return 0;
}
