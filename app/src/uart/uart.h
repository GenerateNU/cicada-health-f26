#ifndef CASE_LINK_UART_H
#define CASE_LINK_UART_H

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/kernel.h>

#define CASE_LINK_SYNC  0xA5
#define CASE_LINK_VERSION 0x67    /* 103. The case ignores this byte (CRC still covers it) */
#define CASE_LINK_FRAME_LEN 7

enum batt_level {
    BATT_LEVEL_0 = 0,
    BATT_LEVEL_25,
    BATT_LEVEL_50,
    BATT_LEVEL_75,
    BATT_LEVEL_100
};

enum charge_state {
    CHG_NOT_CHARGING = 0,
    CHG_CHARGING,
    CHG_FULL,
    CHG_ERROR
};

/* Values are on the wire: the case firmware's decoder must match. */
enum ble_state {
    BLE_OFF = 0,
    BLE_INIT,               /* 1: PAIRING started with data in flash (sent before ADVERTISING; empty flash stays OFF) */
    BLE_ADVERTISING,
    BLE_CONNECTED,
    BLE_TRANSFERRING,
    BLE_TRANSFER_COMPLETE
};

/* error bitmask */
#define ERR_AFE       (1u << 0)
#define ERR_FLASH     (1u << 1)
#define ERR_PMIC      (1u << 2)
#define ERR_BLE       (1u << 3)
#define ERR_WDT_RESET (1u << 4)   /* last boot was a watchdog reset */

struct case_link_status {
    uint8_t battery;
    uint8_t charge;
    uint8_t ble;
    uint8_t error;
};

/*
 * Call once from main() before the UART thread starts. `wake` is the UART
 * thread's semaphore: every update that changes the status gives it.
 */
int case_link_init(struct k_sem *wake);

/*
 * Update the status. Safe from any thread; never touch the UART driver.
 * case_link_update_error() is lock-free, so it is safe from error_entry()
 * and callbacks (best effort: it never blocks).
 */
void case_link_update_battery(enum batt_level level);
void case_link_update_charge(enum charge_state state);
void case_link_update_ble(enum ble_state state);
void case_link_update_error(uint8_t mask, bool set);

/*
 * UART thread only. Sends one frame if the status changed (or `force`),
 * docked or not, in every state.
 */
void case_link_flush(bool force);

#endif /* CASE_LINK_UART_H */
