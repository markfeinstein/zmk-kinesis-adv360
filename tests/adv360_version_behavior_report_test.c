/* SPDX-License-Identifier: MIT */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include <adv360_version_behavior_common.h>
#include "../src/adv360_keytype_helper.h"

int build_report(char *buf, size_t len);

int zmk_hog_delivery_stats_snapshot(struct zmk_hog_delivery_stats *out) {
    *out = (struct zmk_hog_delivery_stats){
        .enqueue_drops = UINT32_MAX,
        .notify_failures = UINT32_MAX,
        .notify_retries = UINT32_MAX,
        .notify_successes = UINT32_MAX,
        .stale_generation_drops = UINT32_MAX,
        .reconciliations = UINT32_MAX,
        .last_error = -2147483647,
        .last_failure_uptime_ms = UINT32_MAX,
        .last_progress_uptime_ms = UINT32_MAX,
    };
    return 0;
}

int zmk_physical_layouts_input_stats_snapshot(struct zmk_physical_layout_input_stats *out) {
    *out = (struct zmk_physical_layout_input_stats){
        .enqueue_failures = UINT32_MAX,
        .invalid_positions = UINT32_MAX,
        .stale_layout_events = UINT32_MAX,
        .reconciliation_passes = UINT32_MAX,
        .reconciliation_events = UINT32_MAX,
        .last_failure_timestamp = INT64_MIN,
        .last_progress_timestamp = INT64_MAX,
    };
    return 0;
}

int adv360_status_append_report(char *buf, size_t len) {
    return snprintf(
        buf, len,
        " status: side=left role=central leds=on usb=connected ble=profile-4 bonded=yes "
        "battery-left=100 battery-right=100 queue=4294967295 mirror=4294967295 "
        "lockup=uptime:4294967295,last_radio_reset:4294967295,asserts:4294967295," 
        "reboots:4294967295,reason:hardware-watchdog,central-diag:prepare-pipeline-abort "
        "split=rx:4294967295,tx:4294967295,drop:4294967295,stale:4294967295");
}

int adv360_consumer_append_report(char *buf, size_t len) {
    return snprintf(
        buf, len,
        " consumer: press=4294967295 release=4294967295 queue=4294967295 "
        "overflow=4294967295 stale=4294967295 reconcile=4294967295 "
        "last=0xffffffffffffffff route=ble-profile-4 endpoint=notify");
}

static void test_worst_case_report_fits_type_buffer(void) {
    char report[ADV360_TYPE_BUF_MAX];
    int written = build_report(report, sizeof(report));

    assert(written > 0);
    assert(written < (int)sizeof(report));
    assert(strstr(report, "ADV360 zmk-kinesis-adv360 version=" CONFIG_ADV360_VERSION_STRING) != NULL);
    assert(strstr(report, "git=" CONFIG_ADV360_VERSION_GIT_SHA) != NULL);
    assert(strstr(report, "zmk=" CONFIG_ADV360_UPSTREAM_ZMK_REV) != NULL);
    assert(strstr(report, "zephyr=" CONFIG_ADV360_UPSTREAM_ZEPHYR_REV) != NULL);
    assert(strstr(report, "helpers=" CONFIG_ADV360_UPSTREAM_HELPERS_REV) != NULL);
    assert(strstr(report, "status: side=left") != NULL);
    assert(strstr(report, "hd=4294967295") != NULL);
    assert(strstr(report, "if=4294967295") != NULL);
    assert(strstr(report, "consumer: press=4294967295") != NULL);
    assert(strstr(report, "[TRUNCATED]") == NULL);
}

int main(void) {
    test_worst_case_report_fits_type_buffer();
    puts("adv360_version_behavior_report_test: pass");
    return 0;
}
