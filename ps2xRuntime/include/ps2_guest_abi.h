#ifndef PS2_GUEST_ABI_H
#define PS2_GUEST_ABI_H

// Everything recompiled game code calls in the runtime, as free functions.
//
// Generated code reaches the runtime only through this header (via
// ps2_guest_macros.h) and the handlers it declares itself, never through
// ps2_runtime.h. PS2Runtime grows a member or a field whenever a host takes
// over a piece of hardware; if every generated file included its class, each
// such change would rebuild all of them. Keep this header small and stable.

#include <atomic>
#include <cstdint>

#include "runtime/ps2_address.h"
#include "runtime/ps2_cpu_context.h"

class PS2Runtime;

enum class Ps2GuestBranchKind
{
    DirectJump,
    DirectCall,
    IndirectJump,
    IndirectCall,
    Return,
};

namespace ps2_guest
{
    uint8_t Load8(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t vaddr);
    uint16_t Load16(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t vaddr);
    uint32_t Load32(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t vaddr);
    uint64_t Load64(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t vaddr);
    __m128i Load128(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t vaddr);

    void Store8(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value);
    void Store16(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value);
    void Store32(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value);
    void Store64(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value);
    void Store128(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value);

    // Every guest transfer the dispatcher does (see PS2Runtime::dispatchGuestBranch).
    bool dispatchGuestBranchSlow(PS2Runtime *runtime,
                                 uint8_t *rdram,
                                 R5900Context *ctx,
                                 uint32_t targetPc,
                                 uint32_t sourcePc,
                                 uint32_t fallthroughPc,
                                 Ps2GuestBranchKind kind,
                                 const char *debugName);

    using GuestFunction = void (*)(uint8_t *, R5900Context *, PS2Runtime *);
    // What the inline paths of a call and of a loop's checkpoint need from the
    // runtime, as plain pointers so this header stays independent of the
    // runtime's classes. The runtime fills it in (PS2Runtime's constructor,
    // EeScheduler::setOverclock).
    struct FastDispatch
    {
        GuestFunction *table = nullptr;
        uint32_t base = 0;
        uint32_t slots = 0;
        uint64_t *eeCycle = nullptr;                      // EeScheduler::m_eeCycle
        const std::atomic<uint64_t> *fastUntil = nullptr; // EeScheduler::m_fastUntil (see checkpointDue)
        const std::atomic<bool> *stopRequested = nullptr;
        std::atomic<uint32_t> callCycles{8u};             // guestCycles(kGuestDispatchCycles)
        std::atomic<uint32_t> loopCycles{32u};            // guestCycles(kGeneratedCheckpointCycles)
        bool enabled = false;                             // off with TGR_TRACE_CALLS or TGR_NO_FAST_CALLS
    };
    extern FastDispatch g_fastDispatch;
    // A relaxed load of an atomic that the inline path below reads on every guest call. With MSVC's
    // library, load() goes through a helper template (_Atomic_address_as) that /Ob1, the level the
    // generated code is built at, leaves as a call: three calls, and the arguments saved around each, for
    // three plain reads. On x86 a relaxed load of a lock-free atomic is a plain read of its value.
    template <class T>
#if defined(_MSC_VER)
    __forceinline
#else
    inline
#endif
    T relaxedLoad(const std::atomic<T> &value) noexcept
    {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
        static_assert(sizeof(std::atomic<T>) == sizeof(T) && std::atomic<T>::is_always_lock_free);
        return *reinterpret_cast<const volatile T *>(&value);
#else
        return value.load(std::memory_order_relaxed);
#endif
    }
    // Dispatcher unwinds on this thread (a checkpoint stopped a transfer).
    inline thread_local uint64_t g_guestUnwinds = 0;

    // A guest transfer. A call (JAL, JALR) with nothing due at its checkpoint
    // goes straight through the function table here, inline in the generated
    // code, as the dispatcher would have done it (less its debug history);
    // everything else goes to the dispatcher. The game's code is C++ with
    // virtual functions: in its busiest functions most calls are JALR.
    inline bool dispatchGuestBranch(PS2Runtime *runtime,
                                    uint8_t *rdram,
                                    R5900Context *ctx,
                                    uint32_t targetPc,
                                    uint32_t sourcePc,
                                    uint32_t fallthroughPc,
                                    Ps2GuestBranchKind kind,
                                    const char *debugName)
    {
        const FastDispatch &fast = g_fastDispatch;
        if ((kind == Ps2GuestBranchKind::DirectCall || kind == Ps2GuestBranchKind::IndirectCall) && fast.enabled)
        {
            const uint32_t slot = (targetPc - fast.base) >> 2;
            const uint32_t cycles = relaxedLoad(fast.callCycles);
            if ((targetPc & 3u) == 0u && targetPc >= fast.base && slot < fast.slots &&
                *fast.eeCycle + cycles < relaxedLoad(*fast.fastUntil))
            {
                const GuestFunction function = fast.table[slot];
                if (function != nullptr)
                {
                    *fast.eeCycle += cycles;
                    ctx->pc = targetPc;
                    const uint64_t unwindsBefore = g_guestUnwinds;
                    function(rdram, ctx, runtime);
                    if (relaxedLoad(*fast.stopRequested) || ctx->pc == 0u)
                    {
                        return false;
                    }
                    if (ctx->pc == targetPc)
                    {
                        // As in the dispatcher: a host function that leaves the PC alone has
                        // finished; generated code back at its own entry is unwinding.
                        if (g_guestUnwinds != unwindsBefore)
                        {
                            return false;
                        }
                        ctx->pc = fallthroughPc;
                    }
                    return ctx->pc == fallthroughPc;
                }
            }
        }
        return dispatchGuestBranchSlow(runtime, rdram, ctx, targetPc, sourcePc, fallthroughPc, kind, debugName);
    }
    // The checkpoint at a loop's backward edge, through the scheduler.
    bool eeCheckpointDueSlow(PS2Runtime *runtime, uint32_t cycles) noexcept;
    // The same with nothing due, inline: the add and the compare of
    // EeScheduler::checkpointDue. A loop of a few instructions paid a call
    // for them on every round.
    inline bool eeCheckpointDue(PS2Runtime *runtime, uint32_t cycles = 32u) noexcept
    {
        const FastDispatch &fast = g_fastDispatch;
        if (cycles == 32u && fast.enabled)
        {
            const uint64_t cycle = *fast.eeCycle + relaxedLoad(fast.loopCycles);
            if (cycle < relaxedLoad(*fast.fastUntil))
            {
                *fast.eeCycle = cycle;
                return false;
            }
        }
        return eeCheckpointDueSlow(runtime, cycles);
    }
    // COP0 Count: the EE cycle counter, plus the offset MTC0 Count left in ctx->cop0_count.
    uint32_t readCop0Count(PS2Runtime *runtime, R5900Context *ctx) noexcept;
    void writeCop0Count(PS2Runtime *runtime, R5900Context *ctx, uint32_t value) noexcept;

    void SignalException(PS2Runtime *runtime, R5900Context *ctx, PS2Exception exception);
    void handleSyscall(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId);
    void handleBreak(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx);
    void handleTrap(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx);
    void handleTLBR(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx);
    void handleTLBWI(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx);
    void handleTLBWR(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx);
    void handleTLBP(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx);
    void clearLLBit(PS2Runtime *runtime, R5900Context *ctx);

    void kickGifDmaChainFromMMIO(PS2Runtime *runtime,
                                 uint8_t *rdram,
                                 R5900Context *ctx,
                                 uint32_t dPcrValue,
                                 uint32_t dStatValue,
                                 uint32_t tadr,
                                 uint32_t chcr);
    void executeVU0Microprogram(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t address);
    void vu0StartMicroProgram(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t address);
}

namespace ps2_stubs
{
    // Called by the wrappers of functions that have no handler yet.
    void TODO_NAMED(const char *name, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}

#endif // PS2_GUEST_ABI_H
