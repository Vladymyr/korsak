#!/usr/bin/env python3
"""Run Windows 11 Client SKU validation scenarios (C1-C6) for Korsak."""

import argparse
import base64
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time

sys.dont_write_bytecode = True
os.environ.setdefault("KORSAK_WINDOWS_DIR", str(Path("~/korsak-vms/windows11").expanduser()))

WIN_DIR = Path(__file__).resolve().parents[1] / "windows"
sys.path.insert(0, str(WIN_DIR))

from control import Agent, GUEST, STATE, connect_qmp, scan_image
import hiberfil_verify
from scenarios import (
    SYSTEM32,
    agent_ping,
    available,
    dump,
    metrics,
    power_events,
    qmp_event,
    resume_lines,
    retry,
    run_guest,
    save,
)

BUILD = STATE / "build"
VM_SCRIPT = Path(__file__).with_name("vm.sh")


def vm_env():
    env = os.environ.copy()
    env["KORSAK_WINDOWS_DIR"] = str(STATE)
    env.setdefault("KORSAK_WINDOWS_VGA", "none")
    return env


def boot_guest():
    subprocess.run(["bash", str(VM_SCRIPT), "boot"], env=vm_env(), check=True)
    retry(agent_ping, timeout=180, interval=3)


def stop_tpm():
    subprocess.run(["bash", str(VM_SCRIPT), "stop-tpm"], env=vm_env(), check=False)


def wait_qemu_exit(timeout=120):
    def _gone():
        pid_file = STATE / "qemu.pid"
        if not pid_file.exists():
            return True
        try:
            pid = int(pid_file.read_text().strip())
            os.kill(pid, 0)
            return None
        except (ValueError, ProcessLookupError, FileNotFoundError):
            return True
        except PermissionError:
            return None

    retry(_gone, timeout=timeout, interval=1)
    stop_tpm()


def read_guest_file_type(guest_path, host_log=None):
    with Agent(timeout=5) as agent:
        result = agent.run(SYSTEM32 + r"\cmd.exe", ["/d", "/c", "type " + guest_path], timeout=10)
    if result.get("exitcode") != 0 or result.get("out-truncated"):
        error = base64.b64decode(result.get("err-data", "")).decode(errors="replace").strip()
        raise RuntimeError(f"Could not read {guest_path}: {error or result}")
    data = base64.b64decode(result.get("out-data", ""))
    if host_log is not None:
        host_log.write_bytes(data)
    return data


def wait_guest_log(guest_path, host_log, needle, timeout=90):
    def _find():
        data = read_guest_file_type(guest_path, host_log)
        return data if needle in data else None

    return retry(_find, timeout=timeout, interval=1)


def kill_guest_pid(pid):
    try:
        with Agent(timeout=10) as agent:
            agent.run(SYSTEM32 + r"\taskkill.exe", ["/pid", str(pid), "/f"], timeout=15)
    except Exception:
        pass


class Session0Probe:
    def __init__(self, out, name, options=()):
        self.out = out
        self.name = name
        self.log = out / f"{name}.probe.log"
        self.guest_log = f"{GUEST}\\{name}-{time.time_ns()}.log"
        opts = [*options, "--run-for-seconds", "1200"]
        launch = f"{GUEST}\\korsak_winprobe_trace.exe {' '.join(opts)} > {self.guest_log} 2>&1"
        with Agent() as agent:
            self.command_pid = agent.start(SYSTEM32 + r"\cmd.exe", ["/d", "/c", launch])
        initial = wait_guest_log(self.guest_log, self.log, b"EVENT=READY", timeout=90)
        self.pid = int(re.search(rb"EVENT=READY pid=(\d+)", initial)[1])

    def wait_for(self, needle, timeout=90):
        return wait_guest_log(self.guest_log, self.log, needle, timeout=timeout)

    def read(self):
        return read_guest_file_type(self.guest_log, self.log)

    def stop(self):
        kill_guest_pid(self.pid)


class Session1Probe:
    """Launch korsak_winprobe_trace.exe inside the logged-on interactive user's Session 1."""

    def __init__(self, out, name, user="korsak", options=()):
        self.out = out
        self.name = name
        self.task_name = f"KorsakWin11_{name}"
        self.log = out / f"{name}.probe.log"
        stamp = time.time_ns()
        self.guest_log = f"{GUEST}\\{name}-{stamp}.log"
        self.launcher = f"{GUEST}\\{name}-{stamp}.cmd"
        opts = [*options, "--run-for-seconds", "1200"]
        launcher_text = (
            "@echo off\r\n"
            f"\"{GUEST}\\korsak_winprobe_trace.exe\" {' '.join(opts)} > \"{self.guest_log}\" 2>&1\r\n"
        )
        local_launcher = out / f"{name}.launcher.cmd"
        local_launcher.write_text(launcher_text, encoding="ascii")
        with Agent() as agent:
            agent.put(local_launcher, self.launcher)

        ps_script = (
            "$ErrorActionPreference = 'Stop'; "
            f"$action = New-ScheduledTaskAction -Execute '{SYSTEM32}\\cmd.exe' -Argument '/d /c \"{self.launcher}\"'; "
            f"$principal = New-ScheduledTaskPrincipal -UserId '{user}' -LogonType Interactive -RunLevel Limited; "
            "$settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries "
            "-ExecutionTimeLimit (New-TimeSpan -Hours 1); "
            f"Register-ScheduledTask -TaskName '{self.task_name}' -Action $action -Principal $principal "
            "-Settings $settings -Force | Out-Null; "
            f"Start-ScheduledTask -TaskName '{self.task_name}'"
        )
        run_guest(
            SYSTEM32 + r"\WindowsPowerShell\v1.0\powershell.exe",
            ["-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", ps_script],
            out / f"{name}.schtask.log",
            timeout=30,
        )
        initial = wait_guest_log(self.guest_log, self.log, b"EVENT=READY", timeout=90)
        self.pid = int(re.search(rb"EVENT=READY pid=(\d+)", initial)[1])

    def wait_for(self, needle, timeout=90):
        return wait_guest_log(self.guest_log, self.log, needle, timeout=timeout)

    def read(self):
        return read_guest_file_type(self.guest_log, self.log)

    def stop(self):
        kill_guest_pid(self.pid)
        try:
            with Agent(timeout=10) as agent:
                agent.run(
                    SYSTEM32 + r"\schtasks.exe",
                    ["/Delete", "/TN", self.task_name, "/F"],
                    timeout=15,
                )
        except Exception:
            pass


def process_session_info(pid, out_file):
    ps_cmd = (
        f"$p = Get-Process -Id {pid}; "
        f"$w = Get-CimInstance Win32_Process -Filter 'ProcessId={pid}'; "
        "$owner = Invoke-CimMethod -InputObject $w -MethodName GetOwner; "
        "[PSCustomObject]@{"
        "pid=$p.Id; name=$p.ProcessName; session_id=$p.SessionId; "
        "domain=$owner.Domain; user=$owner.User"
        "} | ConvertTo-Json -Compress"
    )
    run_guest(
        SYSTEM32 + r"\WindowsPowerShell\v1.0\powershell.exe",
        ["-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", ps_cmd],
        out_file,
        timeout=20,
    )
    return json.loads(out_file.read_text(errors="replace").strip())


def setup(out):
    retry(agent_ping, timeout=180, interval=3)
    powercfg = SYSTEM32 + r"\powercfg.exe"
    ps = SYSTEM32 + r"\WindowsPowerShell\v1.0\powershell.exe"
    run_guest(SYSTEM32 + r"\cmd.exe", ["/d", "/c", "ver & whoami"], out / "windows.txt")
    run_guest(
        ps,
        [
            "-NoProfile",
            "-Command",
            "$os = Get-CimInstance Win32_OperatingSystem; "
            "$tpm = Get-Tpm; "
            "$sb = Confirm-SecureBootUEFI; "
            "[PSCustomObject]@{"
            "caption=$os.Caption; version=$os.Version; build=$os.BuildNumber; "
            "sku=$os.OperatingSystemSKU; secure_boot=$sb; "
            "tpm_present=$tpm.TpmPresent; tpm_ready=$tpm.TpmReady; "
            "tpm_enabled=$tpm.TpmEnabled; tpm_activated=$tpm.TpmActivated"
            "} | ConvertTo-Json",
        ],
        out / "os-security.json",
        allow_failure=True,
    )
    run_guest(SYSTEM32 + r"\query.exe", ["session"], out / "sessions.txt", allow_failure=True)
    run_guest(powercfg, ["/a"], out / "powercfg-initial.txt")
    results = {}
    for name, flags in (("hibernate-on", ["/h", "on"]), ("hibernate-full", ["/h", "/type", "full"])):
        results[name] = run_guest(powercfg, flags, out / f"{name}.txt", allow_failure=True)
    run_guest(powercfg, ["/a"], out / "powercfg.txt")

    settings = []
    if not available("Standby (S3)", out):
        (out / "powercfg-before-standby.txt").write_bytes((out / "powercfg.txt").read_bytes())
        settings.append(("allow-s3", "ALLOWSTANDBY", "1"))
        run_guest(
            powercfg,
            ["/devicequery", "wake_from_S3_supported"],
            out / "s3-devices.txt",
            allow_failure=True,
        )
    if available("Hybrid Sleep", out):
        settings.append(("disable-hybrid", "HYBRIDSLEEP", "0"))
    for name, alias, value in settings:
        results[name] = run_guest(
            powercfg,
            ["/setacvalueindex", "SCHEME_CURRENT", "SUB_SLEEP", alias, value],
            out / f"{name}.txt",
            allow_failure=True,
        )
    if settings:
        run_guest(
            powercfg,
            ["/setactive", "SCHEME_CURRENT"],
            out / "apply-power-plan.txt",
            allow_failure=True,
        )
        run_guest(powercfg, ["/a"], out / "powercfg.txt")

    files = (
        "korsak.dll",
        "korsak_winprobe.exe",
        "korsak_winprobe_trace.exe",
        "korsak_suspend.exe",
        "test_unit_windows.exe",
        "test_unit_windows_shared.exe",
        "test_power_windows.exe",
    )
    with Agent() as agent:
        for name in files:
            location = BUILD / name
            if not location.exists():
                location = BUILD / "tests" / "windows" / name
            agent.put(location, GUEST + "\\" + name)

    for name in files[-3:]:
        results[name] = run_guest(
            GUEST + "\\" + name, [], out / f"{name}.log", allow_failure=True, timeout=45
        )
    commit_file = BUILD / "COMMIT"
    results["build_commit"] = commit_file.read_text().strip() if commit_file.exists() else "unknown"
    results["s3_available"] = available("Standby (S3)", out)
    results["s4_available"] = available("Hibernate", out)
    save(out / "setup.json", results)
    return all(
        code == 0 for key, code in results.items() if type(code) is int
    )


def do_s3_transition(out, tag, *, dump_ram=True):
    image = out / f"{tag}.elf"
    qmp = connect_qmp()
    t0 = time.monotonic()
    try:
        with Agent() as agent:
            request = agent.start(GUEST + r"\korsak_suspend.exe", [], capture=True)
        try:
            asleep = qmp_event(qmp, {"SUSPEND", "SUSPEND_DISK"}, timeout=45)
        except (TimeoutError, OSError):
            with Agent() as agent:
                reason = agent.call("guest-exec-status", {"pid": request})
            if "err-data" in reason:
                reason["stderr"] = base64.b64decode(reason.pop("err-data")).decode(errors="replace")
            save(out / f"{tag}.suspend-error.json", reason)
            raise
        suspend_wall_s = round(time.monotonic() - t0, 3)
        status = qmp.query_status()
        try:
            if asleep["event"] != "SUSPEND" or status["status"] != "suspended":
                raise RuntimeError(f"Expected suspended S3, got {asleep}, {status}")
            if dump_ram:
                dump(qmp, image)
        finally:
            if status["status"] == "suspended":
                qmp.execute("system_wakeup")
        wake = qmp_event(qmp, {"WAKEUP"}, timeout=30)
    finally:
        qmp.close()
    return {
        "image": image if dump_ram else None,
        "suspend_wall_s": suspend_wall_s,
        "qmp_suspend": asleep,
        "qmp_suspended_status": status,
        "qmp_wakeup": wake,
    }


def c1_s3(out):
    if not available("Standby (S3)", out):
        return {"result": "N/A", "reason": "S3 unavailable on Windows 11 guest; see powercfg.txt"}
    probe = Session0Probe(out, "c1")
    try:
        tr = do_s3_transition(out, "c1-1", dump_ram=True)
        contents = probe.wait_for(b"EVENT=RESUME_RETURN cycle=1")
        res, verified = resume_lines(contents, 1)
        counts = scan_image(tr["image"], probe.log)
        passed = counts["secret"] == 0 and counts["control"] > 0 and res == "OK" and "all_zero=1" in verified
        return {
            "result": "PASS" if passed else "FAIL",
            "probe_pid": probe.pid,
            "counts": counts,
            "resume": res,
            "verification": verified,
            "dump": tr["image"].name,
            "suspend_wall_s": tr["suspend_wall_s"],
            "qmp_suspend": tr["qmp_suspend"],
            "qmp_wakeup": tr["qmp_wakeup"],
            "timings": metrics(contents),
        }
    finally:
        probe.stop()


def do_s4_hiberfil(out, name, *, options=(), refuse=False, keep_raw=True):
    if not available("Hibernate", out):
        return {"result": "N/A", "reason": "S4 Hibernate unavailable; see powercfg.txt"}
    probe = Session0Probe(out, name, options=options)
    initial_log = out / f"{name}.probe.initial.log"
    initial_log.write_bytes(probe.log.read_bytes())

    qmp = connect_qmp()
    t0 = time.monotonic()
    try:
        with Agent() as agent:
            agent.start(SYSTEM32 + r"\shutdown.exe", ["/h"])
        try:
            qmp_ev = qmp_event(qmp, {"SUSPEND_DISK", "SHUTDOWN"}, timeout=120)
        except EOFError:
            qmp_ev = "socket closed"
    finally:
        qmp.close()
    hibernate_wall_s = round(time.monotonic() - t0, 3)

    wait_qemu_exit(timeout=120)
    time.sleep(2)

    hib_path = out / f"{name}-hiberfil.sys"
    extracted = hiberfil_verify.extract_from_qcow2(STATE / "windows.qcow2", hib_path)
    out_raw = out / f"{name}-hiberfil.raw" if keep_raw else None
    decoded = hiberfil_verify.decode_hiberfil(hib_path, initial_log, out_raw=out_raw)

    boot_guest()
    contents = probe.wait_for(b"EVENT=RESUME_RETURN cycle=1", timeout=120)
    res, verified = resume_lines(contents, 1)
    probe.stop()

    counts = decoded.get("decompressed_physical_counts") or decoded["per_page_counts"]
    if refuse:
        passed = (
            counts["secret"] > 0
            and counts["control"] > 0
            and res == "FAILED"
            and "secret_intact=1" in verified
            and "control_intact=1" in verified
        )
    else:
        passed = (
            counts["secret"] == 0
            and counts["control"] > 0
            and res == "OK"
            and "all_zero=1" in verified
            and "control_intact=1" in verified
        )
    return {
        "result": "PASS" if passed else "FAIL",
        "probe_pid": probe.pid,
        "hibernate_wall_s": hibernate_wall_s,
        "qmp_hibernate": qmp_ev,
        "extracted": extracted,
        "decoded": decoded,
        "resume": res,
        "verification": verified,
        "timings": metrics(contents),
    }


def c2_s4(out):
    return do_s4_hiberfil(out, "c2", refuse=False, keep_raw=True)


def c3_s4_refuse(out):
    return do_s4_hiberfil(out, "c3", options=("--refuse",), refuse=True, keep_raw=True)


def parse_os_events(contents):
    return [
        {
            "event": int(ev),
            "tid": int(tid),
            "entry_unix_us": int(entry),
            "return_unix_us": int(ret),
            "delivered": int(deliv),
            "blocks": int(blks),
            "wipe_us": int(wipe) / 10.0,
        }
        for ev, tid, entry, ret, deliv, blks, wipe in re.findall(
            rb"EVENT=OS_NOTIFY event=(\d+) tid=(\d+) entry_unix_us=(\d+) "
            rb"return_unix_us=(\d+) delivered=(\d+) blocks=(\d+) wipe_100ns=(\d+)",
            contents,
        )
    ]


def c4_sessions(out):
    """Run probes simultaneously in Session 0 (SYSTEM via qemu-ga) and Session 1 (interactive user)."""
    run_guest(SYSTEM32 + r"\query.exe", ["session"], out / "c4-sessions.txt", allow_failure=True)
    use_s3 = available("Standby (S3)", out)
    if not use_s3 and not available("Hibernate", out):
        return {"result": "N/A", "reason": "Neither S3 nor S4 available"}

    s0 = Session0Probe(out, "c4-s0")
    s1 = None
    try:
        s1 = Session1Probe(out, "c4-s1", user="korsak")
        s0_info = process_session_info(s0.pid, out / "c4-s0-proc.json")
        s1_info = process_session_info(s1.pid, out / "c4-s1-proc.json")

        if use_s3:
            tr = do_s3_transition(out, "c4-s3", dump_ram=True)
            s0_log = s0.wait_for(b"EVENT=RESUME_RETURN cycle=1", timeout=90)
            s1_log = s1.wait_for(b"EVENT=RESUME_RETURN cycle=1", timeout=90)
            s0_counts = scan_image(tr["image"], s0.log)
            s1_counts = scan_image(tr["image"], s1.log)
            evidence_image = tr["image"].name
            transition = {
                "type": "S3",
                "dump": tr["image"].name,
                "suspend_wall_s": tr["suspend_wall_s"],
                "qmp_suspend": tr["qmp_suspend"],
                "qmp_wakeup": tr["qmp_wakeup"],
            }
        else:
            s0_init = out / "c4-s0.probe.initial.log"
            s1_init = out / "c4-s1.probe.initial.log"
            s0_init.write_bytes(s0.log.read_bytes())
            s1_init.write_bytes(s1.log.read_bytes())
            qmp = connect_qmp()
            try:
                with Agent() as agent:
                    agent.start(SYSTEM32 + r"\shutdown.exe", ["/h"])
                try:
                    qmp_ev = qmp_event(qmp, {"SUSPEND_DISK", "SHUTDOWN"}, timeout=120)
                except EOFError:
                    qmp_ev = "socket closed"
            finally:
                qmp.close()
            wait_qemu_exit(timeout=120)
            time.sleep(2)
            hib_path = out / "c4-hiberfil.sys"
            raw_path = out / "c4-hiberfil.raw"
            hiberfil_verify.extract_from_qcow2(STATE / "windows.qcow2", hib_path)
            hiberfil_verify.decode_hiberfil(hib_path, s1_init, out_raw=raw_path)
            s0_counts = scan_image(raw_path, s0_init)
            s1_counts = scan_image(raw_path, s1_init)
            boot_guest()
            s0_log = s0.wait_for(b"EVENT=RESUME_RETURN cycle=1", timeout=120)
            s1_log = s1.wait_for(b"EVENT=RESUME_RETURN cycle=1", timeout=120)
            evidence_image = raw_path.name
            transition = {"type": "S4", "hiberfil_raw": raw_path.name, "qmp_hibernate": qmp_ev}

        s0_res, s0_ver = resume_lines(s0_log, 1)
        s1_res, s1_ver = resume_lines(s1_log, 1)
        s0_events = parse_os_events(s0_log)
        s1_events = parse_os_events(s1_log)
        s0_got_suspend = any(e["event"] == 4 for e in s0_events)
        s1_got_suspend = any(e["event"] == 4 for e in s1_events)

        s0_ok = (
            s0_info.get("session_id") == 0
            and s0_got_suspend
            and s0_counts["secret"] == 0
            and s0_counts["control"] > 0
            and s0_res == "OK"
            and "all_zero=1" in s0_ver
        )
        s1_ok = (
            s1_info.get("session_id") >= 1
            and s1_got_suspend
            and s1_counts["secret"] == 0
            and s1_counts["control"] > 0
            and s1_res == "OK"
            and "all_zero=1" in s1_ver
        )
        return {
            "result": "PASS" if (s0_ok and s1_ok) else "FAIL",
            "transition": transition,
            "evidence_image": evidence_image,
            "session0": {
                "proc": s0_info,
                "pbt_apmsuspend_received": s0_got_suspend,
                "os_events": s0_events,
                "counts": s0_counts,
                "resume": s0_res,
                "verification": s0_ver,
                "timings": metrics(s0_log),
                "pass": s0_ok,
            },
            "session1": {
                "proc": s1_info,
                "pbt_apmsuspend_received": s1_got_suspend,
                "os_events": s1_events,
                "counts": s1_counts,
                "resume": s1_res,
                "verification": s1_ver,
                "timings": metrics(s1_log),
                "pass": s1_ok,
            },
        }
    finally:
        if s1 is not None:
            s1.stop()
        s0.stop()


def c5_slow_quiesce(out):
    """5-second slow on_quiesce callback: check whether Win11 waits or proceeds at ~2s, and truthfulness."""
    use_s3 = available("Standby (S3)", out)
    if use_s3:
        probe = Session0Probe(out, "c5", options=("--slow-ms", "5000"))
        try:
            tr = do_s3_transition(out, "c5-1", dump_ram=True)
            contents = probe.wait_for(b"EVENT=RESUME_RETURN cycle=1", timeout=90)
            res, verified = resume_lines(contents, 1)
            counts = scan_image(tr["image"], probe.log)
            wiped = counts["secret"] == 0
            exists = counts["control"] > 0
            truthful = exists and (
                (wiped and res == "OK" and "all_zero=1" in verified)
                or (not wiped and res in ("FAILED", "UNKNOWN"))
            )
            return {
                "result": "PASS" if truthful else "FAIL",
                "transition_type": "S3",
                "probe_pid": probe.pid,
                "waited_for_callback": wiped,
                "truthful": truthful,
                "counts": counts,
                "resume": res,
                "verification": verified,
                "dump": tr["image"].name,
                "suspend_wall_s": tr["suspend_wall_s"],
                "qmp_suspend": tr["qmp_suspend"],
                "qmp_wakeup": tr["qmp_wakeup"],
                "os_events": parse_os_events(contents),
                "timings": metrics(contents),
            }
        finally:
            probe.stop()
    else:
        res_data = do_s4_hiberfil(out, "c5", options=("--slow-ms", "5000"), refuse=False, keep_raw=True)
        if res_data.get("result") == "N/A":
            return res_data
        counts = res_data["decoded"].get("decompressed_physical_counts") or res_data["decoded"]["per_page_counts"]
        wiped = counts["secret"] == 0
        exists = counts["control"] > 0
        res = res_data["resume"]
        verified = res_data["verification"]
        truthful = exists and (
            (wiped and res == "OK" and "all_zero=1" in verified)
            or (not wiped and res in ("FAILED", "UNKNOWN"))
        )
        res_data.update(
            result="PASS" if truthful else "FAIL",
            transition_type="S4",
            waited_for_callback=wiped,
            truthful=truthful,
        )
        return res_data


def c6_five_cycles(out):
    """Five consecutive S3 cycles (or S4 if S3 unavailable) with memory scan on cycle 5."""
    if available("Standby (S3)", out):
        probe = Session0Probe(out, "c6")
        cycles = []
        try:
            for cycle in range(1, 6):
                capture = cycle == 5
                tr = do_s3_transition(out, f"c6-{cycle}", dump_ram=capture)
                contents = probe.wait_for(f"EVENT=RESUME_RETURN cycle={cycle}".encode(), timeout=90)
                res, verified = resume_lines(contents, cycle)
                counts = scan_image(tr["image"], probe.log) if capture else None
                exists = not capture or counts["control"] > 0
                wiped = not capture or counts["secret"] == 0
                passed = exists and wiped and res == "OK" and "all_zero=1" in verified
                cycles.append({
                    "cycle": cycle,
                    "probe_pid": probe.pid,
                    "pass": passed,
                    "counts": counts,
                    "resume": res,
                    "verification": verified,
                    "dump": tr["image"].name if capture else None,
                    "suspend_wall_s": tr["suspend_wall_s"],
                    "qmp_suspend": tr["qmp_suspend"],
                    "qmp_wakeup": tr["qmp_wakeup"],
                })
                save(out / "c6.json", {"transition_type": "S3", "cycles": cycles, "timings": metrics(contents)})
                print(f"C6 cycle {cycle}: {counts}, result={res}", flush=True)
            return {
                "result": "PASS" if all(c["pass"] for c in cycles) else "FAIL",
                "transition_type": "S3",
                "cycles": cycles,
                "timings": metrics(contents),
            }
        finally:
            probe.stop()

    if not available("Hibernate", out):
        return {"result": "N/A", "reason": "Neither S3 nor S4 available"}

    probe = Session0Probe(out, "c6")
    initial_log = out / "c6.probe.initial.log"
    initial_log.write_bytes(probe.log.read_bytes())
    cycles = []
    try:
        for cycle in range(1, 6):
            qmp = connect_qmp()
            try:
                with Agent() as agent:
                    agent.start(SYSTEM32 + r"\shutdown.exe", ["/h"])
                try:
                    qmp_ev = qmp_event(qmp, {"SUSPEND_DISK", "SHUTDOWN"}, timeout=120)
                except EOFError:
                    qmp_ev = "socket closed"
            finally:
                qmp.close()
            wait_qemu_exit(timeout=120)
            decoded = None
            counts = None
            if cycle == 5:
                time.sleep(2)
                hib_path = out / "c6-5-hiberfil.sys"
                raw_path = out / "c6-5-hiberfil.raw"
                hiberfil_verify.extract_from_qcow2(STATE / "windows.qcow2", hib_path)
                decoded = hiberfil_verify.decode_hiberfil(hib_path, initial_log, out_raw=raw_path)
                counts = decoded.get("decompressed_physical_counts") or decoded["per_page_counts"]
            boot_guest()
            contents = probe.wait_for(f"EVENT=RESUME_RETURN cycle={cycle}".encode(), timeout=120)
            res, verified = resume_lines(contents, cycle)
            passed = res == "OK" and "all_zero=1" in verified and (
                counts is None or (counts["secret"] == 0 and counts["control"] > 0)
            )
            cycles.append({
                "cycle": cycle,
                "probe_pid": probe.pid,
                "pass": passed,
                "counts": counts,
                "decoded": decoded,
                "resume": res,
                "verification": verified,
                "qmp_hibernate": qmp_ev,
            })
            save(out / "c6.json", {"transition_type": "S4", "cycles": cycles, "timings": metrics(contents)})
            print(f"C6 (S4) cycle {cycle}: {counts}, result={res}", flush=True)
        return {
            "result": "PASS" if all(c["pass"] for c in cycles) else "FAIL",
            "transition_type": "S4",
            "cycles": cycles,
            "timings": metrics(contents),
        }
    finally:
        probe.stop()


RUNNERS = {
    "c1": c1_s3,
    "c2": c2_s4,
    "c3": c3_s4_refuse,
    "c4": c4_sessions,
    "c5": c5_slow_quiesce,
    "c6": c6_five_cycles,
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("steps", nargs="+", choices=("setup", "c1", "c2", "c3", "c4", "c5", "c6"))
    args = parser.parse_args()
    os.umask(0o077)
    out = args.out.resolve()
    if not out.is_relative_to(STATE):
        parser.error(f"evidence directory must be under {STATE}")
    out.mkdir(parents=True, exist_ok=True)
    failed = False
    for step in args.steps:
        result_path = out / f"{step}.json"
        try:
            if step == "setup":
                failed |= not setup(out)
                continue
            result_path.unlink(missing_ok=True)
            result = RUNNERS[step](out)
        except (OSError, EOFError, TimeoutError, RuntimeError, subprocess.SubprocessError, ValueError) as exc:
            result = json.loads(result_path.read_text()) if result_path.exists() else {}
            result.update(result="FAIL", error=str(exc))
        save(result_path, result)
        print(f"{step.upper()}: {result['result']}", flush=True)
        failed |= result["result"] in ("FAIL", "INCONCLUSIVE")
    if any(step != "setup" for step in args.steps):
        try:
            power_events(out)
        except (OSError, EOFError, RuntimeError) as exc:
            print(f"Could not read the Windows power event log: {exc}", file=sys.stderr)
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
