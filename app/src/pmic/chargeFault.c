/* SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/mfd/npm13xx.h>
#include <zephyr/kernel.h>

#include "chargeFault.h"

/**
 * CHARGER FAULT DETECTION
 *
 * Only NPM13XX_EVENT_CHG_ERROR is used: it is the only fault event the
 * Zephyr nPM13xx MFD driver exposes. The driver has no battery-thermal
 * (NTC hot/cold, die temperature) event, so overheating is NOT detected here.
 **/

#define PMIC_NODE DT_NODELABEL(npm1304)

static const struct device *const pmic = DEVICE_DT_GET(PMIC_NODE);

static struct gpio_callback fault_cb;
static pmic_fault_cb_t charger_error_cb;

static void fault_event_handler(const struct device *dev, struct gpio_callback *cb,
				uint32_t events)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(cb);

	if ((events & BIT(NPM13XX_EVENT_CHG_ERROR)) && charger_error_cb != NULL) {
		charger_error_cb();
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
