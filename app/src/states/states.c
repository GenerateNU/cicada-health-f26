#include "states.h"
#include "error.h"
#include "uart.h"
#include <zephyr/kernel.h>

/* Only reachable through the functions below, which hold sm_mutex.
 * k_mutex is recursive, so a locked function can call another one. */
K_MUTEX_DEFINE(sm_mutex);

static sm_ctx_t g_sm = {
    .current            = STATE_IDLE,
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

    if (new_state == g_sm.current) {
        k_mutex_unlock(&sm_mutex);
        return;
    }

    printk("State: %s -> %s \n", get_state_name(g_sm.current), get_state_name(new_state));

    if (g_sm.current == STATE_CHARGING) {
        charging_exit();
    } else if (g_sm.current == STATE_ERROR) {
        error_exit();
    }

    g_sm.previous          = g_sm.current;
    g_sm.current           = new_state;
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

    g_sm.current    = (boot_error == ERROR_NONE) ? STATE_IDLE : STATE_ERROR;
    g_sm.previous   = g_sm.current;
    g_sm.error_code = boot_error;

    printk("State machine intialized. Current state: %s \n", get_state_name(g_sm.current));
    if (g_sm.current == STATE_ERROR) {
        error_entry();
    } else {
        idle_entry();
    }

    k_mutex_unlock(&sm_mutex);
}

system_state_t sm_get_state(void)
{
    k_mutex_lock(&sm_mutex, K_FOREVER);
    system_state_t state = g_sm.current;
    k_mutex_unlock(&sm_mutex);
    return state;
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
    sm_transition(STATE_ERROR);
    k_mutex_unlock(&sm_mutex);
}

void sm_clear_error(void)
{
    k_mutex_lock(&sm_mutex, K_FOREVER);
    g_sm.error_code = ERROR_NONE;
    k_mutex_unlock(&sm_mutex);
}

/******** Transition Entry Functions ********/
void idle_entry(void)
{
    printk("Entering IDLE \n");
}

void charging_entry(void)
{
    printk("Entering CHARGING \n");
    /* Start battery reporting in the UART thread. */
    atomic_set(&batt_report_active, 1);
    k_sem_give(&batt_report_sem);
}

void charging_exit(void)
{
    /* Stop battery reporting; the UART thread sees this on its next loop. */
    atomic_set(&batt_report_active, 0);
}

void error_exit(void)
{
    /* Clear the error code and the bits error_entry() reported to the case
     * (lock-free, never blocks). */
    printk("Leaving ERROR - clearing code %d \n", g_sm.error_code);
    g_sm.error_code = ERROR_NONE;
    case_link_update_error(ERR_PMIC | ERR_AFE | ERR_BLE, false);
}

void prep_entry(void)
{
    printk("Entering PREP \n");
}

void collect_entry(void)
{
    printk("Entering COLLECT \n");
}

void pairing_entry(void)
{
    printk("Entering PAIRING \n");
}

void connected_entry(void)
{
    printk("Entering CONNECTED \n");
}

void done_entry(void)
{
    printk("Entering DONE \n");
}

void error_entry(void)
{
    printk("Entering ERROR - code: %d \n", g_sm.error_code);

    /* Report to the case. Best effort: lock-free, never blocks; the UART
     * thread sends it only if docked. */
    switch (g_sm.error_code) {
        case ERROR_OVERCHARGING:    case_link_update_error(ERR_PMIC, true); break;
        case ERROR_AFE_INIT:        case_link_update_error(ERR_AFE, true);  break;
        case ERROR_BLE_CONNECTION:  case_link_update_error(ERR_BLE, true);  break;
        default:                    break;
    }

    switch (g_sm.error_code) {
        case ERROR_OVERCHARGING:    overcharging_error();   break;
        case ERROR_AFE_INIT:        afe_error();            break;
        case ERROR_BLE_CONNECTION:  pairing_error();        break;
        default:                    break;
    }
}
