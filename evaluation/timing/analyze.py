import subprocess, statistics
def stats(xs):
    xs = sorted(xs); n = len(xs)
    p = lambda q: xs[min(n - 1, int(q * n))]
    return (f"n={n} min={xs[0]} median={statistics.median(xs):.0f} "
            f"p95={p(0.95)} p99={p(0.99)} max={xs[-1]} "
            f"stdev={statistics.pstdev(xs):.1f} (ms; target 2000)")
for run in ("idle", "loaded"):
    out = subprocess.run([f"{__import__('os').path.expanduser('~')}/CS370-Term-Project/build/molddet",
                          "--dump", f"{run}.log"], capture_output=True, text=True).stdout
    by = {}
    for line in out.splitlines():
        if not line.startswith("ts="): continue
        f = dict(kv.split("=", 1) for kv in line.split())
        by.setdefault(f["sensor"], []).append((int(f["ts"]), f["status"]))
    print(f"== {run}")
    for sensor, rows in sorted(by.items()):
        ts = [t for t, _ in rows]
        gaps = [b - a for a, b in zip(ts, ts[1:])]
        errs = sum(s != "OK" for _, s in rows)
        print(f"  {sensor:12s} {stats(gaps)} errors={errs}")
