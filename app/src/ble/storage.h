#ifndef STORAGE_H_
#define STORAGE_H_

#include <stdint.h>
#include <stddef.h>
#include <zephyr/fs/fcb.h>

enum record_type {
    RECORD_AFE = 2,
};

struct afe_record {
    uint8_t  type;          /* RECORD_AFE */
    uint8_t  reserved[3];   /* keeps the fields below 4-byte aligned */
    uint32_t timestamp_ms;
    int32_t  current_na;   
};

int storage_init(void);
int storage_write(void *data, size_t len);
int storage_clear(void);
int storage_read(void);
int storage_read_next(struct fcb_entry *loc, uint8_t *buf, uint16_t buf_size, uint16_t *len_out);

#endif /* STORAGE_H_ */