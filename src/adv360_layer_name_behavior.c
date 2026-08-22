/*
 * Zero-parameter behavior that types the active layer index and, when present,
 * its devicetree label. Handy when the user cannot read the status LEDs.
 */

#define DT_DRV_COMPAT adv360_behavior_layer_name_report

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <drivers/behavior.h>
#include <zmk/behavior.h>
#include <zmk/keymap.h>

#include "adv360_keytype_helper.h"
#include "adv360_layer_report.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/* Must not exceed ADV360_TYPE_BUF_MAX or typed output will be silently
 * truncated inside adv360_type_text_async().  The BUILD_ASSERT below
 * catches accidental increases past the typing-thread's copy buffer. */
/* "layer=255 name=" (15) + up to 80-char layer label + null = 96 bytes max.
 * Increase if layer label length grows. */
#define ADV360_LAYER_NAME_REPORT_MAX_LEN 96
BUILD_ASSERT(ADV360_LAYER_NAME_REPORT_MAX_LEN <= ADV360_TYPE_BUF_MAX,
             "ADV360_LAYER_NAME_REPORT_MAX_LEN exceeds ADV360_TYPE_BUF_MAX; "
             "typed output would be truncated");

static int adv360_layer_name_behavior_pressed(struct zmk_behavior_binding *binding,
                                              struct zmk_behavior_binding_event event)
{
    ARG_UNUSED(binding);
    ARG_UNUSED(event);

    if (adv360_type_text_is_busy()) {
        LOG_WRN("adv360 layer report: still typing previous report; ignoring");
        return ZMK_BEHAVIOR_OPAQUE;
    }

    zmk_keymap_layer_index_t layer = zmk_keymap_highest_layer_active();
    /* zmk_keymap_highest_layer_active() returns the active layer index, while
     * zmk_keymap_layer_name() requires the stable layer id. Convert before
     * lookup; layer_name() returns NULL only for an invalid id, and unlabeled
     * layers use an empty string.
     */
    zmk_keymap_layer_id_t layer_id = zmk_keymap_layer_index_to_id(layer);
    const char *name = (layer_id == ZMK_KEYMAP_LAYER_ID_INVAL) ? NULL :
                       zmk_keymap_layer_name(layer_id);

    char buf[ADV360_LAYER_NAME_REPORT_MAX_LEN];
    int written = adv360_format_layer_report(buf, sizeof(buf), layer, name);
    if (written < 0) {
        LOG_WRN("adv360 layer-name report: snprintk failed (%d)", written);
        return ZMK_BEHAVIOR_OPAQUE;
    }
    if (written >= (int)sizeof(buf)) {
        LOG_WRN("adv360 layer-name report truncated (layer=%u name=%s); "
                "increase ADV360_LAYER_NAME_REPORT_MAX_LEN",
                layer, name ? name : "(null)");
    }
    buf[sizeof(buf) - 1] = '\0'; /* keep NUL terminator if snprintk is ever replaced */

    LOG_INF("Adv360 layer-name report: %s", buf);
    int err = adv360_type_text_async(buf);
    if (err < 0) {
        LOG_WRN("adv360 layer-name report: type_text_async failed (%d)", err);
        return ZMK_BEHAVIOR_OPAQUE;
    }
    return ZMK_BEHAVIOR_OPAQUE;
}

static int adv360_layer_name_behavior_released(struct zmk_behavior_binding *binding,
                                               struct zmk_behavior_binding_event event)
{
    ARG_UNUSED(binding);
    ARG_UNUSED(event);
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api adv360_layer_name_behavior_driver_api = {
    .binding_pressed = adv360_layer_name_behavior_pressed,
    .binding_released = adv360_layer_name_behavior_released,
    .locality = BEHAVIOR_LOCALITY_CENTRAL,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .get_parameter_metadata = zmk_behavior_get_empty_param_metadata,
#endif
};

#define ADV360_LAYER_NAME_BEHAVIOR_DEFINE(n) \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, NULL, POST_KERNEL, \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, \
                            &adv360_layer_name_behavior_driver_api);

DT_INST_FOREACH_STATUS_OKAY(ADV360_LAYER_NAME_BEHAVIOR_DEFINE)
