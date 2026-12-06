"""Summarize korsak_winprobe events, sleep_bias growth and wake timestamps."""
import re, sys
def fields(line):
    return dict(re.findall(r'(\w+)=(\S+)', line))


def report_wake_times(events):
    names = {'4': 'PBT_APMSUSPEND', '7': 'PBT_APMRESUMESUSPEND',
             '18': 'PBT_APMRESUMEAUTOMATIC'}
    base = next((f for _, f in events if f['EVENT'] == 'WAKE_BASE'), {})
    previous_wake = base.get('last_wake_100ns')
    suspend_wake = None
    notifications = (f for _, f in events if f['EVENT'] == 'OS_NOTIFY')
    for f in sorted(notifications, key=lambda f: int(f.get('seq', '0'))):
        event = f['event']
        wake = f.get('last_wake_100ns')
        sleep = f.get('last_sleep_100ns', f.get('last_sleep_status', '?'))
        delta = (int(wake) - int(previous_wake)
                 if wake is not None and previous_wake is not None else '?')
        changed = '?'
        if wake is not None and suspend_wake is not None:
            changed = 'yes' if wake != suspend_wake else 'no'
        print(f"   {names.get(event, event)} last_wake={wake or f.get('last_wake_status', '?')}"
              f' last_sleep={sleep} delta_100ns={delta} changed_since_suspend={changed}')
        previous_wake = wake
        if event == '4':
            suspend_wake = wake


for path in sys.argv[1:]:
    lines = open(path, encoding='utf-8', errors='replace').read().splitlines()
    ev = [(l, fields(l)) for l in lines if 'EVENT=' in l]
    counts = {}
    for _, f in ev: counts[f['EVENT']] = counts.get(f['EVENT'], 0) + 1
    print(f'== {path}')
    print('  counts:', {k: v for k, v in counts.items() if k != 'POLL_SANITIZE'}, 'polls=', counts.get('POLL_SANITIZE', 0))
    unknown = [l for l, f in ev if f['EVENT'] == 'POLL_SANITIZE' and f.get('last_sanitize') != 'OK' and f.get('last_sanitize') != 'NONE']
    last_ret = None
    for l, f in ev:
        e = f['EVENT']
        if e in ('READY', 'QUIESCE_ENTER', 'QUIESCE_RETURN', 'RESUME_ENTER', 'RESUME_VERIFY', 'ERROR', 'SHUTDOWN', 'ALLOC_FAILED', 'INIT_FAILED', 'WORKING_SET', 'WORKING_SET_FAILED'):
            print('  ', l)
        if e == 'QUIESCE_RETURN': last_ret = f
        if e == 'RESUME_ENTER' and last_ret:
            g = int(f['sleep_bias_ms']) - int(last_ret['sleep_bias_ms'])
            print(f'   -> sleep_bias growth QUIESCE_RETURN->RESUME_ENTER: {g} ms')
    report_wake_times(ev)
    if unknown:
        print('  non-OK/NONE polls:', len(unknown)); print('   first:', unknown[0]); print('   last:', unknown[-1])
    print('  EVENT=ERROR present:', counts.get('ERROR', 0) > 0)
