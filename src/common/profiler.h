#pragma once
// Sampling CPU profiler (diagnostics). Registered threads are sampled on their own CPU time (a SIGPROF per
// 2 ms of CPU used, so idle threads cost nothing); every 10 s the busiest places are logged per thread:
// where the CPU was (self), the first frame in our library and the first frame in the game's code.
// Addresses in our library are logged as dsr+0x<offset> for symbolization against the unstripped libdsr.so.

#include <cstdint>
#include <string>

namespace dsr::profiler {

// Turns profiling on (settings). Threads registered before this are sampled from now on.
void Enable();
bool Enabled();
// Samples the calling thread under `name` (any thread; cheap no-op while disabled).
void RegisterCurrentThread(const char* name);
// A frame that took long (frame limiter): what the registered threads ran on the CPU in [from_ns, to_ns]
// (CLOCK_MONOTONIC) is logged within a second, from the reporter thread (the samples stay in the ring ~10 s).
void NoteSlowFrame(int64_t from_ns, int64_t to_ns, double ms, const char* what = "slow frame",
                   const char* sched = nullptr);
// Reads the frame-critical threads' scheduler counters (time on a CPU, time ready but waiting for one); call at
// every frame's end from one thread. With `slow`, returns what each did since the previous call (for
// NoteSlowFrame's `sched`), else "".
std::string SchedFrame(bool slow);
// The calling (registered) thread waited `ns` in a `kind` of wait (a string literal): totals per thread and kind,
// listed for the frame-critical threads in slow frames' "scheduling during it" lines.
void NoteWait(const char* kind, int64_t ns);
// The calling thread starts a wait (ended by NoteWait): a slow frame that ends while it lasts counts its part.
void NoteWaitStart(const char* kind);
// Logs (within a second, from the reporter thread) the most frequent call chains in the game's code of the
// registered thread `thread_name` over the last ~10 s of samples.
void RequestChains(const char* thread_name, const char* why);
// A thread was blocked (or in a slow file system call) over [from_ns, to_ns]: `who` the thread, `what` the call
// (copied), `where` its caller (a return address: logged as main+0x... / dsr+0x...). Kept for ~10 s; a slow
// frame's report lists the ones that covered much of it ("blocked: ..."). Only call for spans of a few ms on.
void NoteBlockedSpan(const char* who, const char* what, uintptr_t where, int64_t from_ns, int64_t to_ns);
// Called by the reporter thread every 10 s (after the CPU report): extra diagnostics lines (one hook).
void SetReportHook(void (*hook)());

}  // namespace dsr::profiler
