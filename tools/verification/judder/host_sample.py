#!/usr/bin/env python3
# Samples who got CPU on this Linux host, to find what stalls a session now and
# then. Every PERIOD (50 ms), CLOCK_MONOTONIC us:
#   "S t busy_ms_of_all_cpus  pid:comm:cpu_ms:state ..."  (processes that ran >= 10 ms, or in D state)
#   "N t pid comm cmdline"                                (a process not seen before)
# usage: host_sample.py SECONDS OUT
import os
import sys
import time

PERIOD = 0.05
tick = 1000 / os.sysconf('SC_CLK_TCK')
end = time.monotonic() + float(sys.argv[1])
out = open(sys.argv[2], 'w')
last, seen, total_last, first = {}, set(), None, True


def now():
    return time.monotonic_ns() // 1000


while time.monotonic() < end:
    t0 = time.monotonic()
    t = now()
    cpu = open('/proc/stat').readline().split()[1:9]
    busy = (sum(map(int, cpu)) - int(cpu[3]) - int(cpu[4])) * tick
    ran = []
    for d in os.listdir('/proc'):
        if not d.isdigit():
            continue
        try:
            s = open('/proc/%s/stat' % d).read()
        except OSError:
            continue
        comm = s[s.index('(') + 1:s.rindex(')')].replace(' ', '_')
        f = s[s.rindex(')') + 2:].split()
        used = (int(f[11]) + int(f[12])) * tick
        if d not in seen:
            seen.add(d)
            if not first:
                try:
                    cmd = open('/proc/%s/cmdline' % d, 'rb').read().replace(b'\0', b' ').decode(errors='replace')[:200]
                except OSError:
                    cmd = ''
                out.write('N %d %s %s %s\n' % (t, d, comm, cmd))
        delta = used - last.get(d, used)
        last[d] = used
        if delta >= 10 or f[0] == 'D':
            ran.append('%s:%s:%d:%s' % (d, comm, delta, f[0]))
    if total_last is not None:
        out.write('S %d %d %s\n' % (t, busy - total_last, ' '.join(ran)))
    total_last, first = busy, False
    time.sleep(max(0, PERIOD - (time.monotonic() - t0)))
