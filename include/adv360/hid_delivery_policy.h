/* SPDX-License-Identifier: MIT */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ADV360_HID_DELIVERY_CLASS_COUNT 3U
#define ADV360_HID_DELIVERY_RETRY_INITIAL_MS 10U
#define ADV360_HID_DELIVERY_RETRY_MAX_MS 100U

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

enum adv360_hid_delivery_class {
    ADV360_HID_DELIVERY_KEYBOARD = 0,
    ADV360_HID_DELIVERY_CONSUMER = 1,
    ADV360_HID_DELIVERY_MOUSE = 2,
};

enum adv360_hid_delivery_result {
    ADV360_HID_DELIVERY_RESULT_SUCCESS,
    ADV360_HID_DELIVERY_RESULT_TRANSIENT,
    ADV360_HID_DELIVERY_RESULT_TERMINAL,
};

struct adv360_hid_delivery_mouse_report {
    uint16_t buttons;
    int16_t d_x;
    int16_t d_y;
    int16_t d_scroll_y;
    int16_t d_scroll_x;
};

struct adv360_hid_delivery_policy {
    struct zmk_hog_delivery_stats stats;
    uint32_t generation;
    uint32_t retry_delay_ms[ADV360_HID_DELIVERY_CLASS_COUNT];
    uint32_t retry_deadline_ms[ADV360_HID_DELIVERY_CLASS_COUNT];
    bool retry_active[ADV360_HID_DELIVERY_CLASS_COUNT];
    uint8_t next_class;
};

void adv360_hid_delivery_policy_init(struct adv360_hid_delivery_policy *policy);
uint32_t adv360_hid_delivery_generation(const struct adv360_hid_delivery_policy *policy);
uint32_t adv360_hid_delivery_advance_generation(struct adv360_hid_delivery_policy *policy,
                                                uint32_t now_ms);
bool adv360_hid_delivery_generation_matches(const struct adv360_hid_delivery_policy *policy,
                                            uint32_t generation);
void adv360_hid_delivery_note_enqueue_drop(struct adv360_hid_delivery_policy *policy,
                                           uint32_t now_ms);
void adv360_hid_delivery_note_stale_drop(struct adv360_hid_delivery_policy *policy,
                                         uint32_t now_ms);
void adv360_hid_delivery_note_reconciliation(struct adv360_hid_delivery_policy *policy,
                                             uint32_t now_ms);
enum adv360_hid_delivery_result adv360_hid_delivery_classify_error(int err);
bool adv360_hid_delivery_ready(const struct adv360_hid_delivery_policy *policy,
                               enum adv360_hid_delivery_class klass, uint32_t now_ms);
uint32_t adv360_hid_delivery_retry_deadline(const struct adv360_hid_delivery_policy *policy,
                                            enum adv360_hid_delivery_class klass);
void adv360_hid_delivery_record_result(struct adv360_hid_delivery_policy *policy,
                                       enum adv360_hid_delivery_class klass, int err,
                                       uint32_t now_ms);
enum adv360_hid_delivery_class adv360_hid_delivery_class_for_attempt(
    struct adv360_hid_delivery_policy *policy, uint8_t attempt_index);
uint32_t adv360_hid_delivery_next_delay_ms(const struct adv360_hid_delivery_policy *policy,
                                           uint32_t now_ms);
struct adv360_hid_delivery_mouse_report adv360_hid_delivery_mouse_reconcile_report(
    const struct adv360_hid_delivery_mouse_report *latest);
void adv360_hid_delivery_stats_snapshot(const struct adv360_hid_delivery_policy *policy,
                                        struct zmk_hog_delivery_stats *out);

#ifdef __cplusplus
}
#endif
