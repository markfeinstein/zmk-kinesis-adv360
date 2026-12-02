# Local consuming example

The two fragments exercise module status LEDs and firmware identification with
the upstream board's default keymap. They are smoke-test inputs, not a complete
personal keymap. With the reviewed west workspace and applied patches, run the
`--build` validation in [validation.md](../../docs/validation.md); it passes
these fragments and this module's absolute path to west. Alternatively copy the
fragments into your own config and pass each with `-DEXTRA_CONF_FILE` while
supplying `-DZMK_EXTRA_MODULES` for this checkout. Only the left/central may
enable typed-report behaviors. Check [Kconfig](../../Kconfig) for dependencies.

A future published west project must be pinned to an actual immutable commit;
no standalone URL or revision is asserted here. Follow
[supported revisions](../../docs/supported-zmk-revisions.md) for ZMK and Zephyr.
