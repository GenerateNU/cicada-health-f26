// #include <stdio.h>
#include <zephyr/kernel.h>
// zephyr/device.h is included eventually through kernel.h
#include <zephyr/drivers/gpio.h>
#include "led_strip.h"

// This is accessing the DeviceTree node through its label (can see the entire devicetree in generated zephyr.dts file in the build directory)
#define LED2 DT_ALIAS(led0)

// 'gpios' refers to the property name within the led0 node, which is itself inside the leds parent node in the devicetree
// you can see this^^ in code if you search for the 'zephyr/boards/nordic/nrf54l15dk/nrf54l15dk_common.dtsi' file
static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(LED2, gpios);

int main(void)
{
    printk("booting \n");
    AD5940_MCUResourceInit(0);
    printk("Hello AD5940-Build Time:%s\n",__TIME__);
    AD5940_Main();

    printk("finished afe program \n");

    return 0;
}
