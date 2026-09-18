/* SPDX-License-Identifier: MIT */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifndef ADV360_SPLIT_POSITION_STATE_BYTES
#define ADV360_SPLIT_POSITION_STATE_BYTES 16U
#endif

struct adv360_split_reconciler {
    uint8_t current[ADV360_SPLIT_POSITION_STATE_BYTES];
    uint8_t delivered[ADV360_SPLIT_POSITION_STATE_BYTES];
    uint32_t generation;
    uint32_t overflow_count;
    bool reconcile_pending;
};

struct adv360_split_position_event {
    uint32_t position;
    bool pressed;
};

static inline void adv360_split_reconciler_reset(struct adv360_split_reconciler *state) {
    memset(state, 0, sizeof(*state));
}

static inline void adv360_split_reconciler_set_current(struct adv360_split_reconciler *state,
                                                       const uint8_t current[ADV360_SPLIT_POSITION_STATE_BYTES]) {
    memcpy(state->current, current, ADV360_SPLIT_POSITION_STATE_BYTES);
}

static inline void adv360_split_reconciler_disconnect(struct adv360_split_reconciler *state) {
    state->generation++;
    memset(state->current, 0, sizeof(state->current));
    state->reconcile_pending = true;
}

static inline void adv360_split_reconciler_note_overflow(struct adv360_split_reconciler *state) {
    state->overflow_count++;
    state->reconcile_pending = true;
}

static inline uint32_t adv360_split_reconciler_generation(
    const struct adv360_split_reconciler *state) {
    return state->generation;
}

static inline uint32_t adv360_split_reconciler_overflows(
    const struct adv360_split_reconciler *state) {
    return state->overflow_count;
}

static inline bool adv360_split_reconciler_should_deliver_queued(
    const struct adv360_split_reconciler *state, uint32_t generation) {
    return generation == state->generation;
}

static inline bool adv360_split_reconciler_mark_delivered(
    struct adv360_split_reconciler *state, uint32_t position, bool pressed) {
    if (position >= ADV360_SPLIT_POSITION_STATE_BYTES * 8U) {
        return false;
    }

    uint8_t *byte = &state->delivered[position / 8U];
    uint8_t bit = (uint8_t)(1U << (position % 8U));
    bool already_pressed = (*byte & bit) != 0U;
    if (already_pressed == pressed) {
        return false;
    }

    if (pressed) {
        *byte |= bit;
    } else {
        *byte &= (uint8_t)~bit;
    }
    return true;
}

static inline bool adv360_split_reconciler_next_reconcile_event(
    const struct adv360_split_reconciler *state, uint32_t *cursor,
    struct adv360_split_position_event *event) {
    for (uint32_t position = *cursor; position < ADV360_SPLIT_POSITION_STATE_BYTES * 8U;
         position++) {
        uint8_t bit = (uint8_t)(1U << (position % 8U));
        bool current_pressed = (state->current[position / 8U] & bit) != 0U;
        bool delivered_pressed = (state->delivered[position / 8U] & bit) != 0U;
        if (current_pressed != delivered_pressed) {
            *cursor = position + 1U;
            event->position = position;
            event->pressed = current_pressed;
            return true;
        }
    }

    return false;
}
