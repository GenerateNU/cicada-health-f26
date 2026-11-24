/* SPDX-License-Identifier: Apache-2.0 */
#include <zephyr/kernel.h>

#include "pmic_rails.h"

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

int main(void)
{
	int ret;

	ret = pmic_rails_init();
	if (ret < 0) {
		printk("PMIC rail setup failed (%d): skipping AD5941 init, BUCK1 stays powered \n",
			ret);
		return 0;
	}

	ret = afe_startup();
	if (ret < 0) {
		printk("AD5941 init failed (%d); LDO1 left on \n", ret);
	}

	return 0;
}