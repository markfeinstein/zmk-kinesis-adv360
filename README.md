# zmk-kinesis-adv360

> This is an unofficial community module and is not affiliated with or endorsed
> by Kinesis Corporation or the ZMK project.

A ZMK module for Advantage 360 Pro hardware behavior on upstream ZMK. It covers
Kinesis-style status LED rendering, split-half status sync, a side marker that
the host installer can read, and typed version/diagnostic reports.

Use it as a normal west project from a ZMK config repo. Once west has checked
out the module, keymaps can include:

```dts
#include <adv360/behaviors.dtsi>        // &advst, &advver, &advlyr, &advbrt
#include <adv360/position-labels.dtsi>  // LI_N, RI_N, LF0-LF4, RF0-RF4, hold-trigger groups
                                         // (also auto-includes hold-tap-positions.dtsi)
#include <adv360/pointing.dtsi>         // optional &mmv/&msc tuning
// #include <adv360/kscan-debounce.dtsi> // optional: legacy KSCAN debounce for chatter;
                                         // do not combine with input-matrix
// #include <adv360/input-matrix.dtsi>  // optional: requires zmk,physical-layout input property support; see docs/input-matrix.md
```

## Quick start

1. Add the module to your config repo's `config/west.yml` (see
   [`examples/consuming-config/`](examples/consuming-config/)).
2. Pin a known-good ZMK revision; see
   [`docs/supported-zmk-revisions.md`](docs/supported-zmk-revisions.md).
3. Enable the features you want in each half's `.conf`. Put split-shared
   options such as status LEDs, brightness, firmware ID, and side choice in
   both halves, but keep `CONFIG_ADV360_VERSION_BEHAVIOR=y` and
   `CONFIG_ADV360_LAYER_NAME_BEHAVIOR=y` in the left/central half only:
   peripheral/right-half builds do not link those typed-report behaviors. The
   status LED options require a standard ZMK BLE split config with USB device
   support and RGB underglow already set up (the Advantage 360 Pro shields
   provide this):

   ```conf
   CONFIG_ADV360_STATUS_LEDS=y
   CONFIG_ADV360_STATUS_LED_BRIGHTNESS=10  # set the same value in right .conf too; see note below
   # Event-only private status sync defaults on; disable it independently for
   # a local-LED-only/controller-pressure isolation build:
   # CONFIG_ADV360_PRIVATE_SPLIT_SYNC=n

   CONFIG_ADV360_FIRMWARE_ID=y
   CONFIG_ADV360_FIRMWARE_SIDE_LEFT=y     # set RIGHT in the other half
   ```

   The module also ships side-specific config fragments that set the USB product
   string to `Advantage360 Pro Left` or `Advantage360 Pro Right`, letting
   host-side tooling identify a connected half before it enters bootloader mode:

   ```sh
   -DEXTRA_CONF_FILE=".../zmk-kinesis-adv360/config/adv360_usb_product_left.conf"
   -DEXTRA_CONF_FILE=".../zmk-kinesis-adv360/config/adv360_usb_product_right.conf"
   ```

   Omit those fragments or set `CONFIG_USB_DEVICE_PRODUCT` in your consuming
   config if you need a different host-visible USB product name.

   Keep optional right-half BAS discovery off unless its battery must be shown
   on the central: `CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING=n`.

   Set `CONFIG_ADV360_STATUS_LED_BRIGHTNESS` in both halves. The right half uses
   its value only as a pre-sync startup fallback when no local persisted
   brightness exists; runtime brightness is synced from the left. If startup
   brightness looks stale, flash a settings-reset image. See
   [status-leds.md](docs/status-leds.md#brightness-and-persistence) for details.

4. Build, flash from this module checkout with `python3 tools/adv360_install.py`
   (or from a consuming west workspace with the module-relative path), and bind
   the behaviors you enabled in your keymap.

### Example consuming build

From a consuming config repository that has copied `examples/consuming-config/config/`:

```sh
west init -l config
west update --narrow -o=--depth=1
west zephyr-export
west build -s zmk/app -d build/left  -b adv360pro_left/nrf52840/zmk  -- -DZMK_CONFIG="$PWD/config" -DKEYMAP_FILE="$PWD/config/adv360.keymap"
west build -s zmk/app -d build/right -b adv360pro_right/nrf52840/zmk -- -DZMK_CONFIG="$PWD/config" -DKEYMAP_FILE="$PWD/config/adv360.keymap"
```

For ZMK Studio builds, enable the Studio options described in
[`docs/studio-clique.md`](docs/studio-clique.md) and add the central-half USB
RPC snippet. For the optional remote peripheral bootloader trigger, enable the
CDC ACM and retention settings described below.

## Feature map

| Feature                      | Kconfig / Tool                     | Doc |
|------------------------------|------------------------------------|-----|
| Status LEDs, battery view, brightness, and LED power policy | `CONFIG_ADV360_STATUS_LEDS`, `CONFIG_ADV360_BRIGHTNESS_BEHAVIOR`, `CONFIG_ADV360_STATUS_LEDS_POLICY_*` | [status-leds.md](docs/status-leds.md) |
| Native Left/Right BLE host battery labels | `CONFIG_ADV360_NATIVE_HOST_BATTERIES` plus ZMK split battery fetching/proxy | [`Kconfig`](Kconfig) |
| Firmware-side identifier and left/right-safe flashing | `CONFIG_ADV360_FIRMWARE_ID`, `CONFIG_ADV360_FIRMWARE_SIDE_LEFT`/`RIGHT`, side-specific USB product config fragments, `tools/adv360_install.py` | [`Kconfig`](Kconfig); [settings-reset.md](docs/settings-reset.md) for marked settings-reset builds |
| Remote peripheral bootloader trigger | `CONFIG_ADV360_REMOTE_BOOTLOADER_TRIGGER`, `python3 tools/adv360_bootloader_trigger.py --auto-discover --baud 2400` or `python3 tools/adv360_bootloader_trigger.py --port PORT --baud 2400` | [`Kconfig`](Kconfig) |
| Version / support report key | `CONFIG_ADV360_VERSION_BEHAVIOR` (left/central only) | [diagnostics.md](docs/diagnostics.md) |
| Layer-name typed report      | `CONFIG_ADV360_LAYER_NAME_BEHAVIOR` (left/central only) | [`Kconfig`](Kconfig) |
| Chatter detection / conservative debounce | `tools/adv360_chatter_detect.py`, `<adv360/kscan-debounce.dtsi>` | [chatter-and-debounce.md](docs/chatter-and-debounce.md) |
| Key position labels and hold-tap trigger groups | `<adv360/position-labels.dtsi>`, `<adv360/hold-tap-positions.dtsi>` | [key-positions.md](docs/key-positions.md) |
| Zephyr input matrix migration for deprecated `KSCAN` | `<adv360/input-matrix.dtsi>`, `CONFIG_ADV360_INPUT_MATRIX=y`, `CONFIG_ZMK_KSCAN=n` | [input-matrix.md](docs/input-matrix.md) |
| Mouse / pointing helpers | `<adv360/pointing.dtsi>`, `CONFIG_ZMK_POINTING=y` | *(see `module/dts/adv360/pointing.dtsi`)* |
| ZMK Studio / Clique integration | *(see doc)* | [studio-clique.md](docs/studio-clique.md) |

Native host battery reporting is also opt-in. On the left/central half, enable
`CONFIG_BT_BAS`, ZMK split battery fetching/proxy, and
`CONFIG_ADV360_NATIVE_HOST_BATTERIES`. The module's version-bound workspace
patches then label the central Battery Service as Bluetooth SIG `left`
(`0x010D`) and the proxied peripheral service as `right` (`0x010E`). This
changes the GATT database, so hosts must forget and re-pair the keyboard.
Battery Service notifications can wake sleeping Macs, and fetching the
peripheral level adds split discovery/subscription traffic; validate both before
using this as a production default.

Remote peripheral bootloader triggering is opt-in:

- Set `CONFIG_ADV360_REMOTE_BOOTLOADER_TRIGGER=y` in both halves.
- On the left/central half, set `CONFIG_USB_CDC_ACM=y` and provide a
  `zephyr,cdc-acm-uart` devicetree node/snippet/overlay. If the build has more
  than one CDC ACM UART, set chosen `adv360,remote-bootloader-uart = &node;`
  so the firmware watches the intended port.
- On the right/peripheral half, keep `CONFIG_RETENTION_BOOT_MODE=y` and the
  retention overlay.

Prefer `python3 tools/adv360_bootloader_trigger.py --port PORT --baud 2400` when you
know the CDC ACM port. `--auto-discover`/`--all` is a host-side opt-in that
scans stable CDC ACM/USB serial names at the trigger baud. If your bootloader
appears only as a generic `/dev/ttyACM*`, `/dev/ttyUSB*`, or `/dev/cu.usbserial*`
port, add `--include-generic-serial` after disconnecting unrelated boards or
serial adapters.

Full Kconfig option reference: [`Kconfig`](Kconfig).

## Host-side tooling

```sh
# Inspect firmware directory and connected volumes without installing:
python3 tools/adv360_install.py --doctor --firmware-dir build

# Install, waiting up to 60 seconds for a bootloader volume to appear:
python3 tools/adv360_install.py --firmware-dir build --wait 60
```

From a consuming west workspace, prefix the module path, for example
`python3 zmk-kinesis-adv360/tools/adv360_install.py --firmware-dir build`.

`adv360_install.py` reads the embedded firmware-ID marker to route left/right
UF2s to the correct mounted bootloader volume. Run with `--help` for the full
flag set; see [chatter-and-debounce.md](docs/chatter-and-debounce.md) for the
host-side chatter detection tool.

For local/development installs of the host tools, install the `tools/` package
from a checkout:

```sh
python3 -m pip install ./tools
adv360-install --help
adv360-firmware-id --help
adv360-bootloader-trigger --help
adv360-chatter-detect --help
```
