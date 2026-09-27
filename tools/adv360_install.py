"""Copy Advantage 360 Pro UF2 firmware to the matching half.

The installer reads the ADV360_FIRMWARE_ID marker embedded in the firmware and,
when available, in the mounted bootloader's CURRENT.UF2. That prevents the usual
left/right mix-up while still allowing explicit overrides for older images.

Examples:

  # List mounted candidate bootloader volumes and any markers found.
  python3 tools/adv360_install.py --list

  # Install whichever half is currently mounted.
  python3 tools/adv360_install.py --left build/left.uf2 --right build/right.uf2

  # Dry-run a specific volume.
  python3 tools/adv360_install.py --left left.uf2 --right right.uf2 \
      --volume /Volumes/ADV360 --dry-run

  # Auto-select marked left/right UF2 files from a firmware directory.
  python3 tools/adv360_install.py --firmware-dir firmware --wait 60

  # Explain what the installer can see and what it would do next.
  python3 tools/adv360_install.py --doctor --firmware-dir firmware

  # Old bootloader images may not expose this module's marker in CURRENT.UF2.
  # In that case, explicitly state which half is mounted.
  python3 tools/adv360_install.py --left left.uf2 --right right.uf2 \
      --volume /Volumes/ADV360 --target-side left
"""

from __future__ import annotations

import argparse
import fnmatch
import getpass
import hashlib
import json
import os
import sys
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Dict, Iterable, List, Optional, TypedDict

from adv360_copy import copy_uf2

from adv360_firmware_id_lib import (
    AmbiguousFirmwareMarkerError,
    DEFAULT_KEYBOARD,
    FirmwareFileId,
    FirmwareTooLargeError,
    find_identifier_in_firmware,
    find_installed_identifier_in_current_uf2,
    is_malformed_uf2,
    marker_matches_keyboard,
    read_firmware_bytes,
    read_firmware_bytes_with_id,
    read_repo_version,
)


class _PlannedOp(TypedDict):
    volume: str
    side: Optional[str]
    image: str


class _ImageEntry(TypedDict):
    side: str
    path: Optional[str]
    status: str
    marker: Optional[Dict[str, str]]
    problems: List[str]


class _VolumeEntry(TypedDict):
    path: str
    side: Optional[str]
    currentUf2: Optional[str]
    marker: Optional[Dict[str, str]]
    markerProblem: Optional[str]


class DoctorReport(TypedDict):
    ok: bool
    volumes: List[_VolumeEntry]
    images: List[_ImageEntry]
    plannedOperations: List[_PlannedOp]
    problems: List[str]
    nextSteps: List[str]


_VERSION = read_repo_version()


class MalformedFirmwareError(ValueError):
    """Raised when a selected firmware image is UF2-shaped but malformed."""


class FirmwareReadError(ValueError):
    """Raised when a selected firmware image cannot be read safely."""


class FirmwareMarkerError(ValueError):
    """Raised when a selected firmware image has unsafe marker metadata."""


# Linux removable-media base directories scanned by default_search_roots().
# Kept as a module constant so tests can point it at temporary directories.
_LINUX_MEDIA_BASES = ("/media", "/run/media")


def default_search_roots() -> List[Path]:
    """Return the platform mount roots to scan for UF2 bootloader volumes.

    Linux mounts removable media at ``/media/<user>/<LABEL>`` or
    ``/run/media/<user>/<LABEL>``.  Scan per-user directories for the effective
    login/environment users only (including ``SUDO_USER`` when present) rather
    than every sibling under ``/media`` or ``/run/media``; otherwise automatic
    discovery can list or flash another user's UF2-like volume on shared hosts.
    The base directories are still included for distros that mount directly at
    ``/media/<LABEL>``.  ``discover_volumes`` de-duplicates overlapping roots by
    resolved path, so listing extra candidates here is harmless.
    """
    roots: List[Path] = [Path("/Volumes")]
    usernames = {
        user
        for user in (
            os.environ.get("USER"),
            os.environ.get("LOGNAME"),
            os.environ.get("SUDO_USER"),
            getpass.getuser(),
        )
        if user
    }
    for base_str in _LINUX_MEDIA_BASES:
        base = Path(base_str)
        for user in sorted(usernames):
            candidate = base / user
            try:
                if candidate.is_dir():
                    roots.append(candidate)
            except OSError:
                continue
        roots.append(base)
    roots.append(Path("/mnt"))
    return roots


def _windows_drive_letter_roots() -> List[Path]:
    """Return existing Windows drive-letter roots (D:-Z:) to scan for UF2 volumes."""
    if os.name != "nt":
        return []
    roots: List[Path] = []
    for letter in "DEFGHIJKLMNOPQRSTUVWXYZ":  # skip A/B (floppy) and C (system)
        candidate = Path(f"{letter}:/")
        try:
            if candidate.exists() and candidate.is_dir():
                roots.append(candidate)
        except OSError:
            continue
    return roots


# Windows drive roots are added lazily inside discover_volumes() so that module
# import has no side effects.

UF2_HINT_FILES = ("CURRENT.UF2", "INFO_UF2.TXT", "INDEX.HTM", "DETAILS.TXT")


def _non_negative_int(value: str) -> int:
    try:
        ivalue = int(value)
    except (TypeError, ValueError):
        raise argparse.ArgumentTypeError(f"invalid int value: {value!r}")
    if ivalue < 0:
        raise argparse.ArgumentTypeError(f"value must be >= 0, got {ivalue}")
    return ivalue


@dataclass(frozen=True)
class ImageInfo:
    path: Path
    fields: Optional[Dict[str, str]]
    file_id: Optional[FirmwareFileId] = None
    sha256: Optional[str] = None
    data: Optional[bytes] = None

    @property
    def side(self) -> Optional[str]:
        """Return ``'left'`` or ``'right'`` from *fields*.

        Returns ``None`` if the side value is absent or unrecognised.
        """
        if not self.fields:
            return None
        side = self.fields.get("side")
        return side if side in {"left", "right"} else None


@dataclass(frozen=True)
class VolumeInfo:
    path: Path
    current_uf2: Optional[Path]
    fields: Optional[Dict[str, str]]
    explicit_side: Optional[str] = None
    marker_problem: Optional[str] = None

    @property
    def marker_side(self) -> Optional[str]:
        """Return the trusted side from *fields*, ignoring any explicit override."""
        if not self.fields or not marker_matches_keyboard(self.fields):
            return None
        side = self.fields.get("side")
        return side if side in {"left", "right"} else None

    @property
    def side(self) -> Optional[str]:
        """Return the half's side: ``explicit_side`` if set, otherwise from *fields*.

        The marker side is trusted only when the marker belongs to this keyboard
        family.  Wrong-keyboard markers can carry a plausible ``side`` value,
        but they must not select an Advantage 360 half automatically.
        """
        if self.explicit_side:
            return self.explicit_side
        return self.marker_side


def scan_file(path: Path) -> Optional[Dict[str, str]]:
    """Return parsed firmware-ID fields for *path*, or ``None`` on read errors."""
    try:
        return find_identifier_in_firmware(read_firmware_bytes(path))
    except FirmwareTooLargeError:
        raise
    except OSError:
        return None


def scan_image_info(path: Path) -> ImageInfo:
    """Return selected image metadata, rejecting unsafe read errors explicitly."""
    try:
        data, file_id = read_firmware_bytes_with_id(path)
    except FirmwareTooLargeError:
        raise
    except OSError as exc:
        raise FirmwareReadError(f"{path}: could not read file: {exc}") from exc
    if is_malformed_uf2(data):
        raise MalformedFirmwareError(f"{path}: malformed UF2 image")
    try:
        fields = find_identifier_in_firmware(data)
    except AmbiguousFirmwareMarkerError as exc:
        raise FirmwareMarkerError(f"{path}: {exc}") from exc
    return ImageInfo(path, fields, file_id, hashlib.sha256(data).hexdigest(), data)


def _safe_exists(path: Path) -> bool:
    try:
        return path.exists()
    except OSError:
        return False


def _safe_is_dir(path: Path) -> bool:
    try:
        return path.is_dir()
    except OSError:
        return False


def images_refer_to_same_file(left: Path, right: Path) -> bool:
    """Return True when *left* and *right* name the same filesystem entry."""
    try:
        if left.resolve() == right.resolve():
            return True
    except OSError:
        pass
    try:
        if left.exists() and right.exists() and left.samefile(right):
            return True
    except OSError:
        pass
    return False


def _same_image_error(left: Path, right: Path) -> str:
    return f"left and right images must be different: {left} and {right} refer to the same file"


def _safe_iterdir(path: Path) -> List[Path]:
    try:
        return list(path.iterdir())
    except OSError:
        return []


def is_candidate_volume(path: Path) -> bool:
    """Return True if *path* looks like a mounted UF2 bootloader volume.

    Checks that *path* is a real (non-symlink) directory containing at least
    one of the hint files in :data:`UF2_HINT_FILES`.  Symlinks are rejected to
    avoid following unrelated mounts under e.g. ``/Volumes``.
    """
    if not _safe_is_dir(path):
        return False
    # Skip symlinks: real UF2 bootloaders mount as actual filesystems, and
    # following arbitrary symlinks under e.g. /Volumes can pull in unrelated
    # locations that happen to contain a CURRENT.UF2-shaped filename.
    try:
        if path.is_symlink():
            return False
    except OSError:
        return False
    return any(_safe_exists(path / hint) for hint in UF2_HINT_FILES)


def volume_info_for_path(
    path: Path,
    explicit_side: Optional[str] = None,
    warn_not_uf2: bool = False,
) -> Optional[VolumeInfo]:
    """Return a :class:`VolumeInfo` for *path*, or ``None`` if not a UF2 volume.

    When *warn_not_uf2* is ``True`` and *path* exists but fails the
    :func:`is_candidate_volume` check, a warning is printed to stderr.
    *explicit_side* overrides the side derived from ``CURRENT.UF2``.
    """
    if not is_candidate_volume(path):
        if warn_not_uf2 and _safe_exists(path):
            print(
                f"warning: {path} exists but does not look like a UF2 bootloader volume "
                f"(none of {UF2_HINT_FILES} found); skipping",
                file=sys.stderr,
            )
        return None
    current = path / "CURRENT.UF2"
    current_exists = _safe_exists(current)
    fields: Optional[Dict[str, str]] = None
    marker_problem: Optional[str] = None
    if current_exists:
        try:
            fields = find_installed_identifier_in_current_uf2(read_firmware_bytes(current))
        except AmbiguousFirmwareMarkerError as exc:
            marker_problem = str(exc)
        except (FirmwareTooLargeError, OSError):
            fields = None
    return VolumeInfo(
        path=path,
        current_uf2=current if current_exists else None,
        fields=fields,
        explicit_side=explicit_side,
        marker_problem=marker_problem,
    )


def discover_volumes(roots: Iterable[Path]) -> List[VolumeInfo]:
    """Scan *roots* for mounted Advantage 360 volumes.

    De-duplicates by resolved path so the same volume does not appear twice
    when multiple search roots overlap.  Returns a deterministically ordered
    list (first-seen wins on collision).
    """
    volumes: List[VolumeInfo] = []
    for root in [*roots, *_windows_drive_letter_roots()]:
        if not _safe_exists(root):
            continue
        children = (
            [root]
            if is_candidate_volume(root)
            else [p for p in _safe_iterdir(root) if _safe_is_dir(p)]
        )
        for child in children:
            volume = volume_info_for_path(child)
            if volume is None:
                continue
            volumes.append(volume)
    # Deterministic output: keep the first-seen VolumeInfo for each resolved
    # path so that a root appearing in multiple search locations does not
    # silently lose earlier entries.
    unique: Dict[Path, VolumeInfo] = {}
    for volume in volumes:
        try:
            key = volume.path.resolve()
        except OSError:
            key = volume.path.absolute()
        unique.setdefault(key, volume)
    return list(unique.values())


def _scan_selected_volumes(
    roots: Iterable[Path],
    explicit: Optional[List[Path]],
    warn_not_uf2: bool = True,
) -> List[VolumeInfo]:
    """Return explicit volumes (with optional warning on non-UF2), or
    auto-discover from *roots*."""
    if explicit:
        unique: Dict[Path, VolumeInfo] = {}
        for path in explicit:
            volume = volume_info_for_path(path, warn_not_uf2=warn_not_uf2)
            if volume is None:
                continue
            try:
                key = volume.path.resolve()
            except OSError:
                key = volume.path.absolute()
            unique.setdefault(key, volume)
        return list(unique.values())
    return discover_volumes(roots)


def wait_for_volumes(
    roots: Iterable[Path],
    explicit: Optional[List[Path]],
    timeout_sec: int,
    *,
    countdown: bool = False,
    roots_factory: Optional[Callable[[], Iterable[Path]]] = None,
) -> List[VolumeInfo]:
    """Poll for UF2 bootloader volumes until *timeout_sec* elapses.

    Calls :func:`_scan_selected_volumes` in a loop, sleeping 1 second between
    attempts.  In TTY mode (``countdown=True`` and stderr is a tty) a
    ``\\r``-based countdown is printed; in non-TTY/CI mode milestone lines are
    printed at 10-second intervals.  Returns the found volumes (possibly empty
    if the deadline elapsed without finding any).
    """
    roots = list(roots)
    deadline = time.monotonic() + timeout_sec
    # When auto-discovering (no explicit volumes), recompute the dynamic search
    # roots on every poll via *roots_factory*.  Linux mounts removable media at
    # /media/<user>/<LABEL> or /run/media/<user>/<LABEL>; the owning per-user
    # directory may not exist until the bootloader volume is plugged in mid-wait,
    # so a one-shot snapshot of the roots taken before the loop would never see
    # it.  With explicit volumes the roots are ignored, so keep the snapshot.
    message = "Waiting for UF2 bootloader volume"
    if explicit:
        message = f"Waiting for UF2 bootloader volume at {', '.join(str(p) for p in explicit)}"

    # In non-TTY mode (e.g. CI) avoid a new line every second; print once at
    # the start then only on 10-second boundaries to keep logs readable.
    use_tty = countdown and sys.stderr.isatty()
    if countdown and not use_tty:
        print(f"{message}...", file=sys.stderr)

    while True:
        if roots_factory is not None and not explicit:
            scan_roots: Iterable[Path] = roots_factory()
        else:
            scan_roots = roots
        volumes = _scan_selected_volumes(scan_roots, explicit, warn_not_uf2=False)
        now = time.monotonic()
        if volumes:
            if use_tty:
                print(f"\r{message}... found.                    ", file=sys.stderr)
            elif countdown:
                print(f"{message}... found.", file=sys.stderr)
            return volumes
        if now >= deadline:
            if use_tty:
                print(f"\r{message}... timed out.                    ", file=sys.stderr)
            elif countdown:
                print(f"{message}... timed out.", file=sys.stderr)
            return volumes
        if countdown:
            remaining = max(1, int(deadline - now))
            if use_tty:
                print(
                    f"\r{message}... {remaining}s remaining",
                    end="", file=sys.stderr, flush=True,
                )
            elif remaining % 10 == 0:
                print(f"{message}... {remaining}s remaining", file=sys.stderr)
        time.sleep(1)


def _warn_if_ambiguous_images(matches: List[Path], side: str, kind: str) -> None:
    """Warn (without changing the result) when several images match *side*.

    ``discover_image_for_side`` deliberately keeps "first wins", but silently
    picking one of several candidates can flash a stale build, so surface the
    ignored matches and point the user at the explicit ``--left``/``--right``
    flags.
    """
    if len(matches) > 1:
        ignored = ", ".join(str(p) for p in matches[1:])
        print(
            f"warning: {len(matches)} {kind}-matched {side} images found; "
            f"using {matches[0]} (ignoring: {ignored}). "
            f"Pass --{side} explicitly to choose one.",
            file=sys.stderr,
        )


def _append_problem_once(problems: Optional[List[str]], problem: str) -> None:
    if problems is not None and problem not in problems:
        problems.append(problem)


def discover_image_for_side(
    firmware_dir: Path,
    side: str,
    force: bool,
    problems: Optional[List[str]] = None,
) -> Optional[Path]:
    """Return the best matching UF2 image path in *firmware_dir* for *side*.

    Prefers images with a matching ADV360 firmware-ID marker, then falls back to
    conservative filename patterns when no marker is present and *force* is True.
    Returns ``None`` if no candidate is found. Ambiguous firmware-ID markers are
    never selected; when *problems* is provided they are appended there so CLI
    diagnostics can name the skipped unsafe candidate.
    """
    # Collect candidates in sorted order, de-duplicating by resolved path so that
    # case-insensitive filesystems (macOS APFS/HFS+, Windows NTFS) do not return
    # the same file twice.  An explicit list preserves the "first wins" intent
    # without relying on dict insertion-order behaviour.
    seen_keys: set[Path] = set()
    candidates: List[Path] = []
    try:
        firmware_root = firmware_dir.resolve()
    except OSError:
        firmware_root = firmware_dir.absolute()
    for candidate in sorted(
        (p for p in firmware_dir.rglob("*") if p.suffix.lower() == ".uf2"),
        key=lambda p: str(p.relative_to(firmware_dir)).lower(),
    ):
        try:
            if candidate.is_symlink() or not candidate.is_file():
                continue
        except OSError:
            continue
        try:
            key = candidate.resolve()
        except OSError:
            key = candidate.absolute()
        try:
            key.relative_to(firmware_root)
        except ValueError:
            try:
                key.relative_to(firmware_dir.absolute())
            except ValueError:
                continue
        if key not in seen_keys:
            seen_keys.add(key)
            candidates.append(candidate)

    # Prefer embedded markers for this keyboard, because filenames are not
    # standardized across cloud/local builders.  Marked images for other
    # keyboards are ignored here even under --force; force only enables the
    # legacy filename fallback below.
    marker_matches: List[Path] = []
    for candidate in candidates:
        try:
            fields = scan_file(candidate)
        except FirmwareTooLargeError:
            continue
        except AmbiguousFirmwareMarkerError as exc:
            _append_problem_once(problems, f"{candidate}: {exc}")
            continue
        info = ImageInfo(candidate, fields)
        if info.fields is not None and info.side == side and marker_matches_keyboard(info.fields):
            marker_matches.append(candidate)
    if marker_matches:
        _warn_if_ambiguous_images(marker_matches, side, "marker")
        return marker_matches[0]

    if not force:
        return None

    # --force allows legacy/unmarked images. Fall back to common filename
    # conventions only when the caller has opted out of marker validation. Keep
    # matching conservative: avoid arbitrary substring matches such as
    # "bright.uf2" being treated as a right-half image.
    side_patterns = (
        f"{side}.uf2",
        f"{side}-*.uf2",
        f"{side}_*.uf2",
        f"*-{side}.uf2",
        f"*_{side}.uf2",
        f"*-{side}-*.uf2",
        f"*_{side}_*.uf2",
    )
    filename_matches: List[Path] = []
    for candidate in candidates:
        try:
            data = read_firmware_bytes(candidate)
        except (FirmwareTooLargeError, OSError):
            continue
        try:
            fields = find_identifier_in_firmware(data)
        except AmbiguousFirmwareMarkerError:
            continue
        if fields is not None:
            continue
        if is_malformed_uf2(data):
            continue
        lower = candidate.name.lower()
        if not any(fnmatch.fnmatchcase(lower, pattern) for pattern in side_patterns):
            continue
        filename_matches.append(candidate)
    if filename_matches:
        _warn_if_ambiguous_images(filename_matches, side, "filename")
        return filename_matches[0]
    return None


def require_adv360_image(info: ImageInfo, side_name: str, force: bool) -> None:
    """Raise ValueError if *info* is not a valid image for *side_name*.

    When *force* is True, all three validation checks are bypassed: missing
    marker, wrong keyboard/family, and wrong side.  A warning is printed to
    stderr when the marker is absent or when a marker is present but mismatches
    the keyboard or side.
    """
    if info.fields is None:
        if force:
            # No marker present; --force permits installation of unmarked images
            # without any validation.  Both keyboard and side checks are skipped
            # below when force=True, so the caller must verify the image manually.
            print(
                f"warning: {info.path}: --force accepted despite missing "
                "ADV360_FIRMWARE_ID marker; image may not be ADV360 firmware",
                file=sys.stderr,
            )
            return
        raise ValueError(
            f"{info.path}: no ADV360_FIRMWARE_ID marker found. "
            "Refusing to install without --force."
        )
    side = info.fields.get("side")
    if not marker_matches_keyboard(info.fields):
        if not force:
            raise ValueError(
                f"{info.path}: marker is not for {DEFAULT_KEYBOARD} "
                f"(keyboard={info.fields.get('keyboard')!r} "
                f"family={info.fields.get('family')!r})"
            )
        print(
            f"warning: {info.path}: --force accepted despite wrong-keyboard marker "
            f"(keyboard={info.fields.get('keyboard')!r} "
            f"family={info.fields.get('family')!r})",
            file=sys.stderr,
        )
    if side != side_name:
        if not force:
            raise ValueError(f"{info.path}: marker says side={side}, expected {side_name}")
        print(
            f"warning: {info.path}: --force accepted despite wrong-side marker "
            f"(marker says side={side!r}, expected {side_name!r})",
            file=sys.stderr,
        )


def apply_target_side(
    volume: VolumeInfo,
    target_side: str,
    *,
    allow_marker_conflict: bool = False,
) -> VolumeInfo:
    """Return *volume* with an explicit side after checking trusted markers.

    Generic ``--target-side`` and ``--force`` must not silently override a known
    mounted-half marker. The only exception is the explicit wrong-side recovery
    mode, where the caller has already selected one volume and confirmed the
    physical half out of band.
    """
    marker_side = volume.marker_side
    if marker_side is not None and marker_side != target_side and not allow_marker_conflict:
        raise ValueError(
            f"{volume.path}: --target-side {target_side} conflicts with "
            f"CURRENT.UF2 marker side={marker_side}"
        )
    return VolumeInfo(
        volume.path,
        volume.current_uf2,
        volume.fields,
        target_side,
        volume.marker_problem,
    )


def classify_install_error(message: str) -> str:
    """Return a stable machine-readable installer error code for *message*."""
    if "target side is unknown" in message or "cannot determine mounted half" in message:
        return "unknown_target_side"
    if "--target-side requires exactly one volume" in message:
        return "target_side_requires_one_volume"
    if "conflicts with CURRENT.UF2 marker side" in message:
        return "target_marker_conflict"
    if "No candidate UF2 bootloader volumes found" in message:
        return "no_candidate_volumes"
    if "no longer looks like a UF2 bootloader volume" in message or "volume does not exist" in message:
        return "volume_disappeared"
    if "copy failed" in message:
        return "copy_failed"
    if "malformed UF2 image" in message:
        return "malformed_firmware"
    if "marker says side=" in message:
        return "image_side_mismatch"
    if "marker is not for" in message:
        return "image_keyboard_mismatch"
    if "no ADV360_FIRMWARE_ID marker found" in message:
        return "image_marker_missing"
    if "left and right images must be different" in message:
        return "duplicate_image"
    if "--recover-wrong-side cannot be combined with --force" in message:
        return "wrong_side_recovery_force_forbidden"
    if "--recover-wrong-side" in message:
        return "wrong_side_recovery_invalid"
    return "installer_error"


def choose_image(volume: VolumeInfo, left: ImageInfo, right: ImageInfo, force: bool) -> ImageInfo:
    """Return the image matching the mounted volume's keyboard half.

    Raises :class:`ValueError` if the half cannot be determined from the
    volume, regardless of *force*.  ``--force`` only bypasses marker
    validation in :func:`require_adv360_image`; it does not guess the half.
    """
    side = volume.side
    if side == "left":
        return left
    if side == "right":
        return right
    if force:
        raise ValueError(
            f"{volume.path}: target side is unknown. Use --target-side left/right; "
            "--force only skips marker validation, it does not guess the half."
        )
    raise ValueError(
        f"{volume.path}: cannot determine mounted half from CURRENT.UF2. "
        "Use --target-side left or --target-side right after verifying the physical half."
    )



def volume_to_json(volume: VolumeInfo) -> _VolumeEntry:
    """Serialise *volume* to a ``_VolumeEntry`` dict for JSON output."""
    return _VolumeEntry(
        path=str(volume.path),
        side=volume.side,
        currentUf2=str(volume.current_uf2) if volume.current_uf2 else None,
        marker=volume.fields,
        markerProblem=volume.marker_problem,
    )


def fmt_fields(fields: Optional[Dict[str, str]]) -> str:
    """Return a concise human-readable summary of *fields*, or ``"no marker"``."""
    if fields is None:
        return "no marker"
    interesting = ["keyboard", "family", "model", "variant", "side", "version"]
    return ", ".join(f"{k}={fields[k]}" for k in interesting if k in fields)


def _image_doctor_entry(path: Optional[Path], expected_side: str, force: bool) -> _ImageEntry:
    """Build a doctor-report image entry for *path*, capturing validation errors as status."""
    if path is None:
        return _ImageEntry(
            side=expected_side,
            path=None,
            status="missing",
            marker=None,
            problems=["no image selected"],
        )
    if not path.exists():
        return _ImageEntry(
            side=expected_side,
            path=str(path),
            status="error",
            marker=None,
            problems=[f"{path}: file not found"],
        )
    if not path.is_file():
        return _ImageEntry(
            side=expected_side,
            path=str(path),
            status="error",
            marker=None,
            problems=[f"{path}: not a file"],
        )
    try:
        info = scan_image_info(path)
    except FirmwareTooLargeError as exc:
        return _ImageEntry(
            side=expected_side,
            path=str(path),
            status="error",
            marker=None,
            problems=[f"{path}: {exc}"],
        )
    except (MalformedFirmwareError, FirmwareReadError, FirmwareMarkerError) as exc:
        return _ImageEntry(
            side=expected_side,
            path=str(path),
            status="error",
            marker=None,
            problems=[str(exc)],
        )
    fields = info.fields
    problems: List[str] = []
    status = "ok"
    try:
        require_adv360_image(info, expected_side, force)
    except ValueError as exc:
        status = "error"
        problems.append(str(exc))
    return _ImageEntry(
        side=expected_side,
        path=str(path),
        status=status,
        marker=fields,
        problems=problems,
    )


def build_doctor_report(
    volumes: List[VolumeInfo],
    left: Optional[Path],
    right: Optional[Path],
    force: bool,
) -> DoctorReport:
    """Build a structured diagnostic report for the current firmware installation state.

    ``images[0]`` is always the left-half entry and ``images[1]`` is always the
    right-half entry by construction order.
    """
    images = [_image_doctor_entry(left, "left", force), _image_doctor_entry(right, "right", force)]
    problems: List[str] = []
    next_steps: List[str] = []
    same_image_problem: Optional[str] = None
    if left is not None and right is not None:
        try:
            left_is_file = left.exists() and left.is_file()
            right_is_file = right.exists() and right.is_file()
        except OSError:
            left_is_file = False
            right_is_file = False
        if left_is_file and right_is_file and images_refer_to_same_file(left, right):
            same_image_problem = _same_image_error(left, right)

    if not volumes:
        problems.append("No candidate UF2 bootloader volumes found.")
        next_steps.append("Put one half into bootloader mode, or pass --volume /path/to/UF2.")
    for volume in volumes:
        if volume.marker_problem:
            problems.append(f"{volume.path}: {volume.marker_problem}")
        if volume.side not in {"left", "right"}:
            problems.append(f"{volume.path}: mounted half is unknown")
            next_steps.append(
                f"If you verified {volume.path} physically, rerun with "
                f"--target-side left or --target-side right."
            )

    for image in images:
        if image["status"] != "ok":
            problems.extend(image["problems"])
    if same_image_problem:
        problems.append(same_image_problem)
    if any(image["status"] == "missing" for image in images):
        next_steps.append(
            "Pass --firmware-dir build-output, or pass both "
            "--left left.uf2 and --right right.uf2."
        )

    planned: List[_PlannedOp] = []
    if not same_image_problem and all(image["status"] == "ok" for image in images):
        left_path = images[0]["path"]
        right_path = images[1]["path"]
        assert left_path is not None
        assert right_path is not None
        left_info = ImageInfo(Path(left_path), images[0].get("marker"))
        right_info = ImageInfo(Path(right_path), images[1].get("marker"))
        for volume in volumes:
            try:
                planned_image = choose_image(volume, left_info, right_info, force)
                planned.append(_PlannedOp(
                    volume=str(volume.path),
                    side=volume.side,
                    image=str(planned_image.path),
                ))
            except ValueError as exc:
                problems.append(str(exc))

    if not problems and planned:
        next_steps.append(
            "Ready: rerun without --doctor to copy the matching "
            "UF2 to each mounted half."
        )
    elif not next_steps:
        next_steps.append("Resolve the listed problems, then rerun --doctor.")

    return DoctorReport(
        ok=not problems,
        volumes=[volume_to_json(v) for v in volumes],
        images=images,
        plannedOperations=planned,
        problems=problems,
        nextSteps=next_steps,
    )


def print_doctor_report(report: DoctorReport) -> None:
    """Print a human-readable summary of *report* to stdout.

    ``report["images"][0]`` is always the left-half entry and
    ``report["images"][1]`` is always the right-half entry by construction.
    """
    print("Advantage 360 Pro installer doctor")
    print(f"Status: {'ok' if report['ok'] else 'needs attention'}")
    print("\nVolumes:")
    if not report["volumes"]:
        print("  - none found")
    else:
        for volume in report["volumes"]:
            print(
                f"  - {volume['path']}: "
                f"side={volume.get('side') or 'unknown'}; "
                f"{volume.get('markerProblem') or fmt_fields(volume.get('marker'))}",
            )
    print("\nImages:")
    for image in report["images"]:
        path = image.get("path") or "not selected"
        print(f"  - {image['side']}: {path}; status={image['status']}")
        for problem in image.get("problems", []):
            print(f"    ! {problem}")
    if report["plannedOperations"]:
        print("\nPlanned operations:")
        for op in report["plannedOperations"]:
            print(f"  - {op['volume']} ({op.get('side') or 'unknown'}) <- {op['image']}")
    if report["problems"]:
        print("\nProblems:")
        for problem in report["problems"]:
            print(f"  - {problem}")
    print("\nNext steps:")
    for step in report["nextSteps"]:
        print(f"  - {step}")


def _collect_volumes(args: argparse.Namespace) -> List[VolumeInfo]:
    """Scan for UF2 volumes, waiting up to *wait* seconds if none are found immediately."""
    explicit = args.volume
    search_roots = default_search_roots()
    volumes = _scan_selected_volumes(search_roots, explicit)

    if args.wait <= 0:
        return volumes

    if volumes:
        return volumes

    return wait_for_volumes(
        search_roots,
        explicit,
        args.wait,
        countdown=args.wait_countdown and not args.json,
        roots_factory=default_search_roots,
    )


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("--version", action="version", version=f"%(prog)s {_VERSION}")
    parser.add_argument("--left", type=Path, help="left-half UF2 image")
    parser.add_argument("--right", type=Path, help="right-half UF2 image")
    parser.add_argument(
        "--firmware-dir",
        type=Path,
        help="directory containing left/right UF2 images; markers are used to select files",
    )
    parser.add_argument(
        "--volume",
        action="append",
        type=Path,
        help="mounted UF2 volume; repeatable",
    )
    parser.add_argument(
        "--target-side",
        choices=("left", "right"),
        help="side of the mounted volume when CURRENT.UF2 has no marker",
    )
    parser.add_argument(
        "--list",
        action="store_true",
        help="list candidate bootloader volumes and exit",
    )
    parser.add_argument(
        "--doctor",
        action="store_true",
        help="inspect volumes/images and print next flashing steps without copying",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="show what would be copied without writing",
    )
    parser.add_argument(
        "--progress",
        action="store_true",
        help="print firmware transfer progress to stderr",
    )
    parser.add_argument(
        "--notify",
        action="store_true",
        help="accepted for wrapper compatibility; notifications are handled by outer tooling",
    )
    parser.add_argument(
        "--wait",
        type=_non_negative_int,
        metavar="SECONDS",
        default=0,
        help="wait up to SECONDS for a UF2 volume to appear",
    )
    parser.add_argument(
        "--wait-countdown",
        action="store_true",
        help="print a visible countdown while waiting for a UF2 volume (requires --wait)",
    )
    parser.add_argument(
        "--force",
        action="store_true",
        help="allow legacy images without matching markers; never overrides known target identity or wrong-side recovery validation",
    )
    parser.add_argument(
        "--recover-wrong-side",
        action="store_true",
        help=(
            "explicitly recover one selected physical half whose CURRENT.UF2 "
            "marker reports the opposite side; requires --volume and --target-side"
        ),
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="emit machine-readable JSON for --list, --doctor, or install operations",
    )
    args = parser.parse_args()
    if args.wait_countdown and args.wait <= 0:
        parser.error("--wait-countdown requires --wait > 0")

    operations: List[Dict[str, object]] = []

    def install_error(message: str, code: Optional[str] = None) -> int:
        error = {"code": code or classify_install_error(message), "message": message}
        if args.json:
            print(json.dumps({"operations": operations, "error": error}, indent=2))
            return 1
        raise SystemExit(message)

    if args.recover_wrong_side and args.force:
        return install_error(
            "--recover-wrong-side cannot be combined with --force; recovery requires trusted images with exact keyboard and target-side markers",
            "wrong_side_recovery_force_forbidden",
        )

    firmware_dir_problem: Optional[str] = None
    if args.firmware_dir:
        if not args.firmware_dir.is_dir():
            return install_error(f"{args.firmware_dir}: not a directory")
        firmware_dir_problems: List[str] = []
        args.left = args.left or discover_image_for_side(
            args.firmware_dir, "left", args.force, firmware_dir_problems
        )
        args.right = args.right or discover_image_for_side(
            args.firmware_dir, "right", args.force, firmware_dir_problems
        )
        if not args.left or not args.right:
            firmware_dir_problem = (
                f"{args.firmware_dir}: could not find both left and right UF2 images. "
                "Enable CONFIG_ADV360_FIRMWARE_ID in both halves, "
                "or pass --left/--right explicitly."
            )
            if firmware_dir_problems:
                firmware_dir_problem += " Skipped unsafe candidates: " + "; ".join(
                    firmware_dir_problems
                )
            # In --doctor mode the problem is injected into the report so the
            # user gets full context alongside any other issues found.  In
            # --list mode the firmware images are irrelevant — only volume
            # discovery matters, so the missing-images error is deferred.
            # In all other modes fail immediately — no further logic should
            # run with missing images.
            if not args.doctor and not args.list:
                return install_error(firmware_dir_problem)

    if args.recover_wrong_side:
        if not args.target_side:
            return install_error(
                "--recover-wrong-side requires --target-side left/right",
                "wrong_side_recovery_invalid",
            )
        if not args.volume or len(args.volume) != 1:
            return install_error(
                "--recover-wrong-side requires exactly one explicit --volume",
                "wrong_side_recovery_invalid",
            )

    volumes = _collect_volumes(args)

    if args.recover_wrong_side:
        if len(volumes) != 1:
            return install_error(
                "--recover-wrong-side selected volume is missing or ambiguous",
                "wrong_side_recovery_invalid",
            )
        marker_side = volumes[0].marker_side
        if marker_side not in {"left", "right"}:
            return install_error(
                f"{volumes[0].path}: --recover-wrong-side requires a trusted CURRENT.UF2 marker for the opposite side",
                "wrong_side_recovery_invalid",
            )
        if marker_side == args.target_side:
            return install_error(
                f"{volumes[0].path}: --recover-wrong-side target {args.target_side} already matches CURRENT.UF2 marker",
                "wrong_side_recovery_invalid",
            )

    if args.target_side:
        if len(volumes) != 1:
            return install_error("--target-side requires exactly one volume")
        try:
            volumes = [
                apply_target_side(
                    volumes[0],
                    args.target_side,
                    allow_marker_conflict=args.recover_wrong_side,
                )
            ]
        except ValueError as exc:
            return install_error(str(exc))

    if args.doctor:
        report = build_doctor_report(volumes, args.left, args.right, args.force)
        if firmware_dir_problem:
            report["problems"].insert(0, firmware_dir_problem)
            report["ok"] = False
        if args.json:
            print(json.dumps(report, indent=2))
        else:
            print_doctor_report(report)
        return 0 if report["ok"] else 1

    if args.list:
        if args.json:
            print(json.dumps({"volumes": [volume_to_json(v) for v in volumes]}, indent=2))
            return 0 if volumes else 1
        if not volumes:
            print("No candidate UF2 bootloader volumes found.")
            return 1
        for volume in volumes:
            marker_summary = volume.marker_problem or fmt_fields(volume.fields)
            print(f"{volume.path}: side={volume.side or 'unknown'}; {marker_summary}")
        return 0

    if not args.left or not args.right:
        return install_error("--left and --right are required unless --list or --doctor is used")
    if not volumes:
        return install_error("No candidate UF2 bootloader volumes found. Use --volume to specify one.")

    for _img_path in (args.left, args.right):
        if not _img_path.exists():
            return install_error(f"{_img_path}: file not found")
        if not _img_path.is_file():
            return install_error(f"{_img_path}: not a file")
    if images_refer_to_same_file(args.left, args.right):
        return install_error(_same_image_error(args.left, args.right))

    try:
        left = scan_image_info(args.left)
        right = scan_image_info(args.right)
    except (FirmwareTooLargeError, MalformedFirmwareError, FirmwareReadError, FirmwareMarkerError) as exc:
        return install_error(str(exc))
    try:
        require_adv360_image(left, "left", args.force)
        require_adv360_image(right, "right", args.force)
    except ValueError as exc:
        return install_error(str(exc))

    for volume in volumes:
        if not volume.path.exists():
            return install_error(f"{volume.path}: volume does not exist")
        # Re-read CURRENT.UF2 in case a bootloader half remounted at the same path.
        fresh = volume_info_for_path(volume.path)
        if fresh is None:
            return install_error(f"{volume.path}: no longer looks like a UF2 bootloader volume")
        if volume.explicit_side:
            if args.recover_wrong_side:
                fresh_marker_side = fresh.marker_side
                if fresh_marker_side not in {"left", "right"} or fresh_marker_side == volume.explicit_side:
                    return install_error(
                        f"{volume.path}: --recover-wrong-side remount revalidation failed "
                        f"(CURRENT.UF2 side={fresh_marker_side or 'unknown'}, target={volume.explicit_side})",
                        "wrong_side_recovery_invalid",
                    )
            try:
                volume = apply_target_side(
                    fresh,
                    volume.explicit_side,
                    allow_marker_conflict=args.recover_wrong_side,
                )
            except ValueError as exc:
                return install_error(str(exc))
        else:
            volume = fresh
        if volume.marker_problem:
            marker_problem = f"{volume.path}: {volume.marker_problem}"
            if volume.explicit_side is None:
                return install_error(marker_problem)
            if not args.json:
                print(
                    f"warning: {marker_problem}; using explicit --target-side={volume.explicit_side}",
                    file=sys.stderr,
                )
        try:
            image = choose_image(volume, left, right, args.force)
        except ValueError as exc:
            return install_error(str(exc))
        if not args.json:
            print(f"{volume.path}: side={volume.side}; installing {image.path.name}")
        try:
            dst = copy_uf2(
                image.path, volume.path, args.dry_run,
                quiet=args.json, progress=args.progress,
                expected_file_id=image.file_id,
                expected_sha256=image.sha256,
                source_bytes=image.data,
            )
        except (OSError, ValueError) as exc:
            message = f"{image.path} -> {volume.path}: copy failed: {exc}"
            if args.json:
                print(json.dumps({
                    "operations": operations,
                    "error": {"code": "copy_failed", "message": message},
                }, indent=2))
                return 1
            raise SystemExit(message) from exc
        operations.append(
            {
                "volume": str(volume.path),
                "side": volume.side,
                "image": str(image.path),
                "destination": str(dst),
                "dryRun": args.dry_run,
                "copied": not args.dry_run,
                "volumeMarker": volume.fields,
                "volumeMarkerProblem": volume.marker_problem,
                "imageMarker": image.fields,
            }
        )

    if args.json:
        print(json.dumps({"operations": operations}, indent=2))

    return 0


def cli() -> int:
    try:
        return main()
    except KeyboardInterrupt:
        print("Interrupted", file=sys.stderr)
        return 130


if __name__ == "__main__":
    raise SystemExit(cli())
