/**  
 *
 * nRF52832Port.c
 * nRF52832 board port file.
 * 
**/
#include "ad5940.h"
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/spi.h>

/* Definition for AD5940 Pins */
static const struct device *spi_dev = DEVICE_DT_GET(DT_NODELABEL(spi1));
static const struct gpio_dt_spec cs  = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), ad5940_cs_gpios);
static const struct gpio_dt_spec rst = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), ad5940_rst_gpios);
static const struct gpio_dt_spec irq = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), ad5940_int_gpios);

static const struct spi_config spi_cfg = {
    .frequency = 4000000,   /* 4 MHz for bring-up; max 12.5 MHz for the AD5940 */
    .operation = SPI_OP_MODE_MASTER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB,
};

volatile static uint8_t ucInterrupted = 0;
static struct gpio_callback gp0_cb;
static K_SEM_DEFINE(afe_int_sem, 0, 1);
extern struct k_sem afe_irq_sem;   /* defined in afe.c */

/**
	@brief Using SPI to transmit N bytes and return the received bytes. This function targets to 
                     provide a more efficent way to transmit/receive data.
	@param pSendBuffer :{0 - 0xFFFFFFFF}
      - Pointer to the data to be sent.
	@param pRecvBuff :{0 - 0xFFFFFFFF}
      - Pointer to the buffer used to store received data.
	@param length :{0 - 0xFFFFFFFF}
      - Data length in SendBuffer.
	@return None.
**/
void AD5940_ReadWriteNBytes(unsigned char *pSendBuffer,unsigned char *pRecvBuff,unsigned long length)
{
    const struct spi_buf tx_buf = { .buf = pSendBuffer, .len = length };
    const struct spi_buf rx_buf = { .buf = pRecvBuff,   .len = length };
    const struct spi_buf_set tx = { .buffers = &tx_buf, .count = 1 };
    const struct spi_buf_set rx = { .buffers = &rx_buf, .count = 1 };

    if (!device_is_ready(spi_dev)) {
        printk("SPI1 not ready\n");
        return;
    }

    int rc = spi_transceive(spi_dev, &spi_cfg, &tx, &rx);
    if (rc) {
        printk("spi error: %d \n", rc);
    }
}

void AD5940_CsClr(void)
{
    gpio_pin_set_dt(&cs, 1);
}

void AD5940_CsSet(void)
{
  gpio_pin_set_dt(&cs, 0);
}

/* ad5940-rst-gpios is GPIO_ACTIVE_LOW: logical 1 -> RST physically LOW (in reset). */
void AD5940_RstClr(void)
{
    gpio_pin_set_dt(&rst, 1);
}

/* Logical 0 -> RST physically HIGH (running). */
void AD5940_RstSet(void)
{
    gpio_pin_set_dt(&rst, 0);
}

void AD5940_Delay10us(uint32_t time)
{
  k_busy_wait(time * 10);
}

uint32_t AD5940_GetMCUIntFlag(void)
{
	return ucInterrupted;
}

uint32_t AD5940_ClrMCUIntFlag(void)
{
	ucInterrupted = 0;
	return 1;
}

void AD5940_MCUIntDisable(void)
{
    gpio_pin_interrupt_configure_dt(&irq, GPIO_INT_DISABLE);
}

/* Callbacks only post events; never call sm_* (see sm_mutex in states.c). */
/* MCU related external line interrupt service routine */
static void gp0_isr(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
    ucInterrupted = 1;
    k_sem_give(&afe_int_sem);
    k_sem_give(&afe_irq_sem);   /* wakes afe_thread (afe.c) */
}

/* Block until the AFE raises GP0 or the timeout expires. Returns 0 on interrupt, -EAGAIN on timeout. */
int AD5940_WaitMCUInt(int32_t timeout_ms)
{
    return k_sem_take(&afe_int_sem, K_MSEC(timeout_ms));
}

void AD5940_ResetMCUInt(void)
{
    ucInterrupted = 0;
    k_sem_reset(&afe_int_sem);
}

/* TEMP bring-up probe: raw ADIID (0x0400) read, bypassing the AD5940 library.
 * Expect 0x4144. 0xFFFF = MISO stuck high / chip not responding;
 * 0x0000 = MISO stuck low / chip unpowered. */
void AD5940_DebugProbe(void)
{
    printk("PROBE: SPI ready: %d\n", device_is_ready(spi_dev));
    printk("PROBE: CS raw: %d, RST raw: %d (both should be 1)\n",
           gpio_pin_get_raw(cs.port, cs.pin), gpio_pin_get_raw(rst.port, rst.pin));

    /* Hardware reset so the chip is awake */
    AD5940_RstClr();
    k_busy_wait(100);
    printk("PROBE: RST raw in reset: %d (should be 0)\n", gpio_pin_get_raw(rst.port, rst.pin));
    AD5940_RstSet();
    k_msleep(10);

    for (int attempt = 0; attempt < 2; attempt++) {   /* 1st access after reset may only wake the chip */
        uint8_t tx_addr[3] = {0x20, 0x04, 0x00};        /* SPICMD_SETADDR, 0x0400 */
        uint8_t rx_addr[3] = {0};
        uint8_t tx_rd[4]   = {0x6D, 0x00, 0x00, 0x00};  /* SPICMD_READREG, dummy, 2 data bytes */
        uint8_t rx_rd[4]   = {0};

        AD5940_CsClr();
        printk("PROBE: CS raw while selected: %d (should be 0)\n", gpio_pin_get_raw(cs.port, cs.pin));
        AD5940_ReadWriteNBytes(tx_addr, rx_addr, sizeof(tx_addr));
        AD5940_CsSet();

        AD5940_CsClr();
        AD5940_ReadWriteNBytes(tx_rd, rx_rd, sizeof(tx_rd));
        AD5940_CsSet();

        printk("PROBE[%d]: setaddr rx %02x %02x %02x | read rx %02x %02x %02x %02x -> ADIID 0x%02x%02x\n",
               attempt, rx_addr[0], rx_addr[1], rx_addr[2],
               rx_rd[0], rx_rd[1], rx_rd[2], rx_rd[3], rx_rd[2], rx_rd[3]);
    }
}

uint32_t AD5940_MCUResourceInit(void *pCfg)
{
    int err = 0;

    if (!device_is_ready(spi_dev) || !gpio_is_ready_dt(&cs) ||
        !gpio_is_ready_dt(&rst) || !gpio_is_ready_dt(&irq)) {
            err = 1;
        }

    if (!err) {
        err = gpio_pin_configure_dt(&cs, GPIO_OUTPUT_INACTIVE);
    }
    if (!err) {
        err = gpio_pin_configure_dt(&rst, GPIO_OUTPUT_INACTIVE);
    }

    if (!err) {
        err = gpio_pin_configure_dt(&irq, GPIO_INPUT);
    }
    if (!err) {
        err = gpio_pin_interrupt_configure_dt(&irq, GPIO_INT_EDGE_TO_ACTIVE);
    }

    if (!err) {
        gpio_init_callback(&gp0_cb, gp0_isr, BIT(irq.pin));
        err = gpio_add_callback(irq.port, &gp0_cb);
    }

    return err;
}
