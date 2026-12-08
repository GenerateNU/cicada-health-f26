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
#define SKIP_DOCK 0
/* 1 = leave IDLE for PREP right away (no dock/removal event needed), so the
 * AFE starts up at boot. For AFE bring-up only. */
#ifndef SKIP_IDLE
#define SKIP_IDLE 0
#endif

#define STATE_STACK_SIZE    2048
#define STATE_PRIORITY      4
#define AFE_STACK_SIZE  3072   /* ADI functions put large structs on the stack */
#define AFE_PRIORITY    5
#define DATA_STACK_SIZE    4096
#define DATA_PRIORITY      3
#define UART_STACK_SIZE  2048
#define UART_PRIORITY    6
#define CHARGE_STACK_SIZE  2048
#define CHARGE_PRIORITY    7

/* How often the UART thread resends the status to the case (every state,
 * docked or not). Any change is also sent right away. */
#define BATT_REPORT_PERIOD_S  1

/* How often the charging thread reads the PMIC. */
#define CHARGE_READ_PERIOD_S  2

/* How long the device stays in ERROR before returning to IDLE. */
#define ERROR_HOLD_S  180

/******** State machine event queue ********/
K_MSGQ_DEFINE(event_queue, sizeof(system_event_t), 16, 4);

/******** Case reporting (always on) ********/
K_SEM_DEFINE(batt_report_sem, 0, 1);

/* Charging thread: wakes early on battery_report_request(). */
static K_SEM_DEFINE(charge_wake_sem, 0, 1);
/* REPORT_* flags requested, not yet read by the charging thread. */
static atomic_t charge_report_flags = ATOMIC_INIT(0);
/* REPORT_* flags handed on to the UART thread after the PMIC was read. */
static atomic_t uart_report_flags = ATOMIC_INIT(0);

void battery_report_request(atomic_val_t flags)
{
    atomic_or(&charge_report_flags, flags);
    k_sem_give(&charge_wake_sem);
}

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
K_THREAD_STACK_DEFINE(charge_stack, CHARGE_STACK_SIZE);
static struct k_thread charge_thread_data;

/* Callbacks only post events; never call sm_* (see sm_mutex in states.c). */
/* Post an event to the state thread. Never blocks: safe from callbacks and
 * workqueue context. */
static void post_event(system_event_t evt)
{
    if (k_msgq_put(&event_queue, &evt, K_NO_WAIT) != 0) {
        printk("EVT: queue full, dropped event %d\n", evt);
    }
}

/* Runs in the PMIC driver / system workqueue: only post, never transition. */
static void on_dock_change(bool docked)
{
    post_event(docked ? EVT_IN_CASE : EVT_REMOVED_FROM_CASE);
    if (docked) {
        battery_report_request(REPORT_FORCE);   /* report to the case right away */
    }
}

/* Runs in the PMIC driver / system workqueue: only wake the charging thread,
 * which tries to restart the charger (pmic_fault_recovery_step()) and posts
 * EVT_CHARGER_FAULT only if that keeps failing. */
static void on_charger_error(void)
{
    battery_report_request(REPORT_FORCE);
}

void state_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);
    printk("State thread started\n");

    system_event_t evt;

    while (1) {
        switch (sm_get_state()) {

        /* ── IDLE: docked and waiting to be taken out (after DONE, or at
         * boot until the first dock event). Removal -> PREP; EVT_IN_CASE
         * (boot docked) -> CHARGING. ── */
        case STATE_IDLE:
        #if SKIP_IDLE
            printk("SKIP_IDLE: going straight to PREP\n");
            sm_transition(STATE_PREP);
            break;
        #endif
            k_msgq_get(&event_queue, &evt, K_FOREVER);
            if (evt == EVT_IN_CASE) {
                sm_transition(STATE_CHARGING);
            } else if (evt == EVT_REMOVED_FROM_CASE) {
                sm_transition(STATE_PREP);
            }
        #if SKIP_CHARGING
            printk("SKIP_CHARGING: faking EVT_IN_CASE\n");
            k_sleep(K_SECONDS(2)); 
            sm_transition(STATE_PREP);
        #endif
            break;

        /* ── CHARGING: after an upload, wait for 100% (-> DONE clears
         * storage). Otherwise wait to be removed from the case. ── */
        case STATE_CHARGING:
            #if SKIP_CHARGING
            if (!sm_upload_awaiting_clear()) {
                printk("SKIP_CHARGING: leaving CHARGING\n");
                k_sleep(K_SECONDS(2));
                sm_transition(STATE_PREP);
                break;
            }
            #endif
            k_msgq_get(&event_queue, &evt, K_FOREVER);
            switch (evt) {
            case EVT_BATT_FULL:
                if (sm_upload_awaiting_clear()) {
                    sm_transition(STATE_DONE);
                }
                break;
            case EVT_REMOVED_FROM_CASE:
                /* Taken out before 100% after an upload: still clear the
                 * sent data (DONE then goes to PREP, not IDLE). */
                sm_transition(sm_upload_awaiting_clear() ? STATE_DONE : STATE_PREP);
                break;
            case EVT_CHARGER_FAULT:
                sm_raise_error(ERROR_CHARGER_FAULT);
                break;
            default:
                break;
            }
            break;

        /* ── PREP: AFE thread initializes and waits for sensor contact.
         * Undocked it never gives up: after PREP_TIMEOUT_S it only logs and
         * keeps measuring. Contact -> COLLECT, docking -> CHARGING. ── */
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
                sm_transition(STATE_CHARGING);
                break;
            case EVT_PREP_TIMEOUT:
                if (pmic_is_docked()) {
                    /* Its EVT_IN_CASE was lost or is still queued. */
                    sm_transition(STATE_CHARGING);
                } else {
                    /* Stay in PREP, AFE untouched (no restart/recalibration). */
                    printk("PREP: no contact yet, continuing slow contact check\n");
                }
                break;
            case EVT_AFE_ERROR:
                sm_raise_error(ERROR_AFE_INIT);
                break;
            default:
                break;
            }
            break;

        /* ── COLLECT: AFE thread stores samples until docked in the case ── */
        case STATE_COLLECT:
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

        /* ── PAIRING (docked): BLE_INIT + battery level to the case (flash
         * checked; empty -> CHARGING, no upload), then advertise until a
         * phone connects. A timeout retries, up to BLE_RECONNECT_MAX. ── */
        case STATE_PAIRING:
            #if SIMULATE_PAIRING_FAIL
                sm_raise_error(ERROR_BLE_CONNECTION);
                break;
            #endif

            k_msgq_get(&event_queue, &evt, K_FOREVER);
            switch (evt) {
            case EVT_BATT_REPORTED:
                sm_pairing_start_adv();     /* also stops the report timer */
                break;
            case EVT_BATT_REPORT_TIMEOUT:
                printk("PAIRING: no battery report in 5 s, advertising anyway\n");
                sm_pairing_start_adv();     /* no-op if a late report already started it */
                break;
            case EVT_BLE_CONNECTED:
                sm_set_flag(SM_FLAG_BLE_CONNECTED);
                sm_transition(STATE_CONNECTED);
                break;
            case EVT_PAIRING_TIMEOUT:
                sm_pairing_retry();
                break;
            case EVT_REMOVED_FROM_CASE:
                /* Upload interrupted: stored data is kept. */
                sm_raise_error(ERROR_UNDOCKED);
                break;
            case EVT_IN_CASE:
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
                sm_transition(STATE_CHARGING);
                break;
            case EVT_BLE_DISCONNECTED:
                /* Advertise again; the next transfer resends everything. */
                sm_ble_link_lost();
                break;
            case EVT_TRANSFER_ERROR:
                /* Not posted when the link dropped (see data_thread()). */
                sm_raise_error(ERROR_BLE_CONNECTION);
                break;
            case EVT_REMOVED_FROM_CASE:
                /* Upload interrupted: stored data is kept. */
                sm_raise_error(ERROR_UNDOCKED);
                break;
            case EVT_IN_CASE:
            default:
                break;
            }
            break;

        /* ── DONE (battery full after an upload): data thread clears
         * storage, then IDLE while still docked (PREP if it was taken out) ── */
        case STATE_DONE:
            k_msgq_get(&event_queue, &evt, K_FOREVER);
            switch (evt) {
            case EVT_DATA_CLEARED:
                sm_transition(pmic_is_docked() ? STATE_IDLE : STATE_PREP);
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

        /* ── ERROR: hold for ERROR_HOLD_S, then CHARGING if docked, else
         * PREP (stored data is kept: only DONE clears it). ── */
        case STATE_ERROR: {
            int64_t until = k_uptime_get() + (int64_t)ERROR_HOLD_S * MSEC_PER_SEC;
            int64_t left;

            while ((left = until - k_uptime_get()) > 0) {
                if (k_msgq_get(&event_queue, &evt, K_MSEC(left)) == 0 &&
                    evt == EVT_IN_CASE) {
                    battery_report_request(REPORT_FORCE);
                }
            }

            /* A dock change after this check is still queued and is
             * handled by the next state. */
            sm_transition(pmic_is_docked() ? STATE_CHARGING : STATE_PREP);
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
    default:
        return CHG_ERROR;
    }
}

/* Put the battery status into the case link. Returns true if full. */
static bool charge_update_case(enum pmic_batt_level level, enum pmic_charge_state state)
{
    enum charge_state charge = case_charge_state(state);

    /* Report full as soon as the battery level reads 100%, without waiting
     * for the PMIC to finish the CV phase and set its "complete" bit. */
    if (charge == CHG_CHARGING && level == PMIC_BATT_100) {
        charge = CHG_FULL;
    }

    case_link_update_battery((enum batt_level)((int)level / 25));
    case_link_update_charge(charge);
    return charge == CHG_FULL;
}

/*
 * Charging thread: the only reader of the PMIC battery status and the only
 * caller of case_link_update_battery() / _charge(). Reads every
 * CHARGE_READ_PERIOD_S and on battery_report_request(); in CHARGING it posts
 * EVT_BATT_FULL once the battery is at 100%.
 */
void charge_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);
    printk("Charging thread started\n");

    struct pmic_battery_status status;

    while (1) {
        int ret = pmic_battery_update(&status);

        if (ret < 0) {
            printk("CHARGE: battery read failed (%d)\n", ret);
        } else {
            if (charge_update_case(pmic_batt_level_get(&status), status.charge_state) &&
                sm_get_state() == STATE_CHARGING) {
                post_event(EVT_BATT_FULL);
            }

            case_link_update_pmic_debug((uint16_t)(status.voltage * 1000.0f),
                                        status.error_reason);

            /* Clears a charger fault and re-enables charging; true only once
             * the restarts have run out. */
            if (pmic_fault_recovery_step(pmic_is_docked(), status.error_reason)) {
                post_event(EVT_CHARGER_FAULT);
            }
        }

        /* Hand requests on to the UART thread only after the read, so the
         * frame it sends carries this battery level. Forwarded even if the
         * read failed, so PAIRING never waits on a dead PMIC. */
        atomic_val_t flags = atomic_clear(&charge_report_flags);

        if (flags != 0) {
            atomic_or(&uart_report_flags, flags);
            k_sem_give(&batt_report_sem);
        }

        k_sem_take(&charge_wake_sem, K_SECONDS(CHARGE_READ_PERIOD_S));
    }
}

void uart_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);
    printk("UART thread started\n");

    int64_t next_report = 0;

    while (1) {
        int64_t now = k_uptime_get();
        bool force = false;

        if (now >= next_report) {
            next_report = now + (int64_t)BATT_REPORT_PERIOD_S * MSEC_PER_SEC;
            force = true;   /* send every period, even if unchanged */
        }

        atomic_val_t flags = atomic_clear(&uart_report_flags);

        if (flags & (REPORT_FORCE | REPORT_ACK)) {
            force = true;
        }

        /* Sends every period, and right away when the status changes
         * (battery/charge from the charging thread, ble from ble.c, errors).
         * Sent in every state, COLLECT included: the case needs a frame to
         * turn VBUS on, and docking (EVT_IN_CASE) is only seen once VBUS is up. */
        case_link_flush(force);

        if (flags & REPORT_ACK) {
            post_event(EVT_BATT_REPORTED);  /* PAIRING may advertise now */
        }

        int64_t wait = next_report - k_uptime_get();

        k_sem_take(&batt_report_sem, K_MSEC(MAX(wait, 0)));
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

    printk("creating charging thread \n");
    k_tid_t charge_tid = k_thread_create(
        &charge_thread_data, charge_stack,
        K_THREAD_STACK_SIZEOF(charge_stack),
        charge_thread, NULL, NULL, NULL,
        CHARGE_PRIORITY, 0, K_NO_WAIT);
    k_thread_name_set(charge_tid, "charge");

    return 0;
}
