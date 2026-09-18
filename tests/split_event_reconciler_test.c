/* SPDX-License-Identifier: MIT */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include <adv360/split_event_reconciler.h>

struct delivered_event {
    uint32_t position;
    bool pressed;
};

static struct delivered_event delivered[64];
static size_t delivered_count;

static void reset_delivered(void) { delivered_count = 0; }

static void emit(uint32_t position, bool pressed) {
    assert(delivered_count < sizeof(delivered) / sizeof(delivered[0]));
    delivered[delivered_count++] = (struct delivered_event){.position = position, .pressed = pressed};
}

static void consume_queued(struct adv360_split_reconciler *state, uint32_t generation,
                           uint32_t position, bool pressed) {
    if (adv360_split_reconciler_should_deliver_queued(state, generation) &&
        adv360_split_reconciler_mark_delivered(state, position, pressed)) {
        emit(position, pressed);
    }
}

static void reconcile(struct adv360_split_reconciler *state) {
    uint32_t cursor = 0;
    struct adv360_split_position_event event;

    while (adv360_split_reconciler_next_reconcile_event(state, &cursor, &event)) {
        if (adv360_split_reconciler_mark_delivered(state, event.position, event.pressed)) {
            emit(event.position, event.pressed);
        }
    }
    state->reconcile_pending = false;
}

static void set_current(struct adv360_split_reconciler *state, uint32_t position, bool pressed) {
    uint8_t current[ADV360_SPLIT_POSITION_STATE_BYTES] = {0};
    for (size_t i = 0; i < sizeof(current); i++) {
        current[i] = state->current[i];
    }
    if (pressed) {
        current[position / 8U] |= (uint8_t)(1U << (position % 8U));
    } else {
        current[position / 8U] &= (uint8_t)~(1U << (position % 8U));
    }
    adv360_split_reconciler_set_current(state, current);
}

static void test_overflow_reconciles_more_than_five_releases(void) {
    struct adv360_split_reconciler state;
    adv360_split_reconciler_reset(&state);
    reset_delivered();

    for (uint32_t position = 0; position < 8; position++) {
        set_current(&state, position, true);
        consume_queued(&state, adv360_split_reconciler_generation(&state), position, true);
    }
    assert(delivered_count == 8);

    uint8_t empty[ADV360_SPLIT_POSITION_STATE_BYTES] = {0};
    adv360_split_reconciler_set_current(&state, empty);
    adv360_split_reconciler_note_overflow(&state);
    reconcile(&state);

    assert(delivered_count == 16);
    for (uint32_t i = 0; i < 8; i++) {
        assert(delivered[8 + i].position == i);
        assert(delivered[8 + i].pressed == false);
    }
    assert(!state.reconcile_pending);
}

static void test_queued_press_then_disconnect_before_drain_is_dropped(void) {
    struct adv360_split_reconciler state;
    adv360_split_reconciler_reset(&state);
    reset_delivered();

    set_current(&state, 3, true);
    uint32_t old_generation = adv360_split_reconciler_generation(&state);
    adv360_split_reconciler_disconnect(&state);

    consume_queued(&state, old_generation, 3, true);
    reconcile(&state);
    assert(delivered_count == 0);
}

static void test_delivered_press_then_disconnect_releases(void) {
    struct adv360_split_reconciler state;
    adv360_split_reconciler_reset(&state);
    reset_delivered();

    set_current(&state, 4, true);
    consume_queued(&state, adv360_split_reconciler_generation(&state), 4, true);
    adv360_split_reconciler_disconnect(&state);
    reconcile(&state);

    assert(delivered_count == 2);
    assert(delivered[0].position == 4 && delivered[0].pressed == true);
    assert(delivered[1].position == 4 && delivered[1].pressed == false);
}

static void test_reconnect_same_source_position_before_drain(void) {
    struct adv360_split_reconciler state;
    adv360_split_reconciler_reset(&state);
    reset_delivered();

    set_current(&state, 5, true);
    uint32_t old_generation = adv360_split_reconciler_generation(&state);
    adv360_split_reconciler_disconnect(&state);
    set_current(&state, 5, true);
    uint32_t new_generation = adv360_split_reconciler_generation(&state);

    consume_queued(&state, old_generation, 5, true);
    consume_queued(&state, new_generation, 5, true);
    reconcile(&state);

    assert(delivered_count == 1);
    assert(delivered[0].position == 5 && delivered[0].pressed == true);
}

static void test_interleaved_queue_and_reconciliation_suppresses_duplicates(void) {
    struct adv360_split_reconciler state;
    adv360_split_reconciler_reset(&state);
    reset_delivered();

    set_current(&state, 6, true);
    uint32_t generation = adv360_split_reconciler_generation(&state);
    adv360_split_reconciler_note_overflow(&state);
    reconcile(&state);
    consume_queued(&state, generation, 6, true);

    assert(delivered_count == 1);
    assert(delivered[0].position == 6 && delivered[0].pressed == true);
}

static void test_fast_press_release_tap_is_preserved(void) {
    struct adv360_split_reconciler state;
    adv360_split_reconciler_reset(&state);
    reset_delivered();

    uint32_t generation = adv360_split_reconciler_generation(&state);
    set_current(&state, 7, true);
    consume_queued(&state, generation, 7, true);
    set_current(&state, 7, false);
    consume_queued(&state, generation, 7, false);

    assert(delivered_count == 2);
    assert(delivered[0].position == 7 && delivered[0].pressed == true);
    assert(delivered[1].position == 7 && delivered[1].pressed == false);
}

int main(void) {
    test_overflow_reconciles_more_than_five_releases();
    test_queued_press_then_disconnect_before_drain_is_dropped();
    test_delivered_press_then_disconnect_releases();
    test_reconnect_same_source_position_before_drain();
    test_interleaved_queue_and_reconciliation_suppresses_duplicates();
    test_fast_press_release_tap_is_preserved();
    puts("split_event_reconciler_test: pass");
    return 0;
}
