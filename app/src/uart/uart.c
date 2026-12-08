#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/crc.h>
#include "uart.h"

/*
 * Case link: TX-only frames to the charging case over the pogo pins.
 * Only the UART thread in main.c calls case_link_flush(), so it is the only
 * caller of the UART driver.
 *
 * Power: uart0 has disable-rx and CONFIG_PM_DEVICE is off, so the nRF UARTE
 * driver runs in low-power mode and enables the peripheral only while a
 * frame is being sent.
 *
 * case_link_update_*() are called from BT callbacks and work items: they
 * take only status_lock / atomics. Callbacks only post events; never call
 * sm_* (see sm_mutex in states.c).
 */

static const struct device *uart = DEVICE_DT_GET(DT_NODELABEL(uart0));

static struct case_link_status current;
static K_MUTEX_DEFINE(status_lock);
static atomic_t error_bits;     /* lock-free so error_entry() never blocks */
static atomic_t pending;        /* status changed since the last frame was sent */
static struct k_sem *wake_sem;

/* Record that a frame needs sending and wake the UART thread. Never blocks. */
static void mark_pending(void)
{
    atomic_set(&pending, 1);
    if (wake_sem != NULL) {
        k_sem_give(wake_sem);
    }
}

static void updated(uint8_t *field, uint8_t value)
{
    bool changed;

    k_mutex_lock(&status_lock, K_FOREVER);
    changed = (*field != value);
    *field = value;
    k_mutex_unlock(&status_lock);

    if (changed) {
        mark_pending();
    }
}

int case_link_init(struct k_sem *wake)
{
    wake_sem = wake;

    if (!device_is_ready(uart)) {
        printk("CASE LINK: uart0 not ready\n");
        return -ENODEV;
    }
    return 0;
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
    atomic_val_t old = set ? atomic_or(&error_bits, mask)
                           : atomic_and(&error_bits, ~(atomic_val_t)mask);
    atomic_val_t now = set ? (old | mask) : (old & ~(atomic_val_t)mask);

    if (old != now) {
        mark_pending();
    }
}

static atomic_t dbg_vbat_mv;
static atomic_t dbg_error_reason;

void case_link_update_pmic_debug(uint16_t vbat_mv, uint8_t error_reason)
{
    if (!CASE_LINK_DEBUG_PMIC) {
        return;
    }
    atomic_set(&dbg_vbat_mv, vbat_mv);
    atomic_set(&dbg_error_reason, error_reason);
}

/* CASE_LINK_DEBUG_PMIC: put the voltage or the error reason in the ble byte,
 * alternating every frame (see uart.h). */
static void apply_pmic_debug(struct case_link_status *stat)
{
    static bool send_vbat;

    if (send_vbat) {
        stat->ble = (uint8_t)MIN(atomic_get(&dbg_vbat_mv) / 20, 255);
        stat->error |= CASE_LINK_DEBUG_TAG_VBAT;
    } else {
        stat->ble = (uint8_t)atomic_get(&dbg_error_reason);
    }
    send_vbat = !send_vbat;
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

    printk("CASE LINK TX: %02x %02x %02x %02x %02x %02x %02x\n",
           frame[0], frame[1], frame[2], frame[3], frame[4], frame[5], frame[6]);

    for (int i = 0; i < CASE_LINK_FRAME_LEN; i++) {
        uart_poll_out(uart, frame[i]);
    }
}

void case_link_flush(bool force)
{
    struct case_link_status stat;

    if (!atomic_clear(&pending) && !force) {
        return;
    }

    k_mutex_lock(&status_lock, K_FOREVER);
    stat = current;
    k_mutex_unlock(&status_lock);
    stat.error = (uint8_t)atomic_get(&error_bits);

    if (CASE_LINK_DEBUG_PMIC) {
        apply_pmic_debug(&stat);
    }

    send_frame(&stat);
}
