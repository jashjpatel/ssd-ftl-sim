#!/usr/bin/env python3
"""Step 6: put the real SSD next to the simulator.

    python3 tools/compare.py results/real/<run> results/sim [--out results/compare]

Reads the fio results from run_real_tests.sh and the CSVs from ftl_compare, and writes
cliff.png, idle.png, qd.png and summary.md. Needs matplotlib (pip3 install matplotlib).
The drives differ enormously in size, so the charts compare SHAPES: speed as a fraction of
the starting speed, data written as a multiple of the SLC cache size, IOPS relative to QD 1.
"""
import argparse, csv, glob, json, math, os, re, statistics

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

REAL_COLOR, SIM_COLOR = "#2FA874", "#C8574F"


def read_csv(path):
    with open(path) as f:
        return [{k: float(v) for k, v in row.items()} for row in csv.DictReader(f)]


def read_bw_log(path):
    """fio bandwidth log -> list of (seconds, MB/s); fio logs KiB/s."""
    out = []
    with open(path) as f:
        for line in f:
            parts = [p.strip() for p in line.split(",")]
            if len(parts) >= 2 and parts[0].isdigit():
                out.append((int(parts[0]) / 1000.0, int(parts[1]) * 1024 / 1e6))
    return out


def find_cliff(samples, drop=0.7, window=5):
    """samples: (gb_written, mbps). Returns (baseline MB/s, cliff GB or None, after-cliff MB/s)."""
    speeds = [s for _, s in samples]
    if len(speeds) < window * 2:
        return (statistics.median(speeds) if speeds else 0, None, None)
    baseline = statistics.median(speeds[: max(window, len(speeds) // 10)])
    for i in range(window, len(speeds)):
        if statistics.median(speeds[i - window:i]) < drop * baseline:
            after = statistics.median(speeds[i:]) if i < len(speeds) else None
            return baseline, samples[i - window][0], after
    return baseline, None, None


def fio_job(path):
    with open(path) as f:
        text = f.read()
    text = text[text.find("{"):]          # fio may print notes before the JSON
    return json.loads(text)["jobs"][0]


def smart_fields(path):
    if not os.path.exists(path):
        return {}
    text = open(path).read()
    fields = {}
    for key, pat in {"units_written": r"Data Units Written:\s+([\d,]+)", "units_read": r"Data Units Read:\s+([\d,]+)",
                     "host_writes": r"Host Write Commands:\s+([\d,]+)", "pct_used": r"Percentage Used:\s+(\d+)%",
                     "temp_c": r"Temperature:\s+(\d+) Celsius", "model": r"Model Number:\s+(.+)"}.items():
        m = re.search(pat, text)
        if m:
            fields[key] = m.group(1).strip() if key == "model" else int(m.group(1).replace(",", ""))
    return fields


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("real")
    ap.add_argument("sim")
    ap.add_argument("--out", default="results/compare")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    lines = ["# Real SSD vs simulator", ""]
    meta = os.path.join(a.real, "meta.txt")
    if os.path.exists(meta):
        lines += ["Run settings:", "", "```", open(meta).read().strip(), "```", ""]

    # ---- 1. cliff ----
    sim = read_csv(os.path.join(a.sim, "cliff.csv"))
    sim_cache_mb = sim[0]["cache_mb"]
    sim_base = statistics.median(r["mbps"] for r in sim[: max(1, len(sim) // 10)])
    bw = sorted(glob.glob(os.path.join(a.real, "cliff_bw*.log")))
    log = read_bw_log(bw[0]) if bw else []
    if len(log) >= 3:
        gb, samples, prev_t = 0.0, [], 0.0
        for t, mbps in log:
            gb += mbps * (t - prev_t) / 1000.0          # MB/s x seconds -> GB
            prev_t = t
            samples.append((gb, mbps))
        base, cliff_gb, after = find_cliff(samples)
        fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(12, 4.2))
        ax1.plot([g for g, _ in samples], [s for _, s in samples], color=REAL_COLOR)
        ax1.set(title="Real SSD: sequential write", xlabel="GB written", ylabel="MB/s")
        if cliff_gb:
            ax1.axvline(cliff_gb, color="gray", ls="--")
            ax1.text(cliff_gb, base * 0.95, f"  cliff at ~{cliff_gb:.0f} GB", color="gray")
        norm_real_x = cliff_gb or samples[-1][0]
        ax2.plot([g / norm_real_x for g, _ in samples], [s / base for _, s in samples], color=REAL_COLOR, label="real SSD")
        ax2.plot([r["mb_written"] / sim_cache_mb for r in sim], [r["mbps"] / sim_base for r in sim], color=SIM_COLOR,
                 label="simulator")
        ax2.set(title="Same shape?", xlabel="data written / SLC cache size", ylabel="speed / starting speed",
                ylim=(0, 1.3))
        ax2.legend()
        fig.tight_layout(); fig.savefig(os.path.join(a.out, "cliff.png"), dpi=130); plt.close(fig)
        lines += ["## 1. SLC cache and the write cliff", "",
                  f"- Real SSD: starts at **{base:.0f} MB/s**" +
                  (f", drops at **~{cliff_gb:.0f} GB** to **{after:.0f} MB/s** ({after / base:.0%} of the start)."
                   if cliff_gb else f", **no cliff** in {samples[-1][0]:.0f} GB. Either the cache is bigger than that, "
                   "or the post-cache speed is still above the USB enclosure's limit, which hides it."),
                  f"- Simulator: {sim_base:.1f} MB/s into a {sim_cache_mb:.2f} MB cache, then "
                  f"{sim[-1]['mbps']:.1f} MB/s ({sim[-1]['mbps'] / sim_base:.0%}).", "", "![cliff](cliff.png)", ""]
    else:
        lines += ["## 1. SLC cache", "", "No usable cliff log (skipped, or the write finished in under 3 seconds).", ""]
        base = None

    # ---- 2. idle recovery ----
    sim_idle = read_csv(os.path.join(a.sim, "idle.csv"))
    real_idle = []
    for path in glob.glob(os.path.join(a.real, "idle_*_bw*.log")):
        t = int(re.search(r"idle_(\d+)_bw", path).group(1))
        log = read_bw_log(path)
        first = [s for _, s in log[: max(2, len(log) // 3)]]   # the start of the write: is the cache back?
        real_idle.append((t, statistics.median(first)))
    real_idle.sort()
    if real_idle:
        ref = base or max(s for _, s in real_idle)
        fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(12, 4.2))
        ax1.plot([t for t, _ in real_idle], [s / ref for _, s in real_idle], "o-", color=REAL_COLOR)
        ax1.set(title="Real SSD: speed after idling", xlabel="idle time (s)", ylabel="speed / fresh-cache speed",
                ylim=(0, 1.3))
        ax2.plot([r["idle_s"] for r in sim_idle], [r["relative_speed"] for r in sim_idle], "o-", color=SIM_COLOR)
        ax2.set(title="Simulator: speed after idling", xlabel="idle time (s)", ylabel="speed / fresh-cache speed",
                ylim=(0, 1.3))
        fig.tight_layout(); fig.savefig(os.path.join(a.out, "idle.png"), dpi=130); plt.close(fig)
        lines += ["## 2. Idle recovery (background folding)", ""]
        lines += [f"- Real, after {t} s idle: {s:.0f} MB/s ({s / ref:.0%} of fresh)" for t, s in real_idle]
        full = next((r["idle_s"] for r in sim_idle if r["relative_speed"] > 0.95), None)
        lines += [f"- Simulator: back to full speed after {full} s of idle." if full is not None else "", "",
                  "![idle](idle.png)", ""]

    # ---- 3. queue depth ----
    sim_qd = read_csv(os.path.join(a.sim, "qd.csv"))
    real_qd = []
    for path in glob.glob(os.path.join(a.real, "qd_*.json")):
        qd = int(re.search(r"qd_(\d+)\.json", path).group(1))
        w = fio_job(path)["write"]
        pct = w.get("clat_ns", {}).get("percentile", {})
        get = lambda p: next((v / 1000 for k, v in pct.items() if abs(float(k) - p) < 1e-6), float("nan"))
        real_qd.append((qd, w["iops"], get(50), get(99), get(99.9)))
    real_qd.sort()
    if real_qd:
        fig, (ax1, ax2, ax3) = plt.subplots(1, 3, figsize=(15, 4.2))
        ax1.plot([q for q, *_ in real_qd], [r[1] / real_qd[0][1] for r in real_qd], "o-", color=REAL_COLOR, label="real SSD")
        ax1.plot([r["qd"] for r in sim_qd], [r["iops"] / sim_qd[0]["iops"] for r in sim_qd], "o-", color=SIM_COLOR,
                 label="simulator (4 dies)")
        ax1.set(title="IOPS scaling", xlabel="queue depth", ylabel="IOPS / IOPS at QD 1", xscale="log")
        ax1.set_xticks([1, 2, 4, 8, 16, 32]); ax1.set_xticklabels(["1", "2", "4", "8", "16", "32"]); ax1.legend()
        for ax, data, title in ((ax2, [(q, p50, p99, p999) for q, _, p50, p99, p999 in real_qd], "Real SSD latency"),
                                (ax3, [(r["qd"], r["p50_us"], r["p99_us"], r["p999_us"]) for r in sim_qd], "Simulator latency")):
            qs = [d[0] for d in data]
            for idx, label, style in ((1, "p50", "-"), (2, "p99", "--"), (3, "p99.9", ":")):
                ax.plot(qs, [d[idx] for d in data], style, marker="o", label=label,
                        color=REAL_COLOR if ax is ax2 else SIM_COLOR)
            ax.set(title=title, xlabel="queue depth", ylabel="latency (µs)", xscale="log", yscale="log")
            ax.set_xticks([1, 2, 4, 8, 16, 32]); ax.set_xticklabels(["1", "2", "4", "8", "16", "32"]); ax.legend()
        fig.tight_layout(); fig.savefig(os.path.join(a.out, "qd.png"), dpi=130); plt.close(fig)
        peak = max(real_qd, key=lambda r: r[1])
        lines += ["## 3. Queue depth and tail latency (random 4 KB writes)", "",
                  "| QD | real IOPS | real p50 µs | real p99 µs | real p99.9 µs | sim IOPS | sim p50 µs | sim p99 µs |",
                  "|---|---|---|---|---|---|---|---|"]
        simmap = {int(r["qd"]): r for r in sim_qd}
        for q, iops, p50, p99, p999 in real_qd:
            s = simmap.get(q, {})
            lines.append(f"| {q} | {iops:,.0f} | {p50:,.0f} | {p99:,.0f} | {p999:,.0f} | {s.get('iops', float('nan')):,.0f} | "
                         f"{s.get('p50_us', float('nan')):,.0f} | {s.get('p99_us', float('nan')):,.0f} |")
        lines += ["", f"- Real IOPS peaks at QD {peak[0]} ({peak[1] / real_qd[0][1]:.1f}x QD 1); the simulator's 4 dies "
                  f"level off at QD 4 ({sim_qd[2]['iops'] / sim_qd[0]['iops']:.1f}x).",
                  f"- Real p99.9 / p50 at QD 1: {real_qd[0][4] / real_qd[0][2]:.1f}x (the tail).", "", "![qd](qd.png)", ""]

    # ---- 4. SMART ----
    before, after = smart_fields(os.path.join(a.real, "smart_before.txt")), smart_fields(os.path.join(a.real, "smart_after.txt"))
    if before and after:
        written = 0
        for path in glob.glob(os.path.join(a.real, "*.json")):
            try:
                written += fio_job(path)["write"]["io_bytes"]
            except (KeyError, ValueError, IndexError):
                pass
        d_units = after.get("units_written", 0) - before.get("units_written", 0)
        expected = math.ceil(written / 512000)
        lines += ["## 4. SMART log", "",
                  f"- Drive: {after.get('model', '?')}, Percentage Used {after.get('pct_used', '?')}%, "
                  f"temperature {after.get('temp_c', '?')} °C after the tests.",
                  f"- Data Units Written went up by **{d_units:,}** units = {d_units * 512000 / 1e9:.1f} GB.",
                  f"- fio measured {written / 1e9:.1f} GB of test writes, which is {expected:,} units with your P5 formula "
                  "(bytes / 512,000, rounded up). The SMART count is higher by fio's file layout writes and file system "
                  "metadata, which fio doesn't count.",
                  f"- Host Write Commands went up by {after.get('host_writes', 0) - before.get('host_writes', 0):,}.",
                  "- What SMART does NOT show: how much the drive wrote to NAND internally (its WAF). "
                  "That's what the simulator is for.", ""]
    else:
        lines += ["## 4. SMART log", "", "Not available (the enclosure may block SMART; try SMART_SUDO=1).", ""]

    with open(os.path.join(a.out, "summary.md"), "w") as f:
        f.write("\n".join(lines) + "\n")
    print(f"wrote {a.out}/summary.md and the charts")


if __name__ == "__main__":
    main()
