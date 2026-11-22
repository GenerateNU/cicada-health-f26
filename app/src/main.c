// #include <stdio.h>
#include <zephyr/kernel.h>
// zephyr/device.h is included eventually through kernel.h
#include <zephyr/drivers/gpio.h>
#include "afe/ad5940.h"


int main(void)
{
    printk("booting\n");

    printk("configure afe \n");
    uint32_t ret = AD5940_MCUResourceInit(0);
    if (ret != 0) {
        printk("AFE init failed: %d\n", (int)ret);
        return 0;
    }

    printk("Hello AD5940-Build Time:%s\n", __TIME__);
    AD5940_Main();

    return 0;
}
