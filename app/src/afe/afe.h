#ifndef AFE_H
#define AFE_H

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/kernel.h>

/*
 * AFE (AD5941) thread. It is the only thread that calls AD5940_* or AppAMP*:
 * the ADI library keeps global state and is not thread-safe. It never changes
 * the state machine; it only posts events to event_queue.
 */
enum afe_mode {
    AFE_MODE_OFF = 0,   /* measurement shut down, AD5941 hibernating */
    AFE_MODE_PREP,      /* init + measure, wait for contact -> EVT_AFE_READY */
    AFE_MODE_COLLECT,   /* keep measuring, store samples, wait for removal */
};

/* Safe from any thread (state entry functions); never blocks. */
void afe_set_mode(enum afe_mode mode);

/* Thread entry, created by main(). */
void afe_thread(void *p1, void *p2, void *p3);

/* Contact / removal detection from one sensor sample. Kept separate so a
 * real photodiode can replace them later. Take the raw AFE reading in uA
 * (float, before it is converted to the stored uA * AFE_CURRENT_SCALE).
 * Contact: the reading is SENSOR_CONTACT_DELTA_UA or more above or below
 * baseline_ua (the first PREP sample). */
bool afe_sample_in_contact(float microamps, float baseline_ua);
bool afe_sample_removed(float microamps);

/* ---------------- AFE module internal (afe/ files only) ---------------- */
#include "ad5940.h"

/* Time between sensor samples (wake-up timer period), in seconds. */
#define AFE_SAMPLE_PERIOD_S   2.0f

/* The wake-up timer count register is 20 bits wide. */
#define AFE_WUPT_MAX_COUNT    1048575UL

/* Given by the GP0 ISR in nRF52832Port.c. */
extern struct k_sem afe_irq_sem;

/* AD5940Main.c. Hardware-resets and configures the AD5941 (~1 s: measures
 * LFOSC). Returns AD5940ERR_OK, or an error if the chip does not answer. */
AD5940Err AD5940PlatformCfg(void);

/* AD5940Main.c. Fills AppAMPCfg. Returns AD5940ERR_PARA if the wake-up
 * period does not fit the 20-bit wake-up timer. */
AD5940Err AD5940AMPStructInit(void);

#endif /* AFE_H */
