// Included before the A830 restart callbacks in the staged driver.
namespace {
// A single atomic word pairs the generation (high) with the reset fence (low).
// An odd generation means a restart can still modify the completion page.
uint64_t displayFenceState;

bool displayFenceReached(uint32_t completed, uint32_t target)
{
    return static_cast<int32_t>(completed - target) >= 0;
}

// Recovery and power transitions use the same A830 power mutex.
void invalidateDisplayFences()
{
    const auto state = __atomic_load_n(&displayFenceState, __ATOMIC_RELAXED);
    __atomic_store_n(&displayFenceState, state | (1ull << 32), __ATOMIC_RELEASE);
}

void resumeDisplayFences(uint32_t resetFence, uint32_t lastFailed)
{
    const auto state = __atomic_load_n(&displayFenceState, __ATOMIC_RELAXED);
    const auto generation = uint32_t(state >> 32) + 1;
    const auto floor = displayFenceReached(resetFence, lastFailed) ? resetFence : lastFailed;
    __atomic_store_n(&displayFenceState, (uint64_t(generation) << 32) | floor, __ATOMIC_RELEASE);
}

uint64_t captureDisplayFenceGeneration()
{
    return __atomic_load_n(&displayFenceState, __ATOMIC_ACQUIRE);
}

bool displayFenceCompleted(uint64_t ticket, uint32_t target)
{
    if (!target || ((ticket >> 32) & 1) || displayFenceReached(uint32_t(ticket), target) ||
        captureDisplayFenceGeneration() != ticket)
        return false;
    const auto completed = g830.fence.completed();
    const auto issued = g830.ring.lastSubmitted();
    return displayFenceReached(issued, completed) && displayFenceReached(completed, target) &&
        captureDisplayFenceGeneration() == ticket;
}
}
