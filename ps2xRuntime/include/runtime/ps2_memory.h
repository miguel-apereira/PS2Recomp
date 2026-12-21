#ifndef PS2_MEMORY_H
#define PS2_MEMORY_H

#include "runtime/ps2_ipu.h"
#include "runtime/ps2_vif.h"
#include <cstddef>
#include <cstdint>
#include <array>
#include <limits>
#include <functional>
#include <vector>
#include <unordered_map>
#include <atomic>
#include <iostream>
#include <mutex>

#include "gs/ps2_gif_arbiter.h"
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(USE_SSE2NEON)
#include "sse2neon.h"
#else
#include <immintrin.h> // For SSE/AVX instructions
#include <smmintrin.h> // For SSE4.1 instructions
#endif

class GS;

#include "runtime/ps2_memory_map.h"

// PS2 GS (Graphics Synthesizer) registers
struct GSRegisters
{
    uint64_t pmode;    // Pixel mode
    uint64_t smode1;   // Sync mode 1
    uint64_t smode2;   // Sync mode 2
    uint64_t srfsh;    // Refresh control
    uint64_t synch1;   // Synchronization control 1
    uint64_t synch2;   // Synchronization control 2
    uint64_t syncv;    // Synchronization control V
    uint64_t dispfb1;  // Display buffer 1
    uint64_t display1; // Display area 1
    uint64_t dispfb2;  // Display buffer 2
    uint64_t display2; // Display area 2
    uint64_t extbuf;   // External buffer
    uint64_t extdata;  // External data
    uint64_t extwrite; // External write
    uint64_t bgcolor;  // Background color
    std::atomic<uint64_t> csr;
    std::atomic<uint64_t> vsyncTick;
    uint64_t imr;      // Interrupt mask
    uint64_t busdir;   // Bus direction
    uint64_t siglblid; // Signal label ID
};
static_assert(sizeof(GSRegisters) == (20u * sizeof(uint64_t)), "GSRegisters layout changed unexpectedly");
static_assert(alignof(GSRegisters) == alignof(uint64_t), "GSRegisters alignment must remain 64-bit");
static_assert(std::atomic<uint64_t>::is_always_lock_free, "GS CSR atomic must be lock-free on all supported targets");

// PS2 VIF (VPU Interface) registers
struct VIFRegisters
{
    uint32_t stat;   // Status
    uint32_t fbrst;  // VIF Force Break
    uint32_t err;    // Error status
    uint32_t mark;   // Interrupt control
    uint32_t cycle;  // Transfer mode
    uint32_t mode;   // Mode control
    uint32_t num;    // Data amount counter
    uint32_t mask;   // Data mask
    uint32_t code;   // VIFcode
    uint32_t itops;  // ITOP save
    uint32_t base;   // Base address
    uint32_t ofst;   // Offset
    uint32_t tops;   // TOPS
    uint32_t itop;   // ITOP
    uint32_t top;    // TOP
    uint32_t row[4]; // Transfer row data
    uint32_t col[4]; // Transfer column data
};
static_assert(sizeof(VIFRegisters) == (23u * sizeof(uint32_t)), "VIFRegisters layout changed unexpectedly");

// PS2 DMA registers
struct DMARegisters
{
    uint32_t chcr; // Channel control
    uint32_t madr; // Memory address
    uint32_t qwc;  // Quadword count
    uint32_t tadr; // Tag address
    uint32_t asr0; // Address stack 0
    uint32_t asr1; // Address stack 1
    uint32_t sadr; // Source address
};
static_assert(sizeof(DMARegisters) == (7u * sizeof(uint32_t)), "DMARegisters layout changed unexpectedly");

struct JumpTable
{
    uint32_t address = 0;          // Base address of the jump table
    uint32_t baseRegister = 0;     // Register used for index
    std::vector<uint32_t> targets; // Jump targets
};

// The I/O registers (and the few other addresses written through the same
// path), as std::unordered_map<uint32_t, uint32_t> was used: operator[] makes
// an entry, count() and find() say whether one exists. The word-aligned
// addresses of the 64 KB I/O page live in a flat table, since every DMA, VIF
// and timer access goes through here; any other address in a map.
class IoRegisterFile
{
public:
    struct Entry
    {
        uint32_t first;  // the address
        uint32_t second; // the value
    };

    IoRegisterFile()
    {
        for (uint32_t i = 0; i < kWords; ++i)
            m_flat[i] = {PS2_IO_BASE + i * 4u, 0u};
    }

    uint32_t &operator[](uint32_t address)
    {
        const uint32_t offset = address - PS2_IO_BASE;
        if (offset < PS2_IO_SIZE && (offset & 3u) == 0u)
        {
            m_present[offset >> 2] = 1u;
            return m_flat[offset >> 2].second;
        }
        Entry &e = m_other[address];
        e.first = address;
        return e.second;
    }

    size_t count(uint32_t address) const
    {
        const uint32_t offset = address - PS2_IO_BASE;
        if (offset < PS2_IO_SIZE && (offset & 3u) == 0u)
            return m_present[offset >> 2];
        return m_other.count(address);
    }

    Entry *find(uint32_t address)
    {
        const uint32_t offset = address - PS2_IO_BASE;
        if (offset < PS2_IO_SIZE && (offset & 3u) == 0u)
            return m_present[offset >> 2] ? &m_flat[offset >> 2] : nullptr;
        const auto it = m_other.find(address);
        return it == m_other.end() ? nullptr : &it->second;
    }

    const Entry *find(uint32_t address) const { return const_cast<IoRegisterFile *>(this)->find(address); }

    // The stored word of a flat-table register, 0 if never written. For
    // diagnostics from another thread: no lock, so it may be a moment old.
    uint32_t peek(uint32_t address) const
    {
        const uint32_t offset = address - PS2_IO_BASE;
        if (offset < PS2_IO_SIZE && (offset & 3u) == 0u)
            return m_flat[offset >> 2].second;
        return 0u;
    }
    Entry *end() { return nullptr; }
    const Entry *end() const { return nullptr; }

    void clear()
    {
        for (uint32_t i = 0; i < kWords; ++i)
            m_flat[i].second = 0u;
        m_present.fill(0u);
        m_other.clear();
    }

private:
    static constexpr uint32_t kWords = PS2_IO_SIZE / 4u;
    std::array<Entry, kWords> m_flat;
    std::array<uint8_t, kWords> m_present{};
    std::unordered_map<uint32_t, Entry> m_other;
};

class PS2Memory
{
public:
    PS2Memory();
    ~PS2Memory();

    PS2Memory(const PS2Memory &) = delete;
    PS2Memory &operator=(const PS2Memory &) = delete;
    PS2Memory(PS2Memory &&) = delete;
    PS2Memory &operator=(PS2Memory &&) = delete;

    // Initialize memory
    bool initialize(size_t ramSize = PS2_RAM_SIZE);

    // Memory access methods
    uint8_t *getRDRAM() { return m_rdram; }
    uint8_t *getScratchpad() { return m_scratchpad; }
    // The host memory behind an access of `bytes` (a power of two) to the
    // scratchpad or to VU0 data memory, when it is aligned and lies whole
    // inside: there the access is the load or the store and nothing else
    // (no register, no sync, no code to mark). nullptr for any other address,
    // which takes readN / writeN. Games keep their working vectors in the
    // scratchpad: about two million such accesses a second in a busy scene.
    uint8_t *plainSpecial(uint32_t address, uint32_t bytes) const
    {
        uint32_t offset = address - PS2_SCRATCHPAD_BASE;
        if ((offset & ~(PS2_SCRATCHPAD_SIZE - bytes)) == 0u)
        {
            return m_scratchpad + offset;
        }
        offset = address - PS2_VU0_DATA_BASE;
        if ((offset & ~(PS2_VU0_DATA_SIZE - bytes)) == 0u)
        {
            return m_vu0Data + offset;
        }
        return nullptr;
    }
    uint8_t *getIOPRAM() { return iop_ram; }
    uint64_t dmaStartCount() const { return m_dmaStartCount.load(std::memory_order_relaxed); }
    uint64_t gifCopyCount() const { return m_gifCopyCount.load(std::memory_order_relaxed); }
    uint64_t gsWriteCount() const { return m_gsWriteCount.load(std::memory_order_relaxed); }
    uint64_t vifWriteCount() const { return m_vifWriteCount.load(std::memory_order_relaxed); }
    uint64_t getVU0CodeGeneration() const { return m_vu0CodeGeneration.load(std::memory_order_relaxed); }
    uint64_t getVU1CodeGeneration() const { return m_vu1CodeGeneration.load(std::memory_order_relaxed); }

    // Read/write memory
    uint8_t read8(uint32_t address);
    uint16_t read16(uint32_t address);
    uint32_t read32(uint32_t address);
    uint64_t read64(uint32_t address);
    __m128i read128(uint32_t address);

    void write8(uint32_t address, uint8_t value);
    void write16(uint32_t address, uint16_t value);
    void write32(uint32_t address, uint32_t value);
    void write64(uint32_t address, uint64_t value);
    void write128(uint32_t address, __m128i value);

    // TLB handling
    uint32_t translateAddress(uint32_t virtualAddress);
    bool tlbRead(uint32_t index, uint32_t &vpn, uint32_t &pfn, uint32_t &mask, bool &valid) const;
    bool tlbWrite(uint32_t index, uint32_t vpn, uint32_t pfn, uint32_t mask, bool valid);
    int32_t tlbProbe(uint32_t vpn) const;
    size_t tlbEntryCount() const { return m_tlbEntries.size(); }

    // Hardware register interface
    bool writeIORegister(uint32_t address, uint32_t value);
    uint32_t readIORegister(uint32_t address);

    // EE timers advance from the scheduler's emulated EE-cycle clock. The
    // returned mask uses bits 0..3 for newly raised TIM0..TIM3 interrupts.
    // The scheduler calls this at every guest checkpoint, so it only adds the
    // cycles up until the next timer interrupt is due; the timers catch up
    // then, or when the guest accesses a timer register.
    uint32_t advanceEeTimers(uint64_t eeCycles) noexcept
    {
        if (eeCycles == 0u)
            return 0u;
        if (m_gifFifoCountSet)
            clearGifFifoCount();
        m_eeTimerPendingCycles += eeCycles;
        return m_eeTimerPendingCycles < m_eeTimerDueCycles ? 0u : syncEeTimers();
    }
    [[nodiscard]] uint64_t cyclesUntilNextEeTimerInterrupt() const noexcept;
    void resetEeTimers() noexcept;

    using GifPacketCallback = std::function<void(const uint8_t *, uint32_t)>;
    void setGifPacketCallback(GifPacketCallback cb) { m_gifPacketCallback = std::move(cb); }
    void setGifArbiter(GifArbiter *arbiter) { m_gifArbiter = arbiter; }
    // Reads up to size bytes of a GS local-to-host transfer into dst and
    // returns how many it read. VIF1 DMA to memory (CHCR.DIR = 0) uses it.
    using GsDownloadCallback = std::function<uint32_t(uint8_t *dst, uint32_t size)>;
    void setGsDownloadCallback(GsDownloadCallback cb) { m_gsDownloadCallback = std::move(cb); }
    // A host can serve a VIF1 download itself (a late read-back, say): the
    // hook fills dst (size bytes, zeroed) and returns true, and the EE goes
    // on without waiting for the host's VIF1 thread. False: the usual way
    // (sync, then the download callback).
    using GsDownloadHook = std::function<bool(uint8_t *dst, uint32_t size)>;
    void setGsDownloadHook(GsDownloadHook hook) { m_gsDownloadHook = std::move(hook); }
    // When set, an EE write to a display register (the privileged registers
    // below CSR: PMODE ... BGCOLOR) takes no GS sync: the register takes the
    // value at once (what the EE reads back), and the hook gets the register's
    // offset from the GS privileged base and its new 64-bit value, for the host
    // to pass on in order with the GS work queued before the write.
    using GsDisplayWriteHook = std::function<void(uint32_t offset, uint64_t value)>;
    void setGsDisplayWriteHook(GsDisplayWriteHook hook) { m_gsDisplayWriteHook = std::move(hook); }
    // When on, an EE write to CSR that only clears event bits (SIGNAL,
    // FINISH, HSINT, VSINT, EDWINT) and any write to IMR take no GS sync:
    // they apply at once (CSR as an atomic read-modify-write), as an interrupt
    // handler's acknowledge does. Events the GS work queued before the write
    // raises later set their bits again then. For a host that drains GS
    // events itself (frame pipelining, say); off by default.
    void setGsEventWritesUnsynced(bool on) { m_gsEventWritesUnsynced = on; }

    // Routes the IPU registers, FIFOs and DMA channels 3/4 to a host IPU.
    void setIpuDevice(PS2IpuDevice *device) { m_ipu = device; }
    // Routes a VIF's registers, its FIFO and its DMA channel to a host VIF.
    void setVif0Device(PS2VifDevice *device) { m_vif[0] = device; }
    void setVif1Device(PS2VifDevice *device) { m_vif[1] = device; }
    // Interrupts raised by devices since the last call, as cause bit masks
    // (INTC causes, DMAC channels). The EE scheduler dispatches them.
    uint32_t takePendingIntc() { return m_pendingIntc.exchange(0u, std::memory_order_acq_rel); }
    // Raises INTC causes (a bit per cause) from any thread; the scheduler
    // dispatches them at its next checkpoint.
    void raisePendingIntc(uint32_t causes) { m_pendingIntc.fetch_or(causes, std::memory_order_acq_rel); }

    // For diagnostics from any thread, with no side effect: the INTC causes
    // raised and not yet taken, whether DMA completions wait to be handed to
    // the EE, and a register's stored word (readIORegister may sync or pop
    // FIFOs; this never does).
    uint32_t peekPendingIntc() const { return m_pendingIntc.load(std::memory_order_acquire); }
    bool completedDmacQueued() const { return m_completedDmacQueued.load(std::memory_order_acquire); }
    uint32_t peekIORegister(uint32_t address) const { return m_ioRegisters.peek(address); }

    // A host that runs VIF1 and VU1 on a thread of its own installs a hook
    // that waits until that thread has nothing in progress. It is called
    // before the EE side touches what that thread also uses: VU1 code and
    // data memory, the GS privileged registers, the GIF registers, PATH3
    // and GS downloads. The hook must return at once when called on the
    // VU1 thread itself.
    // The reason says which access asked for the sync (for stats).
    enum class GsSyncReason : uint8_t
    {
        Vu1Memory,   // a guest pointer into VU1 code or data memory
        GsPrivRead,  // a GS privileged register read
        GsPrivWrite, // a GS privileged register write
        GifRegister, // a GIF register read or write
        Path3,       // a PATH3 packet to the GS
        GsDownload,  // a GS-to-memory transfer (VIF1 DMA from the GS)
        Count
    };
    using GsSyncHook = std::function<void(GsSyncReason)>;
    void setGsSyncHook(GsSyncHook hook) { m_gsSyncHook = std::move(hook); }
    void syncGsAccess(GsSyncReason reason) const
    {
        if (m_gsSyncHook)
            m_gsSyncHook(reason);
    }
    uint32_t takePendingDmac() { return m_pendingDmac.exchange(0u, std::memory_order_acq_rel); }

    // A host whose VIF1 thread sends the GS what it gets in order can take
    // the EE's PATH3 packets too: the hook queues the packet behind what the
    // EE sent VIF1 before it and returns true, and the EE goes on without
    // waiting for that thread. It returns false where the packet must go to
    // the GS here and now (on the host's own threads, which send them on).
    // With the hook set, GIF_MODE writes and GIF_STAT reads don't wait for
    // that thread either: they touch nothing it uses. The EE no longer
    // drains the GIF after its DMA then (the host drains after each packet).
    using Path3Hook = std::function<bool(const uint8_t *data, uint32_t sizeBytes, bool drainImmediately)>;
    void setPath3Hook(Path3Hook hook) { m_path3Hook = std::move(hook); }
    // A GIF DMA chain's payloads in guest memory, in order: one PATH3 packet.
    struct GatherPiece
    {
        const uint8_t *data;
        uint32_t bytes;
    };
    // Like the path3 hook, for a source chain on the GIF channel, which then
    // needs no copy of its own: true when the hook took the packet. Called
    // at once, while the pieces still hold what the DMA read.
    using Path3GatherHook = std::function<bool(const GatherPiece *pieces, size_t count, uint32_t sizeBytes)>;
    void setPath3GatherHook(Path3GatherHook hook) { m_path3GatherHook = std::move(hook); }

    using Vu1MscalCallback = std::function<void(uint32_t startPC, uint32_t top, uint32_t itop)>;
    void setVu1MscalCallback(Vu1MscalCallback cb) { m_vu1MscalCallback = std::move(cb); }
    using Vu1MscntCallback = std::function<void(uint32_t top, uint32_t itop)>;
    void setVu1MscntCallback(Vu1MscntCallback cb) { m_vu1MscntCallback = std::move(cb); }

    uint8_t *getVU1Code() { return m_vu1Code; }
    const uint8_t *getVU1Code() const { return m_vu1Code; }
    uint8_t *getVU1Data() { return m_vu1Data; }
    const uint8_t *getVU1Data() const { return m_vu1Data; }
    uint8_t *getVU0Code() { return m_vu0Code; }
    const uint8_t *getVU0Code() const { return m_vu0Code; }
    uint8_t *getVU0Data() { return m_vu0Data; }
    const uint8_t *getVU0Data() const { return m_vu0Data; }

    bool isPath3Masked() const { return m_path3Masked; }
    // MSKPATH3: while masked, PATH3 packets wait; unmasking sends them.
    void setPath3Masked(bool masked);
    void flushMaskedPath3Packets(bool drainImmediately = true);

    void submitGifPacket(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool drainImmediately = true, bool path2DirectHl = false);
    void processGIFPacket(uint32_t srcPhysAddr, uint32_t qwCount);
    void processGIFPacket(const uint8_t *data, uint32_t sizeBytes);
    bool tryProcessNativeGifImageUploadChain(GS &gs, uint32_t tadr, uint32_t chcr);
    bool tryProcessNativeGifPackedChain(GS &gs, uint32_t tadr, uint32_t chcr);
    void processVIF0Data(uint32_t srcPhysAddr, uint32_t sizeBytes);
    void processVIF0Data(const uint8_t *data, uint32_t sizeBytes);
    void processVIF1Data(uint32_t srcPhysAddr, uint32_t sizeBytes);
    void processVIF1Data(const uint8_t *data, uint32_t sizeBytes);
    void processPendingTransfers();
    std::vector<uint32_t> consumeCompletedDmacCauses();
    // The same into out (cleared first), which hands its storage back for the
    // next causes. Nothing queued: no lock taken.
    void consumeCompletedDmacCauses(std::vector<uint32_t> &out);

    int pollDmaRegisters();

    // Track code modifications for self-modifying code
    void registerCodeRegion(uint32_t start, uint32_t end);
    bool isCodeAddress(uint32_t address) const;
    bool isCodeModified(uint32_t address, uint32_t size);
    void clearModifiedFlag(uint32_t address, uint32_t size);

    // GS register accessors
    GSRegisters &gs() { return gs_regs; }
    const GSRegisters &gs() const { return gs_regs; }
    uint8_t *getGSVRAM() { return m_gsVRAM; }
    const uint8_t *getGSVRAM() const { return m_gsVRAM; }
    bool hasSeenGifCopy() const { return m_seenGifCopy; }
    // Main RAM (32MB)
    uint8_t *m_rdram;

    // Scratchpad memory (16KB)
    uint8_t *m_scratchpad;

    // IOP RAM (2MB)
    uint8_t *iop_ram;

    bool m_seenGifCopy;
    std::atomic<uint64_t> m_dmaStartCount{0};
    std::atomic<uint64_t> m_gifCopyCount{0};
    std::atomic<uint64_t> m_gsWriteCount{0};
    std::atomic<uint64_t> m_vifWriteCount{0};
    std::atomic<uint64_t> m_vu0CodeGeneration{0};
    std::atomic<uint64_t> m_vu1CodeGeneration{0};
    // I/O registers
    IoRegisterFile m_ioRegisters;
    size_t m_chainBytesHint = 4096; // bytes to reserve for the next DMA chain (the last one's, and a quarter)

    // Registers
    GSRegisters gs_regs;
    uint8_t *m_gsVRAM;
    VIFRegisters vif0_regs;
    VIFRegisters vif1_regs;
    DMARegisters dma_regs[10]; // 10 DMA channels

    // TLB entries
    struct TLBEntry
    {
        uint32_t vpn;
        uint32_t pfn;
        uint32_t mask;
        bool valid;
    };

    std::vector<TLBEntry> m_tlbEntries;

    GifPacketCallback m_gifPacketCallback;
    GifArbiter *m_gifArbiter = nullptr;
    GsDownloadCallback m_gsDownloadCallback;
    GsDownloadHook m_gsDownloadHook;
    GsDisplayWriteHook m_gsDisplayWriteHook;
    bool m_gsEventWritesUnsynced = false;
    PS2IpuDevice *m_ipu = nullptr;
    uint32_t m_ipuInWords[4] = {};
    uint32_t m_ipuOutWords[4] = {};
    std::atomic<uint32_t> m_pendingIntc{0};
    GsSyncHook m_gsSyncHook;
    Path3Hook m_path3Hook;
    Path3GatherHook m_path3GatherHook;
    std::atomic<uint32_t> m_pendingDmac{0};

    void serviceIpu();
    PS2VifDevice *m_vif[2] = {};
    bool m_vifChainEnding[2] = {};
    bool m_ipuChainEnding = false; // channel 4 sent its last chain tag's data
    void serviceVif(int unit);
    Vu1MscalCallback m_vu1MscalCallback;
    Vu1MscntCallback m_vu1MscntCallback;

    uint8_t *m_vu0Code = nullptr;
    uint8_t *m_vu0Data = nullptr;
    uint8_t *m_vu1Code = nullptr;
    uint8_t *m_vu1Data = nullptr;
    std::atomic<bool> m_path3Masked{false}; // VIF1's thread sets it; GIF_STAT reads it
    uint32_t m_vif1PendingPath2ImageQwc = 0u;
    bool m_vif1PendingPath2DirectHl = false;
    std::vector<std::vector<uint8_t>> m_path3MaskedFifo;

    struct PendingTransfer
    {
        bool fromScratchpad = false;
        uint32_t srcAddr = 0;
        uint32_t qwc = 0;
        std::vector<uint8_t> chainData;
        // Or a GIF chain's payloads in place (m_path3GatherHook), pieceBytes in all.
        std::vector<GatherPiece> pieces;
        uint32_t pieceBytes = 0;
    };
    std::vector<PendingTransfer> m_pendingGifTransfers;
    std::vector<PendingTransfer> m_pendingVif0Transfers;
    std::vector<PendingTransfer> m_pendingVif1Transfers;
    // The processed transfers' buffers, for the next chains (a new one per
    // DMA kick cost the EE in the heap); a few, bounded in bytes.
    std::vector<uint8_t> m_gsDownloadScratch; // serviceVif's VIF1 read-backs
    std::vector<std::vector<uint8_t>> m_spareChainData;
    std::vector<std::vector<GatherPiece>> m_sparePieces;
    size_t m_spareChainBytes = 0;
    void recycleTransfers(std::vector<PendingTransfer> &transfers);
    std::mutex m_completedDmacMutex;
    std::vector<uint32_t> m_completedDmacCauses;
    // Whether m_completedDmacCauses has any, set and cleared under the mutex.
    std::atomic<bool> m_completedDmacQueued{false};

    struct CodeRegion
    {
        uint32_t start;
        uint32_t end;
        std::vector<bool> modified; // Bitmap of modified 4-byte blocks
    };
    std::vector<CodeRegion> m_codeRegions;

    bool isAddressInRegion(uint32_t address, const CodeRegion &region);
    void markModified(uint32_t address, uint32_t size);
    void markVU0CodeModified() { m_vu0CodeGeneration.fetch_add(1, std::memory_order_relaxed); }
    void markVU1CodeModified() { m_vu1CodeGeneration.fetch_add(1, std::memory_order_relaxed); }
    bool isScratchpad(uint32_t address) const;
    uint8_t *mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit);
    const uint8_t *mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit) const;
    struct EeTimer
    {
        uint32_t count = 0;
        uint32_t mode = 0;
        uint32_t compare = 0;
        uint32_t hold = 0;
        uint64_t clockRemainder = 0;
    };

    std::array<EeTimer, 4> m_eeTimers{};
    uint64_t m_eeTimerPendingCycles = 0;                                   // not yet applied to m_eeTimers
    uint64_t m_eeTimerDueCycles = std::numeric_limits<uint64_t>::max(); // from m_eeTimers to the next interrupt
    bool m_gifFifoCountSet = false;                                        // GIF_STAT.FQC may be nonzero
    uint32_t stepEeTimers(uint64_t eeCycles) noexcept;
    uint32_t syncEeTimers() noexcept;
    [[nodiscard]] uint64_t cyclesUntilEeTimerEvent() const noexcept;
    void clearGifFifoCount() noexcept;
    bool tryProcessScratchpadDma(uint32_t channelBase, uint32_t chcr);
    bool processToScratchpadChain(uint32_t chcr);
    void completeDmacChannel(uint32_t channelBase, uint32_t cause);
    void queueCompletedDmacCause(uint32_t cause);
};

#endif // PS2_MEMORY_H
