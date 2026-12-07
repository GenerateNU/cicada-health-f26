#ifndef BLE_H
#define BLE_H

#include <stdbool.h>
#include <zephyr/kernel.h>

/*
 * BLE link to the phone. Like the AFE module, it never changes the state
 * machine: connection callbacks only post EVT_BLE_CONNECTED /
 * EVT_BLE_DISCONNECTED to event_queue.
 *
 * It reports the link to the case (case_link_update_ble(), which wakes the
 * UART thread): INIT when PAIRING starts with data in flash (stays OFF if flash is empty), ADVERTISING when advertising starts, CONNECTED on connect,
 * TRANSFERRING / TRANSFER_COMPLETE from send_storage_data(), OFF when
 * advertising stops without a connection or the link is lost.
 */

/* Back to BLE_OFF (e.g. clears TRANSFER_COMPLETE). From idle/prep entry. */
void ble_status_clear(void);

/* Report BLE_INIT (PAIRING started, flash has data to send). From pairing_begin(),
 * only if storage_has_data(); with an empty flash the status stays BLE_OFF.
 * before the battery report frame, so the case sees it before ADVERTISING.
 * Cleared to OFF by ble_adv_stop(). */
void ble_status_init(void);

/* bt_enable() only; advertising starts in PAIRING (ble_adv_start()). */
int ble_init(void);

/* Connectable advertising on/off. Called from pairing_entry() / pairing_exit().
 * If the previous connection has not been recycled yet, ble_adv_start()
 * returns 0 and advertising starts from a work item once it is; if it then
 * fails, EVT_PAIRING_TIMEOUT is posted. */
int  ble_adv_start(void);
void ble_adv_stop(void);

/* HCI reason of the last disconnect (for logging). */
uint8_t ble_last_disconnect_reason(void);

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
