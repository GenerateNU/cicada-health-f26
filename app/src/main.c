/* SPDX-License-Identifier: Apache-2.0 */
#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include "pmic/pmic_rails.h"

/*
 * Placeholder for the real AD5941 bring-up. This project has no AFE driver
 * yet; replace the body with the actual init once it exists. It must only be
 * reached after pmic_rails_init() succeeded.
 */
static int afe_startup(void)
{
	printk("AD5941 init: placeholder (no AFE driver in this project yet) \n");
	return 0;
}

static void i2c_scan(void)
{
	const struct device *i2c_dev = DEVICE_DT_GET(DT_NODELABEL(i2c0));
	uint8_t dummy;
	int found = 0;

	if (!device_is_ready(i2c_dev)) {
		printk("I2C bus not ready\n");
		return;
	}

	printk("Scanning I2C bus...\n");
	for (uint8_t addr = 0x08; addr <= 0x77; addr++) {
		if (i2c_read(i2c_dev, &dummy, 1, addr) == 0) {
			printk("  Found device at 0x%02X\n", addr);
			found++;
		}
	}
	printk("Scan done, %d device(s) found\n", found);
}

int main(void)
{
	int ret;

    printk("A: before scan\n");
    i2c_scan();
    printk("B: before pmic init\n");
    pmic_rails_init();
    printk("C: after pmic init\n");

	/*ret = pmic_rails_init();
	if (ret < 0) {
		printk("PMIC rail setup failed (%d): skipping AD5941 init, BUCK1 stays powered \n",
			ret);
		return 0;
	}

	ret = afe_startup();
	if (ret < 0) {
		printk("AD5941 init failed (%d); LDO1 left on \n", ret);
	}

    	while (1) {
		pmic_rails_print_status();
		k_msleep(5000);
	}*/

	return 0;
}