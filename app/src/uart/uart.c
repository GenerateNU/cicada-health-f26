#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/crc.h>
#include "uart.h"

static const struct device *uart = DEVICE_DT_GET(DT_NODELABEL(uart0));

static struct case_link_status current;
static K_MUTEX_DEFINE(status_lock);
static K_SEM_DEFINE(status_changed, 0, 1);

static void updated(uint8_t *field, uint8_t value)
{
    bool changed; 

    k_mutex_lock(&status_lock, K_FOREVER);
    changed = (*field != value);
    *field = value;
    k_mutex_unlock(&status_lock);

    if (changed) {
        k_sem_give(&status_changed);
    }
}

void case_link_update_battery(enum batt_level level)
{
    updated(&current.battery, level);
}

void case_link_update_charge(enum charge_state state)
{
    updated(&current.charge, state);
}

void case_link_update_ble(enum ble_state state)
{
    updated(&current.ble, state);
}

void case_link_update_error(uint8_t mask, bool set)
{
    uint8_t e = current.error;
    update_field(&current.error, set ? (e | mask) : (e & ~mask));
}

static void send_frame(const struct case_link_status *status)
{
    uint8_t frame[CASE_LINK_FRAME_LEN] = {
        CASE_LINK_SYNC,
        CASE_LINK_VERSION,
        status->battery,
        status->charge,
        status->ble,
        status->error,
        0
    };
    frame[6] = crc16_ccitt(0xFF, &frame[1], 5);

    for (int i = 0; i < CASE_LINK_FRAME_LEN; i++) {
        uart_poll_out(uart, frame[i]);
    }
}

static void case_link_thread(void) {
    struct case_link_status stat;

    while (1) {
        k_sem_take(&status_changed, K_MSEC(500));

        k_mutex_lock(&status_lock, K_FOREVER);
        stat = current;
        k_mutex_unlock(&status_lock);

        send_frame(&stat);
    }
}

K_THREAD_DEFINE(case_link_tid, 768, case_link_thread, NULL, NULL, NULL, 7, 0, 0);