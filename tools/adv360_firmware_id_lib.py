"""Shared ADV360 firmware identifier scanning helpers."""

from __future__ import annotations

from importlib import metadata as importlib_metadata
import os
import re
import stat
import struct
from pathlib import Path
from typing import Dict, List, Optional, Set, Tuple, cast

MARKER_RE = re.compile(
    rb"ADV360_FIRMWARE_ID:v(?P<version>[0-9]+);"
    rb"(?P<body>(?:[A-Za-z0-9_]+=[^;\x00\r\n]*;)*)"
)

UF2_BLOCK_SIZE = 512
UF2_MAGIC_START0 = 0x0A324655
UF2_MAGIC_START1 = 0x9E5D5157
UF2_MAGIC_END = 0x0AB16F30
UF2_PAYLOAD_OFFSET = 32
UF2_MAX_PAYLOAD_SIZE = 476
DEFAULT_KEYBOARD = "kinesis_advantage360_pro"
DEFAULT_FAMILY = "kinesis_advantage360"
LEGACY_KEYBOARD = "adv360pro"
_PACKAGE_DISTRIBUTION = "adv360-tools"
MAX_FIRMWARE_SCAN_BYTES = 64 * 1024 * 1024
_INVALID_UF2 = object()
_MALFORMED_UF2 = object()
FirmwareFileId = Tuple[int, int]


class FirmwareTooLargeError(OSError):
    """Raised when a firmware file is too large to scan safely."""


class AmbiguousFirmwareMarkerError(ValueError):
    """Raised when distinct firmware-ID markers are found in one image."""

    def __init__(self, markers: List[Dict[str, str]]):
        self.markers = markers
        summaries = "; ".join(_format_marker(marker) for marker in markers)
        super().__init__(
            f"ambiguous ADV360_FIRMWARE_ID markers found "
            f"({len(markers)} distinct markers: {summaries})"
        )


def _format_marker(fields: Dict[str, str]) -> str:
    interesting = ("keyboard", "family", "side", "version")
    return ", ".join(f"{key}={fields.get(key)!r}" for key in interesting if key in fields)


def _marker_key(fields: Dict[str, str]) -> Tuple[Tuple[str, str], ...]:
    return tuple(sorted(fields.items()))


def _append_unique_marker(
    markers: List[Dict[str, str]],
    seen: Set[Tuple[Tuple[str, str], ...]],
    fields: Dict[str, str],
) -> None:
    key = _marker_key(fields)
    if key not in seen:
        seen.add(key)
        markers.append(fields)


def _single_marker_or_none(markers: List[Dict[str, str]]) -> Optional[Dict[str, str]]:
    if len(markers) > 1:
        raise AmbiguousFirmwareMarkerError(markers)
    return markers[0] if markers else None


def read_firmware_bytes_with_id(
    path: Path,
    max_bytes: int = MAX_FIRMWARE_SCAN_BYTES,
) -> Tuple[bytes, FirmwareFileId]:
    """Read *path* and return bytes plus the opened file's identity.

    Host tools scan removable-volume ``CURRENT.UF2`` files and user-supplied
    firmware directories.  A conservative size bound avoids loading arbitrary
    huge files into memory while remaining far above expected ZMK UF2 sizes.
    Non-regular files (FIFOs, character devices) are rejected via the opened
    file descriptor (fstat), and the opened file is checked against the pre-open
    stat result to close the TOCTOU window between stat and open.  On POSIX
    platforms, O_NONBLOCK prevents blocking on FIFOs even if the path is swapped
    between the pre-check and the actual open.
    """
    if path.is_symlink():
        raise OSError(f"not a regular file: {path}")
    # Quick pre-check to give a clear error without opening.
    st = path.stat()  # raises OSError if path does not exist or is inaccessible
    if not stat.S_ISREG(st.st_mode):
        raise OSError(f"not a regular file: {path}")
    # Use O_NONBLOCK where available so that a path swapped to a FIFO between
    # the stat() above and the open() here will not block indefinitely.
    open_flags = os.O_RDONLY | getattr(os, "O_BINARY", 0)
    _have_nonblock = hasattr(os, "O_NONBLOCK")
    if _have_nonblock:
        open_flags |= os.O_NONBLOCK
    open_flags |= getattr(os, "O_NOFOLLOW", 0)
    fd: Optional[int] = None
    try:
        fd = os.open(str(path), open_flags)
        fd_st = os.fstat(fd)
        if not stat.S_ISREG(fd_st.st_mode):
            raise OSError(f"not a regular file after open: {path}")
        if (fd_st.st_dev, fd_st.st_ino) != (st.st_dev, st.st_ino):
            raise OSError(f"file changed while opening: {path}")
        size = fd_st.st_size
        if size > max_bytes:
            raise FirmwareTooLargeError(
                f"firmware file is too large to scan safely ({size} bytes > {max_bytes} bytes)"
            )
        # Clear O_NONBLOCK before reading so large regular files work normally.
        if _have_nonblock:
            import fcntl
            flags = fcntl.fcntl(fd, fcntl.F_GETFL)
            fcntl.fcntl(fd, fcntl.F_SETFL, flags & ~os.O_NONBLOCK)
        with os.fdopen(fd, "rb", closefd=False) as fh:
            data = fh.read(max_bytes + 1)
    finally:
        if fd is not None:
            os.close(fd)
    if len(data) > max_bytes:
        raise FirmwareTooLargeError(
            f"firmware file is too large to scan safely (>{max_bytes} bytes)"
        )
    return data, (fd_st.st_dev, fd_st.st_ino)


def read_firmware_bytes(path: Path, max_bytes: int = MAX_FIRMWARE_SCAN_BYTES) -> bytes:
    """Read *path* after rejecting files larger than *max_bytes*."""
    data, _file_id = read_firmware_bytes_with_id(path, max_bytes)
    return data


def read_repo_version() -> str:
    """Return the firmware/tool version string.

    Prefer the repository ``VERSION`` file so source checkouts and firmware
    build scripts keep their existing release tag source of truth. Installed
    wheels do not include that repository-level file, so fall back to the
    installed package metadata before reporting ``"unknown"``.
    """
    try:
        # VERSION file might be in parent directory (repo root) or next to the script
        version_file = Path(__file__).resolve().parent.parent / "VERSION"
        if not version_file.exists():
            version_file = Path(__file__).resolve().parent / "VERSION"
        return version_file.read_text().strip()
    except OSError:
        pass

    try:
        return f"v{importlib_metadata.version(_PACKAGE_DISTRIBUTION)}"
    except importlib_metadata.PackageNotFoundError:
        return "unknown"


def marker_matches_keyboard(
    fields: Dict[str, str],
    expect_keyboard: str = DEFAULT_KEYBOARD,
    expect_family: str = DEFAULT_FAMILY,
) -> bool:
    """Return True if *fields* describes the expected keyboard/family pair.

    Accepts both the current ``kinesis_advantage360_pro`` / ``kinesis_advantage360``
    naming and the legacy ``adv360pro`` keyboard name emitted by v1 firmware,
    provided *expect_keyboard* and *expect_family* are the current defaults.
    """
    if fields.get("keyboard") == expect_keyboard and fields.get("family") == expect_family:
        return True
    # Backward compatibility for v1 markers emitted before the module adopted
    # the longer keyboard/family names.
    return (
        expect_keyboard == DEFAULT_KEYBOARD
        and expect_family == DEFAULT_FAMILY
        and fields.get("keyboard") == LEGACY_KEYBOARD
        and fields.get("family") in {None, "", DEFAULT_FAMILY}
    )


def parse_fields(body: bytes) -> Dict[str, str]:
    """Parse the semicolon-separated ``key=value`` body from a firmware marker.

    *body* is decoded as ASCII with ``errors="ignore"`` so non-ASCII bytes are
    dropped rather than raising.  Parts that contain no ``=`` are silently
    skipped; malformed entries are not errors.  Values that contain ``=`` are
    preserved (the split is on the first ``=`` only).  Returns an empty dict
    for empty input.
    """
    fields: Dict[str, str] = {}
    for part in body.decode("ascii", errors="ignore").split(";"):
        if not part or "=" not in part:
            continue
        key, value = part.split("=", 1)
        fields[key] = value
    return fields


def find_identifier(data: bytes) -> Optional[Dict[str, str]]:
    """Scan *data* for a single unambiguous ADV360_FIRMWARE_ID marker.

    Returns a dict of parsed fields (including ``marker`` and ``version`` keys),
    or ``None`` if no marker is found. If the image contains multiple distinct
    markers, raises :class:`AmbiguousFirmwareMarkerError` instead of silently
    trusting whichever marker appears first.
    """
    markers: List[Dict[str, str]] = []
    seen: Set[Tuple[Tuple[str, str], ...]] = set()
    for match in MARKER_RE.finditer(data):
        fields = parse_fields(match.group("body"))
        fields["marker"] = "ADV360_FIRMWARE_ID"
        fields["version"] = match.group("version").decode("ascii")
        _append_unique_marker(markers, seen, fields)
    return _single_marker_or_none(markers)


def _uf2_payloads(data: bytes) -> object:
    """Return UF2 payload (target_addr, payload) pairs, None, or _MALFORMED_UF2.

    Data that is clearly not UF2 returns None so raw binaries can still be
    scanned.  UF2-shaped input with malformed blocks returns _MALFORMED_UF2;
    callers must not raw-scan those files because marker-like bytes in padding
    or metadata are not reliable firmware identifiers.
    """
    if len(data) == 0:
        return None
    if len(data) % UF2_BLOCK_SIZE != 0:
        if len(data) >= 8:
            magic0, magic1 = struct.unpack_from("<II", data, 0)
            if magic0 == UF2_MAGIC_START0 and magic1 == UF2_MAGIC_START1:
                return _MALFORMED_UF2
        return None

    payloads: List[Tuple[int, int, bytes]] = []  # (block_flags, target_addr, payload)
    expected_blocks: Optional[int] = None
    seen_blocks = set()
    for offset in range(0, len(data), UF2_BLOCK_SIZE):
        block = data[offset : offset + UF2_BLOCK_SIZE]
        magic0, magic1 = struct.unpack_from("<II", block, 0)
        magic_end = struct.unpack_from("<I", block, UF2_BLOCK_SIZE - 4)[0]
        if magic0 != UF2_MAGIC_START0 or magic1 != UF2_MAGIC_START1:
            return None if offset == 0 else _MALFORMED_UF2
        if magic_end != UF2_MAGIC_END:
            return _MALFORMED_UF2

        block_flags, target_addr, payload_size, _block_no, _num_blocks = struct.unpack_from(
            "<IIIII", block, 8
        )
        if _num_blocks == 0 or _block_no >= _num_blocks:
            return _MALFORMED_UF2
        if expected_blocks is None:
            expected_blocks = _num_blocks
        elif _num_blocks != expected_blocks:
            return _MALFORMED_UF2
        if _block_no in seen_blocks:
            return _MALFORMED_UF2
        seen_blocks.add(_block_no)
        if payload_size == 0 or payload_size > UF2_MAX_PAYLOAD_SIZE:
            return _MALFORMED_UF2
        # The UF2 spec reserves flag bit 0x1 (NOT_MAIN_FLASH) for blocks that
        # are not part of the main flash image, and bit 0x1000 (FILE_CONTAINER)
        # for blocks that carry embedded file data rather than flash payload.
        # Firmware-side validation must prove the marker is in the bytes that
        # will actually be programmed, so skip both kinds instead of letting
        # metadata or file-container bytes spoof a valid ADV360 image.
        _NOT_MAIN_FLASH = 0x1
        _FILE_CONTAINER = 0x1000
        if block_flags & (_NOT_MAIN_FLASH | _FILE_CONTAINER):
            continue
        payloads.append(
            (block_flags, target_addr, block[UF2_PAYLOAD_OFFSET : UF2_PAYLOAD_OFFSET + payload_size])
        )

    if expected_blocks is None or len(seen_blocks) != expected_blocks:
        return _MALFORMED_UF2

    # Overlap check: payloads now contain only main-flash blocks.  Non-main
    # flash/file-container entries were validated above but skipped for marker
    # scanning and overlap purposes because their target addresses are not
    # flash addresses.
    prev_end: Optional[int] = None
    for _bf, target_addr, payload in sorted(payloads, key=lambda item: item[1]):
        if prev_end is not None and target_addr < prev_end:
            return _MALFORMED_UF2
        prev_end = target_addr + len(payload)

    return [(addr, payload) for _, addr, payload in payloads]


def _markers_in_bytes(data: bytes) -> List[Dict[str, str]]:
    """Return distinct firmware-ID markers found in *data* without resolving ambiguity."""
    markers: List[Dict[str, str]] = []
    seen: Set[Tuple[Tuple[str, str], ...]] = set()
    for match in MARKER_RE.finditer(data):
        fields = parse_fields(match.group("body"))
        fields["marker"] = "ADV360_FIRMWARE_ID"
        fields["version"] = match.group("version").decode("ascii")
        _append_unique_marker(markers, seen, fields)
    return markers


def _collect_markers_in_payloads(payloads: List[Tuple[int, bytes]]) -> List[Dict[str, str]]:
    """Collect markers by stitching every contiguous UF2 payload run."""

    # Reconstruct contiguous application-byte runs by target address. This lets
    # markers crossing a UF2 block boundary match without allocating a huge sparse
    # address space for normal firmware images.  All runs are scanned before the
    # caller decides whether multiple markers are acceptable; installed-volume
    # side detection must not trust an early same-side subset if a later run
    # contradicts it.
    markers: List[Dict[str, str]] = []
    seen: Set[Tuple[Tuple[str, str], ...]] = set()
    run = bytearray()
    next_addr: Optional[int] = None
    for target_addr, payload in sorted(payloads, key=lambda item: item[0]):
        if next_addr is None or target_addr != next_addr:
            if run:
                for found in _markers_in_bytes(bytes(run)):
                    _append_unique_marker(markers, seen, found)
            run = bytearray(payload)
            next_addr = target_addr + len(payload)
            continue

        run.extend(payload)
        next_addr += len(payload)

    if run:
        for found in _markers_in_bytes(bytes(run)):
            _append_unique_marker(markers, seen, found)
    return markers


def _find_identifier_in_payloads(
    payloads: List[Tuple[int, bytes]]
) -> Optional[Dict[str, str]]:
    """Find a marker by stitching contiguous UF2 payload runs."""

    return _single_marker_or_none(_collect_markers_in_payloads(payloads))


def _identity_tuple(fields: Dict[str, str]) -> Optional[Tuple[str, str, str, str]]:
    """Return complete installed-volume identity, or None when unsafe to trust."""
    keyboard = fields.get("keyboard")
    family = fields.get("family")
    side = fields.get("side")
    version = fields.get("version")
    if not keyboard or not family or side not in {"left", "right"} or not version:
        return None
    return keyboard, family, side, version


def _installed_volume_identity_consensus(markers: List[Dict[str, str]]) -> Optional[Dict[str, str]]:
    """Return fields agreed by all installed-volume records, or raise on conflict.

    Source/incoming firmware images remain strict via :func:`find_identifier` and
    :func:`find_identifier_in_firmware`.  This narrower helper is only for a
    mounted bootloader's ``CURRENT.UF2``, where stale records may coexist with
    the current application image.  Multiple distinct records are accepted only
    when every complete keyboard/family/side/marker-version identity agrees.
    """
    if not markers:
        return None
    if len(markers) == 1:
        return markers[0]

    identities = [_identity_tuple(marker) for marker in markers]
    if any(identity is None for identity in identities) or len(set(identities)) != 1:
        raise AmbiguousFirmwareMarkerError(markers)

    agreed: Dict[str, str] = {}
    common_keys = set(markers[0])
    for marker in markers[1:]:
        common_keys &= set(marker)
    for key in sorted(common_keys):
        value = markers[0][key]
        if all(marker.get(key) == value for marker in markers[1:]):
            agreed[key] = value
    return agreed


def _find_identifier_or_invalid_uf2(data: bytes) -> object:
    """Find a marker in valid UF2, or return _INVALID_UF2 for non-UF2 input."""
    payloads = _uf2_payloads(data)
    if payloads is None:
        return _INVALID_UF2
    if payloads is _MALFORMED_UF2:
        return None
    return _find_identifier_in_payloads(cast(List[Tuple[int, bytes]], payloads))


def is_malformed_uf2(data: bytes) -> bool:
    """Return True when *data* is UF2-shaped but fails structural validation."""
    return _uf2_payloads(data) is _MALFORMED_UF2


def find_identifier_in_firmware(data: bytes) -> Optional[Dict[str, str]]:
    """Find the marker in raw binaries or UF2 files.

    UF2-aware reconstruction is tried first for UF2-shaped input so a raw scan
    cannot return a truncated marker when the identifier crosses a physical UF2
    block boundary. Non-UF2 binaries fall back to a plain byte scan.
    """
    uf2_result = _find_identifier_or_invalid_uf2(data)
    if uf2_result is not _INVALID_UF2:
        return cast(Optional[Dict[str, str]], uf2_result)
    return find_identifier(data)


def find_installed_identifier_in_current_uf2(data: bytes) -> Optional[Dict[str, str]]:
    """Find a trusted installed-volume identity in ``CURRENT.UF2`` bytes.

    Valid UF2 input is reconstructed run-by-run like incoming images, but the
    installed-volume path may contain stale records from earlier same-side
    builds.  Therefore, unlike :func:`find_identifier_in_firmware`, all markers
    from all valid contiguous runs are collected before deciding whether the
    mounted half's identity has a safe consensus.  Raw non-UF2 input retains the
    strict fallback behavior used by incoming images.
    """
    payloads = _uf2_payloads(data)
    if payloads is None:
        return find_identifier(data)
    if payloads is _MALFORMED_UF2:
        return None
    return _installed_volume_identity_consensus(
        _collect_markers_in_payloads(cast(List[Tuple[int, bytes]], payloads))
    )
