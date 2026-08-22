"""Detect suspected chatter / phantom keypresses on a connected keyboard.

Records timestamped keydown events on the host and flags any same-key press
that arrives within --threshold-ms of the previous press of the same key. It
stays on the host side so users can collect support data without a debug console
or USB capture rig.

Keep the threshold below any realistic human same-key repeat time. The default
threshold (see --threshold-ms) is well below a fast double-tap
and above typical BLE/USB jitter; adjust it for your environment.

Requires the third-party `pynput` package:

    python3 -m pip install './tools[chatter]'

Usage:

    python3 tools/adv360_chatter_detect.py                # live, Ctrl-C to stop
    python3 tools/adv360_chatter_detect.py --duration 60  # run for 60s and exit
    python3 tools/adv360_chatter_detect.py --json out.json
    python3 tools/adv360_chatter_detect.py --csv out.csv

On macOS you must grant the running terminal Accessibility/Input Monitoring
permission for pynput to receive global keystrokes.

Privacy note: this tool records key labels for suspected duplicate keypresses
and summary output. Do not type passwords, PINs, API keys, or other secrets
while it is running; review and redact JSON/CSV/text output before sharing.
"""

from __future__ import annotations

import argparse
import csv
import json
import math
import os
import platform
import signal
import stat
import sys
import tempfile
import threading
import time
import uuid
from contextlib import contextmanager
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, Iterator, List, Optional, TextIO, Tuple

from adv360_firmware_id_lib import read_repo_version


_VERSION = read_repo_version()
_HAS_DIR_FD_OUTPUT = (
    os.open in os.supports_dir_fd
    and os.stat in os.supports_dir_fd
    and os.unlink in os.supports_dir_fd
    and os.rename in os.supports_dir_fd
)

# Default same-key repeat window below which a press is flagged as suspected
# chatter.  The histogram bucket boundaries adapt to the configured threshold so
# the threshold is always visible as a bucket boundary in the output.
DEFAULT_THRESHOLD_MS: float = 8.0
_THRESHOLD_LABEL = f"{DEFAULT_THRESHOLD_MS:g}"


def positive_float(value: str) -> float:
    parsed = float(value)
    if not math.isfinite(parsed) or parsed <= 0:
        raise argparse.ArgumentTypeError("must be greater than 0")
    return parsed


def non_negative_float(value: str) -> float:
    parsed = float(value)
    if not math.isfinite(parsed) or parsed < 0:
        raise argparse.ArgumentTypeError("must be 0 or greater")
    return parsed


def _make_histogram_buckets(threshold_ms: float) -> List[Tuple[float, float, str]]:
    """Return interval histogram buckets adapted to *threshold_ms*.

    The threshold is always visible as a bucket boundary so users can directly
    see which intervals are below the threshold (suspected chatter) and which
    are not.

    Case summary (lower=3 ms, upper=15 ms):

    * t <= lower (<=3 ms): 4 buckets ``<t | t-15 | 15-30 | >30``
    * lower < t < upper (3–15 ms): 5 buckets ``<3 | 3-t | t-15 | 15-30 | >30``
    * upper <= t < 30 ms: 4 buckets ``<3 | 3-t | t-30 | >30``
    * t == 30 ms: 3 buckets ``<3 | 3-30 | >30``
      (the ``t-30`` and ``30-t`` buckets collapse to nothing at exactly 30 ms)
    * t > 30 ms: 4 buckets ``<3 | 3-30 | 30-t | >t``
      (extends past the legacy 30 ms outer boundary to keep the threshold visible)

    When *threshold_ms* equals ``DEFAULT_THRESHOLD_MS`` (8 ms) the returned
    buckets match the historic default layout, so callers using the default
    threshold see unchanged output.
    """
    t = threshold_ms
    t_label = f"{t:g}"
    lower, upper = 3.0, 15.0
    if t <= lower:
        return [
            (0.0,   t,     f"<{t_label}ms"),
            (t,     upper, f"{t_label}-{upper:g}ms"),
            (upper, 30.0,  "15-30ms"),
            (30.0,  float("inf"), ">30ms"),
        ]
    if t >= upper:
        if t > 30.0:
            # Threshold beyond the legacy 30 ms outer boundary: extend the
            # bucket layout so the threshold is still visible as a boundary.
            # Without this guard the bucket (t, 30.0, …) would have lo > hi
            # (inverted range), never match any interval, and display a
            # nonsensical label like "50-30ms".
            return [
                (0.0,   lower,        "<3ms"),
                (lower, 30.0,         "3-30ms"),
                (30.0,  t,            f"30-{t_label}ms"),
                (t,     float("inf"), f">{t_label}ms"),
            ]
        if t == 30.0:
            # Degenerate case: threshold coincides exactly with the 30 ms outer
            # boundary.  The 4-bucket layout would produce an empty
            # "30-30ms" bucket (lo == hi).  Use 3 buckets instead so the
            # threshold boundary is still visible without a confusing zero-count
            # entry.
            return [
                (0.0,   lower, "<3ms"),
                (lower, t,     f"3-{t_label}ms"),
                (t,     float("inf"), f">{t_label}ms"),
            ]
        return [
            (0.0,  lower, "<3ms"),
            (lower, t,    f"3-{t_label}ms"),
            (t,    30.0,  f"{t_label}-30ms"),
            (30.0, float("inf"), ">30ms"),
        ]
    return [
        (0.0,   lower, "<3ms"),
        (lower, t,     f"3-{t_label}ms"),
        (t,     upper, f"{t_label}-15ms"),
        (upper, 30.0,  "15-30ms"),
        (30.0,  float("inf"), ">30ms"),
    ]


@dataclass
class ChatterEvent:
    key: str
    dt_ms: float
    at_monotonic_s: float

    def to_json(self) -> Dict[str, object]:
        """Serialise this event to a JSON-compatible dict.

        ``dt_ms`` is rounded to 3 decimal places; ``at_monotonic_s`` to 6.
        """
        return {
            "key": self.key,
            "dt_ms": round(self.dt_ms, 3),
            "at_monotonic_s": round(self.at_monotonic_s, 6),
        }


@dataclass(eq=False)
class Stats:
    threshold_ms: float
    started_at: float
    presses: int = 0
    suspected: List[ChatterEvent] = field(default_factory=list)
    last_press_ns: Dict[str, int] = field(default_factory=dict)
    # Per-key total press counts for live top-key display.
    key_presses: Dict[str, int] = field(default_factory=dict)
    # All inter-press intervals (ms) per key, for the exit histogram.
    all_intervals: Dict[str, List[float]] = field(default_factory=dict)
    # Guards record() which is called from the pynput listener thread while the
    # main thread reads state after the listener stops (print_histogram, summary
    # dict).  Using a lock is safe in all Python implementations, not just
    # CPython where the GIL incidentally prevents torn reads.
    _lock: threading.Lock = field(default_factory=threading.Lock, repr=False)

    def record(self, key: str) -> Optional[ChatterEvent]:
        """Record a keypress and return a :class:`ChatterEvent` if it is suspected chatter.

        Thread-safe: acquires ``_lock`` so the pynput listener thread and the
        main thread can call this concurrently.  Updates ``presses``,
        ``key_presses``, ``last_press_ns``, and ``all_intervals`` on every call.
        Appends to ``suspected`` and returns the event only when the inter-press
        interval is below ``threshold_ms``; otherwise returns ``None``.
        """
        with self._lock:
            self.presses += 1
            self.key_presses[key] = self.key_presses.get(key, 0) + 1
            now_ns = time.monotonic_ns()
            prev = self.last_press_ns.get(key)
            self.last_press_ns[key] = now_ns
            if prev is None:
                return None
            dt_ms = (now_ns - prev) / 1_000_000
            # Record the interval regardless of whether it crosses the threshold.
            if key not in self.all_intervals:
                self.all_intervals[key] = []
            self.all_intervals[key].append(dt_ms)
            if dt_ms < self.threshold_ms:
                event = ChatterEvent(
                    key=key,
                    dt_ms=dt_ms,
                    at_monotonic_s=now_ns / 1e9 - self.started_at,
                )
                self.suspected.append(event)
                return event
            return None


def normalize_key(key: object) -> str:
    """Render a pynput key object as a stable string.

    The parameter is duck-typed as either ``pynput.keyboard.Key`` (special key)
    or ``pynput.keyboard.KeyCode`` (regular key); pynput does not ship official
    type stubs, so the explicit type annotation is omitted to avoid a
    type-checker import dependency on the optional package.
    """
    try:
        if hasattr(key, "char") and key.char is not None:
            return str(key.char)
        if hasattr(key, "name"):
            return f"<{key.name}>"
    except AttributeError:
        pass
    return str(key)


def print_histogram(stats: Stats) -> None:
    """Print a per-key interval histogram for keys that had suspected events.

    Must be called only after the pynput listener has been stopped so that
    no concurrent writes to stats.all_intervals or stats.suspected can occur.
    The Stats lock guards record() calls from the listener thread; it is not
    held here because the listener is guaranteed to be stopped by this point.
    """
    suspect_keys = {e.key for e in stats.suspected}
    if not suspect_keys:
        return

    buckets = _make_histogram_buckets(stats.threshold_ms)
    print("\nInterval histogram (keys with suspected chatter events):", file=sys.stderr)
    for key in sorted(suspect_keys):
        intervals = stats.all_intervals.get(key, [])
        if not intervals:
            continue
        counts = [0] * len(buckets)
        for interval in intervals:
            for i, (lo, hi, _label) in enumerate(buckets):
                if lo <= interval < hi:
                    counts[i] += 1
                    break
        print(f"  {key!r} ({len(intervals)} recorded interval(s)):", file=sys.stderr)
        for (_, _, label), count in zip(buckets, counts):
            bar = "#" * min(count, 50)
            print(f"    {label:8s}: {bar} ({count})", file=sys.stderr)


@contextmanager
def _open_output_file(path: Path, newline: Optional[str] = None) -> Iterator[TextIO]:
    """Atomically open *path* for text output without writing through symlinks."""
    if not _HAS_DIR_FD_OUTPUT:
        with _open_output_file_path_fallback(path, newline=newline) as fh:
            yield fh
        return

    _validate_output_path(path)
    parent_st = path.parent.stat()
    open_parent = _parent_dir_for_open(path.parent)
    dir_flags = os.O_RDONLY | getattr(os, "O_DIRECTORY", 0) | getattr(os, "O_NOFOLLOW", 0)
    dir_fd = os.open(str(open_parent), dir_flags)
    tmp_name = ""
    try:
        dir_st = os.fstat(dir_fd)
        if not stat.S_ISDIR(dir_st.st_mode):
            raise OSError(f"parent path is not a directory: {path.parent}")
        if (dir_st.st_dev, dir_st.st_ino) != (parent_st.st_dev, parent_st.st_ino):
            raise OSError(f"parent directory changed while opening: {path.parent}")
        _validate_output_leaf_at(dir_fd, path.name, path)
        fd, tmp_name = _create_temp_output_at(dir_fd, path.name)
        with os.fdopen(fd, "w", encoding="utf-8", newline=newline) as fh:
            yield fh
        _validate_output_leaf_at(dir_fd, path.name, path)
        os.replace(tmp_name, path.name, src_dir_fd=dir_fd, dst_dir_fd=dir_fd)
    except BaseException:
        # Catch BaseException (not just Exception) so KeyboardInterrupt /
        # SystemExit during the write still remove the dot-prefixed temp file.
        if tmp_name:
            try:
                os.unlink(tmp_name, dir_fd=dir_fd)
            except OSError:
                pass
        raise
    finally:
        os.close(dir_fd)


@contextmanager
def _open_output_file_path_fallback(path: Path, newline: Optional[str] = None) -> Iterator[TextIO]:
    _validate_output_path(path)
    fd, tmp_name = tempfile.mkstemp(
        prefix=f".{path.name}.", suffix=".tmp", dir=path.parent
    )
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, "w", encoding="utf-8", newline=newline) as fh:
            yield fh
        _validate_output_path(path)
        os.replace(tmp_path, path)
    except BaseException:
        # Catch BaseException (not just Exception) so KeyboardInterrupt /
        # SystemExit during the write still remove the temp file.
        try:
            tmp_path.unlink()
        except OSError:
            pass
        raise


def _validate_output_leaf_at(dir_fd: int, name: str, path: Path) -> None:
    try:
        st = os.stat(name, dir_fd=dir_fd, follow_symlinks=False)
    except FileNotFoundError:
        return
    if stat.S_ISLNK(st.st_mode):
        raise OSError(f"output path must not be a symlink: {path}")
    if stat.S_ISDIR(st.st_mode):
        raise OSError(f"output path is an existing directory: {path}")


def _create_temp_output_at(dir_fd: int, final_name: str) -> Tuple[int, str]:
    open_flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_NOFOLLOW", 0)
    for attempt in range(100):
        tmp_name = f".{final_name}.{os.getpid()}.{uuid.uuid4().hex}.{attempt}.tmp"
        try:
            return os.open(tmp_name, open_flags, 0o600, dir_fd=dir_fd), tmp_name
        except FileExistsError:
            continue
    raise FileExistsError(f"could not allocate a temporary output path for {final_name}")


def write_csv(path: Path, stats: Stats) -> None:
    """Write suspected chatter events to a CSV file."""
    with _open_output_file(path, newline="") as fh:
        writer = csv.DictWriter(fh, fieldnames=["key", "dt_ms", "at_monotonic_s"])
        writer.writeheader()
        for event in stats.suspected:
            writer.writerow(event.to_json())


def same_output_path(first: Path, second: Path) -> bool:
    """Return True when two output paths would target the same filesystem entry.

    Callers may pass paths that don't yet exist or that contain symlinks. On
    some platforms Path.resolve() can raise when resolving such paths; that
    should not cause the whole program to crash when we are merely trying to
    detect whether two user-supplied output options refer to the same target.
    Fall back to the conservative exists()/samefile() check when resolution
    fails.
    """
    try:
        # Fast path: identical resolved paths (works even when the files don't
        # exist in many Python versions/environments).
        if first.resolve() == second.resolve():
            return True
    except OSError:
        # If resolving failed (e.g. broken symlink or platform-specific error),
        # fall through to the safer existence/inode check below.
        pass

    if first.exists() and second.exists():
        try:
            return first.samefile(second)
        except OSError:
            return False
    return False


def _allowed_platform_symlink_ancestor(path: Path) -> bool:
    """Return True for OS-managed top-level symlinks that should not reject output paths."""
    if platform.system() != "Darwin":
        return False
    return path.is_absolute() and path.parent == Path(path.anchor) and path.name in {"tmp", "var"}


def _parent_dir_for_open(parent: Path) -> Path:
    """Return the directory path to open after output-path validation.

    macOS exposes /tmp and /var as OS-managed top-level symlinks.  Validation
    permits those ancestors, but opening such a symlink itself with O_NOFOLLOW
    fails.  Resolve only that explicitly allowed case; all other symlink
    ancestors remain rejected by _validate_output_path().
    """
    if parent.is_symlink() and _allowed_platform_symlink_ancestor(parent):
        return parent.resolve(strict=True)
    return parent


def _validate_output_path(path: Path) -> None:
    if path.is_symlink():
        raise OSError(f"output path must not be a symlink: {path}")
    if path.exists() and path.is_dir():
        raise OSError(f"output path is an existing directory: {path}")
    parent = path.parent
    if not parent.exists():
        raise OSError(f"parent directory does not exist: {parent}")
    if not parent.is_dir():
        raise OSError(f"parent path is not a directory: {parent}")
    for component in (parent, *parent.parents):
        if component.is_symlink() and not _allowed_platform_symlink_ancestor(component):
            raise OSError(f"parent path must not contain symlinks: {component}")


def preflight_output_path(parser: argparse.ArgumentParser, option: str, path: Path) -> None:
    """Reject output paths that cannot be opened as regular files later."""
    try:
        _validate_output_path(path)
    except OSError as exc:
        parser.error(f"{option} {exc}")


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("--version", action="version", version=f"%(prog)s {_VERSION}")
    parser.add_argument(
        "--threshold-ms",
        type=positive_float,
        default=DEFAULT_THRESHOLD_MS,
        help=(
            f"flag any same-key press within this many ms of the previous "
            f"(default {_THRESHOLD_LABEL})"
        ),
    )
    parser.add_argument(
        "--duration",
        type=non_negative_float,
        default=0.0,
        help="stop after this many seconds (default 0 = run until Ctrl-C)",
    )
    parser.add_argument(
        "--json", type=Path, help="write summary JSON to this path on exit"
    )
    parser.add_argument(
        "--csv", type=Path, metavar="PATH", help="write suspected events to a CSV file on exit"
    )
    parser.add_argument(
        "--quiet", action="store_true", help="suppress per-event output"
    )
    args = parser.parse_args()

    if args.json and args.csv and same_output_path(args.json, args.csv):
        parser.error("--json and --csv must point at different output paths")
    if args.json:
        preflight_output_path(parser, "--json", args.json)
    if args.csv:
        preflight_output_path(parser, "--csv", args.csv)

    try:
        from pynput import keyboard  # type: ignore
    except ImportError:
        print(
            "pynput is required: python3 -m pip install './tools[chatter]'",
            file=sys.stderr,
        )
        return 2

    stats = Stats(threshold_ms=args.threshold_ms, started_at=time.monotonic_ns() / 1e9)

    def on_press(key: object) -> None:
        label = normalize_key(key)
        event = stats.record(label)
        if event and not args.quiet:
            print(
                f"[chatter?] key={event.key!r} dt={event.dt_ms:.2f}ms "
                f"at t={event.at_monotonic_s:.3f}s"
            )
            # Show top 3 keys by total press count for quick orientation.
            top3 = sorted(stats.key_presses.items(), key=lambda x: x[1], reverse=True)[:3]
            parts = ", ".join(f"{k!r}:{n}" for k, n in top3)
            print(f"  [top keys by press count: {parts}]")

    listener = keyboard.Listener(on_press=on_press)
    listener.start()

    print(
        f"Listening for chatter (threshold={args.threshold_ms} ms). Press Ctrl-C to stop.",
        file=sys.stderr,
    )

    received_signal: Optional[int] = None

    def shutdown(signum: int, _frame: object = None) -> None:
        nonlocal received_signal
        received_signal = signum
        listener.stop()

    previous_sigterm = signal.getsignal(signal.SIGTERM)
    signal.signal(signal.SIGTERM, shutdown)

    try:
        if args.duration > 0:
            listener.join(timeout=args.duration)
            listener.stop()
            listener.join()          # wait for thread to fully exit before reading stats
        else:
            listener.join()
    except KeyboardInterrupt:
        listener.stop()
        listener.join()              # wait for thread to fully exit before reading stats
    finally:
        signal.signal(signal.SIGTERM, previous_sigterm)

    elapsed = time.monotonic_ns() / 1e9 - stats.started_at
    summary = {
        "threshold_ms": stats.threshold_ms,
        "elapsed_s": round(elapsed, 3),
        "presses": stats.presses,
        "suspected_count": len(stats.suspected),
        "suspected": [event.to_json() for event in stats.suspected],
    }

    print(
        f"\nSummary: {stats.presses} presses in {elapsed:.1f}s, "
        f"{len(stats.suspected)} suspected chatter events "
        f"(< {stats.threshold_ms} ms repeat).",
        file=sys.stderr,
    )

    print_histogram(stats)

    if args.json:
        try:
            with _open_output_file(args.json) as fh:
                fh.write(json.dumps(summary, indent=2))
        except OSError as exc:
            parser.error(f"--json output path could not be written safely: {exc}")
        print(f"Wrote {args.json}", file=sys.stderr)

    if args.csv:
        try:
            write_csv(args.csv, stats)
        except OSError as exc:
            parser.error(f"--csv output path could not be written safely: {exc}")
        print(f"Wrote {args.csv}", file=sys.stderr)

    # A run ended by a termination signal (e.g. SIGTERM from a supervisor) must
    # not look like a clean "no chatter" success.  Report the conventional
    # 128 + signum exit status so callers can distinguish it.
    if received_signal is not None:
        return 128 + received_signal

    return 1 if stats.suspected else 0


if __name__ == "__main__":
    raise SystemExit(main())
