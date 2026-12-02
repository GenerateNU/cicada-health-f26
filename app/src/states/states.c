#include "states.h"
#include <zephyr/kernel.h>

sm_ctx_t g_sm = {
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

void sm_transition(system_state_t new_state)
{
    if (new_state == g_sm.current) return;

    printk("State: %s -> %s \n", get_state_name(g_sm.current), get_state_name(new_state));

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
}

void sm_init(void)
{
    g_sm.current    = STATE_IDLE;
    g_sm.previous    = STATE_IDLE;
    g_sm.error_code = ERROR_NONE;

    printk("State machine intialized. Current state: %s \n", get_state_name(g_sm.current));
}

/******** Transition Entry Functions ********/
void idle_entry(void)
{
    printk("Entering IDLE \n");
}

void charging_entry(void)
{
    printk("Entering CHARGING \n");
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
}
