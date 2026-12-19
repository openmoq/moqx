# Prints every 2 s: epoch, host busy % (100 = one core), and for each process
# whose name starts with one of argv[1] (comma-separated): summed and busiest
# thread CPU %.
import os
import sys
import time

names = sys.argv[1].split(",")
hz = os.sysconf("SC_CLK_TCK")
ncpu = os.cpu_count()


def host():
    with open("/proc/stat") as f:
        v = [int(x) for x in f.readline().split()[1:9]]
    return sum(v), v[3] + v[4]


def threads():
    out = {}
    for pid in os.listdir("/proc"):
        if not pid.isdigit():
            continue
        try:
            with open(f"/proc/{pid}/comm") as f:
                comm = f.read().strip()
            if not any(comm.startswith(n) for n in names):
                continue
            tids = os.listdir(f"/proc/{pid}/task")
        except OSError:
            continue
        for tid in tids:
            try:
                with open(f"/proc/{pid}/task/{tid}/stat") as f:
                    s = f.read()
            except OSError:
                continue
            r = s[s.rindex(")") + 2:].split()
            out[(comm, pid, tid)] = int(r[11]) + int(r[12])
    return out


pt, pi = host()
pth = threads()
pts = time.time()
while True:
    time.sleep(2)
    t, i = host()
    th = threads()
    now = time.time()
    busy = 100 * ncpu * (1 - (i - pi) / (t - pt)) if t > pt else 0
    procs = {}
    for k, v in th.items():
        if k in pth:
            procs.setdefault(k[0], []).append(100 * (v - pth[k]) / hz / (now - pts))
    parts = [f"{c}:sum={sum(v):.0f}:max={max(v):.0f}:n={len(v)}" for c, v in sorted(procs.items())]
    print(f"{int(now)} {busy:.0f} {' '.join(parts)}", flush=True)
    pt, pi, pth, pts = t, i, th, now
