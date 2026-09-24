/*
 * User-facing Advantage 360 Pro firmware/version report behavior.
 *
 * Bind adv360,behavior-version-report to a key and tap it in a text editor to
 * type a concise support string. This intentionally uses ordinary HID keycode
 * events so it works without a debug console or host-side tool.
 *
 * Typing is handled by adv360_type_text_async() in adv360_keytype_helper.c,
 * which dispatches characters from a low-priority thread so the behavior
 * handler returns immediately and never blocks the ZMK event path.
 */

#define DT_DRV_COMPAT adv360_behavior_version_report

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <string.h>
#include <drivers/behavior.h>
#include <zmk/behavior.h>
#include <zmk/hog.h>
#include <zmk/physical_layouts.h>

#include "adv360_keytype_helper.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/* Report buffer size.  Must not exceed ADV360_TYPE_BUF_MAX or typed output
 * will be silently truncated inside adv360_type_text_async().  Defined as a
 * literal (not an alias) so the BUILD_ASSERT below can actually fire if
 * someone raises this value past the typing-thread's copy buffer. */
#define ADV360_REPORT_MAX_LEN 1536
BUILD_ASSERT(ADV360_REPORT_MAX_LEN <= ADV360_TYPE_BUF_MAX,
             "ADV360_REPORT_MAX_LEN exceeds ADV360_TYPE_BUF_MAX; typed output would be truncated");
/* Marker typed at the end of the report when the buffer was too small. */
#define ADV360_REPORT_TRUNC_MARKER " [TRUNCATED]"

/* Keep the report scratch buffer out of the behavior/event stack.  The buffer
 * is copied synchronously into adv360_type_text_async() before the mutex is
 * released, so the typing thread never reads this storage directly. */
static char adv360_report_buf[ADV360_REPORT_MAX_LEN];
static K_MUTEX_DEFINE(adv360_report_mutex);

/* Default (no-op) implementation used when CONFIG_ADV360_STATUS_LEDS is disabled.
 * The strong definition in adv360_status_leds.c appends the status-LED diagnostic
 * report when STATUS_LEDS is enabled.  Returns 0 (zero bytes written) here so
 * build_report() skips the diagnostic section cleanly. */
__weak int adv360_status_append_report(char *buf, size_t len)
{
    ARG_UNUSED(buf);
    ARG_UNUSED(len);
    return 0;
}

__weak int adv360_consumer_append_report(char *buf, size_t len)
{
    if (len > 0) {
        buf[0] = '\0';
    }
    return 0;
}

struct adv360_runtime_report_snapshot {
    struct zmk_hog_delivery_stats hid;
    struct zmk_physical_layout_input_stats input;
    bool hid_valid;
    bool input_valid;
};

static void adv360_capture_runtime_report_snapshot(struct adv360_runtime_report_snapshot *snapshot)
{
    memset(snapshot, 0, sizeof(*snapshot));
    snapshot->hid_valid = zmk_hog_delivery_stats_snapshot(&snapshot->hid) == 0;
    snapshot->input_valid = zmk_physical_layouts_input_stats_snapshot(&snapshot->input) == 0;
}

static int adv360_runtime_append_report(char *buf, size_t len,
                                        const struct adv360_runtime_report_snapshot *snapshot)
{
    if (!snapshot->hid_valid && !snapshot->input_valid) {
        if (len > 0) {
            buf[0] = '\0';
        }
        return 0;
    }

    return snprintk(
        buf, len,
        " hd=%u hf=%u hr=%u ho=%u hs=%u hc=%u he=%d hfm=%u hpm=%u"
        " if=%u ii=%u is=%u irp=%u ire=%u ifm=%lld ipm=%lld",
        snapshot->hid.enqueue_drops,
        snapshot->hid.notify_failures,
        snapshot->hid.notify_retries,
        snapshot->hid.notify_successes,
        snapshot->hid.stale_generation_drops,
        snapshot->hid.reconciliations,
        snapshot->hid.last_error,
        snapshot->hid.last_failure_uptime_ms,
        snapshot->hid.last_progress_uptime_ms,
        snapshot->input.enqueue_failures,
        snapshot->input.invalid_positions,
        snapshot->input.stale_layout_events,
        snapshot->input.reconciliation_passes,
        snapshot->input.reconciliation_events,
        (long long)snapshot->input.last_failure_timestamp,
        (long long)snapshot->input.last_progress_timestamp);
}

/* Convert an snprintk() return value to the number of bytes written into
 * the buffer: negative errors become 0, and a full-buffer result is capped
 * at len-1 (the null terminator is excluded from the offset).
 * Defined unconditionally so the call site compiles even when
 * CONFIG_ADV360_VERSION_REPORT_DIAGNOSTICS is disabled; the compiler removes
 * the static inline when it is unreachable. */
static inline size_t adv360_snprintk_used(int written, size_t len)
{
    if (written < 0) {
        return 0;
    }
    if ((size_t)written >= len) {
        return len > 0 ? len - 1 : 0;
    }
    return (size_t)written;
}

/* Overflow sentinel: build_report() returns (int)len when the formatted output
 * did not fit completely.  Using a named helper instead of an open-coded
 * comparison prevents accidentally writing > instead of >= at call sites. */
static inline bool adv360_report_overflowed(int written, size_t buf_len)
{
    return written >= (int)buf_len;
}

#ifdef ADV360_VERSION_BEHAVIOR_TEST
#define ADV360_VERSION_BEHAVIOR_LOCAL
#else
#define ADV360_VERSION_BEHAVIOR_LOCAL static
#endif

ADV360_VERSION_BEHAVIOR_LOCAL int build_report(char *buf, size_t len)
{
    struct adv360_runtime_report_snapshot runtime_snapshot;
    adv360_capture_runtime_report_snapshot(&runtime_snapshot);

    const char *version = CONFIG_ADV360_VERSION_STRING;
    const char *git_sha = CONFIG_ADV360_VERSION_GIT_SHA;

    if (version[0] == '\0') {
        version = "unknown";
    }
    if (git_sha[0] == '\0') {
        git_sha = "unknown";
    }

    int written = snprintk(
        buf, len,
        "ADV360 zmk-kinesis-adv360 version=%s git=%s side=%s "
        "zmk=%s zephyr=%s helpers=%s patches=%s "
        "leds=%s firmware-id=%s studio=%s behavior-metadata=%s",
        version,
        git_sha,
        CONFIG_ADV360_FIRMWARE_SIDE,
        CONFIG_ADV360_UPSTREAM_ZMK_REV,
        CONFIG_ADV360_UPSTREAM_ZEPHYR_REV,
        CONFIG_ADV360_UPSTREAM_HELPERS_REV,
        CONFIG_ADV360_PATCH_METADATA,
        adv360_yes_no(IS_ENABLED(CONFIG_ADV360_STATUS_LEDS)),
        adv360_yes_no(IS_ENABLED(CONFIG_ADV360_FIRMWARE_ID)),
        adv360_yes_no(IS_ENABLED(CONFIG_ZMK_STUDIO)),
        adv360_yes_no(IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)));

    if (written < 0) {
        return written;
    }
    /* Track whether the header itself overflowed.  snprintk returns the number
     * of chars the full output would need; >= len means the buffer was too
     * small and the content was cut. */
    bool truncated = (written >= (int)len);
    if (truncated) {
        LOG_WRN("adv360 version report header truncated (%d chars needed, %zu available)",
                written, len);
    }

    if (!IS_ENABLED(CONFIG_ADV360_VERSION_REPORT_DIAGNOSTICS) || truncated) {
        /* Signal overflow to the caller by returning exactly len so the caller
         * can distinguish truncation (>= len) from a normal result (< len).
         * Also skip the diagnostic append when the header already overflowed:
         * adv360_snprintk_used() would return len-1, leaving a 1-byte buffer
         * for adv360_status_append_report() which would write nothing useful. */
        return truncated ? (int)len : written;
    }

    size_t used = adv360_snprintk_used(written, len);
    int diag_written = adv360_status_append_report(buf + used, len - used);
    if (diag_written < 0) {
        LOG_WRN("adv360 version report: adv360_status_append_report returned %d; "
                "skipping diagnostics",
                diag_written);
        return truncated ? (int)len : (int)used;
    }

    truncated = truncated || (diag_written >= (int)(len - used));
    if (truncated) {
        return (int)len;
    }

    used += (size_t)diag_written;
    int runtime_written = adv360_runtime_append_report(buf + used, len - used, &runtime_snapshot);
    if (runtime_written < 0) {
        LOG_WRN("adv360 version report: runtime diagnostics returned %d; skipping",
                runtime_written);
        return (int)used;
    }
    truncated = runtime_written >= (int)(len - used);
    if (truncated) {
        return (int)len;
    }

    used += (size_t)runtime_written;
    int consumer_written = adv360_consumer_append_report(buf + used, len - used);
    if (consumer_written < 0) {
        LOG_WRN("adv360 version report: consumer diagnostics returned %d; skipping",
                consumer_written);
        return (int)used;
    }
    truncated = consumer_written >= (int)(len - used);
    return truncated ? (int)len : (int)(used + (size_t)consumer_written);
}

static int adv360_version_behavior_pressed(struct zmk_behavior_binding *binding,
                                           struct zmk_behavior_binding_event event)
{
    ARG_UNUSED(binding);
    ARG_UNUSED(event);

    if (adv360_type_text_is_busy()) {
        LOG_WRN("adv360 version report: still typing previous report; ignoring");
        return ZMK_BEHAVIOR_OPAQUE;
    }

    if (k_mutex_lock(&adv360_report_mutex, K_NO_WAIT) != 0) {
        LOG_WRN("adv360 version report: report generation already in progress; ignoring");
        return ZMK_BEHAVIOR_OPAQUE;
    }

    char *report = adv360_report_buf;
    int written = build_report(report, ADV360_REPORT_MAX_LEN);
    if (written < 0) {
        LOG_WRN("adv360 version report: build_report failed (%d)", written);
        k_mutex_unlock(&adv360_report_mutex);
        return ZMK_BEHAVIOR_OPAQUE;
    }

    /* build_report() returns ADV360_REPORT_MAX_LEN on overflow, and always
     * < ADV360_REPORT_MAX_LEN when the content fit completely. */
    if (adv360_report_overflowed(written, ADV360_REPORT_MAX_LEN)) {
        static const char marker[] = ADV360_REPORT_TRUNC_MARKER;
        const size_t marker_len = sizeof(marker) - 1;
        const size_t copy_at = ADV360_REPORT_MAX_LEN - 1 - marker_len;
        memcpy(report + copy_at, marker, marker_len);
        LOG_WRN("adv360 version report truncated; typed output ends with \"%s\"", marker);
    }
    report[ADV360_REPORT_MAX_LEN - 1] = '\0';

    LOG_INF("Scheduling Advantage 360 firmware report (%d chars)", written);
    int err = adv360_type_text_async(report);
    k_mutex_unlock(&adv360_report_mutex);
    if (err < 0) {
        LOG_WRN("adv360 version report: type_text_async failed (%d)", err);
        return ZMK_BEHAVIOR_OPAQUE;
    }
    return ZMK_BEHAVIOR_OPAQUE;
}

static int adv360_version_behavior_released(struct zmk_behavior_binding *binding,
                                            struct zmk_behavior_binding_event event)
{
    ARG_UNUSED(binding);
    ARG_UNUSED(event);
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api adv360_version_behavior_driver_api = {
    .binding_pressed = adv360_version_behavior_pressed,
    .binding_released = adv360_version_behavior_released,
    .locality = BEHAVIOR_LOCALITY_CENTRAL,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .get_parameter_metadata = zmk_behavior_get_empty_param_metadata,
#endif
};

#define ADV360_VERSION_BEHAVIOR_DEFINE(n) \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, NULL, POST_KERNEL, \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, \
                            &adv360_version_behavior_driver_api);

DT_INST_FOREACH_STATUS_OKAY(ADV360_VERSION_BEHAVIOR_DEFINE)
