#ifndef STATES_H
#define STATES_H

#include <zephyr/kernel.h>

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
    ERROR_OVERHEATING,
    ERROR_OVERCHARGING,
    ERROR_AFE_INIT,
    ERROR_BLE_CONNECTION,
}   error_code_t;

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

extern sm_ctx_t g_sm;

const char *get_state_name(system_state_t state);
void sm_init(void);
void sm_transition(system_state_t new_state);

/*** Transition Entry Functions ***/
void idle_entry(void);
void charging_entry(void);
void prep_entry(void);
void collect_entry(void);
void pairing_entry(void);
void connected_entry(void);
void done_entry(void);
void error_entry(void);

#endif