"""Race-resistant UF2 copy helper for adv360_install."""

from __future__ import annotations

import hashlib
import io
import os
import stat
import sys
from pathlib import Path
from typing import AbstractSet, BinaryIO, Optional, Tuple

FirmwareFileId = Tuple[int, int]
_OS_OPEN = os.open
_OS_STAT = os.stat
_OS_UNLINK = os.unlink


def _dir_fd_copy_supported() -> bool:
    """Return True when this interpreter supports copy_uf2's dir_fd operations."""
    supports_dir_fd: AbstractSet[object] = getattr(os, "supports_dir_fd", set())
    return (
        _OS_OPEN in supports_dir_fd
        and _OS_STAT in supports_dir_fd
        and _OS_UNLINK in supports_dir_fd
    )


def _path_is_symlink_or_junction(path: Path) -> bool:
    """Best-effort rejection for redirecting destination paths without dir_fd."""
    try:
        if path.is_symlink():
            return True
    except OSError:
        return True
    is_junction = getattr(path, "is_junction", None)
    if is_junction is not None:
        try:
            if is_junction():
                return True
        except OSError:
            return True
    return False


def _stat_identity(st: os.stat_result) -> Tuple[int, int]:
    return (st.st_dev, st.st_ino)


def _copy_stream_with_progress(
    infile: BinaryIO,
    outfile: BinaryIO,
    *,
    src: Path,
    dst: Path,
    total: int,
    progress: bool,
    expected_sha256: Optional[str],
    use_progress_bar: bool,
) -> None:
    """Copy bytes from *infile* to *outfile* with shared validation/progress logic."""
    copied = 0
    last_percent = -1
    next_milestone = 25
    chunk_size = 16 * 1024
    digest = hashlib.sha256() if expected_sha256 is not None else None

    while True:
        chunk = infile.read(chunk_size)
        if not chunk:
            break
        if digest is not None:
            digest.update(chunk)
        outfile.write(chunk)
        copied += len(chunk)
        if progress and total > 0:
            percent = min(100, int((copied * 100) / total))
            if percent != last_percent:
                if use_progress_bar:
                    print(
                        f"\rTransferring firmware: {percent:3d}% ({copied}/{total} bytes)",
                        end="",
                        file=sys.stderr,
                        flush=True,
                    )
                else:
                    while percent >= next_milestone:
                        print(
                            f"Transferring firmware: {next_milestone}% "
                            f"({copied}/{total} bytes)",
                            file=sys.stderr,
                        )
                        next_milestone += 25
                last_percent = percent
    if copied != total:
        raise OSError(f"Firmware write incomplete: {copied} of {total} bytes written to {dst}")
    if digest is not None and digest.hexdigest() != expected_sha256:
        raise ValueError(f"Refusing to copy firmware after source file changed: {src}")
    outfile.flush()
    os.fsync(outfile.fileno())


def _copy_uf2_without_dir_fd(
    src: Path,
    volume: Path,
    dry_run: bool,
    quiet: bool,
    progress: bool,
    expected_file_id: Optional[FirmwareFileId],
    expected_sha256: Optional[str],
    source_bytes: Optional[bytes],
) -> Path:
    """Portable copy path for platforms without POSIX dir_fd support.

    This is intentionally weaker than the POSIX dir_fd implementation for
    destination-directory replacement races, but still uses exclusive create,
    source fd validation, SHA-256 revalidation, and partial-write cleanup.
    """
    dst = volume / src.name
    if dry_run:
        if not quiet:
            print(f"DRY RUN: would copy {src} -> {dst}")
        return dst
    if _path_is_symlink_or_junction(volume):
        raise ValueError(f"Refusing to copy firmware through destination symlink: {volume}")
    volume_st = volume.stat()
    if not stat.S_ISDIR(volume_st.st_mode):
        raise OSError(f"not a directory: {volume}")
    if _path_is_symlink_or_junction(dst):
        raise ValueError(f"Refusing to copy firmware through destination symlink: {dst}")
    if dst.exists():
        raise ValueError(f"Refusing to overwrite existing destination file: {dst}")

    total = 0
    use_progress_bar = progress and sys.stderr.isatty()
    dst_opened = False
    src_fd: Optional[int] = None
    dst_fd: Optional[int] = None

    if source_bytes is not None:
        if expected_sha256 is None:
            raise ValueError("source_bytes requires expected_sha256")
        if hashlib.sha256(source_bytes).hexdigest() != expected_sha256:
            raise ValueError(f"Refusing to copy firmware after source file changed: {src}")

    src_open_flags = os.O_RDONLY | getattr(os, "O_BINARY", 0)
    if hasattr(os, "O_NOFOLLOW"):
        src_open_flags |= os.O_NOFOLLOW
    dst_open_flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL
    if hasattr(os, "O_NOFOLLOW"):
        dst_open_flags |= os.O_NOFOLLOW
    if hasattr(os, "O_BINARY"):
        dst_open_flags |= os.O_BINARY

    try:
        if source_bytes is None:
            src_fd = os.open(str(src), src_open_flags)
            src_st = os.fstat(src_fd)
            if not stat.S_ISREG(src_st.st_mode):
                raise OSError(f"not a regular file: {src}")
            if expected_file_id is not None and _stat_identity(src_st) != expected_file_id:
                raise ValueError(f"Refusing to copy firmware after source file changed: {src}")
            total = src_st.st_size
        else:
            total = len(source_bytes)
        if progress:
            print(f"Copying {src.name} to {volume} ({total} bytes)...", file=sys.stderr)

        # Re-check immediately before destination creation.  On platforms with
        # usable inode/device numbers this catches common directory swaps; on
        # filesystems without stable identities, exclusive create and same-path
        # writes are the remaining portable protections.
        volume_st_after = volume.stat()
        if _stat_identity(volume_st_after) != _stat_identity(volume_st):
            raise OSError(f"destination directory changed before copying: {volume}")
        if _path_is_symlink_or_junction(volume):
            raise ValueError(f"Refusing to copy firmware through destination symlink: {volume}")

        dst_fd = os.open(str(dst), dst_open_flags, 0o666)
        dst_opened = True
        infile_context: BinaryIO
        if source_bytes is not None:
            infile_context = io.BytesIO(source_bytes)
        else:
            assert src_fd is not None
            infile_context = os.fdopen(src_fd, "rb", closefd=False)
        with infile_context as infile:
            try:
                outfile = os.fdopen(dst_fd, "wb")
            except BaseException:
                os.close(dst_fd)
                dst_fd = None
                raise
            dst_fd = None
            with outfile:
                _copy_stream_with_progress(
                    infile,
                    outfile,
                    src=src,
                    dst=dst,
                    total=total,
                    progress=progress,
                    expected_sha256=expected_sha256,
                    use_progress_bar=use_progress_bar,
                )
    except BaseException:
        if dst_opened:
            try:
                dst.unlink()
            except OSError:
                pass
        raise
    finally:
        if dst_fd is not None:
            os.close(dst_fd)
        if src_fd is not None:
            os.close(src_fd)
        if use_progress_bar:
            print("", file=sys.stderr)

    if not quiet:
        print(f"Copied {src} -> {dst}")
    return dst


def copy_uf2(
    src: Path,
    volume: Path,
    dry_run: bool,
    quiet: bool = False,
    progress: bool = False,
    expected_file_id: Optional[FirmwareFileId] = None,
    expected_sha256: Optional[str] = None,
    source_bytes: Optional[bytes] = None,
) -> Path:
    """Copy *src* UF2 image to *volume* with progress reporting and partial-write cleanup.

    Raises :class:`OSError` if fewer bytes were written than expected
    (``copied != total``).  Any exception during the copy triggers cleanup:
    the partially-written destination is removed before the exception is
    re-raised.  After a successful write, the destination directory is fsync'd
    where supported.
    """
    dst = volume / src.name
    try:
        dst_is_symlink = dst.is_symlink()
    except AttributeError:
        dst_is_symlink = os.path.islink(dst)
    if dst_is_symlink:
        raise ValueError(f"Refusing to copy firmware through destination symlink: {dst}")
    if os.path.exists(src) and os.path.exists(dst) and os.path.samefile(src, dst):
        raise ValueError(f"Refusing to copy firmware onto itself: {src} -> {dst}")
    if src.resolve() == dst.resolve():
        raise ValueError(f"Refusing to copy firmware onto itself: {src} -> {dst}")
    if os.path.exists(dst):
        raise ValueError(f"Refusing to overwrite existing destination file: {dst}")
    if source_bytes is not None and expected_sha256 is None:
        raise ValueError("source_bytes requires expected_sha256")
    if dry_run:
        if not quiet:
            print(f"DRY RUN: would copy {src} -> {dst}")
        return dst
    if not _dir_fd_copy_supported():
        return _copy_uf2_without_dir_fd(
            src,
            volume,
            dry_run,
            quiet,
            progress,
            expected_file_id,
            expected_sha256,
            source_bytes,
        )
    volume_st = volume.stat()
    if not stat.S_ISDIR(volume_st.st_mode):
        raise OSError(f"not a directory: {volume}")
    total = 0
    # Use animated \r progress only on a real TTY; fall back to milestone lines
    # so CI logs stay readable when --progress is passed in non-interactive mode.
    use_progress_bar = progress and sys.stderr.isatty()
    dst_opened = False
    open_flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL
    if hasattr(os, "O_NOFOLLOW"):
        open_flags |= os.O_NOFOLLOW
    if hasattr(os, "O_BINARY"):
        open_flags |= os.O_BINARY
    src_fd: Optional[int] = None
    volume_fd: Optional[int] = None
    try:
        volume_open_flags = os.O_RDONLY | getattr(os, "O_DIRECTORY", 0) | getattr(os, "O_NOFOLLOW", 0)
        volume_fd = os.open(str(volume), volume_open_flags)
        volume_fd_st = os.fstat(volume_fd)
        if not stat.S_ISDIR(volume_fd_st.st_mode):
            raise OSError(f"not a directory: {volume}")
        if (volume_fd_st.st_dev, volume_fd_st.st_ino) != (volume_st.st_dev, volume_st.st_ino):
            raise OSError(f"destination directory changed while opening: {volume}")
        try:
            existing_st = os.stat(src.name, dir_fd=volume_fd, follow_symlinks=False)
        except FileNotFoundError:
            pass
        else:
            if stat.S_ISLNK(existing_st.st_mode):
                raise ValueError(f"Refusing to copy firmware through destination symlink: {dst}")
            raise ValueError(f"Refusing to overwrite existing destination file: {dst}")
        infile_context: BinaryIO
        if source_bytes is not None:
            if hashlib.sha256(source_bytes).hexdigest() != expected_sha256:
                raise ValueError(f"Refusing to copy firmware after source file changed: {src}")
            total = len(source_bytes)
            infile_context = io.BytesIO(source_bytes)
        elif expected_file_id is None:
            total = src.stat().st_size
            infile_context = src.open("rb")
        else:
            src_open_flags = os.O_RDONLY | getattr(os, "O_BINARY", 0) | getattr(os, "O_NOFOLLOW", 0)
            src_fd = os.open(str(src), src_open_flags)
            src_st = os.fstat(src_fd)
            if not stat.S_ISREG(src_st.st_mode):
                raise OSError(f"not a regular file: {src}")
            if (src_st.st_dev, src_st.st_ino) != expected_file_id:
                raise ValueError(f"Refusing to copy firmware after source file changed: {src}")
            total = src_st.st_size
            infile_context = os.fdopen(src_fd, "rb")
            src_fd = None
        if progress:
            print(f"Copying {src.name} to {volume} ({total} bytes)...", file=sys.stderr)
        with infile_context as infile:
            fd = os.open(src.name, open_flags, 0o666, dir_fd=volume_fd)
            dst_opened = True
            try:
                outfile = os.fdopen(fd, "wb")
            except BaseException:
                os.close(fd)
                raise
            with outfile:
                _copy_stream_with_progress(
                    infile,
                    outfile,
                    src=src,
                    dst=dst,
                    total=total,
                    progress=progress,
                    expected_sha256=expected_sha256,
                    use_progress_bar=use_progress_bar,
                )
    except BaseException:
        # Remove any partially-written destination so a corrupt UF2 is never
        # left on the bootloader volume.  The caller can retry cleanly.
        if dst_opened:
            try:
                if volume_fd is not None:
                    os.unlink(src.name, dir_fd=volume_fd)
                else:
                    dst.unlink()
            except OSError:
                pass
        raise
    finally:
        if src_fd is not None:
            os.close(src_fd)
        if volume_fd is not None:
            try:
                os.fsync(volume_fd)
            except OSError:
                pass
            os.close(volume_fd)
        # Always restore the terminal cursor to a clean line, whether the copy
        # succeeded or failed.
        if use_progress_bar:
            print("", file=sys.stderr)
    if not quiet:
        print(f"Copied {src} -> {dst}")
    return dst
