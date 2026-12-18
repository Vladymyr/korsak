#!/usr/bin/env python3
"""Correlate Korsak probe CLOCK_REALTIME logs with systemd-logind debug journal."""

import json
import re
import sys
from statistics import median


def parse_probe(path: str):
    events = []
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            m = re.match(r"^(\d+\.\d+)\s+EVENT=(\S+)(.*)$", line.strip())
            if not m:
                continue
            ts = float(m.group(1))
            ev = m.group(2)
            kv = dict(re.findall(r"(\w+)=([^\s]+)", m.group(3)))
            events.append((ts, ev, kv))
    return events


def parse_journal_json(path: str):
    entries = []
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                obj = json.loads(line)
            except json.JSONDecodeError:
                continue
            # Prefer _SOURCE_REALTIME_TIMESTAMP (client emission time) over
            # __REALTIME_TIMESTAMP (journald receipt time).
            ts_us = obj.get("_SOURCE_REALTIME_TIMESTAMP") or obj.get("__REALTIME_TIMESTAMP")
            msg = obj.get("MESSAGE", "")
            unit = obj.get("_SYSTEMD_UNIT", "")
            if ts_us is not None:
                entries.append((int(ts_us) / 1e6, unit, str(msg)))
    return entries


def delta_ms(a, b):
    if a is None or b is None:
        return None
    return round((b - a) * 1000.0, 3)


def main():
    if len(sys.argv) < 3:
        print("Usage: parse_timings.py <probe.log> <logind.json>", file=sys.stderr)
        sys.exit(2)

    probe_events = parse_probe(sys.argv[1])
    journal = parse_journal_json(sys.argv[2])

    print(json.dumps(summarize(probe_events, journal), indent=2))


def summarize(probe_events, journal):
    starts = [i for i, (_, _, msg) in enumerate(journal)
              if "The system will " in msg and " now!" in msg]
    if len(starts) < 2:
        return cycle_times(probe_events, journal)
    cycles = []
    for start, end in zip(starts, starts[1:] + [len(journal)]):
        lower = journal[start][0]
        upper = journal[end][0] if end < len(journal) else float("inf")
        events = [event for event in probe_events if lower <= event[0] < upper]
        cycles.append(cycle_times(events, journal[start:end]))
    summary = {}
    for key in cycles[0]:
        if key.endswith("_ms"):
            values = [cycle[key] for cycle in cycles if cycle[key] is not None]
            if values:
                summary[key] = {"min": min(values), "median": median(values),
                                "max": max(values), "count": len(values)}
    return {"cycles": cycles, "summary": summary}


def cycle_times(probe_events, journal):
    q_enter = [e for e in probe_events if e[1] == "QUIESCE_ENTER"]
    q_return = [e for e in probe_events if e[1] == "QUIESCE_RETURN"]
    r_enter = [e for e in probe_events if e[1] == "RESUME_ENTER"]

    t_will_sleep = None
    t_prepare_sent = None
    t_inhib_release = None
    t_sleep_start = None
    t_sleep_end = None
    t_prepare_false = None

    for ts, unit, msg in journal:
        if t_will_sleep is None and "The system will " in msg and " now!" in msg:
            t_will_sleep = ts
        if t_will_sleep is not None and t_prepare_sent is None and "Sent message type=signal" in msg and "member=PrepareForSleep" in msg:
            t_prepare_sent = ts
        if t_will_sleep is not None and t_inhib_release is None and "Inhibitor korsak" in msg and "stopped." in msg:
            t_inhib_release = ts
        if t_will_sleep is not None and t_sleep_start is None and "Performing sleep operation" in msg:
            t_sleep_start = ts
        if t_sleep_start is not None and t_sleep_end is None and "System returned from sleep operation" in msg:
            t_sleep_end = ts
        if t_sleep_start is not None and t_prepare_false is None and "Sent message type=signal" in msg and "member=PrepareForSleep" in msg:
            t_prepare_false = ts

    # Baseline for PrepareForSleep->on_quiesce: logind emits "The system will ... now!"
    # immediately before sd_bus_emit_signal(PrepareForSleep), whereas the debug line
    # "Sent message type=signal" is logged *after* sendmsg() returns (so on SMP guests
    # the receiver can occasionally timestamp on_quiesce before logind logs Sent).
    t_qe = q_enter[0][0] if q_enter else None
    t_qr = q_return[0][0] if q_return else None
    t_re = r_enter[0][0] if r_enter else None

    out = {
        "t_will_sleep": t_will_sleep,
        "t_prepare_sent_debug": t_prepare_sent,
        "t_quiesce_enter": t_qe,
        "t_quiesce_return": t_qr,
        "t_inhib_release": t_inhib_release,
        "t_sleep_start": t_sleep_start,
        "t_sleep_end": t_sleep_end,
        "t_prepare_false": t_prepare_false,
        "t_resume_enter": t_re,
        "will_sleep_to_quiesce_ms": delta_ms(t_will_sleep, t_qe),
        "prepare_sent_to_quiesce_ms": delta_ms(t_prepare_sent, t_qe),
        "quiesce_duration_ms": delta_ms(t_qe, t_qr),
        "wipe_to_inhib_release_ms": delta_ms(t_qr, t_inhib_release),
        "total_will_sleep_to_inhib_release_ms": delta_ms(t_will_sleep, t_inhib_release),
        "total_will_sleep_to_sleep_start_ms": delta_ms(t_will_sleep, t_sleep_start),
        "prepare_false_to_resume_ms": delta_ms(t_prepare_false, t_re),
    }
    return out


if __name__ == "__main__":
    main()
