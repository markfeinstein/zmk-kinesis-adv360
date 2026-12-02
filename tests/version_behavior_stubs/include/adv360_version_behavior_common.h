/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define CONFIG_ZMK_LOG_LEVEL 0
#define CONFIG_ADV360_VERSION_STRING "adv360-test-deadbeef1234"
#define CONFIG_ADV360_VERSION_GIT_SHA "0123456789abcdef0123456789abcdef01234567"
#define CONFIG_ADV360_FIRMWARE_SIDE "left"
#define CONFIG_ADV360_UPSTREAM_ZMK_REV "4de313367288aad5aeaa1243890e40dc813f7008"
#define CONFIG_ADV360_UPSTREAM_ZEPHYR_REV "10ba6d0cb38bc3d258775d27982f707599320085"
#define CONFIG_ADV360_UPSTREAM_HELPERS_REV "7bcba18fc8df27303eb92a435d33ea870cc51f98"
#define CONFIG_ADV360_PATCH_METADATA "zmk:split-queue,hog-delivery,local-input,usb-report-lifetime,native-battery-labels,hid-listener-finalized;zephyr:radio-reset-355648a,native-battery-left-label"
#define CONFIG_ADV360_STATUS_LEDS 1
#define CONFIG_ADV360_FIRMWARE_ID 1
#define CONFIG_ZMK_STUDIO 0
#define CONFIG_ZMK_BEHAVIOR_METADATA 0
#define CONFIG_ADV360_VERSION_REPORT_DIAGNOSTICS 1
#define CONFIG_KERNEL_INIT_PRIORITY_DEFAULT 0

#define IS_ENABLED(config_macro) (config_macro == 1)
#define ARG_UNUSED(x) (void)(x)
#define BUILD_ASSERT(cond, msg) _Static_assert(cond, msg)
#ifdef __weak
#undef __weak
#endif
#define __weak __attribute__((weak))
#define LOG_MODULE_DECLARE(...)
#define LOG_WRN(...)
#define LOG_INF(...)
#define POST_KERNEL 0
#define ZMK_BEHAVIOR_OPAQUE 0
#define BEHAVIOR_LOCALITY_CENTRAL 0
#define ADV360_STUB_CAT(a, b) a##b
#define ADV360_STUB_EXPAND_CAT(a, b) ADV360_STUB_CAT(a, b)
#define DT_INST_FOREACH_STATUS_OKAY(fn) fn(0)
#define BEHAVIOR_DT_INST_DEFINE(n, init_fn, pm_device, data_ptr, config_ptr, level, prio, api_ptr) \
    static const struct behavior_driver_api *const \
        ADV360_STUB_EXPAND_CAT(adv360_stub_behavior_api_, n) __attribute__((used)) = (api_ptr)
#define snprintk snprintf

struct k_mutex { int locked; };
#define K_NO_WAIT 0
#define K_MUTEX_DEFINE(name) struct k_mutex name
static inline int k_mutex_lock(struct k_mutex *mutex, int timeout) {
    ARG_UNUSED(timeout);
    mutex->locked = 1;
    return 0;
}
static inline void k_mutex_unlock(struct k_mutex *mutex) { mutex->locked = 0; }

struct zmk_behavior_binding { int unused; };
struct zmk_behavior_binding_event { int unused; };
struct behavior_driver_api {
    int (*binding_pressed)(struct zmk_behavior_binding *binding,
                           struct zmk_behavior_binding_event event);
    int (*binding_released)(struct zmk_behavior_binding *binding,
                            struct zmk_behavior_binding_event event);
    int locality;
};

struct zmk_hog_delivery_stats {
    uint32_t enqueue_drops;
    uint32_t notify_failures;
    uint32_t notify_retries;
    uint32_t notify_successes;
    uint32_t stale_generation_drops;
    uint32_t reconciliations;
    int last_error;
    uint32_t last_failure_uptime_ms;
    uint32_t last_progress_uptime_ms;
};

struct zmk_physical_layout_input_stats {
    uint32_t enqueue_failures;
    uint32_t invalid_positions;
    uint32_t stale_layout_events;
    uint32_t reconciliation_passes;
    uint32_t reconciliation_events;
    int64_t last_failure_timestamp;
    int64_t last_progress_timestamp;
};

int zmk_hog_delivery_stats_snapshot(struct zmk_hog_delivery_stats *out);
int zmk_physical_layouts_input_stats_snapshot(struct zmk_physical_layout_input_stats *out);
