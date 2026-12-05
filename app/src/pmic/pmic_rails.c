/* SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/kernel.h>

#include "pmic_rails.h"

#define BUCK1_NODE DT_NODELABEL(npm1304_buck1)
#define LDO1_NODE  DT_NODELABEL(npm1304_ldo1)

BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(BUCK1_NODE), "npm1304_buck1 missing/disabled in devicetree");
BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(LDO1_NODE), "npm1304_ldo1 missing/disabled in devicetree");
/* BUCK1 powers the MCU: it must never be switched off by software. */
BUILD_ASSERT(DT_PROP(BUCK1_NODE, regulator_always_on), "BUCK1 must be regulator-always-on");

/* The single source of truth for the target voltages is the devicetree. */
#define BUCK1_TARGET_UV DT_PROP(BUCK1_NODE, regulator_init_microvolt)
#define LDO1_TARGET_UV  DT_PROP(LDO1_NODE, regulator_init_microvolt)

/* Time LDO1 gets to settle after regulator_enable(), before the AD5941. */
#define LDO1_SETTLE_MS  10

/*
 * Check that a rail's driver initialized and that its programmed output
 * voltage reads back as expected. regulator_get_voltage() reports the
 * nPM1304 voltage-select register (via I2C), not a measured output voltage:
 * it proves the I2C link and the register value, nothing more.
 */
static int check_rail(const struct device *dev, const char *name, int32_t expected_uv)
{
	int32_t uv;
	int ret;

	if (!device_is_ready(dev)) {
		printk("%s: regulator device not ready (driver init failed: PMIC not "
			"answering on I2C, or a register write was rejected) \n",
			name);
		return -ENODEV;
	}

	ret = regulator_get_voltage(dev, &uv);
	if (ret < 0) {
		printk("%s: reading programmed voltage failed (%d) \n", name, ret);
		return ret;
	}

	if (uv != expected_uv) {
		printk("%s: programmed voltage is %d uV, expected %d uV \n", name, uv, expected_uv);
		return -EIO;
	}

	printk("%s: programmed voltage %d uV (register readback) \n", name, uv);
	return 0;
}

#ifdef CONFIG_CICADA_PMIC_DEBUG
void pmic_rails_print_status(void)
{
	const struct device *const buck1 = DEVICE_DT_GET(BUCK1_NODE);
	const struct device *const ldo1 = DEVICE_DT_GET(LDO1_NODE);

	printk("--- PMIC status ---\n");
	check_rail(buck1, "BUCK1", BUCK1_TARGET_UV);
	check_rail(ldo1, "LDO1", LDO1_TARGET_UV);
	printk("LDO1: %s\n", regulator_is_enabled(ldo1) ? "enabled" : "DISABLED");
}
#endif /* CONFIG_CICADA_PMIC_DEBUG */

int pmic_rails_init(void)
{
	const struct device *const buck1 = DEVICE_DT_GET(BUCK1_NODE);
	const struct device *const ldo1 = DEVICE_DT_GET(LDO1_NODE);
	int ret;

	/*
	 * 1. BUCK1 (MCU). It has been running since power-up from its VSET1
	 *    resistor; the driver moved it to the target in place during init.
	 *    On failure BUCK1 simply keeps whatever voltage it has: nothing
	 *    below ever disables it.
	 */
	ret = check_rail(buck1, "BUCK1", BUCK1_TARGET_UV);
	if (ret < 0) {
		return ret;
	}

	/* 2. LDO1 (AFE): voltage and LDO mode were programmed in driver init. */
	ret = check_rail(ldo1, "LDO1", LDO1_TARGET_UV);
	if (ret < 0) {
		return ret;
	}

	/*
	 * 3. Enable LDO1, only now that BUCK1 is confirmed. The nPM13xx driver
	 *    follows the enable with a 2 ms wait and an I2C read (nPM13xx
	 *    anomaly 38 workaround).
	 */
	ret = regulator_enable(ldo1);
	if (ret < 0) {
		printk("LDO1: regulator_enable() failed (%d) \n", ret);
		return ret;
	}

	/* 4. Let the rail settle before anyone touches the AD5941. */
	k_msleep(LDO1_SETTLE_MS);
	printk("LDO1: enabled, waited %d ms to settle (output voltage unmeasured) \n",
	       LDO1_SETTLE_MS);

	/* LDO1 is intentionally never disabled afterwards, even while the
	 * AD5941 hibernates.
	 */
	return 0;
}

int pmic_ldo1_ensure_on(void)
{
	const struct device *const ldo1 = DEVICE_DT_GET(LDO1_NODE);
	int ret;

	if (!device_is_ready(ldo1)) {
		printk("LDO1: regulator device not ready \n");
		return -ENODEV;
	}

	if (regulator_is_enabled(ldo1)) {
		return 0;
	}

	printk("LDO1: off, enabling \n");
	ret = regulator_enable(ldo1);
	if (ret < 0) {
		printk("LDO1: regulator_enable() failed (%d) \n", ret);
		return ret;
	}

	k_msleep(LDO1_SETTLE_MS);
	printk("LDO1: enabled, waited %d ms to settle \n", LDO1_SETTLE_MS);
	return 0;
}

#ifdef CONFIG_CICADA_PMIC_DEBUG
void i2c_scan(void)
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
#endif /* CONFIG_CICADA_PMIC_DEBUG */
