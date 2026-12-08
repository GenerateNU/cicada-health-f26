#include "error.h"
#include <zephyr/kernel.h>

void charger_fault_error(void)
{
    printk("***ERROR: CHARGER FAULT (restarts failed)*** \n");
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
