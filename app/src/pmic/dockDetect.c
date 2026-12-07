/* SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/mfd/npm13xx.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/npm13xx_charger.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#include "dockDetect.h"

/** 
 * DOCK DETECTION
 **/

#define PMIC_NODE    DT_NODELABEL(npm1304)
#define CHARGER_NODE DT_NODELABEL(npm1304_charger)

BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(CHARGER_NODE), "npm1304_charger missing/disabled in devicetree");
BUILD_ASSERT(DT_NODE_HAS_PROP(PMIC_NODE, host_int_gpios),
	     "npm1304 needs host-int-gpios (nRF pin wired to nPM_INT1)");
BUILD_ASSERT(DT_NODE_HAS_PROP(PMIC_NODE, pmic_int_pin),
	     "npm1304 needs pmic-int-pin (nPM1304 GPIO that drives nPM_INT1)");

#define UNDOCK_DEBOUNCE_MS 500

/* Callbacks only post events; never call sm_* (see sm_mutex in states.c). */

static const struct device *const pmic = DEVICE_DT_GET(PMIC_NODE);
static const struct device *const charger = DEVICE_DT_GET(CHARGER_NODE);

static struct gpio_callback vbus_cb;
static struct k_work_delayable undock_work;
static pmic_dock_cb_t dock_cb;
static atomic_t docked;

/**
 * Ask the charger whether VBUS (dock/charger power) is present right now.
 *
 * Returns true if VBUS is present, false if it is absent or the read fails.
 */
static bool vbus_present(void)
{
	struct sensor_value val;

	if (sensor_attr_get(charger, SENSOR_CHAN_NPM13XX_CHARGER_VBUS_STATUS,
			    SENSOR_ATTR_NPM13XX_CHARGER_VBUS_PRESENT, &val) < 0) {
		return false;
	}
	return val.val1 != 0;
}

/**
 * Update the docked flag and notify the app if it changed.
 */
static void set_docked(bool now_docked)
{
	bool was_docked = atomic_set(&docked, now_docked ? 1 : 0) != 0;

	if (was_docked != now_docked && dock_cb != NULL) {
		dock_cb(now_docked);
	}
}

/**
 * Delayed work that confirms an undock after the debounce window.
 */
static void undock_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	/* DEBUG: show whether the check below sees a read error or a real VBUS drop. */
	struct sensor_value dbg_val = {0};
	int dbg_rc = sensor_attr_get(charger, SENSOR_CHAN_NPM13XX_CHARGER_VBUS_STATUS,
				     SENSOR_ATTR_NPM13XX_CHARGER_VBUS_PRESENT, &dbg_val);
	printk("DOCK DBG: undock check t=%lld rc=%d vbus=%d\n", k_uptime_get(), dbg_rc,
	       dbg_val.val1);

	/* Double-check: VBUS really stayed gone for the whole debounce window. */
	if (!vbus_present()) {
		printk("DOCK: removed from case\n");
		set_docked(false);
	}
}

/**
 * PMIC event callback for VBUS detected / removed.
 */
static void vbus_event_handler(const struct device *dev, struct gpio_callback *cb,
			       uint32_t events)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(cb);

	/* DEBUG: log every VBUS event with a timestamp to spot contact bounce. */
	printk("DOCK DBG: event t=%lld events=0x%08x%s%s\n", k_uptime_get(), events,
	       (events & BIT(NPM13XX_EVENT_VBUS_DETECTED)) ? " DETECTED" : "",
	       (events & BIT(NPM13XX_EVENT_VBUS_REMOVED)) ? " REMOVED" : "");

	if (events & BIT(NPM13XX_EVENT_VBUS_DETECTED)) {
		/* Contact came back (or it was just docked): cancel any pending undock. */
		k_work_cancel_delayable(&undock_work);
		printk("DOCK: placed in case\n");
		set_docked(true);
	}

	if (events & BIT(NPM13XX_EVENT_VBUS_REMOVED)) {
		k_work_reschedule(&undock_work, K_MSEC(UNDOCK_DEBOUNCE_MS));
	}
}

/**
 * Start dock detection.
 */
int pmic_dock_detect_init(pmic_dock_cb_t cb)
{
	bool start_docked;

	if (!device_is_ready(pmic)) {
		printk("DOCK: PMIC device not ready\n");
		return -ENODEV;
	}

	dock_cb = cb;
	k_work_init_delayable(&undock_work, undock_work_handler);

	gpio_init_callback(&vbus_cb, vbus_event_handler,
			   BIT(NPM13XX_EVENT_VBUS_DETECTED) | BIT(NPM13XX_EVENT_VBUS_REMOVED));
	mfd_npm13xx_add_callback(pmic, &vbus_cb);

	start_docked = vbus_present();
	atomic_set(&docked, start_docked ? 1 : 0);
	printk("DOCK: starting %s\n", start_docked ? "in case" : "out of case");

	if (dock_cb != NULL) {
		dock_cb(start_docked);
	}
	return 0;
}

/**
 * Return whether the device is currently docked (in the case).
 */
bool pmic_is_docked(void)
{
	return atomic_get(&docked) != 0;
}
