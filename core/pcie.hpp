#pragma once
#include <cstdint>
#include <cstring>
#include <functional>
#include <unordered_map>
#include <vector>
#include "nvme.hpp"

// ---------------------------------------------------------------------------
// Step 4: the SSD as a real PCIe NVMe device.
//
// Until now the host handed NvmeCommand structs straight to the controller.
// A real host never does that. Instead:
//   1. The host writes 64-byte commands into a Submission Queue in ITS OWN memory.
//   2. It writes the new tail index to a DOORBELL register on the SSD (an MMIO write over PCIe).
//   3. The SSD reads (DMAs) the commands, and the data, out of host memory itself.
//   4. It writes 16-byte completions into a Completion Queue in host memory...
//   5. ...and sends an MSI-X INTERRUPT so the CPU knows to look.
// Everything below follows the NVMe 1.4 spec layout, simplified where noted.
// ---------------------------------------------------------------------------

// Host DRAM: one flat byte array. An "address" is an offset into it (no virtual memory, no IOMMU).
class HostMemory {
public:
    explicit HostMemory(size_t bytes) : mem_(bytes, 0) {}
    void read(uint64_t addr, void* dst, size_t n) const;    // throws std::out_of_range past the end
    void write(uint64_t addr, const void* src, size_t n);
    uint64_t size() const { return mem_.size(); }
private:
    std::vector<uint8_t> mem_;
};

// Register offsets inside BAR0, the SSD's memory-mapped register window (NVMe 1.4 section 3.1).
namespace NvmeReg {
    constexpr uint32_t CAP  = 0x00;     // capabilities (8 bytes, read-only)
    constexpr uint32_t VS   = 0x08;     // version
    constexpr uint32_t CC   = 0x14;     // controller configuration: bit 0 = EN (enable), bits 15:14 = SHN (shutdown)
    constexpr uint32_t CSTS = 0x1C;     // controller status: bit 0 = RDY, bit 1 = CFS (fatal), bits 3:2 = SHST
    constexpr uint32_t AQA  = 0x24;     // admin queue sizes: bits 11:0 SQ size - 1, bits 27:16 CQ size - 1
    constexpr uint32_t ASQ  = 0x28;     // admin SQ base address in host memory (8 bytes)
    constexpr uint32_t ACQ  = 0x30;     // admin CQ base address in host memory (8 bytes)
    constexpr uint32_t DOORBELL = 0x1000;   // queue y: SQ tail doorbell at 0x1000 + 8y, CQ head doorbell at 0x1000 + 8y + 4
}

namespace AdminOpcode {
    constexpr uint8_t CreateIoSq = 0x01;
    constexpr uint8_t GetLogPage = 0x02;
    constexpr uint8_t CreateIoCq = 0x05;
    constexpr uint8_t Identify   = 0x06;
}

// Status field of a completion (NVMe 1.4 figure 126): bit 0 phase tag, bits 8:1 status code (SC),
// bits 11:9 status code type (SCT: 0 generic, 1 command specific).
namespace NvmeSc {
    constexpr uint16_t InvalidField   = 0x02;    // SCT 0
    constexpr uint16_t CqInvalid      = 0x00;    // SCT 1 (Create I/O SQ: that CQ doesn't exist)
    constexpr uint16_t InvalidQueueId = 0x01;    // SCT 1
    constexpr uint16_t InvalidQueueSize = 0x02;  // SCT 1
    constexpr uint16_t make(uint16_t sct, uint16_t sc) { return uint16_t((sct << 9) | (sc << 1)); }  // without the phase bit
}

#pragma pack(push, 1)
// Submission Queue Entry: exactly 64 bytes, laid out as in host memory.
struct SqEntry {
    uint8_t  opc;          // byte 0: opcode
    uint8_t  flags;        // byte 1
    uint16_t cid;          // bytes 2-3: command id
    uint32_t nsid;         // bytes 4-7: namespace (always 1 here)
    uint64_t rsvd;         // bytes 8-15
    uint64_t mptr;         // bytes 16-23
    uint64_t prp1;         // bytes 24-31: data pointer 1 (first 4 KB page)
    uint64_t prp2;         // bytes 32-39: data pointer 2 (second page, or a PRP list)
    uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;   // bytes 40-63: command-specific
};
// Completion Queue Entry: exactly 16 bytes.
struct CqEntry {
    uint32_t dw0;          // command-specific result
    uint32_t rsvd;
    uint16_t sqHead;       // how far the SSD has consumed that SQ (so the host can reuse slots)
    uint16_t sqId;
    uint16_t cid;          // which command finished
    uint16_t status;       // bit 0 = phase tag, bits 15:1 = status (0 = success)
};
#pragma pack(pop)
static_assert(sizeof(SqEntry) == 64, "SQ entries are 64 bytes");
static_assert(sizeof(CqEntry) == 16, "CQ entries are 16 bytes");

class PcieNvmeDevice {
public:
    static constexpr uint32_t kPageBytes = 4096;     // memory page size and LBA size
    static constexpr uint32_t kMdtsPages = 32;       // max data transfer per command: 2^5 pages = 128 KB
    static constexpr uint16_t kMaxQueues = 16;       // queue ids 0 (admin) .. 15

    PcieNvmeDevice(Ftl& ftl, HostMemory& host);

    // ---- MMIO: what happens when the CPU reads or writes BAR0 ----
    uint64_t mmioRead(uint32_t offset) const;
    void     mmioWrite(uint32_t offset, uint64_t value);

    // ---- MSI-X: one counter per interrupt vector; Step 5's driver will hook onInterrupt ----
    uint64_t interrupts(uint16_t vector) const { return vector < irq_.size() ? irq_[vector] : 0; }
    std::function<void(uint16_t)> onInterrupt;

    // SMART counters (what `smartctl -a` shows for a real drive)
    uint64_t hostWriteCommands() const { return hostWriteCmds_; }
    uint64_t hostReadCommands() const { return hostReadCmds_; }
    uint64_t dmaBytes() const { return dmaBytes_; }
    uint32_t ratedPeCycles = 1000;                   // QLC endurance used for "Percentage Used"

private:
    struct Queue {
        bool     valid = false;
        uint64_t base = 0;        // address in host memory
        uint16_t size = 0;        // entries
        uint16_t head = 0, tail = 0;
        bool     phase = true;    // CQ only: the phase tag the SSD writes this pass (flips on every wrap)
        uint16_t cqid = 0;        // SQ only: the CQ its completions go to
        uint16_t vector = 0;      // CQ only: MSI-X vector
        bool     ien = true;      // CQ only: interrupts enabled
    };

    void     processSq(uint16_t qid);                                // TODO P2
    void     postCompletion(uint16_t cqid, CqEntry cqe);             // TODO P3
    uint64_t prpPage(const SqEntry& e, uint32_t i, uint32_t pages) const;   // TODO P4
    uint16_t executeAdmin(const SqEntry& e, uint32_t& dw0);
    uint16_t executeIo(const SqEntry& e);
    void     enable();
    void     resetQueues();
    void     dmaToHost(uint64_t addr, const void* src, size_t n) { host_.write(addr, src, n); dmaBytes_ += n; }
    void     dmaFromHost(uint64_t addr, void* dst, size_t n) { host_.read(addr, dst, n); dmaBytes_ += n; }

    Ftl&           ftl_;
    HostMemory&    host_;
    NvmeController nvme_;         // your Step 2-3 controller: validation + FTL calls + IU splitting
    uint32_t cc_ = 0, csts_ = 0, aqa_ = 0;
    uint64_t asq_ = 0, acq_ = 0;
    std::vector<Queue> sq_, cq_;  // index = queue id; 0 = admin
    std::vector<uint64_t> irq_;
    // The FTL decides WHERE data lives; the bytes themselves are kept here, one 4 KB block per LBA.
    std::unordered_map<uint64_t, std::vector<uint8_t>> media_;
    uint64_t hostWriteCmds_ = 0, hostReadCmds_ = 0, bytesWritten_ = 0, bytesRead_ = 0, dmaBytes_ = 0;
};
