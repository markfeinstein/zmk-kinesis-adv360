#!/usr/bin/env sh
# SPDX-License-Identifier: MIT
# Idempotently apply the Advantage360 version-bound ZMK runtime patches.
# Usage: apply-adv360-zmk-patches.sh /path/to/zmk/app-or-zmk-root

set -eu

if [ "$#" -ne 1 ]; then
    echo "usage: $0 /path/to/zmk" >&2
    exit 64
fi

zmk_root=$1
case "$zmk_root" in
    */app) patch_root=$(dirname "$zmk_root") ;;
    *) patch_root=$zmk_root ;;
esac

require_file() {
    if [ ! -f "$patch_root/$1" ]; then
        echo "refusing to patch: $patch_root/$1 not found" >&2
        exit 66
    fi
}

require_file app/src/split/bluetooth/central.c
require_file app/src/split/bluetooth/central_bas_proxy.c
require_file app/src/hid_listener.c
require_file app/src/hog.c
require_file app/src/physical_layouts.c
require_file app/src/usb.c
require_file app/src/usb_hid.c
require_file app/include/zmk/hog.h
require_file app/include/zmk/physical_layouts.h
require_file app/include/zmk/usb_hid.h

# The delivery hardening patches are checked against pinned ZMK 4de3133. Fail
# closed on other revisions unless the tree is not a git checkout (for generated
# build trees).
if git -C "$patch_root" rev-parse --git-dir >/dev/null 2>&1; then
    rev=$(git -C "$patch_root" rev-parse --short=7 HEAD)
    if [ "$rev" != "4de3133" ]; then
        echo "refusing to patch unreviewed ZMK revision $rev (expected 4de3133)" >&2
        exit 65
    fi
fi

script_dir=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
split_patch="$script_dir/../patches/zmk/adv360-central-split-queue-reconcile.patch"
hog_patch="$script_dir/../patches/zmk/adv360-hog-delivery.patch"
input_patch="$script_dir/../patches/zmk/adv360-local-input-reconcile.patch"
usb_lifetime_patch="$script_dir/../patches/zmk/adv360-usb-report-lifetime.patch"
native_battery_patch="$script_dir/../patches/zmk/adv360-native-battery-labels.patch"

dynamic_module_dir=""
for candidate in \
    "$script_dir/../../modules/zmk/dynamic-macro" \
    "$script_dir/../../zmk-dynamic-macro"; do
    if [ -d "$candidate" ]; then
        dynamic_module_dir=$candidate
        break
    fi
done

finalized_patch=""
if [ -n "$dynamic_module_dir" ]; then
    finalized_patch="$dynamic_module_dir/patches/zmk/hid-listener-zbdm-finalized-events.patch"
    if [ ! -f "$finalized_patch" ]; then
        echo "refusing to patch: dynamic macro module is present but finalized-event patch is missing: $finalized_patch" >&2
        exit 66
    fi
fi

apply_patch_once() {
    label=$1
    patch_file=$2

    if [ ! -f "$patch_file" ]; then
        echo "refusing to patch: $label patch not found: $patch_file" >&2
        exit 66
    fi
    if git -C "$patch_root" apply --reverse --check "$patch_file" >/dev/null 2>&1; then
        echo "$label patch already applied"
        return 0
    fi
    if ! git -C "$patch_root" apply --check "$patch_file"; then
        echo "refusing to patch: $label patch does not apply cleanly" >&2
        exit 65
    fi

    git -C "$patch_root" apply "$patch_file"
    echo "Applied $label patch"
}

apply_patch_once "Adv360 ZMK split queue" "$split_patch"
apply_patch_once "Adv360 HOG delivery" "$hog_patch"
apply_patch_once "Adv360 local input reconciliation" "$input_patch"
apply_patch_once "Adv360 USB report lifetime" "$usb_lifetime_patch"
apply_patch_once "Adv360 native battery labels" "$native_battery_patch"
if [ -n "$finalized_patch" ]; then
    apply_patch_once "Adv360 HID-listener/ZBDM finalized events" "$finalized_patch"
else
    echo "Adv360 dynamic macro module not present; skipping finalized-event ZBDM hook"
fi
