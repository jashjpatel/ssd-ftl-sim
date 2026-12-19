# SSD FTL Simulator

A C++17 simulator of the firmware inside a **QLC NAND SSD**: the Flash Translation Layer (FTL) that turns the host's
"write LBA 500" into real flash operations, with an SLC cache, garbage collection, wear leveling, an NVMe front end,
multi-die parallelism, an event-driven clock, and 16 KB indirection units. A step-through ImGui GUI shows every block
and page changing, one NVMe command at a time.

Built to learn how SSD firmware works, and to measure the trade-offs it has to make.

![Writes striped across 4 dies, each with its own garbage collection](docs/images/dies.png)

---

## What's inside an SSD, and what this project models

```
 HOST (CPU + OS)                          SSD
 ┌──────────────────┐   NVMe over PCIe   ┌─────────────────────────────────────────────┐
 │ apps, file system│ ─────────────────► │ NVMe controller   commands, status, latency │
 │ "write LBA 500"  │ ◄───────────────── │ FTL (firmware)    LBA -> physical page,     │
 └──────────────────┘    completions     │                   GC, wear leveling, SLC    │
                                         │ NAND              channels -> dies -> blocks│
                                         │                   -> pages                  │
                                         └─────────────────────────────────────────────┘
```

- **The host** only knows logical block addresses (LBAs, 4 KB each).
- **NAND flash** can't overwrite a page: pages are written once, in order, and only a whole block can be erased.
  Each erase wears the block out a little.
- **The FTL** hides all of that. Every write goes to a fresh page, a map (`l2p`) remembers where each LBA now lives,
  and old copies become garbage that **garbage collection (GC)** cleans up later.

## The ideas, in plain language

| Idea | What it means | Where |
|---|---|---|
| **Out-of-place writes** | Overwriting an LBA writes a new page and marks the old one invalid. | `core/ftl.cpp` `write()` |
| **Garbage collection** | When free blocks run low, pick the block with the fewest valid pages, copy those pages out, erase it. | `runGc()` |
| **Write amplification (WAF)** | NAND writes ÷ host writes. GC copies are writes the host never asked for. | `Stats::waf()` |
| **Wear leveling** | Always take the free block with the lowest erase count, so blocks wear evenly. | `takeFreeBlock()` |
| **SLC cache** | Part of the drive runs in fast 1-bit mode (150 µs vs 2,500 µs). When it fills, writes fall off a **cliff**. | SLC path in `write()` |
| **Folding** | During idle time, move SLC data into dense QLC. Data overwritten while still in SLC never reaches QLC (**absorbed**). | `foldOneBlock()`, `idle()` |
| **NVMe** | Commands with an id, a starting LBA and a length; errors come back as status codes. TRIM = Dataset Management. | `core/nvme.cpp` |
| **Dies and channels** | Blocks live on dies; dies work in parallel, sharing channel buses. Writes are **striped** round-robin across dies, and each die runs its own GC. | Step 1 |
| **Event clock + queue depth** | Each die has a "free at" time, so commands wait behind busy dies. A host keeps QD commands in flight, like `fio`. | Step 2, `runQueueDepth()` |
| **Indirection units (IU)** | Map 16 KB per entry instead of 4 KB: a 4× smaller map, but a 4 KB write must **read-modify-write** the whole 16 KB. | Step 3 |

## Results

All numbers come from `ftl_experiments` (default drive: 256 blocks × 64 pages, QLC with a 16-block SLC cache).

**The SLC cache and the write cliff**

| Workload | Avg latency | Throughput |
|---|---|---|
| One burst bigger than the cache | 1,898 µs (744 of 1,000 writes hit QLC) | 2.2 MB/s |
| Bursts with no idle time | 15,486 µs | 0.3 MB/s |
| Same bursts with 5 s idle (cache folds and recovers) | **150 µs** | **27.3 MB/s** |

With hot/cold data (80% of writes to 1% of LBAs), only **0.67** QLC writes happen per host write: the cache absorbs the rewrites.

**Parallelism (Step 1):** 4,096 sequential writes, 1 → 16 dies: **1.6 → 26.1 MB/s, a 16× speedup.**

**Queue depth and tail latency (Step 2):** 8 dies, sequential 4 KB writes

| Queue depth | 1 | 4 | 8 | 16 | 32 |
|---|---|---|---|---|---|
| IOPS | 398 | 1,594 | 3,187 | 3,200 | 3,200 |
| Median latency | 2.5 ms | 2.5 ms | 2.5 ms | 5 ms | 10 ms |

IOPS only rises while there are idle dies to fill. After that, extra commands just wait (latency × IOPS = QD).
With random writes on a full drive, the **median write takes 2.5 ms but p99 is ~155 ms**: one write in a hundred
lands on a die that is busy with garbage collection.

![IOPS and latency vs queue depth, and GC tail latency](docs/images/queue_depth.png)

**Indirection units (Step 3):** same capacity, different IU sizes

| IU | Map size | 4 KB random writes: NAND bytes per host byte | 16 KB aligned writes |
|---|---|---|---|
| 4 KB | 238 KB | 6.46 | 1.00 |
| 16 KB | **60 KB (4× smaller)** | 27.60 | **1.00** |
| 32 KB | 30 KB | 58.94 | 14.75 |

At 122 TB, a 4 KB IU would need about **120 GB** of DRAM just for the map; a 16 KB IU needs about 30 GB.
That's why high-capacity QLC drives use large IUs, and why they suit large, sequential writes.

![The IU trade-off](docs/images/iu_tradeoff.png)

- **Step 4:** a PCIe/NVMe register interface: doorbells, submission/completion queues in host
  memory, DMA with PRP lists, MSI-X interrupts, Identify and SMART.

## Build and run

Needs CMake 3.20+ and a C++17 compiler. The GUI's libraries (GLFW, Dear ImGui, ImPlot) download automatically.

```
cmake -S . -B build
cmake --build build
./build/ftl_cli           # runs every test case: prints "All checks passed"
./build/ftl_experiments   # prints the results tables above
./build/ftl_gui           # the step-through GUI
```

In the GUI, pick a scenario on the left and press **Next step**. Each step sends real NVMe commands through the
FTL and explains what changed; pages that changed are outlined in amber. The Step 2 and Step 3 scenarios also
show live charts.

![Garbage collection copying a valid page](docs/images/gc.png)

## Tests

`cli/main.cpp` has 39 test cases (hundreds of individual checks), from single page writes (TC1) to GC (TC5-TC7), the SLC cache and folding
(TC-S), NVMe commands (TC-N), workloads (TC-W), geometry (TC-G), the event clock (TC-E) and indirection units (TC-I).
Every test checks the FTL's maps against each other after it runs.

## Layout

```
core/nand.*      NAND model: pages, blocks, SLC/QLC modes, program/erase rules
core/ftl.*       the FTL: mapping, GC, wear leveling, SLC cache, folding, dies, timing, IUs
core/nvme.*      NVMe-style controller: queues, validation, status codes, IU splitting
core/workload.*  workload generators, experiments, queue-depth runner, percentiles
cli/             tests (ftl_cli) and experiments (ftl_experiments)
gui/             ImGui step-through GUI (ftl_gui)
```

## Next

- **Step 5:** a host-side driver: controller start-up, per-core queues, and a block-device API. (in-progress)

- **Step 6:** simulation vs. real hardware. Runs the same workloads on a real NVMe SSD
  (SanDisk Optimus GX 7100, 500 GB, in a USB-C enclosure) with `fio` and `smartctl`, and on the
  simulator, then compares the results: the SLC cache write cliff, recovery after idle time,
  IOPS and latency vs. queue depth, and SMART data units written (planned).