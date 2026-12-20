# Step 6: real SSD vs simulator

Runs the same three experiments on a physical NVMe SSD (with `fio`) and on the simulator
(`ftl_compare`), then puts them side by side.

| Experiment | Real SSD | Simulator |
|---|---|---|
| **Write cliff**: speed as the SLC cache fills | 150 GB sequential write, speed logged every second | `cliff.csv` |
| **Idle recovery**: does speed come back after a break? | fill the cache, idle 0 / 60 / 300 s, write again | `idle.csv` |
| **Queue depth + tail latency** | random 4 KB writes at QD 1-32, p50 / p99 / p99.9 | `qd.csv` |
| **SMART** | `smartctl` before and after | (Step 4's SMART log) |

## One-time setup (Mac)
```
brew install fio smartmontools
pip3 install matplotlib
```

## Run it
1. Plug in the SSD and find its disk number: `diskutil list external` (for example `disk5`).
2. Make sure the volume has **about 170 GB free**. Nothing else is touched: the tests write
   files named `ftlcmp_*.bin` on the volume and delete them when done.
3. From the repo folder:
   ```
   tools/real_drive/run_real_tests.sh /Volumes/GX7100 disk5
   ./build/ftl_compare results/sim
   python3 tools/compare.py results/real/<the folder it printed> results/sim
   ```
4. Open `results/compare/summary.md` and the three charts.

The real-drive run takes about **10 to 15 minutes** and writes roughly 300 GB, a tiny fraction of the
drive's rated endurance. Keep the Mac awake and the drive plugged in directly (no hub).

**Quick first try** (about 2 minutes) to check that everything works before the full run:
```
CLIFF_GB=10 IDLE_FILL_GB=5 IDLE_PROBE_GB=2 IDLE_TIMES="0 10" QD_RUNTIME=5 \
  tools/real_drive/run_real_tests.sh /Volumes/GX7100 disk5
```

## Tuning
- **No cliff found?** Either the cache is bigger than `CLIFF_GB` (try `CLIFF_GB=250`), or the drive's
  after-cache speed is still faster than the USB enclosure (~1 GB/s), which hides the cliff. Either is a result.
- **Idle test**: set `IDLE_FILL_GB` a bit above the cache size the cliff test found, so each run starts
  with a full cache.
- **SMART not readable?** Try `SMART_SUDO=1`. Some USB enclosure chips don't pass SMART through at all.

## What to expect, and why
- **Shapes match, numbers don't.** The simulator's drive is tiny (a 1 MB SLC cache) and its timings are
  made up, so the charts compare *shapes*: speed relative to the start, data relative to the cache size.
- **The USB enclosure is the ceiling.** Your enclosure runs at 10 Gb/s, about 1 GB/s, so the real drive's
  7 GB/s never shows.
- **The real drive has a latency tail even without GC.** Firmware, the USB bridge and macOS all add
  jitter; the simulator only models GC, so its p99 can equal its p50. That difference is a finding, not a bug.
- **SMART can't show WAF.** It counts what the host wrote, not what the drive wrote internally. The
  simulator is the only place you can see that.
