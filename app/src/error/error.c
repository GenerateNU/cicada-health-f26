#include "error.h"
#include <zephyr/kernel.h>

void overcharging_error(void)
{
    printk("***ERROR: OVERCHARGING*** \n");
}

void afe_error(void)
{
    printk("***ERROR: AFE FAILED INTIALIZATION*** \n");
}

void pairing_error(void)
{
    printk("***ERROR: FAILED BLE CONNECTION*** \n");
}

void flash_error(void)
{
    printk("***ERROR: FLASH WRITE FAILED*** \n");
}

void undocked_error(void)
{
    printk("***ERROR: REMOVED FROM CASE DURING UPLOAD (data kept)*** \n");
}
