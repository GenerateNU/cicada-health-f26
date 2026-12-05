// #include <stdio.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include "states.h"
#include "error.h"
#include "pmic_rails.h"
#include "dockDetect.h"
#include "chargeStatus.h"
#include "chargeFault.h"
#include "uart.h"

/* Set any of these to 1 to exercise an error path */
#ifndef SIMULATE_AFE_FAIL
#define SIMULATE_AFE_FAIL 0
#endif
#ifndef SIMULATE_PAIRING_FAIL
#define SIMULATE_PAIRING_FAIL 0
#endif


#define STATE_STACK_SIZE    2048
#define STATE_PRIORITY      4
#define AFE_STACK_SIZE  2048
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
K_MSGQ_DEFINE(event_queue, sizeof(system_event_t), 8, 4);

/******** Battery reporting (CHARGING only) ********/
K_SEM_DEFINE(batt_report_sem, 0, 1);
atomic_t batt_report_active = ATOMIC_INIT(0);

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

        /*
         * IDLE and CHARGING block on the event queue (posted by the PMIC
         * callbacks). The other states still wait 5 s, then a simulated
         * event sets their flag, until their real threads post events.
         */

        /* ── IDLE: wait to be placed in the case ── */
        case STATE_IDLE:
            k_msgq_get(&event_queue, &evt, K_FOREVER);
            if (evt == EVT_IN_CASE) {
                sm_transition(STATE_CHARGING);
            }
            break;

        /* ── CHARGING: wait to be removed from the case, or a fault ── */
        case STATE_CHARGING:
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

        /* ── PREP: wait for the AFE to initialize ── */
        case STATE_PREP:
            k_msleep(5000);
            #if SIMULATE_AFE_FAIL
                sm_raise_error(ERROR_AFE_INIT);
                break;
            #endif
            sm_set_flag(SM_FLAG_AFE_READY);  /* simulated */

            if (sm_get_flag(SM_FLAG_AFE_READY)) {
                sm_transition(STATE_COLLECT);
            }
            break;

        /* ── COLLECT: timed collection window ── */
        case STATE_COLLECT:
            k_msleep(5000);
            sm_transition(STATE_PAIRING);
            break;

        /* ── PAIRING: wait for a BLE connection ── */
        case STATE_PAIRING:
            k_msleep(5000);
            #if SIMULATE_PAIRING_FAIL
                sm_raise_error(ERROR_BLE_CONNECTION);
                break;
            #endif
            sm_set_flag(SM_FLAG_BLE_CONNECTED);  /* simulated */

            if (sm_get_flag(SM_FLAG_BLE_CONNECTED)) {
                sm_transition(STATE_CONNECTED);
            }
            break;

        /* ── CONNECTED: wait for the data transfer to finish ── */
        case STATE_CONNECTED:
            k_msleep(5000);
            sm_set_flag(SM_FLAG_DATA_TRANSFERRED);  /* simulated */

            if (sm_get_flag(SM_FLAG_DATA_TRANSFERRED)) {
                sm_transition(STATE_DONE);
            }
            break;

        /* ── DONE ── */
        case STATE_DONE:
            k_msleep(5000);
            sm_transition(STATE_IDLE);
            break;

        /* ── ERROR: hold for ERROR_HOLD_S, then go back to IDLE ── */
        case STATE_ERROR: {
            int64_t until = k_uptime_get() + (int64_t)ERROR_HOLD_S * MSEC_PER_SEC;
            int64_t left;

            /* Keep reading events so the queue doesn't fill up. */
            while ((left = until - k_uptime_get()) > 0) {
                if (k_msgq_get(&event_queue, &evt, K_MSEC(left)) == 0 &&
                    evt == EVT_IN_CASE) {
                    /* Docked again: wake the UART thread so an error code
                     * that was raised while undocked gets sent now. */
                    k_sem_give(&batt_report_sem);
                }
            }

            sm_transition(STATE_IDLE);

            /* The EVT_IN_CASE (if any) was consumed above. If still docked,
             * re-post it so IDLE goes on to CHARGING as usual. */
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

void afe_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);
    printk("AFE thread started\n");

    while (1) {
        k_sleep(K_FOREVER);
    }
}

void data_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);
    printk("Data thread started\n");

    while (1) {
        k_sleep(K_FOREVER);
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

/* Put the battery status into the case link frame (0/25/50/75/100 -> 0..4). */
static void uart_send_status(enum pmic_batt_level level, enum pmic_charge_state state)
{
    case_link_update_battery((enum batt_level)((int)level / 25));
    case_link_update_charge(case_charge_state(state));
}

/*
 * The only thread that touches the UART (through case_link_flush()).
 *
 * Battery reporting: all chargeStatus calls after init happen here only
 * (the module keeps unlocked static state). It runs only while
 * batt_report_active is set (CHARGING): once on entry, then every
 * BATT_REPORT_PERIOD_S.
 *
 * Otherwise the thread blocks with K_FOREVER on batt_report_sem, which is
 * given by charging_entry() and by every case link status change (e.g. the
 * error code from error_entry()).
 */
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
    }

#ifdef CONFIG_CICADA_PMIC_DEBUG
    i2c_scan();
    pmic_rails_print_status();
#endif

    ret = pmic_battery_init();
    if (ret < 0) {
        printk("PMIC: battery init failed (%d)\n", ret);
    }

    /* Before sm_init(): a boot error's error_entry() updates the case link. */
    ret = case_link_init(&batt_report_sem);
    if (ret < 0) {
        printk("UART: case link init failed (%d)\n", ret);
    }

    sm_init(boot_error);

    /* event_queue is statically defined, so it exists already. Init posts
     * the starting dock state once (EVT_IN_CASE if booted in the case). */
    ret = pmic_dock_detect_init(on_dock_change);
    if (ret < 0) {
        printk("PMIC: dock detect init failed (%d)\n", ret);
    }

    ret = pmic_fault_detect_init(on_charger_error);
    if (ret < 0) {
        printk("PMIC: fault detect init failed (%d)\n", ret);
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
