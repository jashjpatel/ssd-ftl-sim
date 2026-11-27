#pragma once
// Step-through test-case scenarios for the GUI.
// Each scenario replays a test case from cli/main.cpp on its tiny drive, one step
// at a time, through the real NvmeController + Ftl, and draws every page.
#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>
#include "imgui.h"
#include "ftl.hpp"
#include "nvme.hpp"
#include "implot.h"
#include "workload.hpp"

namespace scn {

// ---------------------------------------------------------------------------
// Scenario definitions
// ---------------------------------------------------------------------------
struct Cmd  { NvmeOpcode opc; uint64_t slba; uint16_t nlb; };
struct Step {
    std::vector<Cmd> cmds;   // NVMe commands sent in this step (may be empty)
    uint64_t idleUs;         // then let the drive idle this long (0 = no idle)
    const char* title;       // short label
    const char* explain;     // plain-English description of what happens
};
enum class Drive { Tiny, Slc, Geo, Iu };
struct Runner;
struct Scenario {
    const char* name;
    const char* summary;
    Drive drive;
    std::vector<Step> steps;
    void (*extra)(Runner&) = nullptr;   // Steps 1-3: extra panel (charts, timing); a scenario with no steps shows only this
};
static void drawDieTiming(Runner& r);
static void drawQueueDepth(Runner& r);
static void drawIuTradeoff(Runner& r);

static Cmd W(uint64_t slba, uint16_t nlb = 0) { return {NvmeOpcode::Write, slba, nlb}; }
static Cmd R(uint64_t slba, uint16_t nlb = 0) { return {NvmeOpcode::Read, slba, nlb}; }
static Cmd T(uint64_t slba, uint16_t nlb = 0) { return {NvmeOpcode::DatasetMgmt, slba, nlb}; }

// Shared prefix for TC4-TC7: the "drive fills up" sequence.
static std::vector<Step> tc4Steps() {
    return {
        {{W(0, 3)}, 0, "Write LBAs 0-3",
         "One Write command covering 4 LBAs (slba 0, nlb 3). The FTL opens B0 and programs its pages in order. B0 is now full."},
        {{W(1)}, 0, "Overwrite LBA 1",
         "Out-of-place update: the new copy of LBA 1 goes to B1 page 0, and the old copy in B0 page 1 is marked invalid."},
        {{W(4, 2)}, 0, "Write LBAs 4-6",
         "Three new LBAs fill the rest of B1. B1 is now full."},
        {{W(0), W(2), W(3), W(5)}, 0, "Overwrite LBAs 0, 2, 3, 5",
         "Four single-LBA Writes. They fill B2, which leaves B0 with zero valid pages and B1 with one invalid page (old LBA 5). "
         "Only B3 is free: the pool is at the GC threshold, but GC hasn't run because no write has needed a new block yet. WAF is still 1.0."},
    };
}

static std::vector<Scenario> buildScenarios() {
    std::vector<Scenario> v;

    v.push_back({"TC1  First writes", "A fresh drive: pages are programmed in order.", Drive::Tiny, {
        {{W(0, 3)}, 0, "Write LBAs 0-3",
         "One NVMe Write with slba 0, nlb 3 (nlb counts from 0, so that's 4 LBAs). The controller calls the FTL once per LBA. "
         "The FTL opens B0 and fills it in order: LBA n lands on page n. 4 host writes cost 4 NAND writes, so WAF = 1.0. "
         "Latency: 4 programs x 200 us = 800 us."},
    }});

    v.push_back({"TC2  Overwrite (out-of-place update)", "Flash can't overwrite a page in place.", Drive::Tiny, {
        {{W(0, 3)}, 0, "Write LBAs 0-3", "B0 fills with LBAs 0 to 3."},
        {{W(1)}, 0, "Overwrite LBA 1",
         "The host rewrites LBA 1. NAND can't overwrite a programmed page, so the FTL writes the new data to the next free page "
         "(B1 page 0 = PPN 4), marks the old page (PPN 1) invalid, and updates l2p[1] = 4 and p2l. The invalid page still takes up "
         "space until its block is erased."},
    }});

    v.push_back({"TC3  Reads", "A read only touches NAND if the LBA is mapped.", Drive::Tiny, {
        {{W(1)}, 0, "Write LBA 1", "LBA 1 lands on B0 page 0 (PPN 0)."},
        {{R(1)}, 0, "Read LBA 1",
         "l2p[1] = 0, so the controller reads PPN 0 from NAND: 25 us. The completion carries the latency back to the host."},
        {{R(6)}, 0, "Read LBA 6 (never written)",
         "l2p[6] = -1 (unmapped), so there's nothing on flash to read. The FTL answers without touching NAND: 0 us."},
    }});

    v.push_back({"TRIM + bad LBA", "Dataset Management (TRIM) and an error status.", Drive::Tiny, {
        {{W(5)}, 0, "Write LBA 5", "LBA 5 lands on B0 page 0."},
        {{T(5)}, 0, "Dataset Management (deallocate) LBA 5",
         "This is NVMe's TRIM: the host says it no longer needs LBA 5 (say, the file was deleted). The FTL marks the page invalid "
         "and unmaps the LBA. No data is written; GC can now reclaim that page for free."},
        {{R(5)}, 0, "Read LBA 5", "LBA 5 is unmapped now, so the read returns no data and costs 0 us."},
        {{W(8)}, 0, "Write LBA 8 (past the end)",
         "This drive has only 8 LBAs (0 to 7) because half its space is over-provisioning. The controller validates the command "
         "first, rejects it with status 0x80 (LBA Out of Range), and changes nothing. Errors come back in the completion, not as a crash."},
    }});

    v.push_back({"TC4  Drive fills, no GC yet", "Building up invalid pages.", Drive::Tiny, tc4Steps()});

    {
        auto s = tc4Steps();
        s.push_back({{W(7)}, 0, "Write LBA 7: GC + wear leveling",
            "B2 is full and only one free block is left, so GC runs before the write. Greedy GC picks B0, the full block with the "
            "fewest valid pages (zero). Nothing to copy: B0 is erased (erase count 1) and goes back to the pool. Now the pool holds B3 "
            "(erase count 0) and B0 (erase count 1). Wear leveling picks the lowest erase count, B3, so LBA 7 lands at PPN 12, not PPN 0. "
            "The command took 1700 us: the 1500 us erase plus the 200 us program."});
        v.push_back({"TC5  GC frees an all-invalid block", "Free GC, then wear leveling.", Drive::Tiny, s});
    }
    {
        auto s = tc4Steps();
        s.push_back({{W(7)}, 0, "Write LBA 7", "GC erases all-invalid B0; wear leveling puts LBA 7 in B3 (see TC5)."});
        s.push_back({{W(0), W(2), W(3)}, 0, "Overwrite LBAs 0, 2, 3",
            "B3 fills up. B2 is left with just one valid page (LBA 5); its other three are invalid. Only B0 is free again."});
        s.push_back({{W(6)}, 0, "Write LBA 6: GC must copy a page",
            "B3 is full and the pool is at the threshold, so GC runs. It picks B2 (1 valid page) over B1 (3 valid). LBA 5 is still live, "
            "so before erasing B2, GC reads it (25 us) and programs it into a fresh block, B0 page 0 (200 us). That's a NAND write the host "
            "never asked for: write amplification. Then B2 is erased (1500 us) and the host's LBA 6 goes to B0 page 1 (200 us). "
            "This one command took 1925 us instead of 200. 17 host writes, 18 NAND writes: WAF 1.06."});
        v.push_back({"TC6  GC migrates a valid page", "Write amplification and a latency spike.", Drive::Tiny, s});
    }
    {
        auto s = tc4Steps();
        s.push_back({{W(7)}, 0, "Write LBA 7", "GC erases all-invalid B0; wear leveling puts LBA 7 in B3."});
        s.push_back({{W(0), W(2), W(3)}, 0, "Overwrite LBAs 0, 2, 3", "B3 fills. B2 holds one live page, LBA 5."});
        s.push_back({{T(5)}, 0, "TRIM LBA 5",
            "Same point as TC6, but now the host deletes LBA 5 first. Its page in B2 becomes invalid, so B2 is now all garbage."});
        s.push_back({{W(6)}, 0, "Write LBA 6: GC with nothing to copy",
            "GC picks B2 again, but it has zero valid pages: erase it, no copying. Compare with TC6: TRIM saved a NAND write, so WAF stays 1.0."});
        v.push_back({"TC7  TRIM before GC", "TRIM means nothing to migrate.", Drive::Tiny, s});
    }

    v.push_back({"S1/S2  SLC cache and the write cliff", "Fast SLC until it fills, then slow QLC.", Drive::Slc, {
        {{W(0, 3)}, 0, "Write LBAs 0-3",
         "This drive has 2 SLC blocks (B0, B1). SLC stores 1 bit per cell, so each block holds only 2 of its 8 pages, but programs in "
         "150 us. The 4 LBAs fill both SLC blocks: 4 x 150 = 600 us. The SLC cache is now full."},
        {{W(4)}, 0, "Write LBA 4: the write cliff",
         "No SLC page is free and there's no free SLC block, so the write falls through to QLC (4 bits per cell): B2 page 0, 2500 us. "
         "About 17x slower. This is the write cliff a host sees when the cache runs out."},
        {{W(0)}, 0, "Overwrite LBA 0",
         "Even data that's already in SLC can't be rewritten there: the new copy goes to QLC (2500 us) and the old SLC copy is invalidated. "
         "Nothing frees SLC until folding runs."},
    }});

    v.push_back({"S4  Folding (SLC -> QLC)", "Idle time drains the cache, oldest block first.", Drive::Slc, {
        {{W(0, 3)}, 0, "Write LBAs 0-3", "Both SLC blocks fill: B0 holds LBAs 0, 1 and B1 holds LBAs 2, 3."},
        {{W(1)}, 0, "Overwrite LBA 1 (cliff)", "Cache full, so the new LBA 1 goes to QLC B2. Its old copy in B0 becomes invalid."},
        {{}, 1, "Host goes idle: fold one block",
         "With the host quiet, the drive folds the OLDEST full SLC block, B0 (first in, first out). Its one valid page (LBA 0) is read "
         "from SLC and programmed into QLC (20 + 2500 us). The invalid page (old LBA 1) is skipped: it's absorbed and never costs a QLC "
         "write. B0 is erased (3000 us) and returns to the SLC free pool."},
        {{}, 100000, "Keep idling: fold B1",
         "More idle time folds B1: LBAs 2 and 3 move to QLC. Both SLC blocks are empty again, so the next burst will be fast."},
    }});

    v.push_back({"S5  Absorption (the endurance win)", "Hot data overwritten in SLC never reaches QLC.", Drive::Slc, {
        {{W(0, 1)}, 0, "Write LBAs 0-1", "B0 fills with LBAs 0 and 1 (SLC, 150 us each)."},
        {{W(0, 1)}, 0, "Rewrite LBAs 0-1 (hot data)",
         "The host rewrites the same two LBAs. The new copies go to SLC B1, and both pages in B0 become invalid."},
        {{}, 1, "Idle: fold B0",
         "B0 is the oldest full block, but it holds nothing valid: 2 pages absorbed, 0 QLC writes, just the 3000 us erase. "
         "Those first two host writes never cost QLC any wear."},
        {{}, 100000, "Idle: fold B1",
         "B1's two valid pages move to QLC. Total: 4 host writes, 2 QLC writes, so QLC writes per host write = 0.5. "
         "That's why QLC drives put an SLC cache in front."},
    }});

    v.push_back({"N1/N2  NVMe commands and errors", "Multi-LBA commands, cids, and error statuses.", Drive::Slc, {
        {{W(10, 3)}, 0, "Write slba 10, nlb 3",
         "One command, 4 LBAs (10, 11, 12, 13), all into SLC: 4 x 150 = 600 us. The completion echoes the command's cid "
         "so the host can match it."},
        {{W(34, 3)}, 0, "Write slba 34, nlb 3 (runs off the end)",
         "This drive has 36 LBAs (0 to 35), and 34 + 3 = 37 is past the end. The controller checks the whole range first and rejects "
         "the command with status 0x80. Nothing is written, not even LBAs 34 and 35: commands are all-or-nothing."},
        {{{NvmeOpcode(0x7F), 0, 0}}, 0, "Unknown opcode 0x7F",
         "The controller doesn't support this opcode, so it returns status 0x01 (Invalid Command Opcode) and does nothing."},
    }});

    // ---- Step 1-3 upgrades ----
    v.push_back({"Step 1  Dies + striping", "Writes spread over 4 dies on 2 channels, working in parallel.", Drive::Geo, {
        {{W(0, 3)}, 0, "Write LBAs 0-3 (one command)",
         "The FTL stripes host writes round-robin over the dies: LBA 0 -> die 0, LBA 1 -> die 1, LBA 2 -> die 2, LBA 3 -> die 3. "
         "Each die opens its OWN active block, because a die can only program its own blocks. Dies 0 and 2 share channel 0, dies 1 and 3 "
         "share channel 1. All four dies program at the same time, so the drive needs about one program time (2.5 ms), not four "
         "(see the busy-time bars below)."},
        {{W(4, 11)}, 0, "Write LBAs 4-11",
         "Eight more writes, two per die. Every die's block now holds three LBAs. The work stays perfectly balanced: each die has been "
         "busy for the same time, so the speedup is 4x."},
        {{W(0, 3)}, 0, "Overwrite LBAs 0-3",
         "Out-of-place updates, still striped. The new copies fill the last page of each die's first block; the old copies become invalid (x)."},
        {{W(0, 11), W(0, 11), W(0, 11)}, 0, "Keep overwriting: 36 more writes",
         "Each die fills its blocks and runs GARBAGE COLLECTION ON ITS OWN: it picks a victim on its own die and erases it (erase counts "
         "e1 on every die). Here the victims hold only old copies (x), so there is nothing to copy; when a victim still has valid pages, "
         "GC copies them inside the chip (copyback, no channel needed), so data never moves between dies. While one die runs GC, "
         "the others keep serving host writes."},
    }, drawDieTiming});

    v.push_back({"Step 2  Queue depth + tail latency", "Why IOPS needs queue depth, and why GC makes rare writes very slow.", Drive::Geo, {}, drawQueueDepth});

    v.push_back({"Step 3  16 KB IU (read-modify-write)", "Map 4 LBAs per entry: a 4x smaller map, but small writes cost more.", Drive::Iu, {
        {{W(0, 3)}, 0, "Write 16 KB: LBAs 0-3 (a whole IU)",
         "This drive maps in 16 KB indirection units (IUs): 4 LBAs share ONE map entry and ONE page. One command covers all of IU 0, "
         "so the FTL writes a single page (PPN 0) and the map gets one entry: IU 0 -> PPN 0. 4 LBAs from the host, 1 NAND page, no reads."},
        {{W(1)}, 0, "Write 4 KB: only LBA 1  (read-modify-write)",
         "LBA 1 belongs to IU 0, which already holds data, and a page must hold the WHOLE IU. So the FTL first READS the old page "
         "(RMW reads = 1), swaps in the new LBA 1, and writes all 16 KB to a new page. The old page becomes invalid. 4 KB of new data "
         "cost a read plus a 16 KB write, and the command is slower by the read time."},
        {{W(4, 7)}, 0, "Write 32 KB: LBAs 4-11",
         "The controller splits the command at IU boundaries: LBAs 4-7 and 8-11 are two whole IUs, so nothing needs to be read. "
         "8 LBAs -> 2 pages: the ideal case for big IUs."},
        {{W(2, 3)}, 0, "Write 16 KB, misaligned: LBAs 2-5",
         "Same size as step 1, but it starts in the middle of an IU. It splits into LBAs 2-3 (half of IU 0) and 4-5 (half of IU 1). "
         "Both IUs hold data, so both halves need a read-modify-write: 2 reads and 2 pages for 16 KB of data. Alignment matters."},
        {{T(4, 7)}, 0, "TRIM LBAs 4-11",
         "IUs 1 and 2 are completely covered, so both are unmapped and their pages become invalid."},
        {{T(0, 1)}, 0, "TRIM LBAs 0-1 (half an IU)",
         "Only half of IU 0 is trimmed. LBAs 2-3 still hold data, so the IU stays mapped and nothing changes. A partly trimmed IU can't be dropped."},
    }, drawIuTradeoff});

    return v;
}

// ---------------------------------------------------------------------------
// Runner: replays steps on a fresh drive (so Back works by replaying)
// ---------------------------------------------------------------------------
struct Result { uint16_t cid; Cmd cmd; uint16_t status; uint64_t latencyUs; };

struct Runner {
    std::vector<Scenario> scenarios = buildScenarios();
    int current = 0;          // scenario index
    int done = 0;             // steps executed so far
    Config cfg;
    std::unique_ptr<Ftl> ftl;
    std::unique_ptr<NvmeController> ctrl;
    uint16_t cid = 1;
    std::vector<Result> lastResults;
    uint64_t lastIdleSpent = 0;
    std::vector<int64_t> prevLpn;      // page -> LPN before the last step
    std::vector<PageState> prevState;  // page -> state before the last step

    static Config driveConfig(Drive d) {
        Config c;
        if (d == Drive::Tiny) { c.blocks = 4; c.pagesPerBlock = 4; c.opRatio = 0.5; c.slcBlocks = 0; }
        else if (d == Drive::Slc) { c.blocks = 8; c.pagesPerBlock = 8; c.opRatio = 0.25; c.slcBlocks = 2; c.timing = {80, 2500, 3000}; c.slcTiming = {20, 150, 3000}; }
        else if (d == Drive::Geo) { c.blocks = 16; c.pagesPerBlock = 4; c.opRatio = 0.25; c.slcBlocks = 0; c.channels = 2; c.diesPerChannel = 2;
                                    c.timing = {80, 2500, 3000}; c.channelXferUs = 10; }
        else { c.blocks = 8; c.pagesPerBlock = 4; c.opRatio = 0.25; c.slcBlocks = 0; c.luPerIu = 4; c.timing = {80, 2500, 3000}; }
        return c;
    }

    void snapshot() {
        const Nand& n = ftl->nand();
        const uint64_t pages = uint64_t(n.numBlocks()) * n.pagesPerBlock();
        prevLpn.assign(pages, -1); prevState.assign(pages, PageState::Free);
        for (uint64_t p = 0; p < pages; ++p) {
            prevLpn[p] = ftl->lpnAt(p);
            prevState[p] = n.block(uint32_t(p / n.pagesPerBlock())).pages[p % n.pagesPerBlock()];
        }
    }

    void execute(const Step& s) {
        lastResults.clear(); lastIdleSpent = 0;
        for (const Cmd& c : s.cmds) {
            ctrl->submit({cid, c.opc, c.slba, c.nlb});
            ctrl->process(1);
            NvmeCompletion done{};
            if (ctrl->popCompletion(done)) lastResults.push_back({done.cid, c, done.status, done.latencyUs});
            ++cid;
        }
        if (s.idleUs) {
            const uint64_t t0 = ftl->stats.simTimeUs;
            ftl->idle(s.idleUs);
            lastIdleSpent = ftl->stats.simTimeUs - t0;
        }
    }

    void runTo(int k) {   // fresh drive, then execute the first k steps
        const Scenario& sc = scenarios[size_t(current)];
        k = std::clamp(k, 0, int(sc.steps.size()));
        cfg = driveConfig(sc.drive);
        ftl = std::make_unique<Ftl>(cfg);
        ctrl = std::make_unique<NvmeController>(*ftl);
        cid = 1; lastResults.clear(); lastIdleSpent = 0;
        for (int i = 0; i < k; ++i) {
            if (i == k - 1) snapshot();
            execute(sc.steps[size_t(i)]);
        }
        if (k == 0) snapshot();
        done = k;
    }

    void select(int i) { current = i; runTo(0); }
};

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------
static const char* opName(NvmeOpcode o) {
    return o == NvmeOpcode::Write ? "Write" : o == NvmeOpcode::Read ? "Read" : o == NvmeOpcode::DatasetMgmt ? "Dataset Mgmt (TRIM)" : "opcode 0x7F";
}

static void drawDrive(Runner& r) {
    const Nand& n = r.ftl->nand();
    const uint32_t ppb = n.pagesPerBlock();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float cell = 46.0f, gap = 6.0f, labelW = 230.0f;
    const ImU32 cFree = IM_COL32(38, 42, 52, 255), cValid = IM_COL32(52, 178, 124, 255),
                cInvalid = IM_COL32(184, 78, 72, 255), cUnused = IM_COL32(24, 27, 33, 255),
                cChanged = IM_COL32(255, 190, 60, 255), cActive = IM_COL32(255, 255, 255, 255);

    for (uint32_t b = 0; b < n.numBlocks(); ++b) {
        const Block& blk = n.block(b);
        bool active = false;
        for (uint32_t d = 0; d < r.ftl->numDies(); ++d)
            active = active || int64_t(b) == r.ftl->activeBlock(d) || int64_t(b) == r.ftl->activeSlcBlock(d);
        const char* state = active ? "ACTIVE" : blk.writePtr == 0 ? "free" : blk.writePtr == blk.capacity ? "full" : "filling";
        ImGui::BeginGroup();
        ImGui::TextColored(blk.mode == CellMode::SLC ? ImVec4(0.45f, 0.85f, 0.6f, 1) : ImVec4(0.6f, 0.75f, 1, 1),
                           "B%u  %s", b, blk.mode == CellMode::SLC ? "SLC" : "QLC");
        ImGui::SameLine(70); ImGui::TextColored(active ? ImVec4(1, 1, 1, 1) : ImVec4(0.6f, 0.6f, 0.65f, 1), "%s", state);
        ImGui::TextDisabled("valid %u/%u   erases %u", blk.validCount, blk.capacity, blk.eraseCount);
        ImGui::EndGroup();
        ImGui::SameLine(labelW);

        const ImVec2 o = ImGui::GetCursorScreenPos();
        for (uint32_t p = 0; p < ppb; ++p) {
            const uint64_t ppn = uint64_t(b) * ppb + p;
            const ImVec2 p0(o.x + float(p) * (cell + gap), o.y), p1(p0.x + cell, p0.y + cell);
            const bool unused = p >= blk.capacity;
            const PageState st = blk.pages[p];
            const ImU32 fill = unused ? cUnused : st == PageState::Valid ? cValid : st == PageState::Invalid ? cInvalid : cFree;
            dl->AddRectFilled(p0, p1, fill, 6.0f);
            const bool changed = !r.prevState.empty() && ppn < r.prevState.size() &&
                                 (r.prevState[ppn] != st || r.prevLpn[ppn] != r.ftl->lpnAt(ppn));
            if (changed) dl->AddRect(p0, p1, cChanged, 4.0f, 0, 3.0f);
            else if (active && !unused) dl->AddRect(p0, p1, IM_COL32(255, 255, 255, 90), 4.0f, 0, 1.0f);
            char txt[32];
            if (unused) std::snprintf(txt, sizeof txt, "-");
            else if (st == PageState::Valid && r.cfg.luPerIu > 1)
                std::snprintf(txt, sizeof txt, "%lld-%lld", (long long)r.ftl->lpnAt(ppn) * r.cfg.luPerIu,
                              (long long)r.ftl->lpnAt(ppn) * r.cfg.luPerIu + r.cfg.luPerIu - 1);
            else if (st == PageState::Valid) std::snprintf(txt, sizeof txt, "%lld", (long long)r.ftl->lpnAt(ppn));
            else if (st == PageState::Invalid) std::snprintf(txt, sizeof txt, "x");
            else txt[0] = 0;
            const ImVec2 ts = ImGui::CalcTextSize(txt);
            dl->AddText(ImVec2(p0.x + (cell - ts.x) / 2, p0.y + 6), IM_COL32(255, 255, 255, 235), txt);
            char ppnTxt[32];
            std::snprintf(ppnTxt, sizeof ppnTxt, "%llu", (unsigned long long)ppn);
            const ImVec2 ps = ImGui::CalcTextSize(ppnTxt);
            dl->AddText(ImVec2(p1.x - ps.x - 3, p1.y - ps.y - 1), IM_COL32(255, 255, 255, 90), ppnTxt);
            if (ImGui::IsMouseHoveringRect(p0, p1)) {
                ImGui::BeginTooltip();
                ImGui::Text("PPN %llu = block %u, page %u", (unsigned long long)ppn, b, p);
                if (unused) ImGui::TextUnformatted("not used: SLC mode stores 1 bit per cell, so only the first 1/4 of the pages are usable");
                else if (st == PageState::Valid && r.cfg.luPerIu > 1)
                    ImGui::Text("valid: holds IU %lld = LBAs %lld-%lld (16 KB)", (long long)r.ftl->lpnAt(ppn),
                                (long long)r.ftl->lpnAt(ppn) * r.cfg.luPerIu, (long long)r.ftl->lpnAt(ppn) * r.cfg.luPerIu + r.cfg.luPerIu - 1);
                else if (st == PageState::Valid) ImGui::Text("valid: holds LBA %lld", (long long)r.ftl->lpnAt(ppn));
                else if (st == PageState::Invalid) ImGui::TextUnformatted("invalid: an old copy, garbage until the block is erased");
                else ImGui::TextUnformatted("free: erased, ready to program");
                ImGui::EndTooltip();
            }
        }
        if (active) {
            const float w = float(blk.capacity) * (cell + gap) - gap;
            dl->AddRect(ImVec2(o.x - 3, o.y - 3), ImVec2(o.x + w + 3, o.y + cell + 3), cActive, 6.0f, 0, 2.0f);
        }
        ImGui::Dummy(ImVec2(float(ppb) * (cell + gap), cell));
        ImGui::Spacing();
    }
    ImGui::TextDisabled(r.cfg.luPerIu > 1 ? "big text = the LBAs (one IU) stored on the page,  x = invalid,  small number = PPN"
                                          : "big number = LBA stored on the page,  x = invalid,  - = unused in SLC mode,  small number = PPN");
    ImGui::TextDisabled("white box = active block,  amber outline = changed by the last step.  Hover any page for details.");
}

// Step 1: one column per die, so striping is visible at a glance
static void drawDies(Runner& r) {
    const Nand& n = r.ftl->nand();
    const uint32_t ppb = n.pagesPerBlock(), dies = r.ftl->numDies();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float cell = 40.0f, gap = 5.0f, label = 74.0f, colW = label + float(ppb) * (cell + gap) + 28.0f;
    const ImU32 dieCol[4] = {IM_COL32(120, 170, 255, 255), IM_COL32(255, 170, 90, 255), IM_COL32(150, 220, 140, 255), IM_COL32(230, 130, 220, 255)};
    const ImU32 cFree = IM_COL32(38, 42, 52, 255), cValid = IM_COL32(52, 178, 124, 255), cInvalid = IM_COL32(184, 78, 72, 255),
                cChanged = IM_COL32(255, 190, 60, 255);
    const ImVec2 o = ImGui::GetCursorScreenPos();
    const uint32_t rows = n.numBlocks() / dies;
    for (uint32_t d = 0; d < dies; ++d) {
        const float x = o.x + float(d) * colW;
        char head[64];
        std::snprintf(head, sizeof head, "Die %u   (channel %u)", d, r.ftl->channelOf(d));
        dl->AddText(ImVec2(x, o.y), dieCol[d % 4], head);
        for (uint32_t k = 0; k < rows; ++k) {
            const uint32_t b = d + k * dies;                      // blocks interleave: block b lives on die b % dies
            const Block& blk = n.block(b);
            const float y = o.y + 26.0f + float(k) * (cell + 12.0f);
            char bl[48];
            std::snprintf(bl, sizeof bl, "B%-2u e%u", b, blk.eraseCount);
            dl->AddText(ImVec2(x, y + cell / 2 - 8), IM_COL32(200, 205, 215, 255), bl);
            const bool active = int64_t(b) == r.ftl->activeBlock(d);
            for (uint32_t p = 0; p < ppb; ++p) {
                const uint64_t ppn = uint64_t(b) * ppb + p;
                const ImVec2 p0(x + label + float(p) * (cell + gap), y), p1(p0.x + cell, p0.y + cell);
                const PageState st = blk.pages[p];
                dl->AddRectFilled(p0, p1, st == PageState::Valid ? cValid : st == PageState::Invalid ? cInvalid : cFree, 5.0f);
                const bool changed = ppn < r.prevState.size() && (r.prevState[ppn] != st || r.prevLpn[ppn] != r.ftl->lpnAt(ppn));
                if (changed) dl->AddRect(p0, p1, cChanged, 4.0f, 0, 3.0f);
                char txt[16] = "";
                if (st == PageState::Valid) std::snprintf(txt, sizeof txt, "%lld", (long long)r.ftl->lpnAt(ppn));
                else if (st == PageState::Invalid) std::snprintf(txt, sizeof txt, "x");
                const ImVec2 ts = ImGui::CalcTextSize(txt);
                dl->AddText(ImVec2(p0.x + (cell - ts.x) / 2, p0.y + (cell - ts.y) / 2), IM_COL32(255, 255, 255, 235), txt);
            }
            if (active) {
                const float w = float(ppb) * (cell + gap) - gap;
                dl->AddRect(ImVec2(x + label - 3, y - 3), ImVec2(x + label + w + 3, y + cell + 3), IM_COL32(255, 255, 255, 255), 6.0f, 0, 2.0f);
            }
        }
    }
    ImGui::Dummy(ImVec2(float(dies) * colW, 26.0f + float(rows) * (cell + 12.0f)));
    ImGui::TextDisabled("number = LBA on the page,  x = invalid,  e = erase count,  white box = that die's active block,  amber = changed by the last step");
}

// Step 1: per-die / per-channel busy time and the parallel speedup
static void drawDieTiming(Runner& r) {
    ImGui::SeparatorText("Busy time: every die works at the same time");
    const uint32_t dies = r.ftl->numDies();
    uint64_t most = 1;
    for (uint32_t d = 0; d < dies; ++d) most = std::max(most, r.ftl->dieBusyUs(d));
    for (uint32_t d = 0; d < dies; ++d) {
        char l[48]; std::snprintf(l, sizeof l, "%.1f ms", double(r.ftl->dieBusyUs(d)) / 1000.0);
        ImGui::Text("die %u", d); ImGui::SameLine(80);
        ImGui::ProgressBar(float(double(r.ftl->dieBusyUs(d)) / double(most)), ImVec2(420, 0), l);
    }
    for (uint32_t c = 0; c < r.cfg.channels; ++c) {
        char l[48]; std::snprintf(l, sizeof l, "%.2f ms of transfers", double(r.ftl->channelBusyUs(c)) / 1000.0);
        ImGui::Text("ch %u", c); ImGui::SameLine(80);
        ImGui::ProgressBar(float(double(r.ftl->channelBusyUs(c)) / double(most)), ImVec2(420, 0), l);
    }
    const double serial = double(r.ftl->stats.simTimeUs) / 1000.0, parallel = double(r.ftl->makespanUs()) / 1000.0;
    ImGui::Text("one die doing everything: %.1f ms     4 dies in parallel (busiest die): %.1f ms     speedup %.1fx",
                serial, parallel, parallel > 0 ? serial / parallel : 0.0);
}

// Step 2: queue-depth sweep and GC tail latency, computed once with the real FTL
static void drawQueueDepth(Runner&) {
    struct Data { bool ready = false; double qd[6], iops[6], p50[6], p99[6]; std::vector<double> idx, lat; double tp50 = 0, tp99 = 0, tmax = 0; };
    static Data D;
    if (!D.ready) {
        const uint32_t qds[6] = {1, 2, 4, 8, 16, 32};
        for (int i = 0; i < 6; ++i) {
            Config c; c.slcBlocks = 0; c.channels = 2; c.diesPerChannel = 2; c.timing = {80, 2500, 3000}; c.channelXferUs = 10;
            WorkloadConfig wl; wl.pattern = Pattern::Sequential; wl.precondition = false;
            const QdResult q = runQueueDepth(c, wl, qds[i], 2000);
            D.qd[i] = i; D.iops[i] = q.iops; D.p50[i] = double(q.p50Us) / 1000.0; D.p99[i] = double(q.p99Us) / 1000.0;
        }
        Config c; c.slcBlocks = 0; c.channels = 2; c.diesPerChannel = 2; c.timing = {80, 2500, 3000}; c.channelXferUs = 10;
        WorkloadConfig wl; wl.pattern = Pattern::UniformRandom; wl.precondition = true;
        const QdResult q = runQueueDepth(c, wl, 1, 20000);
        for (size_t i = 0; i < q.latenciesUs.size(); ++i) { D.idx.push_back(double(i)); D.lat.push_back(double(q.latenciesUs[i]) / 1000.0); }
        D.tp50 = double(q.p50Us) / 1000.0; D.tp99 = double(q.p99Us) / 1000.0; D.tmax = double(q.maxUs) / 1000.0;
        D.ready = true;
    }
    static const char* labels[6] = {"1", "2", "4", "8", "16", "32"};
    ImGui::SeparatorText("Queue depth: 4 dies, 4 KB sequential writes (runQueueDepth)");
    ImGui::TextWrapped("The host keeps QD commands in flight. One command can only keep one die busy, so 4 dies need QD >= 4. "
                       "Past that, IOPS stays flat and the extra commands just wait: latency x IOPS = QD (Little's law).");
    const float w = (ImGui::GetContentRegionAvail().x - 12) / 2;
    if (ImPlot::BeginPlot("IOPS vs queue depth", ImVec2(w, 300))) {
        ImPlot::SetupAxes("queue depth", "IOPS");
        ImPlot::SetupAxisTicks(ImAxis_X1, D.qd, 6, labels);
        ImPlot::SetupAxisLimits(ImAxis_Y1, 0, 1800, ImPlotCond_Always);
        ImPlot::SetNextMarkerStyle(ImPlotMarker_Circle, 5);
        ImPlot::PlotLine("IOPS", D.qd, D.iops, 6);
        ImPlot::EndPlot();
    }
    ImGui::SameLine();
    if (ImPlot::BeginPlot("Latency vs queue depth", ImVec2(w, 300))) {
        ImPlot::SetupAxes("queue depth", "latency (ms)");
        ImPlot::SetupAxisTicks(ImAxis_X1, D.qd, 6, labels);
        ImPlot::SetupAxisLimits(ImAxis_Y1, 0, 22, ImPlotCond_Always);
        ImPlot::SetNextMarkerStyle(ImPlotMarker_Circle, 5);
        ImPlot::PlotLine("median (p50)", D.qd, D.p50, 6);
        ImPlot::SetNextMarkerStyle(ImPlotMarker_Square, 4);
        ImPlot::PlotLine("p99", D.qd, D.p99, 6);
        ImPlot::EndPlot();
    }
    ImGui::SeparatorText("GC tail latency: 20,000 random 4 KB writes on a full drive, QD 1");
    ImGui::TextWrapped("Most writes take one program (2.5 ms). The unlucky ones land on a die that is busy with garbage collection "
                       "and wait for the whole GC: median %.1f ms, p99 %.0f ms, worst %.0f ms.", D.tp50, D.tp99, D.tmax);
    if (ImPlot::BeginPlot("Latency of every write", ImVec2(-1, 300))) {
        ImPlot::SetupAxes("write number", "latency (ms, log scale)");
        ImPlot::SetupAxisScale(ImAxis_Y1, ImPlotScale_Log10);
        ImPlot::SetupAxisLimits(ImAxis_Y1, 1, 400, ImPlotCond_Always);
        ImPlot::SetNextMarkerStyle(ImPlotMarker_Circle, 1.5f);
        ImPlot::PlotScatter("each write", D.idx.data(), D.lat.data(), int(D.idx.size()));
        ImPlot::PlotInfLines("p50", &D.tp50, 1, ImPlotInfLinesFlags_Horizontal);
        ImPlot::PlotInfLines("p99", &D.tp99, 1, ImPlotInfLinesFlags_Horizontal);
        ImPlot::EndPlot();
    }
}

// Step 3: the IU trade-off on a bigger drive (same LBA capacity for every IU size)
static void drawIuTradeoff(Runner&) {
    struct Data { bool ready = false; double x[4] = {0, 1, 2, 3}, mapKb[4], amp[8]; };
    static Data D;
    if (!D.ready) {
        const uint32_t lus[4] = {1, 2, 4, 8};
        for (int i = 0; i < 4; ++i) {
            for (int mode = 0; mode < 2; ++mode) {
                Config c; c.blocks = 512 / lus[i]; c.slcBlocks = 0; c.luPerIu = lus[i];
                Ftl ftl(c);
                NvmeController ctrl(ftl);
                auto run = [&](NvmeCommand cmd) { ctrl.submit(cmd); ctrl.process(1); NvmeCompletion d{}; while (ctrl.popCompletion(d)) {} };
                const uint64_t n = ftl.logicalPages() / 4 * 4;
                for (uint64_t l = 0; l < n; l += 4) run({0, NvmeOpcode::Write, l, 3});
                ftl.stats = Stats{};
                Rng rng(7);
                for (uint64_t k = 0; k < 30000; ++k)
                    run(mode == 0 ? NvmeCommand{0, NvmeOpcode::Write, rng.below(n), 0} : NvmeCommand{0, NvmeOpcode::Write, (k * 4) % n, 3});
                D.amp[mode * 4 + i] = double(ftl.stats.nandWrites) * lus[i] / double(ftl.stats.hostWrites);
                D.mapKb[i] = double(ftl.mapEntries()) * 4 / 1024.0;
            }
        }
        D.ready = true;
    }
    static const char* labels[4] = {"4 KB IU", "8 KB IU", "16 KB IU", "32 KB IU"};
    static const char* series[2] = {"4 KB random writes", "16 KB aligned writes"};
    ImGui::SeparatorText("The trade-off on a bigger drive (same capacity for every IU size)");
    ImGui::TextWrapped("Bigger IUs shrink the map that has to fit in DRAM (at 122 TB: ~120 GB with 4 KB IUs, ~30 GB with 16 KB). "
                       "Large aligned writes pay nothing for it; small random writes rewrite a whole IU every time.");
    const float w = (ImGui::GetContentRegionAvail().x - 12) / 2;
    if (ImPlot::BeginPlot("Map size (KB of DRAM)", ImVec2(w, 280))) {
        ImPlot::SetupAxes(nullptr, "KB");
        ImPlot::SetupAxisTicks(ImAxis_X1, D.x, 4, labels);
        ImPlot::SetupAxisLimits(ImAxis_Y1, 0, D.mapKb[0] * 1.15, ImPlotCond_Always);
        ImPlot::PlotBars("map", D.x, D.mapKb, 4, 0.6);
        ImPlot::EndPlot();
    }
    ImGui::SameLine();
    if (ImPlot::BeginPlot("NAND bytes written per host byte", ImVec2(w, 280))) {
        ImPlot::SetupAxes(nullptr, "x");
        ImPlot::SetupAxisTicks(ImAxis_X1, D.x, 4, labels);
        ImPlot::SetupAxisLimits(ImAxis_Y1, 0, *std::max_element(D.amp, D.amp + 8) * 1.15, ImPlotCond_Always);
        ImPlot::PlotBarGroups(series, D.amp, 2, 4, 0.7);
        ImPlot::EndPlot();
    }
}

static void drawMappingAndStats(Runner& r) {
    const Stats& s = r.ftl->stats;
    const uint32_t lu = r.cfg.luPerIu;
    ImGui::SeparatorText(lu > 1 ? "Mapping table (l2p): one entry per IU -> PPN" : "Mapping table (l2p): LBA -> PPN");
    int shown = 0;
    for (uint64_t l = 0; l < r.ftl->logicalPages(); l += lu) {
        const int64_t ppn = r.ftl->ppnOf(l);
        if (ppn < 0) continue;
        if (shown % (lu > 1 ? 4 : 8)) ImGui::SameLine();
        if (lu > 1) ImGui::Text("IU %llu (LBA %llu-%llu) -> %-3lld   ", (unsigned long long)(l / lu), (unsigned long long)l,
                                (unsigned long long)(l + lu - 1), (long long)ppn);
        else ImGui::Text("%2llu -> %-3lld", (unsigned long long)l, (long long)ppn);
        ++shown;
    }
    if (!shown) ImGui::TextDisabled("(nothing mapped yet)");
    ImGui::TextDisabled("%llu LBAs on this drive; unmapped LBAs aren't listed", (unsigned long long)r.ftl->logicalPages());

    ImGui::SeparatorText("Counters");
    ImGui::Text(r.cfg.luPerIu > 1 ? "host LBAs written %llu   NAND pages written %llu   (WAF in bytes %.2f)   GC runs %llu   pages migrated by GC %llu"
                                  : "host writes %llu   NAND writes %llu   WAF %.2f   GC runs %llu   pages migrated by GC %llu",
                (unsigned long long)s.hostWrites, (unsigned long long)s.nandWrites,
                r.cfg.luPerIu > 1 && s.hostWrites ? double(s.nandWrites) * r.cfg.luPerIu / double(s.hostWrites) : s.waf(),
                (unsigned long long)s.gcRuns, (unsigned long long)s.migratedPages);
    if (r.cfg.slcBlocks)
        ImGui::Text("SLC writes %llu   QLC writes %llu   folds %llu   absorbed %llu   QLC writes per host write %.2f",
                    (unsigned long long)s.slcWrites, (unsigned long long)s.qlcWrites, (unsigned long long)s.folds,
                    (unsigned long long)s.absorbedPages, s.qlcPerHost());
    if (lu > 1)
        ImGui::Text("read-modify-write reads %llu   NAND bytes written per host byte %.2f   map entries %llu (for %llu LBAs)",
                    (unsigned long long)s.rmwReads, s.hostWrites ? double(s.nandWrites) * lu / double(s.hostWrites) : 0.0,
                    (unsigned long long)r.ftl->mapEntries(), (unsigned long long)r.ftl->logicalPages());
    ImGui::Text("simulated time %.3f ms", double(s.simTimeUs) / 1000.0);
}

// Full-window test-case view.
static void window(Runner& r) {
    if (!r.ftl) r.select(0);
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus;
    if (!ImGui::Begin("NAND FTL Simulator: test cases, one NVMe command at a time###testcases", nullptr, flags)) {
        ImGui::End();
        return;
    }

    // Left column: scenario buttons
    ImGui::BeginChild("list", ImVec2(290, 0), ImGuiChildFlags_Borders);
    ImGui::TextDisabled("Pick a test case");
    for (size_t i = 0; i < r.scenarios.size(); ++i) {
        const bool sel = int(i) == r.current;
        if (sel) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyle().Colors[ImGuiCol_ButtonActive]);
        if (ImGui::Button(r.scenarios[i].name, ImVec2(-1, 0))) r.select(int(i));
        if (sel) ImGui::PopStyleColor();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
        ImGui::TextWrapped("%s", r.scenarios[i].summary);
        ImGui::PopStyleColor();
        ImGui::Spacing();
    }
    ImGui::EndChild();
    ImGui::SameLine();

    // Right: the selected scenario
    ImGui::BeginChild("detail", ImVec2(0, 0));
    const Scenario& sc = r.scenarios[size_t(r.current)];
    const int total = int(sc.steps.size());
    ImGui::Text("%s", sc.name);
    ImGui::SameLine();
    ImGui::TextDisabled("  drive: %s", sc.drive == Drive::Tiny ? "4 blocks x 4 pages, 8 LBAs (TC1-TC7)"
                                     : sc.drive == Drive::Slc ? "8 blocks x 8 pages, B0-B1 SLC, 36 LBAs (TC-S / TC-N)"
                                     : sc.drive == Drive::Geo ? "2 channels x 2 dies, 16 blocks x 4 pages, 48 LBAs (TC-G)"
                                                              : "8 blocks x 4 pages, 16 KB IU = 4 LBAs per page, 96 LBAs (TC-I)");
    if (total == 0) {                                  // chart-only scenario (Step 2)
        sc.extra(r);
        ImGui::EndChild();
        ImGui::End();
        return;
    }
    if (ImGui::Button("Restart")) r.runTo(0);
    ImGui::SameLine();
    ImGui::BeginDisabled(r.done == 0);
    if (ImGui::Button("< Back")) r.runTo(r.done - 1);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(r.done >= total);
    if (ImGui::Button("Next step >")) r.runTo(r.done + 1);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::Text("   step %d of %d", r.done, total);

    // What happened in the last step
    ImGui::SeparatorText("What just happened");
    if (r.done == 0) {
        ImGui::TextWrapped("Empty drive. Press \"Next step\" to send the first NVMe command. Upcoming: %s.", sc.steps[0].title);
    } else {
        const Step& st = sc.steps[size_t(r.done - 1)];
        ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.4f, 1), "Step %d: %s", r.done, st.title);
        for (const Result& res : r.lastResults) {
            const ImVec4 col = res.status != NvmeStatus::Success ? ImVec4(1, 0.45f, 0.4f, 1)
                             : res.latencyUs > 1000 ? ImVec4(1, 0.7f, 0.3f, 1) : ImVec4(0.6f, 0.85f, 1, 1);
            if (res.cmd.opc == NvmeOpcode::Write || res.cmd.opc == NvmeOpcode::Read || res.cmd.opc == NvmeOpcode::DatasetMgmt)
                ImGui::TextColored(col, "  NVMe %-20s cid %-3u slba %-3llu nlb %u  (LBAs %llu-%llu)  ->  status 0x%02X, %llu us",
                                   opName(res.cmd.opc), res.cid, (unsigned long long)res.cmd.slba, res.cmd.nlb,
                                   (unsigned long long)res.cmd.slba, (unsigned long long)(res.cmd.slba + res.cmd.nlb),
                                   res.status, (unsigned long long)res.latencyUs);
            else
                ImGui::TextColored(col, "  NVMe %-20s cid %-3u  ->  status 0x%02X, %llu us",
                                   opName(res.cmd.opc), res.cid, res.status, (unsigned long long)res.latencyUs);
        }
        if (st.idleUs) ImGui::TextColored(ImVec4(0.5f, 0.9f, 0.6f, 1), "  host idle -> background folding used %llu us",
                                          (unsigned long long)r.lastIdleSpent);
        ImGui::PushTextWrapPos(0);
        ImGui::TextUnformatted(st.explain);
        ImGui::PopTextWrapPos();
        if (r.done < total) ImGui::TextDisabled("Next: %s", sc.steps[size_t(r.done)].title);
        else ImGui::TextDisabled("End of this test case.");
    }

    ImGui::SeparatorText("The flash: every block and page");
    if (sc.drive == Drive::Geo) drawDies(r);
    else drawDrive(r);
    drawMappingAndStats(r);
    if (sc.extra) sc.extra(r);
    ImGui::EndChild();
    ImGui::End();
}

}  // namespace scn
