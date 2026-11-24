/* SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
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

void pmic_rails_print_status(void)
{
	const struct device *const buck1 = DEVICE_DT_GET(BUCK1_NODE);
	const struct device *const ldo1 = DEVICE_DT_GET(LDO1_NODE);

	printk("--- PMIC status ---\n");
	check_rail(buck1, "BUCK1", BUCK1_TARGET_UV);
	check_rail(ldo1, "LDO1", LDO1_TARGET_UV);
	printk("LDO1: %s\n", regulator_is_enabled(ldo1) ? "enabled" : "DISABLED");
}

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
	k_msleep(10);
	printk("LDO1: enabled, waited 10 ms to settle (output voltage unmeasured) \n");

	/* LDO1 is intentionally never disabled afterwards, even while the
	 * AD5941 hibernates.
	 */
	return 0;
}