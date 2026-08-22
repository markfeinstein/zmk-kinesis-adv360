#define DT_DRV_COMPAT adv360_behavior_brightness

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>

#include <errno.h>
#include <string.h>

#include <zephyr/sys/util.h>

#include <drivers/behavior.h>

#include <zmk/behavior.h>

#include <dt-bindings/zmk/adv360_brightness.h>
#include "adv360_brightness_calc.h"
#include "adv360_split_sync.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);
#include "adv360_log_utils.h"

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
static const struct behavior_parameter_value_metadata adv360_brightness_param1_values[] = {
    {
        .display_name = "Brightness Down",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = ADV360_BRT_DOWN,
    },
    {
        .display_name = "Brightness Up",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = ADV360_BRT_UP,
    },
    {
        .display_name = "Set Brightness Percent",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_RANGE,
        .range = {.min = ADV360_BRT_SET(1), .max = ADV360_BRT_SET(100)},
    },
};

static const struct behavior_parameter_metadata_set adv360_brightness_metadata_sets[] = {
    {
        .param1_values_len = ARRAY_SIZE(adv360_brightness_param1_values),
        .param1_values = adv360_brightness_param1_values,
    },
};

static const struct behavior_parameter_metadata adv360_brightness_metadata = {
    .sets_len = ARRAY_SIZE(adv360_brightness_metadata_sets),
    .sets = adv360_brightness_metadata_sets,
};
#endif

/* Parameter encoding: see dt-bindings/zmk/adv360_brightness.h */

#define ADV360_BRIGHTNESS_SAVE_STACK_SIZE      2048
#define ADV360_BRIGHTNESS_SAVE_THREAD_PRIORITY 10

static struct k_work_delayable brightness_save_work;
K_SEM_DEFINE(adv360_brightness_save_sem, 0, 1);

static void adv360_brightness_save_thread_fn(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);

    while (true) {
        k_sem_take(&adv360_brightness_save_sem, K_FOREVER);
        uint8_t value = adv360_status_leds_get_brightness();
        int err = settings_save_one("adv360/brightness", &value, sizeof(value));
        if (err) {
            LOG_WRN("adv360 brightness settings_save_one failed: %d", err);
        } else {
            ADV360_STATUS_DBG("adv360 brightness persisted: %u", value);
        }
    }
}

K_THREAD_DEFINE(adv360_brightness_save_thread, ADV360_BRIGHTNESS_SAVE_STACK_SIZE,
                adv360_brightness_save_thread_fn, NULL, NULL, NULL,
                ADV360_BRIGHTNESS_SAVE_THREAD_PRIORITY, 0, 0);

static void adv360_brightness_save_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);
    /* Keep the system workqueue handler tiny: flash/settings writes can be slow
     * when NVS needs garbage collection, so the dedicated save thread does the
     * blocking work after this debounce timer fires. */
    k_sem_give(&adv360_brightness_save_sem);
}

static void adv360_brightness_schedule_save(void)
{
    /* Debounce rapid steps so we do not flog NVS. */
    /* 750 ms: long enough to coalesce a full brightness sweep without
     * noticeable save latency after the last step. */
    k_work_reschedule(&brightness_save_work, K_MSEC(750));
}

static int adv360_brightness_apply(uint8_t value)
{
    uint8_t before = adv360_status_leds_get_brightness();
    int err = adv360_status_leds_set_brightness(value);
    if (err < 0) {
        return err;
    }
    if (adv360_status_leds_get_brightness() != before) {
        adv360_brightness_schedule_save();
    }
    return 0;
}

static int adv360_brightness_settings_set(const char *name, size_t len_rd,
                                          settings_read_cb read_cb, void *cb_arg)
{
    ARG_UNUSED(len_rd);
    if (strcmp(name, "brightness") != 0) {
        return -ENOENT;
    }
    uint8_t value = 0;
    ssize_t n = read_cb(cb_arg, &value, sizeof(value));
    if (n != sizeof(value)) {
        return n < 0 ? (int)n : -EINVAL;
    }
    adv360_status_leds_load_brightness(value);
    return 0;
}

/* Settings subtree for this module.  All keys live under "adv360/" to avoid
 * collisions with other ZMK modules.  The h_set callback handles only
 * "brightness" and returns -ENOENT for any future key it does not yet
 * recognise, which is the correct Zephyr settings pattern for forward
 * compatibility as new keys are added under the same subtree. */
static struct settings_handler adv360_settings_handler = {
    .name  = "adv360",
    .h_set = adv360_brightness_settings_set,
};

static int adv360_brightness_behavior_pressed(struct zmk_behavior_binding *binding,
                                              struct zmk_behavior_binding_event event)
{
    uint32_t op   = binding->param1;
    ARG_UNUSED(event);
    uint8_t current = adv360_status_leds_get_brightness();
    int step      = CONFIG_ADV360_BRIGHTNESS_STEP_PERCENT;
    struct adv360_brightness_calc_result calc = adv360_brightness_calc(op, current, step);
    if (calc.set_out_of_range) {
        LOG_WRN_ONCE("adv360 brightness: ADV360_BRT_SET param out of range "
                     "(max 100%%); clamping");
    }
    if (calc.set_zero) {
        LOG_WRN_ONCE("adv360 brightness: ADV360_BRT_SET(0) is not valid "
                     "(minimum is 1%%); using 1%%");
    }
    int err = adv360_brightness_apply(calc.target);
    if (err < 0) {
        LOG_WRN("adv360 brightness apply failed: %d", err);
    }
    return ZMK_BEHAVIOR_OPAQUE;
}

static int adv360_brightness_behavior_released(struct zmk_behavior_binding *binding,
                                               struct zmk_behavior_binding_event event)
{
    ARG_UNUSED(binding);
    ARG_UNUSED(event);
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api adv360_brightness_behavior_driver_api = {
    .binding_pressed  = adv360_brightness_behavior_pressed,
    .binding_released = adv360_brightness_behavior_released,
    .locality         = BEHAVIOR_LOCALITY_GLOBAL,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .parameter_metadata = &adv360_brightness_metadata,
#endif
};

#define ADV360_BRIGHTNESS_BEHAVIOR_DEFINE(n) \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, NULL, POST_KERNEL, \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, \
                            &adv360_brightness_behavior_driver_api);

DT_INST_FOREACH_STATUS_OKAY(ADV360_BRIGHTNESS_BEHAVIOR_DEFINE)

static int adv360_brightness_init(void)
{
    k_work_init_delayable(&brightness_save_work, adv360_brightness_save_work_handler);

    /* Ensure the settings subsystem is initialized before we register our
     * handler, so this module's persisted brightness loads regardless of init
     * ordering.  settings_subsys_init() is idempotent: in normal BLE builds
     * bt_enable() (CONFIG_ZMK_BLE_INIT_PRIORITY 50) already initialized
     * settings, so this is a no-op at our priority (98).  It governs only this
     * module's own handler/load and is not intended to protect other modules'
     * dynamically-registered handlers. */
    int init_err = settings_subsys_init();
    if (init_err) {
        LOG_WRN("adv360 settings_subsys_init failed: %d", init_err);
        return 0;
    }

    int err = settings_register(&adv360_settings_handler);
    if (err && err != -EEXIST) {
        LOG_WRN("adv360 settings_register failed: %d", err);
        return 0;
    }

    int load_err = settings_load_subtree("adv360");
    if (load_err < 0) {
        LOG_WRN("adv360 settings_load_subtree failed: %d", load_err);
    }
    return 0;
}

/* See ADV360_BRIGHTNESS_INIT_PRIORITY in adv360_split_sync.h for ordering
 * rationale relative to adv360_status_leds_init. */
SYS_INIT(adv360_brightness_init, APPLICATION, ADV360_BRIGHTNESS_INIT_PRIORITY);
