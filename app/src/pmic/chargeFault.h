/* SPDX-License-Identifier: Apache-2.0 */
#ifndef CICADA_CHARGE_FAULT_H_
#define CICADA_CHARGE_FAULT_H_

/*
 * Called from the PMIC driver's work item (system workqueue) when the
 * nPM13xx raises NPM13XX_EVENT_CHG_ERROR. Must not block.
 */
typedef void (*pmic_fault_cb_t)(void);

int pmic_fault_detect_init(pmic_fault_cb_t on_charger_error);

#endif /* CICADA_CHARGE_FAULT_H_ */
