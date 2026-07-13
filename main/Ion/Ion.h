#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ION_LEVEL_SILENT   = 1,   /* 静音睡眠：风扇低速 */
    ION_LEVEL_STANDARD = 2,   /* 标准：   风扇中速 */
    ION_LEVEL_STRONG   = 3    /* 强劲：   风扇全速 */
} ion_level_t;

void ion_init(void);

void ion_set_switch(bool on);

void ion_set_level(uint8_t level);

bool ion_is_on(void);
uint8_t ion_get_level(void);

#ifdef __cplusplus
}
#endif
