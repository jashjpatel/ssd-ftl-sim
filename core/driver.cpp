#include "driver.hpp"
#include <algorithm>
#include <cstring>
#include <stdexcept>

NvmeDriver::NvmeDriver(PcieNvmeDevice& dev, HostMemory& mem, Options opt)
    : dev_(dev), mem_(mem), opt_(opt), irqPending_(PcieNvmeDevice::kMaxQueues, false) {
    // MSI-X "top half": runs the moment the drive raises vector v. Real handlers do as little as
    // possible here (note it, return); the completions are processed later in reap().
    dev_.onInterrupt = [this](uint16_t vector) {
        ++irqs_;
        if (vector < irqPending_.size()) irqPending_[vector] = true;
    };
}

uint64_t NvmeDriver::alloc(uint64_t bytes) {
    const uint64_t page = PcieNvmeDevice::kPageBytes;
    const uint64_t at = (next_ + page - 1) / page * page;   // round up to a page boundary
    next_ = at + bytes;
    if (next_ > mem_.size()) throw std::out_of_range("NvmeDriver: host memory too small");
    return at;
}

bool NvmeDriver::waitReady(bool wantReady) {
    // real drivers wait up to CAP.TO x 500 ms; the simulated drive answers at once
    for (int tries = 0; tries < 1000; ++tries) {
        const uint64_t csts = dev_.mmioRead(NvmeReg::CSTS);
        if (csts & 2) return false;                          // CFS: controller fatal status
        if (bool(csts & 1) == wantReady) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Bring-up
// ---------------------------------------------------------------------------
bool NvmeDriver::init() {
    ready_ = false;
    io_.clear();
    done_.clear();
    next_ = 0;

    // 1. reset: disable the controller and wait until it says it's no longer ready
    dev_.mmioWrite(NvmeReg::CC, 0);
    if (!waitReady(false)) return false;

    // 2. read capabilities: the largest queue it allows
    const uint64_t cap = dev_.mmioRead(NvmeReg::CAP);
    const uint16_t maxEntries = uint16_t((cap & 0xFFFF) + 1);
    opt_.queueDepth = std::min<uint16_t>(std::max<uint16_t>(opt_.queueDepth, 2), maxEntries);

    // 3. admin queue pair in host memory
    const uint16_t adminSize = 32;
    admin_ = QueuePair{};
    admin_.qid = 0;
    admin_.size = adminSize;
    admin_.sqBase = alloc(uint64_t(adminSize) * sizeof(SqEntry));
    admin_.cqBase = alloc(uint64_t(adminSize) * sizeof(CqEntry));
    admin_.dataBuf = alloc(uint64_t(PcieNvmeDevice::kMdtsPages) * PcieNvmeDevice::kPageBytes);
    admin_.prpList = alloc(PcieNvmeDevice::kPageBytes);
    std::vector<uint8_t> zero(uint64_t(adminSize) * sizeof(CqEntry), 0);
    mem_.write(admin_.cqBase, zero.data(), zero.size());     // old memory must not look like completions

    // 4. TODO D1: tell the controller where the admin queues are, then enable it.

    //   a. AQA: admin queue sizes, both 0-based: CQ size - 1 in bits 27:16, SQ size - 1 in bits 11:0
    dev_.mmioWrite(NvmeReg::AQA, uint32_t(adminSize - 1) << 16 | uint32_t(adminSize - 1));
     //   b. ASQ / ACQ: the admin SQ and CQ base addresses (admin_.sqBase, admin_.cqBase)
    dev_.mmioWrite(NvmeReg::ASQ, admin_.sqBase);
    dev_.mmioWrite(NvmeReg::ACQ, admin_.cqBase);
     //   c. CC: EN (bit 0) = 1, plus the entry sizes: IOSQES = 6 in bits 19:16 (2^6 = 64-byte SQ entries) and IOCQES = 4 in bits 23:20 (2^4 = 16-byte CQ entries)
    dev_.mmioWrite(NvmeReg::CC, 1u | (6u << 16) | (4u << 20));
    //   d. wait until the controller says it's ready: if (!waitReady(true)) return false;
    //   (it's your MiniHost::enable() from Step 4's tests, plus the wait)
    if (!waitReady(true)) return false;

    // 5. Identify Controller: model name and max transfer size
    SqEntry id{};
    id.opc = AdminOpcode::Identify;
    id.cdw10 = 1;
    id.prp1 = admin_.dataBuf;
    if (submitAndWait(admin_, id) != 0) return false;
    char mn[41] = {};
    mem_.read(admin_.dataBuf + 24, mn, 40);
    model_ = mn;
    model_.erase(model_.find_last_not_of(' ') + 1);
    uint8_t mdts = 0;
    mem_.read(admin_.dataBuf + 77, &mdts, 1);
    mdtsBlocks_ = mdts ? (1u << mdts) : 1024;                 // 2^MDTS pages (0 = no limit)
    mdtsBlocks_ = std::min(mdtsBlocks_, PcieNvmeDevice::kMdtsPages);

    // 6. Identify Namespace 1: how many blocks, and how big each one is
    SqEntry ns{};
    ns.opc = AdminOpcode::Identify;
    ns.cdw10 = 0;
    ns.nsid = 1;
    ns.prp1 = admin_.dataBuf;
    if (submitAndWait(admin_, ns) != 0) return false;
    mem_.read(admin_.dataBuf, &nsze_, 8);
    uint32_t lbaf0 = 0;
    mem_.read(admin_.dataBuf + 128, &lbaf0, 4);
    lbaBytes_ = 1u << ((lbaf0 >> 16) & 0xFF);

    // 7. one I/O queue pair per core: completion queue first (it must exist), then the submission queue
    for (uint16_t c = 0; c < opt_.ioQueues && c + 1 < PcieNvmeDevice::kMaxQueues; ++c) {
        QueuePair q;
        q.qid = uint16_t(c + 1);
        q.size = opt_.queueDepth;
        q.sqBase = alloc(uint64_t(q.size) * sizeof(SqEntry));
        q.cqBase = alloc(uint64_t(q.size) * sizeof(CqEntry));
        q.dataBuf = alloc(uint64_t(PcieNvmeDevice::kMdtsPages) * PcieNvmeDevice::kPageBytes);
        q.prpList = alloc(PcieNvmeDevice::kPageBytes);
        std::vector<uint8_t> z(uint64_t(q.size) * sizeof(CqEntry), 0);
        mem_.write(q.cqBase, z.data(), z.size());

        SqEntry cq{};
        cq.opc = AdminOpcode::CreateIoCq;
        cq.prp1 = q.cqBase;
        cq.cdw10 = uint32_t(q.size - 1) << 16 | q.qid;
        cq.cdw11 = uint32_t(q.qid) << 16 | 2 | 1;            // MSI-X vector = qid, interrupts on, contiguous
        if (submitAndWait(admin_, cq) != 0) return false;

        SqEntry sq{};
        sq.opc = AdminOpcode::CreateIoSq;
        sq.prp1 = q.sqBase;
        sq.cdw10 = uint32_t(q.size - 1) << 16 | q.qid;
        sq.cdw11 = uint32_t(q.qid) << 16 | 1;                // completions go to CQ qid; contiguous
        if (submitAndWait(admin_, sq) != 0) return false;
        io_.push_back(q);
    }
    ready_ = !io_.empty();
    return ready_;
}

bool NvmeDriver::shutdown() {
    const uint64_t cc = dev_.mmioRead(NvmeReg::CC);
    dev_.mmioWrite(NvmeReg::CC, (cc & ~(3ull << 14)) | (1ull << 14));   // SHN = 01: normal shutdown
    ready_ = false;
    for (int tries = 0; tries < 1000; ++tries)
        if (((dev_.mmioRead(NvmeReg::CSTS) >> 2) & 3) == 2) return true;   // SHST = 10: complete
    return false;
}

// ---------------------------------------------------------------------------
// Queues
// ---------------------------------------------------------------------------
void NvmeDriver::submit(QueuePair& q, const SqEntry& e) {
    // TODO D2: hand one command to the drive. It's the host's half of your P1 + P2:
    //   a. write the 64-byte entry into the SQ ring at slot sqTail   (mem_.write(address, &e, sizeof e))
    //   b. move sqTail forward by one, wrapping at q.size
    //   c. ring this queue's SQ tail doorbell with the new tail: offset NvmeReg::DOORBELL + 8 * qid
    //      (the drive fetches and runs the command right inside that mmioWrite)
    // write the SQ command into the ring... host is writing the command to its own memory in the next empty slot
    // host writes slot tail
    mem_.write (q.sqBase + uint64_t(q.sqTail) * sizeof(SqEntry), &e, sizeof e); 
    // increment tail... wrapping to 0 at the end of the ring
    q.sqTail = uint16_t((q.sqTail + 1) % q.size);
    // write a value to a memory address on the SSD
    // tell the SSD that commands are ready up to sqTail
    dev_.mmioWrite(NvmeReg::DOORBELL + 8u * q.qid, q.sqTail);
    ++commands_;
}

void NvmeDriver::reap(QueuePair& q) {
    // TODO D3: collect every NEW completion in this queue's CQ. It's the host's half of your P3:
    //   loop:
    //     a. read the 16-byte entry at slot cqHead            (mem_.read(address, &c, sizeof c))
    //     b. if its phase bit (c.status & 1) doesn't match q.phase, it's old: stop
    //     c. record it: done_[c.cid] = c.status >> 1           (the status without the phase bit)
    //     d. move cqHead forward (wrap at q.size); if it wrapped to 0, flip q.phase
    //   then, if you took any: ring the CQ head doorbell (DOORBELL + 8 * qid + 4) with cqHead,
    //   so the drive knows those slots are free again
    bool any = false;
    for (;;) {
        CqEntry c{};
        mem_.read(q.cqBase + uint64_t(q.cqHead) * sizeof(CqEntry), &c, sizeof c);
        if (bool(c.status & 1) != q.phase) break;
        done_[c.cid] = uint16_t(c.status >> 1);
        q.cqHead = uint16_t((q.cqHead + 1) % q.size);
        if (q.cqHead == 0) q.phase = !q.phase;
        any = true;
    }
    if (any) dev_.mmioWrite(NvmeReg::DOORBELL + 8u * q.qid + 4, q.cqHead);
    (void)q;
}

void NvmeDriver::setPrps(QueuePair& q, SqEntry& e, uint32_t pages) {
    // TODO D4: fill in the PRPs, the host's half of your P4. The data is in q.dataBuf:
    //   page k sits at q.dataBuf + k * kPageBytes.
    //   - always: prp1 = page 0
    //   - exactly 2 pages: prp2 = page 1
    //   - more than 2: write the addresses of pages 1..n-1 as 8-byte entries into q.prpList
    //     (entry k - 1 = page k), and set prp2 = q.prpList
    e.prp1 = q.dataBuf;
    // exactly 2 pages: prp2 is page 1
    if (pages == 2) e.prp2 = q.dataBuf + PcieNvmeDevice::kPageBytes;
    // more than 2: write a list of page addresses, and prp2 points at the list
    else if (pages > 2) {
        for (uint32_t k = 1; k < pages; ++k) {
            const uint64_t page = q.dataBuf + uint64_t(k) * PcieNvmeDevice::kPageBytes;
            mem_.write(q.prpList + uint64_t(k - 1) * 8, &page, 8);
        }
        e.prp2 = q.prpList;
    }
}

uint16_t NvmeDriver::submitAndWait(QueuePair& q, SqEntry e) {
    e.cid = ++nextCid_;
    if (e.nsid == 0 && q.qid != 0) e.nsid = 1;
    submit(q, e);
    const uint16_t vector = q.qid;
    // "bottom half": the drive has interrupted us (or will); process completions until ours is in
    for (int spins = 0; spins < 1000 && !done_.count(e.cid); ++spins) {
        if (!irqPending_[vector]) continue;
        irqPending_[vector] = false;
        reap(q);
    }
    auto it = done_.find(e.cid);
    if (it == done_.end()) return kNotReady;                  // no completion: treat as a timeout
    const uint16_t status = it->second;
    done_.erase(it);
    return status;
}

// ---------------------------------------------------------------------------
// Block API
// ---------------------------------------------------------------------------
uint16_t NvmeDriver::write(uint64_t lba, uint32_t count, const void* buf, uint16_t core) {
    if (!ready_) return kNotReady;
    QueuePair& q = ioQueue(core);
    const uint8_t* src = static_cast<const uint8_t*>(buf);
    // TODO D5: a command can move at most mdtsBlocks_ blocks (MDTS from Identify). Split the request:
    //   loop `done` from 0 to count; each pass sends n = the smaller of (blocks left) and mdtsBlocks_,
    //   starting at block `done`. Right now it sends everything as ONE command, which fails past 32 blocks.
    for (uint32_t done = 0; done < count; ) {
        // maximum data transfer size or count - done
        const uint32_t n = std::min(count - done, mdtsBlocks_);
        mem_.write(q.dataBuf, src + uint64_t(done) * lbaBytes_, uint64_t(n) * lbaBytes_);
        SqEntry e{};
        e.opc = uint8_t(NvmeOpcode::Write);
        e.cdw10 = uint32_t(lba + done);
        e.cdw11 = uint32_t((lba + done) >> 32);
        e.cdw12 = n - 1;                                          // NLB is 0-based
        setPrps(q, e, n);
        const uint16_t st = submitAndWait(q, e);
        if (st != 0) return st;
        done += n;
    }
    return 0;
}

uint16_t NvmeDriver::read(uint64_t lba, uint32_t count, void* buf, uint16_t core) {
    if (!ready_) return kNotReady;
    QueuePair& q = ioQueue(core);
    uint8_t* dst = static_cast<uint8_t*>(buf);
    for (uint32_t done = 0; done < count; ) {
        const uint32_t n = std::min(count - done, mdtsBlocks_);
        SqEntry e{};
        e.opc = uint8_t(NvmeOpcode::Read);
        e.cdw10 = uint32_t(lba + done);
        e.cdw11 = uint32_t((lba + done) >> 32);
        e.cdw12 = n - 1;
        setPrps(q, e, n);
        const uint16_t st = submitAndWait(q, e);
        if (st != 0) return st;
        mem_.read(q.dataBuf, dst + uint64_t(done) * lbaBytes_, uint64_t(n) * lbaBytes_);
        done += n;
    }
    return 0;
}

uint16_t NvmeDriver::trim(uint64_t lba, uint32_t count, uint16_t core) {
    if (!ready_) return kNotReady;
    QueuePair& q = ioQueue(core);
    const uint32_t range[4] = {0, count, uint32_t(lba), uint32_t(lba >> 32)};   // {attributes, length, starting LBA}
    mem_.write(q.dataBuf, range, sizeof range);
    SqEntry e{};
    e.opc = uint8_t(NvmeOpcode::DatasetMgmt);
    e.prp1 = q.dataBuf;
    e.cdw10 = 0;                                              // 1 range (0-based)
    e.cdw11 = 4;                                              // AD: deallocate
    return submitAndWait(q, e);
}
