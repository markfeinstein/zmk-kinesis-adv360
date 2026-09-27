/* SPDX-License-Identifier: MIT */

#include <usb_hid_lifetime_common.h>

#ifndef ADV360_USB_HID_SOURCE
#error "ADV360_USB_HID_SOURCE must point at the patched ZMK app/src/usb_hid.c"
#endif

void (*stub_sem_take_before_result_hook)(void);
void (*stub_sem_take_after_acquire_hook)(void);
static void (*stub_write_before_capture_hook)(void);

static struct device stub_device;
static enum usb_dc_status_code stub_usb_status;
static struct zmk_hid_keyboard_report stub_keyboard_report;
static zmk_hid_boot_report_t stub_boot_report;
static struct zmk_hid_consumer_report stub_consumer_report;
static struct zmk_hid_mouse_report stub_mouse_report;

struct write_record {
    const uint8_t *ptr;
    uint8_t data[CONFIG_HID_INTERRUPT_EP_MPS];
    size_t len;
};

static struct write_record writes[32];
static size_t write_count;
static int stub_write_result;
static bool stub_write_complete_during_call;
static bool stub_write_reset_during_call;
static int wakeup_requests;

#include ADV360_USB_HID_SOURCE

struct zmk_hid_keyboard_report *zmk_hid_get_keyboard_report(void) { return &stub_keyboard_report; }
zmk_hid_boot_report_t *zmk_hid_get_boot_report(void) { return &stub_boot_report; }
struct zmk_hid_consumer_report *zmk_hid_get_consumer_report(void) { return &stub_consumer_report; }
struct zmk_hid_mouse_report *zmk_hid_get_mouse_report(void) { return &stub_mouse_report; }
enum usb_dc_status_code zmk_usb_get_status(void) { return stub_usb_status; }
int usb_wakeup_request(void) {
    wakeup_requests++;
    return 0;
}
const struct device *device_get_binding(const char *name) {
    ARG_UNUSED(name);
    return &stub_device;
}
void usb_hid_register_device(const struct device *dev, const uint8_t *desc, size_t size,
                             const struct hid_ops *ops) {
    ARG_UNUSED(dev);
    ARG_UNUSED(desc);
    ARG_UNUSED(size);
    ARG_UNUSED(ops);
}
int usb_hid_set_proto_code(const struct device *dev, uint8_t proto_code) {
    ARG_UNUSED(dev);
    ARG_UNUSED(proto_code);
    return 0;
}
int usb_hid_init(const struct device *dev) {
    ARG_UNUSED(dev);
    return 0;
}

int hid_int_ep_write(const struct device *dev, const uint8_t *data, uint32_t data_len,
                     uint32_t *bytes_ret) {
    ARG_UNUSED(bytes_ret);
    assert(dev == hid_dev || hid_dev == NULL || dev == &stub_device);
    assert(write_count < (sizeof(writes) / sizeof(writes[0])));
    assert(data_len <= CONFIG_HID_INTERRUPT_EP_MPS);

    if (stub_write_before_capture_hook != NULL) {
        void (*hook)(void) = stub_write_before_capture_hook;
        stub_write_before_capture_hook = NULL;
        hook();
    }

    writes[write_count].ptr = data;
    writes[write_count].len = data_len;
    memcpy(writes[write_count].data, data, data_len);
    write_count++;

    if (stub_write_reset_during_call) {
        stub_write_reset_during_call = false;
        stub_usb_status = USB_DC_RESET;
        zmk_usb_hid_handle_usb_status(USB_DC_RESET, false);
    }
    if (stub_write_complete_during_call) {
        stub_write_complete_during_call = false;
        in_ready_cb(dev);
    }

    return stub_write_result;
}

static void complete_in_ready(void) { in_ready_cb(&stub_device); }

static void configure_usb(void) {
    stub_usb_status = USB_DC_CONFIGURED;
    zmk_usb_hid_handle_usb_status(USB_DC_CONFIGURED, true);
    hid_sem.next_result = 0;
}

static void reset_harness(void) {
    memset(&stub_keyboard_report, 0, sizeof(stub_keyboard_report));
    memset(&stub_boot_report, 0, sizeof(stub_boot_report));
    memset(&stub_consumer_report, 0, sizeof(stub_consumer_report));
    memset(&stub_mouse_report, 0, sizeof(stub_mouse_report));
    memset(writes, 0, sizeof(writes));
    write_count = 0;
    stub_write_result = 0;
    stub_write_complete_during_call = false;
    stub_write_reset_during_call = false;
    stub_write_before_capture_hook = NULL;
    wakeup_requests = 0;
    stub_sem_take_before_result_hook = NULL;
    stub_sem_take_after_acquire_hook = NULL;

    hid_sem.count = 0;
    hid_sem.limit = 1;
    hid_sem.next_result = 0;
    hid_sem.take_count = 0;
    hid_sem.give_count = 0;
    hid_sem.reset_count = 0;
    hid_transfer_submit_mutex.locked = false;
    hid_transfer_submit_mutex.lock_count = 0;
    hid_transfer_submit_mutex.unlock_count = 0;
    hid_transfer_submit_mutex.blocked_count = 0;
    hid_transfer_in_flight = false;
    hid_transfer_configured = false;
    hid_transfer_len = 0;
    hid_transfer_generation = 0;
    hid_transfer_owner_generation = 0;
#if IS_ENABLED(CONFIG_ZMK_USB_BOOT)
    hid_protocol = HID_PROTOCOL_REPORT;
#endif

    stub_keyboard_report.report_id = ZMK_HID_REPORT_ID_KEYBOARD;
    stub_consumer_report.report_id = ZMK_HID_REPORT_ID_CONSUMER;
    stub_mouse_report.report_id = ZMK_HID_REPORT_ID_MOUSE;
    stub_boot_report.report_id = ZMK_HID_REPORT_ID_KEYBOARD;

    configure_usb();
}

static void test_delayed_completion_uses_stable_snapshot(void) {
    reset_harness();
    stub_keyboard_report.keys[0] = 0x20; /* NKRO bitmap bit for usage 5. */

    assert(zmk_usb_hid_send_keyboard_report() == 0);
    assert(write_count == 1);
    assert(writes[0].ptr != (const uint8_t *)&stub_keyboard_report);
    assert(writes[0].data[3] == 0x20);
    assert(hid_sem.count == 0);

    stub_keyboard_report.keys[0] = 0x00;
    assert(writes[0].ptr[3] == 0x20);
    complete_in_ready();
    assert(hid_sem.count == 1);
}

static void mutate_global_then_complete_active(void) {
    stub_keyboard_report.keys[0] = 0x40;
    complete_in_ready();
}

static void test_snapshot_occurs_before_same_generation_wait(void) {
    reset_harness();
    stub_keyboard_report.keys[0] = 0x10;
    assert(zmk_usb_hid_send_keyboard_report() == 0);
    assert(hid_sem.count == 0);

    stub_keyboard_report.keys[0] = 0x20;
    stub_sem_take_before_result_hook = mutate_global_then_complete_active;
    assert(zmk_usb_hid_send_keyboard_report() == 0);
    assert(write_count == 2);
    assert(writes[1].data[3] == 0x20);
    assert(stub_keyboard_report.keys[0] == 0x40);
    complete_in_ready();
}

static void test_timeout_does_not_write_or_give(void) {
    reset_harness();
    stub_keyboard_report.keys[0] = 0x10;
    assert(zmk_usb_hid_send_keyboard_report() == 0);
    assert(hid_sem.count == 0);

    int gives = hid_sem.give_count;
    hid_sem.next_result = -EAGAIN;
    stub_keyboard_report.keys[0] = 0x20;
    assert(zmk_usb_hid_send_keyboard_report() == -EAGAIN);
    assert(write_count == 1);
    assert(hid_sem.give_count == gives);
    assert(hid_sem.count == 0);

    complete_in_ready();
    assert(hid_sem.count == 1);
}

static void test_sync_write_failure_releases_owned_slot_once(void) {
    reset_harness();
    stub_write_result = -EIO;

    assert(zmk_usb_hid_send_keyboard_report() == -EIO);
    assert(write_count == 1);
    assert(hid_sem.count == 1);
    assert(!hid_transfer_in_flight);

    int gives = hid_sem.give_count;
    complete_in_ready();
    assert(hid_sem.give_count == gives);
    assert(hid_sem.count == 1);
}

static void test_successful_completion_releases_slot(void) {
    reset_harness();

    assert(zmk_usb_hid_send_keyboard_report() == 0);
    assert(hid_sem.count == 0);
    assert(hid_transfer_in_flight);
    complete_in_ready();
    assert(!hid_transfer_in_flight);
    assert(hid_sem.count == 1);
}

static void reset_configure_and_mutate_global(void) {
    stub_keyboard_report.keys[0] = 0x40;
    stub_usb_status = USB_DC_RESET;
    zmk_usb_hid_handle_usb_status(USB_DC_RESET, false);
    configure_usb();
}

static void test_reset_configure_during_prewait_drops_old_snapshot(void) {
    reset_harness();
    stub_keyboard_report.keys[0] = 0x10;
    assert(zmk_usb_hid_send_keyboard_report() == 0);
    assert(hid_sem.count == 0);

    stub_keyboard_report.keys[0] = 0x20;
    stub_sem_take_before_result_hook = reset_configure_and_mutate_global;
    assert(zmk_usb_hid_send_keyboard_report() == -ENODEV);
    assert(write_count == 1);

    assert(zmk_usb_hid_send_keyboard_report() == 0);
    assert(write_count == 2);
    assert(writes[1].data[3] == 0x40);
    complete_in_ready();
}

static void test_reset_disconnect_reconnect_and_late_callbacks(void) {
    reset_harness();

    /* The pinned Zephyr/nRF reset and disconnect paths abort/disarm endpoint
     * transfers before ZMK receives the lifecycle status. Aborted transfers do
     * not issue the normal HID IN-ready callback, so stale callbacks are only
     * modeled at allowed boundaries before a fresh transfer is submitted.
     */
    assert(zmk_usb_hid_send_keyboard_report() == 0);
    assert(hid_sem.count == 0);
    stub_usb_status = USB_DC_RESET;
    zmk_usb_hid_handle_usb_status(USB_DC_RESET, false);
    assert(!hid_transfer_in_flight);
    assert(hid_sem.count == 1);

    int gives = hid_sem.give_count;
    complete_in_ready();
    assert(hid_sem.give_count == gives);

    configure_usb();
    complete_in_ready();
    assert(hid_sem.count == 1);

    stub_keyboard_report.keys[0] = 0x20;
    assert(zmk_usb_hid_send_keyboard_report() == 0);
    assert(write_count == 2);
    assert(writes[1].data[3] == 0x20);
    complete_in_ready();

    assert(zmk_usb_hid_send_keyboard_report() == 0);
    stub_usb_status = USB_DC_DISCONNECTED;
    zmk_usb_hid_handle_usb_status(USB_DC_DISCONNECTED, false);
    complete_in_ready();
    assert(hid_sem.count == 1);
    configure_usb();
    assert(hid_sem.count == 1);
}

static void reset_after_acquire(void) {
    stub_usb_status = USB_DC_RESET;
    zmk_usb_hid_handle_usb_status(USB_DC_RESET, false);
}

static void complete_active_before_wait_result(void) { complete_in_ready(); }

static void test_reset_after_take_before_publication_does_not_write(void) {
    reset_harness();
    stub_keyboard_report.keys[0] = 0x10;
    assert(zmk_usb_hid_send_keyboard_report() == 0);

    stub_keyboard_report.keys[0] = 0x20;
    stub_sem_take_before_result_hook = complete_active_before_wait_result;
    stub_sem_take_after_acquire_hook = reset_after_acquire;
    assert(zmk_usb_hid_send_keyboard_report() == -ENODEV);
    assert(write_count == 1);
    assert(hid_sem.count == 1);
    configure_usb();
    assert(hid_sem.count == 1);
}

static void reset_attempt_while_submission_gate_is_held(void) {
    uint32_t generation = hid_transfer_generation;
    assert(hid_transfer_submit_mutex.locked);
    stub_usb_status = USB_DC_RESET;
    zmk_usb_hid_handle_usb_status(USB_DC_RESET, false);
    assert(hid_transfer_generation == generation);
    assert(hid_transfer_in_flight);
    assert(hid_transfer_submit_mutex.blocked_count >= 1);
}

static void test_reset_between_publication_and_write_is_serialized(void) {
    reset_harness();
    stub_keyboard_report.keys[0] = 0x20;
    stub_write_before_capture_hook = reset_attempt_while_submission_gate_is_held;

    assert(zmk_usb_hid_send_keyboard_report() == 0);
    assert(write_count == 1);
    assert(writes[0].data[3] == 0x20);
    assert(hid_transfer_in_flight);
    assert(hid_sem.count == 0);

    stub_usb_status = USB_DC_RESET;
    zmk_usb_hid_handle_usb_status(USB_DC_RESET, false);
    assert(!hid_transfer_in_flight);
    assert(hid_sem.count == 1);
    configure_usb();

    stub_keyboard_report.keys[0] = 0x40;
    assert(zmk_usb_hid_send_keyboard_report() == 0);
    assert(write_count == 2);
    assert(writes[1].data[3] == 0x40);
    complete_in_ready();
}

static void test_reset_and_completion_during_write_return_safely(void) {
    reset_harness();
    stub_write_reset_during_call = true;
    assert(zmk_usb_hid_send_keyboard_report() == 0);
    assert(write_count == 1);
    assert(hid_transfer_in_flight);
    assert(hid_transfer_submit_mutex.blocked_count == 1);
    assert(hid_sem.count == 0);

    stub_usb_status = USB_DC_RESET;
    zmk_usb_hid_handle_usb_status(USB_DC_RESET, false);
    assert(!hid_transfer_in_flight);
    assert(hid_sem.count == 1);
    configure_usb();

    reset_harness();
    stub_write_complete_during_call = true;
    assert(zmk_usb_hid_send_keyboard_report() == 0);
    assert(write_count == 1);
    assert(!hid_transfer_in_flight);
    assert(hid_sem.count == 1);
}

static void test_keyboard_modifier_and_tap_ordering(void) {
    reset_harness();
    stub_keyboard_report.modifiers = 0x02;
    stub_keyboard_report.keys[0] = 0x20;
    assert(zmk_usb_hid_send_keyboard_report() == 0);
    complete_in_ready();

    stub_keyboard_report.modifiers = 0x00;
    stub_keyboard_report.keys[0] = 0x00;
    assert(zmk_usb_hid_send_keyboard_report() == 0);
    complete_in_ready();

    assert(write_count == 2);
    assert(writes[0].data[1] == 0x02);
    assert(writes[0].data[3] == 0x20);
    assert(writes[1].data[1] == 0x00);
    assert(writes[1].data[3] == 0x00);
}

static void test_consumer_mouse_and_boot_protocol_guards(void) {
    reset_harness();
    stub_consumer_report.usage[0] = 0x34;
    assert(zmk_usb_hid_send_consumer_report() == 0);
    complete_in_ready();
    assert(writes[0].data[0] == ZMK_HID_REPORT_ID_CONSUMER);
    assert(writes[0].data[1] == 0x34);

    stub_mouse_report.buttons = 0x01;
    stub_mouse_report.x = 12;
    assert(zmk_usb_hid_send_mouse_report() == 0);
    complete_in_ready();
    assert(writes[1].data[0] == ZMK_HID_REPORT_ID_MOUSE);
    assert(writes[1].data[1] == 0x01);

    zmk_usb_hid_set_protocol(HID_PROTOCOL_BOOT);
    assert(zmk_usb_hid_send_consumer_report() == -ENOTSUP);
    assert(zmk_usb_hid_send_mouse_report() == -ENOTSUP);
    stub_boot_report.keys[0] = 0x20;
    assert(zmk_usb_hid_send_keyboard_report() == 0);
    complete_in_ready();
    assert(writes[2].len == sizeof(stub_boot_report));
    assert(writes[2].data[3] == 0x20);
}

static void test_suspend_wakeup_does_not_consume_sender_slot(void) {
    reset_harness();
    stub_usb_status = USB_DC_SUSPEND;
    assert(zmk_usb_hid_send_keyboard_report() == 0);
    assert(wakeup_requests == 1);
    assert(write_count == 0);
    assert(hid_sem.count == 1);
}

int main(void) {
    test_delayed_completion_uses_stable_snapshot();
    test_snapshot_occurs_before_same_generation_wait();
    test_timeout_does_not_write_or_give();
    test_sync_write_failure_releases_owned_slot_once();
    test_successful_completion_releases_slot();
    test_reset_configure_during_prewait_drops_old_snapshot();
    test_reset_disconnect_reconnect_and_late_callbacks();
    test_reset_after_take_before_publication_does_not_write();
    test_reset_between_publication_and_write_is_serialized();
    test_reset_and_completion_during_write_return_safely();
    test_keyboard_modifier_and_tap_ordering();
    test_consumer_mouse_and_boot_protocol_guards();
    test_suspend_wakeup_does_not_consume_sender_slot();
    puts("usb_hid_lifetime_test: pass");
    return 0;
}
