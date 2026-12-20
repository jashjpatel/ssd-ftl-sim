#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>
#include "pcie.hpp"

// ---------------------------------------------------------------------------
// Step 5: the host-side NVMe driver -- what an operating system runs to use the drive.
//
// Everything here talks to the SSD ONLY the way real software can: by reading and writing
// registers (mmioRead / mmioWrite) and by laying data out in host memory for the drive to DMA.
// It never calls the FTL directly.
//
//   init():      reset the controller, set up the admin queues, enable it, ask it what it is
//                (Identify), then create one I/O queue pair per CPU core
//   write/read/trim: the block-device API a file system would call
//   interrupt:   the drive raises MSI-X vector v -> the driver reaps that queue's completions
// ---------------------------------------------------------------------------
class NvmeDriver {
public:
    struct Options {
        uint16_t ioQueues = 2;      // one I/O queue pair per CPU core
        uint16_t queueDepth = 64;   // entries per I/O queue
    };
    static constexpr uint16_t kNotReady = 0xFFFF;   // returned by the block API before init() succeeds

    NvmeDriver(PcieNvmeDevice& dev, HostMemory& mem, Options opt);
    NvmeDriver(PcieNvmeDevice& dev, HostMemory& mem) : NvmeDriver(dev, mem, Options{}) {}

    bool init();                    // bring the controller up; false if it fails
    bool shutdown();                // CC.SHN: tell the drive power is going away; true once SHST = complete

    // ---- block-device API: count = number of 4 KB blocks, buf holds count * 4096 bytes ----
    // Returns 0 on success, otherwise the NVMe status of the failing command (SCT << 8 | SC).
    uint16_t write(uint64_t lba, uint32_t count, const void* buf, uint16_t core = 0);
    uint16_t read(uint64_t lba, uint32_t count, void* buf, uint16_t core = 0);
    uint16_t trim(uint64_t lba, uint32_t count, uint16_t core = 0);

    // ---- what Identify reported ----
    uint64_t capacityBlocks() const { return nsze_; }
    uint32_t blockBytes() const { return lbaBytes_; }
    uint32_t maxBlocksPerCommand() const { return mdtsBlocks_; }
    const std::string& model() const { return model_; }

    uint64_t commandsSent() const { return commands_; }
    uint64_t interruptsHandled() const { return irqs_; }
    bool     ready() const { return ready_; }

private:
    struct QueuePair {
        uint16_t qid = 0;
        uint64_t sqBase = 0, cqBase = 0;    // ring addresses in host memory
        uint16_t size = 0;
        uint16_t sqTail = 0;                 // where the driver writes the next command
        uint16_t cqHead = 0;                 // where the driver reads the next completion
        bool     phase = true;               // the phase tag a NEW completion carries on this pass
        uint64_t dataBuf = 0;                // DMA buffer: kMdtsPages pages for this queue's data
        uint64_t prpList = 0;                // one page for this queue's PRP lists
    };

    uint64_t alloc(uint64_t bytes);                          // page-aligned bump allocator in host memory
    void     submit(QueuePair& q, const SqEntry& e);         // TODO D2
    void     reap(QueuePair& q);                             // TODO D3
    void     setPrps(QueuePair& q, SqEntry& e, uint32_t pages);   // TODO D4
    uint16_t submitAndWait(QueuePair& q, SqEntry e);         // submit, then wait for this command's completion
    bool     waitReady(bool wantReady);                      // poll CSTS.RDY
    QueuePair& ioQueue(uint16_t core) { return io_[core % io_.size()]; }
    QueuePair& queueForVector(uint16_t vector) { return vector == 0 ? admin_ : io_[vector - 1]; }

    PcieNvmeDevice& dev_;
    HostMemory&     mem_;
    Options         opt_;
    uint64_t        next_ = 0;               // next free byte for alloc()
    bool            ready_ = false;
    QueuePair       admin_;
    std::vector<QueuePair> io_;              // io_[core]: queue id core + 1, MSI-X vector core + 1
    std::vector<bool> irqPending_;           // set by the interrupt handler ("top half")
    std::unordered_map<uint16_t, uint16_t> done_;   // cid -> status, filled by reap()
    uint16_t nextCid_ = 0;
    uint64_t nsze_ = 0;
    uint32_t lbaBytes_ = 0, mdtsBlocks_ = 0;
    std::string model_;
    uint64_t commands_ = 0, irqs_ = 0;
};
