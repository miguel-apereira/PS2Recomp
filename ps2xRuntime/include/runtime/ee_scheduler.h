#pragma once

#include "ps2_runtime.h"
#include "ps2_guest_abi.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <variant>
#include <string>
#include <vector>

// This exception is the EE equivalent of a longjmp to the dispatcher.  It is
// not an error and must only be caught at EeScheduler::run().
struct EeDispatcherTransfer final
{
};

enum class EeThreadStatus : uint8_t
{
    Running,
    Ready,
    Waiting,
    WaitingSuspended,
    Suspended,
    Dormant,
};

enum class EeWaitReason : uint8_t
{
    None,
    Sleep,
    Semaphore,
    EventFlag,
    VSync,
    External,
    Mpeg,
};

struct EeSemaphoreWait
{
    int id = 0;
};

struct EeEventFlagWait
{
    int id = 0;
    uint32_t bits = 0;
    uint32_t mode = 0;
    uint32_t resultAddress = 0;
};

struct EeVSyncWait
{
    uint64_t afterTick = 0;
    int fixedResult = -1;
};

struct EeExternalWait
{
    uint32_t type = 0;
    uint64_t token = 0;
};

using EeWaitPayload = std::variant<std::monostate,
                                   EeSemaphoreWait,
                                   EeEventFlagWait,
                                   EeVSyncWait,
                                   EeExternalWait>;

struct EeWaitState
{
    EeWaitReason reason = EeWaitReason::None;
    EeWaitPayload payload{};
    std::function<void(R5900Context &)> completion;
};

enum class GuestInvocationKind : uint8_t
{
    Interrupt,
    Alarm,
    GsCallback,
    RpcCallback,
    SyscallOverride,
    ExitHandler,
    HleCall,
    SifCommand,
};

struct GuestInvocation
{
    GuestInvocationKind kind = GuestInvocationKind::Interrupt;
    uint64_t sequence = 0;
    uint64_t tag = 0;
    R5900Context context{};
    std::function<void(const R5900Context &, R5900Context &)> onComplete;
};

struct GuestThread
{
    int id = 0;
    R5900Context context{};
    uint32_t entry = 0;
    uint32_t stack = 0;
    uint32_t stackSize = 0;
    uint32_t gp = 0;
    uint32_t attr = 0;
    uint32_t option = 0;
    uint32_t arg = 0;
    int initialPriority = 0;
    int currentPriority = 0;
    EeThreadStatus status = EeThreadStatus::Dormant;
    int suspendCount = 0;
    uint32_t wakeupCount = 0;
    bool ownsStack = false;
    uint32_t tlsBase = 0;
    EeWaitState wait{};
    std::function<void(R5900Context &)> resumeCompletion;
    std::vector<GuestInvocation> invocations;

    [[nodiscard]] R5900Context &activeContext()
    {
        return invocations.empty() ? context : invocations.back().context;
    }

    [[nodiscard]] const R5900Context &activeContext() const
    {
        return invocations.empty() ? context : invocations.back().context;
    }
};

struct EeSemaphore
{
    int id = 0;
    int count = 0;
    int maxCount = 0;
    int initCount = 0;
    uint32_t attr = 0;
    uint32_t option = 0;
    std::deque<int> waiters;
};

struct EeEventFlag
{
    int id = 0;
    uint32_t attr = 0;
    uint32_t option = 0;
    uint32_t initBits = 0;
    uint32_t bits = 0;
    std::deque<int> waiters;
};

struct EeAlarm
{
    int id = 0;
    uint16_t ticks = 0;
    uint32_t handler = 0;
    uint32_t argument = 0;
    uint32_t gp = 0;
    uint32_t sp = 0;
};

struct EeIrqHandler
{
    int id = 0;
    uint32_t cause = 0;
    uint32_t handler = 0;
    uint32_t argument = 0;
    uint32_t gp = 0;
    uint32_t sp = 0;
    bool enabled = true;
    int order = 0;
};

struct EeThreadSnapshot
{
    int id = 0;
    uint32_t pc = 0;
    uint32_t ra = 0;
    uint32_t sp = 0;
    uint32_t contextGp = 0;
    uint32_t entry = 0;
    uint32_t stack = 0;
    uint32_t stackSize = 0;
    uint32_t gp = 0;
    int initialPriority = 0;
    int currentPriority = 0;
    EeThreadStatus status = EeThreadStatus::Dormant;
    EeWaitReason waitReason = EeWaitReason::None;
    int waitId = 0;
    int suspendCount = 0;
    uint32_t wakeupCount = 0;
    uint32_t invocationDepth = 0;
};

struct EeSemaphoreSnapshot
{
    int id = 0;
    int count = 0;
    int maxCount = 0;
    uint32_t waiters = 0;
};

struct EeEventFlagSnapshot
{
    int id = 0;
    uint32_t bits = 0;
    uint32_t initBits = 0;
    uint32_t attr = 0;
    uint32_t waiters = 0;
};

struct EeKernelSnapshot
{
    uint64_t sequence = 0;
    uint64_t eeCycle = 0;
    uint64_t sliceEndCycle = 0;
    uint64_t nextEventCycle = 0;
    int runningThreadId = 0;
    std::vector<EeThreadSnapshot> threads;
    std::vector<EeSemaphoreSnapshot> semaphores;
    std::vector<EeEventFlagSnapshot> eventFlags;
};

enum class EeEventType : uint8_t
{
    Stop,
    VBlankStart,
    VBlankEnd,
    Dmac,
    ExternalWake,
    Alarm,
};

struct EeEvent
{
    EeEventType type = EeEventType::ExternalWake;
    uint32_t id = 0;
    uint64_t value = 0;
};

struct EeThreadCreateParams
{
    uint32_t attr = 0;
    uint32_t entry = 0;
    uint32_t stack = 0;
    uint32_t stackSize = 0;
    uint32_t gp = 0;
    int priority = 0;
    uint32_t option = 0;
};

// The video standard the VBlanks follow: NTSC (60 a second, the default) or
// PAL (50). Set before the guest starts. The EE timers' HBlank clock follows.
void ps2SetVideoPal(bool pal) noexcept;
bool ps2VideoPal() noexcept;

class EeScheduler
{
public:
    static constexpr int kMainThreadId = 1;
    // Unwinds to the dispatcher (C++ exceptions) since the last call.
    static uint64_t takeTransfers() noexcept;
    // The transfers since the last call by why and from which guest thread,
    // the commonest four: "block Semaphore t7 320, preempt t1 300, ...".
    static std::string takeTransferBreakdown();
    static constexpr int kFirstThreadId = 2;
    static constexpr int kLastThreadId = 255;
    static constexpr int kPriorityCount = 128;
    static constexpr uint64_t kEeClockHz = 294912000ull;
    static constexpr uint32_t kGeneratedCheckpointCycles = 32u;
    static constexpr uint32_t kGuestDispatchCycles = 8u;
    static constexpr uint64_t kDefaultTimeSliceCycles = 65536ull;

    explicit EeScheduler(PS2Runtime &runtime);
    ~EeScheduler();

    EeScheduler(const EeScheduler &) = delete;
    EeScheduler &operator=(const EeScheduler &) = delete;

    void reset(uint8_t *rdram, const R5900Context &mainContext);
    void run();
    void requestStop();
    void postEvent(EeEvent event);
    // At every guest call and loop edge. The common case is one add and one
    // compare: m_fastUntil is the EE cycle up to which nothing can be due (the
    // next deadline, the end of the time slice, the next EE timer interrupt,
    // at most kAccountStrideCycles on); anything that may make a checkpoint
    // due sooner (raiseCheckpoint, a new deadline, a new slice) clears it.
    // The EE timers and the IOP get their cycles in the slow path.
    [[nodiscard]] bool checkpointDue(uint32_t cycles = kGeneratedCheckpointCycles) noexcept
    {
        m_eeCycle += std::max<uint32_t>(1u, cycles);
        if (m_eeCycle < m_fastUntil.load(std::memory_order_relaxed)) [[likely]]
        {
            return false;
        }
        return checkpointSlow();
    }
    // Charges cycles and hands them to the EE timers and the IOP now.
    void accountCycles(uint32_t cycles) noexcept
    {
        m_eeCycle += std::max<uint32_t>(1u, cycles);
        flushAccounting();
    }
    // The EE cycles charged since the last call go to the EE timers and the IOP.
    void flushAccounting() noexcept
    {
        const uint64_t pending = m_eeCycle - m_accountedCycle;
        if (pending == 0u)
        {
            return;
        }
        m_accountedCycle = m_eeCycle;
        m_pendingEeTimerInterrupts |= m_runtime.memory().advanceEeTimers(pending);
        m_runtime.advanceIopEeCycles(pending);
        if (m_pendingEeTimerInterrupts != 0u)
        {
            raiseCheckpoint();
        }
    }
    // A checkpoint is due at the next guest checkpoint (any thread).
    void raiseCheckpoint() noexcept
    {
        m_checkpointPending.store(true, std::memory_order_seq_cst);
        m_fastUntil.store(0u, std::memory_order_seq_cst);
    }
    // EE cycles the timers and the IOP may lag behind before the slow path runs.
    static constexpr uint64_t kAccountStrideCycles = 256u;
    // checkpointDue past m_fastUntil: accounting, then the full check.
    [[nodiscard]] bool checkpointSlow() noexcept;
    // checkpointDue at the end of a time slice: a reschedule, or a new slice.
    [[nodiscard]] bool sliceEnded() noexcept;
    // EE overclock, in percent of the PS2's speed (100: none). The fixed
    // charges for guest code (loop iterations, dispatches) are divided by
    // it, so the guest gets that much more work done per frame: a game
    // that slows down on a PS2 when its frame takes too long no longer
    // does, as long as the host keeps up. The clock itself still runs at
    // the PS2's rate (VBlanks, timers and the IOP keep real time). May
    // change while the guest runs.
    void setOverclock(uint32_t percent) noexcept
    {
        percent = std::clamp(percent, 25u, 800u);
        m_guestCycleScale.store((256u * 100u + percent / 2u) / percent, std::memory_order_relaxed);
        ps2_guest::g_fastDispatch.callCycles.store(guestCycles(kGuestDispatchCycles), std::memory_order_relaxed);
        ps2_guest::g_fastDispatch.loopCycles.store(guestCycles(kGeneratedCheckpointCycles), std::memory_order_relaxed);
    }
    // The clock and checkpoint limit for the inline path of direct calls.
    void exportFastDispatch(ps2_guest::FastDispatch &fast) noexcept
    {
        fast.eeCycle = &m_eeCycle;
        fast.fastUntil = &m_fastUntil;
        fast.callCycles.store(guestCycles(kGuestDispatchCycles), std::memory_order_relaxed);
        fast.loopCycles.store(guestCycles(kGeneratedCheckpointCycles), std::memory_order_relaxed);
    }
    [[nodiscard]] uint32_t overclock() const noexcept
    {
        return (256u * 100u) / std::max(1u, m_guestCycleScale.load(std::memory_order_relaxed));
    }
    // The cycles to charge guest code that ran `cycles` PS2 cycles' worth (setOverclock).
    [[nodiscard]] uint32_t guestCycles(uint32_t cycles) const noexcept
    {
        return std::max(1u, (cycles * m_guestCycleScale.load(std::memory_order_relaxed)) >> 8);
    }
    [[nodiscard]] bool isExecutingGuest() const noexcept;
    // EE cycles accounted so far (COP0 Count runs from these).
    [[nodiscard]] uint64_t eeCycle() const noexcept { return m_eeCycle; }

    // VBlank catch-up. Off: a VBlank waits for both its host time and its
    // EE cycles, so an EE that runs slower than the PS2 runs the game in
    // slow motion. On: once a VBlank's host time has passed it fires without
    // waiting for the rest of its EE cycles (once the guest has done at
    // least an eighth of a PS2 frame's work since the last one, whatever the
    // overclock; a quarter of that once it is a whole frame late), so a slow
    // host drops frames instead and the game keeps real time. May change
    // while the guest runs.
    void setVBlankCatchUp(bool enabled) noexcept { m_vblankCatchUp.store(enabled, std::memory_order_relaxed); }
    [[nodiscard]] bool vblankCatchUp() const noexcept { return m_vblankCatchUp.load(std::memory_order_relaxed); }

    // VBlank hold. A game that flips at VBlanks loses a whole VBlank when a
    // frame's work ends a little after one: 17 ms of work at 60 VBlanks a
    // second show as 30 frames a second. With a hold, a VBlank whose host
    // time has come waits while `busy` says the host's frame is still in
    // work, at most `most` past its host time, and fires as soon as `busy`
    // says no. The VBlanks after it keep their own host times (the grid does
    // not move), so a frame that starts late has that much less time, and the
    // lateness never passes `most`: beyond it the VBlank fires without the
    // frame, as without a hold. Only with VBlank catch-up at a game speed
    // above 0, and only while a guest thread has work (an idle EE takes the
    // VBlank at once). `busy` is called on the executor thread, inside the
    // scheduler (it must not call back into it), with the current host time.
    // Set it before run(); `most` may change while the guest runs, 0 is off.
    void setVBlankHold(std::function<bool(std::chrono::steady_clock::time_point)> busy,
                       std::chrono::nanoseconds most);
    void setVBlankHoldMost(std::chrono::nanoseconds most) noexcept
    {
        m_vblankHoldNs.store(most.count() < 0 ? 0 : most.count(), std::memory_order_relaxed);
    }
    [[nodiscard]] std::chrono::nanoseconds vblankHoldMost() const noexcept
    {
        return std::chrono::nanoseconds(m_vblankHoldNs.load(std::memory_order_relaxed));
    }
    // The VBlanks held since the start (never reset, unlike the stats below;
    // from any thread): how many, how many of them fired without their frame
    // after the longest hold, and the host time they fired late, together.
    struct VBlankHoldTotals
    {
        uint64_t held = 0;
        uint64_t expired = 0;
        uint64_t lateNs = 0;
    };
    [[nodiscard]] VBlankHoldTotals vblankHoldTotals() const noexcept
    {
        return {m_vblanksHeldEver.load(std::memory_order_relaxed),
                m_vblankHoldsExpiredEver.load(std::memory_order_relaxed),
                m_vblankHoldEverNs.load(std::memory_order_relaxed)};
    }

    // Display sync: each VBlank's host time snaps to the display's refresh
    // grid (anchor: the host time of one display vblank; period: its refresh
    // period) plus offset, so the VBlanks keep the display's rate and phase:
    // one per refresh at 60 Hz, one per n refreshes at n times 60 Hz. Used
    // only at normal speed and when the VBlank period is within 1% of a whole
    // number of refreshes; period 0 turns it off. May change while the guest runs.
    void setDisplaySync(std::chrono::steady_clock::time_point anchor, std::chrono::nanoseconds period,
                        std::chrono::nanoseconds offset) noexcept;
    // Whether the last VBlank was snapped to the display.
    [[nodiscard]] bool displaySynced() const noexcept { return m_displaySynced.load(std::memory_order_relaxed); }
    // With VBlank catch-up, the EE clock (EE timers, COP0 Count, the IOP)
    // keeps real time too: host time the EE spends idle counts as EE cycles
    // even when an event wakes it before its next deadline, and a VBlank that
    // came early moves the clock on to the cycle it was due at. Off: the EE
    // clock only counts the cycles the EE ran, so while the EE waits for host
    // work (or idles between events) everything timed by it falls behind the
    // VBlanks. On by default. May change while the guest runs.
    void setClockCatchUp(bool enabled) noexcept { m_clockCatchUp.store(enabled, std::memory_order_relaxed); }
    [[nodiscard]] bool clockCatchUp() const noexcept { return m_clockCatchUp.load(std::memory_order_relaxed); }
    // Host time the EE spent stopped inside one of its own memory accesses,
    // waiting for host work on another thread (a GS register write that waits
    // for VU1 to finish the frame before it, for one). No checkpoint can run
    // there, so with clock catch-up the next one counts that time as EE
    // cycles, as the PS2's clock runs on while its EE stalls. It never takes
    // the clock past real time (the host time of the next VBlank). Safe from
    // a memory access; only the EE's own thread's stalls count.
    void creditStall(std::chrono::nanoseconds waited) noexcept;
    [[nodiscard]] bool onExecutorThread() const noexcept { return m_executorThread == std::this_thread::get_id(); }

    // Live controls for a host's developer tools, safe from any thread.
    // Pause: the EE stops at its next checkpoint, so the guest's threads,
    // VBlanks and timers all wait. On resume, host deadlines move on by the
    // time spent paused, so the game carries on where it stopped instead of
    // catching up.
    void setPaused(bool paused);
    // True while the EE is held by setPaused (not just asked to stop).
    [[nodiscard]] bool paused() const noexcept { return m_pausedNow.load(std::memory_order_acquire); }
    // Resumes until the next VBlank starts, then pauses again.
    void stepVBlank();
    // Game speed: VBlank host time runs at this multiple of real time (0.5 is
    // half speed, 2 is double when the host keeps up). 0: unlimited, VBlanks
    // follow EE cycles only (catch-up does not apply).
    void setSpeed(float speed) noexcept { m_speed.store(speed < 0.0f ? 0.0f : speed, std::memory_order_relaxed); }
    [[nodiscard]] float speed() const noexcept { return m_speed.load(std::memory_order_relaxed); }
    struct VBlankCatchUpStats
    {
        uint64_t caughtUp = 0;  // VBlanks fired before the EE reached their cycles
        uint64_t skippedCycles = 0; // EE cycles they came early by
        uint64_t clockCycles = 0;   // EE cycles the clock moved on by (setClockCatchUp)
        uint64_t stallCycles = 0;   // of those, for the EE's stalls (creditStall)
        uint64_t dropped = 0;   // VBlanks dropped because the host fell too far behind
        uint64_t pacingWaitNs = 0; // host time the EE waited for a due VBlank's host time
        uint64_t idleWaitNs = 0;   // host time it waited with no guest thread to run
        uint64_t held = 0;         // VBlanks that waited for the host's frame (setVBlankHold)
        uint64_t holdExpired = 0;  // of those, the ones that fired without it after the longest hold
        uint64_t holdNs = 0;       // host time the held ones fired after their own, together
    };
    // Counts since the last call.
    [[nodiscard]] VBlankCatchUpStats takeVBlankCatchUpStats() noexcept;

    // Kernel object API. All calls except postEvent/requestStop execute on the
    // EE executor and therefore need no host synchronization.
    void setupCurrentThread(uint32_t stack, uint32_t stackSize, uint32_t gp);
    // Lowest address of the current thread's stack, or 0 when it has none.
    [[nodiscard]] uint32_t currentThreadStack();
    int createThread(const EeThreadCreateParams &params);
    int deleteThread(int id, uint32_t &ownedStack);
    int startThread(int id, uint32_t arg, const R5900Context &caller, bool interruptSafe);
    [[noreturn]] void exitCurrent(bool deleteThread);
    int terminateThread(int id, uint32_t &ownedStack, bool interruptSafe);
    int suspendThread(int id, bool interruptSafe);
    int resumeThread(int id, bool interruptSafe);
    void sleepCurrent();
    int wakeupThread(int id, bool interruptSafe);
    int cancelWakeup(int id);
    int changePriority(int id, int priority, bool interruptSafe, int &oldPriority);
    int rotateReadyQueue(int priority, bool interruptSafe);
    int releaseWait(int id, bool interruptSafe);
    void transferIfRequested(bool interruptSafe);

    int createSemaphore(int initCount, int maxCount, uint32_t attr, uint32_t option);
    int deleteSemaphore(int id, bool interruptSafe);
    int signalSemaphore(int id, bool interruptSafe);
    int pollSemaphore(int id);
    void waitSemaphore(int id);

    int createEventFlag(uint32_t initialBits, uint32_t attr, uint32_t option);
    int deleteEventFlag(int id, bool interruptSafe);
    int setEventFlag(int id, uint32_t bits, bool interruptSafe);
    int clearEventFlag(int id, uint32_t mask);
    int pollEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t &observedBits);
    void waitEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t resultAddress);

    int setAlarm(uint16_t ticks, uint32_t handler, uint32_t argument, uint32_t gp, uint32_t sp);
    int cancelAlarm(int id);
    void queueInvocation(GuestInvocation invocation);
    [[noreturn]] void invokeCurrent(GuestInvocation invocation);
    [[noreturn]] void invokeCurrentSequence(std::vector<GuestInvocation> invocations);
    [[nodiscard]] bool hasInvocation(GuestInvocationKind kind, uint64_t tag) const;
    [[nodiscard]] uint32_t invocationStackTop();

    int addIrqHandler(bool dmac,
                      uint32_t cause,
                      uint32_t handler,
                      bool append,
                      uint32_t argument,
                      uint32_t gp,
                      uint32_t sp);
    int removeIrqHandler(bool dmac, uint32_t cause, int id);
    int setIrqHandlerEnabled(bool dmac, int id, bool enabled);
    int setIrqCauseEnabled(bool dmac, uint32_t cause, bool enabled);
    void dispatchIrq(bool dmac, uint32_t cause);
    void setVSyncFlag(uint32_t flagAddress, uint32_t tickAddress);
    [[nodiscard]] uint64_t currentVSyncTick() const noexcept;
    uint32_t setGsVSyncCallback(uint32_t callback, uint32_t gp, uint32_t sp);

    [[noreturn]] void waitVSync(uint64_t afterTick, int fixedResult = -1, std::function<void(R5900Context &)> completion = {});
    void completeVSync(uint64_t tick);
    void completeExternalWait(uint32_t type, uint64_t token, int result);
    [[noreturn]] void waitExternal(EeWaitReason reason, uint32_t type, uint64_t token, std::function<void(R5900Context &)> completion = {});

    [[nodiscard]] GuestThread *thread(int id);
    [[nodiscard]] const GuestThread *thread(int id) const;
    [[nodiscard]] EeSemaphore *semaphore(int id);
    [[nodiscard]] const EeSemaphore *semaphore(int id) const;
    [[nodiscard]] EeEventFlag *eventFlag(int id);
    [[nodiscard]] const EeEventFlag *eventFlag(int id) const;
    [[nodiscard]] GuestThread *currentThread();
    [[nodiscard]] const GuestThread *currentThread() const;
    [[nodiscard]] int currentThreadId() const noexcept;
    [[nodiscard]] R5900Context *currentContext();
    // The context that holds VU0's registers now: the one running guest code,
    // or between guest runs the scheduler's own copy. VU0 is one unit on the
    // PS2, so host code that runs VU0 (VIF0's MSCAL) should use this one.
    [[nodiscard]] R5900Context &vu0Context();
    [[nodiscard]] uint8_t *rdram() const noexcept;

    // Direct syscall tests use the same main-thread record without starting a
    // second executor. Production execution calls reset() before run().
    void bindMainContextForSyscall(R5900Context &ctx, uint8_t *rdram);

    [[nodiscard]] EeKernelSnapshot snapshot() const;
    // For diagnostics from any thread: whether a posted event or a wake is
    // waiting for the next full pass.
    [[nodiscard]] bool checkpointPending() const { return m_checkpointPending.load(std::memory_order_acquire); }
    void publishSnapshot();

private:
    struct ScheduledEvent
    {
        uint64_t deadlineCycle = 0;
        std::chrono::steady_clock::time_point hostDeadline{};
        EeEvent event{};
        uint64_t sequence = 0;
        bool early = false; // brought forward by VBlank catch-up
        uint64_t dueCycle = 0; // early: the cycle it was due at before that
        bool holding = false; // VBlank hold: not due in this pass (see m_holdRecheckCycle)
        bool held = false;    // it waited at least one pass (for the stats)
    };

    void assertExecutor() const;
    // Moves the EE clock on by `cycles` the EE did not run (setClockCatchUp).
    void catchUpClock(uint64_t cycles);
    // Counts the stalls creditStall noted as EE cycles, up to real time.
    // Called with m_eventMutex held.
    void applyStallCredit(std::chrono::steady_clock::time_point now);
    [[nodiscard]] int allocateThreadId();
    GuestThread &acquireInvocationThread();
    void enqueueReady(GuestThread &thread, bool front = false);
    void removeReady(GuestThread &thread);
    [[nodiscard]] GuestThread *selectReady();
    void makeRunning(GuestThread &thread);
    void makeDormant(GuestThread &thread);
    void removeFromWaitObject(GuestThread &thread);
    [[noreturn]] void blockCurrent(EeWaitState wait);
    void makeReady(GuestThread &thread, int result, bool interruptSafe);
    void requestPreemptionIfHigher(const GuestThread &readyThread, bool interruptSafe);
    void applyPendingPreemption();
    void processPendingEvents();
    void processDueDeadlines();
    void processEvent(const EeEvent &event);
    void finishEventWaiters(EeEventFlag &flag, bool interruptSafe);
    [[nodiscard]] static bool eventCondition(uint32_t current, uint32_t requested, uint32_t mode);
    static int waitObjectId(const EeWaitState &wait);
    void writeGuestU32(uint32_t address, uint32_t value);
    void waitForEvent();
    void waitWhilePaused();
    void runPacer();
    void stopPacer();
    void scheduleEvent(uint64_t deadlineCycle, std::chrono::steady_clock::time_point hostDeadline, EeEvent event);
    void updateNextDeadline();
    [[nodiscard]] bool hasReadyAtOrAbovePriority(int priority) const;
    void renewTimeSlice();
    void copyMainContextToRuntime();
    void publishDebugContext(const R5900Context &context);
    void publishIdleDebugContext();
    void loadVu0(R5900Context &context);
    void saveVu0();

    PS2Runtime &m_runtime;
    uint8_t *m_rdram = nullptr;
    std::array<std::deque<int>, kPriorityCount> m_readyQueues{};
    std::unordered_map<int, GuestThread> m_threads;
    std::unordered_map<int, EeSemaphore> m_semaphores;
    std::unordered_map<int, EeEventFlag> m_eventFlags;
    std::unordered_map<int, EeAlarm> m_alarms;
    std::unordered_map<int, EeIrqHandler> m_intcHandlers;
    std::unordered_map<int, EeIrqHandler> m_dmacHandlers;
    int m_nextThreadId = kFirstThreadId;
    int m_nextInvocationThreadId = -1;
    int m_nextSemaphoreId = 1;
    int m_nextEventFlagId = 1;
    int m_nextAlarmId = 1;
    int m_nextIntcHandlerId = 1;
    int m_nextDmacHandlerId = 1;
    int m_intcHeadOrder = 0;
    int m_intcTailOrder = 1000;
    int m_dmacHeadOrder = 0;
    int m_dmacTailOrder = 1000;
    uint32_t m_enabledIntcMask = 0xFFFFFFFFu;
    uint32_t m_enabledDmacMask = 0xFFFFFFFFu;
    int m_currentThreadId = 0;
    bool m_rescheduleRequested = false;
    bool m_timeSliceExpired = false;
    bool m_insideInterrupt = false;
    uint32_t m_pendingEeTimerInterrupts = 0;
    uint32_t m_gsIrqRaised = 0; // GS CSR events already raised as INTC cause 0
    uint64_t m_eeCycle = 0;
    uint64_t m_sliceEndCycle = kDefaultTimeSliceCycles;
    std::thread::id m_executorThread{};
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_guestExecuting{false};
    std::atomic<bool> m_stopRequested{false};
    std::atomic<bool> m_checkpointPending{false};
    // See checkpointDue. Its own cache line: other threads clear it, the EE
    // reads it at every checkpoint.
    alignas(64) std::atomic<uint64_t> m_fastUntil{0};
    uint64_t m_accountedCycle = 0; // EE cycles the timers and the IOP have had
    uint32_t m_debugPublishCountdown = 0u;
    // VU0's registers and COP2 control registers belong to the chip, not to
    // a thread: the EE kernel does not switch them, interrupt handlers see
    // what the interrupted code left, and VIF0 runs microprograms on them.
    // They are kept here between guest runs and loaded into the context that
    // runs next (m_vu0Context while it runs).
    R5900Context m_vu0Home{};
    R5900Context *m_vu0Context = nullptr;

    mutable std::mutex m_eventMutex;
    std::condition_variable m_eventCv;
    // Events posted by other threads, taken in one swap by
    // processPendingEvents into m_eventsInFlight; both keep their storage,
    // so posting and taking them allocates nothing once they have grown.
    std::vector<EeEvent> m_events;
    std::vector<EeEvent> m_eventsInFlight;
    std::vector<ScheduledEvent> m_deadlines;
    // The deadlines processDueDeadlines takes, kept for its storage.
    std::vector<ScheduledEvent> m_dueDeadlines;
    std::deque<GuestInvocation> m_pendingInvocations;
    uint64_t m_eventSequence = 0;
    uint64_t m_invocationSequence = 0;
    uint64_t m_vsyncTick = 0;
    uint32_t m_vsyncFlagAddress = 0;
    uint32_t m_vsyncTickAddress = 0;
    uint32_t m_gsVSyncCallback = 0;
    uint32_t m_gsVSyncCallbackGp = 0;
    uint32_t m_gsVSyncCallbackSp = 0;
    std::unordered_map<uint64_t, uint32_t> m_invocationStackTops;
    std::atomic<uint64_t> m_nextDeadlineCycle{0};

    std::atomic<bool> m_vblankCatchUp{false};
    std::atomic<int64_t> m_displayAnchorNs{0}; // steady_clock, since its epoch
    std::atomic<int64_t> m_displayPeriodNs{0};
    std::atomic<int64_t> m_displayOffsetNs{0};
    std::atomic<bool> m_displaySynced{false};
    std::chrono::steady_clock::time_point alignToDisplay(std::chrono::steady_clock::time_point next,
                                                         std::chrono::nanoseconds period) noexcept;
    std::atomic<bool> m_clockCatchUp{true};
    std::atomic<uint32_t> m_guestCycleScale{256u}; // setOverclock: 256 = PS2 speed
    std::atomic<float> m_speed{1.0f};
    std::atomic<bool> m_pauseRequested{false};
    std::atomic<bool> m_pausedNow{false};
    std::atomic<uint64_t> m_pauseAtTick{0}; // stepVBlank: pause once this VBlank starts
    uint64_t m_lastVBlankStartCycle = 0;
    // The EE cycle of the last pass that checked the deadlines (see
    // processPendingEvents).
    uint64_t m_lastFullPassCycle = 0;
    // Wakes the EE at a VBlank's host time while guest code runs, since
    // checkpoints otherwise look at EE cycles only.
    std::thread m_pacer;
    std::condition_variable m_pacerCv;
    bool m_pacerStop = false;
    uint64_t m_deadlineGeneration = 0;
    std::atomic<bool> m_hostDeadlineDue{false};
    std::atomic<uint64_t> m_vblanksCaughtUp{0};
    std::atomic<uint64_t> m_cyclesSkipped{0};
    std::atomic<uint64_t> m_clockCyclesCaughtUp{0};
    std::atomic<int64_t> m_pendingStallNs{0};
    std::atomic<uint64_t> m_stallCyclesCredited{0};
    std::atomic<uint64_t> m_vblanksDropped{0};
    std::atomic<uint64_t> m_pacingWaitNs{0}; // VBlankCatchUpStats
    // VBlank hold (setVBlankHold). While a VBlank is held, the deadlines are
    // looked at again once the EE clock reaches m_holdRecheckCycle.
    std::function<bool(std::chrono::steady_clock::time_point)> m_vblankHoldBusy;
    std::atomic<int64_t> m_vblankHoldNs{0};
    uint64_t m_holdRecheckCycle = 0; // 0: nothing held. With m_eventMutex.
    bool m_eeIdle = false;           // executor only: no guest thread had work at the last look
    std::atomic<uint64_t> m_vblanksHeld{0};
    std::atomic<uint64_t> m_vblankHoldsExpired{0};
    std::atomic<uint64_t> m_vblankHoldTotalNs{0};
    std::atomic<uint64_t> m_vblanksHeldEver{0}; // vblankHoldTotals()
    std::atomic<uint64_t> m_vblankHoldsExpiredEver{0};
    std::atomic<uint64_t> m_vblankHoldEverNs{0};
    std::atomic<uint64_t> m_idleWaitNs{0};

    mutable std::mutex m_snapshotMutex;
    EeKernelSnapshot m_snapshot;
    // The next snapshot is built here, then swapped with m_snapshot: both
    // keep their vectors' storage, so publishing allocates nothing.
    EeKernelSnapshot m_snapshotBuild;
    uint64_t m_snapshotSequence = 0;
};
