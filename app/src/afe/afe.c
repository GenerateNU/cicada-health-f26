/*
 * AFE thread: runs the AD5941 amperometric measurement for PREP and COLLECT.
 *
 * Rules:
 *  - This is the only thread that calls AD5940_* / AppAMP* (the ADI library
 *    keeps global state and is not thread-safe).
 *  - It never changes the state machine. It posts events to event_queue
 *    with K_NO_WAIT, and the state thread decides.
 *  - The sequencer owns the ADC while the measurement runs. The MCU only
 *    reads the FIFO.
 */
#include "afe.h"
#include "amperometric.h"
#include "states.h"
#include "storage.h"
#include "pmic_rails.h"

#include <limits.h>
#include <math.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/task_wdt/task_wdt.h>

/* ---------------- Contact / removal detection (sensor stands in for the
 * photodiode; replace these two functions to use a real one) ---------------- */

#define SENSOR_DIR_RISING   1   /* removed = |I| falls below SENSOR_REMOVED_UA */
#define SENSOR_DIR_FALLING  0   /* removed = |I| rises above SENSOR_REMOVED_UA */

/* Contact (PREP -> COLLECT): the reading moves SENSOR_CONTACT_DELTA_UA or
 * more away from the PREP baseline, up or down. The baseline is the first
 * PREP sample (sensor not yet in the mouth). Compared on the raw AFE reading
 * in uA (float), before ua_to_fixed() converts it to the stored
 * uA * AFE_CURRENT_SCALE. */
#define SENSOR_CONTACT_DELTA_UA   0.6f

/* Removal (in COLLECT) is compared against the magnitude |I|, so it works
 * whatever the sign of the sensor current (bias / electrode wiring). */
/* PLACEHOLDER: set from bench readings in and out of the mouth. */
#define SENSOR_CONTACT_DIRECTION  SENSOR_DIR_RISING
/* Removed threshold, uA. */
#define SENSOR_REMOVED_UA         0.0005f

/* Consecutive samples past a threshold before an event is posted. */
#define SENSOR_CONSECUTIVE_SAMPLES  2

/* TEMPORARY bring-up: 1 = skip the contact-threshold check in PREP. The AFE
 * still has to init and deliver a sample, then EVT_AFE_READY is posted on the
 * first sample whatever its value (PREP -> COLLECT). Set to 0 for real use. */
#ifndef BYPASS_AFE_CONTACT
#define BYPASS_AFE_CONTACT 0
#endif

K_SEM_DEFINE(afe_irq_sem, 0, 1);

bool afe_sample_in_contact(float microamps, float baseline_ua)
{
    return fabsf(microamps - baseline_ua) >= SENSOR_CONTACT_DELTA_UA;
}

bool afe_sample_removed(float microamps)
{
    float mag = fabsf(microamps);

#if SENSOR_CONTACT_DIRECTION == SENSOR_DIR_RISING
    return mag < SENSOR_REMOVED_UA;
#else
    return mag > SENSOR_REMOVED_UA;
#endif
}

/* Callbacks only post events; never call sm_* (see sm_mutex in states.c). */

/* ---------------- Thread ---------------- */

/* Sequencer command buffer for AppAMPInit(): MaxSeqLen words. */
#define APPBUFF_SIZE  512
static uint32_t AppBuff[APPBUFF_SIZE];

/* FIFO words read per interrupt (FifoThresh is 1; this allows a backlog). */
#define AFE_FIFO_BUF_WORDS  32

/* No interrupt for this long while measuring = the sensor stopped responding. */
#define AFE_IRQ_TIMEOUT_MS  ((int64_t)((2.0f * AFE_SAMPLE_PERIOD_S + 10.0f) * 1000.0f))

#define AFE_SAMPLE_PERIOD_MS  ((uint32_t)(AFE_SAMPLE_PERIOD_S * 1000.0f))

/* Task watchdog channel, active only while the measurement runs (PREP and
 * COLLECT) and fed on every sample batch. Longer than AFE_IRQ_TIMEOUT_MS, so
 * a silent sensor is handled as EVT_AFE_ERROR first; the watchdog only
 * fires if this thread itself hangs (e.g. stuck in an SPI call). */
#define AFE_WDT_TIMEOUT_MS  ((uint32_t)AFE_IRQ_TIMEOUT_MS + 20000U)

static int afe_wdt_ch = -1;

static void afe_wdt_start(void)
{
    if (afe_wdt_ch >= 0) {
        return;
    }
    afe_wdt_ch = task_wdt_add(AFE_WDT_TIMEOUT_MS, NULL, NULL);
    if (afe_wdt_ch < 0) {
        printk("AFE: task_wdt_add failed (%d), running without watchdog\n",
               afe_wdt_ch);
    }
}

static void afe_wdt_feed(void)
{
    if (afe_wdt_ch >= 0) {
        task_wdt_feed(afe_wdt_ch);
    }
}

/* The thread blocks forever while OFF: stop supervising it first. */
static void afe_wdt_stop(void)
{
    if (afe_wdt_ch >= 0) {
        task_wdt_delete(afe_wdt_ch);
        afe_wdt_ch = -1;
    }
}

static atomic_t afe_mode = ATOMIC_INIT(AFE_MODE_OFF);
K_SEM_DEFINE(afe_wake_sem, 0, 1);

void afe_set_mode(enum afe_mode mode)
{
    atomic_set(&afe_mode, (atomic_val_t)mode);
    k_sem_give(&afe_wake_sem);
    /* Also wake the thread if it is blocked waiting for a sample (no k_poll:
     * CONFIG_POLL is not enabled). The thread checks the mode first. */
    k_sem_give(&afe_irq_sem);
}

static void afe_post(system_event_t evt)
{
    if (k_msgq_put(&event_queue, &evt, K_NO_WAIT) != 0) {
        printk("AFE: queue full, dropped event %d\n", evt);
    }
}

/* Give up after a failure: back to OFF unless a newer mode was requested. */
static void afe_fail_to_off(enum afe_mode mode)
{
    afe_wdt_stop();
    afe_post(EVT_AFE_ERROR);
    (void)atomic_cas(&afe_mode, (atomic_val_t)mode, AFE_MODE_OFF);
}

/* Full bring-up and start of the measurement. Returns 0 or a negative code. */
static int afe_start(void)
{
    static bool inited_once;
    AppAMPCfg_Type *cfg;
    AD5940Err err;

    if (AD5940_MCUResourceInit(NULL) != 0) {
        printk("AFE: MCU resource init failed\n");
        return -ENODEV;
    }

    {   /* TEMP bring-up probe -- remove once ADIID reads 0x4144 */
        extern void AD5940_DebugProbe(void);
        AD5940_DebugProbe();
    }

    err = AD5940PlatformCfg();   /* ~1 s: LFOSC measurement */
    if (err != AD5940ERR_OK) {
        printk("AFE: platform cfg failed (%d)\n", err);
        return -EIO;
    }

    err = AD5940AMPStructInit();
    if (err != AD5940ERR_OK) {
        printk("AFE: AMP struct init failed (%d)\n", err);
        goto hibernate;
    }

    if (inited_once) {
        /* PlatformCfg() hardware-reset the chip, so sequencer SRAM is empty:
         * regenerate and rewrite both sequences. Also redo the RTIA
         * calibration, else AppAMPInit() sets RtiaCalValue to ExtRtiaVal (0). */
        AppAMPGetCfg(&cfg);
        cfg->bParaChanged = bTRUE;
        cfg->ReDoRtiaCal = bTRUE;
    }

    err = AppAMPInit(AppBuff, APPBUFF_SIZE);
    if (err != AD5940ERR_OK) {
        printk("AFE: AppAMPInit failed (%d)\n", err);
        goto hibernate;
    }
    inited_once = true;

    k_sem_reset(&afe_irq_sem);   /* drop edges from reset / init */
    AD5940_ClrMCUIntFlag();

    err = AppAMPCtrl(AMPCTRL_START, 0);
    if (err != AD5940ERR_OK) {
        printk("AFE: start failed (%d)\n", err);
        goto hibernate;
    }

    printk("AFE: measurement started, period %d s\n", (int)AFE_SAMPLE_PERIOD_S);
    return 0;

hibernate:
    AppAMPCtrl(AMPCTRL_SHUTDOWN, 0);
    return -EIO;
}

/* uA (float) -> uA * AFE_CURRENT_SCALE (four decimal places), rounded and
 * clamped to int32. */
static int32_t ua_to_fixed(float ua)
{
    float v = ua * (float)AFE_CURRENT_SCALE;

    if (v >= (float)INT32_MAX) {
        return INT32_MAX;
    }
    if (v <= (float)INT32_MIN) {
        return INT32_MIN;
    }
    return (int32_t)(v >= 0.0f ? v + 0.5f : v - 0.5f);
}

void afe_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);
    printk("AFE thread started\n");

    bool running = false;
    enum afe_mode seen = AFE_MODE_OFF;
    int contact_run = 0, removed_run = 0;
    bool posted = false;          /* READY / REMOVED already posted in this mode */
    bool flash_err_posted = false;
    bool have_baseline = false;   /* PREP: baseline_ua is set */
    float baseline_ua = 0.0f;     /* PREP: first sample, the contact reference */
    int64_t deadline = 0;

    while (1) {
        enum afe_mode mode = (enum afe_mode)atomic_get(&afe_mode);

        if (mode != seen) {
            seen = mode;
            contact_run = 0;
            removed_run = 0;
            posted = false;
            flash_err_posted = false;
            have_baseline = false;   /* new baseline on every entry to PREP */
        }

        if (mode == AFE_MODE_OFF) {
            if (running) {
                AppAMPCtrl(AMPCTRL_SHUTDOWN, 0);   /* AD5941 -> hibernate */
                running = false;
                printk("AFE: measurement shut down\n");
            }
            afe_wdt_stop();
            k_sem_take(&afe_wake_sem, K_FOREVER);
            continue;
        }

        /* PREP or COLLECT: make sure the measurement runs (started once in
         * PREP; COLLECT keeps it running). */
        if (!running) {
            /* Supervise bring-up too: LDO1 (I2C) and afe_start() (SPI). */
            afe_wdt_start();

            /* Start of PREP: LDO1 powers the AD5941. Re-enable it if it is
             * off (e.g. enable failed at boot), before any AD5941 call. If
             * that still fails, the AFE error is real. */
            if (pmic_ldo1_ensure_on() != 0) {
                afe_fail_to_off(mode);
                continue;
            }
#ifdef CONFIG_CICADA_PMIC_DEBUG
            /* Bring-up: show what answers on i2c0 with LDO1 up, just
             * before the AD5941 is initialized. */
            i2c_scan();
#endif
            if (afe_start() != 0) {
                afe_fail_to_off(mode);
                continue;
            }
            running = true;
            deadline = k_uptime_get() + AFE_IRQ_TIMEOUT_MS;
        }

        int64_t left = deadline - k_uptime_get();

        if (left <= 0) {
            printk("AFE: no sample for %d ms, sensor not responding\n",
                   (int)AFE_IRQ_TIMEOUT_MS);
            AppAMPCtrl(AMPCTRL_SHUTDOWN, 0);
            running = false;
            afe_fail_to_off(mode);
            continue;
        }

        /* An interrupt may already be pending if the previous wake was
         * taken by a mode change. */
        if (!AD5940_GetMCUIntFlag()) {
            k_sem_take(&afe_irq_sem, K_MSEC(left));
        }

        if ((enum afe_mode)atomic_get(&afe_mode) != mode) {
            continue;   /* mode change: handle it at the top */
        }
        if (!AD5940_GetMCUIntFlag()) {
            continue;   /* timeout or stale wake: re-check the deadline */
        }

        AD5940_ClrMCUIntFlag();

        uint32_t buf[AFE_FIFO_BUF_WORDS];
        uint32_t count = ARRAY_SIZE(buf);

        if (AppAMPISR(buf, &count) != AD5940ERR_OK) {
            printk("AFE: wake-up failed reading FIFO\n");
            AppAMPCtrl(AMPCTRL_SHUTDOWN, 0);
            running = false;
            afe_fail_to_off(mode);
            continue;
        }
        if (count == 0) {
            continue;
        }

        deadline = k_uptime_get() + AFE_IRQ_TIMEOUT_MS;
        afe_wdt_feed();
        uint32_t now = k_uptime_get_32();
        const float *ua = (const float *)buf;

        for (uint32_t i = 0; i < count; i++) {
            int32_t cur = ua_to_fixed(ua[i]);
            /* Oldest first: back-date older samples one period each. */
            uint32_t ts = now - (count - 1 - i) * AFE_SAMPLE_PERIOD_MS;

            if (mode == AFE_MODE_PREP) {
#if BYPASS_AFE_CONTACT
                if (!posted) {
                    printk("AFE: contact check bypassed (" AFE_CURRENT_FMT " uA)\n",
                           AFE_CURRENT_ARGS(cur));
                    afe_post(EVT_AFE_READY);
                    posted = true;
                }
#else
                if (!have_baseline) {
                    baseline_ua = ua[i];
                    have_baseline = true;
                    printk("PREP: baseline " AFE_CURRENT_FMT " uA\n",
                           AFE_CURRENT_ARGS(cur));
                }
                contact_run = afe_sample_in_contact(ua[i], baseline_ua) ? contact_run + 1 : 0;
                /* Bring-up: log every PREP sample to tune SENSOR_CONTACT_DELTA_UA. */
                int32_t delta = ua_to_fixed(ua[i] - baseline_ua);
                printk("PREP:  t=%u ms  i=" AFE_CURRENT_FMT " uA  d=" AFE_CURRENT_FMT
                       " uA  (contact run %d/%d)\n",
                       (unsigned int)ts, AFE_CURRENT_ARGS(cur), AFE_CURRENT_ARGS(delta),
                       contact_run, SENSOR_CONSECUTIVE_SAMPLES);
                if (!posted && contact_run >= SENSOR_CONSECUTIVE_SAMPLES) {
                    printk("AFE: contact detected (" AFE_CURRENT_FMT " uA)\n",
                           AFE_CURRENT_ARGS(cur));
                    afe_post(EVT_AFE_READY);
                    posted = true;
                }
#endif
            } else { /* AFE_MODE_COLLECT */
                struct afe_record rec = { .timestamp_ms = ts, .current_ua_e4 = cur };
                int rc = storage_write(&rec, sizeof(rec));
                printk("COLLECT:  t=%u ms  i=" AFE_CURRENT_FMT " uA\n",
                       (unsigned int)rec.timestamp_ms, AFE_CURRENT_ARGS(rec.current_ua_e4));

                if (rc != 0 && !flash_err_posted) {
                    printk("AFE: storage_write failed (%d)\n", rc);
                    afe_post(EVT_FLASH_ERROR);
                    flash_err_posted = true;
                }

                removed_run = afe_sample_removed(ua[i]) ? removed_run + 1 : 0;
                if (!posted && removed_run >= SENSOR_CONSECUTIVE_SAMPLES) {
                    printk("AFE: removal detected (" AFE_CURRENT_FMT " uA)\n",
                           AFE_CURRENT_ARGS(cur));
                    afe_post(EVT_DEVICE_REMOVED);
                    posted = true;
                }
            }
        }
    }
}
