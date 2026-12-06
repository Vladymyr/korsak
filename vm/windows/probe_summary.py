"""Summarize korsak_winprobe logs: event counts, key lines and sleep_bias growth per cycle."""
import re, sys
def fields(line):
    return dict(re.findall(r'(\w+)=(\S+)', line))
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
    if unknown:
        print('  non-OK/NONE polls:', len(unknown)); print('   first:', unknown[0]); print('   last:', unknown[-1])
    print('  EVENT=ERROR present:', counts.get('ERROR', 0) > 0)
