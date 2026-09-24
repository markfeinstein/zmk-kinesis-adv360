/* SPDX-License-Identifier: MIT */

#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include <adv360/hid_delivery_policy.h>

static void test_transient_retry_backoff_is_bounded(void) {
    struct adv360_hid_delivery_policy policy;
    adv360_hid_delivery_policy_init(&policy);

    assert(adv360_hid_delivery_ready(&policy, ADV360_HID_DELIVERY_KEYBOARD, 1));
    adv360_hid_delivery_record_result(&policy, ADV360_HID_DELIVERY_KEYBOARD, -ENOMEM, 10);
    assert(!adv360_hid_delivery_ready(&policy, ADV360_HID_DELIVERY_KEYBOARD, 19));
    assert(adv360_hid_delivery_ready(&policy, ADV360_HID_DELIVERY_KEYBOARD, 20));
    assert(adv360_hid_delivery_retry_deadline(&policy, ADV360_HID_DELIVERY_KEYBOARD) == 20);

    uint32_t now = 20;
    for (int i = 0; i < 8; i++) {
        adv360_hid_delivery_record_result(&policy, ADV360_HID_DELIVERY_KEYBOARD, -EAGAIN, now);
        uint32_t deadline = adv360_hid_delivery_retry_deadline(&policy, ADV360_HID_DELIVERY_KEYBOARD);
        assert(deadline - now <= ADV360_HID_DELIVERY_RETRY_MAX_MS);
        now = deadline;
    }

    struct zmk_hog_delivery_stats stats;
    adv360_hid_delivery_stats_snapshot(&policy, &stats);
    assert(stats.notify_failures == 9);
    assert(stats.notify_retries == 9);
    assert(stats.last_error == -EAGAIN);

    adv360_hid_delivery_record_result(&policy, ADV360_HID_DELIVERY_KEYBOARD, 0, now);
    assert(adv360_hid_delivery_retry_deadline(&policy, ADV360_HID_DELIVERY_KEYBOARD) == 0);
    adv360_hid_delivery_stats_snapshot(&policy, &stats);
    assert(stats.notify_successes == 1);
    assert(stats.last_error == 0);
}

static void test_error_classification(void) {
    assert(adv360_hid_delivery_classify_error(0) == ADV360_HID_DELIVERY_RESULT_SUCCESS);
    assert(adv360_hid_delivery_classify_error(-ENOMEM) == ADV360_HID_DELIVERY_RESULT_TRANSIENT);
    assert(adv360_hid_delivery_classify_error(-EAGAIN) == ADV360_HID_DELIVERY_RESULT_TRANSIENT);
    assert(adv360_hid_delivery_classify_error(-EPERM) == ADV360_HID_DELIVERY_RESULT_TRANSIENT);
    assert(adv360_hid_delivery_classify_error(-ENOTCONN) == ADV360_HID_DELIVERY_RESULT_TERMINAL);
    assert(adv360_hid_delivery_classify_error(-EINVAL) == ADV360_HID_DELIVERY_RESULT_TERMINAL);
}

static void test_fair_attempt_rotation_is_one_per_class(void) {
    struct adv360_hid_delivery_policy policy;
    adv360_hid_delivery_policy_init(&policy);

    assert(adv360_hid_delivery_class_for_attempt(&policy, 0) == ADV360_HID_DELIVERY_KEYBOARD);
    assert(adv360_hid_delivery_class_for_attempt(&policy, 1) == ADV360_HID_DELIVERY_CONSUMER);
    assert(adv360_hid_delivery_class_for_attempt(&policy, 2) == ADV360_HID_DELIVERY_MOUSE);
    assert(adv360_hid_delivery_class_for_attempt(&policy, 0) == ADV360_HID_DELIVERY_CONSUMER);
    assert(adv360_hid_delivery_class_for_attempt(&policy, 1) == ADV360_HID_DELIVERY_MOUSE);
    assert(adv360_hid_delivery_class_for_attempt(&policy, 2) == ADV360_HID_DELIVERY_KEYBOARD);
}

static void test_generation_invalidation_and_metrics_are_content_free(void) {
    struct adv360_hid_delivery_policy policy;
    adv360_hid_delivery_policy_init(&policy);

    uint32_t initial = adv360_hid_delivery_generation(&policy);
    assert(adv360_hid_delivery_generation_matches(&policy, initial));
    assert(adv360_hid_delivery_advance_generation(&policy, 42) == initial + 1U);
    assert(!adv360_hid_delivery_generation_matches(&policy, initial));

    adv360_hid_delivery_note_enqueue_drop(&policy, 50);
    adv360_hid_delivery_note_stale_drop(&policy, 60);
    adv360_hid_delivery_note_reconciliation(&policy, 70);

    struct zmk_hog_delivery_stats stats;
    adv360_hid_delivery_stats_snapshot(&policy, &stats);
    assert(stats.enqueue_drops == 1);
    assert(stats.stale_generation_drops == 1);
    assert(stats.reconciliations == 3);
    assert(stats.last_failure_uptime_ms == 60);
    assert(stats.last_progress_uptime_ms == 70);
}

static void test_mouse_reconciliation_does_not_replay_relative_deltas(void) {
    struct adv360_hid_delivery_mouse_report latest = {
        .buttons = 0x0005,
        .d_x = 120,
        .d_y = -40,
        .d_scroll_y = 7,
        .d_scroll_x = -3,
    };

    struct adv360_hid_delivery_mouse_report reconciled =
        adv360_hid_delivery_mouse_reconcile_report(&latest);
    assert(reconciled.buttons == latest.buttons);
    assert(reconciled.d_x == 0);
    assert(reconciled.d_y == 0);
    assert(reconciled.d_scroll_y == 0);
    assert(reconciled.d_scroll_x == 0);
}

static void test_new_producer_does_not_defeat_pending_backoff(void) {
    struct adv360_hid_delivery_policy policy;
    adv360_hid_delivery_policy_init(&policy);

    adv360_hid_delivery_record_result(&policy, ADV360_HID_DELIVERY_MOUSE, -EPERM, 100);
    uint32_t deadline = adv360_hid_delivery_retry_deadline(&policy, ADV360_HID_DELIVERY_MOUSE);
    adv360_hid_delivery_note_enqueue_drop(&policy, 101);
    assert(adv360_hid_delivery_retry_deadline(&policy, ADV360_HID_DELIVERY_MOUSE) == deadline);
    assert(!adv360_hid_delivery_ready(&policy, ADV360_HID_DELIVERY_MOUSE, deadline - 1U));
}

static void test_retry_deadline_zero_can_be_active(void) {
    struct adv360_hid_delivery_policy policy;
    adv360_hid_delivery_policy_init(&policy);

    adv360_hid_delivery_record_result(&policy, ADV360_HID_DELIVERY_KEYBOARD, -ENOMEM,
                                      UINT32_MAX - 9U);
    assert(adv360_hid_delivery_retry_deadline(&policy, ADV360_HID_DELIVERY_KEYBOARD) == 0U);
    assert(!adv360_hid_delivery_ready(&policy, ADV360_HID_DELIVERY_KEYBOARD, UINT32_MAX));
    assert(adv360_hid_delivery_ready(&policy, ADV360_HID_DELIVERY_KEYBOARD, 0U));
    assert(adv360_hid_delivery_next_delay_ms(&policy, UINT32_MAX) == 1U);
    assert(adv360_hid_delivery_next_delay_ms(&policy, 0U) == 0U);
}

static void test_retry_expiry_across_wrap(void) {
    struct adv360_hid_delivery_policy policy;
    adv360_hid_delivery_policy_init(&policy);

    adv360_hid_delivery_record_result(&policy, ADV360_HID_DELIVERY_CONSUMER, -EAGAIN,
                                      UINT32_MAX - 4U);
    assert(adv360_hid_delivery_retry_deadline(&policy, ADV360_HID_DELIVERY_CONSUMER) == 5U);
    assert(!adv360_hid_delivery_ready(&policy, ADV360_HID_DELIVERY_CONSUMER, UINT32_MAX - 1U));
    assert(!adv360_hid_delivery_ready(&policy, ADV360_HID_DELIVERY_CONSUMER, 4U));
    assert(adv360_hid_delivery_next_delay_ms(&policy, 4U) == 1U);
    assert(adv360_hid_delivery_ready(&policy, ADV360_HID_DELIVERY_CONSUMER, 5U));
    assert(adv360_hid_delivery_next_delay_ms(&policy, 5U) == 0U);
}

int main(void) {
    test_transient_retry_backoff_is_bounded();
    test_error_classification();
    test_fair_attempt_rotation_is_one_per_class();
    test_generation_invalidation_and_metrics_are_content_free();
    test_mouse_reconciliation_does_not_replay_relative_deltas();
    test_new_producer_does_not_defeat_pending_backoff();
    test_retry_deadline_zero_can_be_active();
    test_retry_expiry_across_wrap();
    puts("hog_delivery_policy_test: pass");
    return 0;
}
