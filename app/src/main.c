// #include <stdio.h>
#include <zephyr/kernel.h>
// zephyr/device.h is included eventually through kernel.h
#include <zephyr/drivers/gpio.h>
#include <zephyr/task_wdt/task_wdt.h>
#include "ble/ble.h"
#include "ble/storage.h"
#include "afe/ad5940.h"
#include "pmic/pmic_rails.h"

// This is accessing the DeviceTree node through its label (can see the entire devicetree in generated zephyr.dts file in the build directory)
#define LED2 DT_ALIAS(led0)

// 'gpios' refers to the property name within the led0 node, which is itself inside the leds parent node in the devicetree
// you can see this^^ in code if you search for the 'zephyr/boards/nordic/nrf54l15dk/nrf54l15dk_common.dtsi' file
static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(LED2, gpios);


int main(void)
{
    printk("booting  \n");

    printk("perform i2c scan \n");
    i2c_scan();

    printk("\n\npmic init\n");
    pmic_rails_init();

    //intialize flash
    printk("\n\nflash init \n");
    int ret = storage_init();
    if (ret < 0){
        printk("Flash init failed: %d \n", ret);
    }
    storage_read();

    const struct device *hw_wdt = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(wdt0));

    printk("configure afe watchdog \n");
    ret = task_wdt_init(hw_wdt);
    if (ret != 0) {
        printk("task_wdt_init failed: %d \n", ret);
    }

    printk("configure afe \n");
    ret = AD5940_MCUResourceInit(0);
    if (ret != 0) {
        printk("AFE init failed: %d\n", (int)ret);
        return 0;
    }

    AD5940_Main();
    printk("AFE recording done \n");

    //intialize ble
    ret = ble_init();
    if (ret < 0){
        printk("BLE init failed: %d \n", ret);
    }

    //transfer data and then clear flash
    while (1) {
        uint8_t cmd;
        ble_wait_for_command(&cmd, K_FOREVER);
        printk("waiting for command \n");

        if (cmd == 0x01) {
            storage_read();
            ret = send_storage_data();
            printk(ret == 0 ? "sent data\n" : "send failed: %d\n", ret);
        } else if (cmd == 0x02) {
            printk("clear \n");
            storage_clear();
            storage_read();
            printk("cleared flash \n");
        }
    }
    return 0;
}