# Custom ZMK config module for Advantage 360 Pro status LEDs and metadata.

zephyr_include_directories(include module/dts)

if(CONFIG_ZMK_BLE)
  target_sources(app PRIVATE src/adv360_hid_delivery_policy.c)
endif()

if(CONFIG_ADV360_STATUS_LEDS)
  target_sources(app PRIVATE src/adv360_status_leds.c)
endif()

# adv360_split_sync.c provides the optional private GATT channel used by status
# mirroring and the remote bootloader trigger. Local status LED rendering stays
# available when this transport is disabled; adv360_split_sync.h supplies inert
# stubs for that build.
if(CONFIG_ADV360_PRIVATE_SPLIT_SYNC)
  target_sources(app PRIVATE src/adv360_split_sync.c)
endif()

if(CONFIG_ADV360_REMOTE_BOOTLOADER_TRIGGER)
  target_sources(app PRIVATE src/adv360_remote_bootloader.c)
endif()

if(CONFIG_ADV360_POSITION_DIAGNOSTICS)
  target_sources(app PRIVATE src/adv360_position_diagnostics.c)
endif()

if(CONFIG_ADV360_BRIGHTNESS_BEHAVIOR)
  target_sources(app PRIVATE src/adv360_brightness_behavior.c)
endif()

if(CONFIG_ADV360_FIRMWARE_ID)
  target_sources(app PRIVATE src/adv360_firmware_id.c)
  # The firmware identifier is a standalone read-only string with no callers.
  # __attribute__((used)) prevents the compiler from removing it, but the
  # linker still skips archive members with no referenced symbols (libapp.a
  # is a static archive, not linked with --whole-archive).  zephyr_ld_options
  # passes -Wl,-u,adv360_firmware_identifier to the final zephyr_final link
  # so the linker treats the symbol as undefined and unconditionally pulls the
  # object out of libapp.a.  The -Wl, prefix is required because
  # zephyr_ld_options iterates each argument separately through a compiler
  # flag test; splitting -u and the symbol name would cause the symbol name
  # to be treated as a standalone flag and fail that test.
  zephyr_ld_options(-Wl,-u,adv360_firmware_identifier)
  if(CONFIG_ADV360_FIRMWARE_SIDE_UNKNOWN)
    message(WARNING
      "ADV360_FIRMWARE_ID is enabled but ADV360_FIRMWARE_SIDE is set to Unknown. "
      "The embedded marker will read side=unknown, which will prevent "
      "adv360_install.py from routing firmware automatically. "
      "Set CONFIG_ADV360_FIRMWARE_SIDE_LEFT or CONFIG_ADV360_FIRMWARE_SIDE_RIGHT "
      "in your per-half .conf file for a correct release build.")
  endif()
endif()

# Typed report behaviors raise host keycode events and read central keymap state;
# peripheral split builds do not link those central-only symbols.
if(NOT CONFIG_ZMK_SPLIT OR CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
  if(CONFIG_ADV360_VERSION_BEHAVIOR OR CONFIG_ADV360_LAYER_NAME_BEHAVIOR)
    target_sources(app PRIVATE src/adv360_keytype_helper.c)
  endif()

  if(CONFIG_ADV360_VERSION_BEHAVIOR)
    target_sources(app PRIVATE src/adv360_version_behavior.c)
  endif()

  if(CONFIG_ADV360_LAYER_NAME_BEHAVIOR)
    target_sources(app PRIVATE src/adv360_layer_name_behavior.c)
  endif()
endif()
