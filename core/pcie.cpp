#include "pcie.hpp"
#include <algorithm>
#include <stdexcept>

void HostMemory::read(uint64_t addr, void* dst, size_t n) const {
    if (addr > mem_.size() || n > mem_.size() - addr) throw std::out_of_range("host memory read out of range");
    std::memcpy(dst, mem_.data() + addr, n);
}
void HostMemory::write(uint64_t addr, const void* src, size_t n) {
    if (addr > mem_.size() || n > mem_.size() - addr) throw std::out_of_range("host memory write out of range");
    std::memcpy(mem_.data() + addr, src, n);
}

PcieNvmeDevice::PcieNvmeDevice(Ftl& ftl, HostMemory& host)
    : ftl_(ftl), host_(host), nvme_(ftl), sq_(kMaxQueues), cq_(kMaxQueues), irq_(kMaxQueues, 0) {}

// ---------------------------------------------------------------------------
// Registers
// ---------------------------------------------------------------------------
uint64_t PcieNvmeDevice::mmioRead(uint32_t offset) const {
    switch (offset) {
    case NvmeReg::CAP:
        // MQES (15:0) = max queue entries - 1, CQR (16) = queues must be contiguous,
        // TO (31:24) = ready timeout in 500 ms units, CSS (37) = NVM command set
        return 1023ULL | (1ULL << 16) | (1ULL << 24) | (1ULL << 37);
    case NvmeReg::VS:   return 0x00010400;          // NVMe 1.4.0
    case NvmeReg::CC:   return cc_;
    case NvmeReg::CSTS: return csts_;
    case NvmeReg::AQA:  return aqa_;
    case NvmeReg::ASQ:  return asq_;
    case NvmeReg::ACQ:  return acq_;
    default:            return 0;                   // doorbells are write-only
    }
}

void PcieNvmeDevice::mmioWrite(uint32_t offset, uint64_t value) {
    if (offset >= NvmeReg::DOORBELL) {
        // ---- doorbells: queue y's SQ tail at 0x1000 + 8y, its CQ head at 0x1000 + 8y + 4 ----
        // TODO P1: decode which doorbell this is. Doorbells are 4 bytes apart, in pairs per queue:
        //     0x1000 = SQ 0 tail, 0x1004 = CQ 0 head, 0x1008 = SQ 1 tail, 0x100C = CQ 1 head, ...
        //   index = which 4-byte slot past NvmeReg::DOORBELL   (0, 1, 2, 3, ...)
        //   qid   = which queue pair                            (0, 0, 1, 1, ...)
        //   isCq  = is it the CQ (odd slot) or the SQ (even slot)?

        // measure how far into the doorbell area it is
        const uint32_t index = (offset - NvmeReg::DOORBELL) / 4;
        // based on index determine which queue it would be in
        const uint16_t qid = uint16_t(index/2);
        // determine cq based on whether the index is odd or even
        const bool isCq = index % 2 == 1;
        if (qid >= kMaxQueues) return;
        if (!isCq) {
            Queue& q = sq_[qid];
            if (!q.valid || value >= q.size) return;      // a bad doorbell write is ignored
            q.tail = uint16_t(value);                      // "I've added commands up to here"
            processSq(qid);
        } else {
            Queue& q = cq_[qid];
            if (!q.valid || value >= q.size) return;
            q.head = uint16_t(value);                      // "I've read completions up to here"
            for (uint16_t s = 0; s < kMaxQueues; ++s)      // slots freed: resume SQs that were blocked on this CQ
                if (sq_[s].valid && sq_[s].cqid == qid) processSq(s);
        }
        return;
    }
    switch (offset) {
    case NvmeReg::CC: {
        const uint32_t old = cc_;
        cc_ = uint32_t(value);
        if (!(old & 1) && (cc_ & 1)) enable();                      // EN 0 -> 1
        if ((old & 1) && !(cc_ & 1)) { resetQueues(); csts_ = 0; }  // EN 1 -> 0: controller reset
        if (((cc_ >> 14) & 3) != 0) csts_ = (csts_ & ~0xCu) | (2u << 2);   // shutdown requested -> SHST = complete
        break;
    }
    case NvmeReg::AQA: aqa_ = uint32_t(value); break;
    case NvmeReg::ASQ: asq_ = value; break;
    case NvmeReg::ACQ: acq_ = value; break;
    default: break;                                    // read-only or unmodelled
    }
}

void PcieNvmeDevice::resetQueues() {
    for (Queue& q : sq_) q = Queue{};
    for (Queue& q : cq_) q = Queue{};
}

void PcieNvmeDevice::enable() {
    resetQueues();
    const uint16_t sqSize = uint16_t((aqa_ & 0xFFF) + 1), cqSize = uint16_t(((aqa_ >> 16) & 0xFFF) + 1);
    if (sqSize < 2 || cqSize < 2 || asq_ % kPageBytes || acq_ % kPageBytes) { csts_ = 2; return; }  // CFS: fatal
    sq_[0] = Queue{true, asq_, sqSize, 0, 0, true, 0, 0, true};
    cq_[0] = Queue{true, acq_, cqSize, 0, 0, true, 0, 0, true};
    csts_ = 1;                                        // RDY: the host may now use the admin queue
}

// ---------------------------------------------------------------------------
// Queues
// ---------------------------------------------------------------------------
void PcieNvmeDevice::processSq(uint16_t qid) {
    Queue& sq = sq_[qid];
    // TODO P2: the doorbell said "commands up to sq.tail are ready". Run every one from sq.head to sq.tail:
    //   while head hasn't caught up with tail:
    //     a. if this SQ's CQ (cq_[sq.cqid]) is FULL, stop: the host must read completions first.
    //        A ring of `size` slots is full when tail + 1 would land on head:  (tail + 1) % size == head
    //     b. fetch the command: dmaFromHost(address, &e, sizeof e). Entry k sits at base + k * 64 (sizeof(SqEntry))
    //     c. advance sq.head by one, wrapping at sq.size
    //     d. (given) execute it and post its completion
    while (sq.head != sq.tail) {
        // the head has not caught up to the tail and there is still nvme commands that the ssd hasn't done yet that the host requested
        SqEntry e{};
        uint32_t dw0 = 0;
        Queue& cq = cq_[sq.cqid];
        // the ring is full
        if((cq.tail + 1) % cq.size == cq.head){
            return;
        }
        // copy a 64-byte nvme command from the host's memory into the SSD
        dmaFromHost(sq.base + uint64_t(sq.head) * sizeof(SqEntry), &e, sizeof e);
        // increment the head by one because the current nvme command has been fetched and put into the SSD
        sq.head = uint16_t((sq.head + 1) % sq.size);
        // process the command
        const uint16_t status = qid == 0 ? executeAdmin(e, dw0) : executeIo(e);
        postCompletion(sq.cqid, CqEntry{dw0, 0, sq.head, qid, e.cid, status});
    }
}

void PcieNvmeDevice::postCompletion(uint16_t cqid, CqEntry cqe) {
    Queue& cq = cq_[cqid];
    // TODO P3: post one completion. The host can't tell new entries from old ones it already read,
    //   because the ring is reused, so every entry carries a PHASE TAG bit (bit 0 of status):
    //   1 on the first pass through the ring, 0 on the second, 1 on the third, ...
    //   a. set bit 0 of cqe.status to cq.phase (clear it first: cqe.status & ~1u)
    //   b. DMA it to host memory at base + tail * 16 (sizeof(CqEntry))       (given below)
    //   c. advance cq.tail, wrapping at cq.size; if it wrapped to 0, flip cq.phase
    //   d. if interrupts are enabled (cq.ien): count one on irq_[cq.vector] and call onInterrupt(cq.vector) if it's set

    // stamp the phase bit (bit 0) to differentiate this new entry from the previous
    cqe.status = uint16_t((cqe.status & ~1u) | (cq.phase ? 1u : 0u));
    // copy the completion into the host's completion queue at slot tail
    dmaToHost(cq.base + uint64_t(cq.tail) * sizeof(CqEntry), &cqe, sizeof cqe);

    // move tail to the next slot, wrapping to 0 at the end of the ring
    cq.tail = uint16_t((cq.tail + 1) % cq.size);
    // wrapped around: flip the phase for the next lap
    if (cq.tail == 0) cq.phase = !cq.phase;
    // interrupt the host so it knows a completion is waiting
    if (cq.ien) {
        ++irq_[cq.vector];
        if (onInterrupt) onInterrupt(cq.vector);
    }
}

// Address of the i-th 4 KB page of a command's data (PRP rules, NVMe 1.4 section 4.3, page-aligned case)
uint64_t PcieNvmeDevice::prpPage(const SqEntry& e, uint32_t i, uint32_t pages) const {
    // TODO P4: where is page i of this command's data? (PRP = Physical Region Page)
    //   The host's buffer pages don't have to be next to each other, so the command says where each one is:
    //   - page 0 is always at PRP1
    if(pages == 1){
       // e.prp1 = address of first page;
       return e.prp1;
    }

    if(pages == 2){
        // e.prp1 = address of first page;
        // e.prp2 = address of second page;
        if(i == 0){
            return e.prp1;
        }
        return e.prp2;
    }

    if(pages >= 2){
        // e.prp1 = address of first page;
        // e.prp2 = list of 8 byte page addresses
        if(i == 0){
            return e.prp1;
        }
        uint64_t entry = 0;
        host_.read(e.prp2 + uint64_t(i - 1) * 8, &entry, 8);
        return entry;
    }
    //   - if the command has exactly 2 pages, PRP2 is the address of page 1
    //   - if it has more than 2, PRP2 points at a LIST of 8-byte page addresses in host memory:
    //       list entry 0 = page 1, entry 1 = page 2, ...  -> page i is list entry i - 1, at prp2 + (i - 1) * 8
    //       read it with host_.read(address, &entry, 8)
    (void)pages;
    return e.prp1 + uint64_t(i) * kPageBytes;           // placeholder: assumes the pages are contiguous (they may not be)
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------
static void putString(uint8_t* dst, const char* s, size_t width) {   // ASCII, space padded (spec style)
    std::memset(dst, ' ', width);
    std::memcpy(dst, s, std::min(width, std::strlen(s)));
}

uint16_t PcieNvmeDevice::executeAdmin(const SqEntry& e, uint32_t& dw0) {
    (void)dw0;
    switch (e.opc) {
    case AdminOpcode::Identify: {
        uint8_t buf[kPageBytes] = {};
        const uint32_t cns = e.cdw10 & 0xFF;
        if (cns == 1) {                                         // Identify Controller
            const uint16_t vid = 0x25E2;                        // a made-up PCI vendor id
            std::memcpy(buf + 0, &vid, 2);
            putString(buf + 4, "JP0000000001", 20);             // serial number
            putString(buf + 24, "Jash FTL Sim QLC NVMe SSD", 40);   // model number
            putString(buf + 64, "STEP4", 8);                    // firmware revision
            buf[77] = 5;                                        // MDTS: 2^5 pages per command
            buf[512] = 0x66;                                    // SQES: SQ entries are 2^6 = 64 bytes
            buf[513] = 0x44;                                    // CQES: CQ entries are 2^4 = 16 bytes
            const uint32_t nn = 1;                              // one namespace
            std::memcpy(buf + 516, &nn, 4);
        } else if (cns == 0 && e.nsid == 1) {                   // Identify Namespace 1
            const uint64_t nsze = ftl_.logicalPages();
            uint64_t nuse = 0;
            for (uint64_t l = 0; l < nsze; ++l) if (ftl_.ppnOf(l) >= 0) ++nuse;
            std::memcpy(buf + 0, &nsze, 8);                     // size in LBAs
            std::memcpy(buf + 8, &nsze, 8);                     // capacity
            std::memcpy(buf + 16, &nuse, 8);                    // utilization (LBAs holding data)
            const uint32_t lbaf0 = 12u << 16;                   // LBA format 0: 2^12 = 4096-byte LBAs
            std::memcpy(buf + 128, &lbaf0, 4);
        } else {
            return NvmeSc::make(0, NvmeSc::InvalidField);
        }
        dmaToHost(e.prp1, buf, sizeof buf);
        return 0;
    }
    case AdminOpcode::GetLogPage: {
        const uint32_t lid = e.cdw10 & 0xFF;
        const uint32_t bytes = std::min<uint32_t>(((e.cdw10 >> 16) + 1) * 4, 512);   // NUMDL is dwords - 1
        if (lid != 0x02) return NvmeSc::make(0, NvmeSc::InvalidField);
        uint8_t log[512] = {};                                  // SMART / Health Information (NVMe 1.4 figure 194)
        const uint16_t kelvin = 313;                            // 40 C
        std::memcpy(log + 1, &kelvin, 2);
        log[3] = 100;                                           // available spare %
        log[4] = 10;                                            // spare threshold %
        uint32_t maxErase = 0;
        for (uint32_t b = 0; b < ftl_.nand().numBlocks(); ++b)
            if (ftl_.nand().block(b).mode == CellMode::QLC) maxErase = std::max(maxErase, ftl_.nand().block(b).eraseCount);
        log[5] = uint8_t(std::min<uint64_t>(255, uint64_t(maxErase) * 100 / ratedPeCycles));   // percentage used
        // data units: thousands of 512-byte units, rounded UP
        // TODO P5: the spec reports data in "data units": thousands of 512-byte units, ROUNDED UP
        //   (1 unit = 512,000 bytes; any partial thousand counts as a whole one). Same rounding trick as I3.
        const uint64_t unitsRead = (bytesRead_ / 512 + 999) / 1000;
        const uint64_t unitsWritten = (bytesWritten_ / 512 + 999) / 1000;
        std::memcpy(log + 32, &unitsRead, 8);
        std::memcpy(log + 48, &unitsWritten, 8);
        std::memcpy(log + 64, &hostReadCmds_, 8);
        std::memcpy(log + 80, &hostWriteCmds_, 8);
        dmaToHost(e.prp1, log, bytes);
        return 0;
    }
    case AdminOpcode::CreateIoCq: {
        const uint16_t qid = uint16_t(e.cdw10 & 0xFFFF), size = uint16_t((e.cdw10 >> 16) + 1);
        if (qid == 0 || qid >= kMaxQueues || cq_[qid].valid) return NvmeSc::make(1, NvmeSc::InvalidQueueId);
        if (size < 2 || size > 1024) return NvmeSc::make(1, NvmeSc::InvalidQueueSize);
        if (!(e.cdw11 & 1) || e.prp1 % kPageBytes) return NvmeSc::make(0, NvmeSc::InvalidField);   // must be contiguous
        cq_[qid] = Queue{true, e.prp1, size, 0, 0, true, 0, uint16_t(e.cdw11 >> 16), (e.cdw11 & 2) != 0};
        return 0;
    }
    case AdminOpcode::CreateIoSq: {
        const uint16_t qid = uint16_t(e.cdw10 & 0xFFFF), size = uint16_t((e.cdw10 >> 16) + 1);
        const uint16_t cqid = uint16_t(e.cdw11 >> 16);
        if (qid == 0 || qid >= kMaxQueues || sq_[qid].valid) return NvmeSc::make(1, NvmeSc::InvalidQueueId);
        if (cqid == 0 || cqid >= kMaxQueues || !cq_[cqid].valid) return NvmeSc::make(1, NvmeSc::CqInvalid);
        if (size < 2 || size > 1024) return NvmeSc::make(1, NvmeSc::InvalidQueueSize);
        if (!(e.cdw11 & 1) || e.prp1 % kPageBytes) return NvmeSc::make(0, NvmeSc::InvalidField);
        sq_[qid] = Queue{true, e.prp1, size, 0, 0, true, cqid, 0, true};
        return 0;
    }
    default:
        return NvmeSc::make(0, NvmeStatus::InvalidOpcode);
    }
}

uint16_t PcieNvmeDevice::executeIo(const SqEntry& e) {
    const uint64_t slba = e.cdw10 | (uint64_t(e.cdw11) << 32);
    const uint16_t nlb = uint16_t(e.cdw12 & 0xFFFF);            // 0-based
    const uint32_t pages = uint32_t(nlb) + 1;
    if (e.nsid != 1) return NvmeSc::make(0, NvmeSc::InvalidField);

    if (e.opc == uint8_t(NvmeOpcode::DatasetMgmt)) {
        // the data buffer holds a list of 16-byte ranges: {attributes, length in LBAs (1-based), starting LBA}
        const uint32_t ranges = (e.cdw10 & 0xFF) + 1;
        if (!(e.cdw11 & 4)) return 0;                           // only Deallocate (AD bit) does anything
        for (uint32_t r = 0; r < ranges; ++r) {
            uint32_t len = 0; uint64_t start = 0;
            host_.read(e.prp1 + r * 16 + 4, &len, 4);
            host_.read(e.prp1 + r * 16 + 8, &start, 8);
            if (len == 0) continue;
            const NvmeCompletion c = nvme_.execute({e.cid, NvmeOpcode::DatasetMgmt, start, uint16_t(len - 1)});
            if (c.status != NvmeStatus::Success) return NvmeSc::make(0, c.status);
            for (uint64_t l = start; l < start + len; ++l) if (ftl_.ppnOf(l) < 0) media_.erase(l);
        }
        return 0;
    }
    if (e.opc != uint8_t(NvmeOpcode::Write) && e.opc != uint8_t(NvmeOpcode::Read))
        return NvmeSc::make(0, NvmeStatus::InvalidOpcode);
    if (pages > kMdtsPages || e.prp1 % kPageBytes) return NvmeSc::make(0, NvmeSc::InvalidField);

    const NvmeCompletion c = nvme_.execute({e.cid, NvmeOpcode(e.opc), slba, nlb});   // your FTL path
    if (c.status != NvmeStatus::Success) return NvmeSc::make(0, c.status);

    std::vector<uint8_t> block(kPageBytes);
    for (uint32_t i = 0; i < pages; ++i) {
        const uint64_t addr = prpPage(e, i, pages);
        if (e.opc == uint8_t(NvmeOpcode::Write)) {
            dmaFromHost(addr, block.data(), kPageBytes);        // pull 4 KB from host memory
            media_[slba + i] = block;
        } else {
            auto it = media_.find(slba + i);                    // unmapped LBAs read as zeros
            if (it != media_.end() && ftl_.ppnOf(slba + i) >= 0) dmaToHost(addr, it->second.data(), kPageBytes);
            else { std::fill(block.begin(), block.end(), 0); dmaToHost(addr, block.data(), kPageBytes); }
        }
    }
    if (e.opc == uint8_t(NvmeOpcode::Write)) { ++hostWriteCmds_; bytesWritten_ += uint64_t(pages) * kPageBytes; }
    else { ++hostReadCmds_; bytesRead_ += uint64_t(pages) * kPageBytes; }
    return 0;
}
