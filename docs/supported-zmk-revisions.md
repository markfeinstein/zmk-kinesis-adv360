# Supported revisions and patches

The reviewed pair is ZMK `4de313367288aad5aeaa1243890e40dc813f7008` and
Zephyr `10ba6d0cb38bc3d258775d27982f707599320085`. The module development
manifest overrides ZMK's imported Zephyr tag with that exact revision. The
keyboard-firmware consumer pins the same pair. This is a compatibility baseline,
not a claim that every optional feature has been tested on hardware.

Run `tools/apply-adv360-zmk-patches.sh` and
`tools/apply-adv360-zephyr-patches.sh` against those checkout roots before a
build. Both check applicability and detect already-applied patches. They refuse
other Git revisions using their abbreviated revision guards. Generated non-Git
trees cannot be revision-verified: their caller must supply the exact pinned
sources and applicability checks alone do not prove source identity. The ZMK
helper also applies the dynamic-macro finalized-events patch if that separate
module is present; it is not required by the standalone example.

For a pin update, review every patch and its interactions against the new
sources, update both manifests, the Kconfig metadata defaults and guards, then
run the full standalone and parent checks and representative builds. Do not
relax a guard simply to make a patch apply. Revalidate hardware-sensitive
behavior before release, including opt-in native battery pairing and wakeups.
