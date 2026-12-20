// Step 6: the simulator half of the real-vs-simulated comparison.
// Runs the same three experiments the real-drive script runs with fio, and writes CSV files:
//   cliff.csv  -- sequential writes: throughput as the SLC cache fills (the write cliff)
//   idle.csv   -- after filling the cache, idle for T, then write: how much speed came back
//   qd.csv     -- random 4 KB writes at queue depth 1..32: IOPS and latency percentiles
// Usage: ftl_compare [output_dir]     (default: results/sim)
#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/stat.h>
#include "workload.hpp"

static Config cacheDrive() {             // one die, SLC cache in front of slow QLC
    Config c;
    c.slcBlocks = 16;
    c.timing = {80, 2500, 3000};
    c.slcTiming = {20, 150, 3000};
    return c;
}
static FILE* openCsv(const std::string& path) {          // create parent folders, then open
    for (size_t i = 1; i < path.size(); ++i)
        if (path[i] == '/') mkdir(path.substr(0, i).c_str(), 0755);
    FILE* f = std::fopen(path.c_str(), "w");
    if (!f) { std::perror(path.c_str()); std::exit(1); }
    return f;
}
static double mbps(uint64_t pages, uint64_t us) { return us ? double(pages) * 4096.0 / double(us) : 0; }  // bytes/us = MB/s

int main(int argc, char** argv) {
    const std::string dir = argc > 1 ? argv[1] : "results/sim";

    // ---- 1. the write cliff ----
    {
        Ftl ftl(cacheDrive());
        const uint32_t slcPages = cacheDrive().slcBlocks * ftl.nand().block(0).capacity;   // SLC capacity in pages
        const uint64_t total = std::min<uint64_t>(uint64_t(slcPages) * 6, ftl.logicalPages());
        const uint32_t window = 16;
        FILE* f = openCsv(dir + "/cliff.csv");
        std::fprintf(f, "mb_written,mbps,cache_mb\n");
        uint64_t t0 = ftl.stats.simTimeUs;
        for (uint64_t l = 0; l < total; ++l) {
            ftl.write(l);
            if ((l + 1) % window == 0) {
                std::fprintf(f, "%.4f,%.3f,%.4f\n", double(l + 1) * 4096 / 1e6, mbps(window, ftl.stats.simTimeUs - t0),
                             double(slcPages) * 4096 / 1e6);
                t0 = ftl.stats.simTimeUs;
            }
        }
        std::fclose(f);
        std::printf("cliff.csv: %llu writes, SLC cache %.2f MB\n", (unsigned long long)total, double(slcPages) * 4096 / 1e6);
    }

    // ---- 2. idle recovery ----
    {
        FILE* f = openCsv(dir + "/idle.csv");
        std::fprintf(f, "idle_s,relative_speed\n");
        // speed of a burst into an empty cache = 100%
        Ftl fresh(cacheDrive());
        const uint32_t slcPages = cacheDrive().slcBlocks * fresh.nand().block(0).capacity;
        const uint32_t burst = slcPages / 2;
        for (uint64_t l = 0; l < burst; ++l) fresh.write(l);
        const double base = mbps(burst, fresh.stats.simTimeUs);
        for (double idleS : {0.0, 0.1, 0.2, 0.4, 0.8, 1.6}) {
            Ftl ftl(cacheDrive());
            for (uint64_t l = 0; l < uint64_t(slcPages) * 2; ++l) ftl.write(l);   // fill the cache and past it
            ftl.idle(uint64_t(idleS * 1e6));                                     // background folding gets idle time
            const uint64_t t0 = ftl.stats.simTimeUs;
            for (uint64_t l = 0; l < burst; ++l) ftl.write(uint64_t(slcPages) * 2 + l);
            std::fprintf(f, "%.2f,%.4f\n", idleS, mbps(burst, ftl.stats.simTimeUs - t0) / base);
        }
        std::fclose(f);
        std::printf("idle.csv: 6 idle times\n");
    }

    // ---- 3. queue depth: random 4 KB writes, 4 dies, landing in the SLC cache like the real test ----
    {
        FILE* f = openCsv(dir + "/qd.csv");
        std::fprintf(f, "qd,iops,p50_us,p99_us,p999_us\n");
        for (uint32_t qd : {1u, 2u, 4u, 8u, 16u, 32u}) {
            Config c = cacheDrive();
            c.channels = 2; c.diesPerChannel = 2; c.slcBlocks = 128; c.channelXferUs = 10;
            WorkloadConfig wl; wl.pattern = Pattern::UniformRandom; wl.precondition = false;
            const QdResult r = runQueueDepth(c, wl, qd, 2000);
            std::fprintf(f, "%u,%.1f,%llu,%llu,%llu\n", qd, r.iops, (unsigned long long)r.p50Us, (unsigned long long)r.p99Us,
                         (unsigned long long)percentile(r.latenciesUs, 99.9));
        }
        std::fclose(f);
        std::printf("qd.csv: queue depths 1-32\n");
    }
    std::printf("wrote %s/{cliff,idle,qd}.csv\n", dir.c_str());
    return 0;
}
