/* SPDX-License-Identifier: Apache-2.0 */
#ifndef CICADA_CHARGE_FAULT_H_
#define CICADA_CHARGE_FAULT_H_

#include <stdbool.h>
#include <stdint.h>

/*
 * Called from the PMIC driver's work item (system workqueue) when the
 * nPM13xx raises NPM13XX_EVENT_CHG_ERROR. Must not block: it should only
 * wake the charging thread, which runs pmic_fault_recovery_step().
 */
typedef void (*pmic_fault_cb_t)(void);

int pmic_fault_detect_init(pmic_fault_cb_t on_charger_error);

/*
 * Charger fault recovery. The nPM13xx charger stops on any fault and stays
 * stopped until the error is cleared and charging is re-enabled, so without
 * this one fault leaves the battery uncharged for good.
 *
 * Charging thread only (it is the only caller of the charger driver). Call
 * after every battery read with the docked state and the charger's error
 * reason register (0 = no fault). While docked and faulted it clears the
 * fault and re-enables charging, spaced CHG_FAULT_RETRY_DELAY_S apart.
 * Returns true once, when CHG_FAULT_MAX_RETRIES restarts in a row have
 * failed: the caller then reports the fault (ERR_PMIC, which makes the case
 * cut power). Retries are not reported to the case. The count resets when
 * undocked or after CHG_FAULT_OK_RESET_S without a fault.
 */
bool pmic_fault_recovery_step(bool docked, uint8_t error_reason);

#endif /* CICADA_CHARGE_FAULT_H_ */
