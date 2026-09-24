/* SPDX-License-Identifier: MIT */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define ADV360_LOCAL_INPUT_POSITION_COUNT 16U
#include <adv360/local_input_reconciler.h>

struct delivered_event {
    uint32_t position;
    bool pressed;
};

static struct delivered_event delivered[64];
static size_t delivered_count;
static int64_t now_ms;

static int64_t tick(void) { return ++now_ms; }

static void reset_delivered(void) {
    delivered_count = 0;
    now_ms = 0;
}

static void emit(uint32_t position, bool pressed) {
    assert(delivered_count < sizeof(delivered) / sizeof(delivered[0]));
    delivered[delivered_count++] =
        (struct delivered_event){.position = position, .pressed = pressed};
}

static struct adv360_local_input_event producer_update(
    struct adv360_local_input_reconciler *state, uint32_t position, bool pressed) {
    assert(adv360_local_input_position_valid(position));
    return adv360_local_input_update_desired(state, position, pressed, tick());
}

static bool reserve_queued(struct adv360_local_input_reconciler *state,
                           struct adv360_local_input_event event) {
    return adv360_local_input_reserve_queued(state, &event, tick());
}

static void consume_queued(struct adv360_local_input_reconciler *state,
                           struct adv360_local_input_event event) {
    if (reserve_queued(state, event)) {
        emit(event.position, event.pressed);
    }
}

static void reconcile(struct adv360_local_input_reconciler *state) {
    uint32_t cursor = 0U;
    struct adv360_local_input_event event;

    if (!adv360_local_input_start_reconciliation(state, tick())) {
        return;
    }

    while (adv360_local_input_next_reconcile_event(state, &cursor, &event, tick())) {
        emit(event.position, event.pressed);
    }
}

static void test_fast_press_release_tap_is_preserved_without_overflow(void) {
    struct adv360_local_input_reconciler state;
    adv360_local_input_reconciler_reset(&state);
    reset_delivered();

    struct adv360_local_input_event press = producer_update(&state, 3, true);
    struct adv360_local_input_event release = producer_update(&state, 3, false);

    consume_queued(&state, press);
    consume_queued(&state, release);

    assert(delivered_count == 2);
    assert(delivered[0].position == 3 && delivered[0].pressed == true);
    assert(delivered[1].position == 3 && delivered[1].pressed == false);
    assert(state.stats.enqueue_failures == 0);
    assert(state.stats.reconciliation_events == 0);
}

static void test_saturation_dropped_release_converges_to_final_state(void) {
    struct adv360_local_input_reconciler state;
    adv360_local_input_reconciler_reset(&state);
    reset_delivered();

    struct adv360_local_input_event press = producer_update(&state, 4, true);
    consume_queued(&state, press);

    (void)producer_update(&state, 4, false);
    adv360_local_input_note_enqueue_failure(&state, tick());
    reconcile(&state);

    assert(delivered_count == 2);
    assert(delivered[0].position == 4 && delivered[0].pressed == true);
    assert(delivered[1].position == 4 && delivered[1].pressed == false);
    assert(state.stats.enqueue_failures == 1);
    assert(state.stats.reconciliation_passes == 1);
    assert(state.stats.reconciliation_events == 1);
}

static void test_dropped_press_followed_by_queued_release_has_no_stale_duplicate(void) {
    struct adv360_local_input_reconciler state;
    adv360_local_input_reconciler_reset(&state);
    reset_delivered();

    (void)producer_update(&state, 5, true);
    adv360_local_input_note_enqueue_failure(&state, tick());
    struct adv360_local_input_event release = producer_update(&state, 5, false);

    reconcile(&state);
    consume_queued(&state, release);

    assert(delivered_count == 0);
    assert(state.stats.enqueue_failures == 1);
}

static void test_overflow_snapshot_is_not_rewound_by_old_queued_press(void) {
    struct adv360_local_input_reconciler state;
    adv360_local_input_reconciler_reset(&state);
    reset_delivered();

    struct adv360_local_input_event press = producer_update(&state, 6, true);
    consume_queued(&state, press);

    (void)producer_update(&state, 6, false);
    adv360_local_input_note_enqueue_failure(&state, tick());
    reconcile(&state);

    consume_queued(&state, press);
    assert(delivered_count == 2);
    assert(delivered[0].position == 6 && delivered[0].pressed == true);
    assert(delivered[1].position == 6 && delivered[1].pressed == false);
    assert(state.stats.stale_layout_events == 1);
}

static void test_later_press_after_dropped_release_is_delivered_once(void) {
    struct adv360_local_input_reconciler state;
    adv360_local_input_reconciler_reset(&state);
    reset_delivered();

    consume_queued(&state, producer_update(&state, 7, true));
    (void)producer_update(&state, 7, false);
    adv360_local_input_note_enqueue_failure(&state, tick());
    reconcile(&state);

    struct adv360_local_input_event later_press = producer_update(&state, 7, true);
    consume_queued(&state, later_press);

    assert(delivered_count == 3);
    assert(delivered[0].position == 7 && delivered[0].pressed == true);
    assert(delivered[1].position == 7 && delivered[1].pressed == false);
    assert(delivered[2].position == 7 && delivered[2].pressed == true);
}

static void test_producer_activity_during_reconciliation_converges(void) {
    struct adv360_local_input_reconciler state;
    adv360_local_input_reconciler_reset(&state);
    reset_delivered();

    (void)producer_update(&state, 2, true);
    adv360_local_input_note_enqueue_failure(&state, tick());
    assert(adv360_local_input_start_reconciliation(&state, tick()));

    uint32_t cursor = 0U;
    struct adv360_local_input_event reconcile_press;
    assert(adv360_local_input_next_reconcile_event(&state, &cursor, &reconcile_press, tick()));

    struct adv360_local_input_event producer_release = producer_update(&state, 2, false);
    emit(reconcile_press.position, reconcile_press.pressed);
    consume_queued(&state, producer_release);

    assert(delivered_count == 2);
    assert(delivered[0].position == 2 && delivered[0].pressed == true);
    assert(delivered[1].position == 2 && delivered[1].pressed == false);
}

static void test_layout_change_between_reservation_and_emission_is_accounted(void) {
    struct adv360_local_input_reconciler state;
    adv360_local_input_reconciler_reset(&state);
    reset_delivered();

    struct adv360_local_input_event press = producer_update(&state, 8, true);
    assert(reserve_queued(&state, press));
    adv360_local_input_begin_layout_change(&state, tick());
    emit(press.position, press.pressed);
    reconcile(&state);

    assert(delivered_count == 2);
    assert(delivered[0].position == 8 && delivered[0].pressed == true);
    assert(delivered[1].position == 8 && delivered[1].pressed == false);
}

static void test_stale_generation_discard_and_invalid_position_counting(void) {
    struct adv360_local_input_reconciler state;
    adv360_local_input_reconciler_reset(&state);
    reset_delivered();

    struct adv360_local_input_event stale = producer_update(&state, 9, true);
    adv360_local_input_begin_layout_change(&state, tick());
    consume_queued(&state, stale);

    struct adv360_local_input_event invalid = {
        .generation = state.generation,
        .position = ADV360_LOCAL_INPUT_POSITION_COUNT,
        .pressed = true,
    };
    consume_queued(&state, invalid);

    assert(delivered_count == 0);
    assert(state.stats.stale_layout_events == 1);
    assert(state.stats.invalid_positions == 1);
}

int main(void) {
    test_fast_press_release_tap_is_preserved_without_overflow();
    test_saturation_dropped_release_converges_to_final_state();
    test_dropped_press_followed_by_queued_release_has_no_stale_duplicate();
    test_overflow_snapshot_is_not_rewound_by_old_queued_press();
    test_later_press_after_dropped_release_is_delivered_once();
    test_producer_activity_during_reconciliation_converges();
    test_layout_change_between_reservation_and_emission_is_accounted();
    test_stale_generation_discard_and_invalid_position_counting();
    puts("physical_input_reconcile_test: pass");
    return 0;
}
