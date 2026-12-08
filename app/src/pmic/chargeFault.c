/* SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/mfd/npm13xx.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#include "chargeFault.h"

/**
 * CHARGER FAULT DETECTION AND RECOVERY
 *
 * Only NPM13XX_EVENT_CHG_ERROR is used: it is the only fault event the
 * Zephyr nPM13xx MFD driver exposes. It covers every charger error reason
 * (see the ERRREASON register in the nPM1304 datasheet), not only overcharge.
 **/

/* Wait between restarts: gives the charger time to show whether it held. */
#define CHG_FAULT_RETRY_DELAY_S  10

/* Restarts in a row before the fault is reported to the case. */
#define CHG_FAULT_MAX_RETRIES    10

/* Fault-free time after which the retry count starts over. */
#define CHG_FAULT_OK_RESET_S     60

#define PMIC_NODE    DT_NODELABEL(npm1304)
#define CHARGER_NODE DT_NODELABEL(npm1304_charger)

static const struct device *const pmic = DEVICE_DT_GET(PMIC_NODE);
static const struct device *const charger = DEVICE_DT_GET(CHARGER_NODE);

/* Callbacks only post events; never call sm_* (see sm_mutex in states.c). */
static struct gpio_callback fault_cb;
static pmic_fault_cb_t charger_error_cb;

/* Set by the fault event, read by the charging thread: catches a fault even
 * if the error reason read races with a clear. */
static atomic_t fault_event;

/* Charging thread only. */
static uint8_t retries;
static bool gave_up;
static int64_t next_retry_ms;
static int64_t last_fault_ms;

static void fault_event_handler(const struct device *dev, struct gpio_callback *cb,
				uint32_t events)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(cb);

	if (events & BIT(NPM13XX_EVENT_CHG_ERROR)) {
		atomic_set(&fault_event, 1);
		if (charger_error_cb != NULL) {
			charger_error_cb();
		}
	}
}

int pmic_fault_detect_init(pmic_fault_cb_t on_charger_error)
{
	if (!device_is_ready(pmic)) {
		printk("FAULT: PMIC device not ready\n");
		return -ENODEV;
	}

	charger_error_cb = on_charger_error;

	gpio_init_callback(&fault_cb, fault_event_handler, BIT(NPM13XX_EVENT_CHG_ERROR));
	return mfd_npm13xx_add_callback(pmic, &fault_cb);
}

/* Clear the charger error and re-enable charging. A nonzero desired charging
 * current makes the nPM13xx driver write ERRCLR then the charge-enable
 * register; the charge current itself stays as set in the devicetree. */
static int charger_restart(void)
{
	const struct sensor_value on = {.val1 = 1};

	return sensor_attr_set(charger, SENSOR_CHAN_GAUGE_DESIRED_CHARGING_CURRENT,
			       SENSOR_ATTR_CONFIGURATION, &on);
}

bool pmic_fault_recovery_step(bool docked, uint8_t error_reason)
{
	int64_t now = k_uptime_get();
	bool faulted = atomic_clear(&fault_event) || error_reason != 0;

	if (!docked) {
		/* Next dock starts fresh (the PMIC also stops charging without VBUS). */
		retries = 0;
		gave_up = false;
		next_retry_ms = 0;
		return false;
	}

	if (!faulted) {
		if (retries > 0 && now - last_fault_ms >= CHG_FAULT_OK_RESET_S * MSEC_PER_SEC) {
			printk("CHG FAULT: no fault for %d s, charger recovered\n",
			       CHG_FAULT_OK_RESET_S);
			retries = 0;
		}
		return false;
	}

	last_fault_ms = now;

	if (gave_up || now < next_retry_ms) {
		return false;
	}

	if (retries >= CHG_FAULT_MAX_RETRIES) {
		printk("CHG FAULT: reason 0x%02x, %d restarts failed, giving up until undocked\n",
		       error_reason, CHG_FAULT_MAX_RETRIES);
		gave_up = true;
		return true;
	}

	retries++;
	next_retry_ms = now + CHG_FAULT_RETRY_DELAY_S * MSEC_PER_SEC;

	int ret = charger_restart();

	printk("CHG FAULT: reason 0x%02x, restart %u/%d %s (%d)\n", error_reason, retries,
	       CHG_FAULT_MAX_RETRIES, ret == 0 ? "ok" : "FAILED", ret);
	return false;
}
