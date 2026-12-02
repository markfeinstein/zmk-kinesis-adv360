# Third-party notices

The repository's original module code is licensed under the root
[MIT License](LICENSE). The version-bound patch files modify third-party source
projects and remain subject to the applicable upstream licenses and notices.

## ZMK Firmware

The files under `patches/zmk/` modify source from
[ZMK Firmware](https://github.com/zmkfirmware/zmk), copyright the ZMK
contributors and licensed under MIT. A copy of the reviewed upstream license is
included at [LICENSES/ZMK-MIT.txt](LICENSES/ZMK-MIT.txt).

The patch files identify the local Advantage360 changes through their added
code, patch metadata, and commit history. Applying them does not change the
license of the upstream ZMK files.

## Zephyr Project

The files under `patches/zephyr/` modify source from
[the Zephyr Project](https://github.com/zephyrproject-rtos/zephyr) or the
ZMK-maintained Zephyr fork. Those upstream files are licensed under Apache
License 2.0. A copy of that license is included at
[LICENSES/Zephyr-Apache-2.0.txt](LICENSES/Zephyr-Apache-2.0.txt).

The patches carry Advantage360-specific modifications on top of the exact
Zephyr revision documented in `docs/supported-zmk-revisions.md`. Applying them
does not change the license of the upstream Zephyr files.

## Build dependencies

West projects, Nix packages, the Zephyr SDK, Python packages, and GitHub Actions
used to validate or build this module retain their own licenses. `west.yml`,
`flake.lock`, and the workflow action pins record the reviewed source identities
used by this repository; they do not relicense those dependencies.
