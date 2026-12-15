#pragma once

#include <cstdint>

class EeScheduler;

// Lets guest code that a host function calls run to its end. A due checkpoint
// makes recompiled code return to the dispatcher, from anywhere, and it is
// resumed there later: a host function that calls the game's own function and
// then does something after it would do so in the middle of it. While one of
// these lives, a due checkpoint waits for it (a preemption, a VBlank, a timer),
// for kMostCycles EE cycles at most. A call that blocks still leaves at once.
// Only for the EE's own thread; may be nested.
class CheckpointHold
{
public:
    static constexpr uint64_t kMostCycles = 1'500'000u; // about 5 ms of the PS2's time
    explicit CheckpointHold(EeScheduler &scheduler) noexcept;
    ~CheckpointHold();
    CheckpointHold(const CheckpointHold &) = delete;
    CheckpointHold &operator=(const CheckpointHold &) = delete;

    // Checkpoints that waited so far.
    [[nodiscard]] static uint64_t held() noexcept;

private:
    EeScheduler &m_scheduler;
};
