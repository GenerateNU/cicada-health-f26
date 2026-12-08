#ifndef STORAGE_H_
#define STORAGE_H_

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <zephyr/fs/fcb.h>

struct pmic_record {
    uint32_t timestamp_ms;   // when the sample was taken
    uint16_t vbat_mv;        // battery voltage in millivolts
    int16_t  ibat_ma;        // battery current in mA (negative = discharging)
} __packed;

/* AFE current is stored as fixed point: uA * AFE_CURRENT_SCALE, i.e. four
 * decimal places of uA (1 count = 0.0001 uA = 0.1 nA). */
#define AFE_CURRENT_SCALE  10000

/* printk/snprintk helpers: "%s%d.%04d uA" with AFE_CURRENT_ARGS(x). */
#define AFE_CURRENT_FMT      "%s%d.%04d"
#define AFE_CURRENT_ARGS(x)  ((x) < 0 ? "-" : ""), \
                             (int)(((x) < 0 ? -(int64_t)(x) : (int64_t)(x)) / AFE_CURRENT_SCALE), \
                             (int)(((x) < 0 ? -(int64_t)(x) : (int64_t)(x)) % AFE_CURRENT_SCALE)

struct afe_record {
    uint32_t timestamp_ms;   // k_uptime_get_32() when the sample was taken
    int32_t  current_ua_e4;  // sensor current, uA * AFE_CURRENT_SCALE
} __packed;

int storage_init(void);
int storage_write(void *data, size_t len);
int storage_clear(void);
/* True if any record is stored. Memory only (no flash I/O, never blocks). */
bool storage_has_data(void);
int storage_read(void);
int storage_read_next(struct fcb_entry *loc, uint8_t *buf, uint16_t buf_size, uint16_t *len_out);
int storage_log_data(void);

#endif /* STORAGE_H_ */