// #include <stdio.h>
#include <zephyr/kernel.h>
#include "states.h"
#include "error.h"

/* Set any of these to 1 to exercise an error path */
#ifndef SIMULATE_OVERCHARGING
#define SIMULATE_OVERCHARGING 0
#endif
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
#define UART_STACK_SIZE  1024 
#define UART_PRIORITY    6

/******** Thread Config *******/
K_THREAD_STACK_DEFINE(state_stack,   STATE_STACK_SIZE);
K_THREAD_STACK_DEFINE(afe_stack, AFE_STACK_SIZE);
K_THREAD_STACK_DEFINE(data_stack,   DATA_STACK_SIZE);
K_THREAD_STACK_DEFINE(uart_stack, UART_STACK_SIZE);

static struct k_thread state_thread_data;
static struct k_thread afe_thread_data;
static struct k_thread data_thread_data;
static struct k_thread uart_thread_data;

void state_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);
    printk("State thread started\n");

    while (1) {
        switch (sm_get_state()) {

        /*
         * Each state waits 5 s, then a simulated event sets its flag.
         * Later the real threads (AFE, BLE, PMIC) will set these flags
         * and the state machine only moves on once its flag is set.
         */

        /* ── IDLE: wait to be placed in the case ── */
        case STATE_IDLE:
            k_msleep(5000);
            sm_set_flag(SM_FLAG_PLACED_IN_CASE);  /* simulated */

            if (sm_get_flag(SM_FLAG_PLACED_IN_CASE)) {
                sm_transition(STATE_CHARGING);
            }
            break;

        /* ── CHARGING: wait to be removed from the case ── */
        case STATE_CHARGING:
            k_msleep(5000);
            #if SIMULATE_OVERCHARGING
                sm_raise_error(ERROR_OVERCHARGING);
                break;
            #endif
            sm_set_flag(SM_FLAG_DEVICE_REMOVED);  /* simulated */

            if (sm_get_flag(SM_FLAG_DEVICE_REMOVED)) {
                sm_transition(STATE_PREP);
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

void uart_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);
    printk("UART thread started\n");

    while (1) {
        k_sleep(K_FOREVER);
    }
}

int main(void)
{
    printk("--------- BOOTING CICADA ---------\n");

    sm_init();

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
