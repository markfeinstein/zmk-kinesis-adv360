/* SPDX-License-Identifier: MIT */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef ADV360_LOCAL_INPUT_POSITION_COUNT
#define ADV360_LOCAL_INPUT_POSITION_COUNT 128U
#endif

#define ADV360_LOCAL_INPUT_STATE_BYTES ((ADV360_LOCAL_INPUT_POSITION_COUNT + 7U) / 8U)

struct adv360_local_input_stats {
    uint32_t enqueue_failures;
    uint32_t invalid_positions;
    uint32_t stale_layout_events;
    uint32_t reconciliation_passes;
    uint32_t reconciliation_events;
    int64_t last_failure_timestamp;
    int64_t last_progress_timestamp;
};

struct adv360_local_input_event {
    uint32_t generation;
    uint32_t position;
    bool pressed;
};

struct adv360_local_input_reconciler {
    uint8_t desired[ADV360_LOCAL_INPUT_STATE_BYTES];
    uint8_t delivered[ADV360_LOCAL_INPUT_STATE_BYTES];
    uint32_t generation;
    bool reconcile_pending;
    struct adv360_local_input_stats stats;
};

static inline void adv360_local_input_reconciler_reset(
    struct adv360_local_input_reconciler *state) {
    memset(state, 0, sizeof(*state));
}

static inline bool adv360_local_input_position_valid(uint32_t position) {
    return position < ADV360_LOCAL_INPUT_POSITION_COUNT;
}

static inline bool adv360_local_input_get_bit(const uint8_t bits[ADV360_LOCAL_INPUT_STATE_BYTES],
                                              uint32_t position) {
    return (bits[position / 8U] & (uint8_t)(1U << (position % 8U))) != 0U;
}

static inline void adv360_local_input_set_bit(uint8_t bits[ADV360_LOCAL_INPUT_STATE_BYTES],
                                              uint32_t position, bool pressed) {
    uint8_t *byte = &bits[position / 8U];
    uint8_t bit = (uint8_t)(1U << (position % 8U));

    if (pressed) {
        *byte |= bit;
    } else {
        *byte &= (uint8_t)~bit;
    }
}

static inline void adv360_local_input_note_invalid_position(
    struct adv360_local_input_reconciler *state, int64_t timestamp) {
    state->stats.invalid_positions++;
    state->stats.last_failure_timestamp = timestamp;
}

static inline void adv360_local_input_note_stale_layout(
    struct adv360_local_input_reconciler *state, int64_t timestamp) {
    state->stats.stale_layout_events++;
    state->stats.last_failure_timestamp = timestamp;
}

static inline void adv360_local_input_begin_layout_change(
    struct adv360_local_input_reconciler *state, int64_t timestamp) {
    state->generation++;
    memset(state->desired, 0, sizeof(state->desired));
    state->reconcile_pending = true;
    state->stats.last_progress_timestamp = timestamp;
}

static inline struct adv360_local_input_event adv360_local_input_update_desired(
    struct adv360_local_input_reconciler *state, uint32_t position, bool pressed,
    int64_t timestamp) {
    adv360_local_input_set_bit(state->desired, position, pressed);
    state->stats.last_progress_timestamp = timestamp;

    return (struct adv360_local_input_event){
        .generation = state->generation,
        .position = position,
        .pressed = pressed,
    };
}

static inline void adv360_local_input_note_enqueue_failure(
    struct adv360_local_input_reconciler *state, int64_t timestamp) {
    state->stats.enqueue_failures++;
    state->stats.last_failure_timestamp = timestamp;
    state->generation++;
    state->reconcile_pending = true;
}

static inline bool adv360_local_input_reserve_queued(
    struct adv360_local_input_reconciler *state, const struct adv360_local_input_event *event,
    int64_t timestamp) {
    if (!adv360_local_input_position_valid(event->position)) {
        adv360_local_input_note_invalid_position(state, timestamp);
        return false;
    }

    if (event->generation != state->generation) {
        state->stats.stale_layout_events++;
        state->stats.last_failure_timestamp = timestamp;
        return false;
    }

    bool delivered = adv360_local_input_get_bit(state->delivered, event->position);
    if (delivered == event->pressed) {
        return false;
    }

    adv360_local_input_set_bit(state->delivered, event->position, event->pressed);
    state->stats.last_progress_timestamp = timestamp;
    return true;
}

static inline bool adv360_local_input_start_reconciliation(
    struct adv360_local_input_reconciler *state, int64_t timestamp) {
    if (!state->reconcile_pending) {
        return false;
    }

    state->stats.reconciliation_passes++;
    state->stats.last_progress_timestamp = timestamp;
    return true;
}

static inline bool adv360_local_input_next_reconcile_event(
    struct adv360_local_input_reconciler *state, uint32_t *cursor,
    struct adv360_local_input_event *event, int64_t timestamp) {
    if (!state->reconcile_pending) {
        return false;
    }

    for (uint32_t position = *cursor; position < ADV360_LOCAL_INPUT_POSITION_COUNT; position++) {
        bool desired = adv360_local_input_get_bit(state->desired, position);
        bool delivered = adv360_local_input_get_bit(state->delivered, position);

        if (desired != delivered) {
            adv360_local_input_set_bit(state->delivered, position, desired);
            *cursor = position + 1U;
            *event = (struct adv360_local_input_event){
                .generation = state->generation,
                .position = position,
                .pressed = desired,
            };
            state->stats.reconciliation_events++;
            state->stats.last_progress_timestamp = timestamp;
            return true;
        }
    }

    state->reconcile_pending = false;
    return false;
}

static inline void adv360_local_input_stats_snapshot(
    const struct adv360_local_input_reconciler *state, struct adv360_local_input_stats *out) {
    *out = state->stats;
}
