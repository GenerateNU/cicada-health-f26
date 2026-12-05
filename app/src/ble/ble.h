#ifndef BLE_H
#define BLE_H

#include <stdbool.h>
#include <zephyr/kernel.h>

/*
 * BLE link to the phone. Like the AFE module, it never changes the state
 * machine: connection callbacks only post EVT_BLE_CONNECTED /
 * EVT_BLE_DISCONNECTED to event_queue.
 */

/* bt_enable() only; advertising starts in PAIRING (ble_adv_start()). */
int ble_init(void);

/* Connectable advertising on/off. Called from pairing_entry() / pairing_exit(). */
int  ble_adv_start(void);
void ble_adv_stop(void);

/* Drop the current connection, if any. Never waits for the disconnect. */
void ble_disconnect(void);

/* Wait until the phone has enabled notifications on the data characteristic.
 * Returns 0 once enabled, -EAGAIN on timeout. */
int ble_wait_subscribed(k_timeout_t timeout);

/* Phone -> device commands written to the CTRL characteristic. */
int ble_wait_for_command(uint8_t *cmd, k_timeout_t timeout);

/* Send every stored record as a notification. Blocks; call from the data
 * thread only. Returns 0 when all records were sent. */
int send_storage_data(void);

#endif // BLE_H
