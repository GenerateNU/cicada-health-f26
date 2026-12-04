/* SPDX-License-Identifier: Apache-2.0 */
#ifndef CICADA_DOCK_DETECT_H_
#define CICADA_DOCK_DETECT_H_
#include <stdbool.h>

typedef void (*pmic_dock_cb_t)(bool docked);

int pmic_dock_detect_init(pmic_dock_cb_t cb);
bool pmic_is_docked(void);

#endif /* CICADA_DOCK_DETECT_H_ */
