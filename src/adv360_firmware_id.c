/*
 * Embed a side-specific, host-readable identifier in the application image.
 *
 * UF2 bootloaders commonly expose CURRENT.UF2 while in bootloader mode. Because
 * this string is retained by __attribute__((used)), it can be found by scanning
 * CURRENT.UF2, e.g.:
 *
 *   strings /Volumes/<UF2>/CURRENT.UF2 | grep ADV360_FIRMWARE_ID
 *
 * The string is placed in a uniquely named subsection of .rodata so a future
 * linker script using --gc-sections + KEEP() can target it explicitly.
 * __attribute__((used)) prevents the compiler from removing it within the TU,
 * but the linker will skip archive members with no referenced symbols regardless
 * of that attribute.  CMakeLists.txt passes -u adv360_firmware_identifier to
 * force the linker to pull this object out of libapp.a unconditionally.
 */

__attribute__((used, section(".rodata.adv360_firmware_id")))
const char adv360_firmware_identifier[] =
    "ADV360_FIRMWARE_ID:v2;"
    "keyboard=kinesis_advantage360_pro;"
    "family=kinesis_advantage360;"
    "side=" CONFIG_ADV360_FIRMWARE_SIDE ";";
