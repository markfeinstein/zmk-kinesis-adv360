"""Trigger ZMK/Arduino-style bootloader entry over a CDC ACM serial port.

Some ZMK firmware enters bootloader mode when the host opens the CDC ACM port at
a trigger baud rate and closes it. The common local UF2 convention is 1200 baud;
zmk-kinesis-adv360's optional remote peripheral trigger defaults to 2400 baud.
After enabling that opt-in firmware behavior, run
`python3 tools/adv360_bootloader_trigger.py --auto-discover --baud 2400` or
`python3 tools/adv360_bootloader_trigger.py --port PORT --baud 2400` for that
flow. If the port has only a generic name such as `/dev/ttyACM0`, add
`--include-generic-serial` after disconnecting unrelated serial devices. This
script uses the standard library termios module instead of pyserial.
"""

from __future__ import annotations

import argparse
import glob
import math
import os
import sys
import time

try:
    import termios
except ImportError:  # pragma: no cover - exercised on non-POSIX platforms
    termios = None  # type: ignore[assignment]
from pathlib import Path
from typing import Callable, Iterable, List, Optional, Sequence, TypeVar

from adv360_firmware_id_lib import read_repo_version

T = TypeVar("T", int, float)


DEFAULT_PATTERNS = (
    "/dev/cu.usbmodem*",  # macOS CDC ACM callout devices
    "/dev/serial/by-id/*",  # Linux stable names
)

GENERIC_SERIAL_PATTERNS = (
    "/dev/cu.usbserial*",  # macOS USB serial adapters
    "/dev/ttyACM*",  # Linux CDC ACM without a stable /dev/serial/by-id alias
    "/dev/ttyUSB*",  # Linux USB serial adapters
)

# Substring-match is intentional: any port whose basename contains one of
# these strings is excluded regardless of prefix/suffix.  This is deliberately
# conservative — e.g. a port named "usb-debug-console" is also filtered out.
EXCLUDED_BASENAMES = (
    "Bluetooth-Incoming-Port",
    "debug-console",
)

_VERSION = read_repo_version()


def positive_int(value: str) -> int:
    parsed = int(value)
    if parsed <= 0:
        raise argparse.ArgumentTypeError("must be greater than 0")
    return parsed


def non_negative_float(value: str) -> float:
    parsed = float(value)
    if not math.isfinite(parsed) or parsed < 0:
        raise argparse.ArgumentTypeError("must be 0 or greater")
    return parsed


def env_default(
    parser: argparse.ArgumentParser,
    name: str,
    default: T,
    converter: Callable[[str], T],
) -> T:
    value = os.environ.get(name)
    if value is None:
        return default
    try:
        return converter(value)
    except (TypeError, ValueError, argparse.ArgumentTypeError):
        parser.error(f"environment variable {name} must be a valid {converter.__name__}")


def split_ports(value: str | None) -> List[str]:
    """Split a comma-separated port list into individual paths.

    Accepts ``None`` or an empty string (returns ``[]``).  Whitespace around
    each entry is stripped; empty entries are dropped.  On Windows
    (where :data:`os.pathsep` is ``';'``), semicolons are also accepted.
    Colons are intentionally *not* treated as separators: Linux stable
    by-path device names such as
    ``/dev/serial/by-path/pci-0000:00:14.0-usb-0:3:1.0-port0`` contain
    colons, and splitting on ``:`` would silently corrupt those paths.
    """
    if not value:
        return []
    ports: List[str] = []
    # Normalise pathsep → comma only when pathsep is not ':'.
    # On POSIX os.pathsep == ':' which appears in /dev/serial/by-path/...
    # device names; colons must never be treated as separators there.
    # On Windows os.pathsep == ';' which does not appear in port paths,
    # so semicolons are accepted as an alias for comma.
    if os.pathsep != ":":
        value = value.replace(os.pathsep, ",")
    for chunk in value.split(","):
        chunk = chunk.strip()
        if chunk:
            ports.append(chunk)
    return ports


def _resolve_port_key(port: str) -> str:
    """Return a canonical key for *port* for de-duplication across aliases.

    Mirrors the resolution used by :func:`discover_ports` so an explicit port
    and a discovered alias of the same device map to the same key.
    """
    try:
        return str(Path(port).resolve())
    except OSError:
        return port


def discover_ports(patterns: Iterable[str] = DEFAULT_PATTERNS) -> List[str]:
    """Discover CDC ACM / USB serial ports matching *patterns*.

    Iterates glob patterns in order, resolves each candidate to a real path for
    deduplication, and drops any port whose basename contains a string in
    :data:`EXCLUDED_BASENAMES`.  Returns a deterministically ordered list
    (first-seen wins on collision across patterns).
    """
    ports: List[str] = []
    seen: set[str] = set()
    for pattern in patterns:
        for candidate in sorted(glob.glob(pattern)):
            base = os.path.basename(candidate)
            if any(excluded in base for excluded in EXCLUDED_BASENAMES):
                continue
            key = _resolve_port_key(candidate)
            if key in seen:
                continue
            seen.add(key)
            ports.append(candidate)
    return ports


def baud_constant(baud: int) -> int:
    """Return the termios baud-rate constant (e.g. ``termios.B1200``) for *baud*.

    Raises :class:`OSError` if the ``termios`` module is unavailable (non-POSIX
    platforms) or if *baud* is not a standard rate recognised by the platform.
    """
    if termios is None:
        raise OSError("bootloader trigger requires POSIX termios support")
    if baud <= 0:
        raise OSError(f"baud rate {baud} must be a positive standard rate")
    name = f"B{baud}"
    if not hasattr(termios, name):
        raise OSError(
            f"baud rate {baud} is not a standard rate recognised by termios "
            f"(tried {name!r}; add the rate to your platform's termios module "
            f"or choose a standard baud)"
        )
    return int(getattr(termios, name))


def set_baud(fd: int, baud: int) -> None:
    """Set the baud rate on *fd* (an open serial file descriptor) using termios.

    Modifies the input (``attrs[4]``) and output (``attrs[5]``) speed slots
    in-place and applies the change immediately with ``TCSANOW``.
    """
    speed = baud_constant(baud)
    attrs = termios.tcgetattr(fd)
    attrs[4] = speed  # input speed
    attrs[5] = speed  # output speed
    attrs[2] |= termios.CLOCAL | termios.CREAD
    termios.tcsetattr(fd, termios.TCSANOW, attrs)


def touch_port(path: str, hold_seconds: float, baud: int = 1200) -> None:
    """Open *path* at *baud* baud with ``O_NOCTTY | O_NONBLOCK`` and hold for *hold_seconds*.

    This uses the standard baud-touch bootloader-entry sequence.  The port is
    closed after *hold_seconds* regardless of errors in :func:`set_baud`.
    Commonly 1200 baud for Arduino-compatible boards; pass *baud=2400* for the
    remote peripheral trigger.

    Raises :class:`OSError` on non-POSIX platforms where termios is unavailable.
    """
    if termios is None:
        raise OSError("bootloader trigger requires POSIX termios support")
    open_flags = os.O_RDWR | getattr(os, "O_NOCTTY", 0) | getattr(os, "O_NONBLOCK", 0)
    fd = os.open(path, open_flags)
    try:
        set_baud(fd, baud)
        time.sleep(hold_seconds)
    finally:
        os.close(fd)


def trigger_bootloader(
    ports: Optional[Sequence[str]] = None,
    *,
    auto_discover: bool = False,
    hold_seconds: float = 0.25,
    baud: int = 1200,
    wait_seconds: float = 0.0,
    poll_seconds: float = 0.5,
    quiet: bool = False,
    include_generic_serial: bool = False,
) -> bool:
    """Touch candidate serial ports and return true if at least one succeeded.

    Explicit *ports* are always touched directly.  Automatic serial-port
    discovery is opt-in via *auto_discover*.  Generic USB-serial device globs
    are excluded unless *include_generic_serial* is also true, reducing the risk
    of resetting unrelated boards that happen to be attached.

    When wait_seconds is greater than zero and *auto_discover* is enabled, keep
    looking for a CDC ACM port until the deadline. This wait loop applies only
    to auto-discovery; explicit ports are attempted once and are never retried.
    That avoids repeatedly re-touching a known-bad or busy port.

    If both explicit *ports* and *auto_discover* are supplied, the explicit
    ports are tried once first and automatic discovery runs (with the wait
    loop) only when every explicit port fails.
    """
    for name, value in (
        ("hold_seconds", hold_seconds),
        ("wait_seconds", wait_seconds),
        ("poll_seconds", poll_seconds),
    ):
        if not math.isfinite(value) or value < 0:
            raise ValueError(f"{name} must be finite and >= 0")

    # Accept a single port string or Path as a convenience (avoid iterating
    # over characters if a caller accidentally passes a bare string).
    if isinstance(ports, (str, bytes, Path)):
        explicit_ports = [str(ports)]
    else:
        explicit_ports = list(ports or [])
    if not explicit_ports and not auto_discover:
        raise ValueError("automatic serial-port discovery requires auto_discover=True")

    def _touch_ports(selected: Sequence[str]) -> int:
        successes = 0
        for port in selected:
            try:
                touch_port(port, hold_seconds, baud=baud)
                successes += 1
                if not quiet:
                    print(f"Sent {baud}-baud bootloader trigger to {port}", file=sys.stderr)
            except OSError as exc:
                if not quiet:
                    print(f"Could not trigger {port}: {exc}", file=sys.stderr)
        return successes

    # Explicit ports are attempted exactly once, up front, and are never retried
    # in the wait loop below.
    if explicit_ports:
        if _touch_ports(explicit_ports) > 0:
            return True
        if not auto_discover:
            if not quiet:
                print("No candidate CDC ACM serial ports could be triggered.", file=sys.stderr)
            return False
        # The caller combined explicit ports with auto-discovery, so fall
        # through to discovery now that every explicit port has failed.

    # Explicit ports are attempted exactly once (above); never retry them via
    # discovery, even when an alias matches one of the default glob patterns.
    attempted_keys = {_resolve_port_key(port) for port in explicit_ports}

    deadline = time.monotonic() + max(0.0, wait_seconds)
    reported_wait = False
    last_had_ports = bool(explicit_ports)

    patterns = (*DEFAULT_PATTERNS, *GENERIC_SERIAL_PATTERNS)

    while True:
        selected_ports = discover_ports(patterns) if include_generic_serial else discover_ports()
        discovered = [
            port for port in selected_ports
            if _resolve_port_key(port) not in attempted_keys
        ]
        if discovered:
            last_had_ports = True
            if _touch_ports(discovered) > 0:
                return True

        if time.monotonic() >= deadline:
            if not quiet:
                if last_had_ports:
                    print("No candidate CDC ACM serial ports could be triggered.", file=sys.stderr)
                else:
                    print(
                        "No candidate CDC ACM serial ports found for "
                        "automatic bootloader trigger.",
                        file=sys.stderr,
                    )
            return False

        if not quiet and not reported_wait:
            print(
                "Waiting for a CDC ACM serial port for automatic bootloader trigger...",
                file=sys.stderr,
            )
            reported_wait = True
        time.sleep(max(0.1, poll_seconds))


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", action="version", version=f"%(prog)s {_VERSION}")
    parser.add_argument("--port", action="append", help="serial port to touch; repeatable")
    parser.add_argument(
        "--auto-discover",
        "--all",
        action="store_true",
        dest="auto_discover",
        help="opt in to touching all discovered candidate CDC ACM / USB serial ports",
    )
    parser.add_argument(
        "--baud",
        type=positive_int,
        default=None,
        help="baud rate to set before closing the port (default: 1200)",
    )
    parser.add_argument(
        "--hold-seconds",
        type=non_negative_float,
        default=None,
        help="how long to keep the trigger-baud port open before closing (default: 0.25)",
    )
    parser.add_argument(
        "--wait-seconds",
        type=non_negative_float,
        default=None,
        help="seconds to wait for a candidate serial port to appear (default: 0)",
    )
    parser.add_argument(
        "--poll-seconds",
        type=non_negative_float,
        default=None,
        help="seconds between serial-port discovery attempts while waiting (default: 0.5)",
    )
    parser.add_argument(
        "--include-generic-serial",
        action="store_true",
        help=(
            "with --auto-discover, also scan broad /dev/ttyACM*, /dev/ttyUSB*, "
            "and /dev/cu.usbserial* patterns; use only after disconnecting unrelated devices"
        ),
    )
    parser.add_argument("--quiet", action="store_true", help="suppress informational output")
    args = parser.parse_args(argv)

    baud = args.baud
    if baud is None:
        baud = env_default(parser, "ADV360_BOOTLOADER_TRIGGER_BAUD", 1200, positive_int)
    hold_seconds = args.hold_seconds
    if hold_seconds is None:
        hold_seconds = env_default(parser, "ADV360_BOOTLOADER_TRIGGER_HOLD_SECONDS", 0.25, non_negative_float)
    wait_seconds = args.wait_seconds
    if wait_seconds is None:
        wait_seconds = env_default(parser, "ADV360_BOOTLOADER_PORT_WAIT_SECONDS", 0.0, non_negative_float)
    poll_seconds = args.poll_seconds
    if poll_seconds is None:
        poll_seconds = env_default(parser, "ADV360_BOOTLOADER_PORT_POLL_SECONDS", 0.5, non_negative_float)

    ports = args.port or split_ports(os.environ.get("ADV360_BOOTLOADER_PORT"))
    if not ports and not args.auto_discover:
        parser.error(
            "refusing to auto-discover serial ports without --auto-discover; "
            "pass --port or set ADV360_BOOTLOADER_PORT for an explicit port"
        )
    return 0 if trigger_bootloader(
        ports,
        auto_discover=args.auto_discover,
        hold_seconds=hold_seconds,
        baud=baud,
        wait_seconds=wait_seconds,
        poll_seconds=poll_seconds,
        quiet=args.quiet,
        include_generic_serial=args.include_generic_serial,
    ) else 1


if __name__ == "__main__":
    raise SystemExit(main())
