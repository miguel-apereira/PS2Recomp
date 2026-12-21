#include "runtime/ee_scheduler.h"
#include "runtime/checkpoint_hold.h"

#include "ps2_log.h"
#include "ps2_runtime_macros.h"

#include <algorithm>
#include <array>
#include <iostream>
#include <unordered_map>
#include <cassert>
#include <cmath>
#include <cstring>
#include <limits>
#include <bit>
#include <stdexcept>

// Host stack unwinds to the dispatcher (EeDispatcherTransfer, a C++ exception
// each): thread switches, blocking waits, interrupt invocations. For stats.
std::atomic<uint64_t> g_eeTransfers{0};

uint64_t EeScheduler::takeTransfers() noexcept
{
    return g_eeTransfers.exchange(0, std::memory_order_relaxed);
}

namespace
{
// Transfers by kind (exit, preempt, invoke, invoke sequence, block + the wait
// reason) and the guest thread they left (ids 0-63; others counted as 63).
constexpr int kTransferKinds = 4 + 8;
constexpr int kTransferThreads = 64;
std::atomic<uint32_t> g_transferCounts[kTransferKinds][kTransferThreads];

// Passes through processPendingEvents and host clock reads in
// processDueDeadlines, for the same stats line.
std::atomic<uint32_t> g_schedulerPasses{0};
std::atomic<uint32_t> g_deadlineClockReads{0};

void countTransfer(int kind, int thread)
{
    const int t = thread < 0 || thread >= kTransferThreads ? kTransferThreads - 1 : thread;
    g_transferCounts[kind][t].fetch_add(1, std::memory_order_relaxed);
}
} // namespace

std::string EeScheduler::takeTransferBreakdown()
{
    static const char *const kKinds[kTransferKinds] = {
        "exit", "preempt", "invoke", "invoke sequence", "block None", "block Sleep", "block Semaphore",
        "block EventFlag", "block VSync", "block External", "block Mpeg", "block other"};
    struct Row
    {
        uint32_t count;
        int kind;
        int thread;
    };
    std::vector<Row> rows;
    for (int k = 0; k < kTransferKinds; ++k)
        for (int t = 0; t < kTransferThreads; ++t)
            if (const uint32_t n = g_transferCounts[k][t].exchange(0u, std::memory_order_relaxed); n != 0u)
                rows.push_back({n, k, t});
    std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) { return a.count > b.count; });
    std::string text;
    for (size_t i = 0; i < rows.size() && i < 4; ++i)
    {
        if (!text.empty())
            text += ", ";
        text += std::string(kKinds[rows[i].kind]) + " t" + std::to_string(rows[i].thread) + " " +
                std::to_string(rows[i].count);
    }
    const uint32_t passes = g_schedulerPasses.exchange(0u, std::memory_order_relaxed);
    const uint32_t reads = g_deadlineClockReads.exchange(0u, std::memory_order_relaxed);
    if (passes != 0u)
    {
        text += (text.empty() ? "" : "; ") + std::string("scheduler passes ") + std::to_string(passes) +
                ", deadline clock reads " + std::to_string(reads);
    }
    return text;
}

namespace
{
    // Diagnostics for a guest thread that ends unexpectedly (its PC reaches 0
    // or code that was never compiled): the last times the scheduler ran it,
    // with PC, SP and RA going in and coming out. A return address read from
    // a wrong stack slot shows as SP drifting between consecutive runs.
    struct ThreadRunRecord
    {
        uint32_t pcIn = 0, spIn = 0, raIn = 0;
        uint32_t pcOut = 0, spOut = 0, raOut = 0;
        uint32_t depth = 0;   // interrupt/callback invocations on the thread
        bool transfer = false; // left by a dispatcher transfer (wait, switch)
        bool returned = false;
    };
    struct ThreadRunHistory
    {
        static constexpr size_t kSize = 48;
        std::array<ThreadRunRecord, kSize> records{};
        size_t next = 0;
        size_t count = 0;
        ThreadRunRecord &begin()
        {
            ThreadRunRecord &record = records[next];
            record = {};
            next = (next + 1) % kSize;
            count = std::min(count + 1, kSize);
            return record;
        }
    };
    std::unordered_map<int, ThreadRunHistory> g_threadRuns; // executor thread only

    void logThreadRuns(int threadId, const char *why)
    {
        const auto found = g_threadRuns.find(threadId);
        std::cerr << "[ee-thread] thread " << threadId << " " << why << "; its last runs (oldest first):" << std::endl;
        if (found == g_threadRuns.end())
        {
            return;
        }
        const ThreadRunHistory &history = found->second;
        for (size_t i = 0; i < history.count; ++i)
        {
            const ThreadRunRecord &r =
                history.records[(history.next + ThreadRunHistory::kSize - history.count + i) % ThreadRunHistory::kSize];
            std::cerr << std::hex << "[ee-thread]   in pc=0x" << r.pcIn << " sp=0x" << r.spIn << " ra=0x" << r.raIn
                      << std::dec << " depth=" << r.depth;
            if (r.returned)
            {
                std::cerr << std::hex << " -> out pc=0x" << r.pcOut << " sp=0x" << r.spOut << " ra=0x" << r.raOut
                          << std::dec << (r.transfer ? " (transfer)" : "");
            }
            std::cerr << std::endl;
        }
    }

    constexpr int KE_OK = 0;
    constexpr int KE_ERROR = -1;
    constexpr int KE_ILLEGAL_PRIORITY = -403;
    constexpr int KE_ILLEGAL_THID = -406;
    constexpr int KE_UNKNOWN_THID = -407;
    constexpr int KE_UNKNOWN_SEMID = -408;
    constexpr int KE_UNKNOWN_EVFID = -409;
    constexpr int KE_DORMANT = -413;
    constexpr int KE_NOT_DORMANT = -414;
    constexpr int KE_NOT_SUSPEND = -415;
    constexpr int KE_NOT_WAIT = -416;
    constexpr int KE_RELEASE_WAIT = -418;
    constexpr int KE_SEMA_ZERO = -419;
    constexpr int KE_SEMA_OVF = -420;
    constexpr int KE_EVF_COND = -421;
    constexpr int KE_WAIT_DELETE = -425;

    constexpr uint32_t WEF_OR = 0x01u;
    constexpr uint32_t WEF_CLEAR = 0x10u;
    constexpr uint32_t WEF_CLEAR_ALL = 0x20u;
    // NTSC by default; PAL (ps2SetVideoPal) has 50 VBlanks a second.
    std::atomic<bool> g_videoPal{false};
    std::chrono::microseconds vblankPeriod()
    {
        return std::chrono::microseconds(g_videoPal.load(std::memory_order_relaxed) ? 20000 : 16667);
    }
    constexpr auto kVBlankDuration = std::chrono::microseconds(500);
    // With VBlank catch-up, a host that falls further behind than this (a
    // stall, a debugger break) drops the backlog instead of firing it.
    constexpr auto kMaxVBlankBacklog = std::chrono::seconds(1);
    constexpr uint64_t kAlarmTickMicroseconds = 64u;
    constexpr uint32_t kDebugPublishDispatchInterval = 4096u;

    constexpr uint64_t microsecondsToEeCycles(uint64_t microseconds)
    {
        return (microseconds * EeScheduler::kEeClockHz + 999999ull) / 1000000ull;
    }

    std::chrono::nanoseconds eeCyclesToHostDuration(uint64_t cycles)
    {
        constexpr uint64_t kNanosecondsPerSecond = 1000000000ull;
        const uint64_t wholeSeconds = cycles / EeScheduler::kEeClockHz;
        const uint64_t remainingCycles = cycles % EeScheduler::kEeClockHz;
        const uint64_t remainingNanoseconds = (remainingCycles * kNanosecondsPerSecond + EeScheduler::kEeClockHz - 1u) / EeScheduler::kEeClockHz;
        return std::chrono::seconds(wholeSeconds) + std::chrono::nanoseconds(remainingNanoseconds);
    }

    uint64_t vblankPeriodCycles()
    {
        return microsecondsToEeCycles(static_cast<uint64_t>(vblankPeriod().count()));
    }
    constexpr uint64_t kVBlankDurationCycles = microsecondsToEeCycles(500u);
    constexpr uint64_t kAlarmTickCycles = microsecondsToEeCycles(kAlarmTickMicroseconds);
    // With VBlank catch-up, the guest gets at least an eighth of a PS2
    // frame's work done between VBlanks, so a backlog after a stall comes at
    // most eight times as fast as normal and the guest keeps working between
    // them. In PS2 cycles: charged as guestCycles() of it, the same work at
    // any overclock (at 400% the clock moves 1/4 as much for it).
    uint64_t minVBlankCatchUpCycles() { return vblankPeriodCycles() / 8u; }
    // A VBlank already a whole frame late in host time needs only a quarter
    // of that: a host whose EE does less than an eighth of a PS2 frame's
    // work per frame still gets its VBlanks on time instead of slow motion.
    uint64_t minLateVBlankCatchUpCycles() { return minVBlankCatchUpCycles() / 4u; }
    // A pass through processPendingEvents with nothing flagged checks the
    // deadlines (and reads the host clock for VBlanks whose host time has
    // passed) only once this many EE cycles have gone by since the last
    // check: about 100 microseconds at the EE's clock rate.
    constexpr uint64_t kFullPassStrideCycles = 29491u;

    template <typename Map>
    int allocatePositiveId(int &nextId, const Map &objects)
    {
        const int first = std::max(1, nextId);
        int candidate = first;
        do
        {
            if (!objects.contains(candidate))
            {
                nextId = (candidate == std::numeric_limits<int>::max()) ? 1 : candidate + 1;
                return candidate;
            }
            candidate = (candidate == std::numeric_limits<int>::max()) ? 1 : candidate + 1;
        } while (candidate != first);
        return 0;
    }
}

EeScheduler::EeScheduler(PS2Runtime &runtime)
    : m_runtime(runtime)
{
}

EeScheduler::~EeScheduler()
{
    requestStop();
    stopPacer();
}

EeScheduler::VBlankCatchUpStats EeScheduler::takeVBlankCatchUpStats() noexcept
{
    VBlankCatchUpStats stats;
    stats.caughtUp = m_vblanksCaughtUp.exchange(0u, std::memory_order_relaxed);
    stats.skippedCycles = m_cyclesSkipped.exchange(0u, std::memory_order_relaxed);
    stats.clockCycles = m_clockCyclesCaughtUp.exchange(0u, std::memory_order_relaxed);
    stats.stallCycles = m_stallCyclesCredited.exchange(0u, std::memory_order_relaxed);
    stats.dropped = m_vblanksDropped.exchange(0u, std::memory_order_relaxed);
    stats.pacingWaitNs = m_pacingWaitNs.exchange(0u, std::memory_order_relaxed);
    stats.idleWaitNs = m_idleWaitNs.exchange(0u, std::memory_order_relaxed);
    stats.held = m_vblanksHeld.exchange(0u, std::memory_order_relaxed);
    stats.holdExpired = m_vblankHoldsExpired.exchange(0u, std::memory_order_relaxed);
    stats.holdNs = m_vblankHoldTotalNs.exchange(0u, std::memory_order_relaxed);
    return stats;
}

void EeScheduler::setVBlankHold(std::function<bool(std::chrono::steady_clock::time_point)> busy,
                                std::chrono::nanoseconds most)
{
    std::lock_guard lock(m_eventMutex);
    m_vblankHoldBusy = std::move(busy);
    setVBlankHoldMost(most);
}

void EeScheduler::runPacer()
{
    std::unique_lock lock(m_eventMutex);
    // Host time up to which VBlanks have been flagged.
    std::chrono::steady_clock::time_point flagged{};
    while (!m_pacerStop)
    {
        const ScheduledEvent *next = nullptr;
        for (const ScheduledEvent &item : m_deadlines)
        {
            if (item.event.type == EeEventType::VBlankStart && item.hostDeadline > flagged &&
                (next == nullptr || item.hostDeadline < next->hostDeadline))
            {
                next = &item;
            }
        }
        const uint64_t generation = m_deadlineGeneration;
        const auto changed = [this, generation]()
        { return m_pacerStop || m_deadlineGeneration != generation; };
        if (next == nullptr)
        {
            m_pacerCv.wait(lock, changed);
            continue;
        }
        const auto deadline = next->hostDeadline;
        if (!m_pacerCv.wait_until(lock, deadline, changed))
        {
            // The VBlank's host time has come. If the EE has not reached its
            // cycles yet, the next checkpoint brings it forward.
            flagged = deadline;
            m_hostDeadlineDue.store(true, std::memory_order_release);
            raiseCheckpoint();
        }
    }
}

void EeScheduler::setDisplaySync(std::chrono::steady_clock::time_point anchor, std::chrono::nanoseconds period,
                                 std::chrono::nanoseconds offset) noexcept
{
    m_displayAnchorNs.store(std::chrono::duration_cast<std::chrono::nanoseconds>(anchor.time_since_epoch()).count(),
                            std::memory_order_relaxed);
    m_displayOffsetNs.store(offset.count(), std::memory_order_relaxed);
    m_displayPeriodNs.store(period.count(), std::memory_order_release);
}

std::chrono::steady_clock::time_point EeScheduler::alignToDisplay(std::chrono::steady_clock::time_point next,
                                                                  std::chrono::nanoseconds period) noexcept
{
    const int64_t refresh = m_displayPeriodNs.load(std::memory_order_acquire);
    if (refresh <= 0)
    {
        m_displaySynced.store(false, std::memory_order_relaxed);
        return next;
    }
    // A whole number of refreshes per VBlank (60, 120, 180 Hz...), within 1%.
    const double ratio = static_cast<double>(period.count()) / static_cast<double>(refresh);
    const double whole = std::round(ratio);
    if (whole < 1.0 || std::abs(ratio - whole) > 0.01 * whole)
    {
        m_displaySynced.store(false, std::memory_order_relaxed);
        return next;
    }
    // The refresh (plus offset) nearest to the VBlank's own time: the VBlanks
    // follow the display's clock, and a phase error is gone after one VBlank.
    const int64_t anchor = m_displayAnchorNs.load(std::memory_order_relaxed) + m_displayOffsetNs.load(std::memory_order_relaxed);
    const int64_t at = std::chrono::duration_cast<std::chrono::nanoseconds>(next.time_since_epoch()).count();
    const double steps = std::round(static_cast<double>(at - anchor) / static_cast<double>(refresh));
    const int64_t aligned = anchor + static_cast<int64_t>(steps) * refresh;
    m_displaySynced.store(true, std::memory_order_relaxed);
    return std::chrono::steady_clock::time_point(
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(aligned)));
}

void EeScheduler::stopPacer()
{
    {
        std::lock_guard lock(m_eventMutex);
        m_pacerStop = true;
    }
    m_pacerCv.notify_all();
    if (m_pacer.joinable())
    {
        m_pacer.join();
    }
}

void EeScheduler::reset(uint8_t *rdram, const R5900Context &mainContext)
{
    m_executorThread = std::this_thread::get_id();
    m_rdram = rdram;
    m_readyQueues = {};
    m_threads.clear();
    m_semaphores.clear();
    m_eventFlags.clear();
    m_alarms.clear();
    m_intcHandlers.clear();
    m_dmacHandlers.clear();
    m_nextThreadId = kFirstThreadId;
    m_nextInvocationThreadId = -1;
    m_nextSemaphoreId = 1;
    m_nextEventFlagId = 1;
    m_nextAlarmId = 1;
    m_nextIntcHandlerId = 1;
    m_nextDmacHandlerId = 1;
    m_intcHeadOrder = 0;
    m_intcTailOrder = 1000;
    m_dmacHeadOrder = 0;
    m_dmacTailOrder = 1000;
    m_enabledIntcMask = 0xFFFFFFFFu;
    m_enabledDmacMask = 0xFFFFFFFFu;
    m_currentThreadId = 0;
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
    m_insideInterrupt = false;
    m_pendingEeTimerInterrupts = 0u;
    m_gsIrqRaised = 0u;
    m_eeCycle = 0u;
    m_accountedCycle = 0u;
    m_fastUntil.store(0u, std::memory_order_seq_cst);
    m_sliceEndCycle = kDefaultTimeSliceCycles;
    m_stopRequested.store(false, std::memory_order_release);
    m_checkpointPending.store(false, std::memory_order_release);
    m_hostDeadlineDue.store(false, std::memory_order_release);
    m_holdRecheckCycle = 0u;
    m_eeIdle = false;
    m_lastVBlankStartCycle = 0u;
    m_lastFullPassCycle = 0u;
    m_vblanksCaughtUp.store(0u, std::memory_order_relaxed);
    m_cyclesSkipped.store(0u, std::memory_order_relaxed);
    m_vblanksDropped.store(0u, std::memory_order_relaxed);
    m_pendingStallNs.store(0, std::memory_order_relaxed);
    m_debugPublishCountdown = 0u;
    {
        std::lock_guard lock(m_eventMutex);
        m_events.clear();
        m_deadlines.clear();
        m_pendingInvocations.clear();
    }
    m_eventSequence = 0;
    m_invocationSequence = 0;
    m_vsyncTick = 0;
    m_vsyncFlagAddress = 0;
    m_vsyncTickAddress = 0;
    m_gsVSyncCallback = 0;
    m_gsVSyncCallbackGp = 0;
    m_gsVSyncCallbackSp = 0;
    m_runtime.memory().gs().vsyncTick.store(0u, std::memory_order_release);
    m_runtime.memory().resetEeTimers();

    m_vu0Home = mainContext;
    m_vu0Home.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    m_vu0Context = nullptr;

    GuestThread main{};
    main.id = kMainThreadId;
    main.context = mainContext;
    main.entry = mainContext.pc;
    // $sp is live execution state, not the stable initial stack descriptor
    // returned by ReferThreadStatus. SetupThread records that metadata.
    main.stack = 0u;
    main.gp = getRegU32(&mainContext, 28);
    main.initialPriority = 0;
    main.currentPriority = 0;
    main.status = EeThreadStatus::Ready;
    m_threads.emplace(main.id, std::move(main));
    m_readyQueues[0].push_back(kMainThreadId);
    scheduleEvent(m_eeCycle + vblankPeriodCycles(),
                  std::chrono::steady_clock::now() + vblankPeriod(),
                  EeEvent{EeEventType::VBlankStart, 0, 0});
    publishSnapshot();
}

void EeScheduler::run()
{
    assertExecutor();
    m_running.store(true, std::memory_order_release);

    struct PacerGuard
    {
        EeScheduler &scheduler;
        ~PacerGuard() { scheduler.stopPacer(); }
    } pacerGuard{*this};
    // The pacer runs even without catch-up, which may be turned on later.
    if (!m_pacer.joinable())
    {
        {
            std::lock_guard lock(m_eventMutex);
            m_pacerStop = false;
        }
        m_pacer = std::thread([this]()
                              { runPacer(); });
    }

    while (!m_stopRequested.load(std::memory_order_acquire))
    {
        processPendingEvents();
        if (m_stopRequested.load(std::memory_order_acquire))
        {
            break;
        }

        if (m_currentThreadId == 0)
        {
            GuestThread *next = selectReady();
            if (!next && m_pendingInvocations.empty())
            {
                copyMainContextToRuntime();
                publishIdleDebugContext();
                publishSnapshot();
                m_eeIdle = true; // no VBlank is held for an EE with nothing to run
                waitForEvent();
                continue;
            }
            if (next)
            {
                makeRunning(*next);
            }
            else
            {
                GuestThread *owner = &acquireInvocationThread();
                GuestInvocation invocation = std::move(m_pendingInvocations.front());
                m_pendingInvocations.pop_front();
                owner->status = EeThreadStatus::Running;
                m_currentThreadId = owner->id;
                renewTimeSlice();
                if (getRegU32(&invocation.context, 29) == 0u)
                {
                    SET_GPR_U32(&invocation.context, 29, invocationStackTop());
                }
                owner->invocations.push_back(std::move(invocation));
            }
        }

        m_eeIdle = false;
        GuestThread *running = currentThread();
        assert(running != nullptr);
        if (running->resumeCompletion)
        {
            auto completion = std::move(running->resumeCompletion);
            running->resumeCompletion = {};
            try
            {
                completion(running->activeContext());
            }
            catch (const EeDispatcherTransfer &)
            {
            }
            if (m_currentThreadId == 0)
            {
                continue;
            }
        }
        R5900Context &context = running->activeContext();
        if (m_debugPublishCountdown == 0u)
        {
            copyMainContextToRuntime();
            publishSnapshot();
            m_debugPublishCountdown = kDebugPublishDispatchInterval - 1u;
        }
        else
        {
            --m_debugPublishCountdown;
        }

        publishDebugContext(context);

        if (context.pc == 0u)
        {
            if (!running->invocations.empty())
            {
                GuestInvocation completed = std::move(running->invocations.back());
                running->invocations.pop_back();
                if (completed.onComplete)
                {
                    try
                    {
                        completed.onComplete(completed.context, running->activeContext());
                    }
                    catch (const EeDispatcherTransfer &)
                    {
                    }
                }
                continue;
            }
            if (running->id > 0)
            {
                std::cerr << std::hex << "[ee-thread] thread " << std::dec << running->id << std::hex
                          << " (entry 0x" << running->entry << ") reached PC 0: ra=0x" << getRegU32(&context, 31)
                          << " sp=0x" << getRegU32(&context, 29) << " v0=0x" << getRegU32(&context, 2)
                          << " v1=0x" << getRegU32(&context, 3)
                          << std::dec << std::endl;
                logThreadRuns(running->id, "ended");
            }
            makeDormant(*running);
            m_currentThreadId = 0;
            copyMainContextToRuntime();
            publishIdleDebugContext();
            publishSnapshot();
            continue;
        }

        if (!m_pendingInvocations.empty() && running->invocations.empty())
        {
            GuestInvocation invocation = std::move(m_pendingInvocations.front());
            m_pendingInvocations.pop_front();
            if (getRegU32(&invocation.context, 29) == 0u)
            {
                SET_GPR_U32(&invocation.context, 29, invocationStackTop());
            }
            running->invocations.push_back(std::move(invocation));
            continue;
        }

        if (!m_runtime.hasFunction(context.pc))
        {
            if (!running->invocations.empty())
            {
                context.pc = 0u;
            }
            else
            {
                m_runtime.reportMissingFunction(m_rdram,
                                                &context,
                                                context.pc,
                                                context.pc,
                                                PS2Runtime::GuestBranchKind::DirectJump,
                                                "EE scheduler");
                logThreadRuns(running->id, "resumed at code that was never compiled");
                makeDormant(*running);
                m_currentThreadId = 0;
            }
            continue;
        }
        PS2Runtime::RecompiledFunction function = m_runtime.lookupFunction(context.pc);

        if (checkpointDue(guestCycles(kGuestDispatchCycles)))
        {
            continue;
        }

        const int runThreadId = running->id;
        const size_t runDepth = running->invocations.size();
        ThreadRunRecord *run = nullptr;
        if (runThreadId > 0 && runDepth == 0u)
        {
            run = &g_threadRuns[runThreadId].begin();
            run->pcIn = context.pc;
            run->spIn = getRegU32(&context, 29);
            run->raIn = getRegU32(&context, 31);
            run->depth = static_cast<uint32_t>(runDepth);
        }
        try
        {
            m_insideInterrupt = !running->invocations.empty() && running->invocations.back().kind == GuestInvocationKind::Interrupt;
            loadVu0(context);
            m_guestExecuting.store(true, std::memory_order_release);
            function(m_rdram, &context, &m_runtime);
            m_guestExecuting.store(false, std::memory_order_release);
            saveVu0();
            m_insideInterrupt = false;
            if (run)
            {
                run->returned = true;
                run->pcOut = context.pc;
                run->spOut = getRegU32(&context, 29);
                run->raOut = getRegU32(&context, 31);
            }
        }
        catch (const EeDispatcherTransfer &)
        {
            if (run)
            {
                if (GuestThread *owner = thread(runThreadId); owner && owner->invocations.empty())
                {
                    const R5900Context &own = owner->activeContext();
                    run->returned = true;
                    run->transfer = true;
                    run->pcOut = own.pc;
                    run->spOut = getRegU32(&own, 29);
                    run->raOut = getRegU32(&own, 31);
                }
            }
            // Whatever threw saved VU0 first (the context may be gone now).
            m_vu0Context = nullptr;
            m_guestExecuting.store(false, std::memory_order_release);
            m_insideInterrupt = false;
        }
        catch (...)
        {
            m_vu0Context = nullptr;
            m_guestExecuting.store(false, std::memory_order_release);
            m_running.store(false, std::memory_order_release);
            publishSnapshot();
            throw;
        }

        processPendingEvents();
        if (m_rescheduleRequested && m_currentThreadId != 0)
        {
            GuestThread *preempted = currentThread();
            assert(preempted != nullptr);
            enqueueReady(*preempted, !m_timeSliceExpired);
            m_currentThreadId = 0;
            m_rescheduleRequested = false;
            m_timeSliceExpired = false;
        }
    }

    m_guestExecuting.store(false, std::memory_order_release);
    m_running.store(false, std::memory_order_release);
    copyMainContextToRuntime();
    publishSnapshot();
}

void EeScheduler::requestStop()
{
    m_stopRequested.store(true, std::memory_order_release);
    raiseCheckpoint();
    m_eventCv.notify_all();
}

void EeScheduler::setPaused(bool paused)
{
    {
        std::lock_guard lock(m_eventMutex);
        m_pauseRequested.store(paused, std::memory_order_release);
        if (paused)
        {
            raiseCheckpoint();
        }
        else
        {
            m_pauseAtTick.store(0u, std::memory_order_relaxed);
        }
    }
    m_eventCv.notify_all();
}

void EeScheduler::stepVBlank()
{
    m_pauseAtTick.store(m_runtime.memory().gs().vsyncTick.load(std::memory_order_acquire) + 1u,
                        std::memory_order_relaxed);
    {
        std::lock_guard lock(m_eventMutex);
        m_pauseRequested.store(false, std::memory_order_release);
    }
    m_eventCv.notify_all();
}

void EeScheduler::waitWhilePaused()
{
    // The flag is set under the lock and read again under it below: a
    // pause requested after this read is seen at the next checkpoint, as
    // one requested just after the lock would be.
    if (!m_pauseRequested.load(std::memory_order_acquire))
    {
        return;
    }
    std::unique_lock lock(m_eventMutex);
    if (!m_pauseRequested.load(std::memory_order_acquire))
    {
        return;
    }
    m_pausedNow.store(true, std::memory_order_release);
    const auto since = std::chrono::steady_clock::now();
    m_eventCv.wait(lock, [this]()
                   { return !m_pauseRequested.load(std::memory_order_acquire) ||
                            m_stopRequested.load(std::memory_order_acquire); });
    const auto pausedFor = std::chrono::steady_clock::now() - since;
    for (ScheduledEvent &item : m_deadlines)
    {
        item.hostDeadline += pausedFor;
    }
    updateNextDeadline();
    m_pausedNow.store(false, std::memory_order_release);
    lock.unlock();
    m_pacerCv.notify_one();
}

void EeScheduler::postEvent(EeEvent event)
{
    if (event.type == EeEventType::Stop)
    {
        requestStop();
        return;
    }

    {
        std::lock_guard lock(m_eventMutex);
        m_events.push_back(event);
        raiseCheckpoint();
    }
    m_eventCv.notify_one();
}

namespace
{
// CheckpointHold: how many live, the EE cycle the first began at, whether a
// checkpoint is waiting for them.
int g_checkpointHolds = 0;
uint64_t g_checkpointHoldStart = 0;
bool g_checkpointHeld = false;
std::atomic<uint64_t> g_checkpointsHeld{0};
} // namespace

CheckpointHold::CheckpointHold(EeScheduler &scheduler) noexcept : m_scheduler(scheduler)
{
    if (g_checkpointHolds++ == 0)
    {
        g_checkpointHoldStart = scheduler.eeCycle();
        g_checkpointHeld = false;
    }
}

CheckpointHold::~CheckpointHold()
{
    if (--g_checkpointHolds == 0 && g_checkpointHeld)
    {
        g_checkpointHeld = false;
        m_scheduler.raiseCheckpoint();
    }
}

uint64_t CheckpointHold::held() noexcept
{
    return g_checkpointsHeld.load(std::memory_order_relaxed);
}

bool EeScheduler::checkpointSlow() noexcept
{
    flushAccounting();
    if (g_checkpointHolds > 0 && m_eeCycle - g_checkpointHoldStart < CheckpointHold::kMostCycles &&
        !m_stopRequested.load(std::memory_order_acquire))
    {
        // Every time at most a stride on: what is due is found at the end.
        const uint64_t deadline = m_nextDeadlineCycle.load(std::memory_order_acquire);
        if (!g_checkpointHeld &&
            (m_checkpointPending.load(std::memory_order_acquire) || (deadline != 0u && m_eeCycle >= deadline) ||
             m_eeCycle >= m_sliceEndCycle))
        {
            g_checkpointHeld = true;
            g_checkpointsHeld.fetch_add(1, std::memory_order_relaxed);
        }
        m_fastUntil.store(m_eeCycle + kAccountStrideCycles, std::memory_order_seq_cst);
        return false;
    }
    if (m_checkpointPending.load(std::memory_order_acquire) || m_stopRequested.load(std::memory_order_acquire))
    {
        return true;
    }
    const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
    if (nextEventCycle != 0u && m_eeCycle >= nextEventCycle)
    {
        raiseCheckpoint();
        return true;
    }
    if (m_eeCycle >= m_sliceEndCycle && sliceEnded())
    {
        return true;
    }
    // Nothing due: the fast path runs up to where something may be.
    uint64_t ahead = std::min<uint64_t>(m_sliceEndCycle - m_eeCycle, kAccountStrideCycles);
    if (nextEventCycle != 0u)
    {
        ahead = std::min<uint64_t>(ahead, nextEventCycle - m_eeCycle);
    }
    ahead = std::min<uint64_t>(ahead, m_runtime.memory().cyclesUntilNextEeTimerInterrupt());
    m_fastUntil.store(m_eeCycle + std::max<uint64_t>(1u, ahead), std::memory_order_seq_cst);
    // Another thread that raised a checkpoint or set a deadline meanwhile
    // cleared m_fastUntil before the store above: clear it again.
    if (m_checkpointPending.load(std::memory_order_seq_cst) ||
        m_nextDeadlineCycle.load(std::memory_order_seq_cst) != nextEventCycle)
    {
        m_fastUntil.store(0u, std::memory_order_seq_cst);
    }
    return false;
}

bool EeScheduler::sliceEnded() noexcept
{
    const GuestThread *running = currentThread();
    if (running != nullptr && hasReadyAtOrAbovePriority(running->currentPriority))
    {
        m_rescheduleRequested = true;
        m_timeSliceExpired = true;
        return true;
    }

    renewTimeSlice();
    return false;
}

void EeScheduler::catchUpClock(uint64_t cycles)
{
    m_clockCyclesCaughtUp.fetch_add(cycles, std::memory_order_relaxed);
    while (cycles > 0u)
    {
        const uint32_t step = static_cast<uint32_t>(std::min<uint64_t>(cycles, std::numeric_limits<uint32_t>::max()));
        accountCycles(step);
        cycles -= step;
    }
}

void EeScheduler::creditStall(std::chrono::nanoseconds waited) noexcept
{
    if (waited.count() <= 0 || !onExecutorThread())
    {
        return;
    }
    m_pendingStallNs.fetch_add(waited.count(), std::memory_order_relaxed);
    raiseCheckpoint();
}

void EeScheduler::applyStallCredit(std::chrono::steady_clock::time_point now)
{
    const int64_t stallNs = m_pendingStallNs.exchange(0, std::memory_order_relaxed);
    const float speed = m_speed.load(std::memory_order_relaxed);
    if (stallNs <= 0 || speed <= 0.0f || !m_clockCatchUp.load(std::memory_order_relaxed))
    {
        return;
    }
    // Real time in EE cycles, from the next VBlank: the cycle it is due at,
    // less the host time still to go before it (or plus the time it is late).
    const ScheduledEvent *vblank = nullptr;
    for (const ScheduledEvent &item : m_deadlines)
    {
        if (item.event.type == EeEventType::VBlankStart &&
            (vblank == nullptr || item.hostDeadline < vblank->hostDeadline))
        {
            vblank = &item;
        }
    }
    if (vblank == nullptr)
    {
        return;
    }
    const double rate = static_cast<double>(speed) * static_cast<double>(kEeClockHz) * 1e-9;
    const double due = static_cast<double>(vblank->early ? vblank->dueCycle : vblank->deadlineCycle);
    const double ahead = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(vblank->hostDeadline - now).count());
    const double realTime = due - ahead * rate;
    if (realTime <= static_cast<double>(m_eeCycle))
    {
        return;
    }
    const double stall = static_cast<double>(stallNs) * rate;
    const uint64_t cycles = static_cast<uint64_t>(std::min(stall, realTime - static_cast<double>(m_eeCycle)));
    if (cycles > 0u)
    {
        m_stallCyclesCredited.fetch_add(cycles, std::memory_order_relaxed);
        catchUpClock(cycles);
    }
}

bool EeScheduler::isExecutingGuest() const noexcept
{
    return m_guestExecuting.load(std::memory_order_acquire);
}

void EeScheduler::setupCurrentThread(uint32_t stack, uint32_t stackSize, uint32_t gp)
{
    assertExecutor();
    GuestThread *target = currentThread();
    if (!target)
    {
        return;
    }

    target->stack = stack;
    target->stackSize = stackSize;
    target->gp = gp;
    publishSnapshot();
}

uint32_t EeScheduler::currentThreadStack()
{
    assertExecutor();
    const GuestThread *thread = currentThread();
    return thread ? thread->stack : 0u;
}

int EeScheduler::createThread(const EeThreadCreateParams &params)
{
    assertExecutor();
    // Priority 0 is valid on the EE kernel: the main thread starts with it and
    // games create threads at 0 (The Getaway's render thread).
    if (params.priority < 0 || params.priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }

    const int id = allocateThreadId();
    if (id == 0)
    {
        return KE_ERROR;
    }

    GuestThread thread{};
    thread.id = id;
    thread.entry = params.entry;
    thread.stack = params.stack;
    thread.stackSize = params.stackSize;
    thread.gp = params.gp;
    thread.attr = params.attr;
    thread.option = params.option;
    thread.initialPriority = params.priority;
    thread.currentPriority = params.priority;
    thread.status = EeThreadStatus::Dormant;
    m_threads.emplace(id, std::move(thread));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteThread(int id, uint32_t &ownedStack)
{
    assertExecutor();
    ownedStack = 0;
    if (id <= kMainThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    auto it = m_threads.find(id);
    if (it == m_threads.end())
    {
        return KE_UNKNOWN_THID;
    }
    if (it->second.status != EeThreadStatus::Dormant)
    {
        return KE_NOT_DORMANT;
    }
    if (it->second.ownsStack)
    {
        ownedStack = it->second.stack;
    }
    m_threads.erase(it);
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::startThread(int id, uint32_t arg, const R5900Context &caller, bool interruptSafe)
{
    assertExecutor();
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status != EeThreadStatus::Dormant)
    {
        return KE_NOT_DORMANT;
    }

    target->context = R5900Context{};
    target->context.pc = target->entry;
    target->arg = arg;
    target->suspendCount = 0;
    target->wakeupCount = 0;
    target->wait = {};
    SET_GPR_U32(&target->context, 4, arg);
    SET_GPR_U32(&target->context, 28, target->gp != 0u ? target->gp : getRegU32(&caller, 28));
    const uint32_t stackTop = target->stack != 0u
                                  ? (target->stack + target->stackSize) & ~0xFu
                                  : getRegU32(&caller, 29);
    SET_GPR_U32(&target->context, 29, stackTop);
    SET_GPR_U32(&target->context, 31, 0u);
    enqueueReady(*target);
    requestPreemptionIfHigher(*target, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

[[noreturn]] void EeScheduler::exitCurrent(bool deleteThreadRecord)
{
    assertExecutor();
    saveVu0();
    GuestThread *exiting = currentThread();
    assert(exiting != nullptr);
    const int id = exiting->id;
    const uint32_t ownedStack = deleteThreadRecord && exiting->ownsStack ? exiting->stack : 0u;
    makeDormant(*exiting);
    m_currentThreadId = 0;
    if (deleteThreadRecord && id != kMainThreadId)
    {
        m_threads.erase(id);
    }
    if (ownedStack != 0u)
    {
        m_runtime.guestFree(ownedStack);
    }
    publishSnapshot();
    g_eeTransfers.fetch_add(1, std::memory_order_relaxed);
    countTransfer(0, id);
    throw EeDispatcherTransfer{};
}

int EeScheduler::terminateThread(int id, uint32_t &ownedStack, bool interruptSafe)
{
    assertExecutor();
    ownedStack = 0;
    if (id == 0 || id == m_currentThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }
    if (target->ownsStack)
    {
        ownedStack = target->stack;
        target->ownsStack = false;
    }
    makeDormant(*target);
    (void)interruptSafe;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::suspendThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }

    ++target->suspendCount;
    switch (target->status)
    {
    case EeThreadStatus::Running:
        target->status = EeThreadStatus::Suspended;
        m_currentThreadId = 0;
        m_rescheduleRequested = true;
        break;
    case EeThreadStatus::Ready:
        removeReady(*target);
        target->status = EeThreadStatus::Suspended;
        break;
    case EeThreadStatus::Waiting:
        target->status = EeThreadStatus::WaitingSuspended;
        break;
    case EeThreadStatus::WaitingSuspended:
    case EeThreadStatus::Suspended:
        break;
    case EeThreadStatus::Dormant:
        break;
    }
    if (interruptSafe && m_insideInterrupt)
    {
        m_rescheduleRequested = true;
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::resumeThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->suspendCount == 0)
    {
        return KE_NOT_SUSPEND;
    }
    --target->suspendCount;
    if (target->suspendCount != 0)
    {
        return KE_OK;
    }
    if (target->status == EeThreadStatus::WaitingSuspended)
    {
        target->status = EeThreadStatus::Waiting;
    }
    else if (target->status == EeThreadStatus::Suspended)
    {
        enqueueReady(*target);
        requestPreemptionIfHigher(*target, interruptSafe);
    }
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::sleepCurrent()
{
    assertExecutor();
    GuestThread *self = currentThread();
    assert(self != nullptr);
    if (self->wakeupCount != 0u)
    {
        --self->wakeupCount;
        setReturnS32(&self->activeContext(), KE_OK);
        return;
    }
    blockCurrent(EeWaitState{EeWaitReason::Sleep, std::monostate{}});
}

int EeScheduler::wakeupThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0 || id == m_currentThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }
    if ((target->status == EeThreadStatus::Waiting || target->status == EeThreadStatus::WaitingSuspended) &&
        target->wait.reason == EeWaitReason::Sleep)
    {
        makeReady(*target, KE_OK, interruptSafe);
    }
    else
    {
        ++target->wakeupCount;
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::cancelWakeup(int id)
{
    assertExecutor();
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    const int old = static_cast<int>(target->wakeupCount);
    target->wakeupCount = 0;
    publishSnapshot();
    return old;
}

int EeScheduler::changePriority(int id, int priority, bool interruptSafe, int &oldPriority)
{
    assertExecutor();
    if (priority < 0 || priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    oldPriority = target->currentPriority;
    if (target->status == EeThreadStatus::Ready)
    {
        removeReady(*target);
        target->currentPriority = priority;
        enqueueReady(*target);
        requestPreemptionIfHigher(*target, interruptSafe);
    }
    else
    {
        target->currentPriority = priority;
        if (target->status == EeThreadStatus::Running)
        {
            for (int p = 0; p < target->currentPriority; ++p)
            {
                if (!m_readyQueues[p].empty())
                {
                    m_rescheduleRequested = true;
                    break;
                }
            }
        }
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::rotateReadyQueue(int priority, bool interruptSafe)
{
    assertExecutor();
    if (priority == 0)
    {
        const GuestThread *self = currentThread();
        priority = self ? self->currentPriority : 0;
    }
    if (priority < 0 || priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }

    GuestThread *self = currentThread();
    if (self && self->currentPriority == priority)
    {
        enqueueReady(*self);
        m_currentThreadId = 0;
        m_rescheduleRequested = true;
    }
    else
    {
        auto &queue = m_readyQueues[priority];
        if (queue.size() > 1u)
        {
            const int head = queue.front();
            queue.pop_front();
            queue.push_back(head);
        }
    }
    (void)interruptSafe;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::releaseWait(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status != EeThreadStatus::Waiting && target->status != EeThreadStatus::WaitingSuspended)
    {
        return KE_NOT_WAIT;
    }
    removeFromWaitObject(*target);
    makeReady(*target, KE_RELEASE_WAIT, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::transferIfRequested(bool interruptSafe)
{
    assertExecutor();
    if (interruptSafe || m_insideInterrupt || !m_rescheduleRequested)
    {
        return;
    }
    saveVu0();
    countTransfer(1, m_currentThreadId);
    if (m_currentThreadId != 0)
    {
        GuestThread *self = currentThread();
        assert(self != nullptr);
        enqueueReady(*self, true);
        m_currentThreadId = 0;
    }
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
    publishSnapshot();
    g_eeTransfers.fetch_add(1, std::memory_order_relaxed);
    throw EeDispatcherTransfer{};
}

int EeScheduler::createSemaphore(int initCount, int maxCount, uint32_t attr, uint32_t option)
{
    assertExecutor();
    if (maxCount <= 0 || initCount < 0 || initCount > maxCount)
    {
        return KE_ERROR;
    }
    const int id = allocatePositiveId(m_nextSemaphoreId, m_semaphores);
    if (id == 0)
    {
        return KE_ERROR;
    }
    EeSemaphore semaphore{};
    semaphore.id = id;
    semaphore.count = initCount;
    semaphore.maxCount = maxCount;
    semaphore.initCount = initCount;
    semaphore.attr = attr;
    semaphore.option = option;
    m_semaphores.emplace(id, std::move(semaphore));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteSemaphore(int id, bool interruptSafe)
{
    assertExecutor();
    auto it = m_semaphores.find(id);
    if (it == m_semaphores.end())
    {
        return KE_UNKNOWN_SEMID;
    }
    std::deque<int> waiters = std::move(it->second.waiters);
    m_semaphores.erase(it);
    for (const int threadId : waiters)
    {
        if (GuestThread *waiter = thread(threadId))
        {
            makeReady(*waiter, KE_WAIT_DELETE, interruptSafe);
        }
    }
    publishSnapshot();
    return id;
}

int EeScheduler::signalSemaphore(int id, bool interruptSafe)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        return KE_UNKNOWN_SEMID;
    }
    if (!object->waiters.empty())
    {
        const int waiterId = object->waiters.front();
        object->waiters.pop_front();
        GuestThread *waiter = thread(waiterId);
        assert(waiter != nullptr);
        makeReady(*waiter, id, interruptSafe);
        publishSnapshot();
        return id;
    }
    if (object->count == object->maxCount)
    {
        return KE_SEMA_OVF;
    }
    ++object->count;
    publishSnapshot();
    return id;
}

int EeScheduler::pollSemaphore(int id)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        return KE_UNKNOWN_SEMID;
    }
    if (object->count == 0)
    {
        return KE_SEMA_ZERO;
    }
    --object->count;
    publishSnapshot();
    return id;
}

void EeScheduler::waitSemaphore(int id)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        GuestThread *self = currentThread();
        assert(self != nullptr);
        setReturnS32(&self->activeContext(), KE_UNKNOWN_SEMID);
        return;
    }
    if (object->count != 0)
    {
        --object->count;
        GuestThread *self = currentThread();
        assert(self != nullptr);
        setReturnS32(&self->activeContext(), id);
        publishSnapshot();
        return;
    }
    GuestThread *self = currentThread();
    assert(self != nullptr);
    object->waiters.push_back(self->id);
    blockCurrent(EeWaitState{EeWaitReason::Semaphore, EeSemaphoreWait{id}});
}

int EeScheduler::createEventFlag(uint32_t initialBits, uint32_t attr, uint32_t option)
{
    assertExecutor();
    const int id = allocatePositiveId(m_nextEventFlagId, m_eventFlags);
    if (id == 0)
    {
        return KE_ERROR;
    }
    EeEventFlag flag{};
    flag.id = id;
    flag.attr = attr;
    flag.option = option;
    flag.initBits = initialBits;
    flag.bits = initialBits;
    m_eventFlags.emplace(id, std::move(flag));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteEventFlag(int id, bool interruptSafe)
{
    assertExecutor();
    auto it = m_eventFlags.find(id);
    if (it == m_eventFlags.end())
    {
        return KE_UNKNOWN_EVFID;
    }
    std::deque<int> waiters = std::move(it->second.waiters);
    m_eventFlags.erase(it);
    for (const int threadId : waiters)
    {
        if (GuestThread *waiter = thread(threadId))
        {
            makeReady(*waiter, KE_WAIT_DELETE, interruptSafe);
        }
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::setEventFlag(int id, uint32_t bits, bool interruptSafe)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    flag->bits |= bits;
    finishEventWaiters(*flag, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::clearEventFlag(int id, uint32_t mask)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    flag->bits &= mask;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::pollEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t &observedBits)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    if (!eventCondition(flag->bits, bits, mode))
    {
        return KE_EVF_COND;
    }
    observedBits = flag->bits;
    if ((mode & WEF_CLEAR_ALL) != 0u)
    {
        flag->bits = 0;
    }
    else if ((mode & WEF_CLEAR) != 0u)
    {
        flag->bits &= ~bits;
    }
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::waitEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t resultAddress)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    GuestThread *self = currentThread();
    assert(self != nullptr);
    if (!flag)
    {
        setReturnS32(&self->activeContext(), KE_UNKNOWN_EVFID);
        return;
    }
    if (eventCondition(flag->bits, bits, mode))
    {
        const uint32_t observed = flag->bits;
        writeGuestU32(resultAddress, observed);
        if ((mode & WEF_CLEAR_ALL) != 0u)
        {
            flag->bits = 0;
        }
        else if ((mode & WEF_CLEAR) != 0u)
        {
            flag->bits &= ~bits;
        }
        setReturnS32(&self->activeContext(), KE_OK);
        publishSnapshot();
        return;
    }
    flag->waiters.push_back(self->id);
    blockCurrent(EeWaitState{EeWaitReason::EventFlag,
                             EeEventFlagWait{id, bits, mode, resultAddress}});
}

int EeScheduler::setAlarm(uint16_t ticks,
                          uint32_t handler,
                          uint32_t argument,
                          uint32_t gp,
                          uint32_t sp)
{
    assertExecutor();
    if (handler == 0u || !m_runtime.hasFunction(handler))
    {
        return KE_ERROR;
    }
    const int id = allocatePositiveId(m_nextAlarmId, m_alarms);
    if (id == 0)
    {
        return KE_ERROR;
    }
    m_alarms.emplace(id, EeAlarm{id, ticks, handler, argument, gp, sp});
    const uint64_t tickCount = ticks == 0u ? 1u : static_cast<uint64_t>(ticks);
    scheduleEvent(m_eeCycle + tickCount * kAlarmTickCycles,
                  std::chrono::steady_clock::now() + std::chrono::microseconds(tickCount * kAlarmTickMicroseconds),
                  EeEvent{EeEventType::Alarm, static_cast<uint32_t>(id), 0});
    return id;
}

int EeScheduler::cancelAlarm(int id)
{
    assertExecutor();
    if (m_alarms.erase(id) == 0u)
    {
        return KE_ERROR;
    }
    {
        std::lock_guard lock(m_eventMutex);
        std::erase_if(m_deadlines, [id](const ScheduledEvent &scheduled)
                      { return scheduled.event.type == EeEventType::Alarm &&
                               scheduled.event.id == static_cast<uint32_t>(id); });
        updateNextDeadline();
    }
    return KE_OK;
}

void EeScheduler::queueInvocation(GuestInvocation invocation)
{
    assertExecutor();
    invocation.sequence = ++m_invocationSequence;
    m_pendingInvocations.push_back(std::move(invocation));
    raiseCheckpoint();
}

[[noreturn]] void EeScheduler::invokeCurrent(GuestInvocation invocation)
{
    assertExecutor();
    saveVu0(); // before the push moves the context it runs in
    GuestThread *owner = currentThread();
    assert(owner != nullptr);
    if (getRegU32(&invocation.context, 29) == 0u)
    {
        SET_GPR_U32(&invocation.context, 29, invocationStackTop());
    }
    invocation.sequence = ++m_invocationSequence;
    owner->invocations.push_back(std::move(invocation));
    publishSnapshot();
    g_eeTransfers.fetch_add(1, std::memory_order_relaxed);
    countTransfer(2, owner->id);
    throw EeDispatcherTransfer{};
}

[[noreturn]] void EeScheduler::invokeCurrentSequence(std::vector<GuestInvocation> invocations)
{
    assertExecutor();
    saveVu0();
    GuestThread *owner = currentThread();
    assert(owner != nullptr);
    assert(!invocations.empty());
    for (auto it = invocations.rbegin(); it != invocations.rend(); ++it)
    {
        if (getRegU32(&it->context, 29) == 0u)
        {
            SET_GPR_U32(&it->context, 29, invocationStackTop());
        }
        it->sequence = ++m_invocationSequence;
        owner->invocations.push_back(std::move(*it));
    }
    publishSnapshot();
    g_eeTransfers.fetch_add(1, std::memory_order_relaxed);
    countTransfer(3, owner->id);
    throw EeDispatcherTransfer{};
}

bool EeScheduler::hasInvocation(GuestInvocationKind kind, uint64_t tag) const
{
    const GuestThread *owner = currentThread();
    if (!owner)
    {
        return false;
    }
    return std::any_of(owner->invocations.begin(), owner->invocations.end(),
                       [kind, tag](const GuestInvocation &invocation)
                       {
                           return invocation.kind == kind && invocation.tag == tag;
                       });
}

uint32_t EeScheduler::invocationStackTop()
{
    assertExecutor();
    const GuestThread *owner = currentThread();
    if (!owner)
    {
        throw std::logic_error("EE invocation stack requested without a current guest context");
    }
    const size_t depth = owner ? owner->invocations.size() : 0u;
    const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(owner->id)) << 32u) |
                         static_cast<uint32_t>(depth);
    const auto existing = m_invocationStackTops.find(key);
    if (existing != m_invocationStackTops.end())
    {
        return existing->second;
    }
    constexpr uint32_t kInvocationStackSize = 0x4000u;
    const uint32_t top = m_runtime.reserveAsyncCallbackStack(kInvocationStackSize, 16u);
    if (top == 0u)
    {
        throw std::runtime_error("EE invocation stack space exhausted");
    }
    m_invocationStackTops.emplace(key, top);
    return top;
}

int EeScheduler::addIrqHandler(bool dmac,
                               uint32_t cause,
                               uint32_t handler,
                               bool append,
                               uint32_t argument,
                               uint32_t gp,
                               uint32_t sp)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    int &nextId = dmac ? m_nextDmacHandlerId : m_nextIntcHandlerId;
    const int id = allocatePositiveId(nextId, handlers);
    if (id == 0)
    {
        return KE_ERROR;
    }
    int &head = dmac ? m_dmacHeadOrder : m_intcHeadOrder;
    int &tail = dmac ? m_dmacTailOrder : m_intcTailOrder;
    handlers.emplace(id,
                     EeIrqHandler{id,
                                  cause,
                                  handler,
                                  argument,
                                  gp,
                                  sp,
                                  true,
                                  append ? ++tail : --head});
    return id;
}

int EeScheduler::removeIrqHandler(bool dmac, uint32_t cause, int id)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    auto it = handlers.find(id);
    if (it != handlers.end() && it->second.cause == cause)
    {
        handlers.erase(it);
    }
    return KE_OK;
}

int EeScheduler::setIrqHandlerEnabled(bool dmac, int id, bool enabled)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    auto it = handlers.find(id);
    if (it != handlers.end())
    {
        it->second.enabled = enabled;
    }
    return KE_OK;
}

int EeScheduler::setIrqCauseEnabled(bool dmac, uint32_t cause, bool enabled)
{
    assertExecutor();
    if (cause < 32u)
    {
        uint32_t &mask = dmac ? m_enabledDmacMask : m_enabledIntcMask;
        if (enabled)
        {
            mask |= 1u << cause;
        }
        else
        {
            mask &= ~(1u << cause);
        }
    }
    return KE_OK;
}

void EeScheduler::dispatchIrq(bool dmac, uint32_t cause)
{
    assertExecutor();
    const uint32_t mask = dmac ? m_enabledDmacMask : m_enabledIntcMask;
    if (cause < 32u && (mask & (1u << cause)) == 0u)
    {
        return;
    }
    const auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    std::vector<EeIrqHandler> matching;
    for (const auto &[id, handler] : handlers)
    {
        (void)id;
        if (handler.enabled && handler.cause == cause && handler.handler != 0u &&
            m_runtime.hasFunction(handler.handler))
        {
            matching.push_back(handler);
        }
    }
    std::sort(matching.begin(), matching.end(), [](const EeIrqHandler &left, const EeIrqHandler &right)
              { return left.order < right.order; });
    for (const EeIrqHandler &handler : matching)
    {
        GuestInvocation invocation{};
        invocation.kind = GuestInvocationKind::Interrupt;
        invocation.context.pc = handler.handler;
        SET_GPR_U32(&invocation.context, 4, cause);
        SET_GPR_U32(&invocation.context, 5, handler.argument);
        SET_GPR_U32(&invocation.context, 28, handler.gp);
        SET_GPR_U32(&invocation.context, 29, 0u);
        SET_GPR_U32(&invocation.context, 31, 0u);
        queueInvocation(std::move(invocation));
    }
}

void EeScheduler::setVSyncFlag(uint32_t flagAddress, uint32_t tickAddress)
{
    assertExecutor();
    m_vsyncFlagAddress = flagAddress;
    m_vsyncTickAddress = tickAddress;
    writeGuestU32(flagAddress, 0u);
    if (tickAddress != 0u)
    {
        const uint32_t physical = tickAddress & 0x1FFFFFFFu;
        if (m_rdram && physical <= PS2_RAM_SIZE - sizeof(uint64_t))
        {
            const uint64_t zero = 0u;
            std::memcpy(m_rdram + physical, &zero, sizeof(zero));
        }
    }
}

uint64_t EeScheduler::currentVSyncTick() const noexcept
{
    return m_vsyncTick;
}

uint32_t EeScheduler::setGsVSyncCallback(uint32_t callback, uint32_t gp, uint32_t sp)
{
    assertExecutor();
    (void)sp;
    const uint32_t previous = m_gsVSyncCallback;
    m_gsVSyncCallback = callback;
    m_gsVSyncCallbackGp = gp;
    m_gsVSyncCallbackSp = 0u;
    return previous;
}

[[noreturn]] void EeScheduler::waitVSync(uint64_t afterTick, int fixedResult, std::function<void(R5900Context &)> completion)
{
    blockCurrent(EeWaitState{
        EeWaitReason::VSync,
        EeVSyncWait{afterTick, fixedResult},
        std::move(completion)});
}

void EeScheduler::completeVSync(uint64_t tick)
{
    assertExecutor();
    std::vector<int> completed;
    for (const auto &[id, candidate] : m_threads)
    {
        if ((candidate.status == EeThreadStatus::Waiting || candidate.status == EeThreadStatus::WaitingSuspended) &&
            candidate.wait.reason == EeWaitReason::VSync &&
            std::get<EeVSyncWait>(candidate.wait.payload).afterTick < tick)
        {
            completed.push_back(id);
        }
    }
    std::sort(completed.begin(), completed.end());
    for (const int id : completed)
    {
        GuestThread *waiter = thread(id);
        assert(waiter != nullptr);
        const EeVSyncWait wait = std::get<EeVSyncWait>(waiter->wait.payload);
        const int result = wait.fixedResult >= 0
                               ? wait.fixedResult
                               : static_cast<int>((tick - 1u) & 1u);
        makeReady(*waiter, result, false);
    }
    publishSnapshot();
}

void EeScheduler::completeExternalWait(uint32_t type, uint64_t token, int result)
{
    assertExecutor();
    std::vector<int> completed;
    for (const auto &[id, candidate] : m_threads)
    {
        if ((candidate.status != EeThreadStatus::Waiting && candidate.status != EeThreadStatus::WaitingSuspended) ||
            (candidate.wait.reason != EeWaitReason::External &&
             candidate.wait.reason != EeWaitReason::Mpeg))
        {
            continue;
        }
        const auto &external = std::get<EeExternalWait>(candidate.wait.payload);
        if (external.type == type && external.token == token)
        {
            completed.push_back(id);
        }
    }
    std::sort(completed.begin(), completed.end());
    for (const int id : completed)
    {
        GuestThread *waiter = thread(id);
        assert(waiter != nullptr);
        makeReady(*waiter, result, false);
    }
    publishSnapshot();
}

[[noreturn]] void EeScheduler::waitExternal(EeWaitReason reason,
                                            uint32_t type,
                                            uint64_t token,
                                            std::function<void(R5900Context &)> completion)
{
    EeWaitState wait{reason, EeExternalWait{type, token}, std::move(completion)};
    blockCurrent(std::move(wait));
}

GuestThread *EeScheduler::thread(int id)
{
    auto it = m_threads.find(id);
    return it == m_threads.end() ? nullptr : &it->second;
}

const GuestThread *EeScheduler::thread(int id) const
{
    auto it = m_threads.find(id);
    return it == m_threads.end() ? nullptr : &it->second;
}

EeSemaphore *EeScheduler::semaphore(int id)
{
    auto it = m_semaphores.find(id);
    return it == m_semaphores.end() ? nullptr : &it->second;
}

const EeSemaphore *EeScheduler::semaphore(int id) const
{
    auto it = m_semaphores.find(id);
    return it == m_semaphores.end() ? nullptr : &it->second;
}

EeEventFlag *EeScheduler::eventFlag(int id)
{
    auto it = m_eventFlags.find(id);
    return it == m_eventFlags.end() ? nullptr : &it->second;
}

const EeEventFlag *EeScheduler::eventFlag(int id) const
{
    auto it = m_eventFlags.find(id);
    return it == m_eventFlags.end() ? nullptr : &it->second;
}

GuestThread *EeScheduler::currentThread()
{
    return thread(m_currentThreadId);
}

const GuestThread *EeScheduler::currentThread() const
{
    return thread(m_currentThreadId);
}

int EeScheduler::currentThreadId() const noexcept
{
    return m_currentThreadId;
}

R5900Context *EeScheduler::currentContext()
{
    GuestThread *self = currentThread();
    return self ? &self->activeContext() : nullptr;
}

namespace
{
// VU0's state in R5900Context: vu0_vf through vu0_cf, and the COP2 control registers.
void copyVu0Registers(const R5900Context &from, R5900Context &to)
{
    const auto *begin = reinterpret_cast<const uint8_t *>(&from.vu0_vf);
    const auto *end = reinterpret_cast<const uint8_t *>(&from.vu0_cf) + sizeof(from.vu0_cf);
    std::memcpy(reinterpret_cast<uint8_t *>(&to.vu0_vf), begin, static_cast<size_t>(end - begin));
    std::memcpy(to.cop2_ccr, from.cop2_ccr, sizeof(to.cop2_ccr));
}
} // namespace

R5900Context &EeScheduler::vu0Context()
{
    return m_vu0Context ? *m_vu0Context : m_vu0Home;
}

void EeScheduler::loadVu0(R5900Context &context)
{
    copyVu0Registers(m_vu0Home, context);
    m_vu0Context = &context;
}

// Keeps what the running guest code left in VU0. Call it before anything
// that can move or free the context it runs in.
void EeScheduler::saveVu0()
{
    if (m_vu0Context)
    {
        copyVu0Registers(*m_vu0Context, m_vu0Home);
        m_vu0Context = nullptr;
    }
}

uint8_t *EeScheduler::rdram() const noexcept
{
    return m_rdram;
}

void EeScheduler::bindMainContextForSyscall(R5900Context &ctx, uint8_t *rdram)
{
    if (m_executorThread == std::thread::id{})
    {
        reset(rdram, ctx);
        GuestThread *main = selectReady();
        assert(main != nullptr);
        makeRunning(*main);
        return;
    }
    assertExecutor();
    m_rdram = rdram;
    if (m_currentThreadId == 0)
    {
        GuestThread *main = thread(kMainThreadId);
        assert(main != nullptr);
        assert(main->status == EeThreadStatus::Ready);
        removeReady(*main);
        makeRunning(*main);
    }
}

EeKernelSnapshot EeScheduler::snapshot() const
{
    std::lock_guard lock(m_snapshotMutex);
    return m_snapshot;
}

void EeScheduler::publishSnapshot()
{
    EeKernelSnapshot &next = m_snapshotBuild;
    next.threads.clear();
    next.semaphores.clear();
    next.eventFlags.clear();
    next.sequence = ++m_snapshotSequence;
    next.eeCycle = m_eeCycle;
    next.sliceEndCycle = m_sliceEndCycle;
    next.nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
    next.runningThreadId = m_currentThreadId;
    next.threads.reserve(m_threads.size());
    for (const auto &[id, item] : m_threads)
    {
        if (id < 0)
        {
            continue;
        }
        EeThreadSnapshot snapshot{};
        snapshot.id = id;
        const R5900Context &context = item.activeContext();
        snapshot.pc = context.pc;
        snapshot.ra = getRegU32(&context, 31);
        snapshot.sp = getRegU32(&context, 29);
        snapshot.contextGp = getRegU32(&context, 28);
        snapshot.entry = item.entry;
        snapshot.stack = item.stack;
        snapshot.stackSize = item.stackSize;
        snapshot.gp = item.gp;
        snapshot.initialPriority = item.initialPriority;
        snapshot.currentPriority = item.currentPriority;
        snapshot.status = item.status;
        snapshot.waitReason = item.wait.reason;
        snapshot.waitId = waitObjectId(item.wait);
        snapshot.suspendCount = item.suspendCount;
        snapshot.wakeupCount = item.wakeupCount;
        snapshot.invocationDepth = static_cast<uint32_t>(item.invocations.size());
        next.threads.push_back(snapshot);
    }
    std::sort(next.threads.begin(), next.threads.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    next.semaphores.reserve(m_semaphores.size());
    for (const auto &[id, item] : m_semaphores)
    {
        next.semaphores.push_back(EeSemaphoreSnapshot{id,
                                                      item.count,
                                                      item.maxCount,
                                                      static_cast<uint32_t>(item.waiters.size())});
    }
    std::sort(next.semaphores.begin(), next.semaphores.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    next.eventFlags.reserve(m_eventFlags.size());
    for (const auto &[id, item] : m_eventFlags)
    {
        next.eventFlags.push_back(EeEventFlagSnapshot{id,
                                                      item.bits,
                                                      item.initBits,
                                                      item.attr,
                                                      static_cast<uint32_t>(item.waiters.size())});
    }
    std::sort(next.eventFlags.begin(), next.eventFlags.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    {
        std::lock_guard lock(m_snapshotMutex);
        std::swap(m_snapshot, m_snapshotBuild);
    }
}

void EeScheduler::assertExecutor() const
{
    assert(m_executorThread == std::this_thread::get_id());
}

int EeScheduler::allocateThreadId()
{
    for (int attempts = 0; attempts <= kLastThreadId - kFirstThreadId; ++attempts)
    {
        const int candidate = m_nextThreadId;
        m_nextThreadId = candidate == kLastThreadId ? kFirstThreadId : candidate + 1;
        if (!m_threads.contains(candidate))
        {
            return candidate;
        }
    }
    return 0;
}

GuestThread &EeScheduler::acquireInvocationThread()
{
    for (auto &[id, candidate] : m_threads)
    {
        if (id < 0 && candidate.status == EeThreadStatus::Dormant && candidate.invocations.empty())
        {
            return candidate;
        }
    }

    GuestThread dispatcher{};
    dispatcher.id = m_nextInvocationThreadId--;
    dispatcher.initialPriority = 0;
    dispatcher.currentPriority = 0;
    dispatcher.status = EeThreadStatus::Dormant;
    return m_threads.emplace(dispatcher.id, std::move(dispatcher)).first->second;
}

void EeScheduler::enqueueReady(GuestThread &item, bool front)
{
    assert(item.currentPriority >= 0 && item.currentPriority < kPriorityCount);
    item.status = EeThreadStatus::Ready;
    auto &queue = m_readyQueues[item.currentPriority];
    if (front)
    {
        queue.push_front(item.id);
    }
    else
    {
        queue.push_back(item.id);
    }
}

void EeScheduler::removeReady(GuestThread &item)
{
    if (item.status != EeThreadStatus::Ready)
    {
        return;
    }
    auto &queue = m_readyQueues[item.currentPriority];
    auto it = std::find(queue.begin(), queue.end(), item.id);
    assert(it != queue.end());
    queue.erase(it);
}

GuestThread *EeScheduler::selectReady()
{
    for (auto &queue : m_readyQueues)
    {
        if (queue.empty())
        {
            continue;
        }
        const int id = queue.front();
        queue.pop_front();
        GuestThread *selected = thread(id);
        assert(selected != nullptr);
        assert(selected->status == EeThreadStatus::Ready);
        return selected;
    }
    return nullptr;
}

void EeScheduler::makeRunning(GuestThread &item)
{
    assert(m_currentThreadId == 0);
    assert(item.status == EeThreadStatus::Ready);
    item.status = EeThreadStatus::Running;
    m_currentThreadId = item.id;
    renewTimeSlice();
}

void EeScheduler::makeDormant(GuestThread &item)
{
    removeReady(item);
    removeFromWaitObject(item);
    item.status = EeThreadStatus::Dormant;
    item.wait = {};
    item.resumeCompletion = {};
    item.suspendCount = 0;
    item.wakeupCount = 0;
    item.invocations.clear();
}

void EeScheduler::removeFromWaitObject(GuestThread &item)
{
    const int id = item.id;
    if (item.wait.reason == EeWaitReason::Semaphore)
    {
        const int objectId = std::get<EeSemaphoreWait>(item.wait.payload).id;
        if (EeSemaphore *object = semaphore(objectId))
        {
            auto it = std::find(object->waiters.begin(), object->waiters.end(), id);
            if (it != object->waiters.end())
            {
                object->waiters.erase(it);
            }
        }
    }
    else if (item.wait.reason == EeWaitReason::EventFlag)
    {
        const int objectId = std::get<EeEventFlagWait>(item.wait.payload).id;
        if (EeEventFlag *object = eventFlag(objectId))
        {
            auto it = std::find(object->waiters.begin(), object->waiters.end(), id);
            if (it != object->waiters.end())
            {
                object->waiters.erase(it);
            }
        }
    }
    item.wait = {};
}

void EeScheduler::blockCurrent(EeWaitState wait)
{
    saveVu0();
    GuestThread *self = currentThread();
    assert(self != nullptr);
    self->wait = std::move(wait);
    self->status = self->suspendCount == 0 ? EeThreadStatus::Waiting : EeThreadStatus::WaitingSuspended;
    countTransfer(4 + std::min<int>(static_cast<int>(self->wait.reason), 7), self->id);
    m_currentThreadId = 0;
    publishSnapshot();
    g_eeTransfers.fetch_add(1, std::memory_order_relaxed);
    throw EeDispatcherTransfer{};
}

void EeScheduler::makeReady(GuestThread &item, int result, bool interruptSafe)
{
    auto completion = std::move(item.wait.completion);
    item.wait = {};
    setReturnS32(&item.activeContext(), result);
    item.resumeCompletion = std::move(completion);
    if (item.suspendCount != 0)
    {
        item.status = EeThreadStatus::Suspended;
        return;
    }
    enqueueReady(item);
    requestPreemptionIfHigher(item, interruptSafe);
}

void EeScheduler::requestPreemptionIfHigher(const GuestThread &readyThread, bool interruptSafe)
{
    const GuestThread *running = currentThread();
    if (!running || readyThread.currentPriority >= running->currentPriority)
    {
        return;
    }
    m_rescheduleRequested = true;
    if (interruptSafe || m_insideInterrupt)
    {
        raiseCheckpoint();
    }
}

void EeScheduler::applyPendingPreemption()
{
    if (!m_rescheduleRequested)
    {
        return;
    }
    if (m_currentThreadId == 0)
    {
        m_rescheduleRequested = false;
        m_timeSliceExpired = false;
        return;
    }
    GuestThread *self = currentThread();
    assert(self != nullptr);
    enqueueReady(*self, !m_timeSliceExpired);
    m_currentThreadId = 0;
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
}

void EeScheduler::processPendingEvents()
{
    assertExecutor();
    g_schedulerPasses.store(g_schedulerPasses.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
    // The guest returns here hundreds of thousands of times a second. With
    // nothing flagged (no event posted, no host deadline passed, no deadline
    // cycle reached, no stall to credit, no pause) the deadlines have nothing
    // to do but look for a VBlank whose host time has passed, so that look
    // (two locks and a clock read) waits until kFullPassStrideCycles have
    // gone by; the pacer thread flags such a VBlank by itself meanwhile. The
    // interrupt sources below are still polled at every pass.
    const uint64_t passNextCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
    const bool fullPass = m_checkpointPending.load(std::memory_order_acquire) ||
                          (passNextCycle != 0u && m_eeCycle >= passNextCycle) ||
                          m_hostDeadlineDue.load(std::memory_order_acquire) ||
                          m_pendingStallNs.load(std::memory_order_relaxed) != 0 ||
                          m_pauseRequested.load(std::memory_order_acquire) ||
                          m_eeCycle < m_lastFullPassCycle || m_eeCycle - m_lastFullPassCycle >= kFullPassStrideCycles;
    bool acted = false;
    if (fullPass)
    {
        m_lastFullPassCycle = m_eeCycle;
        processDueDeadlines();
    }
    const uint32_t timerInterrupts = m_pendingEeTimerInterrupts;
    m_pendingEeTimerInterrupts = 0u;
    for (uint32_t timer = 0u; timer < 4u; ++timer)
    {
        if ((timerInterrupts & (1u << timer)) != 0u)
        {
            dispatchIrq(false, 9u + timer);
            acted = true;
        }
    }
    {
        // A GS SIGNAL or FINISH event raises INTC cause 0 when GS_IMR leaves it
        // unmasked (SIGMSK, FINISHMSK). The handler clears the CSR bit, which
        // re-arms the event.
        GSRegisters &gs = m_runtime.memory().gs();
        // A SIGNAL the GS held while the last one was pending is a new event,
        // even when no check saw the bit clear in between.
        if (m_runtime.gs().releaseDeferredSignal())
        {
            m_gsIrqRaised &= ~0x1u;
            acted = true;
        }
        // While INTC cause 0 is disabled the event stays pending (INTC_STAT
        // latches it) and is raised once the cause is enabled again.
        if ((m_enabledIntcMask & 0x1u) != 0u)
        {
            const uint32_t events = static_cast<uint32_t>(gs.csr.load(std::memory_order_acquire)) & 0x3u;
            const uint32_t unmasked = events & ~static_cast<uint32_t>((gs.imr >> 8) & 0x3u);
            const uint32_t rising = unmasked & ~m_gsIrqRaised;
            m_gsIrqRaised = unmasked;
            if (rising != 0u)
            {
                dispatchIrq(false, 0u);
                acted = true;
            }
        }
    }
    // Interrupts devices raised from inside memory accesses (IPU, its DMA channels).
    for (uint32_t pending = m_runtime.memory().takePendingIntc(); pending != 0u; pending &= pending - 1u)
    {
        dispatchIrq(false, static_cast<uint32_t>(std::countr_zero(pending)));
        acted = true;
    }
    for (uint32_t pending = m_runtime.memory().takePendingDmac(); pending != 0u; pending &= pending - 1u)
    {
        dispatchIrq(true, static_cast<uint32_t>(std::countr_zero(pending)));
        acted = true;
    }
    if (!fullPass && !acted)
    {
        // Nothing posted (m_checkpointPending is clear, so m_events is empty)
        // and nothing changed that the fast checkpoint window depends on.
        applyPendingPreemption();
        return;
    }
    // Only this thread uses m_eventsInFlight, and nothing processEvent calls
    // comes back here, so its storage can be kept between calls.
    m_eventsInFlight.clear();
    {
        std::lock_guard lock(m_eventMutex);
        m_eventsInFlight.swap(m_events);
    }
    for (const EeEvent &event : m_eventsInFlight)
    {
        processEvent(event);
    }
    m_eventsInFlight.clear();

    {
        std::lock_guard lock(m_eventMutex);
        const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
        const bool cycleEventDue = nextEventCycle != 0u && m_eeCycle >= nextEventCycle;
        const bool pendingWork = !m_events.empty() || cycleEventDue ||
                                 m_hostDeadlineDue.load(std::memory_order_acquire) ||
                                 m_stopRequested.load(std::memory_order_acquire) ||
                                 m_pauseRequested.load(std::memory_order_acquire);
        m_checkpointPending.store(pendingWork, std::memory_order_release);
        m_fastUntil.store(0u, std::memory_order_seq_cst);
    }
    applyPendingPreemption();
}

void EeScheduler::processDueDeadlines()
{
    waitWhilePaused();
    m_hostDeadlineDue.store(false, std::memory_order_release);
    // Unlimited speed has no host time to catch up to.
    const float speed = m_speed.load(std::memory_order_relaxed);
    const bool catchUp = m_vblankCatchUp.load(std::memory_order_relaxed) && speed > 0.0f;
    // Only the executor thread gets here, and nothing processEvent calls
    // comes back here, so the member's storage can be reused.
    std::vector<ScheduledEvent> &due = m_dueDeadlines;
    for (;;)
    {
        due.clear();
        std::chrono::steady_clock::time_point pacingDeadline{};
        {
            std::unique_lock lock(m_eventMutex);
            const auto now = std::chrono::steady_clock::now();
            g_deadlineClockReads.store(g_deadlineClockReads.load(std::memory_order_relaxed) + 1u,
                                       std::memory_order_relaxed);
            // VBlank hold (setVBlankHold), decided anew in every pass: a
            // VBlank whose host time has come waits while the host's frame
            // is in work, and is looked at again a stride of cycles on.
            m_holdRecheckCycle = 0u;
            const std::chrono::nanoseconds holdMost(
                catchUp && !m_eeIdle && m_vblankHoldBusy ? m_vblankHoldNs.load(std::memory_order_relaxed) : 0);
            for (ScheduledEvent &item : m_deadlines)
            {
                item.holding = false;
                if (holdMost.count() <= 0 || item.event.type != EeEventType::VBlankStart ||
                    item.hostDeadline > now || now - item.hostDeadline >= holdMost || !m_vblankHoldBusy(now))
                {
                    continue;
                }
                item.holding = true;
                item.held = true;
                m_holdRecheckCycle = m_eeCycle + kFullPassStrideCycles;
            }
            if (catchUp)
            {
                // The time the EE stood still in a memory access passed in
                // the guest's time too.
                applyStallCredit(now);
                // A VBlank whose host time has passed comes early instead of
                // waiting for its EE cycles, once the EE has run a little
                // since the last one. The EE clock itself never jumps, so
                // guest code mid-work (timeouts, COP0 Count, the IOP) sees
                // continuous time.
                const uint64_t earliest =
                    m_lastVBlankStartCycle + guestCycles(static_cast<uint32_t>(minVBlankCatchUpCycles()));
                const uint64_t earliestLate =
                    m_lastVBlankStartCycle + guestCycles(static_cast<uint32_t>(minLateVBlankCatchUpCycles()));
                const auto kFrame = eeCyclesToHostDuration(vblankPeriodCycles());
                bool lowered = false;
                for (ScheduledEvent &item : m_deadlines)
                {
                    if (item.event.type != EeEventType::VBlankStart || item.hostDeadline > now || item.holding)
                    {
                        continue;
                    }
                    const bool frameLate = now - item.hostDeadline >= kFrame;
                    const uint64_t cycle = std::max(frameLate ? earliestLate : earliest, m_eeCycle);
                    if (cycle < item.deadlineCycle)
                    {
                        m_cyclesSkipped.fetch_add(item.deadlineCycle - cycle, std::memory_order_relaxed);
                        if (!item.early)
                        {
                            item.dueCycle = item.deadlineCycle;
                        }
                        item.deadlineCycle = cycle;
                        item.early = true;
                        lowered = true;
                    }
                }
                if (lowered)
                {
                    updateNextDeadline();
                }
            }
            for (const ScheduledEvent &item : m_deadlines)
            {
                if (!item.holding && item.deadlineCycle <= m_eeCycle &&
                    (pacingDeadline == std::chrono::steady_clock::time_point{} ||
                     item.hostDeadline < pacingDeadline))
                {
                    pacingDeadline = item.hostDeadline;
                }
            }

            if (pacingDeadline == std::chrono::steady_clock::time_point{})
            {
                updateNextDeadline();
                return;
            }

            if (now < pacingDeadline)
            {
                m_eventCv.wait_until(lock, pacingDeadline, [this]()
                                     { return !m_events.empty() ||
                                              m_stopRequested.load(std::memory_order_acquire) ||
                                              m_pauseRequested.load(std::memory_order_acquire); });
                m_pacingWaitNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                                   std::chrono::steady_clock::now() - now)
                                                                   .count()),
                                         std::memory_order_relaxed);
                if (!m_events.empty() || m_stopRequested.load(std::memory_order_acquire) ||
                    m_pauseRequested.load(std::memory_order_acquire))
                {
                    updateNextDeadline();
                    return;
                }
            }

            const auto pacedNow = std::chrono::steady_clock::now();
            auto firstFuture = std::partition(m_deadlines.begin(), m_deadlines.end(),
                                              [this, pacedNow](const ScheduledEvent &item)
                                              { return !item.holding && item.deadlineCycle <= m_eeCycle &&
                                                       item.hostDeadline <= pacedNow; });
            due.insert(due.end(),
                       std::make_move_iterator(m_deadlines.begin()),
                       std::make_move_iterator(firstFuture));
            m_deadlines.erase(m_deadlines.begin(), firstFuture);
            updateNextDeadline();
        }

        std::sort(due.begin(), due.end(), [](const ScheduledEvent &left, const ScheduledEvent &right)
                  {
                      if (left.deadlineCycle != right.deadlineCycle)
                      {
                          return left.deadlineCycle < right.deadlineCycle;
                      }
                      if (left.event.type != right.event.type)
                      {
                          return left.event.type < right.event.type;
                      }
                      if (left.event.id != right.event.id)
                      {
                          return left.event.id < right.event.id;
                      }
                      return left.sequence < right.sequence; });

        if (due.empty())
        {
            return;
        }

        for (ScheduledEvent &scheduled : due)
        {
            if (scheduled.event.type == EeEventType::VBlankStart)
            {
                auto hostDeadline = scheduled.hostDeadline;
                // The VBlanks keep their EE cycle spacing: the next ones
                // follow this one's own cycle, not the one it came early at.
                uint64_t vblankCycle = scheduled.deadlineCycle;
                if (catchUp && scheduled.early && m_clockCatchUp.load(std::memory_order_relaxed))
                {
                    // The EE clock moves on to the cycle this VBlank was due
                    // at, so what it times keeps real time like the VBlanks.
                    if (scheduled.dueCycle > m_eeCycle)
                    {
                        catchUpClock(scheduled.dueCycle - m_eeCycle);
                    }
                    vblankCycle = std::max(vblankCycle, scheduled.dueCycle);
                    // Whatever that made due by its cycle need not wait for
                    // its host time: it is due in the guest's time now.
                    std::lock_guard lock(m_eventMutex);
                    const auto now = std::chrono::steady_clock::now();
                    for (ScheduledEvent &item : m_deadlines)
                    {
                        if (item.deadlineCycle <= m_eeCycle && item.hostDeadline > now)
                        {
                            item.hostDeadline = now;
                        }
                    }
                }
                m_lastVBlankStartCycle = m_eeCycle;
                if (scheduled.held)
                {
                    const int64_t late = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                             std::chrono::steady_clock::now() - scheduled.hostDeadline)
                                             .count();
                    const uint64_t lateNs = static_cast<uint64_t>(std::max<int64_t>(0, late));
                    m_vblanksHeld.fetch_add(1u, std::memory_order_relaxed);
                    m_vblanksHeldEver.fetch_add(1u, std::memory_order_relaxed);
                    m_vblankHoldTotalNs.fetch_add(lateNs, std::memory_order_relaxed);
                    m_vblankHoldEverNs.fetch_add(lateNs, std::memory_order_relaxed);
                    if (late >= m_vblankHoldNs.load(std::memory_order_relaxed))
                    {
                        m_vblankHoldsExpired.fetch_add(1u, std::memory_order_relaxed);
                        m_vblankHoldsExpiredEver.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
                // The game speed scales the VBlank's host time (setSpeed).
                std::chrono::nanoseconds period = vblankPeriod();
                std::chrono::nanoseconds duration = kVBlankDuration;
                if (speed <= 0.0f)
                {
                    // Unlimited: no host time to wait for.
                    hostDeadline = std::chrono::steady_clock::now();
                    period = duration = std::chrono::nanoseconds(0);
                }
                else
                {
                    if (speed != 1.0f)
                    {
                        period = std::chrono::nanoseconds(static_cast<int64_t>(static_cast<double>(period.count()) / speed));
                        duration = std::chrono::nanoseconds(static_cast<int64_t>(static_cast<double>(duration.count()) / speed));
                    }
                    if (catchUp && scheduled.early)
                    {
                        m_vblanksCaughtUp.fetch_add(1u, std::memory_order_relaxed);
                    }
                    const auto now = std::chrono::steady_clock::now();
                    // Catch-up drops a long backlog. Without it, a deadline
                    // left in the past (after unlimited speed) restarts now.
                    if (hostDeadline + kMaxVBlankBacklog < now)
                    {
                        if (catchUp)
                        {
                            const auto behind = now - hostDeadline;
                            m_vblanksDropped.fetch_add(static_cast<uint64_t>(behind / period), std::memory_order_relaxed);
                        }
                        hostDeadline = now;
                    }
                }
                scheduleEvent(vblankCycle + kVBlankDurationCycles,
                              hostDeadline + duration,
                              EeEvent{EeEventType::VBlankEnd, 0, m_vsyncTick + 1u});
                auto nextHostDeadline = hostDeadline + period;
                if (speed == 1.0f)
                {
                    nextHostDeadline = alignToDisplay(nextHostDeadline, period);
                }
                scheduleEvent(vblankCycle + vblankPeriodCycles(),
                              nextHostDeadline,
                              EeEvent{EeEventType::VBlankStart, 0, 0});
            }
            processEvent(scheduled.event);
        }
    }
}

void EeScheduler::processEvent(const EeEvent &event)
{
    switch (event.type)
    {
    case EeEventType::Stop:
        requestStop();
        break;
    case EeEventType::VBlankStart:
        ++m_vsyncTick;
        m_runtime.memory().gs().vsyncTick.store(m_vsyncTick, std::memory_order_release);
        if (const uint64_t pauseAt = m_pauseAtTick.load(std::memory_order_relaxed);
            pauseAt != 0u && m_vsyncTick >= pauseAt)
        {
            // stepVBlank: the VBlank's handlers run, then the next checkpoint pauses.
            m_pauseAtTick.store(0u, std::memory_order_relaxed);
            m_pauseRequested.store(true, std::memory_order_release);
            raiseCheckpoint();
        }
        m_runtime.gs().vsync(m_vsyncTick);
        if ((m_vsyncTick & 1u) != 0u)
        {
            m_runtime.memory().gs().csr.fetch_or(0x2000ull, std::memory_order_acq_rel);
        }
        else
        {
            m_runtime.memory().gs().csr.fetch_and(~0x2000ull, std::memory_order_acq_rel);
        }
        writeGuestU32(m_vsyncFlagAddress, 1u);
        if (m_vsyncTickAddress != 0u)
        {
            const uint32_t physical = m_vsyncTickAddress & 0x1FFFFFFFu;
            if (m_rdram && physical <= PS2_RAM_SIZE - sizeof(uint64_t))
            {
                std::memcpy(m_rdram + physical, &m_vsyncTick, sizeof(m_vsyncTick));
            }
        }
        m_vsyncFlagAddress = 0u;
        m_vsyncTickAddress = 0u;
        completeVSync(m_vsyncTick);
        if (m_gsVSyncCallback != 0u && m_runtime.hasFunction(m_gsVSyncCallback))
        {
            GuestInvocation invocation{};
            invocation.kind = GuestInvocationKind::GsCallback;
            invocation.context.pc = m_gsVSyncCallback;
            SET_GPR_U32(&invocation.context, 4, static_cast<uint32_t>(m_vsyncTick));
            SET_GPR_U32(&invocation.context, 28, m_gsVSyncCallbackGp);
            SET_GPR_U32(&invocation.context, 29, m_gsVSyncCallbackSp);
            SET_GPR_U32(&invocation.context, 31, 0u);
            queueInvocation(std::move(invocation));
        }
        dispatchIrq(false, 2u);
        m_runtime.runHostVBlankHandlers(m_rdram);
        break;
    case EeEventType::ExternalWake:
        completeExternalWait(event.id, event.value, KE_OK);
        break;
    case EeEventType::VBlankEnd:
        dispatchIrq(false, 3u);
        break;
    case EeEventType::Dmac:
        break;
    case EeEventType::Alarm:
    {
        auto it = m_alarms.find(static_cast<int>(event.id));
        if (it == m_alarms.end())
        {
            break;
        }
        const EeAlarm alarm = it->second;
        m_alarms.erase(it);
        GuestInvocation invocation{};
        invocation.kind = GuestInvocationKind::Alarm;
        invocation.context.pc = alarm.handler;
        SET_GPR_U32(&invocation.context, 4, static_cast<uint32_t>(alarm.id));
        SET_GPR_U32(&invocation.context, 5, static_cast<uint32_t>(alarm.ticks));
        SET_GPR_U32(&invocation.context, 6, alarm.argument);
        SET_GPR_U32(&invocation.context, 28, alarm.gp);
        SET_GPR_U32(&invocation.context, 29, 0u);
        SET_GPR_U32(&invocation.context, 31, 0u);
        queueInvocation(std::move(invocation));
        break;
    }
    }
}

void EeScheduler::finishEventWaiters(EeEventFlag &flag, bool interruptSafe)
{
    for (auto it = flag.waiters.begin(); it != flag.waiters.end();)
    {
        GuestThread *waiter = thread(*it);
        assert(waiter != nullptr);
        const EeEventFlagWait wait = std::get<EeEventFlagWait>(waiter->wait.payload);
        if (!eventCondition(flag.bits, wait.bits, wait.mode))
        {
            ++it;
            continue;
        }
        const uint32_t observed = flag.bits;
        writeGuestU32(wait.resultAddress, observed);
        if ((wait.mode & WEF_CLEAR_ALL) != 0u)
        {
            flag.bits = 0;
        }
        else if ((wait.mode & WEF_CLEAR) != 0u)
        {
            flag.bits &= ~wait.bits;
        }
        it = flag.waiters.erase(it);
        makeReady(*waiter, KE_OK, interruptSafe);
    }
}

bool EeScheduler::eventCondition(uint32_t current, uint32_t requested, uint32_t mode)
{
    return (mode & WEF_OR) != 0u ? (current & requested) != 0u
                                 : (current & requested) == requested;
}

int EeScheduler::waitObjectId(const EeWaitState &wait)
{
    switch (wait.reason)
    {
    case EeWaitReason::Semaphore:
        return std::get<EeSemaphoreWait>(wait.payload).id;
    case EeWaitReason::EventFlag:
        return std::get<EeEventFlagWait>(wait.payload).id;
    default:
        return 0;
    }
}

void EeScheduler::writeGuestU32(uint32_t address, uint32_t value)
{
    if (address == 0u)
    {
        return;
    }
    const uint32_t physical = address & 0x1FFFFFFFu;
    if (!m_rdram || physical > PS2_RAM_SIZE - sizeof(value))
    {
        return;
    }
    std::memcpy(m_rdram + physical, &value, sizeof(value));
}

void EeScheduler::waitForEvent()
{
    std::unique_lock lock(m_eventMutex);
    if (!m_events.empty() || m_stopRequested.load(std::memory_order_acquire) ||
        m_pauseRequested.load(std::memory_order_acquire))
    {
        return;
    }
    const uint64_t timerCycles = m_runtime.memory().cyclesUntilNextEeTimerInterrupt();
    const bool hasTimerDeadline = timerCycles != std::numeric_limits<uint64_t>::max();
    if (m_deadlines.empty() && !hasTimerDeadline)
    {
        const auto idleStart = std::chrono::steady_clock::now();
        m_eventCv.wait(lock, [this]()
                       { return !m_events.empty() || m_stopRequested.load(std::memory_order_acquire) ||
                                m_pauseRequested.load(std::memory_order_acquire); });
        m_idleWaitNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                         std::chrono::steady_clock::now() - idleStart)
                                                         .count()),
                               std::memory_order_relaxed);
        return;
    }

    uint64_t deadlineCycle = 0u;
    auto hostDeadline = std::chrono::steady_clock::time_point::max();
    if (!m_deadlines.empty())
    {
        const auto next = std::min_element(m_deadlines.begin(), m_deadlines.end(),
                                           [](const ScheduledEvent &left, const ScheduledEvent &right)
                                           {
                                               if (left.deadlineCycle != right.deadlineCycle)
                                               {
                                                   return left.deadlineCycle < right.deadlineCycle;
                                               }
                                               return left.sequence < right.sequence;
                                           });
        deadlineCycle = next->deadlineCycle;
        hostDeadline = next->hostDeadline;
    }
    if (hasTimerDeadline)
    {
        const auto timerHostDeadline = std::chrono::steady_clock::now() + eeCyclesToHostDuration(timerCycles);
        if (timerHostDeadline < hostDeadline)
        {
            deadlineCycle = m_eeCycle + timerCycles;
            hostDeadline = timerHostDeadline;
        }
    }

    const auto waitStart = std::chrono::steady_clock::now();
    const bool signaled = m_eventCv.wait_until(lock, hostDeadline, [this]()
                                               { return !m_events.empty() ||
                                                        m_stopRequested.load(std::memory_order_acquire) ||
                                                        m_pauseRequested.load(std::memory_order_acquire); });
    m_idleWaitNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                     std::chrono::steady_clock::now() - waitStart)
                                                     .count()),
                           std::memory_order_relaxed);
    const float speed = m_speed.load(std::memory_order_relaxed);
    if (signaled && speed > 0.0f && m_vblankCatchUp.load(std::memory_order_relaxed) &&
        m_clockCatchUp.load(std::memory_order_relaxed) && !m_pauseRequested.load(std::memory_order_acquire) &&
        deadlineCycle > m_eeCycle)
    {
        // Woken early by an event: the time the EE was idle still passed in
        // the guest's time (short of the deadline it was waiting for).
        const auto idle = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - waitStart);
        const double idleCycles = static_cast<double>(idle.count()) * 1e-9 * static_cast<double>(speed) *
                                  static_cast<double>(kEeClockHz);
        const uint64_t cycles = std::min<uint64_t>(static_cast<uint64_t>(std::max(0.0, idleCycles)),
                                                   deadlineCycle - m_eeCycle - 1u);
        lock.unlock();
        if (cycles > 0u)
        {
            catchUpClock(cycles);
            raiseCheckpoint();
        }
        return;
    }
    if (!signaled)
    {
        const uint64_t elapsed = deadlineCycle > m_eeCycle ? deadlineCycle - m_eeCycle : 0u;
        lock.unlock();
        uint64_t remaining = elapsed;
        while (remaining > 0u)
        {
            const uint32_t step = static_cast<uint32_t>(std::min<uint64_t>(remaining, std::numeric_limits<uint32_t>::max()));
            accountCycles(step);
            remaining -= step;
        }
        raiseCheckpoint();
    }
}

void EeScheduler::scheduleEvent(uint64_t deadlineCycle,
                                std::chrono::steady_clock::time_point hostDeadline,
                                EeEvent event)
{
    {
        std::lock_guard lock(m_eventMutex);
        m_deadlines.push_back(ScheduledEvent{deadlineCycle, hostDeadline, event, ++m_eventSequence});
        updateNextDeadline();
    }
    m_eventCv.notify_one();
    m_pacerCv.notify_one();
}

void EeScheduler::updateNextDeadline()
{
    ++m_deadlineGeneration;
    if (m_deadlines.empty())
    {
        m_nextDeadlineCycle.store(0u, std::memory_order_release);
        m_fastUntil.store(0u, std::memory_order_seq_cst);
        return;
    }
    const auto it = std::min_element(m_deadlines.begin(), m_deadlines.end(),
                                     [](const ScheduledEvent &left, const ScheduledEvent &right)
                                     {
                                         if (left.deadlineCycle != right.deadlineCycle)
                                         {
                                             return left.deadlineCycle < right.deadlineCycle;
                                         }
                                         return left.sequence < right.sequence;
                                     });
    m_nextDeadlineCycle.store(it->deadlineCycle, std::memory_order_release);
    if (m_holdRecheckCycle != 0u)
    {
        // A held VBlank is not due at its own cycle: the next look is at the
        // recheck cycle, or at another deadline before it.
        uint64_t next = m_holdRecheckCycle;
        for (const ScheduledEvent &item : m_deadlines)
        {
            if (!item.holding && item.deadlineCycle < next)
            {
                next = item.deadlineCycle;
            }
        }
        m_nextDeadlineCycle.store(next, std::memory_order_release);
    }
    m_fastUntil.store(0u, std::memory_order_seq_cst);
}

bool EeScheduler::hasReadyAtOrAbovePriority(int priority) const
{
    const int last = std::clamp(priority, 0, kPriorityCount - 1);
    for (int p = 0; p <= last; ++p)
    {
        if (!m_readyQueues[static_cast<size_t>(p)].empty())
        {
            return true;
        }
    }
    return false;
}

void EeScheduler::renewTimeSlice()
{
    m_sliceEndCycle = m_eeCycle + kDefaultTimeSliceCycles;
    m_timeSliceExpired = false;
    m_fastUntil.store(0u, std::memory_order_relaxed);
}

void EeScheduler::copyMainContextToRuntime()
{
    const GuestThread *main = thread(kMainThreadId);
    if (main)
    {
        m_runtime.m_cpuContext = main->context;
    }
}

void EeScheduler::publishDebugContext(const R5900Context &context)
{
    m_runtime.m_debugPc.store(context.pc, std::memory_order_relaxed);
    m_runtime.m_debugRa.store(getRegU32(&context, 31), std::memory_order_relaxed);
    m_runtime.m_debugSp.store(getRegU32(&context, 29), std::memory_order_relaxed);
    m_runtime.m_debugGp.store(getRegU32(&context, 28), std::memory_order_relaxed);
}

void EeScheduler::publishIdleDebugContext()
{
    // Temporary IRQ/RPC/alarm invocations deliberately return to PC=0. Once
    // the scheduler is idle, show a real EE thread context instead of leaving
    // the debugger pinned to that completed dispatcher frame.
    const GuestThread *selected = thread(kMainThreadId);
    if (!selected)
    {
        for (const auto &[id, candidate] : m_threads)
        {
            if (id > 0 && candidate.status != EeThreadStatus::Dormant)
            {
                selected = &candidate;
                break;
            }
        }
    }

    if (selected)
    {
        publishDebugContext(selected->activeContext());
    }
}

void ps2SetVideoPal(bool pal) noexcept
{
    g_videoPal.store(pal, std::memory_order_relaxed);
}

bool ps2VideoPal() noexcept
{
    return g_videoPal.load(std::memory_order_relaxed);
}
