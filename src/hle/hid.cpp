// nn::hid — one virtual controller fed by the platform layer (dsr::input). It is reported both as
// player 1 (Pro Controller style) and as the handheld console, whichever the game polls.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>

#include "common/log.h"
#include "common/platform.h"
#include <mutex>

#include "hle/input.h"
#include "hle/os/os.h"
#include "hle/registry.h"

namespace dsr::input {
namespace {
std::mutex g_mutex;
PadState g_state;
uint64_t g_touch_buttons = 0;
float g_touch_lx = 0, g_touch_ly = 0, g_touch_rx = 0, g_touch_ry = 0;
int32_t ToStick(float v) { return int32_t(std::lround(std::max(-1.0f, std::min(1.0f, v)) * 32767.0f)); }
// Touch camera (swipe mode): the game's pad code turns a stick into value * 2 / 65535 with no limit (main+0x81a698,
// 1.0.0), so a value past full tilt may turn the camera faster than a stick can. Up to 6x full tilt, touch only.
constexpr float kTouchCameraMax = 6.0f;
int32_t ToStickWide(float v) {
    return int32_t(std::lround(std::max(-kTouchCameraMax, std::min(kTouchCameraMax, v)) * 32767.0f));
}
}  // namespace
void SetPad(const PadState& s) {
    std::lock_guard<std::mutex> lk(g_mutex);
    g_state = s;
}
void SetTouch(uint64_t buttons, float lx, float ly, float rx, float ry) {
    std::lock_guard<std::mutex> lk(g_mutex);
    g_touch_buttons = buttons;
    g_touch_lx = lx;
    g_touch_ly = ly;
    g_touch_rx = rx;
    g_touch_ry = ry;
}
std::atomic<bool> g_touch_swipe{true};  // touch_camera_mode defaults to swipe
void SetTouchSwipe(bool on) { g_touch_swipe = on; }
bool TouchSwipeActive() {
    if (!g_touch_swipe.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> lk(g_mutex);
    return g_touch_rx != 0.0f || g_touch_ry != 0.0f;
}
PadState GetPad(int64_t* sampling) {
    if (sampling) *sampling = dsr::hle::os::NowNs() / 4'000'000;  // ~250 Hz sampling counter
    std::lock_guard<std::mutex> lk(g_mutex);
    PadState s = g_state;
    s.buttons |= g_touch_buttons;
    if (g_touch_lx != 0 || g_touch_ly != 0) {
        s.lx = ToStick(g_touch_lx);
        s.ly = ToStick(g_touch_ly);
    }
    if (g_touch_rx != 0 || g_touch_ry != 0) {
        s.rx = ToStickWide(g_touch_rx);
        s.ry = ToStickWide(g_touch_ry);
    }
    return s;
}
}  // namespace dsr::input

namespace {
constexpr uint32_t kOk = 0;
constexpr uint32_t kNpadNo1 = 0, kNpadHandheld = 0x20;
constexpr uint32_t kStyleFullKey = 1u << 0, kStyleHandheld = 1u << 1;

// NpadFullKeyState / NpadHandheldState / NpadJoyDualState share this layout (0x28 bytes).
struct NpadState {
    int64_t sampling_number;
    uint64_t buttons;
    int32_t lx, ly, rx, ry;
    uint32_t attributes;  // bit0 IsConnected
    uint32_t reserved;
};
static_assert(sizeof(NpadState) == 0x28, "NpadState layout");

void FillNpad(NpadState* out, uint32_t id) {
    memset(out, 0, sizeof(*out));
    if (id != kNpadNo1 && id != kNpadHandheld) return;
    dsr::input::PadState s = dsr::input::GetPad(&out->sampling_number);
    // Diagnostics: first poll, and button changes as the game sees them (first 40).
    static std::atomic<bool> first{true};
    static std::atomic<uint64_t> last{0};
    static std::atomic<int> changes{0};
    if (first.exchange(false)) LOGI("hid", "game polls controller (npad id 0x%x)", id);
    if (s.buttons != last.exchange(s.buttons) && changes.fetch_add(1) < 40)
        LOGI("hid", "game sees buttons 0x%llx (npad id 0x%x)", (unsigned long long)s.buttons, id);
    out->buttons = s.buttons;
    out->lx = s.lx;
    out->ly = s.ly;
    out->rx = s.rx;
    out->ry = s.ry;
    out->attributes = 1;
}

uint32_t g_npad_no1 = kNpadNo1;
uint32_t g_npad_handheld = kNpadHandheld;
}  // namespace

HLE_DATA(_ZN2nn3hid6NpadId3No1E, g_npad_no1);
HLE_DATA(_ZN2nn3hid6NpadId8HandheldE, g_npad_handheld);

HLE_FUNC(_ZN2nn3hid14InitializeNpadEv, void, hid_InitializeNpad, ()) {}
HLE_FUNC(_ZN2nn3hid18InitializeKeyboardEv, void, hid_InitializeKeyboard, ()) {}
HLE_FUNC(_ZN2nn3hid18InitializeDebugPadEv, void, hid_InitializeDebugPad, ()) {}
HLE_FUNC(_ZN2nn3hid24SetSupportedNpadStyleSetENS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE, void,
         hid_SetSupportedNpadStyleSet, (uint32_t)) {}
HLE_FUNC(_ZN2nn3hid22SetSupportedNpadIdTypeEPKjm, void, hid_SetSupportedNpadIdType, (const uint32_t*, size_t)) {}
HLE_FUNC(_ZN2nn3hid18SetNpadJoyHoldTypeENS0_15NpadJoyHoldTypeE, void, hid_SetNpadJoyHoldType, (int)) {}
HLE_FUNC(_ZN2nn3hid15GetNpadStyleSetERKj, uint32_t, hid_GetNpadStyleSet, (const uint32_t* id)) {
    return *id == kNpadNo1 ? kStyleFullKey : *id == kNpadHandheld ? kStyleHandheld : 0;
}
HLE_FUNC(_ZN2nn3hid12GetNpadStateEPNS0_16NpadFullKeyStateERKj, void, hid_GetNpadFullKey,
         (NpadState * out, const uint32_t* id)) {
    FillNpad(out, *id);
}
HLE_FUNC(_ZN2nn3hid12GetNpadStateEPNS0_17NpadHandheldStateERKj, void, hid_GetNpadHandheld,
         (NpadState * out, const uint32_t* id)) {
    FillNpad(out, *id);
}
HLE_FUNC(_ZN2nn3hid12GetNpadStateEPNS0_16NpadJoyDualStateERKj, void, hid_GetNpadJoyDual,
         (NpadState * out, const uint32_t* id)) {
    FillNpad(out, *id);
}
HLE_FUNC(_ZN2nn3hid16GetKeyboardStateEPNS0_13KeyboardStateE, void, hid_GetKeyboardState, (void* out)) {
    memset(out, 0, 0x30);
}
HLE_FUNC(_ZN2nn3hid16GetDebugPadStateEPNS0_13DebugPadStateE, void, hid_GetDebugPadState, (void* out)) {
    memset(out, 0, 0x20);
}

// ---- six-axis (unused by this game's controls; report a resting sensor) ----------------------------
HLE_FUNC(_ZN2nn3hid23GetSixAxisSensorHandlesEPNS0_19SixAxisSensorHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE,
         int, hid_GetSixAxisSensorHandles, (uint32_t * handles, int count, const uint32_t*, uint32_t)) {
    for (int i = 0; i < count; i++) handles[i] = 0;
    return count;
}
HLE_FUNC(_ZN2nn3hid18StartSixAxisSensorERKNS0_19SixAxisSensorHandleE, void, hid_StartSixAxisSensor, (const void*)) {}
HLE_FUNC(_ZN2nn3hid21GetSixAxisSensorStateEPNS0_18SixAxisSensorStateERKNS0_19SixAxisSensorHandleE, void,
         hid_GetSixAxisSensorState, (void* out, const void*)) {
    memset(out, 0, 0x60);
}
HLE_FUNC(_ZNK2nn3hid18SixAxisSensorState13GetQuaternionEPNS_4util4neon12Vector4fTypeE, void,
         hid_SixAxisGetQuaternion, (const void*, float* q)) {
    q[0] = q[1] = q[2] = 0.0f;
    q[3] = 1.0f;
}

// ---- vibration: forwarded to the platform (controller / phone motors) as one strength per side -----------
// The game asks for two devices (left and right of the controller): handles 0 and 1. Each VibrationValue holds an
// amplitude and frequency for a low and a high band (HD rumble); Android motors have one strength each, the larger
// of the two amplitudes.
struct VibrationValue {
    float amp_low, freq_low, amp_high, freq_high;
};
std::atomic<uint64_t> g_rumble_sends{0}, g_rumble_nonzero{0};
std::atomic<uint32_t> g_rumble_peak{0};  // float bits of the strongest strength since the last report
HLE_FUNC(_ZN2nn3hid25GetVibrationDeviceHandlesEPNS0_21VibrationDeviceHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE,
         int, hid_GetVibrationDeviceHandles, (uint32_t * handles, int count, const uint32_t*, uint32_t)) {
    for (int i = 0; i < count; i++) handles[i] = uint32_t(i);
    return count;
}
HLE_FUNC(_ZN2nn3hid25InitializeVibrationDeviceERKNS0_21VibrationDeviceHandleE, void, hid_InitializeVibrationDevice,
         (const void*)) {}
HLE_FUNC(_ZN2nn3hid22GetVibrationDeviceInfoEPNS0_19VibrationDeviceInfoERKNS0_21VibrationDeviceHandleE, void,
         hid_GetVibrationDeviceInfo, (uint32_t * info, const uint32_t* handle)) {
    info[0] = 1;  // VibrationDeviceType_LinearResonantActuator
    // VibrationDevicePosition: 1 left, 2 right. The game sends rumble only to devices at a position (0 = none left
    // it silent: sub_813188 checks this field before each SendVibrationValue).
    info[1] = handle && (*handle & 1) ? 2 : 1;
}
HLE_FUNC(_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE, void,
         hid_SendVibrationValue, (const uint32_t* handle, const VibrationValue* v)) {
    if (!handle || !v) return;
    const int side = int(*handle & 1);
    float strength = std::max(v->amp_low, v->amp_high);
    if (!(strength > 0.0f)) strength = 0.0f;  // NaN too
    dsr::platform::SetRumble(side, std::min(strength, 1.0f));
    // A line every 30 s while the game sends rumble: how often and how strong (diagnostics).
    g_rumble_sends.fetch_add(1, std::memory_order_relaxed);
    if (strength > 0.0f) {
        g_rumble_nonzero.fetch_add(1, std::memory_order_relaxed);
        uint32_t bits;
        std::memcpy(&bits, &strength, 4);
        uint32_t peak = g_rumble_peak.load(std::memory_order_relaxed);
        while (bits > peak && !g_rumble_peak.compare_exchange_weak(peak, bits)) {}
    }
    static std::atomic<int64_t> last_ns{0};
    const int64_t now = std::chrono::steady_clock::now().time_since_epoch().count();
    int64_t last = last_ns.load(std::memory_order_relaxed);
    if (g_rumble_nonzero.load(std::memory_order_relaxed) && (last == 0 || now - last > 30'000'000'000) &&
        last_ns.compare_exchange_strong(last, now)) {
        const uint32_t pb = g_rumble_peak.exchange(0);
        float peak;
        std::memcpy(&peak, &pb, 4);
        LOGI("hid", "rumble: %llu values sent by the game, %llu of them non-zero, strongest %.2f (since the last line)",
             (unsigned long long)g_rumble_sends.exchange(0), (unsigned long long)g_rumble_nonzero.exchange(0), peak);
    }
}
HLE_FUNC(_ZN2nn3hid23GetActualVibrationValueEPNS0_14VibrationValueERKNS0_21VibrationDeviceHandleE, void,
         hid_GetActualVibrationValue, (float* v, const void*)) {
    v[0] = 0.0f;
    v[1] = 160.0f;
    v[2] = 0.0f;
    v[3] = 320.0f;
}

// Controller applet: pretend the user confirmed one player.
HLE_FUNC(_ZN2nn3hid21ShowControllerSupportEPNS0_27ControllerSupportResultInfoERKNS0_20ControllerSupportArgE, uint32_t,
         hid_ShowControllerSupport, (uint8_t * result, const void*)) {
    if (result) {
        result[0] = 1;                       // playerCount
        memcpy(result + 4, &kNpadNo1, 4);    // selectedId
    }
    return kOk;
}
