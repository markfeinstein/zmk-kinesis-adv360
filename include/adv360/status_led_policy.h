/* SPDX-License-Identifier: MIT */

#pragma once

#include <stdbool.h>

static inline bool adv360_status_should_render_host_locks(bool remote_fresh,
                                                          bool battery_mode) {
    return remote_fresh && !battery_mode;
}
