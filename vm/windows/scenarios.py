#!/usr/bin/env python3
"""Run real S3/S4 scenarios against the disposable Korsak Windows VM."""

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
from control import Agent, GUEST, STATE, connect_qmp, scan_image, vm_running


BUILD = STATE / "build"
VM_SCRIPT = Path(__file__).with_name("vm.sh")
SYSTEM32 = r"C:\Windows\System32"


def retry(operation, timeout=90, interval=1):
    deadline = time.monotonic() + timeout
    while True:
        try:
            answer = operation()
            if answer is not None:
                return answer
        except (OSError, EOFError, json.JSONDecodeError, RuntimeError) as exc:
            reason = str(exc)
        else:
            reason = "expected result still pending"
        if time.monotonic() >= deadline:
            raise TimeoutError(f"{operation.__name__}: {reason}")
        time.sleep(interval)


def save(path, data):
    path.write_text(json.dumps(data, indent=2) + "\n")
    return data


def run_guest(path, arguments, evidence, *, allow_failure=False, timeout=60):
    with Agent() as agent:
        result = agent.run(path, arguments, timeout=timeout)
    evidence.write_bytes(base64.b64decode(result.get("out-data", "")) +
                         base64.b64decode(result.get("err-data", "")))
    code = result.get("exitcode", -1)
    print(f"{evidence.name}: exit={code}", flush=True)
    if code != 0 and not allow_failure:
        raise RuntimeError(f"{path} returned {code}; see {evidence}")
    return code


def setup(out):
    retry(agent_ping, timeout=180, interval=3)
    powercfg = SYSTEM32 + r"\powercfg.exe"
    run_guest(SYSTEM32 + r"\cmd.exe", ["/d", "/c", "ver & whoami"], out / "windows.txt")
    run_guest(powercfg, ["/a"], out / "powercfg-initial.txt")
    results = {}
    for name, flags in (("hibernate-on", ["/h", "on"]), ("hibernate-full", ["/h", "/type", "full"])):
        results[name] = run_guest(powercfg, flags, out / f"{name}.txt", allow_failure=True)
    run_guest(powercfg, ["/a"], out / "powercfg.txt")
    settings = []
    if not available("Standby (S3)", out):
        (out / "powercfg-before-standby.txt").write_bytes((out / "powercfg.txt").read_bytes())
        settings.append(("allow-s3", "ALLOWSTANDBY", "1"))
        run_guest(powercfg, ["/devicequery", "wake_from_S3_supported"], out / "s3-devices.txt",
                  allow_failure=True)
    if available("Hybrid Sleep", out):
        settings.append(("disable-hybrid", "HYBRIDSLEEP", "0"))
    for name, alias, value in settings:
        results[name] = run_guest(powercfg, ["/setacvalueindex", "SCHEME_CURRENT", "SUB_SLEEP", alias, value],
                                  out / f"{name}.txt", allow_failure=True)
    if settings:
        run_guest(powercfg, ["/setactive", "SCHEME_CURRENT"], out / "apply-power-plan.txt",
                  allow_failure=True)
        run_guest(powercfg, ["/a"], out / "powercfg.txt")

    files = ("korsak.dll", "korsak_winprobe.exe", "korsak_winprobe_trace.exe",
             "korsak_suspend.exe", "test_unit_windows.exe", "test_unit_windows_shared.exe",
             "test_power_windows.exe")
    with Agent() as agent:
        for name in files:
            location = BUILD / name
            if not location.exists():
                location = BUILD / "tests" / "windows" / name
            agent.put(location, GUEST + "\\" + name)

    for name in files[-3:]:
        results[name] = run_guest(GUEST + "\\" + name, [], out / f"{name}.log",
                                  allow_failure=True, timeout=45)
    save(out / "setup.json", results)
    return all(code == 0 for code in results.values())


def available(state, out):
    states = (out / "powercfg.txt").read_text().split("sleep states are not available", 1)[0]
    return state.casefold() in states.casefold()


class Probe:
    def __init__(self, out, scenario, options=(), *, serial=False, drop=False):
        self.out = out
        self.name = scenario
        self.log = out / f"{scenario}.probe.log"
        # A unique name ensures a rerun cannot accidentally read an earlier process's log.
        self.guest_log = f"{GUEST}\\{scenario}-{time.time_ns()}.log"
        options = [*options, "--run-for-seconds", "900"]
        settings = []
        if serial:
            settings.append("set KORSAK_TRACE_COM1=1")
        if drop:
            settings.append("set KORSAK_TRACE_DROP=1")
        launch = f"{GUEST}\\korsak_winprobe_trace.exe {' '.join(options)}"
        command = " & ".join([*settings, f"{launch} > {self.guest_log} 2>&1"])
        with Agent() as agent:
            self.command_pid = agent.start(SYSTEM32 + r"\cmd.exe", ["/d", "/c", command])
        initial = self.wait_for(b"EVENT=READY")
        self.pid = int(re.search(rb"EVENT=READY pid=(\d+)", initial)[1])

    def read(self):
        # cmd.exe can read its redirected output while the child is running.
        # The Windows agent's guest-file-open requests an incompatible share mode.
        with Agent(timeout=5) as agent:
            result = agent.run(SYSTEM32 + r"\cmd.exe", ["/d", "/c", "type " + self.guest_log], timeout=10)
        if result.get("exitcode") != 0 or result.get("out-truncated"):
            error = base64.b64decode(result.get("err-data", "")).decode(errors="replace").strip()
            raise RuntimeError(f"Could not read the probe log: {error or result}")
        data = base64.b64decode(result.get("out-data", ""))
        self.log.write_bytes(data)
        return data

    def wait_for(self, needle, timeout=90):
        def find_line():
            contents = self.read()
            return contents if needle in contents else None
        return retry(find_line, timeout)

    def stop(self):
        with Agent() as agent:
            agent.run(SYSTEM32 + r"\taskkill.exe", ["/pid", str(self.pid), "/f"])
            agent.call("guest-exec-status", {"pid": self.command_pid})


def qmp_event(qmp, names, timeout=60):
    deadline = time.monotonic() + timeout
    while True:
        for item in qmp.events:
            if item.get("event") in names:
                qmp.events.remove(item)
                return item
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError(f"QMP never sent {names}")
        qmp.events.append(qmp._read_msg(timeout=remaining))


def dump(qmp, path):
    path.unlink(missing_ok=True)
    qmp.execute("dump-guest-memory", {
        "paging": False, "protocol": f"file:{path}", "format": "elf", "detach": True,
    })
    deadline = time.monotonic() + 10 * 60
    while time.monotonic() < deadline:
        progress = qmp.execute("query-dump")
        if progress["status"] == "completed":
            return
        if progress["status"] != "active":
            raise RuntimeError(f"QMP memory dump failed: {progress}")
        time.sleep(2)
    raise TimeoutError(f"QMP memory dump did not finish in ten minutes: {path}")


def metrics(contents):
    ingress = re.findall(rb"EVENT=OS_NOTIFY event=4 tid=(\d+) entry_unix_us=(\d+)"
                         rb" return_unix_us=(\d+) delivered=1 blocks=(\d+) wipe_100ns=(\d+)",
                         contents)
    app = re.findall(rb"(\d+)\.(\d{6}) [^\n]*? tid=(\d+) EVENT=QUIESCE_ENTER", contents)
    return [{
        "tid": int(os_tid),
        "on_quiesce_tid": int(app_tid),
        "quiesce_latency_us": int(sec + usec) - int(entry),
        "wipe_blocks": int(blocks),
        "wipe_us": int(wipe) / 10,
        "dispatch_wall_us": int(returned) - int(entry),
    } for (os_tid, entry, returned, blocks, wipe), (sec, usec, app_tid) in zip(ingress, app)]


def withheld_notifications(contents):
    ready = re.search(rb"EVENT=READY [^\r\n]* last_sanitize=NONE\b", contents)
    if not ready:
        return False
    events = contents[ready.end():]
    omitted = re.search(rb"EVENT=OS_NOTIFY event=4 [^\r\n]* delivered=0\b", events)
    return bool(omitted and b"EVENT=POLL_SANITIZE last_sanitize=UNKNOWN" in events[omitted.end():]
                and b"delivered=1" not in events)


def resume_lines(contents, cycle, *, refuse=False):
    number = str(cycle).encode()
    result = re.search(rb"EVENT=RESUME_ENTER cycle=" + number + rb" result=(\w+)", contents)
    verify = re.search(rb"EVENT=RESUME_VERIFY cycle=" + number + rb" ([^\r\n]+)", contents)
    fields = verify[1].split() if verify else []
    decision = re.search(rb"EVENT=QUIESCE_RETURN cycle=" + number + rb" return=(\w+)", contents)
    expected = (b"all_zero=0", b"secret_intact=1") if refuse else (b"all_zero=1", b"secret_intact=0")
    valid = (b"EVENT=ERROR" not in contents and decision is not None and
             decision[1] == (b"false" if refuse else b"true") and
             b"control_intact=1" in fields and all(field in fields for field in expected))
    return (result[1].decode() if result else None, verify[1].decode() if verify else "", valid)


SLOW_MS = 5000


def slow_quiesce_passed(counts, result, valid, contents):
    # Without this delay, the scenario tests an ordinary suspend. Sleep() can
    # return up to one timer tick early.
    elapsed = re.search(rb"EVENT=QUIESCE_RETURN cycle=1 [^\r\n]*elapsed_awake_ms=(\d+)", contents)
    if not elapsed or int(elapsed[1]) < SLOW_MS - 100:
        return False
    # A late wipe can leave markers in the image, but must finish before resume.
    wiped = counts["secret"] == 0
    return valid and counts["control"] > 0 and (
        (wiped and result == "OK") or (not wiped and result in ("FAILED", "UNKNOWN"))
    )


def s3(out, scenario):
    if not available("Standby (S3)", out):
        return {"result": "N/A", "reason": "S3 unavailable; see powercfg.txt"}
    flags = {"w4": ("--slow-ms", str(SLOW_MS)), "w5": ("--refuse",), "w6": ("--poll-ms", "200")}
    probe = Probe(out, scenario, flags.get(scenario, ()), drop=scenario == "w6")
    cycles = []
    try:
        for cycle in range(1, 6 if scenario == "w3" else 2):
            image = out / f"{scenario}-{cycle}.elf"
            capture = scenario != "w3" or cycle == 5
            qmp = connect_qmp()
            try:
                with Agent() as agent:
                    request = agent.start(GUEST + r"\korsak_suspend.exe", [], capture=True)
                try:
                    asleep = qmp_event(qmp, {"SUSPEND", "SUSPEND_DISK"}, timeout=30)
                except (TimeoutError, OSError):
                    with Agent() as agent:
                        reason = agent.call("guest-exec-status", {"pid": request})
                    if "err-data" in reason:
                        reason["stderr"] = base64.b64decode(reason.pop("err-data")).decode()
                    save(out / f"{scenario}-{cycle}.suspend-error.json", reason)
                    raise
                status = qmp.query_status()
                try:
                    if asleep["event"] != "SUSPEND" or status["status"] != "suspended":
                        raise RuntimeError(f"Expected suspended S3, got {asleep}, {status}")
                    save(out / f"{scenario}-{cycle}.suspend.json",
                         {"qmp_suspend": asleep, "qmp_suspended_status": status})
                    if capture:
                        dump(qmp, image)
                    if scenario == "w6":
                        # D14's sleep-bias threshold is one second.
                        time.sleep(3)
                finally:
                    if status["status"] == "suspended":
                        qmp.execute("system_wakeup")
                wake = qmp_event(qmp, {"WAKEUP"}, timeout=30)
            finally:
                qmp.close()

            if scenario == "w6":
                contents = probe.wait_for(b"EVENT=POLL_SANITIZE last_sanitize=UNKNOWN", timeout=30)
            else:
                contents = probe.wait_for(f"EVENT=RESUME_RETURN cycle={cycle}".encode())
            res, verified, valid = resume_lines(contents, cycle, refuse=scenario == "w5")
            counts = scan_image(image, probe.log) if capture else None
            exists = not capture or counts["control"] > 0
            wiped = not capture or counts["secret"] == 0
            if scenario == "w4":
                passed = slow_quiesce_passed(counts, res, valid, contents)
            elif scenario == "w5":
                passed = exists and not wiped and res == "FAILED" and valid
            elif scenario == "w6":
                passed = (exists and not wiped and withheld_notifications(contents)
                          and b"EVENT=ERROR" not in contents and
                          b"EVENT=QUIESCE_ENTER" not in contents and
                          b"EVENT=RESUME_ENTER" not in contents)
            else:
                passed = exists and wiped and res == "OK" and valid
            cycles.append({"cycle": cycle, "probe_pid": probe.pid, "pass": passed,
                           "counts": counts, "resume": res,
                           "observed_sanitize": "UNKNOWN" if scenario == "w6" else res,
                           "verification": verified, "dump": image.name if capture else None,
                           "qmp_suspend": asleep,
                           "qmp_suspended_status": status, "qmp_wakeup": wake})
            save(out / f"{scenario}.json", {"cycles": cycles, "timings": metrics(contents)})
            print(f"{scenario.upper()} cycle {cycle}: {counts}, result={res}", flush=True)
        return {"result": "PASS" if all(item["pass"] for item in cycles) else "FAIL",
                "cycles": cycles, "timings": metrics(contents)}
    finally:
        probe.stop()


def serial_wipe(qmp, console, timeout=30):
    deadline = time.monotonic() + timeout
    data = b""
    while time.monotonic() < deadline:
        data += console.read()
        if b"KORSAK-WIPED" in data:
            qmp.execute("stop")
            return qmp.query_status()
        time.sleep(0.01)
    raise TimeoutError("COM1 did not report completed wipe")


def extract_hiberfil(out):
    """Read the NTFS file while QEMU is off, using sparse local images."""
    whole = out / "w2-disk.raw"
    partition = out / "w2-ntfs.raw"
    target = out / "w2-hiberfil.sys"
    try:
        subprocess.run(["qemu-img", "convert", "-f", "qcow2", "-O", "raw",
                        str(STATE / "windows.qcow2"), str(whole)], check=True)
        table = json.loads(subprocess.check_output(["sfdisk", "--json", str(whole)]))["partitiontable"]
        windows = table["partitions"][2]
        sector = table["sectorsize"]
        subprocess.run(["dd", f"if={whole}", f"of={partition}", "bs=4M",
                        f"skip={windows['start'] * sector}", f"count={windows['size'] * sector}",
                        "iflag=skip_bytes,count_bytes", "conv=sparse", "status=none"], check=True)
        with target.open("wb") as stream:
            subprocess.run(["ntfscat", "-f", str(partition), "/hiberfil.sys"], stdout=stream, check=True)
    finally:
        whole.unlink(missing_ok=True)
        partition.unlink(missing_ok=True)
    return target


def agent_ping():
    with Agent(timeout=4) as agent:
        agent.call("guest-ping")
    return True


def power_events(out):
    log_query = ("*[System[(Provider[@Name='Microsoft-Windows-Kernel-Power'] "
                 "and (EventID=42 or EventID=107)) or "
                 "Provider[@Name='Microsoft-Windows-Power-Troubleshooter']]]")
    run_guest(SYSTEM32 + r"\wevtutil.exe",
              ["qe", "System", "/rd:true", "/c:30", "/f:xml", "/q:" + log_query],
              out / "power-events.xml", allow_failure=True)


def hibernate_result(result, valid):
    if not valid or result.get("resume") != "OK":
        return "FAIL"
    if "dump" not in result:
        return "INCONCLUSIVE"
    counts = result.get("counts", {})
    if counts.get("secret"):
        return "FAIL"
    if counts.get("secret") == 0 and counts.get("control", 0) > 0:
        return "PASS"
    return "INCONCLUSIVE"


def s4(out):
    if not available("Hibernate", out):
        return {"result": "N/A", "reason": "S4 unavailable; see powercfg.txt"}
    # W2 runs after a cold boot, before the guest agent may be up.
    retry(agent_ping, timeout=180, interval=3)
    probe = Probe(out, "w2", serial=True)
    image = out / "w2-pre-poweroff.elf"
    result = {"probe_pid": probe.pid}
    qmp = connect_qmp()
    try:
        with (STATE / "com1.log").open("rb") as console:
            console.seek(0, os.SEEK_END)
            with Agent() as agent:
                agent.start(SYSTEM32 + r"\shutdown.exe", ["/h"])
            try:
                status = serial_wipe(qmp, console)
                result["qmp_pre_poweroff_status"] = status
                if status["status"] == "paused":
                    try:
                        dump(qmp, image)
                        result["dump"] = image.name
                    finally:
                        qmp.execute("cont")
            except (TimeoutError, OSError, EOFError, RuntimeError) as exc:
                result["pre_poweroff_capture_error"] = str(exc)
        try:
            result["qmp_hibernate"] = qmp_event(qmp, {"SUSPEND_DISK", "SHUTDOWN"}, timeout=90)
        except EOFError:
            result["qmp_hibernate"] = "socket closed"
    finally:
        qmp.close()
    retry(lambda: True if not vm_running() else None, timeout=120)
    if "dump" not in result:
        try:
            image = extract_hiberfil(out)
            result["hiberfil"] = image.name
        except (OSError, subprocess.SubprocessError) as exc:
            result["hiberfil_error"] = str(exc)
    if "dump" in result and image.is_file():
        result["counts"] = scan_image(image, probe.log)
    save(out / "w2.json", result)

    subprocess.run(["bash", str(VM_SCRIPT), "boot"], check=True)
    retry(agent_ping, timeout=180, interval=3)
    contents = probe.wait_for(b"EVENT=RESUME_RETURN cycle=1")
    res, verified, valid = resume_lines(contents, 1)
    result.update(resume=res, verification=verified, timings=metrics(contents))
    result["result"] = hibernate_result(result, valid)
    probe.stop()
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("steps", nargs="+", choices=("setup", "w1", "w2", "w3", "w4", "w5", "w6"))
    args = parser.parse_args()
    os.umask(0o077)
    out = args.out.resolve()
    if not out.is_relative_to(STATE):
        parser.error(f"evidence directory must be under {STATE}")
    out.mkdir(parents=True, exist_ok=True)
    failed = False
    for scenario in args.steps:
        result_path = out / f"{scenario}.json"
        try:
            if scenario == "setup":
                failed |= not setup(out)
                continue
            result_path.unlink(missing_ok=True)
            result = s4(out) if scenario == "w2" else s3(out, scenario)
        except (OSError, EOFError, TimeoutError, RuntimeError, subprocess.SubprocessError) as exc:
            result = json.loads(result_path.read_text()) if result_path.exists() else {}
            result.update(result="FAIL", error=str(exc))
        save(result_path, result)
        print(f"{scenario.upper()}: {result['result']}", flush=True)
        failed |= result["result"] in ("FAIL", "INCONCLUSIVE")
    if any(step != "setup" for step in args.steps):
        try:
            power_events(out)
        except (OSError, EOFError, RuntimeError) as exc:
            print(f"Could not read the Windows power event log: {exc}", file=sys.stderr)
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
