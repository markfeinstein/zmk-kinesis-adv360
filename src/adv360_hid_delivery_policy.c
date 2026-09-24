/* SPDX-License-Identifier: MIT */

#include <adv360/hid_delivery_policy.h>

#include <errno.h>
#include <stddef.h>
#include <string.h>

static bool valid_class(enum adv360_hid_delivery_class klass) {
    return klass >= ADV360_HID_DELIVERY_KEYBOARD && klass <= ADV360_HID_DELIVERY_MOUSE;
}

static bool deadline_expired(uint32_t deadline_ms, uint32_t now_ms) {
    return (int32_t)(now_ms - deadline_ms) >= 0;
}

void adv360_hid_delivery_policy_init(struct adv360_hid_delivery_policy *policy) {
    if (policy == NULL) {
        return;
    }

    memset(policy, 0, sizeof(*policy));
}

uint32_t adv360_hid_delivery_generation(const struct adv360_hid_delivery_policy *policy) {
    return policy == NULL ? 0U : policy->generation;
}

uint32_t adv360_hid_delivery_advance_generation(struct adv360_hid_delivery_policy *policy,
                                                uint32_t now_ms) {
    if (policy == NULL) {
        return 0U;
    }

    policy->generation++;
    for (size_t i = 0; i < ADV360_HID_DELIVERY_CLASS_COUNT; i++) {
        policy->retry_delay_ms[i] = 0U;
        policy->retry_deadline_ms[i] = 0U;
        policy->retry_active[i] = false;
    }
    policy->stats.last_progress_uptime_ms = now_ms;
    return policy->generation;
}

bool adv360_hid_delivery_generation_matches(const struct adv360_hid_delivery_policy *policy,
                                            uint32_t generation) {
    return policy != NULL && policy->generation == generation;
}

void adv360_hid_delivery_note_enqueue_drop(struct adv360_hid_delivery_policy *policy,
                                           uint32_t now_ms) {
    if (policy == NULL) {
        return;
    }

    policy->stats.enqueue_drops++;
    policy->stats.reconciliations++;
    policy->stats.last_failure_uptime_ms = now_ms;
}

void adv360_hid_delivery_note_stale_drop(struct adv360_hid_delivery_policy *policy,
                                         uint32_t now_ms) {
    if (policy == NULL) {
        return;
    }

    policy->stats.stale_generation_drops++;
    policy->stats.reconciliations++;
    policy->stats.last_failure_uptime_ms = now_ms;
}

void adv360_hid_delivery_note_reconciliation(struct adv360_hid_delivery_policy *policy,
                                             uint32_t now_ms) {
    if (policy == NULL) {
        return;
    }

    policy->stats.reconciliations++;
    policy->stats.last_progress_uptime_ms = now_ms;
}

enum adv360_hid_delivery_result adv360_hid_delivery_classify_error(int err) {
    switch (err) {
    case 0:
        return ADV360_HID_DELIVERY_RESULT_SUCCESS;
    case -ENOMEM:
    case -EAGAIN:
    case -EPERM:
        return ADV360_HID_DELIVERY_RESULT_TRANSIENT;
    default:
        return ADV360_HID_DELIVERY_RESULT_TERMINAL;
    }
}

bool adv360_hid_delivery_ready(const struct adv360_hid_delivery_policy *policy,
                               enum adv360_hid_delivery_class klass, uint32_t now_ms) {
    if (policy == NULL || !valid_class(klass)) {
        return false;
    }

    return !policy->retry_active[klass] ||
           deadline_expired(policy->retry_deadline_ms[klass], now_ms);
}

uint32_t adv360_hid_delivery_retry_deadline(const struct adv360_hid_delivery_policy *policy,
                                            enum adv360_hid_delivery_class klass) {
    if (policy == NULL || !valid_class(klass)) {
        return 0U;
    }

    return policy->retry_deadline_ms[klass];
}

void adv360_hid_delivery_record_result(struct adv360_hid_delivery_policy *policy,
                                       enum adv360_hid_delivery_class klass, int err,
                                       uint32_t now_ms) {
    if (policy == NULL || !valid_class(klass)) {
        return;
    }

    switch (adv360_hid_delivery_classify_error(err)) {
    case ADV360_HID_DELIVERY_RESULT_SUCCESS:
        policy->stats.notify_successes++;
        policy->stats.last_error = 0;
        policy->stats.last_progress_uptime_ms = now_ms;
        policy->retry_delay_ms[klass] = 0U;
        policy->retry_deadline_ms[klass] = 0U;
        policy->retry_active[klass] = false;
        break;
    case ADV360_HID_DELIVERY_RESULT_TRANSIENT: {
        uint32_t delay = policy->retry_delay_ms[klass];
        if (delay == 0U) {
            delay = ADV360_HID_DELIVERY_RETRY_INITIAL_MS;
        } else if (delay < ADV360_HID_DELIVERY_RETRY_MAX_MS) {
            delay *= 2U;
            if (delay > ADV360_HID_DELIVERY_RETRY_MAX_MS) {
                delay = ADV360_HID_DELIVERY_RETRY_MAX_MS;
            }
        }
        policy->retry_delay_ms[klass] = delay;
        policy->retry_deadline_ms[klass] = now_ms + delay;
        policy->retry_active[klass] = true;
        policy->stats.notify_failures++;
        policy->stats.notify_retries++;
        policy->stats.last_error = err;
        policy->stats.last_failure_uptime_ms = now_ms;
        break;
    }
    case ADV360_HID_DELIVERY_RESULT_TERMINAL:
        policy->stats.notify_failures++;
        policy->stats.reconciliations++;
        policy->stats.last_error = err;
        policy->stats.last_failure_uptime_ms = now_ms;
        policy->retry_delay_ms[klass] = 0U;
        policy->retry_deadline_ms[klass] = 0U;
        policy->retry_active[klass] = false;
        break;
    }
}

enum adv360_hid_delivery_class adv360_hid_delivery_class_for_attempt(
    struct adv360_hid_delivery_policy *policy, uint8_t attempt_index) {
    if (policy == NULL) {
        return ADV360_HID_DELIVERY_KEYBOARD;
    }

    uint8_t start = policy->next_class % ADV360_HID_DELIVERY_CLASS_COUNT;
    enum adv360_hid_delivery_class klass =
        (enum adv360_hid_delivery_class)((start + attempt_index) % ADV360_HID_DELIVERY_CLASS_COUNT);
    if (attempt_index + 1U >= ADV360_HID_DELIVERY_CLASS_COUNT) {
        policy->next_class = (uint8_t)((start + 1U) % ADV360_HID_DELIVERY_CLASS_COUNT);
    }
    return klass;
}

uint32_t adv360_hid_delivery_next_delay_ms(const struct adv360_hid_delivery_policy *policy,
                                           uint32_t now_ms) {
    uint32_t delay = 0U;

    if (policy == NULL) {
        return 0U;
    }

    for (size_t i = 0; i < ADV360_HID_DELIVERY_CLASS_COUNT; i++) {
        uint32_t deadline = policy->retry_deadline_ms[i];
        if (!policy->retry_active[i] || deadline_expired(deadline, now_ms)) {
            continue;
        }
        uint32_t candidate = deadline - now_ms;
        if (delay == 0U || candidate < delay) {
            delay = candidate;
        }
    }

    return delay;
}

struct adv360_hid_delivery_mouse_report adv360_hid_delivery_mouse_reconcile_report(
    const struct adv360_hid_delivery_mouse_report *latest) {
    struct adv360_hid_delivery_mouse_report report = {0};

    if (latest != NULL) {
        report.buttons = latest->buttons;
    }

    return report;
}

void adv360_hid_delivery_stats_snapshot(const struct adv360_hid_delivery_policy *policy,
                                        struct zmk_hog_delivery_stats *out) {
    if (policy == NULL || out == NULL) {
        return;
    }

    *out = policy->stats;
}
