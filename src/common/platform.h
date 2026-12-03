#pragma once
#include <cstdint>
#include <string>
#include <vector>
// Small hooks the platform layer provides to the runtime.

namespace dsr::platform {
// True if the core (dsrcore) was compiled with optimisation.
bool NativeCodeOptimized();

// Creates a new file the user can reach (Android: Download/DSRNative/logs/<name> via MediaStore) and returns
// a writable fd, or -1. Safe to call from any thread.
using CreateUserFileFn = int (*)(const char* name, const char* mime_type);
void SetCreateUserFile(CreateUserFileFn fn);
int CreateUserFile(const char* name, const char* mime_type);

// Asks the player for a line of text (the game's software keyboard). Asynchronous: the result is
// delivered with DeliverText and collected with TakeText. Returns false if no text input is available.
using RequestTextFn = bool (*)(const char* title, const std::u16string& initial, int max_length);
void SetRequestText(RequestTextFn fn);
bool RequestText(const char* title, const std::u16string& initial, int max_length);
void DeliverText(bool ok, const std::u16string& text);
// True once a result is available (then fills ok/text and clears it).
bool TakeText(bool* ok, std::u16string* text);

// Shows a short message on screen (Android: a toast). Any thread; no-op where nothing is registered.
using ShowNoticeFn = void (*)(const char* text);
void SetShowNotice(ShowNoticeFn fn);
void ShowNotice(const char* text);

// Changes one setting in the settings file (`key = value`) for the next start. False where nothing is registered.
using SaveSettingFn = bool (*)(const char* key, const char* value);
void SetSaveSetting(SaveSettingFn fn);
bool SaveSetting(const char* key, const char* value);

// Keeps the calling thread on the performance cores (off the slowest cluster, where the scheduler puts
// threads that sleep between bursts of work every frame). Once per thread; logs `who`. No-op elsewhere.
// On chips with fewer than 4 fast cores only `essential` threads (the game's main thread) are pinned; the others
// are given all CPUs (dropping a pin inherited from the thread that created them).
void PreferFastCores(const char* who, bool essential = false);
// Lets the calling thread run on every CPU it may use (background workers created by pinned threads inherit their
// pin). With fast_core_limit: every CPU but the fast cores left out.
void UseAllCores();
// fast_core_limit: keeps the calling thread (and the threads it creates later) off the left-out fast cores. Call early,
// on the thread that starts the game. No-op without a limit.
void ApplyCoreLimit();
// CPUs the app may use (hardware_concurrency less the left-out fast cores).
int UsableCpus();
// Fast cores in use (after fast_core_limit); 0: the chip has one kind of core.
int FastCoreCount();
// Light helper threads (cpu_scaling): true when helpers should be fewer and kept on the efficiency cores.
bool LightHelpers();
// Efficiency cores the app may use (0: none known).
int SlowCoreCount();
// Moves the calling thread onto the efficiency cores (false: none known; nothing changed).
bool UseSlowCores();

// Touch controls drawn on the GPU (settings touch_gpu): Java hands over an atlas of the controls' images
// (premultiplied RGBA) when their look changes, and the quads to draw (9 floats each: x0, y0, x1, y1 in view pixels,
// u0, v0, u1, v1 in atlas pixels, alpha) whenever anything moves. The renderer draws them onto each presented frame.
void SetTouchAtlas(const uint8_t* rgba, int w, int h);
void SetTouchQuads(const float* quads, int count, int view_w, int view_h);
// Renderer: the quads (copied), and the atlas when its version differs from `have` (else left alone). Returns the
// atlas version (0: none yet).
uint64_t TakeTouchOverlay(uint64_t have, std::vector<uint8_t>* atlas, int* aw, int* ah, std::vector<float>* quads,
                          int* view_w, int* view_h);
// Frame-time graph (FPS counter: detailed). Series 0: the game's frames (present to present); series 1: when frames
// reached the screen (VK_GOOGLE_display_timing, where the driver has it). Up to 512 kept per series.
void FrameGraphAdd(int series, float ms);
// The newest `max` (at most), oldest first; returns how many. Marks the graph as watched (FrameGraphWatched).
int FrameGraphCopy(int series, float* out, int max);
bool FrameGraphWatched();  // copied in the last 2 s

// -1: the renderer cannot draw them (Android draws them), 0: not known yet, 1: the renderer draws them.
void SetTouchGpuState(int state);
int TouchGpuState();
// On chips with fewer than 4 fast cores: drops a fast-core pin inherited from the creating thread (game threads).
void ReleaseInheritedPin();

// The app is in the background (Android: between onPause and onResume): the game is held still. Presents,
// the audio output and the game's sleeping threads wait in WaitWhilePaused until it comes back.
// Frames shown on screen so far (counted at each present): read by the FPS counter overlay.
void CountFrameShown();
uint64_t FramesShown();

void SetPaused(bool paused);
bool IsPaused();

// Controller vibration. The game's rumble (nn::hid::SendVibrationValue) as one strength per side, 0..1
// (SetRumble, from the game's threads); the platform forwards it (Android: android_main.cpp, the dsr-rumble
// thread, to the controller's or the phone's vibration motors). WaitRumble blocks until the values change or
// `timeout_ms` passes and returns the current ones (0 while paused).
void SetRumble(int side, float strength);
void WaitRumble(int timeout_ms, float* left, float* right);
// Blocks while paused; returns the milliseconds waited (0 if not paused). `grace_ms`: only block once the
// pause has lasted that long (threads mid-way through something short, like writing the save, finish it).
double WaitWhilePaused(int grace_ms = 0);

}  // namespace dsr::platform
