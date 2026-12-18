#!/usr/bin/env python3
"""Use the Windows test VM's QMP and QEMU guest-agent Unix sockets."""

import argparse
import base64
import json
import os
from pathlib import Path
import secrets
import socket
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "common"))
from qmp import QMPClient


STATE = Path(os.environ.get("KORSAK_WINDOWS_DIR", "~/korsak-vms/windows")).expanduser().resolve()
GUEST = r"C:\Korsak"


def vm_running(pidfile=STATE / "qemu.pid"):
    try:
        pid = int(pidfile.read_text())
        if pid <= 1:
            raise ValueError("invalid QEMU pid")
        os.kill(pid, 0)
    except (FileNotFoundError, ProcessLookupError):
        return False
    return True


class Agent:
    def __init__(self, timeout=10):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.settimeout(timeout)

    def __enter__(self):
        try:
            self.sock.connect(str(STATE / "ga.sock"))
            self.stream = self.sock.makefile("rb")
            token = secrets.randbits(32)
            self.send("guest-sync-delimited", {"id": token}, prefix=b"\xff")
            while True:
                line = self.stream.readline()
                if not line:
                    raise EOFError("Guest agent closed during synchronization")
                if b"\xff" in line:
                    if json.loads(line.rsplit(b"\xff", 1)[1]).get("return") == token:
                        return self
        except BaseException:
            if hasattr(self, "stream"):
                self.stream.close()
            self.sock.close()
            raise

    def __exit__(self, *_):
        self.stream.close()
        self.sock.close()

    def send(self, command, arguments=None, prefix=b""):
        request = {"execute": command}
        if arguments is not None:
            request["arguments"] = arguments
        self.sock.sendall(prefix + json.dumps(request).encode() + b"\n")

    def call(self, command, arguments=None):
        self.send(command, arguments)
        line = self.stream.readline()
        if not line:
            raise EOFError(f"Guest agent closed during {command}")
        reply = json.loads(line)
        if "error" in reply:
            raise RuntimeError(f"{command}: {reply['error']['desc']}")
        return reply["return"]

    def start(self, path, args, capture=False, env=None):
        request = {"path": path, "arg": args, "capture-output": capture}
        if env:
            request["env"] = env
        return self.call("guest-exec", request)["pid"]

    def run(self, path, args, timeout=60):
        pid = self.start(path, args, capture=True)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            result = self.call("guest-exec-status", {"pid": pid})
            if result["exited"]:
                return result
            time.sleep(0.25)
        raise TimeoutError(f"{path} still running (guest PID {pid})")

    def file_chunks(self, path):
        handle = self.call("guest-file-open", {"path": path, "mode": "rb"})
        try:
            while True:
                data = self.call("guest-file-read", {"handle": handle, "count": 65536})
                yield base64.b64decode(data.get("buf-b64", ""))
                if data["eof"] or not data["count"]:
                    break
        finally:
            self.call("guest-file-close", {"handle": handle})

    def put(self, source, target):
        with Path(source).open("rb") as stream:
            handle = self.call("guest-file-open", {"path": target, "mode": "wb"})
            try:
                while chunk := stream.read(65536):
                    written = self.call("guest-file-write", {
                        "handle": handle, "buf-b64": base64.b64encode(chunk).decode(),
                    })
                    if written["count"] != len(chunk):
                        raise OSError(f"Short write to {target}: {written['count']} of {len(chunk)}")
            finally:
                self.call("guest-file-close", {"handle": handle})


def connect_qmp(timeout=10):
    qmp = QMPClient(str(STATE / "qmp.sock"), timeout=timeout)
    qmp.connect()
    return qmp


def watch_install():
    deadline = time.monotonic() + 55 * 60
    screen_num = max((int(path.stem.split("-")[-1])
                      for path in STATE.glob("install-[0-9][0-9][0-9].ppm")), default=0)
    while time.monotonic() < deadline:
        screen_num += 1
        stamp = time.strftime("%Y-%m-%dT%H:%M:%S%z")
        try:
            qmp = connect_qmp()
            try:
                status = qmp.query_status()["status"]
                if screen_num % 2:
                    path = STATE / f"install-{screen_num:03}.ppm"
                    qmp.execute("screendump", {"filename": str(path)})
            finally:
                qmp.close()
            print(stamp, status, flush=True)
            with Agent(timeout=3) as guest:
                guest.call("guest-ping")
            print(stamp, "guest-ping succeeded", flush=True)
            return
        except (OSError, EOFError, json.JSONDecodeError, RuntimeError) as exc:
            print(stamp, type(exc).__name__, str(exc), flush=True)
        time.sleep(30)
    raise TimeoutError("Installation watcher did not see guest-ping within 55 minutes")


def scan_image(path, probe_log):
    """Count complete markers, including occurrences across chunk boundaries."""
    import re

    marker = re.search(
        rb"EVENT=SENTINELS secret_prefix=(\S+) secret_hex=([0-9a-f]{16}) "
        rb"control_prefix=(\S+) control_hex=([0-9a-f]{16})",
        Path(probe_log).read_bytes(),
    )
    if marker is None:
        raise ValueError(f"No sentinel seeds in {probe_log}")
    needles = [marker[1] + marker[2], marker[3] + marker[4]]
    counts = [0, 0]
    keep = max(map(len, needles)) - 1
    previous = b""
    with Path(path).open("rb") as stream:
        while chunk := stream.read(4 * 1024 * 1024):
            block = previous + chunk
            for index, needle in enumerate(needles):
                counts[index] += block.count(needle) - previous.count(needle)
            previous = block[-keep:]
    return dict(zip(("secret", "control"), counts))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    subs = parser.add_subparsers(dest="action", required=True)
    for action in ("ping", "watch-install"):
        subs.add_parser(action)
    command = subs.add_parser("exec")
    command.add_argument("program")
    command.add_argument("args", nargs=argparse.REMAINDER)
    qmp_command = subs.add_parser("qmp")
    qmp_command.add_argument("command")
    qmp_command.add_argument("arguments", nargs="?", type=json.loads)
    put = subs.add_parser("put")
    put.add_argument("host_file")
    put.add_argument("guest_path")
    get = subs.add_parser("get")
    get.add_argument("guest_path")
    get.add_argument("host_file")
    scan = subs.add_parser("scan")
    scan.add_argument("image")
    scan.add_argument("probe_log")
    args = parser.parse_args()
    os.umask(0o077)
    if args.action == "watch-install":
        watch_install()
    elif args.action == "qmp":
        qmp = connect_qmp(timeout=60)
        try:
            print(json.dumps(qmp.execute(args.command, args.arguments)))
        finally:
            qmp.close()
    elif args.action == "scan":
        print(json.dumps(scan_image(args.image, args.probe_log)))
    else:
        with Agent() as guest:
            if args.action == "ping":
                print(json.dumps(guest.call("guest-ping")))
            elif args.action == "exec":
                result = guest.run(args.program, args.args)
                sys.stdout.buffer.write(base64.b64decode(result.get("out-data", "")))
                sys.stderr.buffer.write(base64.b64decode(result.get("err-data", "")))
                return result.get("exitcode", 1)
            elif args.action == "put":
                guest.put(args.host_file, args.guest_path)
            elif args.action == "get":
                with Path(args.host_file).open("wb") as stream:
                    for chunk in guest.file_chunks(args.guest_path):
                        stream.write(chunk)
    return 0


if __name__ == "__main__":
    sys.exit(main())
