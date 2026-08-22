/*
 * One-shot warning macro shared across Advantage 360 Pro source files.
 *
 * Zephyr's built-in LOG_WRN_ONCE is not available in all supported ZMK
 * revisions, so this header provides a compatible fallback that is safe to
 * include alongside any Zephyr logging setup.  Each call site gets its own
 * independent static flag, so different call sites fire independently.
 *
 * Include this header AFTER the Zephyr/ZMK logging headers and after
 * LOG_MODULE_DECLARE() in any translation unit that uses LOG_WRN_ONCE.
 */
#pragma once

#include <stdbool.h>

#ifndef LOG_WRN_ONCE
#define LOG_WRN_ONCE(...) \
    do { \
        static bool adv360_warned; \
        if (!adv360_warned) { \
            adv360_warned = true; \
            LOG_WRN(__VA_ARGS__); \
        } \
    } while (0)
#endif
