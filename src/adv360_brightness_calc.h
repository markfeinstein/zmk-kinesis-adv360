/* Internal pure helpers for Advantage 360 brightness behavior. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/sys/util.h>
#include <dt-bindings/zmk/adv360_brightness.h>

struct adv360_brightness_calc_result {
    uint8_t target;
    bool set_zero;
    bool set_out_of_range;
};

static inline struct adv360_brightness_calc_result
adv360_brightness_calc(uint32_t op, uint8_t current, int step)
{
    struct adv360_brightness_calc_result result = {0};

    if (op == ADV360_BRT_DOWN) {
        result.target = (uint8_t)CLAMP((int)current - step, 1, 100);
    } else if (op == ADV360_BRT_UP) {
        result.target = (uint8_t)CLAMP((int)current + step, 1, 100);
    } else {
        uint32_t op_clamped = CLAMP(op, 2U, ADV360_BRT_SET(100U));
        int raw = (int)op_clamped - 2;
        result.set_out_of_range = (op != op_clamped);
        result.set_zero = (raw == 0);
        result.target = (uint8_t)CLAMP(raw, 1, 100);
    }

    return result;
}
