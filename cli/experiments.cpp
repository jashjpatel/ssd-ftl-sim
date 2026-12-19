// Runs the roadmap's four experiments and prints a results table.
// Build target: ftl_experiments.  These are the numbers for your README.
#include <cstdio>
#include "workload.hpp"
#include "nvme.hpp"
#include "pcie.hpp"

static void header() {
    std::printf("%-38s %9s %8s %7s %8s %6s %8s %8s %6s %9s\n",
                "experiment", "avg us", "max us", "slow", "MB/s", "WAF", "QLC/host", "ingress", "folds", "absorbed");
}

static void row(const char* name, const ExperimentResult& r) {
    std::printf("%-38s %9.0f %8llu %7llu %8.1f %6.2f %8.2f %8.2f %6llu %9llu\n",
                name, r.avgLatencyUs, (unsigned long long)r.maxLatencyUs, (unsigned long long)r.slowCommands,
                r.throughputMBps, r.waf, r.qlcPerHost, r.qlcIngressPerHost,
                (unsigned long long)r.folds, (unsigned long long)r.absorbedPages);
}

int main() {
    // 256 blocks x 64 pages, 16 SLC blocks (= 256 SLC pages of cache), 7% OP, realistic QLC timing
    Config drive;
    drive.timing = {80, 2500, 3000};
    const uint64_t idle = 5000000;   // 5 s between bursts: enough to fold the cache, including the QLC GC it triggers

    std::printf("\nDrive: %u blocks x %u pages, %u SLC blocks, %.0f%% OP, SLC program %u us, QLC program %u us\n\n",
                drive.blocks, drive.pagesPerBlock, drive.slcBlocks, drive.opRatio * 100,
                drive.slcTiming.programUs, drive.timing.programUs);
    header();

    WorkloadConfig w;

    std::printf("-- 1. the write cliff\n");
    w = {}; w.bursts = 1; w.burstCommands = 1000;
    row("1 burst of 1000 (> 256-page cache)", runExperiment(drive, w));

    std::printf("-- 2. idle time lets the cache recover\n");
    w = {}; w.bursts = 100; w.burstCommands = 200;
    row("bursts of 200, no idle", runExperiment(drive, w));
    w.idleUs = idle;
    row("bursts of 200, 5 s idle", runExperiment(drive, w));

    std::printf("-- 3. hot data is absorbed by the cache (5 s idle)\n");
    w = {}; w.bursts = 100; w.burstCommands = 200; w.idleUs = idle;
    row("uniform random", runExperiment(drive, w));
    w.pattern = Pattern::HotCold; w.hotFraction = 0.2;
    row("hot/cold: 80% of writes -> 20% of LBAs", runExperiment(drive, w));
    w.hotFraction = 0.01;
    row("hot/cold: 80% of writes -> 1% of LBAs", runExperiment(drive, w));

    std::printf("-- 4. cache size sweep (hot/cold 1%%, bursts of 400, 5 s idle)\n");
    for (uint32_t n : {8u, 16u, 32u}) {
        Config c = drive; c.slcBlocks = n;
        w = {}; w.pattern = Pattern::HotCold; w.hotFraction = 0.01; w.bursts = 100; w.burstCommands = 400; w.idleUs = idle;
        const ExperimentResult r = runExperiment(c, w);
        char name[64];
        std::snprintf(name, sizeof name, "%2u SLC blocks (capacity %llu LBAs)", n, (unsigned long long)r.logicalPages);
        row(name, r);
    }
    std::printf("\n-- 5. parallelism: 4,096 sequential writes on a fresh drive (QLC 2500 us program, 10 us channel transfer)\n");
    std::printf("%-26s %12s %10s %9s\n", "geometry", "makespan us", "MB/s", "speedup");
    uint64_t base = 0;
    for (uint32_t dies : {1u, 2u, 4u, 8u, 16u}) {
        Config c = drive;
        c.slcBlocks = 0;
        c.channels = dies < 4 ? dies : 4;            // up to 4 channels, the rest share them
        c.diesPerChannel = dies / c.channels;
        c.channelXferUs = 10;
        Ftl ftl(c);
        for (uint64_t l = 0; l < 4096; ++l) ftl.write(l);
        const uint64_t t = ftl.makespanUs();
        if (dies == 1) base = t;
        char name[64];
        std::snprintf(name, sizeof name, "%u ch x %u dies = %u dies", c.channels, c.diesPerChannel, dies);
        std::printf("%-26s %12llu %10.1f %8.1fx\n", name, (unsigned long long)t, 4096.0 * 4096.0 / double(t), double(base) / double(t));
    }
    std::printf("\n-- 6. queue depth: 4 KB sequential writes, 8 dies (4 ch x 2), fresh drive\n");
    std::printf("%-6s %10s %12s %10s %10s\n", "QD", "IOPS", "avg lat us", "p50 us", "p99 us");
    for (uint32_t qd : {1u, 2u, 4u, 8u, 16u, 32u}) {
        Config c = drive; c.slcBlocks = 0; c.channels = 4; c.diesPerChannel = 2; c.channelXferUs = 10;
        WorkloadConfig wl; wl.pattern = Pattern::Sequential; wl.precondition = false;
        const QdResult r = runQueueDepth(c, wl, qd, 4096);
        std::printf("%-6u %10.0f %12.0f %10llu %10llu\n", qd, r.iops, r.avgLatencyUs,
                    (unsigned long long)r.p50Us, (unsigned long long)r.p99Us);
    }

    std::printf("\n-- 7. GC tail latency: 4 KB random writes on a full drive, 8 dies, QD8\n");
    {
        Config c = drive; c.slcBlocks = 0; c.channels = 4; c.diesPerChannel = 2; c.channelXferUs = 10;
        WorkloadConfig wl; wl.pattern = Pattern::UniformRandom; wl.precondition = true;
        const QdResult r = runQueueDepth(c, wl, 8, 40000);
        std::printf("IOPS %.0f   p50 %llu us   p99 %llu us   max %llu us   GC runs %llu\n", r.iops,
                    (unsigned long long)r.p50Us, (unsigned long long)r.p99Us, (unsigned long long)r.maxUs,
                    (unsigned long long)r.gcRuns);
    }
    std::printf("\n-- 8. indirection unit size (same LBA capacity; drive filled with 16 KB writes first)\n");
    std::printf("%-6s %12s %24s %24s\n", "IU", "map (KB)", "4 KB random: NAND/host", "16 KB aligned: NAND/host");
    for (uint32_t lu : {1u, 2u, 4u, 8u}) {
        double waf[2] = {0, 0};
        uint64_t entries = 0;
        for (int mode = 0; mode < 2; ++mode) {
            Config c = drive; c.blocks = 1024 / lu; c.slcBlocks = 0; c.luPerIu = lu;
            Ftl ftl(c);
            NvmeController ctrl(ftl);
            auto run = [&](NvmeCommand cmd) { ctrl.submit(cmd); ctrl.process(1); NvmeCompletion d{}; while (ctrl.popCompletion(d)) {} };
            const uint64_t n = ftl.logicalPages() / 4 * 4;
            for (uint64_t l = 0; l < n; l += 4) run({0, NvmeOpcode::Write, l, 3});
            ftl.stats = Stats{};
            Rng rng(7);
            for (uint64_t i = 0; i < 100000; ++i)
                run(mode == 0 ? NvmeCommand{0, NvmeOpcode::Write, rng.below(n), 0}
                              : NvmeCommand{0, NvmeOpcode::Write, (i * 4) % n, 3});
            waf[mode] = double(ftl.stats.nandWrites) * lu / double(ftl.stats.hostWrites);
            entries = ftl.mapEntries();
        }
        std::printf("%3u KB %12.0f %24.2f %24.2f\n", lu * 4, double(entries) * 4 / 1024.0, waf[0], waf[1]);
    }
    std::printf("(map = 4 bytes per entry. At 122 TB a 4 KB IU needs ~120 GB of map; a 16 KB IU ~30 GB.)\n");

    std::printf("\n-- 9. SMART log after 4 drive-writes of 4 KB random writes, through PCIe (like `smartctl -a`)\n");
    {
        Config c = drive; c.slcBlocks = 0;
        Ftl ftl(c);
        HostMemory mem(1u << 20);
        PcieNvmeDevice dev(ftl, mem);
        const uint64_t ASQ = 0x0000, ACQ = 0x1000, IOSQ = 0x2000, IOCQ = 0x3000, BUF = 0x10000, LOG = 0x20000;
        const uint16_t Q = 64;
        uint16_t aTail = 0, aHead = 0, sTail = 0, cHead = 0;
        dev.mmioWrite(NvmeReg::AQA, uint32_t(Q - 1) << 16 | (Q - 1));
        dev.mmioWrite(NvmeReg::ASQ, ASQ); dev.mmioWrite(NvmeReg::ACQ, ACQ); dev.mmioWrite(NvmeReg::CC, 1);
        auto admin = [&](SqEntry e) {
            mem.write(ASQ + aTail * 64ULL, &e, 64); aTail = uint16_t((aTail + 1) % Q);
            dev.mmioWrite(NvmeReg::DOORBELL, aTail);
            aHead = uint16_t((aHead + 1) % Q); dev.mmioWrite(NvmeReg::DOORBELL + 4, aHead);
        };
        SqEntry cq{}; cq.opc = AdminOpcode::CreateIoCq; cq.prp1 = IOCQ; cq.cdw10 = uint32_t(Q - 1) << 16 | 1; cq.cdw11 = 1u << 16 | 3; admin(cq);
        SqEntry sq{}; sq.opc = AdminOpcode::CreateIoSq; sq.prp1 = IOSQ; sq.cdw10 = uint32_t(Q - 1) << 16 | 1; sq.cdw11 = 1u << 16 | 1; admin(sq);
        Rng rng(3);
        const uint64_t n = ftl.logicalPages();
        for (uint64_t i = 0; i < 4 * n; ++i) {
            SqEntry e{}; e.opc = uint8_t(NvmeOpcode::Write); e.nsid = 1; e.prp1 = BUF;
            const uint64_t lba = rng.below(n); e.cdw10 = uint32_t(lba); e.cdw11 = uint32_t(lba >> 32);
            mem.write(IOSQ + sTail * 64ULL, &e, 64); sTail = uint16_t((sTail + 1) % Q);
            dev.mmioWrite(NvmeReg::DOORBELL + 8, sTail);
            cHead = uint16_t((cHead + 1) % Q); dev.mmioWrite(NvmeReg::DOORBELL + 12, cHead);
        }
        SqEntry lg{}; lg.opc = AdminOpcode::GetLogPage; lg.prp1 = LOG; lg.cdw10 = 0x02 | (127u << 16); admin(lg);
        uint8_t used = 0; uint64_t units = 0, cmds = 0;
        mem.read(LOG + 5, &used, 1); mem.read(LOG + 48, &units, 8); mem.read(LOG + 80, &cmds, 8);
        std::printf("Percentage Used:      %u%%   (max QLC erase count / %u rated P/E cycles)\n", used, dev.ratedPeCycles);
        std::printf("Data Units Written:   %llu [%.0f MB]   (thousands of 512-byte units)\n",
                    (unsigned long long)units, double(units) * 512000 / 1e6);
        std::printf("Host Write Commands:  %llu\n", (unsigned long long)cmds);
        std::printf("NAND writes / host writes (WAF, not in SMART): %.2f\n", ftl.stats.waf());
        std::printf("MSI-X interrupts: admin %llu, I/O %llu;  DMA traffic %.0f MB\n", (unsigned long long)dev.interrupts(0),
                    (unsigned long long)dev.interrupts(1), double(dev.dmaBytes()) / 1e6);
    }
    std::printf("\n");
    return 0;
}
