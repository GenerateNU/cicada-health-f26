#include <stdint.h>

#define CASE_LINK_SYNC  0xA5
#define CASE_LINK_VERSION 0x01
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

enum ble_state {
    BLE_OFF = 0,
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