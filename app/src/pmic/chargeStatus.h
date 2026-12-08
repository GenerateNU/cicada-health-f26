/* SPDX-License-Identifier: Apache-2.0 */
#ifndef CICADA_CHARGE_STATUS_H_
#define CICADA_CHARGE_STATUS_H_

#include <stdint.h>

enum pmic_charge_state {
    PMIC_CHG_IDLE,
    PMIC_LESS,
    PMIC_COMPLETE,
    PMIC_CHG_CC, //check if charging
    PMIC_CHG_CV,
};

enum pmic_batt_level {
    PMIC_BATT_0 = 0,
    PMIC_BATT_25 = 25,
    PMIC_BATT_50 = 50,
    PMIC_BATT_75 = 75,
    PMIC_BATT_100 = 100,
};

struct pmic_battery_status {
    float voltage;
    float current;
    float soc;
    enum pmic_charge_state charge_state;
    uint8_t error_reason;   /* charger ERRREASON register, 0 = no fault */
};

int pmic_battery_init(void);
int pmic_battery_update(struct pmic_battery_status *out);
const char *pmic_charge_state_str(enum pmic_charge_state s);
enum pmic_batt_level pmic_batt_level_get(const struct pmic_battery_status *s);

#endif /* CICADA_CHARGE_STATUS_H_ */
