/* Internal pure helpers for Advantage 360 layer reports. */
#pragma once

#include <stddef.h>
#include <zephyr/kernel.h>

static inline int adv360_format_layer_report(char *buf, size_t len,
                                             unsigned int layer,
                                             const char *name)
{
    if (name != NULL && name[0] != '\0') {
        return snprintk(buf, len, "layer=%u name=%s", layer, name);
    }
    return snprintk(buf, len, "layer=%u", layer);
}
