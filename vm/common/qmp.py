#!/usr/bin/env python3
"""Minimal QMP client and memory-dump scanner for Korsak VM tests."""

import argparse
import json
import os
import socket
import sys
import time


class QMPClient:
    def __init__(self, sock_path: str, timeout: float = 30.0):
        self.sock_path = sock_path
        self.timeout = timeout
        self.sock = None
        self.buf = b""
        self.events = []

    def connect(self):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(self.timeout)
        self.sock.connect(self.sock_path)
        greeting = self._read_msg()
        if "QMP" not in greeting:
            raise RuntimeError(f"Unexpected QMP greeting: {greeting}")
        self.execute("qmp_capabilities")
        return greeting

    def close(self):
        if self.sock is not None:
            try:
                self.sock.close()
            finally:
                self.sock = None

    def _read_msg(self, timeout=None):
        if timeout is not None:
            self.sock.settimeout(timeout)
        else:
            self.sock.settimeout(self.timeout)
        while b"\n" not in self.buf:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("QMP socket closed")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line.decode("utf-8"))

    def execute(self, cmd: str, arguments: dict = None, timeout: float = None):
        payload = {"execute": cmd}
        if arguments is not None:
            payload["arguments"] = arguments
        data = (json.dumps(payload) + "\n").encode("utf-8")
        self.sock.settimeout(timeout if timeout is not None else self.timeout)
        self.sock.sendall(data)
        while True:
            msg = self._read_msg(timeout=timeout)
            if "event" in msg:
                self.events.append(msg)
                continue
            if "error" in msg:
                raise RuntimeError(f"QMP error for {cmd}: {msg['error']}")
            if "return" in msg:
                return msg["return"]
            raise RuntimeError(f"Unexpected QMP message: {msg}")

    def query_status(self):
        return self.execute("query-status")

    def wait_event(self, event_name: str, timeout: float = 60.0):
        deadline = time.monotonic() + timeout
        for i, ev in enumerate(self.events):
            if ev.get("event") == event_name:
                return self.events.pop(i)
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError(f"Timed out waiting for QMP event {event_name}")
            try:
                msg = self._read_msg(timeout=min(remaining, 1.0))
            except socket.timeout:
                continue
            if msg.get("event") == event_name:
                return msg
            if "event" in msg:
                self.events.append(msg)


def cmd_status(args):
    c = QMPClient(args.socket, timeout=args.timeout)
    c.connect()
    try:
        res = c.query_status()
    finally:
        c.close()
    if args.json:
        print(json.dumps(res))
    else:
        print(res.get("status", ""))


def cmd_wait_status(args):
    deadline = time.monotonic() + args.timeout
    last_status = None
    while True:
        try:
            c = QMPClient(args.socket, timeout=min(5.0, max(1.0, deadline - time.monotonic())))
            c.connect()
            try:
                res = c.query_status()
            finally:
                c.close()
            st = res.get("status")
            last_status = st
            if st == args.target:
                print(st)
                return
        except (FileNotFoundError, ConnectionRefusedError, EOFError, BrokenPipeError, OSError) as exc:
            if args.target == "exited":
                print("exited")
                return
            last_status = f"disconnected({exc})"
        if time.monotonic() >= deadline:
            print(f"Timed out waiting for status '{args.target}' (last: {last_status})", file=sys.stderr)
            sys.exit(1)
        time.sleep(args.poll_interval)


def cmd_dump_memory(args):
    out_path = os.path.abspath(args.output)
    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    if os.path.exists(out_path):
        os.unlink(out_path)
    c = QMPClient(args.socket, timeout=args.timeout)
    c.connect()
    t0 = time.monotonic()
    try:
        res = c.execute(
            "dump-guest-memory",
            {
                "paging": bool(args.paging),
                "protocol": f"file:{out_path}",
                "format": args.format,
                "detach": False,
            },
            timeout=args.timeout,
        )
    finally:
        c.close()
    dt = time.monotonic() - t0
    size = os.path.getsize(out_path) if os.path.exists(out_path) else 0
    print(json.dumps({"output": out_path, "bytes": size, "seconds": round(dt, 3), "return": res}))


def cmd_wakeup(args):
    c = QMPClient(args.socket, timeout=args.timeout)
    c.connect()
    try:
        res = c.execute("system_wakeup")
    finally:
        c.close()
    print(json.dumps(res))


def cmd_powerdown(args):
    c = QMPClient(args.socket, timeout=args.timeout)
    c.connect()
    try:
        res = c.execute("system_powerdown")
    finally:
        c.close()
    print(json.dumps(res))


def cmd_quit(args):
    c = QMPClient(args.socket, timeout=args.timeout)
    c.connect()
    try:
        res = c.execute("quit")
    finally:
        c.close()
    print(json.dumps(res))


def cmd_wait_event(args):
    c = QMPClient(args.socket, timeout=args.timeout)
    c.connect()
    try:
        ev = c.wait_event(args.event, timeout=args.timeout)
    finally:
        c.close()
    print(json.dumps(ev))


def cmd_scan_file(args):
    """Exact byte-pattern occurrence count in a large binary file (chunked, low RAM)."""
    needle = args.pattern.encode("utf-8")
    if not needle:
        print("Pattern must be non-empty", file=sys.stderr)
        sys.exit(2)
    chunk_size = args.chunk_mb * 1024 * 1024
    overlap = len(needle) - 1
    next_start = 0
    count = 0
    first_offsets = []
    offset = 0
    tail = b""

    with open(args.file, "rb") as f:
        while True:
            chunk = f.read(chunk_size)
            if not chunk:
                break
            buf = tail + chunk
            base_off = offset - len(tail)
            start = max(0, next_start - base_off)
            while True:
                idx = buf.find(needle, start)
                if idx == -1:
                    break
                # Avoid double-counting matches completely inside the previous tail.
                if idx + len(needle) > len(tail) or offset == 0:
                    count += 1
                    if len(first_offsets) < 5:
                        first_offsets.append(base_off + idx)
                start = idx + len(needle)
                next_start = base_off + start
            offset += len(chunk)
            tail = buf[-overlap:] if overlap > 0 else b""

    if args.json:
        print(json.dumps({"file": args.file, "pattern": args.pattern, "count": count, "first_offsets": first_offsets}))
    else:
        print(count)


def main():
    p = argparse.ArgumentParser(description="QMP helper and binary dump scanner")
    p.add_argument("--socket", help="Path to QEMU QMP unix socket")
    p.add_argument("--timeout", type=float, default=30.0, help="Operation timeout in seconds")
    sub = p.add_subparsers(dest="cmd", required=True)

    sp = sub.add_parser("status", help="Query QEMU run state")
    sp.add_argument("--json", action="store_true")
    sp.set_defaults(func=cmd_status)

    sp = sub.add_parser("wait-status", help="Wait until QEMU reaches a run state (or 'exited')")
    sp.add_argument("target", help="Expected status, e.g. running, suspended, shutdown, exited")
    sp.add_argument("--poll-interval", type=float, default=0.25)
    sp.set_defaults(func=cmd_wait_status)

    sp = sub.add_parser("dump-memory", help="Dump guest physical memory to host file")
    sp.add_argument("output", help="Host output file path")
    sp.add_argument("--paging", action="store_true", help="Enable paging (default: false)")
    sp.add_argument("--format", default="elf", help="Dump format (default: elf)")
    sp.set_defaults(func=cmd_dump_memory)

    sp = sub.add_parser("wakeup", help="Send QMP system_wakeup")
    sp.set_defaults(func=cmd_wakeup)

    sp = sub.add_parser("powerdown", help="Send QMP system_powerdown")
    sp.set_defaults(func=cmd_powerdown)

    sp = sub.add_parser("quit", help="Send QMP quit")
    sp.set_defaults(func=cmd_quit)

    sp = sub.add_parser("wait-event", help="Wait for a QMP event")
    sp.add_argument("event", help="Event name (e.g. SUSPEND, WAKEUP, SHUTDOWN)")
    sp.set_defaults(func=cmd_wait_event)

    sp = sub.add_parser("scan-file", help="Count exact ASCII pattern matches in a large file")
    sp.add_argument("file", help="Path to dump or raw disk file")
    sp.add_argument("pattern", help="Exact ASCII string to count")
    sp.add_argument("--chunk-mb", type=int, default=16)
    sp.add_argument("--json", action="store_true")
    sp.set_defaults(func=cmd_scan_file)

    args = p.parse_args()
    if args.cmd != "scan-file" and not args.socket:
        p.error("--socket is required for QMP commands")
    args.func(args)


if __name__ == "__main__":
    main()
