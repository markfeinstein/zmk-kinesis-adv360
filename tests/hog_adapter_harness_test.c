/* SPDX-License-Identifier: MIT */

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <adv360_hog_adapter_common.h>

#ifndef ADV360_HOG_ADAPTER_SOURCE
#error "Define ADV360_HOG_ADAPTER_SOURCE to the patched ZMK app/src/hog.c path"
#endif

#include ADV360_HOG_ADAPTER_SOURCE

static void reset_harness(void) {
    zmk_hog_keyboard_msgq.used = 0;
    zmk_hog_keyboard_msgq.read = 0;
    zmk_hog_keyboard_msgq.write = 0;
    zmk_hog_consumer_msgq.used = 0;
    zmk_hog_consumer_msgq.read = 0;
    zmk_hog_consumer_msgq.write = 0;
#if IS_ENABLED(CONFIG_ZMK_POINTING)
    zmk_hog_mouse_msgq.used = 0;
    zmk_hog_mouse_msgq.read = 0;
    zmk_hog_mouse_msgq.write = 0;
    mouse_pending = false;
    memset(&pending_mouse, 0, sizeof(pending_mouse));
    memset(&latest_mouse_report, 0, sizeof(latest_mouse_report));
#endif

    keyboard_pending = false;
    consumer_pending = false;
    memset(&pending_keyboard, 0, sizeof(pending_keyboard));
    memset(&pending_consumer, 0, sizeof(pending_consumer));
    memset(&latest_keyboard_report, 0, sizeof(latest_keyboard_report));
    memset(&latest_consumer_report, 0, sizeof(latest_consumer_report));
    memset(reconcile_pending, 0, sizeof(reconcile_pending));
    memset(cleanup_routes, 0, sizeof(cleanup_routes));
    last_ble_profile = -1;
    last_ble_conn = NULL;

    stub_now_ms = 0;
    stub_selected_endpoint = (struct zmk_endpoint_instance){
        .transport = ZMK_TRANSPORT_BLE,
        .ble = { .profile_index = 0 },
    };
    stub_conn0 = (struct bt_conn){ .profile = 0, .refs = 1 };
    stub_conn1 = (struct bt_conn){ .profile = 1, .refs = 1 };
    stub_conn2 = (struct bt_conn){ .profile = 2, .refs = 1 };
    stub_active_conn = &stub_conn0;
    stub_registered_conn_cb = NULL;
    stub_notify_result_count = 0;
    stub_notify_result_index = 0;
    stub_notification_count = 0;
    stub_before_notify = NULL;
    memset(stub_notifications, 0, sizeof(stub_notifications));
    stub_endpoint_event = 0;
    stub_profile_event = 0;
    hog_delivery_work.last_delay_ms = 0;
    hog_delivery_work.schedule_count = 0;

    assert(zmk_hog_init() == 0);
    assert(stub_registered_conn_cb != NULL);
    assert(stub_registered_conn_cb->disconnected != NULL);
}

static void run_dispatch(uint32_t now_ms) {
    stub_now_ms = now_ms;
    hog_delivery_work_callback(NULL);
}

static struct zmk_hid_keyboard_report_body keyboard_report(uint8_t key0) {
    struct zmk_hid_keyboard_report_body report = {0};
    report.keys[0] = key0;
    return report;
}

static struct zmk_hid_consumer_report_body consumer_report(uint16_t key0) {
    struct zmk_hid_consumer_report_body report = {0};
    report.keys[0] = key0;
    return report;
}

static size_t cleanup_owner_count(struct bt_conn *conn) {
    size_t owners = 0;
    for (size_t i = 0; i < ZMK_BLE_PROFILE_COUNT; i++) {
        if (cleanup_routes[i].conn == conn) {
            owners++;
        }
    }
    return owners;
}

static bool cleanup_pending_for_conn_class(struct bt_conn *conn,
                                           enum adv360_hid_delivery_class klass) {
    for (size_t i = 0; i < ZMK_BLE_PROFILE_COUNT; i++) {
        if (cleanup_routes[i].conn == conn && cleanup_routes[i].pending[klass]) {
            return true;
        }
    }
    return false;
}

static int expected_refs_for(struct bt_conn *conn) {
    int refs = 1;
    if (last_ble_conn == conn) {
        refs++;
    }
    refs += (int)cleanup_owner_count(conn);
    return refs;
}

static void assert_expected_refs(struct bt_conn *conn) {
    assert(conn->refs == expected_refs_for(conn));
}

static bool saw_keyboard_key_since(size_t start, int profile, uint8_t key0) {
    for (size_t i = start; i < stub_notification_count; i++) {
        if (stub_notifications[i].klass == ADV360_HID_DELIVERY_KEYBOARD &&
            stub_notifications[i].profile == profile &&
            stub_notifications[i].keyboard_key0 == key0) {
            return true;
        }
    }
    return false;
}

static bool any_cleanup_pending(void) {
    for (size_t slot = 0; slot < ZMK_BLE_PROFILE_COUNT; slot++) {
        for (size_t klass = 0; klass < ADV360_HID_DELIVERY_CLASS_COUNT; klass++) {
            if (cleanup_routes[slot].pending[klass]) {
                return true;
            }
        }
    }
    return false;
}

static bool hog_queues_empty(void) {
    if (k_msgq_num_used_get(&zmk_hog_keyboard_msgq) > 0 ||
        k_msgq_num_used_get(&zmk_hog_consumer_msgq) > 0 || keyboard_pending ||
        consumer_pending) {
        return false;
    }
#if IS_ENABLED(CONFIG_ZMK_POINTING)
    if (k_msgq_num_used_get(&zmk_hog_mouse_msgq) > 0 || mouse_pending) {
        return false;
    }
#endif // IS_ENABLED(CONFIG_ZMK_POINTING)
    return true;
}

static void dispatch_until_cleanup_drained(struct bt_conn *conn, uint32_t first_now_ms) {
    bool saw_progress = false;

    for (size_t attempt = 0; attempt < 8U && cleanup_owner_count(conn) > 0U; attempt++) {
        size_t before_notifications = stub_notification_count;
        run_dispatch(first_now_ms + (uint32_t)attempt);
        saw_progress = saw_progress || stub_notification_count > before_notifications ||
                       cleanup_owner_count(conn) == 0U;
        assert_expected_refs(conn);
    }

    assert(saw_progress);
    assert(cleanup_owner_count(conn) == 0U);
}

static void test_keyboard_fifo_and_final_release_retry(void) {
    reset_harness();
    stub_notify_results[0] = 0;
    stub_notify_results[1] = -ENOMEM;
    stub_notify_results[2] = 0;
    stub_notify_result_count = 3;

    struct zmk_hid_keyboard_report_body press = keyboard_report(4);
    struct zmk_hid_keyboard_report_body release = keyboard_report(0);
    assert(zmk_hog_send_keyboard_report(&press) == 0);
    assert(zmk_hog_send_keyboard_report(&release) == 0);

    run_dispatch(1);
    assert(stub_notification_count == 1);
    assert(stub_notifications[0].klass == ADV360_HID_DELIVERY_KEYBOARD);
    assert(stub_notifications[0].keyboard_key0 == 4);

    run_dispatch(2);
    assert(stub_notification_count == 2);
    assert(stub_notifications[1].keyboard_key0 == 0);

    run_dispatch(9);
    assert(stub_notification_count == 2);
    run_dispatch(12);
    assert(stub_notification_count == 3);
    assert(stub_notifications[2].keyboard_key0 == 0);

    struct zmk_hog_delivery_stats stats;
    assert(zmk_hog_delivery_stats_snapshot(&stats) == 0);
    assert(stats.notify_successes == 2);
    assert(stats.notify_retries == 1);
}

static void test_one_drop_overflow_reconciles_latest_release(void) {
    reset_harness();

    struct zmk_hid_keyboard_report_body press_a = keyboard_report(4);
    struct zmk_hid_keyboard_report_body press_b = keyboard_report(5);
    struct zmk_hid_keyboard_report_body release = keyboard_report(0);
    assert(zmk_hog_send_keyboard_report(&press_a) == 0);
    assert(zmk_hog_send_keyboard_report(&press_b) == 0);
    assert(zmk_hog_send_keyboard_report(&release) == 0);

    run_dispatch(1);
    run_dispatch(2);
    run_dispatch(3);

    assert(stub_notification_count >= 2);
    assert(stub_notifications[0].keyboard_key0 == 5);
    assert(stub_notifications[1].keyboard_key0 == 0);

    struct zmk_hog_delivery_stats stats;
    assert(zmk_hog_delivery_stats_snapshot(&stats) == 0);
    assert(stats.enqueue_drops == 1);
    assert(stats.reconciliations >= 1);
}

static void test_profile_change_sends_old_host_all_up_and_new_profile_report(void) {
    reset_harness();

    struct zmk_hid_keyboard_report_body press = keyboard_report(7);
    assert(zmk_hog_send_keyboard_report(&press) == 0);
    run_dispatch(1);
    assert(stub_notification_count == 1);
    assert(stub_notifications[0].profile == 0);
    assert(stub_notifications[0].keyboard_key0 == 7);

    stub_selected_endpoint.ble.profile_index = 1;
    stub_active_conn = &stub_conn1;
    stub_profile_event = 1;
    assert(hog_delivery_listener(NULL) == 0);
    stub_profile_event = 0;
    size_t cleanup_start = stub_notification_count;
    run_dispatch(2);

    assert(saw_keyboard_key_since(cleanup_start, 0, 0));
    assert(cleanup_owner_count(&stub_conn0) == 0U);
    assert(stub_conn0.refs == 1);

    struct zmk_hid_keyboard_report_body new_press = keyboard_report(9);
    assert(zmk_hog_send_keyboard_report(&new_press) == 0);
    run_dispatch(3);
    assert(stub_notifications[stub_notification_count - 1].profile == 1);
    assert(stub_notifications[stub_notification_count - 1].keyboard_key0 == 9);
}

static void test_stale_profile_data_is_not_sent_to_new_profile(void) {
    reset_harness();

    struct zmk_hid_keyboard_report_body press = keyboard_report(6);
    assert(zmk_hog_send_keyboard_report(&press) == 0);

    stub_selected_endpoint.ble.profile_index = 1;
    stub_active_conn = &stub_conn1;
    stub_endpoint_event = 1;
    assert(hog_delivery_listener(NULL) == 0);
    stub_endpoint_event = 0;
    run_dispatch(1);

    for (size_t i = 0; i < stub_notification_count; i++) {
        assert(!(stub_notifications[i].profile == 1 && stub_notifications[i].keyboard_key0 == 6));
    }

    struct zmk_hog_delivery_stats stats;
    assert(zmk_hog_delivery_stats_snapshot(&stats) == 0);
    assert(stats.stale_generation_drops >= 1 || stats.reconciliations >= 1);
}

static void test_endpoint_clear_ordering_does_not_remember_mixed_route(void) {
    reset_harness();

    struct zmk_hid_keyboard_report_body press = keyboard_report(8);
    struct zmk_hid_keyboard_report_body release = keyboard_report(0);
    assert(zmk_hog_send_keyboard_report(&press) == 0);
    run_dispatch(1);
    assert(stub_notification_count == 1);
    assert(stub_notifications[0].klass == ADV360_HID_DELIVERY_KEYBOARD);
    assert(stub_notifications[0].profile == 0);
    assert(stub_notifications[0].keyboard_key0 == 8);
    assert(stub_conn0.refs == 2);
    assert(stub_conn1.refs == 1);

    stub_active_conn = &stub_conn1;
    assert(zmk_hog_send_keyboard_report(&release) == 0);
    assert(last_ble_profile == 0);
    assert(last_ble_conn == &stub_conn0);
    assert(stub_conn0.refs == 2);
    assert(stub_conn1.refs == 1);

    stub_profile_event = 1;
    assert(hog_delivery_listener(NULL) == 0);
    stub_profile_event = 0;
    stub_selected_endpoint.ble.profile_index = 1;
    assert(last_ble_conn == NULL);
    assert(last_ble_profile == -1);
    assert(cleanup_owner_count(&stub_conn0) == 1U);
    assert(stub_conn0.refs == 2);

    size_t cleanup_start = stub_notification_count;
    run_dispatch(2);
    assert(!saw_keyboard_key_since(cleanup_start, 1, 8));
    assert(cleanup_pending_for_conn_class(&stub_conn0, ADV360_HID_DELIVERY_KEYBOARD));
    assert_expected_refs(&stub_conn0);
    dispatch_until_cleanup_drained(&stub_conn0, 3);

    assert(saw_keyboard_key_since(cleanup_start, 0, 0));
    assert(!saw_keyboard_key_since(cleanup_start, 1, 8));
    assert(stub_conn0.refs == 1);
    assert(stub_conn1.refs == 1);
}

static void test_repeated_callbacks_preserve_each_old_live_route(void) {
    reset_harness();

    struct zmk_hid_keyboard_report_body press = keyboard_report(10);
    assert(zmk_hog_send_keyboard_report(&press) == 0);
    run_dispatch(1);
    assert(stub_conn0.refs == 2);

    stub_selected_endpoint.ble.profile_index = 1;
    stub_active_conn = &stub_conn1;
    stub_profile_event = 1;
    assert(hog_delivery_listener(NULL) == 0);
    assert(cleanup_owner_count(&stub_conn0) == 1U);
    assert(last_ble_conn == NULL);
    assert_expected_refs(&stub_conn0);

    remember_active_ble_route(1, &stub_conn1);
    assert(last_ble_conn == &stub_conn1);
    assert(stub_conn1.refs == 2);

    stub_selected_endpoint.ble.profile_index = 2;
    stub_active_conn = &stub_conn2;
    assert(hog_delivery_listener(NULL) == 0);
    stub_profile_event = 0;
    assert(cleanup_owner_count(&stub_conn0) == 1U);
    assert(cleanup_owner_count(&stub_conn1) == 1U);
    assert(last_ble_conn == NULL);
    assert_expected_refs(&stub_conn0);
    assert_expected_refs(&stub_conn1);

    size_t cleanup_start = stub_notification_count;
    dispatch_until_cleanup_drained(&stub_conn0, 2);
    dispatch_until_cleanup_drained(&stub_conn1, 10);

    assert(saw_keyboard_key_since(cleanup_start, 0, 0));
    assert(saw_keyboard_key_since(cleanup_start, 1, 0));
    assert(stub_conn0.refs == 1);
    assert(stub_conn1.refs == 1);
    assert(stub_conn2.refs == 1);
}

static void test_disconnect_retires_remembered_and_cleanup_refs_without_new_report(void) {
    reset_harness();

    struct zmk_hid_keyboard_report_body press = keyboard_report(12);
    assert(zmk_hog_send_keyboard_report(&press) == 0);
    run_dispatch(1);
    assert(last_ble_conn == &stub_conn0);
    assert(stub_conn0.refs == 2);

    size_t notifications_before_disconnect = stub_notification_count;
    stub_active_conn = NULL;
    stub_registered_conn_cb->disconnected(&stub_conn0, 0x13);
    assert(last_ble_conn == NULL);
    assert(cleanup_owner_count(&stub_conn0) == 0U);
    assert(stub_conn0.refs == 1);
    run_dispatch(2);
    assert(stub_notification_count == notifications_before_disconnect);
    assert(stub_conn0.refs == 1);

    reset_harness();
    assert(zmk_hog_send_keyboard_report(&press) == 0);
    run_dispatch(3);
    stub_profile_event = 1;
    assert(hog_delivery_listener(NULL) == 0);
    stub_profile_event = 0;
    assert(last_ble_conn == NULL);
    assert(cleanup_owner_count(&stub_conn0) == 1U);
    assert(stub_conn0.refs == 2);

    notifications_before_disconnect = stub_notification_count;
    stub_active_conn = NULL;
    stub_registered_conn_cb->disconnected(&stub_conn0, 0x13);
    assert(cleanup_owner_count(&stub_conn0) == 0U);
    assert(stub_conn0.refs == 1);
    run_dispatch(4);
    assert(stub_notification_count == notifications_before_disconnect);
    assert(stub_conn0.refs == 1);
}

static void test_usb_selection_drains_stale_records_without_idle_reschedule(void) {
    reset_harness();

    struct zmk_hid_keyboard_report_body old_press = keyboard_report(13);
    assert(zmk_hog_send_keyboard_report(&old_press) == 0);
    run_dispatch(1);
    assert(stub_notification_count == 1);
    assert(stub_notifications[0].profile == 0);
    assert(stub_notifications[0].keyboard_key0 == 13);
    assert(last_ble_conn == &stub_conn0);

    struct zmk_hid_keyboard_report_body keyboard_all_up = keyboard_report(0);
    struct zmk_hid_consumer_report_body consumer_all_up = consumer_report(0);
    assert(zmk_hog_send_keyboard_report(&keyboard_all_up) == 0);
    assert(zmk_hog_send_consumer_report(&consumer_all_up) == 0);

    stub_selected_endpoint.transport = ZMK_TRANSPORT_USB;
    stub_endpoint_event = 1;
    assert(hog_delivery_listener(NULL) == 0);
    stub_endpoint_event = 0;
    assert(cleanup_owner_count(&stub_conn0) == 1U);

    size_t cleanup_start = stub_notification_count;
    bool queues_and_cleanup_empty = false;
    for (size_t attempt = 0; attempt < 12U; attempt++) {
        run_dispatch(2U + (uint32_t)attempt);
        if (hog_queues_empty() && !any_cleanup_pending()) {
            queues_and_cleanup_empty = true;
            break;
        }
    }

    assert(queues_and_cleanup_empty);
    assert(saw_keyboard_key_since(cleanup_start, 0, 0));
    assert(!saw_keyboard_key_since(cleanup_start, 0, 13));
    assert(reconcile_pending[ADV360_HID_DELIVERY_KEYBOARD]);
    assert(reconcile_pending[ADV360_HID_DELIVERY_CONSUMER]);
    assert(stub_selected_endpoint.transport == ZMK_TRANSPORT_USB);
    assert(!work_remaining());

    uint32_t schedules_after_idle = hog_delivery_work.schedule_count;
    uint32_t delay_after_idle = hog_delivery_work.last_delay_ms;
    run_dispatch(20);
    assert(hog_delivery_work.schedule_count == schedules_after_idle);
    assert(hog_delivery_work.last_delay_ms == delay_after_idle);

    stub_selected_endpoint = (struct zmk_endpoint_instance){
        .transport = ZMK_TRANSPORT_BLE,
        .ble = { .profile_index = 0 },
    };
    stub_active_conn = &stub_conn0;
    stub_endpoint_event = 1;
    assert(hog_delivery_listener(NULL) == 0);
    stub_endpoint_event = 0;

    size_t ble_return_start = stub_notification_count;
    struct zmk_hid_keyboard_report_body fresh_press = keyboard_report(14);
    assert(zmk_hog_send_keyboard_report(&fresh_press) == 0);
    run_dispatch(30);
    assert(saw_keyboard_key_since(ble_return_start, 0, 14));
    assert(!saw_keyboard_key_since(ble_return_start, 0, 13));
}

static void test_usb_cleanup_retry_uses_backoff_and_completes(void) {
    reset_harness();

    struct zmk_hid_keyboard_report_body press = keyboard_report(15);
    assert(zmk_hog_send_keyboard_report(&press) == 0);
    run_dispatch(1);
    assert(last_ble_conn == &stub_conn0);

    stub_notify_results[0] = -ENOMEM;
    stub_notify_results[1] = 0;
    stub_notify_results[2] = 0;
    stub_notify_results[3] = 0;
    stub_notify_result_count = 4;
    stub_notify_result_index = 0;

    stub_selected_endpoint.transport = ZMK_TRANSPORT_USB;
    stub_endpoint_event = 1;
    assert(hog_delivery_listener(NULL) == 0);
    stub_endpoint_event = 0;

    run_dispatch(2);
    assert(cleanup_owner_count(&stub_conn0) == 1U);
    assert(hog_delivery_work.last_delay_ms == ADV360_HID_DELIVERY_RETRY_INITIAL_MS);

    size_t notifications_after_failure = stub_notification_count;
    run_dispatch(5);
    assert(stub_notification_count == notifications_after_failure);
    assert(cleanup_owner_count(&stub_conn0) == 1U);

    run_dispatch(12);
    assert(cleanup_owner_count(&stub_conn0) == 0U);
    assert(stub_conn0.refs == 1);
    assert(!work_remaining());

    struct zmk_hog_delivery_stats stats;
    assert(zmk_hog_delivery_stats_snapshot(&stats) == 0);
    assert(stats.notify_retries == 1);
}

static void mutate_latest_keyboard_before_notify(const struct bt_gatt_notify_params *params) {
    if (params->len == sizeof(struct zmk_hid_keyboard_report_body)) {
        latest_keyboard_report = keyboard_report(22);
    }
}

static void test_reconcile_uses_locked_latest_snapshot(void) {
    reset_harness();

    latest_keyboard_report = keyboard_report(11);
    reconcile_pending[ADV360_HID_DELIVERY_KEYBOARD] = true;
    stub_before_notify = mutate_latest_keyboard_before_notify;
    run_dispatch(1);

    assert(stub_notification_count == 1);
    assert(stub_notifications[0].profile == 0);
    assert(stub_notifications[0].keyboard_key0 == 11);
    assert(stub_conn0.refs == 2);
}

int main(void) {
    test_keyboard_fifo_and_final_release_retry();
    test_one_drop_overflow_reconciles_latest_release();
    test_profile_change_sends_old_host_all_up_and_new_profile_report();
    test_stale_profile_data_is_not_sent_to_new_profile();
    test_endpoint_clear_ordering_does_not_remember_mixed_route();
    test_repeated_callbacks_preserve_each_old_live_route();
    test_disconnect_retires_remembered_and_cleanup_refs_without_new_report();
    test_usb_selection_drains_stale_records_without_idle_reschedule();
    test_usb_cleanup_retry_uses_backoff_and_completes();
    test_reconcile_uses_locked_latest_snapshot();
    puts("hog_adapter_harness_test: pass");
    return 0;
}
