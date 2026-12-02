# zmk-kinesis-adv360

Unofficial community ZMK module for Advantage360 Pro hardware; not affiliated
with or endorsed by Kinesis Corporation or the ZMK project. It provides status
LEDs and split synchronization, side identification, typed reports, and host
installation and diagnostic tools.

## Development and validation

This repository is the canonical module source. Consumers must pin an immutable
commit or release rather than a moving branch. See
[supported revisions and patch policy](docs/supported-zmk-revisions.md) and
[validation and publication](docs/validation.md). The reference CI is
[standalone.yml](.github/workflows/standalone.yml).

Given a checkout named `zmk-kinesis-adv360` inside a new empty workspace, enter
the pinned Nix toolchain and validate a fresh west checkout:

```sh
nix develop ./zmk-kinesis-adv360#zephyr
cd zmk-kinesis-adv360
west init -l .
west update
west zephyr-export
cd ..
bash zmk-kinesis-adv360/tools/validate.sh --workspace "$PWD" --build
```

This applies the version-bound patches to the workspace's ZMK and Zephyr
checkouts and builds both halves using their upstream default keymap and the
module's example feature fragments. It is a smoke test, not the parent
keyboard-firmware production configuration. The workspace must have pristine
ZMK and Zephyr checkouts. For offline static and portable checks alone run
`bash tools/validate.sh` from the module. The checked-in Nix flake supplies the
reviewed Zephyr SDK and host tools; equivalent manually provisioned tooling may
be used, but must remain compatible with the pinned source revisions.

## Consuming locally

See [the example fragments](examples/consuming-config/README.md). In a west
workspace with compatible pinned ZMK and Zephyr, include this checkout through
`-DZMK_EXTRA_MODULES=/absolute/path/to/zmk-kinesis-adv360` and apply the
patches before building. A consumer may declare this repository in its west
manifest using `https://github.com/markfeinstein` as a remote base and
`zmk-kinesis-adv360` as the project name, pinned to an immutable commit or tag.
The keyboard-firmware parent instead builds a reviewed vendored snapshot and
does not fetch this module at firmware build time.

Keymaps can include `<adv360/behaviors.dtsi>` for `&advst`, `&advver`, `&advlyr`
and `&advbrt`; `<adv360/position-labels.dtsi>` for position labels and
hold-trigger groups; and optionally `<adv360/pointing.dtsi>`,
`<adv360/kscan-debounce.dtsi>`, or `<adv360/input-matrix.dtsi>`. Do not combine
the legacy KSCAN debounce and input-matrix configurations. Consult [Kconfig](Kconfig)
for feature dependencies. Typed version and layer-name behaviors are central
only. Set status LED brightness on both halves; the right uses it as a startup
fallback until synchronization. USB product fragments in [config](config/)
can identify the halves to the host installer.

`CONFIG_ADV360_NATIVE_HOST_BATTERIES` is opt-in and requires the central's BAS,
split battery fetching and proxy. It changes the GATT database, requiring host
re-pairing; notifications may wake sleeping Macs and discovery adds traffic.
Remote peripheral bootloader triggering is also opt-in: enable it on both
halves, supply CDC ACM on the central and retention boot mode on the peripheral;
select `adv360,remote-bootloader-uart` if multiple CDC ACM ports exist.

## Host tools

```sh
python3 tools/adv360_install.py --doctor --firmware-dir build
python3 tools/adv360_install.py --firmware-dir build --wait 60
python3 tools/adv360_bootloader_trigger.py --port PORT --baud 2400
python3 tools/adv360_chatter_detect.py --help
```

The installer routes UF2 files using the embedded firmware-side marker. Inspect
`--help` before flashing. `python3 -m pip install ./tools` installs the host
commands locally. Hardware flashing, pairing and sleep/wake behavior require
manual validation; these are not covered by the smoke build.

## Licensing

Original module material is licensed under [MIT](LICENSE). The version-bound
ZMK and Zephyr patch files modify third-party sources under their respective
upstream licenses; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and the
copies under [LICENSES](LICENSES/).
