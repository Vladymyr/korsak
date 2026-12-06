#!/usr/bin/env python3
r"""Copy C:\hiberfil.sys from a running Windows system to a new file.

Run with elevated CPython and dissect.ntfs installed. The source is opened
read-only as \\.\C: and the output contains the file's unnamed NTFS data stream.
"""

import argparse
from contextlib import contextmanager
import hashlib
import io
import json
import mmap
import os
from pathlib import Path
import tempfile

from dissect.ntfs import NTFS
from dissect.ntfs.exceptions import Error as NtfsError
from dissect.util.stream import AlignedStream


CHUNK_SIZE = 4 * 1024 * 1024
HEADER_SIZE = 4096


class VolumeStream(AlignedStream):
    """Adapt NTFS parser reads to the volume's sector-aligned I/O."""

    def __init__(self, source, buffer, sector_size):
        super().__init__(align=sector_size)
        self.source = source
        self.buffer = buffer

    def _read(self, offset, length):
        if length < 0:
            raise ValueError("An explicit length is required for raw volume reads")
        self.source.seek(offset)
        blocks = []
        with memoryview(self.buffer) as view:
            while length:
                count = min(length, len(view))
                if self.source.readinto(view[:count]) != count:
                    raise OSError(f"Short read from volume at byte {offset}")
                blocks.append(view[:count].tobytes())
                offset += count
                length -= count
        return b"".join(blocks)


@contextmanager
def open_system_volume():
    import _winapi
    import ctypes
    from ctypes import wintypes
    import msvcrt

    get_disk_free_space = ctypes.WinDLL("kernel32", use_last_error=True).GetDiskFreeSpaceW
    get_disk_free_space.argtypes = [wintypes.LPCWSTR] + [ctypes.POINTER(wintypes.DWORD)] * 4
    get_disk_free_space.restype = wintypes.BOOL
    geometry = [wintypes.DWORD() for _ in range(4)]
    if not get_disk_free_space("C:\\", *(ctypes.byref(value) for value in geometry)):
        raise ctypes.WinError(ctypes.get_last_error())
    sector_size = geometry[1].value
    if not sector_size or CHUNK_SIZE % sector_size or mmap.ALLOCATIONGRANULARITY % sector_size:
        raise OSError(f"Unsupported logical sector size {sector_size}")

    # Share reads and writes with the mounted filesystem.
    share_mode = 0x1 | 0x2  # FILE_SHARE_READ | FILE_SHARE_WRITE
    no_buffering = 0x20000000  # FILE_FLAG_NO_BUFFERING
    handle = _winapi.CreateFile(
        r"\\.\C:", _winapi.GENERIC_READ, share_mode, 0, _winapi.OPEN_EXISTING, no_buffering, 0,
    )
    try:
        fd = msvcrt.open_osfhandle(handle, os.O_RDONLY | os.O_BINARY)
    except BaseException:
        _winapi.CloseHandle(handle)
        raise
    try:
        # A Windows mapping gives the direct I/O buffer allocation-granularity alignment.
        with io.FileIO(fd, "rb", closefd=False) as source, mmap.mmap(-1, CHUNK_SIZE) as buffer:
            with VolumeStream(source, buffer, sector_size) as volume:
                yield volume
    finally:
        os.close(fd)


def copy_hiberfil(volume, output: Path) -> dict:
    record = NTFS(volume).mft.get("/hiberfil.sys")
    size = record.size()
    runs = record.dataruns()
    if size < HEADER_SIZE:
        raise OSError(f"hiberfil.sys is shorter than one header page ({size} bytes)")
    if output.exists():
        raise FileExistsError(f"Output already exists: {output}")

    digest = hashlib.sha256()
    total = 0
    pending = None
    try:
        with record.open() as src, tempfile.NamedTemporaryFile(
            mode="wb", dir=output.parent, suffix=".partial", delete=False,
        ) as dst:
            pending = Path(dst.name)
            header = src.read(HEADER_SIZE)
            chunk = header
            while chunk:
                dst.write(chunk)
                digest.update(chunk)
                total += len(chunk)
                chunk = src.read(CHUNK_SIZE)
        if total != size:
            raise OSError(f"Short or inconsistent copy: read {total} of {size} bytes")

        # Re-read the live metadata and header as a check for concurrent changes.
        current = NTFS(volume).mft.get("/hiberfil.sys")
        with current.open() as src:
            if (
                current != record or current.size() != size or current.dataruns() != runs
                or src.read(HEADER_SIZE) != header
            ):
                raise OSError("hiberfil.sys changed during the copy")

        # On Windows rename fails if the destination appeared during the copy.
        pending.rename(output)
        pending = None
    finally:
        if pending is not None:
            pending.unlink(missing_ok=True)

    return {
        "path": str(output),
        "size_bytes": total,
        "sha256": digest.hexdigest(),
        "signature": header[:4].decode("ascii", errors="backslashreplace"),
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="New output file in an existing directory")
    args = parser.parse_args()
    if os.name != "nt":
        parser.exit(1, "This command requires Windows.\n")
    try:
        with open_system_volume() as volume:
            print(json.dumps(copy_hiberfil(volume, args.output), indent=2))
    except PermissionError as exc:
        parser.exit(1, f"Access denied. Use an elevated prompt and a writable output directory.\n{exc}\n")
    except (OSError, ValueError, EOFError, NtfsError) as exc:
        parser.exit(1, f"Could not copy hiberfil.sys: {exc}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
