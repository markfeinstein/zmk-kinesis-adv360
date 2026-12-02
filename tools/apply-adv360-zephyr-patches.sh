#!/usr/bin/env sh
# SPDX-License-Identifier: MIT
# Idempotently apply Advantage360 version-bound Zephyr controller hardening.
# Usage: apply-adv360-zephyr-patches.sh /path/to/zephyr

set -eu

if [ "$#" -ne 1 ]; then
    echo "usage: $0 /path/to/zephyr" >&2
    exit 64
fi

zephyr_root=$1

require_file() {
    if [ ! -f "$zephyr_root/$1" ]; then
        echo "refusing to patch: $zephyr_root/$1 not found" >&2
        exit 66
    fi
}

require_file subsys/bluetooth/controller/ll_sw/nordic/hal/nrf5/radio/radio.c
require_file subsys/bluetooth/services/bas/bas.c

# This guarded hardening patch is reviewed only for the ZMK-supported Zephyr
# baseline pinned by keyboards/advantage360/config/west.yml. Do not apply it to
# Zephyr 4.4.2 or any other unreviewed host tree.
if git -C "$zephyr_root" rev-parse --git-dir >/dev/null 2>&1; then
    rev=$(git -C "$zephyr_root" rev-parse --short=10 HEAD)
    if [ "$rev" != "10ba6d0cb3" ]; then
        echo "refusing to patch unreviewed Zephyr revision $rev (expected 10ba6d0cb3)" >&2
        exit 65
    fi
fi

script_dir=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
radio_patch="$script_dir/../patches/zephyr/adv360-nordic-radio-disable-timer-status-reset.patch"
native_battery_patch="$script_dir/../patches/zephyr/adv360-native-battery-left-label.patch"

apply_patch_once() {
    label=$1
    patch_file=$2

    if [ ! -f "$patch_file" ]; then
        echo "refusing to patch: $label patch not found: $patch_file" >&2
        exit 66
    fi
    if git -C "$zephyr_root" apply --reverse --check "$patch_file" >/dev/null 2>&1; then
        echo "$label patch already applied"
        return 0
    fi
    if ! git -C "$zephyr_root" apply --check "$patch_file"; then
        echo "refusing to patch: $label patch does not apply cleanly" >&2
        exit 65
    fi

    git -C "$zephyr_root" apply "$patch_file"
    echo "Applied $label patch"
}

apply_patch_once "Adv360 Zephyr radio timer status reset" "$radio_patch"
apply_patch_once "Adv360 native battery left label" "$native_battery_patch"
