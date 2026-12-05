/* SPDX-License-Identifier: Apache-2.0 */
#ifndef CICADA_PMIC_RAILS_H_
#define CICADA_PMIC_RAILS_H_

/**
 * @brief Verify BUCK1 (MCU rail) and bring up LDO1 (AD5941 AFE rail).
 *
 * BUCK1 is programmed to its target voltage by the nPM1304 regulator driver
 * during kernel init (regulator-init-microvolt in the devicetree). This
 * function confirms that, then enables LDO1 with regulator_enable() and waits
 * CONFIG_CICADA_LDO1_SETTLE_MS for it to settle.
 *
 * On any failure it logs the cause and returns a negative errno. It never
 * disables BUCK1 (it is regulator-always-on and powers the MCU).
 *
 * @retval 0 Both rails are configured and LDO1 is enabled and settled.
 * @retval -errno Rail setup failed; the caller must NOT initialize the AD5941.
 */
int pmic_rails_init(void);

/**
 * @brief Make sure LDO1 (AD5941 rail) is on; enable it and let it settle if not.
 *
 * Called by the AFE thread at the start of every PREP, before any AD5941
 * call, so a failed enable at boot (or an earlier PREP) gets a retry.
 * "On" is the regulator driver's enable count (regulator_is_enabled()); the
 * PMIC register is not read back.
 *
 * @retval 0 LDO1 is (now) enabled.
 * @retval -errno LDO1 could not be enabled; do not touch the AD5941.
 */
int pmic_ldo1_ensure_on(void);

#ifdef CONFIG_CICADA_PMIC_DEBUG
/* Bring-up tools only (CONFIG_CICADA_PMIC_DEBUG=y). */
void pmic_rails_print_status(void);

/** @brief Probe i2c0 addresses 0x08-0x77 and print any that ACK. */
void i2c_scan(void);
#endif

#endif /* CICADA_PMIC_RAILS_H_ */
