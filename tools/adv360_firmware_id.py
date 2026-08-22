"""Extract the zmk-kinesis-adv360 firmware identifier from UF2/bin/CURRENT.UF2 files.

The marker is plain ASCII so generic installers can identify both the keyboard
family and the physical half before copying firmware to a UF2 bootloader volume.
"""

from __future__ import annotations

import argparse
import json
from pathlib import Path
from typing import Dict, List, Optional, TypedDict

from adv360_firmware_id_lib import (
    AmbiguousFirmwareMarkerError,
    DEFAULT_FAMILY,
    DEFAULT_KEYBOARD,
    find_identifier_in_firmware,
    is_malformed_uf2,
    marker_matches_keyboard,
    read_firmware_bytes,
    read_repo_version,
)


_VERSION = read_repo_version()


class _FileResult(TypedDict):
    path: str
    marker: Optional[Dict[str, str]]
    ok: bool
    problems: List[str]


def validate(
    fields: Optional[Dict[str, str]],
    expect_keyboard: str,
    expect_family: str,
    expect_side: Optional[str],
) -> List[str]:
    """Validate *fields* against the expected keyboard/family/side.

    Returns a (possibly empty) list of human-readable problem strings.
    A missing *fields* (``None``) is always a problem regardless of any
    *expect_* argument.  Passing ``expect_side=None`` disables the side check.
    """
    problems: List[str] = []
    if fields is None:
        problems.append("no ADV360_FIRMWARE_ID marker found")
        return problems
    if not marker_matches_keyboard(fields, expect_keyboard, expect_family):
        problems.append(
            f"expected keyboard={expect_keyboard}/family={expect_family}, "
            f"got keyboard={fields.get('keyboard')!r}/family={fields.get('family')!r}"
        )
    if expect_side and fields.get("side") != expect_side:
        problems.append(f"expected side={expect_side}, got {fields.get('side')!r}")
    return problems


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", action="version", version=f"%(prog)s {_VERSION}")
    parser.add_argument("paths", nargs="+", type=Path, help="UF2/bin/CURRENT.UF2 files to scan")
    parser.add_argument("--expect-keyboard", default=DEFAULT_KEYBOARD)
    parser.add_argument("--expect-family", default=DEFAULT_FAMILY)
    parser.add_argument(
        "--expect-side",
        choices=("left", "right"),
        help="expected side value in the firmware marker; omit to skip the side check",
    )
    parser.add_argument("--json", action="store_true", help="Emit JSON only")
    args = parser.parse_args()

    per_file: List[_FileResult] = []
    ok = True

    for path in args.paths:
        try:
            data = read_firmware_bytes(path)
        except OSError as exc:
            # Distinguish read errors from "file readable but no marker" so users
            # with a mistyped path see a clear message instead of the misleading
            # "no ADV360_FIRMWARE_ID marker found" which implies a build issue.
            ok = False
            per_file.append(
                {
                    "path": str(path),
                    "marker": None,
                    "ok": False,
                    "problems": [f"could not read file: {exc.strerror or exc}"],
                }
            )
            continue
        if is_malformed_uf2(data):
            # A UF2-shaped but structurally invalid image is a corrupt build, not
            # an unmarked one; report it distinctly so it is not mistaken for
            # "valid file, no marker".
            ok = False
            per_file.append(
                {
                    "path": str(path),
                    "marker": None,
                    "ok": False,
                    "problems": ["malformed UF2 image (structural validation failed)"],
                }
            )
            continue
        try:
            fields = find_identifier_in_firmware(data)
        except AmbiguousFirmwareMarkerError as exc:
            ok = False
            per_file.append(
                {
                    "path": str(path),
                    "marker": None,
                    "ok": False,
                    "problems": [str(exc)],
                }
            )
            continue
        problems = validate(fields, args.expect_keyboard, args.expect_family, args.expect_side)
        if problems:
            ok = False
        per_file.append(
            {
                "path": str(path),
                "marker": fields,
                "ok": not problems,
                "problems": problems,
            }
        )

    if args.json:
        print(
            json.dumps(
                {
                    "ok": ok,
                    "expected": {
                        "keyboard": args.expect_keyboard,
                        "family": args.expect_family,
                        "side": args.expect_side,
                    },
                    "files": per_file,
                },
                indent=2,
                sort_keys=True,
            )
        )
    else:
        for entry in per_file:
            entry_path = entry["path"]
            entry_fields = entry["marker"]
            if entry_fields is None:
                # entry["problems"][0] is one of: "no ADV360_FIRMWARE_ID marker
                # found" (readable file, no marker), "malformed UF2 image …"
                # (corrupt UF2), or "could not read file: …" (OSError).
                print(f"{entry_path}: {entry['problems'][0]}")
                continue
            summary = ", ".join(f"{k}={v}" for k, v in sorted(entry_fields.items()))
            print(f"{entry_path}: {summary}")
            for problem in entry["problems"]:
                print(f"  ! {problem}")

    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
