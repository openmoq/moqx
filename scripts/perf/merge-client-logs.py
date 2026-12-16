#!/usr/bin/env python3
"""Merge several moqperf_test_client logs into one, as if one client had run.

perf-test.sh runs one client per --remote-client host when given several, each
with an equal share of the subscribers. This sums their per-second [AGGREGATE]
lines (aligned by second) and final summaries into one log in the client's own
format, so perf-sweep.sh's parser reads it unchanged.

Per second: Subs, Obj/s, Mbps, totals, resets and failures are summed; interval
latency avg and run avg are weighted by objects; min is the min and max the max.

usage: merge-client-logs.py OUT IN [IN ...]
"""
import re
import sys

AGG = re.compile(r"\[AGGREGATE\] \[(\d+)s\] (.*)$")


def parse_agg(body):
    f = {}
    for part in body.split("|"):
        k, _, v = part.strip().partition(":")
        f[k.strip()] = v.strip()
    nums = lambda s: [float(x) for x in re.findall(r"\d+(?:\.\d+)?", s)]
    tot = nums(f.get("Total", "0 objs, 0 MB"))
    lim = nums(f.get("Latency(interval min/avg/max)", "0/0/0"))
    res = nums(f.get("Resets", "0/s, 0 total"))
    fai = nums(f.get("Failures", "0/s, 0 total"))
    done = nums(f.get("Done", "0/0"))
    return {
        "subs": float(f.get("Subs", 0)), "objs": float(f.get("Obj/s", 0)),
        "mbps": float(f.get("Mbps", 0)), "tobjs": tot[0], "tmb": tot[1],
        "run": nums(f.get("Latency(run avg)", "0"))[0],
        "imin": lim[0], "iavg": lim[1], "imax": lim[2],
        "rps": res[0], "rtot": res[1], "fps": fai[0], "ftot": fai[1],
        "done": done[0], "of": done[1],
    }


def main():
    out, ins = sys.argv[1], sys.argv[2:]
    per = []  # per input: {sec: fields}
    summ = []  # per input: dict of final-summary values
    for p in ins:
        secs, s = {}, {}
        for line in open(p, errors="replace"):
            m = AGG.search(line)
            if m:
                try:
                    secs[int(m.group(1))] = parse_agg(m.group(2))
                except (ValueError, IndexError):
                    pass  # a torn line; the next second's totals cover it
                continue
            for key in ("Total Subscribers", "Total Objects", "Total Bytes",
                        "Total Resets", "Throughput", "Duration"):
                m2 = re.search(re.escape(key) + r": ([\d.]+)", line)
                if m2:
                    s[key] = float(m2.group(1))
            m3 = re.search(r"Result: (.*)$", line)
            if m3:
                s["Result"] = m3.group(1).strip()
        per.append(secs)
        summ.append(s)

    with open(out, "w") as w:
        w.write("# merged from: %s\n" % " ".join(ins))
        for sec in sorted(set().union(*[d.keys() for d in per])):
            rows = [d[sec] for d in per if sec in d]
            add = lambda k: sum(r[k] for r in rows)
            objs = add("objs")
            tobjs = add("tobjs")
            wavg = lambda k, wk: (sum(r[k] * r[wk] for r in rows) / sum(r[wk] for r in rows)
                                  if sum(r[wk] for r in rows) > 0 else max(r[k] for r in rows))
            w.write(
                "[AGGREGATE] [%ds] Subs: %d | Obj/s: %d | Mbps: %.2f | Total: %d objs, %.2f MB"
                " | Latency(run avg): %.1f ms | Latency(interval min/avg/max): %d/%.1f/%d ms"
                " | Resets: %d/s, %d total | Failures: %d/s, %d total | Done: %d/%d\n" % (
                    sec, add("subs"), objs, add("mbps"), tobjs, add("tmb"),
                    wavg("run", "tobjs"), min(r["imin"] for r in rows), wavg("iavg", "objs"),
                    max(r["imax"] for r in rows), add("rps"), add("rtot"), add("fps"),
                    add("ftot"), add("done"), add("of")))
        total = lambda k: sum(s.get(k, 0) for s in summ)
        w.write("  Clients merged: %d\n" % len(ins))
        w.write("  Total Subscribers: %d\n" % total("Total Subscribers"))
        w.write("  Total Objects: %d\n" % total("Total Objects"))
        w.write("  Total Bytes: %d\n" % total("Total Bytes"))
        w.write("  Total Resets: %d\n" % total("Total Resets"))
        w.write("  Duration: %d seconds\n" % max((s.get("Duration", 0) for s in summ), default=0))
        w.write("  Throughput: %.2f Mbps\n" % total("Throughput"))
        results = [s.get("Result", "missing") for s in summ]
        w.write("  Result: %s\n" % (results[0] if len(set(results)) == 1
                                     else "MIXED - " + " / ".join(results)))


if __name__ == "__main__":
    main()
