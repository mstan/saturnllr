#ifndef SATURNLLR_MEMORY_H
#define SATURNLLR_MEMORY_H

#include <stdint.h>

static inline uint32_t saturn_read_be(const uint8_t *bytes, unsigned size)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < size; ++i)
        value = (value << 8) | bytes[i];
    return value;
}

static inline void saturn_write_be(uint8_t *bytes, unsigned size, uint32_t value)
{
    while (size) {
        bytes[--size] = (uint8_t)value;
        value >>= 8;
    }
}

#endif
