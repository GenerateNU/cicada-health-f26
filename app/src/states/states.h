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

typedef enum {
    SM_FLAG_PLACED_IN_CASE = 0,
    SM_FLAG_AFE_READY,
    SM_FLAG_DEVICE_REMOVED,
    SM_FLAG_BLE_CONNECTED,
    SM_FLAG_DATA_TRANSFERRED,
} sm_flag_t;

const char *get_state_name(system_state_t state);
void sm_init(void);
void sm_transition(system_state_t new_state);

/*** Thread-safe access to the state machine (all calls take the SM mutex) ***/
system_state_t sm_get_state(void);
void           sm_set_flag(sm_flag_t flag);
bool           sm_get_flag(sm_flag_t flag);
error_code_t   sm_get_error(void);
void           sm_raise_error(error_code_t code);   /* sets code + goes to ERROR */
void           sm_clear_error(void);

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