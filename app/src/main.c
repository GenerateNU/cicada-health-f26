/* SPDX-License-Identifier: Apache-2.0 */
#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include "pmic/pmic_rails.h"
#include "pmic/chargeStatus.h"

#define BATTERY_POLL_MS 2000

int main(void)
{
	struct pmic_battery_status batt;

	printk("A: before scan\n");
	i2c_scan();
	pmic_rails_init();

	pmic_battery_init();

	while (1) {
		k_msleep(BATTERY_POLL_MS);  //every 2 seconds
		pmic_battery_update(&batt); /* prints V, SoC, charge state */
		printk("BATTERY: level flag %d%%\n", pmic_batt_level_get(&batt));
	}

	return 0;
}