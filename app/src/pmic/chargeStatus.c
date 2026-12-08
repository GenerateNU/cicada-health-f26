/* SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/npm13xx_charger.h>
#include <zephyr/kernel.h>

#include "chargeStatus.h"

/** 
 * BATTERY/CHARGE STATUS
 **/

#define CHARGER_NODE DT_NODELABEL(npm1304_charger)
BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(CHARGER_NODE), "npm1304_charger missing/disabled in devicetree");

#define CHG_STATUS_COMPLETE		 	BIT(1)
#define CHG_STATUS_LESS			 	BIT(2)
#define CHG_STATUS_CC				BIT(3)
#define CHG_STATUS_CV				BIT(4)

#define BATT_LEVEL_HYST_PCT 2.0f
#define BATT_V_FILTER_ALPHA 0.2f

/*
 * Battery internal resistance, used to estimate the resting voltage from the
 * loaded voltage (v_rest = v + i * R).
 * PLACEHOLDER: measure on your cell (delta V / delta I between two loads).
 */
#define BATT_R_INTERNAL_OHM 0.15f

/*
 * Resting battery voltage -> state of charge, highest voltage first.
 * Generic Li-ion/Li-poly curve with 100% at your 4.15 V charge cutoff.
 * PLACEHOLDER: replace with points measured on your actual cell.
 */
struct soc_point {
	float volt;
	float soc;
};

/*
 * PLACEHOLDER: determine if these are the right values for what the percentage of charge is for the battery
 */
static const struct soc_point soc_table[] = {
	{4.15f, 100.0f},
	{4.08f, 90.0f},
	{4.00f, 80.0f},
	{3.93f, 70.0f},
	{3.87f, 60.0f},
	{3.82f, 50.0f},
	{3.79f, 40.0f},
	{3.77f, 30.0f},
	{3.74f, 20.0f},
	{3.68f, 10.0f},
	{3.45f, 5.0f},
	{3.00f, 0.0f},
};

static const struct device *const charger = DEVICE_DT_GET(CHARGER_NODE);

static float v_filtered = -1.0f;
static int batt_level = -1;

/**
 * Read one sample from the nPM1304 charger - battery voltage (V), average
 * current (A)
 */
static int read_charger(float *v, float *i, int32_t *status, uint8_t *error_reason)
{
	struct sensor_value val;
	int ret;

	ret = sensor_sample_fetch(charger);
	if (ret < 0) {
		return ret;
	}

	ret = sensor_channel_get(charger, SENSOR_CHAN_GAUGE_VOLTAGE, &val);
	if (ret < 0) {
		return ret;
	}
	*v = sensor_value_to_float(&val);

	ret = sensor_channel_get(charger, SENSOR_CHAN_GAUGE_AVG_CURRENT, &val);
	if (ret < 0) {
		return ret;
	}
	*i = -sensor_value_to_float(&val);

	ret = sensor_channel_get(charger, SENSOR_CHAN_NPM13XX_CHARGER_STATUS, &val);
	if (ret < 0) {
		return ret;
	}
	*status = val.val1;

	/* Error reason register, read by sample_fetch() above. */
	ret = sensor_channel_get(charger, SENSOR_CHAN_NPM13XX_CHARGER_ERROR, &val);
	if (ret < 0) {
		return ret;
	}
	*error_reason = (uint8_t)val.val1;

	/* DEBUG: raw charger status / error / VBUS status, to see why charging
	 * stops (VBUS gone vs charger paused) when no dock event arrives. */
	{
		struct sensor_value vbus = {0};

		sensor_channel_get(charger, SENSOR_CHAN_NPM13XX_CHARGER_VBUS_STATUS, &vbus);
		printk("CHG DBG: status=0x%02x err=0x%02x vbus_stat=0x%02x\n",
		       (unsigned)*status, (unsigned)*error_reason, (unsigned)vbus.val1);
	}

	return 0;
}

/**
 * Turn the raw charger status bits into one pmic_charge_state.
 */
static enum pmic_charge_state decode_status(int32_t status)
{
	if (status & CHG_STATUS_COMPLETE) {
		return PMIC_COMPLETE;
	}
	if (status & CHG_STATUS_LESS) {
		return PMIC_LESS;
	}
	if (status & CHG_STATUS_CC) {
		return PMIC_CHG_CC;
	}
	if (status & CHG_STATUS_CV) {
		return PMIC_CHG_CV;
	}
	return PMIC_CHG_IDLE;
}

/**
 * Convert a resting battery voltage into a state of charge (0-100 %).
 */
static float soc_from_voltage(float v)
{
	const size_t n = ARRAY_SIZE(soc_table);

	if (v >= soc_table[0].volt) {
		return soc_table[0].soc;
	}
	if (v <= soc_table[n - 1].volt) {
		return soc_table[n - 1].soc;
	}

	for (size_t k = 1; k < n; k++) {
		if (v >= soc_table[k].volt) {
			const struct soc_point *hi = &soc_table[k - 1];
			const struct soc_point *lo = &soc_table[k];
			float frac = (v - lo->volt) / (hi->volt - lo->volt);

			return lo->soc + frac * (hi->soc - lo->soc);
		}
	}
	return 0.0f;
}

/**
 * Estimate the battery's resting voltage from a loaded reading.
 */
static float rest_voltage(float v, float i)
{
	float v_rest = v + i * BATT_R_INTERNAL_OHM;

	if (v_filtered < 0.0f) {
		v_filtered = v_rest;
	} else {
		v_filtered += BATT_V_FILTER_ALPHA * (v_rest - v_filtered);
	}
	return v_filtered;
}

/**
 * Round the SoC to a 0 / 25 / 50 / 75 / 100 battery level flag.
 */
enum pmic_batt_level pmic_batt_level_get(const struct pmic_battery_status *s)
{
	const float soc = s->soc;

	if (s->charge_state == PMIC_COMPLETE) {
		batt_level = 100;
	} else if (batt_level < 0) {
		/* First reading: plain round-down, no hysteresis yet. */
		batt_level = (soc >= 100.0f) ? 100 : ((int)soc / 25) * 25;
		if (batt_level < 0) {
			batt_level = 0;
		}
	} else {
		/* Step up only once SoC is clearly past the next step (100 needs 100%). */
		while (batt_level < 100) {
			float up = (float)batt_level + 25.0f + BATT_LEVEL_HYST_PCT;

			if (up > 100.0f) {
				up = 100.0f;
			}
			if (soc < up) {
				break;
			}
			batt_level += 25;
		}

		/* Step down only once SoC is clearly below the current step. */
		while (batt_level > 0 && soc < (float)batt_level - BATT_LEVEL_HYST_PCT) {
			batt_level -= 25;
		}
	}

	return (enum pmic_batt_level)batt_level;
}

const char *pmic_charge_state_str(enum pmic_charge_state s)
{
	switch (s) {
	case PMIC_CHG_IDLE:
		return "not charging";
	case PMIC_LESS:
		return "trickle charging (battery low)";
	case PMIC_CHG_CC:
		return "charging (CC)";
	case PMIC_CHG_CV:
		return "charging (CV)";
	case PMIC_COMPLETE:
		return "charge complete";
	default:
		return "unknown";
	}
}

/**
 * Check the charger is ready and take a first battery reading.
 */
int pmic_battery_init(void)
{
	struct pmic_battery_status first;

	if (!device_is_ready(charger)) {
		printk("CHARGER: device not ready\n");
		return -ENODEV;
	}

	int ret = pmic_battery_update(&first);

	if (ret < 0) {
		printk("CHARGER: first reading failed (%d)\n", ret);
		return ret;
	}

	printk("BATTERY: started, %.3f V, ~%d%%\n", (double)first.voltage,
	       (int)first.soc);
	return 0;
}

/**
 * Take a new battery reading and fill in *out.
 *
 * Reads the charger, decodes the charge state, and computes SoC from the
 * filtered resting voltage. voltage and current in *out are the raw loaded
 * readings, not the compensated values.
 *
 * Call this periodically; pass the result to pmic_batt_level_get() to get
 * the 25 % level flag. Returns 0, or the negative errno from the charger
 * read (in which case *out is not valid).
 */
int pmic_battery_update(struct pmic_battery_status *out)
{
	int32_t status;
	int ret;

	ret = read_charger(&out->voltage, &out->current, &status, &out->error_reason);
	if (ret < 0) {
		return ret;
	}

	out->charge_state = decode_status(status);
	out->soc = soc_from_voltage(rest_voltage(out->voltage, out->current));

	printk("BATTERY: %.3f V, ~%d%%, %s\n", (double)out->voltage,
       (int)out->soc, pmic_charge_state_str(out->charge_state));
	printk("BATTERY: level flag %d%%\n", pmic_batt_level_get(out));

	return 0;
}
