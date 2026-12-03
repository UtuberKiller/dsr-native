#pragma once
// Shared internals of the nn::os HLE (threads, synchronization, time).

#include <atomic>
#include <cstdint>
#include <string>

namespace dsr::hle::os {

// ---- Switch tick (19.2 MHz) ----------------------------------------------------------------------
constexpr int64_t kTickFrequency = 19'200'000;
int64_t NowNs();                        // CLOCK_MONOTONIC
int64_t NowTicks();
// GetSystemTick on a network-polling thread (thread.cpp MarkPoller): naps it now and then.
void PollerClockRead();
int64_t TicksToNs(int64_t ticks);
int64_t NsToTicks(int64_t ns);

// ---- futex primitives operating on guest memory --------------------------------------------------
// Returns false on timeout. timeout_ns < 0 waits forever.
bool FutexWait(std::atomic<uint32_t>* addr, uint32_t expected, int64_t timeout_ns);
void FutexWake(std::atomic<uint32_t>* addr, int count);

// 4-byte lock word compatible with nn::os InternalCriticalSection storage (zero = unlocked).
struct CritSec {
    static void Lock(std::atomic<uint32_t>* w);
    static bool TryLock(std::atomic<uint32_t>* w);
    static void Unlock(std::atomic<uint32_t>* w);
};

// 4-byte condition variable word compatible with nn::os InternalConditionVariable storage.
struct CondVar {
    // Atomically releases cs, waits, re-acquires cs. Returns false on timeout.
    static bool Wait(std::atomic<uint32_t>* cv, std::atomic<uint32_t>* cs, int64_t timeout_ns);
    static void Signal(std::atomic<uint32_t>* cv);
    static void Broadcast(std::atomic<uint32_t>* cv);
};

template <typename T>
std::atomic<T>* AtomicAt(void* base, size_t off) {
    return reinterpret_cast<std::atomic<T>*>(static_cast<uint8_t*>(base) + off);
}
template <typename T>
T& FieldAt(void* base, size_t off) {
    return *reinterpret_cast<T*>(static_cast<uint8_t*>(base) + off);
}

// ---- diagnostics: what each guest thread waits in (stuck loading screens) ------------------------
// The nn::os wait functions note what they were called for and from where (a few stores, no clock read); the
// points that actually block (futex waits, host condition variables, sleeps) mark the thread blocked with the
// time. DumpGuestThreads logs every guest thread: blocked for how long, in what, called from where.
void NoteWaitCall(const char* kind, const void* obj, uintptr_t ret, uintptr_t frame);
void NoteBlocked(bool blocked);
struct BlockedScope {
    BlockedScope() { NoteBlocked(true); }
    ~BlockedScope() { NoteBlocked(false); }
};
void DumpGuestThreads(const char* why);
// Who woke what (stuck loading screens: a thread asleep on an object nobody signalled, or one that was signalled and
// slept on): every release / signal / broadcast / send notes the object, the caller and the thread (a fixed table,
// a few relaxed stores). Polls (Try*, zero timeouts, GetCurrentSemaphoreCount) are counted by object and caller:
// what a thread that is running but getting nowhere keeps checking. DumpGuestThreads prints both.
void NoteSignal(const void* obj, uintptr_t ret);
// Stalled loading screens (issue #134): wakes, once, every guest thread asleep in WaitConditionVariable for at least
// min_blocked_ns (a broadcast on its condition variable). Harmless: a condition variable's waiters may wake at any
// time and re-check what they wait for. Returns how many threads; logs each.
int KickConditionVariableSleepers(int64_t min_blocked_ns);
void NotePoll(const void* obj, const char* kind, uintptr_t ret, bool hit);
#define DSR_NOTE_SIGNAL(obj) \
    ::dsr::hle::os::NoteSignal(obj, reinterpret_cast<uintptr_t>(__builtin_return_address(0)))
#define DSR_NOTE_POLL(obj, kind, hit) \
    ::dsr::hle::os::NotePoll(obj, kind, reinterpret_cast<uintptr_t>(__builtin_return_address(0)), hit)
// The calling guest thread's name (null on host threads the game never saw).
const char* CurrentThreadName();
// In an HLE function the guest calls directly: its return address, and the caller's frame record (saved x29).
#define DSR_NOTE_WAIT(kind, obj)                                                                    \
    ::dsr::hle::os::NoteWaitCall(kind, obj, reinterpret_cast<uintptr_t>(__builtin_return_address(0)), \
                                 *static_cast<const uintptr_t*>(__builtin_frame_address(0)))

// ---- threads ------------------------------------------------------------------------------------
using GuestThread = void;  // nn::os::ThreadType (opaque, 0x1C0 bytes on SDK 4.x)

// Returns the guest ThreadType* representing the calling host thread. Threads not created via
// nn::os::CreateThread (e.g. the runtime's main game thread) get an adopted ThreadType.
GuestThread* CurrentThread();

// Called on the game thread before guest code runs; adopts it as the Switch main thread.
void AdoptMainThread(const char* name, size_t stack_size, int priority);

// ---- "global wake epoch" used by MultiWait: any event/semaphore/queue change bumps it ------------
void BumpWaitEpoch();
uint32_t WaitEpoch();
bool WaitForEpochChange(uint32_t seen, int64_t timeout_ns);

// ---- host-backed system events (nn::os::SystemEventType) -----------------------------------------
// The guest struct's first 8 bytes hold a pointer to a HostSystemEvent created by HLE services.
struct HostSystemEvent;
void InitSystemEvent(void* system_event_type, bool auto_clear, bool signaled);
void SignalSystemEvent(void* system_event_type);

// Signals a guest nn::os::EventType from host code (e.g. a decoder callback thread).
void SignalGuestEvent(void* event_type);
void ClearGuestEvent(void* event_type);

// ---- MultiWait participation --------------------------------------------------------------------
// Returns true if the object a holder refers to is currently signaled.
bool IsEventSignaled(void* event_type);

}  // namespace dsr::hle::os
