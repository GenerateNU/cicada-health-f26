// #include <stdio.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include "states.h"
#include "error.h"
#include "pmic_rails.h"
#include "dockDetect.h"
#include "chargeStatus.h"
#include "chargeFault.h"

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

/* Send battery status to the charging case.
 * TODO: replace printk with the UART driver once it exists. */
static void uart_send_status(enum pmic_batt_level level, enum pmic_charge_state state)
{
    printk("UART TX: battery %d%%, %s\n", (int)level, pmic_charge_state_str(state));
}

/*
 * Battery reporting. All chargeStatus calls after init happen here only
 * (the module keeps unlocked static state). Blocks with K_FOREVER until
 * charging_entry() gives batt_report_sem; stops once charging_exit()
 * clears batt_report_active.
 */
void uart_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);
    printk("UART thread started\n");

    struct pmic_battery_status status;

    while (1) {
        k_sem_take(&batt_report_sem, K_FOREVER);

        while (atomic_get(&batt_report_active)) {
            int ret = pmic_battery_update(&status);

            if (ret < 0) {
                printk("UART: battery read failed (%d)\n", ret);
            } else {
                uart_send_status(pmic_batt_level_get(&status), status.charge_state);
            }

            /* Wait one period. Re-entering CHARGING gives the semaphore
             * and wakes this early, which is fine. */
            k_sem_take(&batt_report_sem, K_SECONDS(BATT_REPORT_PERIOD_S));
        }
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
