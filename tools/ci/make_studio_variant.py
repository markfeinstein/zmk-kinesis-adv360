#!/usr/bin/env python3
"""Prepare the staged consuming config for the Studio/Clique CI build.

Run from the workflow with `python3 tools/ci/make_studio_variant.py <workspace>`.
The script adds CONFIG_ZMK_STUDIO on both halves, includes the studio_unlock
behavior, and rewrites one binding to `&studio_unlock`. The workflow still
applies the Studio RPC transport snippet only to the central/left half.
"""

from __future__ import annotations

import os
import re
import sys
import tempfile
from pathlib import Path

# Public extension-point comments in examples/consuming-config/config/adv360.keymap.
# Tests in tools/tests/test_studio_variant.py reference these constants directly.
_STUDIO_UNLOCK_SLOT_SENTINEL = "/* Optional Studio unlock binding slot. */"
_STUDIO_UNLOCK_INCLUDE_SENTINEL = (
    "/* Optional Studio unlock include can be inserted here. */\n"
)

# Pattern used to confirm the replacement already landed (idempotency check).
_studio_unlock_done_re = re.compile(
    re.escape(_STUDIO_UNLOCK_SLOT_SENTINEL) + r"[ \t]+&trans[ \t]+&studio_unlock(?=\s|$)"
)
_studio_unlock_include_re = re.compile(
    r"^[ \t]*#include[ \t]+<behaviors/studio_unlock\.dtsi>[ \t]*(?://.*)?$",
    re.MULTILINE,
)
_studio_conf_re = re.compile(r"^CONFIG_ZMK_STUDIO\s*=\s*(?P<value>[yn])\s*$")


def _conf_has_active_studio(text: str) -> bool:
    studio_value = None
    for line in text.splitlines():
        stripped = line.strip()
        if stripped.startswith("#"):
            continue
        match = _studio_conf_re.match(stripped)
        if match:
            studio_value = match.group("value")
    return studio_value == "y"


def _has_active_studio_unlock_include(text: str) -> bool:
    return _studio_unlock_include_re.search(text) is not None


def _validate_config_file(config: Path, path: Path) -> None:
    """Ensure *path* is a regular, non-symlink file inside *config*."""
    try:
        resolved_config = config.resolve(strict=True)
        resolved_path = path.resolve(strict=True)
    except (OSError, RuntimeError) as exc:
        raise SystemExit(f"cannot access config file {path}: {exc}") from exc

    try:
        resolved_path.relative_to(resolved_config)
    except ValueError as exc:
        raise SystemExit(f"config file escapes workspace: {path}") from exc

    for component in (path, *path.parents):
        try:
            component.relative_to(config)
        except ValueError:
            break
        if component.is_symlink():
            raise SystemExit(f"refusing to follow symlink in workspace config: {component}")

    if not path.is_file():
        raise SystemExit(f"config path is not a regular file: {path}")


def _read_config_file(config: Path, path: Path) -> str:
    _validate_config_file(config, path)
    return path.read_text()


def _studio_conf_text(text: str, note: str) -> str:
    """Return conf text with CONFIG_ZMK_STUDIO=y active.

    Each conf (including legacy ``adv360_*`` aliases) is processed
    independently, so a side with two differing alias files is never silently
    overwritten with the other file's contents.
    """
    if _conf_has_active_studio(text):
        return text
    return text + note + "CONFIG_ZMK_STUDIO=y\n"


def _atomic_write_text(config: Path, path: Path, text: str) -> None:
    """Replace *path* with *text* using a temp file in the verified directory."""
    _validate_config_file(config, path)
    fd, tmp_name = tempfile.mkstemp(
        prefix=f".{path.name}.", suffix=".tmp", dir=path.parent, text=True
    )
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            fh.write(text)
        _validate_config_file(config, path)
        os.replace(tmp_path, path)
    except BaseException:
        try:
            tmp_path.unlink()
        except OSError:
            pass
        raise


def _apply_writes(config: Path, writes: dict[Path, str]) -> None:
    """Apply staged writes with best-effort rollback on multi-file failure."""
    originals = {path: _read_config_file(config, path) for path in writes}
    replaced: list[Path] = []
    try:
        for path, text in writes.items():
            if text == originals[path]:
                continue
            _atomic_write_text(config, path, text)
            replaced.append(path)
    except BaseException:
        for path in reversed(replaced):
            try:
                _atomic_write_text(config, path, originals[path])
            except BaseException:
                pass
        raise


def _conf_paths(config: Path, side: str) -> list[Path]:
    paths = [config / f"adv360pro_{side}.conf", config / f"adv360_{side}.conf"]
    existing = [path for path in paths if path.exists()]
    for path in existing:
        _validate_config_file(config, path)
    if existing:
        return existing
    raise SystemExit(
        f"missing {side}-half config "
        f"(tried adv360pro_{side}.conf and adv360_{side}.conf in {config})"
    )


def main(workspace: Path) -> int:
    config = workspace / "config"

    left_paths = _conf_paths(config, "left")
    right_paths = _conf_paths(config, "right")

    keymap = config / "adv360.keymap"
    text = _read_config_file(config, keymap)
    if not _has_active_studio_unlock_include(text):
        needle = _STUDIO_UNLOCK_INCLUDE_SENTINEL
        occurrences = text.count(needle)
        if occurrences == 0:
            raise SystemExit(
                "cannot add Studio unlock include: "
                "Studio include extension point not found in keymap"
            )
        if occurrences > 1:
            raise SystemExit(
                "cannot add Studio unlock include: "
                f"Studio include extension point matched {occurrences} times; keep it unique"
            )
        text = text.replace(needle, needle + "#include <behaviors/studio_unlock.dtsi>\n", 1)
    if not _studio_unlock_done_re.search(text):
        # Use the per-slot extension-point comment to locate the exact binding that
        # should become &studio_unlock. Matching that comment rather than a
        # position-based regex ("first &trans &none in mod_layer") keeps the
        # replacement unambiguous even if the user reorders mod_layer bindings.
        sentinel = _STUDIO_UNLOCK_SLOT_SENTINEL
        if sentinel not in text:
            raise SystemExit(
                "cannot add Studio unlock binding: "
                f"Studio unlock slot extension point {sentinel!r} not found in keymap.  "
                "Add the extension-point comment on the same line as the target &trans &none slot."
            )
        # Replace "<extension point> &trans &none" → "<extension point> &trans &studio_unlock".
        # re.escape prevents the comment delimiters from being treated as regex metacharacters.
        slot_re = re.compile(
            re.escape(sentinel) + r"([ \t]+&trans)([ \t]+)&none(?=\s|$)"
        )
        new_text, count = slot_re.subn(
            lambda m: m.group(0).replace("&none", "&studio_unlock", 1),
            text,
        )
        if count == 0:
            raise SystemExit(
                "cannot add Studio unlock binding: "
                f"extension point {sentinel!r} found but no &trans &none follows it"
            )
        if count > 1:
            raise SystemExit(
                "cannot add Studio unlock binding: "
                f"extension point {sentinel!r} matched {count} slots; keep it unique"
            )
        text = new_text
    if (
        not _has_active_studio_unlock_include(text)
        or not _studio_unlock_done_re.search(text)
    ):
        raise SystemExit("Studio variant generation failed")
    writes: dict[Path, str] = {keymap: text}
    for path in left_paths:
        writes[path] = _studio_conf_text(
            _read_config_file(config, path),
            "\n# ZMK Studio compatibility template.\n",
        )
    for path in right_paths:
        writes[path] = _studio_conf_text(
            _read_config_file(config, path),
            "\n# Enable Studio symbols so the shared keymap can reference "
            "&studio_unlock.\n"
            "# Only the left build gets the Studio RPC snippet in CI/release builds.\n",
        )
    _apply_writes(config, writes)
    return 0


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("usage: make_studio_variant.py <workspace-dir>")
    raise SystemExit(main(Path(sys.argv[1])))
