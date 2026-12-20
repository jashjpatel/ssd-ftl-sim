#include <string>
#include <cstdio>
#include <stdexcept>
#include <algorithm>
#include <climits>
#include "ftl.hpp"
#include "nvme.hpp"
#include "pcie.hpp"
#include "driver.hpp"
#include "workload.hpp"

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("  FAIL: %s (line %d)\n", #cond, __LINE__); ++failures; } } while (0)

// Tiny drive from the test-case walkthrough: 4 blocks x 4 pages, 8 logical pages.
static Config tinyConfig() {
    Config c;
    c.blocks = 4; c.pagesPerBlock = 4; c.opRatio = 0.5;
    c.slcBlocks = 0;                 // no SLC cache: TC1-TC7 test the plain QLC FTL
    return c;
}

// SLC drive: 8 blocks x 8 pages. B0-B1 are SLC (8/4 = 2 pages each -> 4 SLC pages total),
// B2-B7 are QLC (48 pages). Logical capacity comes from QLC only: 48 * 0.75 = 36.
static Config slcConfig() {
    Config c;
    c.blocks = 8; c.pagesPerBlock = 8; c.opRatio = 0.25;
    c.slcBlocks = 2;
    c.timing    = {80, 2500, 3000};  // QLC: slow program
    c.slcTiming = {20, 150, 3000};   // SLC: fast program
    return c;
}

static void printBlocks(const Ftl& ftl) {
    const Nand& n = ftl.nand();
    for (uint32_t b = 0; b < n.numBlocks(); ++b) {
        std::printf("  B%u %s [", b, n.block(b).mode == CellMode::SLC ? "SLC" : "QLC");
        for (uint32_t p = 0; p < n.block(b).capacity; ++p) { auto s = n.block(b).pages[p]; std::printf(" %c", s == PageState::Free ? '.' : s == PageState::Valid ? 'V' : 'x'); }
        std::printf(" ] valid=%u erase=%u\n", n.block(b).validCount, n.block(b).eraseCount);
    }
}

static void tc1_first_writes() {
    std::printf("TC1: first writes\n");
    Ftl ftl(tinyConfig());
    for (uint64_t l = 0; l < 4; ++l) ftl.write(l);
    printBlocks(ftl);
    CHECK(ftl.read(2) == 2);
    CHECK(ftl.nand().block(0).validCount == 4);
    CHECK(ftl.freeBlocks() == 3);
    CHECK(ftl.stats.waf() == 1.0);
    CHECK(ftl.checkInvariants());
}

static void tc2_overwrite() {
    std::printf("TC2: overwrite (out-of-place update)\n");
    Ftl ftl(tinyConfig());
    for (uint64_t l = 0; l < 4; ++l) ftl.write(l);
    ftl.write(1);
    printBlocks(ftl);
    CHECK(ftl.read(1) == 4);                                   // moved to B1 page 0
    CHECK(ftl.nand().block(0).pages[1] == PageState::Invalid); // old copy invalid
    CHECK(ftl.nand().block(0).validCount == 3);
    CHECK(ftl.freeBlocks() == 2);
    CHECK(ftl.checkInvariants());
}

static void tc3_reads() {
    std::printf("TC3: reads\n");
    Ftl ftl(tinyConfig());
    ftl.write(1);
    const uint64_t t0 = ftl.stats.simTimeUs;
    CHECK(ftl.read(1) == 0);
    CHECK(ftl.stats.simTimeUs - t0 == 25);   // mapped read hits NAND
    CHECK(ftl.read(6) == -1);
    CHECK(ftl.stats.simTimeUs - t0 == 25);   // unmapped read costs nothing
}

static void trim_and_edges() {
    std::printf("TRIM + edge cases\n");
    Ftl ftl(tinyConfig());
    ftl.write(5);
    ftl.trim(5);
    CHECK(ftl.read(5) == -1);
    CHECK(ftl.nand().block(0).validCount == 0);
    CHECK(ftl.checkInvariants());

    bool rejected = false;
    try { ftl.write(8); } catch (const std::out_of_range&) { rejected = true; }
    CHECK(rejected);                         // LPN 8 is beyond 8-page capacity

    Nand n(1, 4);
    bool outOfOrder = false;
    try { n.program(2, 0); } catch (const std::logic_error&) { outOfOrder = true; }
    CHECK(outOfOrder);                       // must program page 0 first
}

// Builds the TC4 state from the walkthrough:
//   B0 [x x x x]  B1 [1 4 x 6]  B2 [0 2 3 5]  B3 [. . . .]   pool {B3}
static void buildTc4(Ftl& ftl) {
    for (uint64_t l : {0, 1, 2, 3}) ftl.write(l);
    ftl.write(1);
    for (uint64_t l : {4, 5, 6}) ftl.write(l);
    for (uint64_t l : {0, 2, 3, 5}) ftl.write(l);
}

static void tc4_setup() {
    std::printf("TC4: drive fills, no GC yet\n");
    Ftl ftl(tinyConfig());
    buildTc4(ftl);
    printBlocks(ftl);
    CHECK(ftl.nand().block(0).validCount == 0);
    CHECK(ftl.nand().block(1).validCount == 3);
    CHECK(ftl.freeBlocks() == 1);
    CHECK(ftl.stats.gcRuns == 0);
    CHECK(ftl.stats.waf() == 1.0);
}

static void tc5_free_victim_and_wear_leveling() {
    std::printf("TC5: GC erases a fully-invalid block, wear leveling picks B3\n");
    Ftl ftl(tinyConfig());
    buildTc4(ftl);
    ftl.write(7);
    printBlocks(ftl);
    CHECK(ftl.stats.gcRuns == 1);
    CHECK(ftl.stats.migratedPages == 0);              // B0 had nothing valid
    CHECK(ftl.nand().block(0).eraseCount == 1);
    CHECK(ftl.read(7) == 12);                         // B3 page 0, NOT B0 (erase count 1)
    CHECK(ftl.stats.waf() == 1.0);
    CHECK(ftl.checkInvariants());
}

static void tc6_migration() {
    std::printf("TC6: GC migrates a valid page (write amplification)\n");
    Ftl ftl(tinyConfig());
    buildTc4(ftl);
    ftl.write(7);
    for (uint64_t l : {0, 2, 3}) ftl.write(l);
    const uint64_t t0 = ftl.stats.simTimeUs;
    ftl.write(6);
    const uint64_t dt = ftl.stats.simTimeUs - t0;     // measure before any reads below
    printBlocks(ftl);
    CHECK(ftl.stats.gcRuns == 2);
    CHECK(ftl.stats.migratedPages == 1);              // LPN 5 moved out of B2
    CHECK(ftl.read(5) == 0);                          // ...into B0 page 0
    CHECK(ftl.read(6) == 1);                          // host write continues in B0
    CHECK(ftl.nand().block(2).eraseCount == 1);
    CHECK(ftl.stats.hostWrites == 17 && ftl.stats.nandWrites == 18);
    std::printf("  WAF = %.3f, this write took %llu us (normal write: 200 us)\n",
                ftl.stats.waf(), (unsigned long long)dt);
    CHECK(dt == 25 + 200 + 1500 + 200);               // GC read+program+erase, then host program
    CHECK(ftl.checkInvariants());
}

static void tc7_trim_avoids_copy() {
    std::printf("TC7: TRIM before GC -> nothing to migrate\n");
    Ftl ftl(tinyConfig());
    buildTc4(ftl);
    ftl.write(7);
    for (uint64_t l : {0, 2, 3}) ftl.write(l);
    ftl.trim(5);
    ftl.write(6);
    CHECK(ftl.stats.migratedPages == 0);
    CHECK(ftl.stats.waf() == 1.0);
    CHECK(ftl.read(5) == -1);
    CHECK(ftl.checkInvariants());
}

static void stress_random() {
    std::printf("Stress: random writes never run out of space\n");
    for (Config cfg : {tinyConfig(), Config{}}) {
        Ftl ftl(cfg);
        uint64_t x = 12345;                           // tiny LCG, deterministic
        for (int i = 0; i < 300000; ++i) {
            x = x * 6364136223846793005ULL + 1442695040888963407ULL;
            ftl.write((x >> 33) % ftl.logicalPages());
        }
        uint32_t minE = UINT32_MAX, maxE = 0;
        for (uint32_t b = 0; b < ftl.nand().numBlocks(); ++b) {
            minE = std::min(minE, ftl.nand().block(b).eraseCount);
            maxE = std::max(maxE, ftl.nand().block(b).eraseCount);
        }
        std::printf("  %u blocks: WAF %.2f, GC runs %llu, erase count min/max %u/%u\n",
                    cfg.blocks, ftl.stats.waf(), (unsigned long long)ftl.stats.gcRuns, minE, maxE);
        CHECK(ftl.stats.waf() > 1.0);
        CHECK(ftl.checkInvariants());
    }
}


static void tcS0_nand_slc_mode() {
    std::printf("TC-S0: NAND SLC mode (given, should already pass)\n");
    Nand n(1, 8);
    n.setMode(0, CellMode::SLC);
    CHECK(n.block(0).capacity == 2);
    n.program(0, 1); n.program(1, 2);
    bool rejected = false;
    try { n.program(2, 3); } catch (const std::logic_error&) { rejected = true; }
    CHECK(rejected);                                  // SLC block holds only 2 of its 8 pages
}

static void tcS1_write_lands_in_slc() {
    std::printf("TC-S1: a write lands in SLC and costs 150 us\n");
    Ftl ftl(slcConfig());
    CHECK(ftl.logicalPages() == 36);                  // QLC pages only
    CHECK(ftl.freeSlcBlocks() == 2 && ftl.freeBlocks() == 6);
    CHECK(ftl.nand().block(0).mode == CellMode::SLC && ftl.nand().block(2).mode == CellMode::QLC);
    const uint64_t t0 = ftl.stats.simTimeUs;
    ftl.write(0);
    CHECK(ftl.stats.simTimeUs - t0 == 150);
    CHECK(ftl.read(0) == 0);                          // B0 page 0
    CHECK(ftl.stats.slcWrites == 1 && ftl.stats.qlcWrites == 0);
    CHECK(ftl.freeSlcBlocks() == 1);
    CHECK(ftl.checkInvariants());
}

static void tcS2_cliff() {
    std::printf("TC-S2: SLC full -> direct-to-QLC write costs 2500 us (the cliff)\n");
    Ftl ftl(slcConfig());
    for (uint64_t l = 0; l < 4; ++l) {                // 4 SLC pages: all fast
        const uint64_t t0 = ftl.stats.simTimeUs;
        ftl.write(l);
        CHECK(ftl.stats.simTimeUs - t0 == 150);
    }
    CHECK(ftl.read(3) == 9);                          // B1 page 1: second SLC block, last SLC page
    CHECK(ftl.freeSlcBlocks() == 0 && ftl.fullSlcBlocks() == 2);
    uint64_t t0 = ftl.stats.simTimeUs;
    ftl.write(4);                                     // cache full
    CHECK(ftl.stats.simTimeUs - t0 == 2500);
    CHECK(ftl.read(4) / 8 >= 2);                      // landed in a QLC block
    t0 = ftl.stats.simTimeUs;
    ftl.write(0);                                     // overwrite of cached data also goes to QLC now
    CHECK(ftl.stats.simTimeUs - t0 == 2500);
    CHECK(ftl.nand().block(0).pages[0] == PageState::Invalid);
    CHECK(ftl.stats.slcWrites == 4 && ftl.stats.qlcWrites == 2 && ftl.stats.directQlcWrites == 2);
    printBlocks(ftl);
    CHECK(ftl.checkInvariants());
}

static void tcS3_invariants_both_regions() {
    std::printf("TC-S3: random writes across both regions; GC never touches SLC\n");
    for (Config cfg : {slcConfig(), Config{}}) {
        Ftl ftl(cfg);
        uint64_t x = 777;
        for (int i = 0; i < 100000; ++i) {
            x = x * 6364136223846793005ULL + 1442695040888963407ULL;
            ftl.write((x >> 33) % ftl.logicalPages());
        }
        uint32_t slcErases = 0;
        for (uint32_t b = 0; b < cfg.slcBlocks; ++b) slcErases += ftl.nand().block(b).eraseCount;
        std::printf("  %u blocks (%u SLC): WAF %.2f, slc %llu, qlc %llu, direct %llu, GC runs %llu\n",
                    cfg.blocks, cfg.slcBlocks, ftl.stats.waf(),
                    (unsigned long long)ftl.stats.slcWrites, (unsigned long long)ftl.stats.qlcWrites,
                    (unsigned long long)ftl.stats.directQlcWrites, (unsigned long long)ftl.stats.gcRuns);
        CHECK(slcErases == 0);                        // no folding yet, so SLC blocks are never erased
        CHECK(ftl.stats.slcWrites == uint64_t(cfg.slcBlocks) * (cfg.pagesPerBlock / 4));
        CHECK(ftl.stats.slcWrites + ftl.stats.qlcWrites == ftl.stats.nandWrites);
        CHECK(ftl.checkInvariants());
    }
}

static void tcS4_fold() {
    std::printf("TC-S4: folding moves only valid pages, oldest SLC block first\n");
    Ftl ftl(slcConfig());
    for (uint64_t l = 0; l < 4; ++l) ftl.write(l);    // SLC: B0 [0 1]  B1 [2 3]
    ftl.write(1);                                      // cache full -> QLC B2 page 0; B0 page 1 invalid
    uint64_t t0 = ftl.stats.simTimeUs;
    ftl.idle(1);                                       // any budget starts one fold, which runs to completion
    const uint64_t dt = ftl.stats.simTimeUs - t0;      // measure before any reads below
    CHECK(dt == 1 * (20 + 2500) + 3000);               // 1 valid page (SLC read + QLC program) + SLC erase
    CHECK(ftl.stats.folds == 1);
    CHECK(ftl.nand().block(0).eraseCount == 1);        // FIFO: B0 (filled first) is folded first
    CHECK(ftl.nand().block(1).eraseCount == 0);
    CHECK(ftl.read(0) == 17);                          // LPN 0 moved to QLC B2 page 1
    CHECK(ftl.stats.absorbedPages == 1);               // old copy of LPN 1 skipped, never written to QLC
    t0 = ftl.stats.simTimeUs;
    ftl.idle(100000);                                  // plenty of time: fold the rest
    CHECK(ftl.stats.simTimeUs - t0 == 100000);         // idle always advances the clock by at least `us`
    CHECK(ftl.stats.folds == 2 && ftl.stats.foldedPages == 3);
    CHECK(ftl.read(2) == 18 && ftl.read(3) == 19 && ftl.read(1) == 16);
    CHECK(ftl.freeSlcBlocks() == 2 && ftl.fullSlcBlocks() == 0);
    CHECK(ftl.stats.hostWrites == 5 && ftl.stats.slcWrites == 4 && ftl.stats.qlcWrites == 4);
    printBlocks(ftl);
    CHECK(ftl.checkInvariants());
}

static void tcS5_absorption() {
    std::printf("TC-S5: a page overwritten while in SLC never reaches QLC\n");
    Ftl ftl(slcConfig());
    ftl.write(0); ftl.write(1);                        // B0 [0 1]
    ftl.write(0); ftl.write(1);                        // hot data: rewritten into B1, B0 is now all invalid
    const uint64_t t0 = ftl.stats.simTimeUs;
    ftl.idle(1);                                       // fold B0
    CHECK(ftl.stats.simTimeUs - t0 == 3000);           // nothing to move: just the SLC erase
    CHECK(ftl.stats.qlcWrites == 0);                   // the first copies were absorbed by the cache
    CHECK(ftl.stats.absorbedPages == 2);
    ftl.idle(100000);                                  // fold B1: only the latest copies go to QLC
    CHECK(ftl.stats.qlcWrites == 2 && ftl.stats.hostWrites == 4);
    CHECK(ftl.stats.qlcPerHost() < 1.0);               // 0.5: half the host writes never cost QLC wear
    CHECK(ftl.checkInvariants());
}

static void tcS6_cache_recovers() {
    std::printf("TC-S6: after idle the cache is empty and the next burst is fast again\n");
    Ftl ftl(slcConfig());
    for (uint64_t l = 0; l < 5; ++l) ftl.write(l);    // 4 fast + 1 cliff
    ftl.idle(100000);                                  // drain both SLC blocks (B1 was the SLC active block)
    for (uint64_t l = 10; l < 14; ++l) {
        const uint64_t t0 = ftl.stats.simTimeUs;
        ftl.write(l);
        CHECK(ftl.stats.simTimeUs - t0 == 150);        // fast again
    }
    CHECK(ftl.freeSlcBlocks() == 0 && ftl.fullSlcBlocks() == 2);  // each SLC block used once, not twice
    const uint64_t t0 = ftl.stats.simTimeUs;
    ftl.write(14);
    CHECK(ftl.stats.simTimeUs - t0 == 2500);           // and the cliff comes back once it is full
    CHECK(ftl.checkInvariants());
}

static void tcS7_bursts_with_idle() {
    std::printf("TC-S7: bursts smaller than the cache + idle gaps never hit the cliff\n");
    for (bool withIdle : {false, true}) {
        Ftl ftl(Config{});                             // 16 SLC blocks x 16 pages = 256 SLC pages
        uint64_t x = 4242;
        for (int burst = 0; burst < 500; ++burst) {
            for (int i = 0; i < 200; ++i) {            // 200 writes per burst < 256-page cache
                x = x * 6364136223846793005ULL + 1442695040888963407ULL;
                ftl.write((x >> 33) % ftl.logicalPages());
            }
            if (withIdle) ftl.idle(500000);              // 0.5 s idle: enough to fold the burst, including QLC GC it triggers
        }
        std::printf("  idle=%s: direct-to-QLC %llu, folds %llu, absorbed %llu, QLC writes/host write %.2f, WAF %.2f\n",
                    withIdle ? "yes" : "no ", (unsigned long long)ftl.stats.directQlcWrites,
                    (unsigned long long)ftl.stats.folds, (unsigned long long)ftl.stats.absorbedPages,
                    ftl.stats.qlcPerHost(), ftl.stats.waf());
        if (withIdle) CHECK(ftl.stats.directQlcWrites == 0 && ftl.stats.folds > 0);
        else          CHECK(ftl.stats.directQlcWrites > 0 && ftl.stats.folds == 0);
        CHECK(ftl.stats.slcWrites + ftl.stats.qlcWrites == ftl.stats.nandWrites);
        CHECK(ftl.checkInvariants());
    }
}

// ---------------------------------------------------------------------------
// NVMe front end (hour 4.75-5.5)
// ---------------------------------------------------------------------------
static NvmeCompletion submitAndRun(NvmeController& ctrl, NvmeCommand cmd) {
    ctrl.submit(cmd);
    ctrl.process(1);
    NvmeCompletion c{0xFFFF, 0xFFFF, 0};
    ctrl.popCompletion(c);
    return c;
}

static void tcN1_multi_block_write() {
    std::printf("TC-N1: Write with nlb=3 writes 4 pages; completion echoes the cid\n");
    Ftl ftl(slcConfig());
    NvmeController ctrl(ftl);
    ctrl.submit({7, NvmeOpcode::Write, 10, 3});        // LBAs 10..13 (nlb is 0-based)
    CHECK(ctrl.sqDepth() == 1 && ctrl.cqDepth() == 0); // queued, not run yet
    CHECK(ctrl.process(8) == 1);                       // doorbell: device runs what's there
    CHECK(ctrl.sqDepth() == 0 && ctrl.cqDepth() == 1);
    NvmeCompletion c{};
    CHECK(ctrl.popCompletion(c));
    CHECK(c.cid == 7 && c.status == NvmeStatus::Success);
    CHECK(c.latencyUs == 4 * 150);                     // 4 pages, all into SLC
    CHECK(ftl.stats.hostWrites == 4);
    CHECK(ftl.read(10) >= 0 && ftl.read(13) >= 0 && ftl.read(14) == -1);
    CHECK(!ctrl.popCompletion(c));                     // CQ is empty now

    for (uint16_t id = 1; id <= 3; ++id) ctrl.submit({id, NvmeOpcode::Read, id, 0});
    CHECK(ctrl.process(2) == 2);                       // maxCommands is respected
    CHECK(ctrl.sqDepth() == 1 && ctrl.cqDepth() == 2);
    CHECK(ctrl.process(8) == 1);
    for (uint16_t id = 1; id <= 3; ++id) { CHECK(ctrl.popCompletion(c)); CHECK(c.cid == id); }  // FIFO order
}

static void tcN2_errors_are_statuses() {
    std::printf("TC-N2: bad commands return an error status, change nothing, never throw\n");
    Ftl ftl(slcConfig());                              // 36 logical pages: LBAs 0..35
    NvmeController ctrl(ftl);
    bool threw = false;
    NvmeCompletion c{};
    try {
        c = submitAndRun(ctrl, {1, NvmeOpcode::Write, 34, 3});          // 34..37: runs off the end
        CHECK(c.cid == 1 && c.status == NvmeStatus::LbaOutOfRange);
        CHECK(c.latencyUs == 0);
        CHECK(ftl.stats.hostWrites == 0);              // all-or-nothing: 34 and 35 NOT written
        c = submitAndRun(ctrl, {2, NvmeOpcode::Read, 1000000000000ULL, 0});  // way out of range
        CHECK(c.status == NvmeStatus::LbaOutOfRange);
        c = submitAndRun(ctrl, {3, NvmeOpcode(0x7F), 0, 0});            // opcode we don't support
        CHECK(c.cid == 3 && c.status == NvmeStatus::InvalidOpcode);
        c = submitAndRun(ctrl, {4, NvmeOpcode::Write, 35, 0});          // last valid LBA is fine
        CHECK(c.status == NvmeStatus::Success);
    } catch (...) { threw = true; }
    CHECK(!threw);
    CHECK(ftl.stats.hostWrites == 1 && ftl.read(34) == -1);
    CHECK(ftl.checkInvariants());
}

static void tcN3_trim_then_read() {
    std::printf("TC-N3: Dataset Management (deallocate) then Read: the LBA reads as unmapped\n");
    Ftl ftl(slcConfig());
    NvmeController ctrl(ftl);
    CHECK(submitAndRun(ctrl, {1, NvmeOpcode::Write, 5, 1}).status == NvmeStatus::Success);  // LBAs 5, 6
    const NvmeCompletion r1 = submitAndRun(ctrl, {2, NvmeOpcode::Read, 5, 0});
    CHECK(r1.status == NvmeStatus::Success && r1.latencyUs == 80);      // mapped read hits NAND
    CHECK(submitAndRun(ctrl, {3, NvmeOpcode::DatasetMgmt, 5, 0}).status == NvmeStatus::Success);
    const NvmeCompletion r2 = submitAndRun(ctrl, {4, NvmeOpcode::Read, 5, 0});
    CHECK(r2.status == NvmeStatus::Success && r2.latencyUs == 0);       // unmapped: no NAND access
    CHECK(ftl.read(5) == -1 && ftl.read(6) >= 0);                       // only LBA 5 was deallocated
    CHECK(ftl.checkInvariants());
}

static void tcN4_gc_latency_spike() {
    std::printf("TC-N4: the command that triggers GC has a much higher completion latency\n");
    Ftl ftl(tinyConfig());                             // same drive and sequence as TC6
    NvmeController ctrl(ftl);
    const uint64_t seq[] = {0,1,2,3, 1, 4,5,6, 0,2,3,5, 7, 0,2,3, 6};
    uint16_t cid = 0;
    for (uint64_t lba : seq) ctrl.submit({cid++, NvmeOpcode::Write, lba, 0});
    CHECK(ctrl.process(100) == 17);
    NvmeCompletion c{};
    uint64_t maxLat = 0; uint16_t slowCid = 0;
    while (ctrl.popCompletion(c)) {
        CHECK(c.status == NvmeStatus::Success);
        if (c.latencyUs > maxLat) { maxLat = c.latencyUs; slowCid = c.cid; }
        if (c.cid == 15) CHECK(c.latencyUs == 200);    // the neighbor before it: a normal write
    }
    std::printf("  slowest completion: cid %u, %llu us (normal: 200 us)\n", slowCid, (unsigned long long)maxLat);
    CHECK(slowCid == 16 && maxLat == 1925);            // GC: read + program + erase, then the write
    CHECK(ftl.checkInvariants());
}

// ---------------------------------------------------------------------------
// Workloads (hour 4.75-5.5, second half)
// ---------------------------------------------------------------------------
static void tcW1_patterns() {
    std::printf("TC-W1: sequential wraps, uniform stays in range, hot/cold hits the hot set ~80%%\n");
    WorkloadConfig wc;
    wc.pattern = Pattern::Sequential;
    Workload seq(wc, 5);
    const uint64_t expect[] = {0, 1, 2, 3, 4, 0, 1};
    for (uint64_t e : expect) CHECK(seq.nextLba() == e);

    wc.pattern = Pattern::UniformRandom;
    Workload uni(wc, 100);
    bool inRange = true, sawLow = false, sawHigh = false;
    for (int i = 0; i < 10000; ++i) {
        const uint64_t l = uni.nextLba();
        inRange = inRange && l < 100; sawLow = sawLow || l < 10; sawHigh = sawHigh || l >= 90;
    }
    CHECK(inRange && sawLow && sawHigh);                // spread over the whole drive

    wc.pattern = Pattern::HotCold; wc.hotFraction = 0.2; wc.hotProbability = 0.8;
    Workload hc(wc, 1000);                             // hot set = LBAs 0..199
    int hot = 0; bool hcRange = true, sawCold = false;
    for (int i = 0; i < 100000; ++i) {
        const uint64_t l = hc.nextLba();
        hcRange = hcRange && l < 1000;
        if (l < 200) ++hot; else sawCold = true;
    }
    std::printf("  hot/cold: %.1f%% of writes went to the hot 20%%\n", hot / 1000.0);
    CHECK(hcRange && sawCold);
    CHECK(hot > 78000 && hot < 82000);                 // about 80%
}

static void tcW2_experiment_loop() {
    std::printf("TC-W2: runExperiment measures every command\n");
    Config d = slcConfig();
    WorkloadConfig wc;
    wc.pattern = Pattern::Sequential; wc.bursts = 3; wc.burstCommands = 4; wc.precondition = false;
    ExperimentResult r = runExperiment(d, wc);         // 3 bursts x 4 writes, no idle
    CHECK(r.hostWrites == 12 && r.latenciesUs.size() == 12);
    if (r.latenciesUs.size() == 12) {                  // only index if the loop recorded everything
        CHECK(r.latenciesUs[0] == 150 && r.latenciesUs[3] == 150);   // first 4 fill the 4-page SLC cache
        CHECK(r.latenciesUs[4] == 2500);               // 5th write: the cliff
    }
    CHECK(r.slowCommands == 8 && r.maxLatencyUs == 2500);
    wc.idleUs = 1000000;                               // now idle 1 s after every burst
    r = runExperiment(d, wc);
    CHECK(r.slowCommands == 0 && r.folds == 6);        // 2 SLC blocks folded after each of the 3 bursts
    CHECK(r.avgLatencyUs == 150);
}

// ---------------------------------------------------------------------------
// Step 1: geometry + parallelism
// ---------------------------------------------------------------------------
// 2 channels x 2 dies = 4 dies, 16 blocks x 4 pages (4 blocks per die), no SLC
static Config geoConfig(uint32_t channels, uint32_t diesPerChannel) {
    Config c;
    c.blocks = 16; c.pagesPerBlock = 4; c.opRatio = 0.25; c.slcBlocks = 0;
    c.channels = channels; c.diesPerChannel = diesPerChannel; c.planesPerDie = 2;
    return c;
}

static void tcG1_geometry_decode() {
    std::printf("TC-G1: blocks interleave across dies, dies across channels\n");
    Ftl ftl(geoConfig(2, 2));
    CHECK(ftl.numDies() == 4);
    CHECK(ftl.dieOf(0) == 0 && ftl.dieOf(1) == 1 && ftl.dieOf(5) == 1 && ftl.dieOf(15) == 3);
    CHECK(ftl.channelOf(0) == 0 && ftl.channelOf(1) == 1 && ftl.channelOf(2) == 0 && ftl.channelOf(3) == 1);
    const PhysAddr a = ftl.decode(6 * 4 + 2);          // block 6, page 2
    CHECK(a.block == 6 && a.page == 2);
    CHECK(a.die == 2 && a.channel == 0);
    CHECK(a.plane == 1);                               // 2nd block on die 2 -> plane 1
    bool rejected = false;
    Config bad = geoConfig(2, 2); bad.blocks = 18;     // 18 blocks don't split evenly over 4 dies
    try { Ftl x(bad); } catch (const std::invalid_argument&) { rejected = true; }
    CHECK(rejected);
}

static void tcG2_slc_spread() {
    std::printf("TC-G2: the SLC cache is spread over every die\n");
    Config c = geoConfig(2, 2);
    c.blocks = 32; c.pagesPerBlock = 8; c.slcBlocks = 4;
    Ftl ftl(c);
    for (uint32_t b = 0; b < 4; ++b) {
        CHECK(ftl.nand().block(b).mode == CellMode::SLC);
        CHECK(ftl.dieOf(b) == b);                      // SLC blocks 0..3 sit on dies 0..3
    }
    for (uint64_t l = 0; l < 4; ++l) ftl.write(l);     // 4 writes: one per die, all SLC
    for (uint64_t l = 0; l < 4; ++l) CHECK(ftl.decode(uint64_t(ftl.read(l))).die == l);
    CHECK(ftl.stats.slcWrites == 4);
}

static void tcG3_striping() {
    std::printf("TC-G3: consecutive writes stripe round-robin across dies\n");
    Ftl ftl(geoConfig(2, 2));
    for (uint64_t l = 0; l < 8; ++l) ftl.write(l);
    for (uint64_t l = 0; l < 8; ++l) CHECK(ftl.decode(uint64_t(ftl.read(l))).die == l % 4);
    for (uint32_t d = 0; d < 4; ++d) CHECK(ftl.activeBlock(d) >= 0 && ftl.dieOf(uint32_t(ftl.activeBlock(d))) == d);
    CHECK(ftl.checkInvariants());
}

static void tcG4_per_die_gc() {
    std::printf("TC-G4: GC and wear leveling stay inside each die\n");
    Config c; c.slcBlocks = 16; c.channels = 2; c.diesPerChannel = 4;   // 8 dies, 32 blocks each
    Ftl ftl(c);
    std::vector<int64_t> dieAtWrite(ftl.logicalPages(), -1);   // which die each LBA was last written to
    uint64_t x = 99, wrongDie = 0;
    for (int i = 0; i < 200000; ++i) {
        x = x * 6364136223846793005ULL + 1442695040888963407ULL;
        const uint64_t l = (x >> 33) % ftl.logicalPages();
        ftl.write(l);
        dieAtWrite[l] = ftl.decode(uint64_t(ftl.read(l))).die;
        if (dieAtWrite[l] != i % 8) ++wrongDie;                // striping: write i goes to die i % 8
        if (i % 5000 == 4999) ftl.idle(10000000);
    }
    CHECK(wrongDie == 0);
    CHECK(ftl.checkInvariants());
    uint64_t moved = 0;                                        // GC and folds must never move data to another die
    for (uint64_t l = 0; l < ftl.logicalPages(); ++l)
        if (dieAtWrite[l] >= 0 && int64_t(ftl.decode(uint64_t(ftl.read(l))).die) != dieAtWrite[l]) ++moved;
    CHECK(moved == 0);
    for (uint32_t d = 0; d < ftl.numDies(); ++d) {
        CHECK(ftl.activeBlock(d) < 0 || ftl.dieOf(uint32_t(ftl.activeBlock(d))) == d);
        uint32_t erases = 0;
        for (uint32_t b = d; b < c.blocks; b += ftl.numDies()) erases += ftl.nand().block(b).eraseCount;
        CHECK(erases > 0);                             // every die did its share of GC
    }
    std::printf("  8 dies: WAF %.2f, GC runs %llu, folds %llu\n", ftl.stats.waf(),
                (unsigned long long)ftl.stats.gcRuns, (unsigned long long)ftl.stats.folds);
}

static uint64_t makespanFor(uint32_t channels, uint32_t diesPerChannel, uint32_t xferUs) {
    Config c; c.slcBlocks = 0; c.channels = channels; c.diesPerChannel = diesPerChannel;
    c.timing = {80, 2500, 3000}; c.channelXferUs = xferUs;
    Ftl ftl(c);
    for (uint64_t l = 0; l < 1024; ++l) ftl.write(l);  // 1024 sequential writes, fresh drive (no GC)
    return ftl.makespanUs();
}

static void tcG5_parallel_speedup() {
    std::printf("TC-G5: more dies -> more parallel writes, until a channel saturates\n");
    const uint64_t t1 = makespanFor(1, 1, 10), t4 = makespanFor(2, 2, 10), t8 = makespanFor(2, 4, 10);
    std::printf("  1 die %llu us, 4 dies %llu us (%.1fx), 8 dies %llu us (%.1fx)\n",
                (unsigned long long)t1, (unsigned long long)t4, double(t1) / t4,
                (unsigned long long)t8, double(t1) / t8);
    CHECK(t1 == 1024 * (10 + 2500));                   // one die does everything, one after another
    CHECK(t4 * 4 == t1 && t8 * 8 == t1);               // perfect striping: each die does 1/N of the work
    // a slow channel shared by 8 dies becomes the bottleneck
    Config c; c.slcBlocks = 0; c.channels = 1; c.diesPerChannel = 8; c.timing = {80, 2500, 3000}; c.channelXferUs = 500;
    Ftl ftl(c);
    for (uint64_t l = 0; l < 1024; ++l) ftl.write(l);
    std::printf("  1 channel x 8 dies, 500 us transfers: channel busy %llu us, busiest die %llu us\n",
                (unsigned long long)ftl.channelBusyUs(0), (unsigned long long)ftl.dieBusyUs(0));
    CHECK(ftl.makespanUs() == ftl.channelBusyUs(0));   // channel-bound, not die-bound
    CHECK(ftl.channelBusyUs(0) == 1024 * 500);
}

// ---------------------------------------------------------------------------
// Step 2: event clock + queue depth
// ---------------------------------------------------------------------------
static Config qdConfig(uint32_t channels, uint32_t diesPerChannel) {
    Config c; c.slcBlocks = 0; c.channels = channels; c.diesPerChannel = diesPerChannel;
    c.timing = {80, 2500, 3000}; c.channelXferUs = 10;
    return c;
}
static WorkloadConfig seqFresh() { WorkloadConfig w; w.pattern = Pattern::Sequential; w.precondition = false; return w; }

static void tcE1_die_and_channel_waits() {
    std::printf("TC-E1: a command waits for a busy channel and a busy die\n");
    Config c = qdConfig(1, 2); c.channelXferUs = 100;        // 2 dies share ONE channel
    Ftl ftl(c);
    ftl.setNow(0); ftl.write(0);                              // die 0: bus 0-100, program 100-2600
    CHECK(ftl.lastDoneUs() == 2600);
    ftl.setNow(0); ftl.write(1);                              // die 1: waits for the bus (100-200), program 200-2700
    CHECK(ftl.lastDoneUs() == 2700);
    ftl.setNow(0); ftl.write(2);                              // die 0 again: bus 200-300, but die 0 is busy until 2600
    CHECK(ftl.lastDoneUs() == 2600 + 2500);
    ftl.setNow(10000); ftl.read(0);                           // read: die reads 10000-10080, then bus 10080-10180
    CHECK(ftl.lastDoneUs() == 10180);
    ftl.setNow(20000); ftl.read(500);                         // never written: no NAND access
    CHECK(ftl.lastDoneUs() == 20000);
}

static void tcE2_percentile() {
    std::printf("TC-E2: percentiles (nearest rank)\n");
    std::vector<uint64_t> v;
    for (uint64_t i = 100; i >= 1; --i) v.push_back(i);       // 100 .. 1, unsorted on purpose
    CHECK(percentile(v, 50) == 50);
    CHECK(percentile(v, 99) == 99);
    CHECK(percentile(v, 100) == 100);
    CHECK(percentile({7}, 99) == 7);
    CHECK(percentile({}, 50) == 0);
}

static void tcE3_qd1_no_parallelism() {
    std::printf("TC-E3: at queue depth 1, 4 dies are no faster than 1\n");
    const QdResult one = runQueueDepth(qdConfig(1, 1), seqFresh(), 1, 2000);
    const QdResult four = runQueueDepth(qdConfig(2, 2), seqFresh(), 1, 2000);
    std::printf("  QD1: 1 die %.0f IOPS, 4 dies %.0f IOPS, latency %.0f us\n", one.iops, four.iops, four.avgLatencyUs);
    CHECK(one.p50Us == 2510 && one.maxUs == 2510);           // every write: 10 us transfer + 2500 us program
    CHECK(four.iops == one.iops);                             // only one command in flight -> only one die busy
}

static void tcE4_qd_fills_dies() {
    std::printf("TC-E4: queue depth = number of dies -> full speed, same latency\n");
    const QdResult q1 = runQueueDepth(qdConfig(2, 2), seqFresh(), 1, 2000);
    const QdResult q4 = runQueueDepth(qdConfig(2, 2), seqFresh(), 4, 2000);
    const QdResult q16 = runQueueDepth(qdConfig(2, 2), seqFresh(), 16, 2000);
    std::printf("  4 dies: QD1 %.0f, QD4 %.0f, QD16 %.0f IOPS; p50 %llu / %llu / %llu us\n", q1.iops, q4.iops, q16.iops,
                (unsigned long long)q1.p50Us, (unsigned long long)q4.p50Us, (unsigned long long)q16.p50Us);
    CHECK(q4.iops > 3.9 * q1.iops);                           // 4 dies busy at once
    CHECK(q4.p50Us == 2510);                                  // ...and nobody waited
    CHECK(q16.iops < 1.01 * q4.iops);                         // more QD can't beat 4 busy dies
    CHECK(q16.p50Us == 4 * 2500);                             // the extra commands just queue (each waits 3 programs)
    for (const QdResult* r : {&q1, &q4, &q16}) {              // Little's law: latency x throughput = queue depth
        const double inFlight = r->avgLatencyUs * r->iops / 1e6;
        const double qd = r == &q1 ? 1 : r == &q4 ? 4 : 16;
        CHECK(inFlight > 0.98 * qd && inFlight < 1.02 * qd);
    }
}

static void tcE5_gc_tail_latency() {
    std::printf("TC-E5: GC on a die makes the host commands behind it wait (tail latency)\n");
    WorkloadConfig wl; wl.pattern = Pattern::UniformRandom; wl.precondition = true;
    const QdResult r = runQueueDepth(qdConfig(2, 2), wl, 1, 20000);
    std::printf("  random writes, full drive: p50 %llu us, p99 %llu us, max %llu us, %llu GC runs\n",
                (unsigned long long)r.p50Us, (unsigned long long)r.p99Us, (unsigned long long)r.maxUs,
                (unsigned long long)r.gcRuns);
    CHECK(r.gcRuns > 0);
    CHECK(r.p50Us == 2510);                                   // most writes never meet a GC
    CHECK(r.p99Us > 20 * r.p50Us);                            // the unlucky 1% wait for a whole GC
    CHECK(r.maxUs >= 3000);                                   // a GC always includes an erase
}

// ---------------------------------------------------------------------------
// Step 3: indirection unit (IU) + read-modify-write
// ---------------------------------------------------------------------------
static Config iuConfig(uint32_t lu) {   // 16 blocks x 4 pages, no SLC, 16 KB IU when lu = 4
    Config c; c.blocks = 16; c.pagesPerBlock = 4; c.opRatio = 0.25; c.slcBlocks = 0; c.luPerIu = lu;
    return c;
}
static void runCmd(NvmeController& ctrl, NvmeCommand cmd) {
    ctrl.submit(cmd); ctrl.process(1);
    NvmeCompletion d{}; while (ctrl.popCompletion(d)) CHECK(d.status == NvmeStatus::Success);
}

static void tcI1_iu_mapping() {
    std::printf("TC-I1: 4 LBAs share one map entry (16 KB IU)\n");
    Ftl ftl(iuConfig(4));
    CHECK(ftl.logicalPages() == ftl.mapEntries() * 4);
    ftl.write(0);
    ftl.write(1);                                          // same IU as LBA 0
    uint32_t validPages = 0;
    for (uint32_t b = 0; b < 16; ++b) validPages += ftl.nand().block(b).validCount;
    CHECK(validPages == 1);                                // one IU = one page: LBA 0's copy was replaced
    CHECK(ftl.mapEntries() * 4 == ftl.logicalPages() && ftl.mapEntries() == 48);
    CHECK(ftl.ppnOf(0) == ftl.ppnOf(1) && ftl.ppnOf(1) == ftl.ppnOf(3));
    CHECK(ftl.read(2) == ftl.ppnOf(0));
    ftl.write(4);                                          // next IU
    CHECK(ftl.ppnOf(4) >= 0 && ftl.ppnOf(4) != ftl.ppnOf(0));
    CHECK(ftl.checkInvariants());
}

static void tcI2_read_modify_write() {
    std::printf("TC-I2: a partial write into a mapped IU reads it first (RMW)\n");
    Ftl ftl(iuConfig(4));
    ftl.write(0);                                          // IU 0 was empty: nothing to read
    CHECK(ftl.stats.rmwReads == 0);
    const int64_t first = ftl.ppnOf(0);
    ftl.write(1);                                          // IU 0 holds data: read, merge, rewrite all 16 KB
    CHECK(ftl.stats.rmwReads == 1);
    CHECK(ftl.stats.hostWrites == 2 && ftl.stats.nandWrites == 2);
    CHECK(ftl.nand().block(uint32_t(first / 4)).pages[uint32_t(first % 4)] == PageState::Invalid);
    ftl.write(0, 4);                                       // a whole IU: nothing to merge, no read
    CHECK(ftl.stats.rmwReads == 1);
    CHECK(ftl.stats.hostWrites == 6 && ftl.stats.nandWrites == 3);
    bool threw = false;
    try { ftl.write(2, 4); } catch (const std::invalid_argument&) { threw = true; }   // LBAs 2..5 span 2 IUs
    CHECK(threw);
    CHECK(ftl.checkInvariants());
}

static void tcI3_nvme_splits_at_iu() {
    std::printf("TC-I3: NVMe splits a command at IU boundaries\n");
    Ftl ftl(iuConfig(4));
    NvmeController ctrl(ftl);
    runCmd(ctrl, {1, NvmeOpcode::Write, 2, 5});            // LBAs 2..7: half of IU 0, all of IU 1
    CHECK(ftl.stats.nandWrites == 2 && ftl.stats.rmwReads == 0 && ftl.stats.hostWrites == 6);
    runCmd(ctrl, {2, NvmeOpcode::Write, 2, 5});            // again: IU 0 is mapped now -> RMW; IU 1 full -> none
    CHECK(ftl.stats.nandWrites == 4 && ftl.stats.rmwReads == 1);
    runCmd(ctrl, {3, NvmeOpcode::Write, 8, 3});            // an aligned 16 KB write: one page, no read
    CHECK(ftl.stats.nandWrites == 5 && ftl.stats.rmwReads == 1);
    CHECK(ftl.checkInvariants());
}

static void tcI4_trim_whole_ius() {
    std::printf("TC-I4: TRIM only unmaps IUs it fully covers\n");
    Ftl ftl(iuConfig(4));
    NvmeController ctrl(ftl);
    ftl.write(0, 4); ftl.write(4, 4);
    ftl.trim(0, 2);                                        // half of IU 0: the other half still has data
    CHECK(ftl.ppnOf(0) >= 0);
    runCmd(ctrl, {1, NvmeOpcode::DatasetMgmt, 2, 5});      // LBAs 2..7: half of IU 0, all of IU 1
    CHECK(ftl.ppnOf(0) >= 0);
    for (uint64_t l = 4; l < 8; ++l) CHECK(ftl.ppnOf(l) == -1);
    ftl.trim(0, 4);
    CHECK(ftl.ppnOf(0) == -1 && ftl.ppnOf(3) == -1);
    CHECK(ftl.checkInvariants());
}

static void tcI5_rmw_latency() {
    std::printf("TC-I5: the RMW read adds latency (event clock)\n");
    Config c = iuConfig(4); c.timing = {80, 2500, 3000}; c.channelXferUs = 10;
    Ftl ftl(c);
    ftl.setNow(0); ftl.write(0);                           // empty IU: 10 transfer + 2500 program
    CHECK(ftl.lastDoneUs() == 2510);
    ftl.setNow(10000); ftl.write(1);                       // read 80 + back 10, then transfer 10 + program 2500
    CHECK(ftl.lastDoneUs() == 10000 + 80 + 10 + 10 + 2500);
    ftl.setNow(20000); ftl.write(4, 4);                    // full IU: no read
    CHECK(ftl.lastDoneUs() == 20000 + 10 + 2500);
}

// same LBA capacity for every IU size: bigger IU -> fewer, bigger pages
static Config iuDrive(uint32_t lu) { Config c; c.blocks = 1024 / lu; c.slcBlocks = 0; c.luPerIu = lu; return c; }
struct IuRun { double byteWaf, rmwPerHost; uint64_t mapEntries; };
static IuRun iuRun(uint32_t lu, bool random4k, uint64_t commands) {
    Ftl ftl(iuDrive(lu));
    NvmeController ctrl(ftl);
    const uint64_t n = ftl.logicalPages() / 4 * 4;
    for (uint64_t l = 0; l < n; l += 4) runCmd(ctrl, {0, NvmeOpcode::Write, l, 3});   // fill with 16 KB writes
    ftl.stats = Stats{};
    Rng rng(7);
    for (uint64_t i = 0; i < commands; ++i)
        runCmd(ctrl, random4k ? NvmeCommand{0, NvmeOpcode::Write, rng.below(n), 0}
                              : NvmeCommand{0, NvmeOpcode::Write, (i * 4) % n, 3});
    const Stats& s = ftl.stats;
    return {double(s.nandWrites) * lu / double(s.hostWrites), double(s.rmwReads) / double(s.hostWrites), ftl.mapEntries()};
}

static void tcI6_iu_tradeoff() {
    std::printf("TC-I6: a 16 KB IU: 4x smaller map, free for 16 KB writes, costly for 4 KB random\n");
    const IuRun r1 = iuRun(1, true, 50000), r4 = iuRun(4, true, 50000), s4 = iuRun(4, false, 20000);
    std::printf("  map entries %llu -> %llu; 4 KB random: %.2f -> %.2f NAND bytes per host byte; 16 KB aligned: %.2f\n",
                (unsigned long long)r1.mapEntries, (unsigned long long)r4.mapEntries, r1.byteWaf, r4.byteWaf, s4.byteWaf);
    CHECK(r1.mapEntries == 4 * r4.mapEntries);
    CHECK(r1.rmwPerHost == 0 && r4.rmwPerHost > 0.99);    // every 4 KB write into a 16 KB IU needs a read
    CHECK(r4.byteWaf > 3.5 * r1.byteWaf);                  // ...and rewrites 16 KB
    CHECK(s4.byteWaf < 1.01 && s4.rmwPerHost == 0);        // aligned 16 KB writes: no penalty at all
}

// ---------------------------------------------------------------------------
// Step 4: PCIe + NVMe registers, queues in host memory, DMA, interrupts
// ---------------------------------------------------------------------------
// MiniHost plays the CPU + OS: it lays queues out in host memory, writes commands there,
// rings doorbells, and reads completions back. (Step 5 turns this into a real driver.)
struct MiniHost {
    static constexpr uint64_t ASQ = 0x0000, ACQ = 0x1000, IOSQ = 0x2000, IOCQ = 0x3000, DATA = 0x10000;
    HostMemory mem{1u << 20};
    Ftl ftl;
    PcieNvmeDevice dev;
    uint16_t asqTail = 0, acqHead = 0, iosqTail = 0, iocqHead = 0, cid = 0;
    bool acqPhase = true, iocqPhase = true;
    uint16_t aSize = 8, ioSqSize = 16, ioCqSize = 16;

    explicit MiniHost(const Config& c) : ftl(c), dev(ftl, mem) {}
    void enable() {
        dev.mmioWrite(NvmeReg::AQA, uint32_t(aSize - 1) << 16 | uint32_t(aSize - 1));
        dev.mmioWrite(NvmeReg::ASQ, ASQ);
        dev.mmioWrite(NvmeReg::ACQ, ACQ);
        dev.mmioWrite(NvmeReg::CC, 1);
    }
    CqEntry reap(uint64_t cqBase, uint16_t& head, bool& phase, uint16_t size, uint32_t doorbell) {
        CqEntry c{};
        mem.read(cqBase + uint64_t(head) * 16, &c, 16);
        CHECK((c.status & 1) == (phase ? 1 : 0));          // a NEW entry carries the current phase
        head = uint16_t((head + 1) % size);
        if (head == 0) phase = !phase;
        dev.mmioWrite(doorbell, head);                     // CQ head doorbell: slot is free again
        return c;
    }
    CqEntry admin(SqEntry e) {
        e.cid = ++cid;
        mem.write(ASQ + uint64_t(asqTail) * 64, &e, 64);
        asqTail = uint16_t((asqTail + 1) % aSize);
        dev.mmioWrite(NvmeReg::DOORBELL + 0, asqTail);     // SQ 0 tail doorbell
        return reap(ACQ, acqHead, acqPhase, aSize, NvmeReg::DOORBELL + 4);
    }
    void createIoQueues(uint16_t vector) {
        SqEntry cq{}; cq.opc = AdminOpcode::CreateIoCq; cq.prp1 = IOCQ;
        cq.cdw10 = uint32_t(ioCqSize - 1) << 16 | 1;  cq.cdw11 = uint32_t(vector) << 16 | 2 | 1;
        CHECK((admin(cq).status >> 1) == 0);
        SqEntry sq{}; sq.opc = AdminOpcode::CreateIoSq; sq.prp1 = IOSQ;
        sq.cdw10 = uint32_t(ioSqSize - 1) << 16 | 1;  sq.cdw11 = 1u << 16 | 1;
        CHECK((admin(sq).status >> 1) == 0);
    }
    CqEntry io(SqEntry e) {
        e.cid = ++cid; e.nsid = 1;
        mem.write(IOSQ + uint64_t(iosqTail) * 64, &e, 64);
        iosqTail = uint16_t((iosqTail + 1) % ioSqSize);
        dev.mmioWrite(NvmeReg::DOORBELL + 8, iosqTail);    // SQ 1 tail doorbell
        return reap(IOCQ, iocqHead, iocqPhase, ioCqSize, NvmeReg::DOORBELL + 12);
    }
    static SqEntry rw(NvmeOpcode op, uint64_t slba, uint16_t nlb, uint64_t prp1, uint64_t prp2 = 0) {
        SqEntry e{}; e.opc = uint8_t(op); e.cdw10 = uint32_t(slba); e.cdw11 = uint32_t(slba >> 32);
        e.cdw12 = nlb; e.prp1 = prp1; e.prp2 = prp2;
        return e;
    }
};
static Config pcieConfig() { Config c; c.blocks = 32; c.pagesPerBlock = 16; c.opRatio = 0.25; c.slcBlocks = 0; return c; }
static uint16_t sc(const CqEntry& c) { return uint16_t((c.status >> 1) & 0xFF); }
static uint16_t sct(const CqEntry& c) { return uint16_t((c.status >> 9) & 7); }

static void tcP1_registers() {
    std::printf("TC-P1: capability registers, enable, reset, shutdown\n");
    MiniHost h(pcieConfig());
    const uint64_t cap = h.dev.mmioRead(NvmeReg::CAP);
    CHECK((cap & 0xFFFF) == 1023 && ((cap >> 37) & 1) == 1);
    CHECK(h.dev.mmioRead(NvmeReg::VS) == 0x00010400);
    CHECK(h.dev.mmioRead(NvmeReg::CSTS) == 0);              // not ready until enabled
    h.enable();
    CHECK((h.dev.mmioRead(NvmeReg::CSTS) & 1) == 1);        // RDY
    h.dev.mmioWrite(NvmeReg::CC, 0);                         // reset
    CHECK(h.dev.mmioRead(NvmeReg::CSTS) == 0);
    h.dev.mmioWrite(NvmeReg::CC, 1 | (1u << 14));            // enable + normal shutdown notice
    CHECK(((h.dev.mmioRead(NvmeReg::CSTS) >> 2) & 3) == 2);  // SHST: shutdown complete
}

static void tcP2_identify_controller() {
    std::printf("TC-P2: Identify Controller through the admin queue (doorbell -> DMA -> completion -> interrupt)\n");
    MiniHost h(pcieConfig());
    h.enable();
    SqEntry e{}; e.opc = AdminOpcode::Identify; e.cdw10 = 1; e.prp1 = MiniHost::DATA;
    const CqEntry c = h.admin(e);
    CHECK(c.status == 1 && c.cid == 1 && c.sqHead == 1 && c.sqId == 0);   // phase 1, success
    CHECK(h.dev.interrupts(0) == 1);
    char mn[13] = {};
    h.mem.read(MiniHost::DATA + 24, mn, 12);
    CHECK(std::string(mn) == "Jash FTL Sim");
    uint8_t mdts = 0; uint32_t nn = 0;
    h.mem.read(MiniHost::DATA + 77, &mdts, 1);
    h.mem.read(MiniHost::DATA + 516, &nn, 4);
    CHECK(mdts == 5 && nn == 1);
}

static void tcP3_identify_namespace() {
    std::printf("TC-P3: Identify Namespace reports the drive's size and 4 KB LBAs\n");
    MiniHost h(pcieConfig());
    h.enable();
    SqEntry e{}; e.opc = AdminOpcode::Identify; e.cdw10 = 0; e.nsid = 1; e.prp1 = MiniHost::DATA;
    CHECK(sc(h.admin(e)) == 0);
    uint64_t nsze = 0; uint32_t lbaf = 0;
    h.mem.read(MiniHost::DATA, &nsze, 8);
    h.mem.read(MiniHost::DATA + 128, &lbaf, 4);
    CHECK(nsze == h.ftl.logicalPages());
    CHECK(((lbaf >> 16) & 0xFF) == 12);                      // 2^12 = 4096 bytes
}

static void tcP4_dma_write_read() {
    std::printf("TC-P4: data moves by DMA: write 2 pages, read them back\n");
    MiniHost h(pcieConfig());
    h.enable(); h.createIoQueues(1);
    std::vector<uint8_t> a(4096, 0xA5), b(4096, 0x5A), out(4096);
    h.mem.write(MiniHost::DATA, a.data(), 4096);
    h.mem.write(MiniHost::DATA + 4096, b.data(), 4096);
    CHECK(h.io(MiniHost::rw(NvmeOpcode::Write, 10, 1, MiniHost::DATA, MiniHost::DATA + 4096)).status == 1);
    CHECK(h.ftl.stats.hostWrites == 2);
    CHECK(h.dev.interrupts(1) == 1);                         // I/O CQ uses vector 1
    CHECK(h.io(MiniHost::rw(NvmeOpcode::Read, 10, 1, 0x80000, 0x81000)).status == 1);
    h.mem.read(0x80000, out.data(), 4096); CHECK(out == a);
    h.mem.read(0x81000, out.data(), 4096); CHECK(out == b);
    std::vector<uint8_t> ff(4096, 0xFF);
    h.mem.write(0x82000, ff.data(), 4096);
    CHECK(h.io(MiniHost::rw(NvmeOpcode::Read, 50, 0, 0x82000)).status == 1);   // never written
    h.mem.read(0x82000, out.data(), 4096);
    CHECK(out == std::vector<uint8_t>(4096, 0));             // unmapped LBAs read as zeros
}

static void tcP5_prp_list() {
    std::printf("TC-P5: an 8-page transfer uses a PRP list (pages scattered in host memory)\n");
    MiniHost h(pcieConfig());
    h.enable(); h.createIoQueues(1);
    const uint64_t list = 0x40000, readList = 0x41000;
    for (uint32_t k = 0; k < 8; ++k) {
        std::vector<uint8_t> page(4096, uint8_t(k + 1));
        const uint64_t at = MiniHost::DATA + uint64_t(k) * 0x2000;      // every other page: not contiguous
        h.mem.write(at, page.data(), 4096);
        if (k > 0) h.mem.write(list + (k - 1) * 8, &at, 8);              // list holds pages 1..7
        const uint64_t rd = 0x50000 + uint64_t(7 - k) * 0x1000;          // read back in REVERSE layout
        if (k > 0) h.mem.write(readList + (k - 1) * 8, &rd, 8);
    }
    CHECK(h.io(MiniHost::rw(NvmeOpcode::Write, 100, 7, MiniHost::DATA, list)).status == 1);
    CHECK(h.io(MiniHost::rw(NvmeOpcode::Read, 100, 7, 0x50000 + 7 * 0x1000, readList)).status == 1);
    for (uint32_t k = 0; k < 8; ++k) {
        uint8_t first = 0, last = 0;
        h.mem.read(0x50000 + uint64_t(7 - k) * 0x1000, &first, 1);
        h.mem.read(0x50000 + uint64_t(7 - k) * 0x1000 + 4095, &last, 1);
        CHECK(first == k + 1 && last == k + 1);
    }
}

static void tcP6_phase_and_full_cq() {
    std::printf("TC-P6: a full CQ makes the SSD wait; the phase tag flips on wrap\n");
    MiniHost h(pcieConfig());
    h.ioCqSize = 4; h.ioSqSize = 8;                          // CQ of 4 holds at most 3 unread completions
    h.enable(); h.createIoQueues(1);
    std::vector<uint8_t> page(4096, 7);
    h.mem.write(MiniHost::DATA, page.data(), 4096);
    for (uint16_t i = 0; i < 5; ++i) {                       // queue 5 writes, ring the doorbell ONCE
        SqEntry e = MiniHost::rw(NvmeOpcode::Write, i, 0, MiniHost::DATA); e.cid = uint16_t(100 + i); e.nsid = 1;
        h.mem.write(MiniHost::IOSQ + uint64_t(i) * 64, &e, 64);
    }
    h.dev.mmioWrite(NvmeReg::DOORBELL + 8, 5);
    CHECK(h.ftl.stats.hostWrites == 3);                      // 2 still waiting: the CQ is full
    CqEntry c[4];
    for (int i = 0; i < 4; ++i) h.mem.read(MiniHost::IOCQ + uint64_t(i) * 16, &c[i], 16);
    CHECK((c[0].status & 1) && (c[1].status & 1) && (c[2].status & 1) && c[2].cid == 102);
    CHECK((c[3].status & 1) == 0);                           // slot 3: nothing new yet (old phase)
    h.dev.mmioWrite(NvmeReg::DOORBELL + 12, 3);              // host consumed 3: CQ head = 3
    CHECK(h.ftl.stats.hostWrites == 5);                      // the SSD resumed
    h.mem.read(MiniHost::IOCQ + 3 * 16, &c[3], 16);
    h.mem.read(MiniHost::IOCQ + 0 * 16, &c[0], 16);
    CHECK((c[3].status & 1) == 1 && c[3].cid == 103);        // last slot of the first pass: phase 1
    CHECK((c[0].status & 1) == 0 && c[0].cid == 104);        // wrapped: second pass uses phase 0
}

static void tcP7_smart_log() {
    std::printf("TC-P7: SMART log: data units, command counts, percentage used\n");
    MiniHost h(pcieConfig());
    h.enable(); h.createIoQueues(1);
    for (uint64_t i = 0; i < 10; ++i)                        // 10 commands x 30 LBAs = 300 LBAs = 1.2 MB
        CHECK(h.io(MiniHost::rw(NvmeOpcode::Write, i * 30, 29, MiniHost::DATA, 0x40000)).status == 1);
    CHECK(h.io(MiniHost::rw(NvmeOpcode::Read, 0, 1, 0x80000, 0x81000)).status == 1);
    SqEntry e{}; e.opc = AdminOpcode::GetLogPage; e.cdw10 = 0x02 | (127u << 16); e.prp1 = 0x90000;
    CHECK(sc(h.admin(e)) == 0);
    uint64_t unitsRead = 0, unitsWritten = 0, readCmds = 0, writeCmds = 0; uint8_t used = 0;
    h.mem.read(0x90000 + 5, &used, 1);
    h.mem.read(0x90000 + 32, &unitsRead, 8);
    h.mem.read(0x90000 + 48, &unitsWritten, 8);
    h.mem.read(0x90000 + 64, &readCmds, 8);
    h.mem.read(0x90000 + 80, &writeCmds, 8);
    CHECK(unitsWritten == 3);                                // 300 x 4096 / 512 = 2400 units -> 2.4 thousand -> 3 (rounded UP)
    CHECK(unitsRead == 1);                                   // 16 units -> rounds up to 1
    CHECK(writeCmds == 10 && readCmds == 1);
    CHECK(used == 0);                                        // fresh drive
    h.dev.ratedPeCycles = 4;                                 // pretend the NAND is rated for only 4 erases...
    for (int r = 0; r < 40; ++r) for (uint64_t i = 0; i < 10; ++i)
        h.io(MiniHost::rw(NvmeOpcode::Write, i * 30, 29, MiniHost::DATA, 0x40000));
    CHECK(sc(h.admin(e)) == 0);
    h.mem.read(0x90000 + 5, &used, 1);
    uint32_t maxErase = 0;
    for (uint32_t b = 0; b < h.ftl.nand().numBlocks(); ++b) maxErase = std::max(maxErase, h.ftl.nand().block(b).eraseCount);
    CHECK(maxErase > 0 && used == std::min<uint32_t>(255, maxErase * 100 / 4));   // ...so it's well past 100%
}

static void tcP8_errors() {
    std::printf("TC-P8: errors come back as completion status codes\n");
    MiniHost h(pcieConfig());
    h.enable(); h.createIoQueues(1);
    CqEntry c = h.io(MiniHost::rw(NvmeOpcode::Write, h.ftl.logicalPages(), 0, MiniHost::DATA));
    CHECK(sct(c) == 0 && sc(c) == NvmeStatus::LbaOutOfRange);
    c = h.io(MiniHost::rw(NvmeOpcode::Write, 0, 40, MiniHost::DATA, 0x40000));   // 41 pages > MDTS (32)
    CHECK(sc(c) == NvmeSc::InvalidField);
    SqEntry bad{}; bad.opc = 0x7F;
    CHECK(sc(h.admin(bad)) == NvmeStatus::InvalidOpcode);
    SqEntry sq{}; sq.opc = AdminOpcode::CreateIoSq; sq.prp1 = 0x20000; sq.cdw10 = 7u << 16 | 2; sq.cdw11 = 9u << 16 | 1;
    c = h.admin(sq);                                         // CQ 9 doesn't exist
    CHECK(sct(c) == 1 && sc(c) == NvmeSc::CqInvalid);
    SqEntry id{}; id.opc = AdminOpcode::Identify; id.cdw10 = 5; id.prp1 = MiniHost::DATA;
    CHECK(sc(h.admin(id)) == NvmeSc::InvalidField);
    CHECK(h.ftl.stats.hostWrites == 0);                      // nothing reached the FTL
}

static void tcP9_dsm_trim() {
    std::printf("TC-P9: Dataset Management (TRIM) with a range list in host memory\n");
    MiniHost h(pcieConfig());
    h.enable(); h.createIoQueues(1);
    std::vector<uint8_t> page(4096, 9);
    for (uint32_t k = 0; k < 8; ++k) h.mem.write(MiniHost::DATA + k * 4096, page.data(), 4096);
    for (uint64_t k = 1; k < 8; ++k) { const uint64_t at = MiniHost::DATA + k * 4096; h.mem.write(0x40000 + (k - 1) * 8, &at, 8); }
    CHECK(h.io(MiniHost::rw(NvmeOpcode::Write, 0, 7, MiniHost::DATA, 0x40000)).status == 1);
    const uint32_t range[4] = {0, 8, 0, 0};                  // {attributes, 8 LBAs, starting LBA 0 (8 bytes)}
    h.mem.write(0x70000, range, 16);
    SqEntry d{}; d.opc = uint8_t(NvmeOpcode::DatasetMgmt); d.prp1 = 0x70000; d.cdw10 = 0; d.cdw11 = 4;  // 1 range, AD
    CHECK(h.io(d).status == 1);
    CHECK(h.ftl.ppnOf(3) == -1);
    CHECK(h.io(MiniHost::rw(NvmeOpcode::Read, 3, 0, 0x80000)).status == 1);
    std::vector<uint8_t> out(4096);
    h.mem.read(0x80000, out.data(), 4096);
    CHECK(out == std::vector<uint8_t>(4096, 0));
}

// ---------------------------------------------------------------------------
// Step 5: the host driver. Everything goes through NvmeDriver's public API, like an OS would.
// ---------------------------------------------------------------------------
struct Machine {
    Ftl ftl;
    HostMemory mem{16u << 20};
    PcieNvmeDevice dev;
    NvmeDriver drv;
    explicit Machine(NvmeDriver::Options o = {}) : ftl(pcieConfig()), dev(ftl, mem), drv(dev, mem, o) {}
};
static std::vector<uint8_t> pattern(uint32_t blocks, uint32_t seed) {   // a different byte pattern per block
    std::vector<uint8_t> v(size_t(blocks) * 4096);
    for (size_t i = 0; i < v.size(); ++i) v[i] = uint8_t((i / 4096) * 31 + seed * 7 + (i % 251));
    return v;
}

static void tcD1_init() {
    std::printf("TC-D1: init: reset, admin queues, enable, Identify, create I/O queues\n");
    Machine m;
    CHECK(!m.drv.ready());
    CHECK(m.drv.init());
    CHECK(m.drv.ready());
    CHECK((m.dev.mmioRead(NvmeReg::CSTS) & 1) == 1);
    CHECK(m.drv.capacityBlocks() == m.ftl.logicalPages());   // learned from Identify Namespace
    CHECK(m.drv.blockBytes() == 4096);
    CHECK(m.drv.maxBlocksPerCommand() == 32);                // MDTS = 5 -> 2^5 pages
    CHECK(m.drv.model() == "Jash FTL Sim QLC NVMe SSD");     // trailing spaces trimmed
    CHECK(m.dev.interrupts(0) == 6);                         // admin: 2 Identify + 2 queue pairs x (Create CQ + Create SQ)
}

static void tcD2_round_trip() {
    std::printf("TC-D2: write one block, read it back\n");
    Machine m;
    CHECK(m.drv.init());
    const std::vector<uint8_t> in = pattern(1, 3);
    std::vector<uint8_t> out(4096, 0xEE);
    CHECK(m.drv.write(7, 1, in.data()) == 0);
    CHECK(m.drv.read(7, 1, out.data()) == 0);
    CHECK(out == in);
    CHECK(m.ftl.stats.hostWrites == 1);
}

static void tcD3_split_at_mdts() {
    std::printf("TC-D3: a 300-block write is split into MDTS-sized commands\n");
    Machine m;
    CHECK(m.drv.init());
    const std::vector<uint8_t> in = pattern(300, 5);
    std::vector<uint8_t> out(in.size(), 0);
    CHECK(m.drv.write(0, 300, in.data()) == 0);
    CHECK(m.dev.hostWriteCommands() == 10);                   // 9 x 32 blocks + 1 x 12
    CHECK(m.ftl.stats.hostWrites == 300);
    CHECK(m.drv.read(0, 300, out.data()) == 0);
    CHECK(out == in);
}

static void tcD4_queue_per_core() {
    std::printf("TC-D4: each core has its own queue pair and MSI-X vector\n");
    Machine m;
    CHECK(m.drv.init());
    const std::vector<uint8_t> a = pattern(4, 1), b = pattern(4, 2);
    std::vector<uint8_t> out(a.size());
    CHECK(m.drv.write(0, 4, a.data(), 0) == 0);               // core 0 -> queue 1 -> vector 1
    CHECK(m.drv.write(4, 4, b.data(), 1) == 0);               // core 1 -> queue 2 -> vector 2
    CHECK(m.dev.interrupts(1) == 1 && m.dev.interrupts(2) == 1);
    CHECK(m.drv.read(4, 4, out.data(), 0) == 0 && out == b);  // any core can read any block
    CHECK(m.drv.interruptsHandled() == m.dev.interrupts(0) + m.dev.interrupts(1) + m.dev.interrupts(2));
}

static void tcD5_phase_wrap() {
    std::printf("TC-D5: many commands through a 4-entry queue (rings wrap, phase flips)\n");
    NvmeDriver::Options o; o.ioQueues = 1; o.queueDepth = 4;
    Machine m(o);
    CHECK(m.drv.init());
    int errors = 0;
    for (uint32_t i = 0; i < 50; ++i) {
        const std::vector<uint8_t> in = pattern(1, i);
        std::vector<uint8_t> out(4096);
        if (m.drv.write(i, 1, in.data()) != 0) ++errors;
        if (m.drv.read(i, 1, out.data()) != 0 || out != in) ++errors;
    }
    CHECK(errors == 0);
    CHECK(m.drv.commandsSent() == 100 + 4);                   // 100 I/O + 2 Identify + Create CQ + Create SQ
}

static void tcD6_trim() {
    std::printf("TC-D6: trim, then the blocks read as zeros\n");
    Machine m;
    CHECK(m.drv.init());
    const std::vector<uint8_t> in = pattern(8, 9);
    std::vector<uint8_t> out(in.size(), 0xFF);
    CHECK(m.drv.write(16, 8, in.data()) == 0);
    CHECK(m.drv.trim(16, 8) == 0);
    CHECK(m.ftl.ppnOf(20) == -1);
    CHECK(m.drv.read(16, 8, out.data()) == 0);
    CHECK(out == std::vector<uint8_t>(in.size(), 0));
}

static void tcD7_errors() {
    std::printf("TC-D7: errors come back as status codes, never crashes\n");
    Machine m;
    std::vector<uint8_t> buf(4096, 1);
    CHECK(m.drv.write(0, 1, buf.data()) == NvmeDriver::kNotReady);   // not initialized yet
    CHECK(m.drv.init());
    const uint16_t st = m.drv.write(m.drv.capacityBlocks(), 1, buf.data());
    CHECK((st & 0xFF) == NvmeStatus::LbaOutOfRange && (st >> 8) == 0);
    CHECK(m.ftl.stats.hostWrites == 0);
    CHECK(m.drv.write(0, 1, buf.data(), 7) == 0);             // core 7 wraps onto an existing queue
}

static void tcD8_shutdown_and_reinit() {
    std::printf("TC-D8: shutdown, then a fresh init keeps the data\n");
    Machine m;
    CHECK(m.drv.init());
    const std::vector<uint8_t> in = pattern(2, 4);
    std::vector<uint8_t> out(in.size(), 0);
    CHECK(m.drv.write(30, 2, in.data()) == 0);
    CHECK(m.drv.shutdown());
    CHECK(((m.dev.mmioRead(NvmeReg::CSTS) >> 2) & 3) == 2);  // SHST: shutdown complete
    CHECK(m.drv.init());                                      // like rebooting the PC
    CHECK(m.drv.read(30, 2, out.data()) == 0);
    CHECK(out == in);
}

static void run(void (*test)()) {
    try { test(); }
    catch (const std::exception& e) { std::printf("  FAIL: exception: %s\n", e.what()); ++failures; }
}

int main() {
    run(tc1_first_writes);
    run(tc2_overwrite);
    run(tc3_reads);
    run(trim_and_edges);
    run(tc4_setup);
    run(tc5_free_victim_and_wear_leveling);
    run(tc6_migration);
    run(tc7_trim_avoids_copy);
    run(stress_random);
    run(tcS0_nand_slc_mode);
    run(tcS1_write_lands_in_slc);
    run(tcS2_cliff);
    run(tcS3_invariants_both_regions);
    run(tcS4_fold);
    run(tcS5_absorption);
    run(tcS6_cache_recovers);
    run(tcS7_bursts_with_idle);
    run(tcN1_multi_block_write);
    run(tcN2_errors_are_statuses);
    run(tcN3_trim_then_read);
    run(tcN4_gc_latency_spike);
    run(tcW1_patterns);
    run(tcW2_experiment_loop);
    run(tcG1_geometry_decode);
    run(tcG2_slc_spread);
    run(tcG3_striping);
    run(tcG4_per_die_gc);
    run(tcG5_parallel_speedup);
    run(tcE1_die_and_channel_waits);
    run(tcE2_percentile);
    run(tcE3_qd1_no_parallelism);
    run(tcE4_qd_fills_dies);
    run(tcE5_gc_tail_latency);
    run(tcI1_iu_mapping);
    run(tcI2_read_modify_write);
    run(tcI3_nvme_splits_at_iu);
    run(tcI4_trim_whole_ius);
    run(tcI5_rmw_latency);
    run(tcI6_iu_tradeoff);
    run(tcP1_registers);
    run(tcP2_identify_controller);
    run(tcP3_identify_namespace);
    run(tcP4_dma_write_read);
    run(tcP5_prp_list);
    run(tcP6_phase_and_full_cq);
    run(tcP7_smart_log);
    run(tcP8_errors);
    run(tcP9_dsm_trim);
    run(tcD1_init);
    run(tcD2_round_trip);
    run(tcD3_split_at_mdts);
    run(tcD4_queue_per_core);
    run(tcD5_phase_wrap);
    run(tcD6_trim);
    run(tcD7_errors);
    run(tcD8_shutdown_and_reinit);
    std::printf(failures ? "\n%d CHECK(s) FAILED\n" : "\nAll checks passed\n", failures);
    return failures ? 1 : 0;
}
