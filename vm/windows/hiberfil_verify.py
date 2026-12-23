#!/usr/bin/env python3
"""Extract, decompress, and scan Windows Server 2022 / Win10+ hiberfil.sys images.

Requires a Python environment with:
  - dissect.hypervisor, dissect.volume, dissect.ntfs (for read-only QCOW2/NTFS extraction)
  - xpress_lz77 or dissect.util (for Xpress LZ77 and Xpress-Huffman decompression)
"""

import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from control import Agent, GUEST, STATE, connect_qmp, scan_image, vm_running
from scenarios import VM_SCRIPT, agent_ping, metrics, qmp_event, resume_lines, retry

PAGE_SIZE = 4096
NPFL_OFFSET = 0x058  # PO_MEMORY_IMAGE.NumPagesForLoader (x64)
FBRP_OFFSET = 0x068  # PO_MEMORY_IMAGE.FirstBootRestorePage (x64)
FKRP_OFFSET = 0x070  # PO_MEMORY_IMAGE.FirstKernelRestorePage (Win10+)
KPP_CANDIDATES = (
    ("23h2", 0x230, 0x3FFFFF),        # Win10 1703 - Win11 23H2 / Server 2022
    ("24h2-early", 0x238, 0x1FFFFF),  # Win11 24H2 build 26100.1742
    ("24h2", 0x250, 0x1FFFFF),        # Win11 24H2+ later builds
)


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        while chunk := stream.read(4 * 1024 * 1024):
            digest.update(chunk)
    return digest.hexdigest()


def extract_from_qcow2(qcow2_path: Path, dst_path: Path, partition_index: int = 2) -> dict:
    """Read C:\\hiberfil.sys directly from a powered-off QCOW2 image without root."""
    from dissect.hypervisor.disk.qcow2 import QCow2
    from dissect.ntfs import NTFS
    from dissect.volume.disk import Disk

    dst_path.parent.mkdir(parents=True, exist_ok=True)
    digest = hashlib.sha256()
    total = 0
    started = time.monotonic()
    with qcow2_path.open("rb") as raw_qcow2:
        disk_stream = QCow2(raw_qcow2).open()
        part = Disk(disk_stream).partitions[partition_index]
        ntfs = NTFS(part.open())
        record = ntfs.mft.get("/hiberfil.sys")
        expected = record.size()
        with record.open() as src, dst_path.open("wb") as dst:
            while chunk := src.read(4 * 1024 * 1024):
                dst.write(chunk)
                digest.update(chunk)
                total += len(chunk)
    if total != expected:
        raise IOError(f"Short read extracting hiberfil.sys: {total} of {expected} bytes")
    return {
        "path": str(dst_path),
        "size_bytes": total,
        "sha256": digest.hexdigest(),
        "elapsed_s": round(time.monotonic() - started, 2),
    }


def _load_decompressor(backend: str):
    if backend in ("auto", "xpress_lz77"):
        try:
            import xpress_lz77

            def _dec_xpress(data: bytes, flag: int, out_size: int) -> bytes:
                if flag in (0, 1):
                    return bytes(xpress_lz77.lz77_plain_decompress_py(data))
                if flag in (2, 3):
                    return bytes(xpress_lz77.lz77_huffman_decompress_py(data, out_size))
                raise ValueError(f"Unsupported Xpress flag: {flag}")

            return "xpress_lz77", _dec_xpress
        except ImportError:
            if backend == "xpress_lz77":
                raise
    if backend in ("auto", "dissect"):
        from dissect.util.compression import lzxpress, lzxpress_huffman

        def _dec_dissect(data: bytes, flag: int, out_size: int) -> bytes:
            del out_size
            if flag in (0, 1):
                return lzxpress.decompress(data)
            if flag in (2, 3):
                return lzxpress_huffman.decompress(data)
            raise ValueError(f"Unsupported Xpress flag: {flag}")

        return "dissect.util.compression", _dec_dissect
    raise ValueError(f"Unknown backend: {backend}")


def load_sentinels(probe_log: Path) -> tuple[bytes, bytes]:
    marker = re.search(
        rb"EVENT=SENTINELS secret_prefix=(\S+) secret_hex=([0-9a-f]{16}) "
        rb"control_prefix=(\S+) control_hex=([0-9a-f]{16})",
        probe_log.read_bytes(),
    )
    if marker is None:
        raise ValueError(f"No sentinel seeds in {probe_log}")
    return marker[1] + marker[2], marker[3] + marker[4]


def decode_hiberfil(
    hiberfil_path: Path,
    probe_log: Path | None = None,
    *,
    out_raw: Path | None = None,
    backend: str = "auto",
) -> dict:
    """Decompress Windows 10 / Server 2022 hiberfil.sys compression sets and optionally scan/write."""
    backend_name, decompress = _load_decompressor(backend)
    needles = load_sentinels(probe_log) if probe_log else None

    started = time.monotonic()
    with hiberfil_path.open("rb") as fh:
        def read_exact(size):
            data = fh.read(size)
            if len(data) != size:
                raise IOError(f"Unexpected EOF at {hex(fh.tell())}: read {len(data)} of {size} bytes")
            return data

        page0 = read_exact(PAGE_SIZE)
        sig = page0[0:4]
        if sig != b"HIBR":
            raise ValueError(f"Expected HIBR signature, got {sig!r}")
        page_size = struct.unpack_from("<I", page0, 0x18)[0]
        if page_size != PAGE_SIZE:
            raise ValueError(f"Unsupported PageSize: {page_size}")

        npfl = struct.unpack_from("<Q", page0, NPFL_OFFSET)[0]
        fbrp = struct.unpack_from("<Q", page0, FBRP_OFFSET)[0]
        fkrp = struct.unpack_from("<Q", page0, FKRP_OFFSET)[0]

        def _walk_matches(start_off: int, wanted_pages: int, csize_mask: int) -> bool:
            if wanted_pages == 0:
                fh.seek(start_off)
                b = fh.read(4)
                return b == bytes(4)
            off = start_off
            pages = 0
            while pages < wanted_pages:
                fh.seek(off)
                b = fh.read(4)
                if len(b) < 4:
                    return False
                hdr = struct.unpack("<I", b)[0]
                ndesc = hdr & 0xFF
                csize = (hdr >> 8) & csize_mask
                if ndesc == 0 or ndesc > 16 or csize == 0:
                    return False
                descs_raw = fh.read(ndesc * 8)
                if len(descs_raw) < ndesc * 8:
                    return False
                descs = struct.unpack(f"<{ndesc}Q", descs_raw)
                pages += sum(1 + (d & 0xF) for d in descs)
                off += 4 + ndesc * 8 + csize
            return pages == wanted_pages

        for cand_name, cand_off, cand_mask in KPP_CANDIDATES:
            cand_kpp = struct.unpack_from("<Q", page0, cand_off)[0]
            if _walk_matches(fkrp * PAGE_SIZE, cand_kpp, cand_mask):
                layout_name, kpp, csize_mask = cand_name, cand_kpp, cand_mask
                break
        else:
            raise ValueError("Unsupported hibernation layout or incomplete kernel section")

        sections = [("boot", fbrp * PAGE_SIZE, npfl)]
        if kpp > 0:
            sections.append(("kernel", fkrp * PAGE_SIZE, kpp))

        raw_fh = out_raw.open("wb") if out_raw else None
        try:
            algos: dict[str, int] = {}
            sets = 0
            decoded_pages = 0
            per_page_secret = 0
            per_page_control = 0
            secret_pages = 0
            control_pages = 0
            max_pfn = 0

            for section_name, start_off, wanted_pages in sections:
                off = start_off
                section_pages = 0
                while section_pages < wanted_pages:
                    fh.seek(off)
                    hdr = struct.unpack("<I", read_exact(4))[0]
                    ndesc = hdr & 0xFF
                    csize = (hdr >> 8) & csize_mask
                    algo = (hdr >> 30) & 0x3
                    if ndesc == 0 or ndesc > 16 or csize == 0:
                        raise ValueError(
                            f"Invalid compression-set header {hex(hdr)} at {hex(off)}"
                        )
                    descs = struct.unpack(f"<{ndesc}Q", read_exact(ndesc * 8))
                    runs = [(d >> 4, 1 + (d & 0xF)) for d in descs]
                    set_pages = sum(count for _, count in runs)
                    if section_pages + set_pages > wanted_pages:
                        raise ValueError(f"{section_name} section exceeds {wanted_pages} pages")
                    expected_len = set_pages * PAGE_SIZE
                    cdata = read_exact(csize)
                    if csize == expected_len:
                        raw = cdata
                        key = "raw"
                    else:
                        raw = decompress(cdata, algo, expected_len)
                        key = f"algo={algo}"
                    algos[key] = algos.get(key, 0) + 1
                    if len(raw) != expected_len:
                        raise ValueError(
                            f"{section_name} set at {hex(off)} decoded to {len(raw)} bytes, "
                            f"expected {expected_len}"
                        )

                    pos = 0
                    for pfn, count in runs:
                        run_bytes = raw[pos : pos + count * PAGE_SIZE]
                        if raw_fh is not None:
                            raw_fh.seek(pfn * PAGE_SIZE)
                            raw_fh.write(run_bytes)
                        if pfn + count > max_pfn:
                            max_pfn = pfn + count
                        if needles is not None:
                            for idx in range(count):
                                pg = run_bytes[idx * PAGE_SIZE : (idx + 1) * PAGE_SIZE]
                                sh = pg.count(needles[0])
                                ch = pg.count(needles[1])
                                per_page_secret += sh
                                per_page_control += ch
                                if sh:
                                    secret_pages += 1
                                if ch:
                                    control_pages += 1
                        pos += count * PAGE_SIZE

                    section_pages += set_pages
                    decoded_pages += set_pages
                    sets += 1
                    off += 4 + ndesc * 8 + csize
        finally:
            if raw_fh is not None:
                raw_fh.close()

    report = {
        "hiberfil": str(hiberfil_path),
        "backend": backend_name,
        "layout": layout_name,
        "signature": "HIBR",
        "page_size": page_size,
        "first_boot_restore_page": fbrp,
        "num_pages_for_loader": npfl,
        "first_kernel_restore_page": fkrp,
        "kernel_pages_processed": kpp,
        "compression_sets": sets,
        "decoded_pages": decoded_pages,
        "decoded_mib": round(decoded_pages * PAGE_SIZE / (1024 * 1024), 2),
        "algorithms": algos,
        "bad_size_sets": 0,
        "max_physical_bytes": max_pfn * PAGE_SIZE,
        "elapsed_s": round(time.monotonic() - started, 2),
    }
    if needles is not None:
        report["raw_hiberfil_counts"] = scan_image(hiberfil_path, probe_log)
        report["per_page_counts"] = {
            "secret": per_page_secret,
            "secret_pages": secret_pages,
            "control": per_page_control,
            "control_pages": control_pages,
        }
        if out_raw is not None:
            report["decompressed_raw_path"] = str(out_raw)
            report["decompressed_physical_counts"] = scan_image(out_raw, probe_log)
    return report


def image_counts(decoded: dict) -> dict:
    """Return marker counts for the decoded image.

    A page can occur twice, and the reassembled image keeps only the last copy.
    The per-page count includes each copy, but it misses markers that cross pages.
    """
    pages = decoded["per_page_counts"]
    image = decoded.get("decompressed_physical_counts") or pages
    return {"secret": max(image["secret"], pages["secret"]), "control": image["control"]}


def image_result(passed: bool, *images: dict) -> str:
    """Report INCONCLUSIVE for a secret that occurs only outside the decoded image.

    Such a secret can come from an earlier image in the unused file tail.
    """
    if not passed:
        return "FAIL"
    stray = any(decoded["raw_hiberfil_counts"]["secret"] and not image_counts(decoded)["secret"]
                for decoded in images)
    return "INCONCLUSIVE" if stray else "PASS"


def run_mode(out_dir: Path, mode: str, *, backend: str = "auto", keep_raw: bool = True) -> dict:
    """Run one S4 hibernation cycle (normal or refusal), extract & verify hiberfil.sys."""
    env = os.environ.copy()
    env["KORSAK_WINDOWS_VGA"] = "none"
    if not vm_running():
        subprocess.run(["bash", str(VM_SCRIPT), "boot"], env=env, check=True)
    retry(agent_ping, timeout=180, interval=3)

    guest_log = f"{GUEST}\\hiber-{mode}-{time.time_ns()}.log"
    flags = "--refuse " if mode == "refusal" else ""
    launch = f"{GUEST}\\korsak_winprobe_trace.exe {flags}--run-for-seconds 900 > {guest_log} 2>&1"
    with Agent() as agent:
        agent.start(r"C:\Windows\System32\cmd.exe", ["/d", "/c", launch])

    def _read_guest_log(needle: bytes):
        def _poll():
            with Agent(timeout=5) as agent:
                res = agent.run(r"C:\Windows\System32\cmd.exe", ["/d", "/c", "type " + guest_log], timeout=10)
            if res.get("exitcode") != 0:
                return None
            data = base64.b64decode(res.get("out-data", ""))
            return data if needle in data else None
        return retry(_poll, timeout=90, interval=1)

    initial = _read_guest_log(b"EVENT=READY")
    initial_log = out_dir / f"{mode}.probe.initial.log"
    initial_log.write_bytes(initial)
    pid = int(re.search(rb"EVENT=READY pid=(\d+)", initial)[1])

    qmp = connect_qmp()
    try:
        with Agent() as agent:
            agent.start(r"C:\Windows\System32\shutdown.exe", ["/h"])
        try:
            qmp_ev = qmp_event(qmp, {"SUSPEND_DISK", "SHUTDOWN"}, timeout=120)
        except EOFError:
            qmp_ev = "socket closed"
    finally:
        qmp.close()

    retry(lambda: True if not vm_running() else None, timeout=120, interval=1)
    time.sleep(2)

    hib_path = out_dir / f"hiberfil-{mode}.sys"
    extracted = extract_from_qcow2(STATE / "windows.qcow2", hib_path)
    out_raw = out_dir / f"hiberfil-{mode}.raw" if keep_raw else None
    decoded = decode_hiberfil(hib_path, initial_log, out_raw=out_raw, backend=backend)

    # Boot to resume and collect full probe log
    subprocess.run(["bash", str(VM_SCRIPT), "boot"], env=env, check=True)
    retry(agent_ping, timeout=180, interval=3)
    full = _read_guest_log(b"EVENT=RESUME_RETURN cycle=1")
    full_log = out_dir / f"{mode}.probe.log"
    full_log.write_bytes(full)
    res, verified, valid = resume_lines(full, 1, refuse=mode == "refusal")

    with Agent() as agent:
        agent.run(r"C:\Windows\System32\taskkill.exe", ["/pid", str(pid), "/f"])

    result = {
        "mode": mode,
        "probe_pid": pid,
        "qmp_hibernate": qmp_ev,
        "extracted": extracted,
        "decoded": decoded,
        "resume": res,
        "verification": verified,
        "timings": metrics(full),
    }
    counts = image_counts(decoded)
    if mode == "normal":
        passed = (
            res == "OK"
            and valid
            and counts["secret"] == 0
            and counts["control"] > 0
        )
    else:
        passed = (
            res == "FAILED"
            and valid
            and counts["secret"] > 0
            and counts["control"] > 0
        )
    result["result"] = image_result(passed, decoded)
    (out_dir / f"{mode}.hiberfil.json").write_text(json.dumps(result, indent=2) + "\n")
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    subs = parser.add_subparsers(dest="cmd", required=True)

    p_ext = subs.add_parser("extract", help="Extract C:\\hiberfil.sys from powered-off QCOW2")
    p_ext.add_argument("qcow2", type=Path)
    p_ext.add_argument("output", type=Path)
    p_ext.add_argument("--partition", type=int, default=2)

    p_dec = subs.add_parser("decode", help="Decompress and scan an extracted hiberfil.sys")
    p_dec.add_argument("hiberfil", type=Path)
    p_dec.add_argument("--probe-log", type=Path)
    p_dec.add_argument("--out-raw", type=Path)
    p_dec.add_argument("--backend", choices=("auto", "xpress_lz77", "dissect"), default="auto")

    p_run = subs.add_parser("run", help="Run normal and/or refusal S4 hibernation checks")
    p_run.add_argument("out_dir", type=Path)
    p_run.add_argument("--modes", nargs="+", choices=("normal", "refusal"), default=["normal", "refusal"])
    p_run.add_argument("--backend", choices=("auto", "xpress_lz77", "dissect"), default="auto")
    p_run.add_argument("--no-keep-raw", action="store_true")

    args = parser.parse_args()
    os.umask(0o077)

    if args.cmd == "extract":
        print(json.dumps(extract_from_qcow2(args.qcow2, args.output, args.partition), indent=2))
        return 0
    if args.cmd == "decode":
        print(json.dumps(
            decode_hiberfil(args.hiberfil, args.probe_log, out_raw=args.out_raw, backend=args.backend),
            indent=2,
        ))
        return 0

    args.out_dir.mkdir(parents=True, exist_ok=True)
    failed = False
    try:
        for mode in args.modes:
            try:
                res = run_mode(args.out_dir, mode, backend=args.backend, keep_raw=not args.no_keep_raw)
            except (OSError, ValueError) as exc:
                res = {"mode": mode, "result": "FAIL", "error": str(exc)}
                (args.out_dir / f"{mode}.hiberfil.json").write_text(json.dumps(res, indent=2) + "\n")
                print(f"{mode.upper()}: FAIL: {exc}", file=sys.stderr)
                return 1
            print(f"{mode.upper()}: {res['result']}", flush=True)
            failed |= res["result"] != "PASS"
    finally:
        if vm_running():
            try:
                with Agent() as agent:
                    agent.start(r"C:\Windows\System32\shutdown.exe", ["/s", "/t", "0"])
                retry(lambda: True if not vm_running() else None, timeout=120, interval=1)
            except Exception as exc:
                print(f"Warning: could not cleanly shut down guest: {exc}", file=sys.stderr)
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
