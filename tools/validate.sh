#!/usr/bin/env bash
# Offline checks by default; --workspace applies patches to disposable sources.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)
workspace=""
build=false
while (($#)); do
    case "$1" in
        --workspace) workspace=${2:?missing workspace}; shift 2 ;;
        --build) build=true; shift ;;
        *) echo "usage: $0 [--workspace PATH [--build]]" >&2; exit 64 ;;
    esac
done
if [[ "$build" == true && -z "$workspace" ]]; then
    echo '--build requires --workspace' >&2; exit 64
fi
python3 "$root/tools/check-package.py"
for script in "$root"/tools/*.sh; do bash -n "$script"; done
scratch=$(mktemp -d /tmp/adv360-validation.XXXXXX)
trap 'rm -r -- "$scratch"' EXIT
cc_bin=${CC:-cc}
flags=(-std=c11 -Wall -Wextra -Werror)
run_test() {
    local name=$1; shift
    echo "portable test: $name"
    "$cc_bin" "${flags[@]}" "$@" -o "$scratch/$name"
    "$scratch/$name"
}
run_test split_event_reconciler -I"$root/include" "$root/tests/split_event_reconciler_test.c"
run_test status_led_policy -I"$root/include" "$root/tests/status_led_policy_test.c"
run_test hog_delivery_policy -I"$root/include" "$root/src/adv360_hid_delivery_policy.c" "$root/tests/hog_delivery_policy_test.c"
run_test physical_input_reconcile -I"$root/include" "$root/tests/physical_input_reconcile_test.c"
run_test version_behavior -DADV360_VERSION_BEHAVIOR_TEST -I"$root/tests/version_behavior_stubs/include" -I"$root/src" -I"$root/include" "$root/src/adv360_version_behavior.c" "$root/tests/adv360_version_behavior_report_test.c"
if [[ -n "$workspace" ]]; then
    workspace=$(cd -- "$workspace" && pwd -P)
    for spec in 'zmk 4de313367288aad5aeaa1243890e40dc813f7008' 'zephyr 10ba6d0cb38bc3d258775d27982f707599320085'; do
        read -r name revision <<< "$spec"
        dir="$workspace/$name"
        [[ $(git -C "$dir" rev-parse --show-toplevel) == "$dir" ]] || { echo "not a checkout: $dir" >&2; exit 1; }
        [[ $(git -C "$dir" rev-parse HEAD) == "$revision" ]] || { echo "incorrect $name revision" >&2; exit 1; }
        [[ -z $(git -C "$dir" status --porcelain --untracked-files=all) ]] || { echo "dirty $name checkout" >&2; exit 1; }
    done
    for name in zmk zephyr; do
        dir="$workspace/$name"
        bash "$root/tools/apply-adv360-$name-patches.sh" "$dir"
        git -C "$dir" diff --binary > "$scratch/$name.before"
        bash "$root/tools/apply-adv360-$name-patches.sh" "$dir"
        git -C "$dir" diff --binary > "$scratch/$name.after"
        cmp "$scratch/$name.before" "$scratch/$name.after"
    done
    run_test hog_adapter -I"$root/include" -I"$root/tests/hog_adapter_stubs/include" -Wno-unused-parameter -DADV360_HOG_ADAPTER_SOURCE="\"$workspace/zmk/app/src/hog.c\"" "$root/src/adv360_hid_delivery_policy.c" "$root/tests/hog_adapter_harness_test.c"
    run_test usb_hid_lifetime -I"$root/tests/usb_hid_lifetime_stubs/include" -include "$root/tests/usb_hid_lifetime_stubs/include/usb_hid_lifetime_common.h" -Wno-unused-function -Wno-unused-parameter -DADV360_USB_HID_SOURCE="\"$workspace/zmk/app/src/usb_hid.c\"" "$root/tests/usb_hid_lifetime_test.c"
    if [[ "$build" == true ]]; then
        cd "$workspace"
        for side in left right; do
            west build -s zmk/app -d "build/adv360-$side" -b "adv360pro_$side/nrf52840/zmk" -- -DZMK_EXTRA_MODULES="$root" -DEXTRA_CONF_FILE="$root/examples/consuming-config/$side.conf"
            test -s "build/adv360-$side/zephyr/zmk.uf2"
            grep -qx 'CONFIG_ADV360_STATUS_LEDS=y' "build/adv360-$side/zephyr/.config"
            grep -qx 'CONFIG_ADV360_FIRMWARE_ID=y' "build/adv360-$side/zephyr/.config"
            grep -qx "CONFIG_ADV360_FIRMWARE_SIDE_${side^^}=y" "build/adv360-$side/zephyr/.config"
        done
    fi
fi
echo 'standalone validation: passed'
