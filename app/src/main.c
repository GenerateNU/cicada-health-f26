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
    printk("--------- BOOTING CICADA ---------\n");

    printk("creating state thread \n");
    k_tid_t state_tid = k_thread_create(
        &state_thread_data, state_stack,
        K_THREAD_STACK_SIZEOF(state_stack),
        state_thread, NULL, NULL, NULL,
        STATE_PRIORITY, 0, K_NO_WAIT);
    k_thread_name_set(state_tid, "state");

    printk("creating afe thread \n");
    k_tid_t afe_tid = k_thread_create(
        &afe_thread_data, afe_stack,
        K_THREAD_STACK_SIZEOF(afe_stack),
        afe_thread, NULL, NULL, NULL,
        AFE_PRIORITY, 0, K_NO_WAIT);
    k_thread_name_set(afe_tid, "afe");

    printk("creating data transfer thread \n");
    k_tid_t data_tid = k_thread_create(
        &data_thread_data, data_stack,
        K_THREAD_STACK_SIZEOF(data_stack),
        data_thread, NULL, NULL, NULL,
        DATA_PRIORITY, 0, K_NO_WAIT);
    k_thread_name_set(data_tid, "data");

    return 0;
}
