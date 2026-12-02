# Status LEDs

Enable `CONFIG_ADV360_STATUS_LEDS` on each half with its ZMK BLE split, USB
and RGB underglow dependencies. See [Kconfig](../Kconfig) for power policies,
brightness and optional peripheral battery display. The peripheral battery
view requires a consuming ZMK configuration that routes the peripheral level
to the central, including split battery fetching; verify the selected revision
and configuration rather than assuming it is enabled. Private split sync is
separately configurable.

Brightness is persisted when the brightness behavior is enabled. The right
half uses its configured brightness as a startup fallback before a synchronized
value or local persisted value is available. If settings appear stale, use a
settings-reset image appropriate to that half after backing up any settings you
need; reset removes stored settings, including pairings.
