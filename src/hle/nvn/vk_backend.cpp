// Vulkan backend (Android).
//
// Executes recorded NVN command lists on the device GPU:
//   - render targets, clears and texture copies on real GPU images (keyed by guest storage address);
//   - draws: Maxwell shaders translated to SPIR-V (shader/translator.cpp), pipelines built from the
//     mirrored NVN state, vertex/index/uniform data copied from game memory into a streaming buffer,
//     textures deswizzled from block-linear game memory and uploaded on first use;
//   - presentation of the window texture to a swapchain on the device screen.
//
// Execution is deliberately simple: each submitted command list is recorded into one Vulkan command
// buffer, submitted and waited on. NVN syncs are therefore always already signaled, and the streaming
// buffer and descriptor pool can be reset at the start of every list. Dynamic rendering (Vulkan 1.3)
// avoids render-pass objects entirely.
#if defined(__ANDROID__)

#define VK_USE_PLATFORM_ANDROID_KHR
#define VK_NO_PROTOTYPES
#include <android/native_window.h>
#include <android/choreographer.h>
#include <android/looper.h>
#include <pthread.h>
#include <vulkan/vulkan.h>
#include <adrenotools/bcenabler.h>
#include <adrenotools/driver.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <thread>
#include <deque>
#include <condition_variable>
#include <map>
#include <tuple>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <sys/resource.h>
#include <dlfcn.h>
#include <unistd.h>
#include <utility>

#include "common/log.h"
#include "common/profiler.h"
#include "common/platform.h"
#include "hle/nvn/backend.h"
#include "hle/nvn/bc_decode.h"
#include "hle/nvn/astc_encode.h"
#include "hle/nvn/postfx_spv.h"
#ifdef DSR_HAVE_FSR1
#include "fsr1_spv.h"  // generated at build time from src/hle/nvn/shaders (cmake/build_fsr1_spv.cmake)
#endif
#include "hle/nvn/etc_encode.h"
#include "hle/nvn/parallel.h"
#include "runtime/runtime.h"
#include "hle/nvn/layout.h"
#include "hle/nvn/hud_layout.h"
#include "hle/os/os.h"
#include "hle/os/write_watch.h"
#include "hle/nvn/shader/spirv_builder.h"
#include "hle/nvn/shader/translator.h"
#include "hle/nvn/shader/shader_disk_cache.h"
#include "hle/nvn/tex_disk_cache.h"
#include "hle/nvn/state.h"
#include "hle/video.h"

#include "hle/nvn/flat_map.h"

namespace dsr::hle::nvn {
#include "hle/nvn/vk_dispatch.h"
namespace {
constexpr const char* kTag = "vulkan";

// A GPU-recovery notice waiting for the new renderer's first frame (RecoveringBackend::Replace).
std::atomic<const char*>& PendingNotice() {
    static std::atomic<const char*> n{nullptr};
    return n;
}

// Opens the Vulkan driver: a custom one (settings.txt `gpu_driver`, prepared by the Android front end into the
// app's private folder) through libadrenotools, or the system's libvulkan. Loads the global entry points.
int g_vk_lib_state = 0;        // 0 = not tried, 1 = loaded, 2 = failed
bool g_custom_driver = false;  // the Vulkan functions come from a custom driver (settings gpu_driver)
bool g_system_driver_only = false;
bool LoadVulkanLibrary() {
    int& state = g_vk_lib_state;
    if (state) return state == 1;
    state = 2;
    const RuntimeConfig& cfg = GetRuntime().config;
    void* lib = nullptr;
    g_custom_driver = false;
    if (!cfg.gpu_driver_lib.empty() && !g_system_driver_only) {
        lib = adrenotools_open_libvulkan(RTLD_NOW | RTLD_LOCAL, ADRENOTOOLS_DRIVER_CUSTOM, nullptr,
                                         (cfg.native_lib_dir + "/").c_str(), cfg.gpu_driver_dir.c_str(),
                                         cfg.gpu_driver_lib.c_str(), nullptr, nullptr);
        g_custom_driver = lib != nullptr;
        if (lib)
            LOGI(kTag, "custom GPU driver: %s (%s) loaded through libadrenotools", cfg.gpu_driver.c_str(),
                 cfg.gpu_driver_lib.c_str());
        else
            LOGW(kTag, "custom GPU driver %s (%s) could not be loaded: using the system driver", cfg.gpu_driver.c_str(),
                 cfg.gpu_driver_lib.c_str());
    }
    if (!lib) lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        LOGE(kTag, "libvulkan.so could not be opened: %s", dlerror());
        return false;
    }
    vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
    if (!vkGetInstanceProcAddr) {
        LOGE(kTag, "the Vulkan driver has no vkGetInstanceProcAddr");
        return false;
    }
#define DSR_VK_LOAD(name) name = reinterpret_cast<PFN_##name>(vkGetInstanceProcAddr(VK_NULL_HANDLE, #name));
    DSR_VK_GLOBAL_FUNCS(DSR_VK_LOAD)
#undef DSR_VK_LOAD
    state = vkCreateInstance ? 1 : 2;
    return state == 1;
}
void LoadInstanceFunctions(VkInstance instance) {
#define DSR_VK_LOAD(name) name = reinterpret_cast<PFN_##name>(vkGetInstanceProcAddr(instance, #name));
    DSR_VK_INSTANCE_FUNCS(DSR_VK_LOAD)
    DSR_VK_DEVICE_FUNCS(DSR_VK_LOAD)
#undef DSR_VK_LOAD
}
// Device functions straight from the driver (no loader trampoline); ones it does not return keep the
// instance-level pointer.
void LoadDeviceFunctions(VkDevice device) {
#define DSR_VK_LOAD(name) \
    if (auto f = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(device, #name))) name = f;
    DSR_VK_DEVICE_FUNCS(DSR_VK_LOAD)
#undef DSR_VK_LOAD
}
constexpr VkDeviceSize kStreamSize = 48ull << 20;  // per slot (four slots)
constexpr VkDeviceSize kMaxUniformRange = 65536;
constexpr uint32_t kCbufBase = 3;      // NVN uniform-buffer binding b is read by shaders as c[b + 3]
constexpr uint32_t kCompilerConstants = 1;  // c[1]: literal constants from the shader's control section

bool IsDepthFormat(int f) { return f >= 49 && f <= 54; }
bool HasDepth(int f) { return f >= 50 && f <= 54; }
bool HasStencil(int f) { return f == 49 || f == 53 || f == 54; }
bool IsCompressed(int f) { return f >= 65 && f <= 80; }
bool IgnoresAlpha(int f) { return f == 55 || (f >= 109 && f <= 120); }  // RGBX formats
VkImageAspectFlags AspectOf(int f) {
    if (!IsDepthFormat(f)) return VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageAspectFlags a = 0;
    if (HasDepth(f)) a |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (HasStencil(f)) a |= VK_IMAGE_ASPECT_STENCIL_BIT;
    return a;
}

// ---- format tables ------------------------------------------------------------------------------------------
// The sRGB / linear counterpart of a format (NVN texture views can switch between them), or UNDEFINED.
VkFormat SrgbTwin(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB;
        case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;
        case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_ASTC_4x4_UNORM_BLOCK: return VK_FORMAT_ASTC_4x4_SRGB_BLOCK;
        case VK_FORMAT_ASTC_4x4_SRGB_BLOCK: return VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
        case VK_FORMAT_ASTC_6x6_UNORM_BLOCK: return VK_FORMAT_ASTC_6x6_SRGB_BLOCK;
        case VK_FORMAT_ASTC_6x6_SRGB_BLOCK: return VK_FORMAT_ASTC_6x6_UNORM_BLOCK;
        case VK_FORMAT_ASTC_8x8_UNORM_BLOCK: return VK_FORMAT_ASTC_8x8_SRGB_BLOCK;
        case VK_FORMAT_ASTC_8x8_SRGB_BLOCK: return VK_FORMAT_ASTC_8x8_UNORM_BLOCK;
        case VK_FORMAT_BC1_RGB_UNORM_BLOCK: return VK_FORMAT_BC1_RGB_SRGB_BLOCK;
        case VK_FORMAT_BC1_RGB_SRGB_BLOCK: return VK_FORMAT_BC1_RGB_UNORM_BLOCK;
        case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
        case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        case VK_FORMAT_BC2_UNORM_BLOCK: return VK_FORMAT_BC2_SRGB_BLOCK;
        case VK_FORMAT_BC2_SRGB_BLOCK: return VK_FORMAT_BC2_UNORM_BLOCK;
        case VK_FORMAT_BC3_UNORM_BLOCK: return VK_FORMAT_BC3_SRGB_BLOCK;
        case VK_FORMAT_BC3_SRGB_BLOCK: return VK_FORMAT_BC3_UNORM_BLOCK;
        case VK_FORMAT_BC7_UNORM_BLOCK: return VK_FORMAT_BC7_SRGB_BLOCK;
        case VK_FORMAT_BC7_SRGB_BLOCK: return VK_FORMAT_BC7_UNORM_BLOCK;
        case VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK: return VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK;
        case VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK: return VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK;
        case VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK: return VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK;
        case VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK: return VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK;
        case VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK: return VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK;
        case VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK: return VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK;
        default: return VK_FORMAT_UNDEFINED;
    }
}

// NVN format -> candidate Vulkan formats for images, best first.
std::vector<VkFormat> ImageCandidates(int f) {
    switch (f) {
        case 1: return {VK_FORMAT_R8_UNORM};
        case 2: return {VK_FORMAT_R8_SNORM};
        case 3: return {VK_FORMAT_R8_UINT};
        case 4: return {VK_FORMAT_R8_SINT};
        case 5: return {VK_FORMAT_R16_SFLOAT};
        case 6: return {VK_FORMAT_R16_UNORM};
        case 7: return {VK_FORMAT_R16_SNORM};
        case 8: return {VK_FORMAT_R16_UINT};
        case 9: return {VK_FORMAT_R16_SINT};
        case 10: return {VK_FORMAT_R32_SFLOAT};
        case 11: return {VK_FORMAT_R32_UINT};
        case 12: return {VK_FORMAT_R32_SINT};
        case 13: return {VK_FORMAT_R8G8_UNORM};
        case 14: return {VK_FORMAT_R8G8_SNORM};
        case 15: return {VK_FORMAT_R8G8_UINT};
        case 16: return {VK_FORMAT_R8G8_SINT};
        case 17: return {VK_FORMAT_R16G16_SFLOAT};
        case 18: return {VK_FORMAT_R16G16_UNORM};
        case 19: return {VK_FORMAT_R16G16_SNORM};
        case 20: return {VK_FORMAT_R16G16_UINT};
        case 21: return {VK_FORMAT_R16G16_SINT};
        case 22: return {VK_FORMAT_R32G32_SFLOAT};
        case 23: return {VK_FORMAT_R32G32_UINT};
        case 24: return {VK_FORMAT_R32G32_SINT};
        case 37: return {VK_FORMAT_R8G8B8A8_UNORM};
        case 38: return {VK_FORMAT_R8G8B8A8_SNORM};
        case 39: return {VK_FORMAT_R8G8B8A8_UINT};
        case 40: return {VK_FORMAT_R8G8B8A8_SINT};
        case 41: return {VK_FORMAT_R16G16B16A16_SFLOAT};
        case 42: return {VK_FORMAT_R16G16B16A16_UNORM};
        case 43: return {VK_FORMAT_R16G16B16A16_SNORM};
        case 44: return {VK_FORMAT_R16G16B16A16_UINT};
        case 45: return {VK_FORMAT_R16G16B16A16_SINT};
        case 46: return {VK_FORMAT_R32G32B32A32_SFLOAT};
        case 47: return {VK_FORMAT_R32G32B32A32_UINT};
        case 48: return {VK_FORMAT_R32G32B32A32_SINT};
        case 49: return {VK_FORMAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT};
        case 50: return {VK_FORMAT_D16_UNORM, VK_FORMAT_D32_SFLOAT};
        case 51: return {VK_FORMAT_X8_D24_UNORM_PACK32, VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT};
        case 52: return {VK_FORMAT_D32_SFLOAT};
        case 53: return {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT};
        case 54:  // `hole_test` 64: D24S8 first (square-hole diagnostic)
            if (dsr::GetRuntime().config.hole_test & 64) return {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT};
            return {VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT};
        case 55:
        case 56: return {VK_FORMAT_R8G8B8A8_SRGB};
        case 57: return {VK_FORMAT_R4G4B4A4_UNORM_PACK16};
        case 58:
        case 59: return {VK_FORMAT_A1R5G5B5_UNORM_PACK16};
        case 60: return {VK_FORMAT_R5G6B5_UNORM_PACK16};
        case 61: return {VK_FORMAT_A2B10G10R10_UNORM_PACK32};
        case 62: return {VK_FORMAT_A2B10G10R10_UINT_PACK32};
        case 63: return {VK_FORMAT_B10G11R11_UFLOAT_PACK32};
        case 64: return {VK_FORMAT_E5B9G9R9_UFLOAT_PACK32};
        case 65: return {VK_FORMAT_BC1_RGB_UNORM_BLOCK};
        case 66: return {VK_FORMAT_BC1_RGBA_UNORM_BLOCK};
        case 67: return {VK_FORMAT_BC2_UNORM_BLOCK};
        case 68: return {VK_FORMAT_BC3_UNORM_BLOCK};
        case 69: return {VK_FORMAT_BC1_RGB_SRGB_BLOCK};
        case 70: return {VK_FORMAT_BC1_RGBA_SRGB_BLOCK};
        case 71: return {VK_FORMAT_BC2_SRGB_BLOCK};
        case 72: return {VK_FORMAT_BC3_SRGB_BLOCK};
        case 73: return {VK_FORMAT_BC4_UNORM_BLOCK};
        case 74: return {VK_FORMAT_BC4_SNORM_BLOCK};
        case 75: return {VK_FORMAT_BC5_UNORM_BLOCK};
        case 76: return {VK_FORMAT_BC5_SNORM_BLOCK};
        case 77: return {VK_FORMAT_BC7_UNORM_BLOCK};
        case 78: return {VK_FORMAT_BC7_SRGB_BLOCK};
        case 79: return {VK_FORMAT_BC6H_SFLOAT_BLOCK};
        case 80: return {VK_FORMAT_BC6H_UFLOAT_BLOCK};
        // RGBX: RGBA storage with alpha ignored (sampled as 1, see IgnoresAlpha).
        case 109: return {VK_FORMAT_R8G8B8A8_UNORM};
        case 110: return {VK_FORMAT_R8G8B8A8_SNORM};
        case 111: return {VK_FORMAT_R8G8B8A8_UINT};
        case 112: return {VK_FORMAT_R8G8B8A8_SINT};
        case 113: return {VK_FORMAT_R16G16B16A16_SFLOAT};
        case 114: return {VK_FORMAT_R16G16B16A16_UNORM};
        case 115: return {VK_FORMAT_R16G16B16A16_SNORM};
        case 116: return {VK_FORMAT_R16G16B16A16_UINT};
        case 117: return {VK_FORMAT_R16G16B16A16_SINT};
        case 118: return {VK_FORMAT_R32G32B32A32_SFLOAT};
        case 119: return {VK_FORMAT_R32G32B32A32_UINT};
        case 120: return {VK_FORMAT_R32G32B32A32_SINT};
        default: return {};
    }
}

// FlatMap: hle/nvn/flat_map.h (open addressing, O(1) Clear, growth spread over later inserts).

struct VertexFormat {
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t bytes = 0;
    bool is_int = false, is_signed = false;
};
VertexFormat VertexFormatOf(int f) {
    // components x component bytes; integer formats are fetched as integers.
    struct E { int nvn; VkFormat vk; uint32_t bytes; bool i, s; };
    static const E kTable[] = {
        {1, VK_FORMAT_R8_UNORM, 1, false, false}, {2, VK_FORMAT_R8_SNORM, 1, false, false},
        {3, VK_FORMAT_R8_UINT, 1, true, false}, {4, VK_FORMAT_R8_SINT, 1, true, true},
        {5, VK_FORMAT_R16_SFLOAT, 2, false, false}, {6, VK_FORMAT_R16_UNORM, 2, false, false},
        {7, VK_FORMAT_R16_SNORM, 2, false, false}, {8, VK_FORMAT_R16_UINT, 2, true, false},
        {9, VK_FORMAT_R16_SINT, 2, true, true}, {10, VK_FORMAT_R32_SFLOAT, 4, false, false},
        {11, VK_FORMAT_R32_UINT, 4, true, false}, {12, VK_FORMAT_R32_SINT, 4, true, true},
        {13, VK_FORMAT_R8G8_UNORM, 2, false, false}, {14, VK_FORMAT_R8G8_SNORM, 2, false, false},
        {15, VK_FORMAT_R8G8_UINT, 2, true, false}, {16, VK_FORMAT_R8G8_SINT, 2, true, true},
        {17, VK_FORMAT_R16G16_SFLOAT, 4, false, false}, {18, VK_FORMAT_R16G16_UNORM, 4, false, false},
        {19, VK_FORMAT_R16G16_SNORM, 4, false, false}, {20, VK_FORMAT_R16G16_UINT, 4, true, false},
        {21, VK_FORMAT_R16G16_SINT, 4, true, true}, {22, VK_FORMAT_R32G32_SFLOAT, 8, false, false},
        {23, VK_FORMAT_R32G32_UINT, 8, true, false}, {24, VK_FORMAT_R32G32_SINT, 8, true, true},
        {25, VK_FORMAT_R8G8B8_UNORM, 3, false, false}, {26, VK_FORMAT_R8G8B8_SNORM, 3, false, false},
        {27, VK_FORMAT_R8G8B8_UINT, 3, true, false}, {28, VK_FORMAT_R8G8B8_SINT, 3, true, true},
        {29, VK_FORMAT_R16G16B16_SFLOAT, 6, false, false}, {30, VK_FORMAT_R16G16B16_UNORM, 6, false, false},
        {31, VK_FORMAT_R16G16B16_SNORM, 6, false, false}, {32, VK_FORMAT_R16G16B16_UINT, 6, true, false},
        {33, VK_FORMAT_R16G16B16_SINT, 6, true, true}, {34, VK_FORMAT_R32G32B32_SFLOAT, 12, false, false},
        {35, VK_FORMAT_R32G32B32_UINT, 12, true, false}, {36, VK_FORMAT_R32G32B32_SINT, 12, true, true},
        {37, VK_FORMAT_R8G8B8A8_UNORM, 4, false, false}, {38, VK_FORMAT_R8G8B8A8_SNORM, 4, false, false},
        {39, VK_FORMAT_R8G8B8A8_UINT, 4, true, false}, {40, VK_FORMAT_R8G8B8A8_SINT, 4, true, true},
        {41, VK_FORMAT_R16G16B16A16_SFLOAT, 8, false, false}, {42, VK_FORMAT_R16G16B16A16_UNORM, 8, false, false},
        {43, VK_FORMAT_R16G16B16A16_SNORM, 8, false, false}, {44, VK_FORMAT_R16G16B16A16_UINT, 8, true, false},
        {45, VK_FORMAT_R16G16B16A16_SINT, 8, true, true}, {46, VK_FORMAT_R32G32B32A32_SFLOAT, 16, false, false},
        {47, VK_FORMAT_R32G32B32A32_UINT, 16, true, false}, {48, VK_FORMAT_R32G32B32A32_SINT, 16, true, true},
        {61, VK_FORMAT_A2B10G10R10_UNORM_PACK32, 4, false, false},
        {62, VK_FORMAT_A2B10G10R10_UINT_PACK32, 4, true, false},
        {63, VK_FORMAT_B10G11R11_UFLOAT_PACK32, 4, false, false},
    };
    // Looked up for every attribute of every draw: indexed by the NVN format instead of searching the table.
    struct Index {
        VertexFormat v[64];
        Index() {
            for (const E& e : kTable)
                if (e.nvn >= 0 && e.nvn < 64) v[e.nvn] = {e.vk, e.bytes, e.i, e.s};
        }
    };
    static const Index kIndex;
    return f >= 0 && f < 64 ? kIndex.v[f] : VertexFormat{};
}

// ---- NVN enum -> Vulkan (NVN uses GL-style orderings; confirmed from the state logs) --------------------------
// BC (block-compressed) NVN formats and what they are decoded to on GPUs without BC support.
BcKind BcKindOf(int f) {
    switch (f) {
        case 65: case 66: case 69: case 70: return BcKind::BC1;
        case 67: case 71: return BcKind::BC2;
        case 68: case 72: return BcKind::BC3;
        case 73: return BcKind::BC4U;
        case 74: return BcKind::BC4S;
        case 75: return BcKind::BC5U;
        case 76: return BcKind::BC5S;
        case 77: case 78: return BcKind::BC7;
        case 79: return BcKind::BC6H_S;
        case 80: return BcKind::BC6H_U;
        default: return BcKind::None;
    }
}
VkFormat BcDecodedFormat(int f) {
    switch (f) {
        case 65: case 66: case 67: case 68: case 77: return VK_FORMAT_R8G8B8A8_UNORM;
        case 69: case 70: case 71: case 72: case 78: return VK_FORMAT_R8G8B8A8_SRGB;
        case 73: return VK_FORMAT_R8_UNORM;
        case 74: return VK_FORMAT_R8_SNORM;
        case 75: return VK_FORMAT_R8G8_UNORM;
        case 76: return VK_FORMAT_R8G8_SNORM;
        case 79: case 80: return VK_FORMAT_R16G16B16A16_SFLOAT;
        default: return VK_FORMAT_UNDEFINED;
    }
}

// What a BC texture becomes on a GPU without BC support: decoded (RGBA8, R8, RG8, RGBA16F), re-encoded as ETC2, or
// (settings bc_astc, experimental; encoder from pull request #47 by fernanfez00) as ASTC: BC1 / BC3 as RGBA, BC5 as
// luminance + alpha (dual plane), with astc_block x astc_block blocks.
enum class BcTo : uint8_t { Decoded, Etc2, Etc2Rgba8, Astc, AstcLa };
// astc_block applies to bc_astc's encoder; BC1 rewritten as ASTC (bc1_astc) is always 4x4.
int AstcBlock() {
    const dsr::RuntimeConfig& c = dsr::GetRuntime().config;
    return c.bc_astc ? AstcBlockDim(c.astc_block) : 4;
}
bool IsBc1Format(int f) { return f == 65 || f == 66 || f == 69 || f == 70; }
VkFormat AstcFormat(int block, bool srgb) {
    switch (block) {
        case 6: return srgb ? VK_FORMAT_ASTC_6x6_SRGB_BLOCK : VK_FORMAT_ASTC_6x6_UNORM_BLOCK;
        case 8: return srgb ? VK_FORMAT_ASTC_8x8_SRGB_BLOCK : VK_FORMAT_ASTC_8x8_UNORM_BLOCK;
        default: return srgb ? VK_FORMAT_ASTC_4x4_SRGB_BLOCK : VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
    }
}
VkFormat ConvertedFormat(int f, BcTo to, int astc_block = 0) {  // astc_block 0: settings astc_block
    const bool srgb = f == 69 || f == 70 || f == 71 || f == 72 || f == 78;
    if (to == BcTo::Astc && IsAstcEncodable(f)) return AstcFormat(astc_block ? astc_block : AstcBlock(), srgb);
    if (to == BcTo::AstcLa && IsAstcLaEncodable(f)) return AstcFormat(astc_block ? astc_block : AstcBlock(), false);
    if (to == BcTo::Etc2 && IsEtcEncodable(f)) {
        if (EtcHasPunchThrough(f)) return srgb ? VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK : VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK;
        return srgb ? VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK : VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK;
    }
    if (to == BcTo::Etc2Rgba8 && IsEtcRgba8Encodable(f))
        return srgb ? VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK : VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK;
    return BcDecodedFormat(f);
}

VkCompareOp CompareOp(int f) {  // NEVER=1 .. ALWAYS=8
    static const VkCompareOp k[] = {VK_COMPARE_OP_NEVER, VK_COMPARE_OP_NEVER, VK_COMPARE_OP_LESS,
                                    VK_COMPARE_OP_EQUAL, VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_GREATER,
                                    VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_ALWAYS};
    return (f >= 1 && f <= 8) ? k[f] : VK_COMPARE_OP_ALWAYS;
}
// The same comparison with its operands exchanged (a < b == b > a).
VkCompareOp SwapCompareOperands(VkCompareOp op) {
    switch (op) {
        case VK_COMPARE_OP_LESS: return VK_COMPARE_OP_GREATER;
        case VK_COMPARE_OP_GREATER: return VK_COMPARE_OP_LESS;
        case VK_COMPARE_OP_LESS_OR_EQUAL: return VK_COMPARE_OP_GREATER_OR_EQUAL;
        case VK_COMPARE_OP_GREATER_OR_EQUAL: return VK_COMPARE_OP_LESS_OR_EQUAL;
        default: return op;  // never, equal, not equal, always
    }
}
VkBlendFactor BlendFactor(int f) {
    switch (f) {
        case 1: return VK_BLEND_FACTOR_ZERO;
        case 2: return VK_BLEND_FACTOR_ONE;
        case 3: return VK_BLEND_FACTOR_SRC_COLOR;
        case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
        case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 7: return VK_BLEND_FACTOR_DST_ALPHA;
        case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 9: return VK_BLEND_FACTOR_DST_COLOR;
        case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case 16: return VK_BLEND_FACTOR_SRC1_COLOR;
        case 17: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
        case 18: return VK_BLEND_FACTOR_SRC1_ALPHA;
        case 19: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
        case 0x61: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case 0x62: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case 0x63: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
        case 0x64: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        default: return VK_BLEND_FACTOR_ONE;
    }
}
VkBlendOp BlendOp(int e) {
    switch (e) {
        case 2: return VK_BLEND_OP_SUBTRACT;
        case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case 4: return VK_BLEND_OP_MIN;
        case 5: return VK_BLEND_OP_MAX;
        default: return VK_BLEND_OP_ADD;
    }
}
VkStencilOp StencilOp(int o) {
    switch (o) {
        case 2: return VK_STENCIL_OP_ZERO;
        case 3: return VK_STENCIL_OP_REPLACE;
        case 4: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
        case 5: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
        case 6: return VK_STENCIL_OP_INVERT;
        case 7: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
        case 8: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
        default: return VK_STENCIL_OP_KEEP;
    }
}
VkSamplerAddressMode AddressMode(int w) {
    switch (w) {
        case 1: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case 2: case 3: case 4: case 6: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case 5: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}
VkComponentSwizzle Swizzle(uint8_t s) {
    switch (s) {
        case 0: return VK_COMPONENT_SWIZZLE_ZERO;
        case 1: return VK_COMPONENT_SWIZZLE_ONE;
        case 2: return VK_COMPONENT_SWIZZLE_R;
        case 3: return VK_COMPONENT_SWIZZLE_G;
        case 4: return VK_COMPONENT_SWIZZLE_B;
        case 5: return VK_COMPONENT_SWIZZLE_A;
        default: return VK_COMPONENT_SWIZZLE_IDENTITY;
    }
}

// Hash of a byte range, 8 bytes per step (an FNV-style multiply plus a shift that carries the high bits down):
// the byte-at-a-time FNV-1a it replaces was a few percent of the render thread on slower cores (texture change
// checks, cache keys). In-memory only: nothing hashed here is stored across runs.
inline uint64_t HashStep(uint64_t h, uint64_t w) {
    h = (h ^ w) * 1099511628211ull;
    return h ^ (h >> 32);
}
uint64_t Fnv(const void* p, size_t n, uint64_t h = 1469598103934665603ull) {
    const auto* b = static_cast<const uint8_t*>(p);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, b + i, 8);
        h = HashStep(h, w);
    }
    if (i < n) {
        uint64_t w = 0;
        memcpy(&w, b + i, n - i);
        h = HashStep(h, w ^ (uint64_t(n - i) << 56));
    }
    return h;
}
// Incremental 64-bit hash for cache keys (no allocation).
struct Key64 {
    uint64_t h = 1469598103934665603ull;
    void Add(const void* p, size_t n) { h = Fnv(p, n, h); }
    template <typename T>
    void Add(const T& v) { Add(&v, sizeof(v)); }
};
struct VecHash {
    size_t operator()(const std::vector<uint32_t>& v) const { return size_t(Fnv(v.data(), v.size() * 4)); }
};

// ---- objects ------------------------------------------------------------------------------------------------
struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkFormat vk_format = VK_FORMAT_UNDEFINED;
    VkImageType type = VK_IMAGE_TYPE_2D;
    int nvn_format = 0, target = kTarget2D;
    int width = 0, height = 0, depth = 1, levels = 1, layers = 1;
    VkImageAspectFlags aspect = 0;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkFormatFeatureFlags features = 0;
    bool written = false;  // has the GPU (or an upload) put anything in it
    bool uploaded = false;
    // Contents came from game memory (not rendered by the GPU): re-uploaded when the game rewrites the
    // memory. Checked via a sparse hash: after an unchanged check the next one comes twice as many command
    // lists later (up to kMaxCheckInterval); a change, or an explicit MarkTextureDirty, resets that.
    bool cpu_source = false;
    uint64_t sample_hash = 0;
    uint64_t checked_in_list = 0;
    uint64_t next_check_list = 0;
    uint32_t check_interval = 1;
    std::map<std::vector<uint32_t>, VkImageView> views;
    FlatMap<VkImageView> fast_views{16};  // same views by hashed key
    uint64_t addr = 0;     // storage in game memory
    TextureState tex{};    // as the game described it (layout of that storage)
    VkFormat twin = VK_FORMAT_UNDEFINED;  // sRGB/linear counterpart views may use (image is mutable-format)
    // A clear not done yet: done as the load of the next render pass that starts on this subresource (no
    // separate full-image write and read on a tiling GPU), or for real before any other use.
    bool clear_pending = false;
    // Its last pending clear was done separately (not as a pass load): the next one is done early, at a pass
    // boundary, instead of ending whichever pass is open when the image is first used (see EarlyClear).
    bool clear_early = false;
    // Was an attachment of a render pass with no barrier on it since: a later pass that uses it again in the same
    // layout needs a barrier first (see BeginRendering).
    bool attach_unsynced = false;
    // PassEndBarrier made this render target readable by fragment shaders only (mali_barriers); a vertex shader
    // that samples it needs one more barrier first (VertexReadBarrier).
    bool frag_only_sync = false;
    // texture_mip_skip: the game's level 0 was left out (this image holds its levels 1..n as 0..n-1, at half size).
    int mip_skip = 0;
    // Depth written by a fragment shader (gl_FragDepth) since the image was last attached: see LrzTouch.
    bool depth_exported = false;
    // depth_discard: the depth this image's last pass left, until its next use shows whether it was needed (0 = none
    // pending); store_dropped: that pass did not store it (predicted unneeded).
    uint64_t store_key = 0;
    bool store_dropped = false;
    // Ever had depth written by a fragment shader (gl_FragDepth): depth tests against it are done in the shader.
    bool fragdepth_written = false;
    BcKind bc = BcKind::None;  // block-compressed texture converted on upload (GPU without BC support)
    BcTo bc_to = BcTo::Decoded;  // ... into what
    int astc_block = 4;          // ... block size when that is ASTC (settings astc_block; 4 for HUD / small textures)
    bool storage = false;      // created with VK_IMAGE_USAGE_STORAGE_BIT
    bool mutable_fmt = false;  // created with VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT (views in `twin` allowed)
    uint64_t attach_gen = 0;  // times attached to a render pass (`hole_test` 16 copies)
    uint64_t attached_list = 0;  // the list it was last attached to a render pass in (see WaitForOneShot)
    uint64_t uid = 0;  // unique per created image (a write-back is delivered only to the image it was read from)
    VkClearValue clear_value{};
    VkImageAspectFlags clear_aspect = 0;
    int clear_layer = 0, clear_level = 0;
    uint64_t serial = 0;      // unique per created image (a background conversion finds its image again)
    uint64_t upload_gen = 0;  // uploads so far (a conversion for an older upload is dropped)
    bool presented = false;   // has been shown as the game's frame (Present): see sharp_hud
};

// A shader translation running on a pipeline compiler thread (GetShader with async_pipelines).
struct XlateJob {
    std::vector<uint8_t> code;  // a copy of the game's shader code
    shader::TranslateOptions opt;
    shader::TranslateResult result;
    double ms = 0;
    std::atomic<bool> done{false};
};
struct Shader {
    bool ok = false;
    VkShaderModule module = VK_NULL_HANDLE;
    shader::ShaderInfo info;
    std::string error;
    std::shared_ptr<XlateJob> job;  // translating in the background (ok false meanwhile)
    shader::ShaderDiskCache::Key disk_key{};
    bool cacheable = false;
};

// Per-stage resources for one draw.
struct DrawState {
    std::shared_ptr<const ShaderCode> program[2];  // vertex, fragment
    std::vector<VertexAttribObj> attribs;
    std::vector<VertexStreamObj> streams;
    BufferRange vertex_buffers[16];
    BufferRange uniforms[2][18];
    BoundTexture textures[2][32];
    TexRef images[2][8];  // storage images (nvnCommandBufferBindImage)
    BlendStateObj blend[8];
    ColorStateObj color;
    ChannelMaskStateObj channel;
    DepthStencilStateObj depth;
    PolygonStateObj polygon;
    MultisampleStateObj multisample;
    float viewport[4] = {0, 0, 0, 0};
    bool viewport_set = false;
    float scissor[4] = {0, 0, 0, 0};
    bool scissor_set = false;
    float depth_range[2] = {0.0f, 1.0f};
    float poly_offset[3] = {0.0f, 0.0f, 0.0f};  // factor, units, clamp
    uint64_t sampler_pool = 0;                   // NVNsamplerPool bound (SetSamplerPool)
    float alpha_ref = 0.0f;
    float blend_color[4] = {0, 0, 0, 0};
    uint32_t stencil_ref[2] = {0, 0}, stencil_write[2] = {0xFF, 0xFF}, stencil_compare[2] = {0xFF, 0xFF};
    std::vector<TexRef> rts;  // colors then depth at [num_rt]
    int num_rt = 0;
};

// The display's refresh times (AChoreographer on a thread of its own, started for present_mode mailbox): the last
// refresh's time (CLOCK_MONOTONIC, as steady_clock) and the refresh period, for VulkanBackend::MailboxHold.
class VsyncClock {
public:
    void Start() {
        if (started_.exchange(true)) return;
        std::thread([this] { Run(); }).detach();
    }
    bool Get(int64_t* last, int64_t* period) const {
        *last = last_.load(std::memory_order_acquire);
        *period = period_.load(std::memory_order_acquire);
        return *last != 0 && *period != 0;
    }

private:
    static void Callback(int64_t frame_ns, void* self) { static_cast<VsyncClock*>(self)->Tick(frame_ns); }
    void Tick(int64_t t) {
        const int64_t prev = last_.load(std::memory_order_relaxed);
        if (prev && t > prev) {
            int64_t d = t - prev;
            const int64_t p = period_.load(std::memory_order_relaxed);
            if (p && d > p + p / 2) d /= (d + p / 2) / p;  // callbacks missed: per refresh
            if (d > 2'000'000 && d < 50'000'000)  // 20..500 Hz
                period_.store(p ? p + (d - p) / 8 : d, std::memory_order_release);
        }
        last_.store(t, std::memory_order_release);
        dsr::ReportDisplayRefresh(t, period_.load(std::memory_order_relaxed));
        AChoreographer_postFrameCallback64(choreographer_, &Callback, this);
    }
    void Run() {
        pthread_setname_np(pthread_self(), "dsr-vsync");
        ALooper_prepare(0);
        choreographer_ = AChoreographer_getInstance();
        if (!choreographer_) return;
        AChoreographer_postFrameCallback64(choreographer_, &Callback, this);
        for (;;) ALooper_pollOnce(-1, nullptr, nullptr, nullptr);
    }
    std::atomic<bool> started_{false};
    std::atomic<int64_t> last_{0}, period_{0};
    AChoreographer* choreographer_ = nullptr;
};
VsyncClock g_vsync;

class VulkanBackend final : public Backend {
public:
    const char* Name() const override { return "vulkan"; }

    // Work timed as it happens, for the slow-list breakdown (never reset: a slow list takes differences). The draw
    // phases time one draw in 8, which misses or multiplies a single expensive one (an area's textures).
    struct ListWork {
        double upload_ms = 0, convert_ms = 0, check_ms = 0, create_ms = 0, hash_ms = 0, copy_ms = 0;
        uint64_t convert_levels = 0, checks = 0, creates = 0, hash_bytes = 0, copy_bytes = 0;
    };
    ListWork lw_;
    std::atomic<uint64_t> prehash_total_{0};  // bytes the helpers hashed ahead (never reset)
    struct MsTimer {
        double& total;
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        explicit MsTimer(double& t) : total(t) {}
        ~MsTimer() { total += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(); }
    };

    // The commands of a list, in order; called lists (CallList) are executed in place.
    void ExecuteCommands(const CmdList& cmds, int depth) {
        // The commands were written by the game's recording threads: their memory is in other cores' caches,
        // and most commands (binds) do little else than read it (a profile put ~10% of the render thread on the
        // first loads of bind commands). The commands a few ahead are fetched while this one runs.
        // Payloads too large to be inline (vertex buffer lists of more than 6 ranges, texture lists, called
        // lists) are a std::vector on the heap: two more dependent loads, also cold (the disassembly put the hot
        // spot of the bind commands on loading that vector). Fetched in stages: the command 6 ahead, the vector
        // of the one 3 ahead (its command is in cache by then), the vector's items of the next one.
        constexpr size_t kAhead = 6, kAheadObj = 3;
        auto vector_payload = [](CmdType t) {
            switch (t) {
                case CmdType::CallList: case CmdType::UpdateUniform: case CmdType::BindVertexAttribs:
                case CmdType::BindVertexStreams: case CmdType::BindVertexBuffers: case CmdType::BindUniformBuffers:
                case CmdType::BindTextures: case CmdType::BindImages:
                    return true;
                default:
                    return false;
            }
        };
        const Cmd* const base = cmds.data();
        const size_t count = cmds.size();
        for (size_t ci = 0; ci < count; ci++) {
            if (ci + kAhead < count) {
                const char* ahead = reinterpret_cast<const char*>(base + ci + kAhead);
                for (size_t b = 0; b < sizeof(Cmd); b += 64) __builtin_prefetch(ahead + b);
            }
            if (ci + kAheadObj < count && base[ci + kAheadObj].obj && vector_payload(base[ci + kAheadObj].type))
                __builtin_prefetch(base[ci + kAheadObj].obj.get());
            if (ci + 1 < count && base[ci + 1].obj && vector_payload(base[ci + 1].type)) {
                const char* items = *static_cast<const char* const*>(base[ci + 1].obj.get());  // vector::data()
                if (items)
                    for (size_t b = 0; b < 256; b += 64) __builtin_prefetch(items + b);
            }
            const Cmd& c = base[ci];
            switch (c.type) {
                case CmdType::CallList:
                    if (c.obj && depth < 8) ExecuteCommands(*static_cast<const CmdList*>(c.obj.get()), depth + 1);
                    break;
                case CmdType::SetRenderTargets:
                    if (capture_active_) CaptureEndOfPass();
                    st_.num_rt = c.num_rt;
                    st_.rts = c.rts ? *c.rts : std::vector<TexRef>{};
                    LogTargets(st_.rts, st_.num_rt);
                    for (size_t i = 0; i < st_.rts.size(); i++)
                        if (st_.rts[i].valid && IsWatchedTexture(st_.rts[i].addr) && watch_logs_++ < 40)
                            LOGI(kTag, "face texture diagnostics: @%llx set as render target %zu (list %llu)",
                                 (unsigned long long)st_.rts[i].addr, i, (unsigned long long)list_counter_);
                    break;
                case CmdType::ClearColor:
                    if (c.mask == 0 || c.index < 0 || c.index >= st_.num_rt) break;
                    if (Image* img = GetImage(st_.rts[c.index], false)) {
                        Begin();
                        SharpWritten(img);
                        const int layer = st_.rts[c.index].layer, level = st_.rts[c.index].level;
                        if (!IsDepthFormat(img->nvn_format) && !capture_active_) {
                            VkClearValue v{};
                            memcpy(v.color.uint32, c.color, sizeof(v.color.uint32));
                            if (rendering_ && size_t(c.index) < pass_color_count_ && pass_colors_[c.index] == img &&
                                pass_color_sub_[c.index] == std::make_pair(layer, level)) {
                                // Target of the open pass: cleared inside it.
                                VkClearAttachment ca{VK_IMAGE_ASPECT_COLOR_BIT, uint32_t(c.index), v};
                                const VkClearRect rect{{{0, 0}, pass_extent_}, 0, 1};
                                Rec([ca, rect](VkCommandBuffer cb) { vkCmdClearAttachments(cb, 1, &ca, 1, &rect); });
                                clears_in_pass_++;
                            } else {
                                if (InOpenPass(img)) EndRendering();  // draws after the clear must see it
                                if (img->clear_pending) FlushClear(*img);
                                img->clear_pending = true;
                                img->clear_value = v;
                                img->clear_aspect = VK_IMAGE_ASPECT_COLOR_BIT;
                                img->clear_layer = layer;
                                img->clear_level = level;
                                clears_deferred_++;
                                EarlyClear(img);
                            }
                            img->written = true;
                            img->cpu_source = false;
                        } else {
                            EndRendering();
                            ClearColorImage(*img, c.color, c.kind, layer, level);
                        }
                        if (IsWatchedTexture(img->addr) && watch_logs_++ < 40) {
                            LOGI(kTag, "face texture diagnostics: render target @%llx cleared (list %llu)",
                                 (unsigned long long)img->addr, (unsigned long long)list_counter_);
                        }
                    }
                    break;
                case CmdType::ClearTexture:
                    if (c.mask == 0) break;
                    if (Image* img = c.copy ? GetImage(c.copy->dst, false) : nullptr) {
                        Begin();
                        EndRendering();
                        ClearColorImage(*img, c.color, c.kind);
                        if (IsWatchedTexture(img->addr) && watch_logs_++ < 40)
                            LOGI(kTag, "face texture diagnostics: texture @%llx cleared (list %llu)",
                                 (unsigned long long)img->addr, (unsigned long long)list_counter_);
                    }
                    break;
                case CmdType::ClearDepthStencil: ClearDepth(c); break;
                case CmdType::CopyTexture: {
                    if (!c.copy) break;
                    Image* src = GetImage(c.copy->src, true);  // a CPU-written source (video frames) is refreshed
                    Image* dst = GetImage(c.copy->dst, false);
                    if (dst && IsWatchedTexture(dst->addr) && watch_logs_++ < 40)
                        LOGI(kTag, "face texture diagnostics: copy into @%llx from %dx%d format %d @%llx (%s, list %llu)",
                             (unsigned long long)dst->addr, src ? src->width : 0, src ? src->height : 0,
                             src ? src->nvn_format : 0, (unsigned long long)c.copy->src.addr,
                             src ? (src->written ? "drawn/uploaded" : "empty") : "no image", (unsigned long long)list_counter_);
                    if (!src || !dst || src == dst) break;
                    Begin();
                    EndRendering();
                    CopyImage(*src, c.copy->src_region, *dst, c.copy->dst_region, c.flags);
                    break;
                }
                case CmdType::CopyBufferToTexture: CopyBufferToTexture(c); break;
                case CmdType::CopyTextureToBuffer: CopyTextureToBuffer(c); break;
                case CmdType::Report: {
                    Begin();
                    Readback rb{0, c.dst_addr, 0, 0, 1, 0, 0};
                    rb.report = c.index;
                    rb.value = uint32_t(c.mask);
                    slots_[slot_].readbacks.push_back(rb);
                    break;
                }
                case CmdType::CopyBufferToBuffer:
                    if (IsWatchedTexture(c.dst_addr, c.size64) && watch_logs_++ < 40)
                        LOGI(kTag, "face texture diagnostics: buffer copy of %llu bytes @%llx -> @%llx (list %llu)",
                             (unsigned long long)c.size64, (unsigned long long)c.src_addr, (unsigned long long)c.dst_addr,
                             (unsigned long long)list_counter_);
                    if (c.size64 && GuestRangeValid(c.src_addr, c.size64) && GuestRangeValid(c.dst_addr, c.size64)) {
                        FinishCopies();  // earlier draws' data copied before it changes
                        memmove(reinterpret_cast<void*>(c.dst_addr), reinterpret_cast<const void*>(c.src_addr), c.size64);
                        MemoryWrittenInList(c.dst_addr, c.size64);
                        list_b2b_copies_++;
                    } else
                        LogOnce("b2b-range", "buffer-to-buffer copy outside known memory");
                    break;
                case CmdType::UpdateUniform: {
                    const std::span<const uint8_t> data = Items<uint8_t>(c);
                    if (!data.empty() && GuestRangeValid(c.dst_addr, data.size())) {
                        FinishCopies();
                        memcpy(reinterpret_cast<void*>(c.dst_addr), data.data(), data.size());
                        MemoryWrittenInList(c.dst_addr, data.size());  // cached copies may include the old bytes
                        list_updates_++;
                    }
                    break;
                }
                case CmdType::BindProgram: {
                    const auto* code = static_cast<const ShaderCode*>(c.obj.get());
                    if (program_binds_logged_.size() < 12 &&
                        program_binds_logged_.insert(c.index * 16 + (code ? code->stage + 1 : 0)).second)
                        LOGI(kTag, "program bind: stage bits 0x%x, program stage %d", c.index, code ? code->stage : -1);
                    for (int s = 0; s < 2; s++) {
                        if (!(c.index & (1 << s))) continue;
                        const ShaderCode* want = (code && code->stage == s) ? code : nullptr;
                        if (st_.program[s].get() == want) continue;  // no shared_ptr copy (atomic refcounts)
                        if (want) st_.program[s] = std::static_pointer_cast<const ShaderCode>(c.obj);
                        else st_.program[s] = nullptr;
                    }
                    break;
                }
                case CmdType::BindVertexAttribs:
                    {
                        const auto v = Items<VertexAttribObj>(c);
                        st_.attribs.assign(v.begin(), v.end());
                    }
                    break;
                case CmdType::BindVertexStreams:
                    {
                        const auto v = Items<VertexStreamObj>(c);
                        st_.streams.assign(v.begin(), v.end());
                    }
                    break;
                case CmdType::BindVertexBuffers: {
                    const auto v = Items<BufferRange>(c);
                    for (size_t i = 0; i < v.size(); i++)
                        if (c.index + i < 16) st_.vertex_buffers[c.index + i] = v[i];
                    break;
                }
                case CmdType::BindUniformBuffers: {
                    if (c.stage < 0 || c.stage > 1) break;  // only vertex / fragment
                    const auto v = Items<BufferRange>(c);
                    for (size_t i = 0; i < v.size(); i++) {
                        const size_t idx = size_t(c.index) + i;
                        if (idx < 18) st_.uniforms[c.stage][idx] = v[i];
                        LogUniformBind(c.stage, int(idx), v[i]);
                    }
                    break;
                }
                case CmdType::BindTextures: {
                    if (c.stage < 0 || c.stage > 1) break;
                    const auto v = Items<BoundTexture>(c);
                    for (size_t i = 0; i < v.size(); i++)
                        if (c.index + i < 32) st_.textures[c.stage][c.index + i] = v[i];
                    break;
                }
                case CmdType::BindImages: {
                    if (c.stage < 0 || c.stage > 1) break;
                    const auto v = Items<TexRef>(c);
                    for (size_t i = 0; i < v.size(); i++) {
                        if (c.index + i >= 8) break;
                        st_.images[c.stage][c.index + i] = v[i];
                        if (image_binds_logged_ < 6 && v[i].valid) {
                            image_binds_logged_++;
                            LOGI(kTag, "image bound: stage %d slot %zu, %dx%dx%d format %d", c.stage, c.index + i,
                                 v[i].tex.width, v[i].tex.height, v[i].tex.depth, v[i].tex.format);
                        }
                    }
                    break;
                }
                case CmdType::BindBlend: {
                    const BlendStateObj b = One<BlendStateObj>(c);
                    if (b.target >= 0 && b.target < 8) st_.blend[b.target] = b;
                    break;
                }
                case CmdType::BindColor: st_.color = One<ColorStateObj>(c); break;
                case CmdType::BindChannelMask:
                    st_.channel = One<ChannelMaskStateObj>(c);
                    break;
                case CmdType::BindDepthStencil:
                    st_.depth = One<DepthStencilStateObj>(c);
                    break;
                case CmdType::BindPolygon: st_.polygon = One<PolygonStateObj>(c); break;
                case CmdType::BindMultisample:
                    st_.multisample = One<MultisampleStateObj>(c);
                    break;
                case CmdType::SetViewport:
                    memcpy(st_.viewport, c.f, sizeof(st_.viewport));
                    st_.viewport_set = true;
                    break;
                case CmdType::SetScissor:
                    memcpy(st_.scissor, c.f, sizeof(st_.scissor));
                    st_.scissor_set = true;
                    break;
                case CmdType::SetDepthRange:
                    st_.depth_range[0] = c.f[0];
                    st_.depth_range[1] = c.f[1];
                    break;
                case CmdType::SetSamplerPool:
                    if (st_.sampler_pool != c.src_addr) handle_memo_list_ = ~0ull;  // memo: other pool's samplers
                    st_.sampler_pool = c.src_addr;
                    break;
                case CmdType::SetPolygonOffset:
                    st_.poly_offset[0] = c.f[0];
                    st_.poly_offset[1] = c.f[1];
                    st_.poly_offset[2] = c.f[2];
                    break;
                case CmdType::SetAlphaRef: st_.alpha_ref = c.f[0]; break;
                case CmdType::SetBlendColor: memcpy(st_.blend_color, c.f, sizeof(st_.blend_color)); break;
                case CmdType::SetStencil:
                    for (int face = 0; face < 2; face++) {
                        if (!(c.stage & (1 << face))) continue;
                        if (c.index == 0) st_.stencil_ref[face] = uint32_t(c.mask);
                        if (c.index == 1) st_.stencil_write[face] = uint32_t(c.mask);
                        if (c.index == 2) st_.stencil_compare[face] = uint32_t(c.mask);
                    }
                    break;
                case CmdType::Draw: Draw(c.draw); break;
                case CmdType::FenceSync: break;  // signalled by the queue once the list has run
            }
        }
    }

    // What a slow list spent its time on (stutters): counters at the start of the list.
    struct ListMarks {
        std::chrono::steady_clock::time_point t;
        double drain, wait, compile, translate, phase[7];
        uint64_t draws, geo_bytes, upload_bytes, pipelines, reuploads, uploads, flushes, waits, barriers, passes;
        ListWork work;
        uint64_t prehashed;
    };
    ListMarks Marks() const {
        ListMarks m{std::chrono::steady_clock::now(), drain_ms_, wait_ms_, compile_ms_, translate_ms_, {},
                    drawn_, geo_bytes_, upload_bytes_, uint64_t(new_pipelines_), reuploads_, uint64_t(uploads_),
                    uint64_t(flushes_), pipeline_waits_, barriers_, render_passes_};
        for (int i = 0; i < 7; i++) m.phase[i] = phase_ms_[i];
        m.work = lw_;
        m.prehashed = prehash_total_.load(std::memory_order_relaxed);
        return m;
    }
    int slow_lists_logged_ = 0;
    std::chrono::steady_clock::time_point slow_window_;
    void CheckSlowList(const ListMarks& a) {
        const ListMarks b = Marks();
        const double ms = std::chrono::duration<double, std::milli>(b.t - a.t).count();
        if (ms < 25) return;
        if (b.t - slow_window_ > std::chrono::seconds(10)) {
            slow_window_ = b.t;
            slow_lists_logged_ = 0;
        }
        if (slow_lists_logged_++ >= 8) return;
        LOGI(kTag, "slow list: %.1f ms, %llu draws, %llu passes, %llu barriers | waited %.1f ms for the recorder, %.1f ms "
             "for the GPU | %llu pipelines new (%.1f ms compiling, %llu draws waited) | %llu texture uploads (%llu "
             "re-uploads), %.2f MB geometry copied, %.2f MB streamed, %llu flushes",
             ms, (unsigned long long)(b.draws - a.draws), (unsigned long long)(b.passes - a.passes),
             (unsigned long long)(b.barriers - a.barriers), b.drain - a.drain, b.wait - a.wait,
             (unsigned long long)(b.pipelines - a.pipelines), b.compile - a.compile, (unsigned long long)(b.waits - a.waits),
             (unsigned long long)(b.uploads - a.uploads), (unsigned long long)(b.reuploads - a.reuploads),
             (b.geo_bytes - a.geo_bytes) / 1048576.0, (b.upload_bytes - a.upload_bytes) / 1048576.0,
             (unsigned long long)(b.flushes - a.flushes));
        // Where the render thread's time went in it: the draw phases (one draw in 8 timed, scaled), shader
        // translation, waits, and the rest (copies, clears, state, list overhead). The 10 s report resets the phase
        // totals: a list across it shows none.
        std::string ph;
        double in_draws = 0;
        for (int i = 0; i < 7; i++) {
            const double d = b.phase[i] - a.phase[i];
            if (d < 0) {
                ph.clear();
                in_draws = 0;
                break;
            }
            in_draws += d;
            char t[48];
            snprintf(t, sizeof(t), " %s %.1f", kPhaseNames[i], d);
            ph += t;
        }
        const double waits = (b.drain - a.drain) + (b.wait - a.wait);
        LOGI(kTag, "  slow list time (ms): draws ~%.1f (%s; shader translation %.1f of it), waiting %.1f, other ~%.1f",
             in_draws, ph.empty() ? " not measured" : ph.c_str() + 1, b.translate - a.translate, waits,
             std::max(0.0, ms - in_draws - waits));
        // The same list's heavy work, each timed in full (part of the draws or other above).
        const ListWork& x = a.work;
        const ListWork& y = b.work;
        LOGI(kTag, "  slow list work (ms): textures uploaded %.1f (BC conversion %.1f, %llu levels), change checks "
             "%.1f (%llu), new images %.1f (%llu) | geometry hashed on the render thread %.1f (%.1f MB; %.1f MB "
             "hashed ahead by helpers), copied %.1f (%.1f MB)",
             y.upload_ms - x.upload_ms, y.convert_ms - x.convert_ms,
             (unsigned long long)(y.convert_levels - x.convert_levels), y.check_ms - x.check_ms,
             (unsigned long long)(y.checks - x.checks), y.create_ms - x.create_ms,
             (unsigned long long)(y.creates - x.creates), y.hash_ms - x.hash_ms,
             (y.hash_bytes - x.hash_bytes) / 1048576.0, (b.prehashed - a.prehashed) / 1048576.0,
             y.copy_ms - x.copy_ms, (y.copy_bytes - x.copy_bytes) / 1048576.0);
    }

    void Execute(const CmdList& cmds) override {
        std::lock_guard<std::mutex> lk(m_);
        if (Lost()) return;  // RecoveringBackend restarts the renderer before the next list
        MsTimer timer(exec_ms_);
        const ListMarks marks = Marks();
        if (!EnsureDevice()) return;
        StartRecorder();
        ResetTransient();
        list_counter_++;
        // Each submitted list starts with no sampler pool until it binds one (its recording re-binds the pool its
        // command buffer had bound): sampler ids then resolve as before pools were tracked. Lists it calls
        // inherit its pool.
        st_.sampler_pool = 0;
        ApplyBgConversions();
        MaybeArmCapture();
        ApplyDirtyMarks();
        CheckWatchedTextures();
        if (!watched_copies_.empty()) CheckWatchedCopies();
        PollReadbacks();
        geo_token_list_ = ++geo_token_;
        geo_lo_ = UINTPTR_MAX;
        geo_hi_ = 0;
        StartPrehash();
        GeoCheckTick();
        split_from_draw_ = drawn_;
        splits_in_list_ = 0;
        ProfListStart();
        prof_frame_start_ = false;
        ExecuteCommands(cmds, 0);
        if (capture_active_) CaptureEndOfPass();
        if (recording_) WriteBackSmallTargets();
        if (recording_) {
            EndRendering();
            FlushLateDepth();
            FlushEarlyClears();
            ProfListEnd();
            slots_[slot_].partial = false;
            SubmitAndWait(VK_NULL_HANDLE, VK_NULL_HANDLE);
            recording_ = false;
        }
        if (persist_full_) {  // the recorder found the kept descriptor sets full: empty them (GPU idle)
            WaitGpuIdle();
            ResetPersistentSets();
            persist_full_ = false;
        }
        FinishCopies();  // the game may reuse the memory once the list is done
        if (capture_active_) FinishCapture();
        CheckSlowList(marks);
        last_list_draws_ = drawn_ - list_start_draws_;
        list_start_draws_ = drawn_;
    }

    // ======================================================================================================
    // frame capture (diagnostics): every image a frame renders, downscaled to RGBA8, saved to one file
    // ======================================================================================================
    struct CaptureItem {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory image_memory = VK_NULL_HANDLE;
        uint32_t w = 0, h = 0, src_w = 0, src_h = 0, nvn_format = 0, draws = 0, pass = 0, flags = 0, raw_bpp = 4;
        uint64_t fs_hash = 0;
    };
    // Video frames: the newest picture per texture storage address, uploaded at that texture's next use.
    struct PendingFrame {
        std::shared_ptr<const std::vector<uint8_t>> rgba;
        int w = 0, h = 0;
    };
    std::mutex frames_mutex_;
    std::unordered_map<uint64_t, PendingFrame> pending_frames_;
    std::atomic<int> pending_count_{0};
    uint64_t frames_set_ = 0, frames_uploaded_ = 0;  // statistics (frames_set_ under frames_mutex_)

    // Textures the CPU wrote through NVN (nvnTextureWriteTexels): checked at their next use. Thread-safe.
    // Addresses queued by any thread; the render thread applies them at the start of each list (the images
    // there are checked at their next use; addresses with no image yet need nothing: they upload when used).
    int watch_logs_ = 0;  // face texture diagnostics logged (render thread)
    std::mutex dirty_mutex_;
    std::vector<uint64_t> dirty_queue_;
    std::atomic<bool> dirty_pending_{false};
    static constexpr uint32_t kMaxCheckInterval = 16;
    void MarkTextureDirty(uint64_t addr) override {
        std::lock_guard<std::mutex> lk(dirty_mutex_);
        dirty_queue_.push_back(addr);
        dirty_pending_.store(true, std::memory_order_release);
    }
    void ApplyDirtyMarks() {
        if (!dirty_pending_.load(std::memory_order_acquire)) return;
        std::vector<uint64_t> q;
        {
            std::lock_guard<std::mutex> lk(dirty_mutex_);
            q.swap(dirty_queue_);
            dirty_pending_.store(false, std::memory_order_relaxed);
        }
        for (uint64_t a : q) {
            auto it = images_.find(a);
            if (it == images_.end()) continue;
            it->second.next_check_list = 0;
            it->second.check_interval = 1;
            it->second.checked_in_list = 0;
        }
    }

    void SetTextureFrame(uint64_t addr, std::shared_ptr<const std::vector<uint8_t>> rgba, int w, int h) override {
        std::lock_guard<std::mutex> lk(frames_mutex_);
        PendingFrame& f = pending_frames_[addr];
        if (!f.rgba) pending_count_++;
        f = {std::move(rgba), w, h};
        frames_set_++;
    }
    // Uploads the pending frame for `img` (render thread). True if there was one.
    bool TakeFrame(Image& img, const TexRef& t) {
        if (pending_count_.load(std::memory_order_relaxed) == 0) return false;
        PendingFrame f;
        {
            std::lock_guard<std::mutex> lk(frames_mutex_);
            auto it = pending_frames_.find(t.addr);
            if (it == pending_frames_.end() || !it->second.rgba) return false;
            f = std::move(it->second);
            pending_frames_.erase(it);
            pending_count_--;
        }
        const int w = std::min(f.w, img.width), h = std::min(f.h, img.height);
        const size_t row = size_t(f.w) * 4, n = row * size_t(h);
        Begin();
        EndRendering();
        if (StreamRemaining() < n + 1024) Flush();
        const VkDeviceSize off = StreamAlloc(n, 16);
        if (off == VK_WHOLE_SIZE) return false;
        memcpy(stream_ptr_ + off, f.rgba->data(), n);
        VkBufferImageCopy r{};
        r.bufferOffset = off;
        r.bufferRowLength = uint32_t(f.w);
        r.bufferImageHeight = uint32_t(h);
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.imageExtent = {uint32_t(w), uint32_t(h), 1};
        Transition(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        Rec([r, buf = stream_, image = img.image](VkCommandBuffer cb) {
            vkCmdCopyBufferToImage(cb, buf, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        });
        // The texture's game memory is not updated: keep the change detector from re-uploading it.
        img.uploaded = true;
        img.written = true;
        img.cpu_source = true;
        img.sample_hash = SampleHash(t);
        img.checked_in_list = list_counter_;
        frames_uploaded_++;
        {
            const uint64_t shown = presented_ - last_video_present_;  // presents since the previous video frame
            last_video_present_ = presented_;
            video_cadence_[std::min<uint64_t>(shown, 4)]++;
        }
        return true;
    }

    void RequestCapture(int delay_s) override {
        capture_request_ms_ = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch()).count() + int64_t(delay_s) * 1000;
    }
    void MaybeArmCapture() {
        if (capture_active_) return;
        const auto now = std::chrono::steady_clock::now();
        const int64_t req = capture_request_ms_.load();
        if (req && std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() >= req) {
            capture_request_ms_ = 0;
            capture_active_ = true;
            world_draws_logged_ = 0;
            capture_pass_ = 0;
            pass_written_.clear();
            pass_draws_ = 0;
            query_pass_.clear();
            capture_draws_logged_ = 0;
            geo_dumps_ = 0;
            map_geo_dumps_ = 0;
            if (!query_pool_) {  // requested captures had no pool: no per-draw sample counts
                VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
                qi.queryType = VK_QUERY_TYPE_OCCLUSION;
                qi.queryCount = kMaxQueries;
                vkCreateQueryPool(device_, &qi, nullptr, &query_pool_);
            }
            if (query_pool_) {
                Begin();
                EndRendering();
                vkCmdResetQueryPool(SyncCmd(), query_pool_, 0, kMaxQueries);
            }
            StartPassTimestamps();
            LOGI(kTag, "frame capture (requested): recording this frame's passes");
            return;
        }
        // Automatic captures only with Detailed diagnostic files on (L3 + R3 captures are always made).
        if (captures_done_ >= 6 || !dsr::GetRuntime().config.auto_capture || !dsr::GetRuntime().config.detailed_logs)
            return;
        if (!capture_clock_started_) {
            if (last_list_draws_ < 100) return;  // wait for real 3D frames
            capture_clock_started_ = true;
            next_capture_ = now + std::chrono::seconds(15);
            return;
        }
        if (now < next_capture_) return;
        next_capture_ = now + std::chrono::seconds(45);
        capture_active_ = true;
        world_draws_logged_ = 0;
        capture_pass_ = 0;
        if (!query_pool_) {
            VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            qi.queryType = VK_QUERY_TYPE_OCCLUSION;
            qi.queryCount = kMaxQueries;
            vkCreateQueryPool(device_, &qi, nullptr, &query_pool_);
        }
        if (query_pool_) {
            Begin();
            EndRendering();
            vkCmdResetQueryPool(SyncCmd(), query_pool_, 0, kMaxQueries);
        }
        query_pass_.clear();
        StartPassTimestamps();
        pass_written_.clear();
        pass_draws_ = 0;
        LOGI(kTag, "frame capture %d: recording this frame's passes", captures_done_ + 1);
    }
    void NoteWritten(Image* img) {
        if (!capture_active_ || !img) return;
        if (std::find(pass_written_.begin(), pass_written_.end(), img) == pass_written_.end()) pass_written_.push_back(img);
    }
    // GPU timestamps at pass boundaries during a capture: where the GPU's time goes.
    void StartPassTimestamps() {
        ts_count_ = 0;
        if (!ts_pool_) {
            VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qi.queryCount = kMaxTimestamps;
            if (vkCreateQueryPool(device_, &qi, nullptr, &ts_pool_) != VK_SUCCESS) ts_pool_ = VK_NULL_HANDLE;
        }
        if (!ts_pool_) return;
        Begin();
        EndRendering();
        vkCmdResetQueryPool(SyncCmd(), ts_pool_, 0, kMaxTimestamps);
        WriteTimestamp();
    }
    void WriteTimestamp() {
        if (!ts_pool_ || ts_count_ >= kMaxTimestamps) return;
        Begin();
        vkCmdWriteTimestamp(SyncCmd(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ts_pool_, ts_count_);
        ts_pass_[ts_count_] = capture_pass_;
        ts_count_++;
    }
    // ---- GPU time by pass: one frame every 10 s, in the regular log ---------------------------------------------
    // Timestamps at each render pass start, around the presentation work (enlarge, FXAA / FSR, sharp HUD) and at
    // the end of each list; read back a few frames later without waiting. An interval is labelled with the pass
    // that starts it (its targets) and includes the copies, clears and barriers before the next pass. Gaps
    // between submissions (GPU idle) are left out.
    static constexpr uint32_t kProfMax = 160;
    enum { kProfIdle, kProfRecording, kProfPending };
    VkQueryPool prof_pool_ = VK_NULL_HANDLE;
    int prof_state_ = kProfIdle;
    bool prof_failed_ = false;
    uint32_t prof_count_ = 0;
    std::string prof_label_[kProfMax];  // label of the interval starting at timestamp i ("": not counted)
    uint64_t prof_draws_[kProfMax] = {};
    uint64_t prof_presented_ = 0;
    bool prof_frame_start_ = false;  // no list since the last Present
    std::chrono::steady_clock::time_point prof_next_{};
    void ProfStamp(std::string label) {
        if (prof_state_ != kProfRecording || prof_count_ >= kProfMax) return;
        prof_label_[prof_count_] = std::move(label);
        prof_draws_[prof_count_] = drawn_;
        Rec([pool = prof_pool_, i = prof_count_](VkCommandBuffer cb) {
            vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, i);
        });
        prof_count_++;
    }
    // Start of a list (no pass open): starts a profile when one is due.
    void ProfListStart() {
        if (prof_state_ == kProfIdle) {
            const auto now = std::chrono::steady_clock::now();
            // Only from a frame's first list, so the whole frame is measured.
            if (!prof_frame_start_ || prof_failed_ || capture_active_ || last_list_draws_ < 100 || now < prof_next_) return;
            if (!prof_pool_) {
                if (!props_.limits.timestampComputeAndGraphics) {
                    prof_failed_ = true;
                    return;
                }
                VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
                qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
                qi.queryCount = kProfMax;
                if (vkCreateQueryPool(device_, &qi, nullptr, &prof_pool_) != VK_SUCCESS) {
                    prof_pool_ = VK_NULL_HANDLE;
                    prof_failed_ = true;
                    return;
                }
            }
            Begin();
            EndRendering();
            Rec([pool = prof_pool_](VkCommandBuffer cb) { vkCmdResetQueryPool(cb, pool, 0, kProfMax); });
            prof_count_ = 0;
            prof_state_ = kProfRecording;
        }
        if (prof_state_ == kProfRecording) {
            Begin();
            ProfStamp("between passes");
        }
    }
    void ProfListEnd() { ProfStamp(""); }  // after the list's last pass: the submission gap is not counted
    void ProfMark(const std::vector<Image*>& colors, Image* depth, uint32_t w, uint32_t h) {
        if (prof_state_ != kProfRecording) return;
        char label[96];
        const Image* c0 = nullptr;
        size_t n = 0;
        for (Image* c : colors)
            if (c) {
                if (!c0) c0 = c;
                n++;
            }
        if (c0)
            snprintf(label, sizeof(label), "%ux%u fmt %d%s%s", w, h, c0->nvn_format,
                     n > 1 ? (" x" + std::to_string(n)).c_str() : "", depth ? " +depth" : "");
        else if (depth)
            snprintf(label, sizeof(label), "depth only %ux%u%s", w, h, w == h ? " (shadow map)" : "");
        else
            snprintf(label, sizeof(label), "no targets %ux%u", w, h);
        ProfStamp(label);
    }
    // Present: the presentation work is its own interval; the profile ends with the frame.
    void ProfPresentStart() {
        ProfStamp("present: enlarge, FXAA / FSR, sharp HUD");  // after BeginCommands (Present's own buffer)
    }
    void ProfPresentEnd() {
        if (prof_state_ != kProfRecording) return;
        ProfStamp("");
        prof_state_ = kProfPending;
        prof_presented_ = presented_;
    }
    // A few frames later: reads the timestamps (no waiting) and logs the frame's GPU time by pass.
    void ProfCollect() {
        if (prof_state_ != kProfPending || presented_ < prof_presented_ + 3) return;
        std::vector<uint64_t> ts(prof_count_);
        const VkResult r = prof_count_ ? vkGetQueryPoolResults(device_, prof_pool_, 0, prof_count_, ts.size() * 8,
                                                               ts.data(), 8, VK_QUERY_RESULT_64_BIT)
                                       : VK_ERROR_UNKNOWN;
        if (r == VK_NOT_READY && presented_ < prof_presented_ + 30) return;
        prof_state_ = kProfIdle;
        prof_next_ = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        if (r != VK_SUCCESS) return;
        struct Agg {
            double ms = 0;
            uint32_t passes = 0;
            uint64_t draws = 0;
        };
        std::map<std::string, Agg> by;
        double total = 0;
        uint32_t passes = 0;
        for (uint32_t i = 0; i + 1 < prof_count_; i++) {
            if (prof_label_[i].empty() || ts[i + 1] < ts[i]) continue;
            const double ms = double(ts[i + 1] - ts[i]) * props_.limits.timestampPeriod / 1e6;
            Agg& a = by[prof_label_[i]];
            a.ms += ms;
            a.passes++;
            a.draws += prof_draws_[i + 1] - prof_draws_[i];
            total += ms;
            if (prof_label_[i] != "between passes") passes++;
        }
        std::vector<std::pair<double, std::string>> v;
        for (auto& [label, a] : by) {
            char d[200];
            snprintf(d, sizeof(d), " %s: %.2f ms (%u%s, %llu draws);", label.c_str(), a.ms, a.passes,
                     label == "between passes" ? " gaps" : a.passes == 1 ? " pass" : " passes",
                     (unsigned long long)a.draws);
            v.push_back({a.ms, d});
        }
        std::sort(v.rbegin(), v.rend());
        std::string line;
        for (size_t i = 0; i < v.size() && i < 14; i++) line += v[i].second;
        LOGI(kTag, "GPU time by pass (one frame: %.1f ms, %u passes%s):%s", total, passes,
             prof_count_ >= kProfMax ? ", cut short" : "", line.c_str());
    }

    void CaptureEndOfPass() {
        WriteTimestamp();
        if (!pass_written_.empty())
            LOGI(kTag, "capture pass %u: %u draws, last fs %016llx (code @%llx, vs @%llx), last textures:%s", capture_pass_,
                 pass_draws_, (unsigned long long)pass_fs_hash_, (unsigned long long)pass_fs_addr_,
                 (unsigned long long)pass_vs_addr_, pass_tex_desc_.empty() ? " none" : pass_tex_desc_.c_str());
        if (!pass_written_.empty() && !pass_state_desc_.empty())
            LOGI(kTag, "capture pass %u state: %s", capture_pass_, pass_state_desc_.c_str());
        pass_state_desc_.clear();
        if (!pass_written_.empty() && !pass_ubo_desc_.empty())
            for (size_t at = 0; at < pass_ubo_desc_.size(); at += 2800)
                LOGI(kTag, "capture pass %u constants%s:%s", capture_pass_, at ? " (cont.)" : "",
                     pass_ubo_desc_.substr(at, 2800).c_str());
        pass_ubo_desc_.clear();
        for (Image* img : pass_written_) CaptureImage(*img);
        pass_written_.clear();
        pass_draws_ = 0;
        capture_pass_++;
    }
    void CaptureImage(Image& img) {
        if (capture_items_.size() >= 120) return;
        CaptureItem it;
        it.src_w = uint32_t(img.width);
        it.src_h = uint32_t(img.height);
        it.nvn_format = uint32_t(img.nvn_format);
        it.draws = pass_draws_;
        it.pass = capture_pass_;
        it.fs_hash = pass_fs_hash_;
        const bool depth = IsDepthFormat(img.nvn_format);
        // Raw copies (full size, layer 0, mip 0): depth (as the driver stores it, float on Adreno) and float
        // colour formats, whose values an 8-bit blit would clamp (negatives, HDR).
        uint32_t raw_bpp = 0;
        switch (img.vk_format) {
            case VK_FORMAT_R16_SFLOAT: raw_bpp = 2; break;
            case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_B10G11R11_UFLOAT_PACK32: raw_bpp = 4; break;
            case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_SFLOAT: raw_bpp = 8; break;
            case VK_FORMAT_R32G32B32A32_SFLOAT: raw_bpp = 16; break;
            case VK_FORMAT_R8G8B8A8_UNORM:  // small ones (light probes, cube maps): raw, all layers
                if (it.src_w * it.src_h <= 64u * 64u) raw_bpp = 4;
                break;
            default: break;
        }
        if (depth) raw_bpp = HasDepth(img.nvn_format) ? 4 : 0;
        // Depth up to 2048x2048 (shadow maps, 16 MB raw), the rest up to the screen size.
        const uint32_t max_px = depth ? 2048u * 2048u : 1280u * 720u;
        if (raw_bpp && img.type == VK_IMAGE_TYPE_2D && it.src_w * it.src_h <= max_px) {
            // Array images: up to 4 layers, stacked vertically (flag 16).
            const uint32_t layers = uint32_t(std::min(6, std::max(1, img.layers)));
            it.w = it.src_w;
            it.h = it.src_h * layers;
            it.flags = (depth ? 4u : 8u) | (layers > 1 ? 16u : 0u) | (uint32_t(img.vk_format) << 8);
            it.raw_bpp = raw_bpp;
            VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bci.size = VkDeviceSize(it.w) * it.h * raw_bpp;
            bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            if (vkCreateBuffer(device_, &bci, nullptr, &it.buffer) != VK_SUCCESS) return;
            VkMemoryRequirements req;
            vkGetBufferMemoryRequirements(device_, it.buffer, &req);
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            ai.allocationSize = req.size;
            ai.memoryTypeIndex = FindMemory(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            vkAllocateMemory(device_, &ai, nullptr, &it.memory);
            vkBindBufferMemory(device_, it.buffer, it.memory, 0);
            Begin();
            EndRendering();
            const VkImageLayout restore = img.layout;
            Transition(img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkBufferImageCopy c{};
            c.imageSubresource = {depth ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT) : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT), 0, 0, layers};
            c.imageExtent = {it.w, it.src_h, 1};
            vkCmdCopyImageToBuffer(SyncCmd(), img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, it.buffer, 1, &c);
            if (restore != VK_IMAGE_LAYOUT_UNDEFINED) Transition(img, restore);
            capture_items_.push_back(it);
            return;
        }
        if (depth || !(img.features & VK_FORMAT_FEATURE_BLIT_SRC_BIT) || img.type == VK_IMAGE_TYPE_3D) {
            it.flags = 1;  // not captured (depth or unblittable): metadata only
            capture_items_.push_back(it);
            return;
        }
        uint32_t w = it.src_w, h = it.src_h;
        while (w > 480) {
            w = (w + 1) / 2;
            h = (h + 1) / 2;
        }
        w = std::max(1u, w);
        h = std::max(1u, h);
        it.w = w;
        it.h = h;
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = VK_FORMAT_R8G8B8A8_UNORM;
        ci.extent = {w, h, 1};
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (vkCreateImage(device_, &ci, nullptr, &it.image) != VK_SUCCESS) return;
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(device_, it.image, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = FindMemory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (vkAllocateMemory(device_, &ai, nullptr, &it.image_memory) != VK_SUCCESS) {
            vkDestroyImage(device_, it.image, nullptr);
            return;
        }
        vkBindImageMemory(device_, it.image, it.image_memory, 0);
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = VkDeviceSize(w) * h * 4;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        vkCreateBuffer(device_, &bci, nullptr, &it.buffer);
        vkGetBufferMemoryRequirements(device_, it.buffer, &req);
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = FindMemory(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        vkAllocateMemory(device_, &ai, nullptr, &it.memory);
        vkBindBufferMemory(device_, it.buffer, it.memory, 0);

        Begin();
        EndRendering();
        const VkImageLayout restore = img.layout;
        Transition(img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        RawBarrier(it.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit b{};
        b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        b.srcOffsets[1] = {int32_t(it.src_w), int32_t(img.type == VK_IMAGE_TYPE_1D ? 1 : it.src_h), 1};
        b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        b.dstOffsets[1] = {int32_t(w), int32_t(h), 1};
        const bool linear = img.features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        vkCmdBlitImage(SyncCmd(), img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, it.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &b, linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
        RawBarrier(it.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy c{};
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.imageExtent = {w, h, 1};
        vkCmdCopyImageToBuffer(SyncCmd(), it.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, it.buffer, 1, &c);
        if (restore != VK_IMAGE_LAYOUT_UNDEFINED) Transition(img, restore);
        capture_items_.push_back(it);
    }
    void FinishCapture() {
        capture_draws_logged_ = 0;
        geo_dumps_ = 0;
        map_geo_dumps_ = 0;
        WaitGpuIdle();  // the readback buffers are written by the submission that just went out
        capture_active_ = false;
        if (ts_pool_ && ts_count_ > 1) {
            std::vector<uint64_t> ts(ts_count_);
            if (vkGetQueryPoolResults(device_, ts_pool_, 0, ts_count_, ts.size() * 8, ts.data(), 8,
                                      VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
                const double ns = props_.limits.timestampPeriod;
                std::string line;
                double total = 0;
                for (uint32_t i = 1; i < ts_count_; i++) {
                    const double ms = double(ts[i] - ts[i - 1]) * ns / 1e6;
                    total += ms;
                    if (ms < 0.05) continue;
                    char d[48];
                    snprintf(d, sizeof(d), " p%u:%.2f", ts_pass_[i], ms);
                    line += d;
                }
                LOGI(kTag, "capture %d GPU ms per pass (total %.1f ms):%s", captures_done_ + 1, total, line.c_str());
            }
        }
        captures_done_++;
        if (query_pool_ && !query_pass_.empty()) {
            std::vector<uint64_t> res(query_pass_.size());
            if (vkGetQueryPoolResults(device_, query_pool_, 0, uint32_t(res.size()), res.size() * 8, res.data(), 8,
                                      VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
                std::map<uint32_t, std::pair<uint64_t, uint32_t>> per_pass;  // samples, draws
                for (size_t q = 0; q < res.size(); q++) {
                    per_pass[query_pass_[q]].first += res[q];
                    per_pass[query_pass_[q]].second++;
                }
                std::string line;
                for (auto& [pass, v] : per_pass) {
                    char d[64];
                    snprintf(d, sizeof(d), " p%u:%llu/%u", pass, (unsigned long long)v.first, v.second);
                    line += d;
                }
                LOGI(kTag, "capture %d samples passed per pass (samples/draws):%s", captures_done_, line.c_str());
                // Per draw, for passes of few draws (single objects): did it cover any pixels?
                std::string per_draw;
                for (size_t q = 0; q < res.size(); q++) {
                    if (per_pass[query_pass_[q]].second > 4) continue;
                    char d[48];
                    snprintf(d, sizeof(d), " q%zu(p%u):%llu", q, query_pass_[q], (unsigned long long)res[q]);
                    per_draw += d;
                }
                for (size_t at = 0; at < per_draw.size(); at += 2800)
                    LOGI(kTag, "capture %d samples per draw (passes of up to 4 draws)%s:%s", captures_done_,
                         at ? " (cont.)" : "", per_draw.substr(at, 2800).c_str());
            }
        }
        char name[64];
        time_t now = time(nullptr);
        tm t;
        localtime_r(&now, &t);
        strftime(name, sizeof(name), "dsr_frame_%Y%m%d_%H%M%S.bin", &t);
        const int fd = dsr::platform::CreateUserFile(name, "application/octet-stream");
        size_t bytes = 0;
        for (CaptureItem& it : capture_items_) {
            struct Header {
                char magic[4];
                uint32_t w, h, src_w, src_h, nvn_format, draws, pass, flags;
                uint64_t fs_hash;
            } hd{{'D', 'F', 'R', 'M'}, it.w, it.h, it.src_w, it.src_h, it.nvn_format, it.draws, it.pass, it.flags, it.fs_hash};
            void* px = nullptr;
            const size_t n = size_t(it.w) * it.h * it.raw_bpp;
            if (it.memory && n) vkMapMemory(device_, it.memory, 0, n, 0, &px);
            if (!px) {
                hd.w = hd.h = 0;
                hd.flags |= 2;
            }
            if (fd >= 0) {
                bytes += size_t(write(fd, &hd, sizeof(hd)));
                if (px) bytes += size_t(write(fd, px, n));
            }
            if (px) vkUnmapMemory(device_, it.memory);
            if (it.buffer) vkDestroyBuffer(device_, it.buffer, nullptr);
            if (it.memory) vkFreeMemory(device_, it.memory, nullptr);
            if (it.image) vkDestroyImage(device_, it.image, nullptr);
            if (it.image_memory) vkFreeMemory(device_, it.image_memory, nullptr);
        }
        if (fd >= 0) close(fd);
        LOGI(kTag, "frame capture %d: %zu images, %zu bytes -> Download/DSRNative/logs/%s", captures_done_,
             capture_items_.size(), bytes, fd >= 0 ? name : "(could not create file)");
        capture_items_.clear();
    }

    void Present(const TexRef& tex) override {
        std::lock_guard<std::mutex> lk(m_);
        if (Lost() || !EnsureDevice()) return;
        hud_menu_seen_ = false;
        marker_follow_ = 99;
        depth_pass_ord_.clear();
        depth_pass_seg_.clear();
        present_count_++;
        frame_world_draws_ = 0;
        hud_prev_group_ = -1;
        hud_prev_vs_ = 0;
        hud_bc_age_ = 99;
        FinishUploads();
        ReportDraws();
        ProfCollect();
        occ_frame_++;
        if (occ_still_ < 1000000) occ_still_++;  // OccCamera sets it back to 0 when the camera moves
        // skip_hidden: keys of draws the game no longer issues (streamed geometry gets new addresses) go.
        if (occ_state_.size() > 12000 && (occ_frame_ & 127) == 0)
            for (auto it = occ_state_.begin(); it != occ_state_.end();) {
                if (it->second.last_seen + 600 < occ_frame_) it = occ_state_.erase(it);
                else ++it;
            }
        // The frame rate cap changed while the game runs (settings menu): tell the display.
        if (window_ && swapchain_ && window_fps_ && window_fps_ != dsr::FixedFps(dsr::GetRuntime().config))
            SetWindowFrameRate();
        Image* src = tex.valid ? FindImage(tex) : nullptr;
        if (src && !(src->written && !IsDepthFormat(src->nvn_format))) src = nullptr;
        // sharp_hud: the frame shown is the sharp image (the HUD drawn into it, or at least the frame enlarged into
        // it), every frame, so the swapchain keeps one size.
        Image* sharp = nullptr;
        if (src) {
            src->presented = true;
            if (!adaptive_low_ && sharp_w_ && src->width == sharp_rw_ && src->height == sharp_rh_) sharp = SharpImage(*src);
        }
        Image* const game_frame = src;
        if (sharp) src = sharp;  // its size decides the swapchain's
        // The swapchain is sized for the game's frame (see EnsureSwapchain): a frame of another size remakes it.
        // With adaptive_output the swapchain only grows: the output image shrinking and growing again (the levels, see
        // AdaptiveOutputUpdate) is scaled to it by the blit below, so no step remakes the swapchain (a hitch).
        if (src && (dsr::GetRuntime().config.compositor_scaling || dsr::GetRuntime().config.adaptive_output) &&
            (src->width != frame_w_ || src->height != frame_h_) &&
            (!dsr::GetRuntime().config.adaptive_output || frame_w_ == 0 || src->width > frame_w_ ||
             src->height > frame_h_)) {
            frame_w_ = src->width;
            frame_h_ = src->height;
            if (swapchain_) swapchain_dirty_ = true;
        }
        if (swapchain_ && WantFifoHold() != fifo_switched_) swapchain_dirty_ = true;  // the 30 cap was set or lifted
        if (swapchain_) UpdatePacingMode();
        if (!EnsureSwapchain()) return;
        // Acquire, copy and present run on the recorder after this frame's commands; the render thread goes on.
        BeginCommands();
        ProfPresentStart();
        // sharp_hud: a frame whose HUD did not go into its sharp image (none drawn, or dropped) is enlarged into it
        // now (recorded here: the command buffer above is where this frame's presentation goes).
        if (sharp && !SharpActive(*game_frame)) SharpEnlarge(*game_frame, *sharp);
        SharpFrameEnd();
        PresentJob pj;
        if (src) {
            Transition(*src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            pj.src = src->image;
            pj.sw = src->width;
            pj.sh = src->height;
            if (!logged_first_image_) {
                logged_first_image_ = true;
                LOGI(kTag, "showing the game's frame: %dx%d (format %d)", pj.sw, pj.sh, src->nvn_format);
            }
            if (game_frame && (game_frame->width != last_game_w_ || game_frame->height != last_game_h_)) {
                if (last_game_w_)
                    LOGI(kTag, "game frame size: %dx%d -> %dx%d", last_game_w_, last_game_h_, game_frame->width,
                         game_frame->height);
                last_game_w_ = game_frame->width;
                last_game_h_ = game_frame->height;
            }
        }
        barriers_ += 2;
        ProfPresentEnd();
        prof_frame_start_ = true;
        Slot& sl = slots_[slot_];
        sl.partial = false;
        sl.ts_written = sl.ts != VK_NULL_HANDLE;
        sl.draws = drawn_ - slot_draw_mark_;
        slot_draw_mark_ = drawn_;
        sl.pending = true;
        sl.submits_queued++;
        sl.seq = ++submit_seq_;
        pj.seq = sl.seq;
        pj.frame_start = note_frame_start_;
        pj.frame_slot = note_frame_slot_;
        pj.game_present = note_game_present_;
        pj.render_present = SteadyNs();
        Rec([this, i = slot_, pj](VkCommandBuffer) { PresentSlot(i, pj); });
        Publish();
        NextSlot();
        AdaptiveOutputUpdate();
        if (++presented_ == 1) {
            LOGI(kTag, "first frame on screen");
            if (const char* notice = PendingNotice().exchange(nullptr, std::memory_order_acq_rel))
                dsr::platform::ShowNotice(notice);
        }
        SplitAutoCheck();
        dsr::platform::CountFrameShown();
        // settings test_gpu_lost: act as if the GPU had been lost, every that many seconds (tests the recovery).
        if (const int every = dsr::GetRuntime().config.test_gpu_lost; every > 0) {
            const auto now = std::chrono::steady_clock::now();
            if (presented_ == 1) test_lost_start_ = now;
            else if (now - test_lost_start_ >= std::chrono::seconds(every) && !Lost()) {
                LOGW(kTag, "test_gpu_lost: acting as if the GPU had been lost (%d s after this renderer's first frame)",
                     every);
                lost_.store(kLostTest, std::memory_order_release);
            }
        }
    }

    // ======================================================================================================
    // GPU loss (VK_ERROR_DEVICE_LOST): the driver gave up on the device (a GPU fault or a job it killed), after
    // which nothing submitted runs any more and the screen stops updating while the game goes on (sound plays). A
    // Mali-G68 log: lost after 30 minutes of play, the frame froze for good. The renderer then restarts: this
    // backend stops its threads, frees its GPU objects and its device (Abandon), and a new one (RecoveringBackend
    // below) takes over from the next list, loading textures and geometry from game memory again. What only the GPU
    // held (render targets) is lost: a frame or two may look wrong.
    // ======================================================================================================
    static constexpr int kLostDriver = 1, kLostHung = 2, kLostTest = 3, kLostSilent = 4;
    bool Lost() const { return lost_.load(std::memory_order_acquire) != 0; }
    int LostReason() const { return lost_.load(std::memory_order_acquire); }
    bool InitFailed() {
        std::lock_guard<std::mutex> lk(m_);
        return init_failed_ && !device_;
    }
    // The bound state of the game's command stream (persists across command lists): carried to the new backend.
    DrawState TakeState() {
        std::lock_guard<std::mutex> lk(m_);
        return st_;
    }
    void AdoptState(const DrawState& st) {
        std::lock_guard<std::mutex> lk(m_);
        st_ = st;
    }
    void SetGeneration(int g) { generation_ = g; }
    // The small tables the game fills once with a buffer -> texture copy (the brightness ramp the final pass
    // reads) exist only on the GPU: rebuilt from the game's memory after a recovery they were empty, and every
    // pixel of the picture came out black from then on (Thor 16:04 test, Galaxy A15 Mali-G57 log). The new
    // renderer gets the copies, marked changed: its first list repeats them from their sources.
    void HandOverTableCopies(VulkanBackend* n) {
        std::lock_guard<std::mutex> lk(m_);
        for (WatchedCopy w : watched_copies_) {
            w.hash = 0;
            n->watched_copies_.push_back(w);
        }
        if (!watched_copies_.empty())
            LOGI(kTag, "GPU recovery: %zu table copies (the brightness ramp) are repeated by the new renderer",
                 watched_copies_.size());
    }

    // Stops this backend for good and gives back its GPU objects, device and window surface (render thread; the
    // window can then take a new surface). Workers that might still be inside a driver call after a few seconds:
    // nothing is destroyed (leaked rather than freed under a running call), only logged.
    void Abandon() {
        std::lock_guard<std::mutex> lk(m_);
        const auto t0 = std::chrono::steady_clock::now();
        const int reason = LostReason();
        auto wait_for = [&](auto&& done, int ms) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
            for (int i = 0; !done(); i++) {
                if (std::chrono::steady_clock::now() > until) return false;
                if ((i & 255) == 255) std::this_thread::sleep_for(std::chrono::microseconds(200));
                else std::this_thread::yield();
            }
            return true;
        };
        bool idle = true;
        // The recorder finishes what it was given (on a lost device the driver calls fail at once).
        if (rec_started_) {
            EmitPendingCopies();
            Publish();
            idle &= wait_for([&] {
                return rec_queued_.load(std::memory_order_acquire) == 0 && !rec_busy_.load(std::memory_order_acquire);
            }, 3000);
        }
        if (copy_started_) {
            EmitPendingCopies();
            idle &= wait_for([&] { return copy_batches_done_.load(std::memory_order_acquire) >= copy_batches_queued_; },
                             2000);
        }
        // Pipeline compilers: queued jobs are dropped, running ones finish.
        std::vector<std::shared_ptr<PipelineJob>> running;
        {
            std::lock_guard<std::mutex> clk(compile_mutex_);
            std::unordered_set<PipelineJob*> queued;
            for (auto& j : compile_queue_) queued.insert(j.get());
            compile_queue_.clear();
            xlate_queue_.clear();
            for (auto& [h, e] : compiling_)
                if (!queued.count(e.second.get())) running.push_back(e.second);
        }
        idle &= wait_for([&] {
            for (auto& j : running)
                if (!j->done.load(std::memory_order_acquire)) return false;
            return true;
        }, 5000);
        idle &= wait_for([&] { return !cache_saving_.load(); }, 3000);
        // Hashing workers (CPU only): no more jobs.
        prehash_next_.store(kNoMoreJobs);
        idle &= wait_for([&] { return prehash_active_.load() == 0; }, 2000);
        idle &= wait_for([&] { return geo_check_state_.load() != 2; }, 2000);  // a full check reads geo_ptr_
        // Every worker thread leaves its loop.
        quit_.store(true, std::memory_order_release);
        for (auto [mu, cv] : {std::pair{&rec_mutex_, &rec_cv_}, std::pair{&compile_mutex_, &compile_cv_},
                              std::pair{&bg_mutex_, &bg_cv_}, std::pair{&prehash_mutex_, &prehash_cv_},
                              std::pair{&copy_mutex_, &copy_cv_}, std::pair{&geo_check_mutex_, &geo_check_cv_}}) {
            std::lock_guard<std::mutex> wlk(*mu);
            cv->notify_all();
        }
        {
            std::lock_guard<std::mutex> blk(bg_mutex_);
            bg_queue_.clear();
            bg_done_.clear();
        }
        if (!device_) {
            LOGI(kTag, "GPU recovery: renderer %d had no device", generation_);
            return;
        }
        if (!idle) {
            LOGW(kTag, "GPU recovery: renderer %d still had a worker inside the driver after a few seconds: its GPU "
                       "objects are left as they are", generation_);
            return;
        }
        // A test (the device works): let the GPU finish first, as after a real loss nothing runs any more.
        if (reason == kLostTest) vkQueueWaitIdle(queue_);
        // The game may wait for values its lists write (semaphores, counters): written now, from the CPU. What the
        // GPU would have read back is not written (garbage after a loss).
        for (Slot& sl : slots_) {
            DeliverReadbacks(sl);
            sl.pending = false;
        }
        const size_t freed = ReleaseGpu();
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        LOGI(kTag, "GPU recovery: renderer %d stopped and freed (%zu MB of GPU images) in %.0f ms", generation_,
             freed >> 20, ms);
    }

private:
    std::atomic<int> lost_{0};
    std::atomic<bool> quit_{false};  // Abandon: worker threads leave their loops
    int generation_ = 1;             // renderers so far (1 + recoveries)
    std::chrono::steady_clock::time_point test_lost_start_{};
    // A Vulkan result that says the device is gone: noted (once logged), the backend is restarted at the next list.
    void NoteLost(VkResult r, const char* where) {
        if (r != VK_ERROR_DEVICE_LOST) return;
        int expected = 0;
        if (lost_.compare_exchange_strong(expected, kLostDriver))
            LOGW(kTag, "the GPU device was lost (%s): the renderer will restart", where);
    }
    // Destroys every Vulkan object, the device, the surface and the instance (Abandon). Returns the bytes of image
    // memory freed (an estimate from their sizes).
    size_t ReleaseGpu() {
        const VkDevice d = device_;
        size_t bytes = 0;
        auto kill_image = [&](Image& img) {
            for (auto& [k, v] : img.views)
                if (v) vkDestroyImageView(d, v, nullptr);
            if (img.image) vkDestroyImage(d, img.image, nullptr);
            if (img.memory) {
                vkFreeMemory(d, img.memory, nullptr);
                bytes += size_t(img.width) * size_t(img.height) * size_t(std::max(1, img.depth)) *
                         size_t(std::max(1, img.layers)) * 4;
            }
            img = Image{};
        };
        TouchReleaseAll();
        if (swapchain_) vkDestroySwapchainKHR(d, swapchain_, nullptr);
        swapchain_ = VK_NULL_HANDLE;
        sc_images_.clear();
        for (auto& [a, img] : images_) kill_image(img);
        for (auto& [k, p] : parked_) kill_image(p.img);
        for (auto& [k, e] : sharp_imgs_) kill_image(e.img);
        kill_image(post_fxaa_img_);
        kill_image(post_fsr_tmp_);
        for (Retired& r : retired_) {
            for (VkImageView v : r.views) vkDestroyImageView(d, v, nullptr);
            if (r.image) vkDestroyImage(d, r.image, nullptr);
            if (r.memory) vkFreeMemory(d, r.memory, nullptr);
        }
        for (CaptureItem& it : capture_items_) {
            if (it.buffer) vkDestroyBuffer(d, it.buffer, nullptr);
            if (it.memory) vkFreeMemory(d, it.memory, nullptr);
            if (it.image) vkDestroyImage(d, it.image, nullptr);
            if (it.image_memory) vkFreeMemory(d, it.image_memory, nullptr);
        }
        {
            std::lock_guard<std::mutex> flk(fb_mutex_);
            for (auto& [k, fb] : fb_cache_)
                if (fb) vkDestroyFramebuffer(d, fb, nullptr);
            fb_cache_.clear();
        }
        if (progress_buf_) vkDestroyBuffer(d, progress_buf_, nullptr);
        if (progress_mem_) vkFreeMemory(d, progress_mem_, nullptr);
        progress_buf_ = VK_NULL_HANDLE;
        progress_mem_ = VK_NULL_HANDLE;
        progress_ptr_ = nullptr;
        for (Slot& sl : slots_) {
            for (VkFramebuffer fb : sl.framebuffers)
                if (fb) vkDestroyFramebuffer(d, fb, nullptr);
            for (VkDescriptorPool p : sl.extra_pools)
                if (p) vkDestroyDescriptorPool(d, p, nullptr);
            if (sl.pool) vkDestroyDescriptorPool(d, sl.pool, nullptr);
            if (sl.fence) vkDestroyFence(d, sl.fence, nullptr);
            if (sl.ts) vkDestroyQueryPool(d, sl.ts, nullptr);
            if (sl.occ) vkDestroyQueryPool(d, sl.occ, nullptr);
            if (sl.stream) vkDestroyBuffer(d, sl.stream, nullptr);
            if (sl.mem) vkFreeMemory(d, sl.mem, nullptr);
            sl.framebuffers.clear();
            sl.extra_pools.clear();
            sl.pool = VK_NULL_HANDLE;
            sl.fence = VK_NULL_HANDLE;
            sl.ts = sl.occ = VK_NULL_HANDLE;
            sl.stream = VK_NULL_HANDLE;
            sl.mem = VK_NULL_HANDLE;
            sl.ptr = nullptr;
            sl.readbacks.clear();
        }
        stream_ = VK_NULL_HANDLE;  // a slot's
        stream_memory_ = VK_NULL_HANDLE;
        stream_ptr_ = nullptr;
        desc_pool_ = VK_NULL_HANDLE;
        if (geo_buf_) vkDestroyBuffer(d, geo_buf_, nullptr);
        if (geo_mem_) vkFreeMemory(d, geo_mem_, nullptr);
        geo_buf_ = VK_NULL_HANDLE;
        geo_mem_ = VK_NULL_HANDLE;
        geo_ptr_ = nullptr;
        if (pcheck_buf_) vkDestroyBuffer(d, pcheck_buf_, nullptr);
        if (pcheck_mem_) vkFreeMemory(d, pcheck_mem_, nullptr);
        if (persist_pool_) vkDestroyDescriptorPool(d, persist_pool_, nullptr);
        for (VkQueryPool q : {query_pool_, ts_pool_, prof_pool_})
            if (q) vkDestroyQueryPool(d, q, nullptr);
        for (auto& [k, pl] : pipelines_)
            if (pl) vkDestroyPipeline(d, pl, nullptr);
        for (auto& [h, e] : compiling_)  // finished in the background, not yet taken into pipelines_
            if (e.second->done.load(std::memory_order_acquire) && e.second->pipeline)
                vkDestroyPipeline(d, e.second->pipeline, nullptr);
        for (const PostPipe& pp : post_pipes_)
            if (pp.pipe) vkDestroyPipeline(d, pp.pipe, nullptr);  // its render pass is in render_passes_cache_
        {
            std::lock_guard<std::mutex> rlk(rp_mutex_);
            for (auto& [k, rp] : render_passes_cache_)
                if (rp) vkDestroyRenderPass(d, rp, nullptr);
            render_passes_cache_.clear();
        }
        for (auto& [k, l] : pipeline_layouts_)
            if (l) vkDestroyPipelineLayout(d, l, nullptr);
        for (auto& [k, l] : set_layouts_)
            if (l) vkDestroyDescriptorSetLayout(d, l, nullptr);
        if (post_layout_) vkDestroyPipelineLayout(d, post_layout_, nullptr);
        if (post_set_layout_) vkDestroyDescriptorSetLayout(d, post_set_layout_, nullptr);
        for (auto& [k, sh] : shaders_)
            if (sh.module) vkDestroyShaderModule(d, sh.module, nullptr);
        for (VkShaderModule m : {post_vs_, post_fsr_vs_})
            if (m) vkDestroyShaderModule(d, m, nullptr);
        for (VkShaderModule m : post_fs_)
            if (m) vkDestroyShaderModule(d, m, nullptr);
        for (auto& [k, smp] : samplers_)
            if (smp) vkDestroySampler(d, smp, nullptr);
        if (post_sampler_) vkDestroySampler(d, post_sampler_, nullptr);
        if (pipeline_cache_) vkDestroyPipelineCache(d, pipeline_cache_, nullptr);
        for (VkSemaphore sem : {acquire_sem_, render_sem_})
            if (sem) vkDestroySemaphore(d, sem, nullptr);
        if (pool_) vkDestroyCommandPool(d, pool_, nullptr);  // and its command buffers
        vkDestroyDevice(d, nullptr);
        device_ = VK_NULL_HANDLE;
        if (surface_) vkDestroySurfaceKHR(instance_, surface_, nullptr);
        surface_ = VK_NULL_HANDLE;
        if (instance_) vkDestroyInstance(instance_, nullptr);
        instance_ = VK_NULL_HANDLE;
        // CPU-side caches: their memory back (this object is kept, with its stopped threads, but holds little).
        images_ = {};
        ImageCacheClear();
        parked_ = {};
        sharp_imgs_ = {};
        retired_ = {};
        capture_items_ = {};
        fallbacks_ = {};
        small_rts_ = {};
        pipelines_ = {};
        compiling_ = {};
        post_pipes_ = {};
        pipeline_layouts_ = {};
        set_layouts_ = {};
        set_layouts_fast_ = {};
        shaders_ = {};
        samplers_ = {};
        etc_cache_ = {};
        etc_order_ = {};
        etc_cache_bytes_ = 0;
        {
            std::lock_guard<std::mutex> flk(frames_mutex_);
            pending_frames_ = {};
        }
        // Hash tables only drop their entries on Clear(): new ones at the default size.
        geo_ = decltype(geo_){};
        stream_cache_ = decltype(stream_cache_){};
        pipelines_fast_ = decltype(pipelines_fast_){};
        shaders_fast_ = decltype(shaders_fast_){};
        samplers_fast_ = decltype(samplers_fast_){};
        desc_cache_ = decltype(desc_cache_){};
        persist_cache_ = decltype(persist_cache_){};
        index_ranges_ = decltype(index_ranges_){};
        index_memo_ = decltype(index_memo_){};
        handle_memo_ = decltype(handle_memo_){};
        prehash_index_ = decltype(prehash_index_){};
        prehash_jobs_.reset();  // the hashing workers have stopped (Abandon)
        prehash_capacity_ = 0;
        prehash_count_.store(0);
        bc_scratch_ = {};
        return bytes;
    }

private:
    struct PresentJob {
        VkImage src = VK_NULL_HANDLE;  // the game's frame (in TRANSFER_SRC layout), or none: black
        int sw = 0, sh = 0;
        uint64_t seq = 0;                                  // the slot's submission (its GPU time)
        int64_t frame_start = 0, game_present = 0, render_present = 0;  // steady ns (late-frame diagnostics)
        int64_t frame_slot = 0;  // the refresh the frame limiter paced the frame on (0: not on the grid)
    };
    int64_t note_frame_start_ = 0, note_game_present_ = 0, note_frame_slot_ = 0;
    void NoteGamePresent(int64_t frame_start_ns, int64_t present_ns, int64_t frame_slot_ns) override {
        note_frame_start_ = frame_start_ns;
        // Taken on the game thread with the frame (read here, the render thread being up to two frames behind,
        // it was often the next frame's refresh: held frames were then meant for a refresh two away, a refresh
        // early and late in turn whenever the render thread fell behind or caught up; Thor 15:12 log).
        note_frame_slot_ = frame_slot_ns;
        note_game_present_ = present_ns;
    }
    // ---- presentation check: twice (presents 300 and 1200), the middle row of what went to the screen and of the
    // game's frame are read back and compared in the log (a black screen with a good frame: the copy to the screen).
    VkBuffer pcheck_buf_ = VK_NULL_HANDLE;
    VkDeviceMemory pcheck_mem_ = VK_NULL_HANDLE;
    uint64_t pcheck_presents_ = 0;
    bool sc_readable_ = false;
    static constexpr uint32_t kCheckPixels = 256;
    bool PresentCheckRecord(VkImage sc, const PresentJob& pj) {
        ++pcheck_presents_;
        if (!sc_readable_ || (pcheck_presents_ != 300 && pcheck_presents_ != 1200)) return false;
        if (!pcheck_buf_) {
            VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bci.size = kCheckPixels * 4 * 2;
            bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            if (vkCreateBuffer(device_, &bci, nullptr, &pcheck_buf_) != VK_SUCCESS) return false;
            VkMemoryRequirements req;
            vkGetBufferMemoryRequirements(device_, pcheck_buf_, &req);
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            ai.allocationSize = req.size;
            ai.memoryTypeIndex =
                FindMemory(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            if (vkAllocateMemory(device_, &ai, nullptr, &pcheck_mem_) != VK_SUCCESS) {
                vkDestroyBuffer(device_, pcheck_buf_, nullptr);
                pcheck_buf_ = VK_NULL_HANDLE;
                return false;
            }
            vkBindBufferMemory(device_, pcheck_buf_, pcheck_mem_, 0);
        }
        CmdImageBarrier(cmd_, sc, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        const uint32_t dw = sc_extent_.width, dh = sc_extent_.height;
        VkBufferImageCopy c{};
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.bufferOffset = 0;
        c.imageExtent = {std::min(kCheckPixels, dw), 1, 1};
        c.imageOffset = {int32_t(dw - c.imageExtent.width) / 2, int32_t(dh / 2), 0};
        vkCmdCopyImageToBuffer(cmd_, sc, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, pcheck_buf_, 1, &c);
        c.bufferOffset = kCheckPixels * 4;
        c.imageExtent = {std::min<uint32_t>(kCheckPixels, uint32_t(pj.sw)), 1, 1};
        c.imageOffset = {int32_t(uint32_t(pj.sw) - c.imageExtent.width) / 2, pj.sh / 2, 0};
        vkCmdCopyImageToBuffer(cmd_, pj.src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, pcheck_buf_, 1, &c);
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0,
                             nullptr);
        return true;
    }
    void PresentCheckRead() {
        vkQueueWaitIdle(queue_);  // twice per run
        void* mapped = nullptr;
        if (vkMapMemory(device_, pcheck_mem_, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) return;
        const uint8_t* p = static_cast<const uint8_t*>(mapped);
        double m[2][3] = {};
        for (int k = 0; k < 2; k++)
            for (uint32_t i = 0; i < kCheckPixels; i++)
                for (int c = 0; c < 3; c++) m[k][c] += p[k * kCheckPixels * 4 + i * 4 + c] / (255.0 * kCheckPixels);
        vkUnmapMemory(device_, pcheck_mem_);
        const bool frame_lit = m[1][0] + m[1][1] + m[1][2] > 0.03, screen_dark = m[0][0] + m[0][1] + m[0][2] < 0.005;
        LOGI(kTag, "present check (present %llu): screen image middle row %.3f %.3f %.3f, game frame %.3f %.3f %.3f%s",
             (unsigned long long)pcheck_presents_, m[0][0], m[0][1], m[0][2], m[1][0], m[1][1], m[1][2],
             frame_lit && screen_dark ? ": the copy to the screen image FAILED" : "");
    }
    // bc1_astc self-check, once per renderer before the first texture: BC1 test blocks (every index, both end
    // orders, near-black and near-white ends) rewritten by TranscodeBc1ToAstc4x4 are uploaded as an ASTC 4x4 image,
    // the GPU blits that into an RGBA8 image (its own ASTC decoder), and the result read back must match the BC1
    // colours within 4 levels. A mismatch, an error, or a GPU that cannot blit from ASTC turns the fast path off for
    // this renderer (BC1 goes to ETC2 as before) and says why: a mistake of ours in the block layout, or a driver that
    // decodes ASTC wrongly, shows up here instead of as garbled textures.
    bool bc1_astc_ok_ = false;
    void VerifyBc1Astc() {
        const dsr::RuntimeConfig& c = dsr::GetRuntime().config;
        bc1_astc_ok_ = false;
        if (!c.bc1_astc || c.bc_astc || !features_.textureCompressionASTC_LDR || features_.textureCompressionBC) return;
        constexpr int kW = 32, kH = 16, kBX = kW / 4, kBY = kH / 4;  // 32 blocks
        const VkFormat astc_fmt = VK_FORMAT_ASTC_4x4_UNORM_BLOCK, rgba_fmt = VK_FORMAT_R8G8B8A8_UNORM;
        const char* why = nullptr;
        VkFormatProperties pa, pr;
        vkGetPhysicalDeviceFormatProperties(phys_, astc_fmt, &pa);
        vkGetPhysicalDeviceFormatProperties(phys_, rgba_fmt, &pr);
        if (!(pa.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) ||
            !(pr.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT))
            why = "the GPU cannot blit from ASTC images to check it";
        // Test data: four-colour BC1 blocks (c0 > c1) covering every index in every block and varied ends.
        uint8_t bc[kBX * kBY * 8];
        uint32_t seed = 0x2545F491u;
        auto rnd = [&] { return seed = seed * 1664525u + 1013904223u; };
        for (int b = 0; b < kBX * kBY; b++) {
            uint16_t c0 = uint16_t(rnd() >> 16), c1 = uint16_t(rnd() >> 16);
            if (b == 0) c0 = 0xFFFF, c1 = 0x0000;                 // white to black
            if (b == 1) c0 = 0x0821, c1 = 0x0000;                 // near black
            if (b == 2) c0 = 0xFFFF, c1 = 0xF7DE;                 // near white
            if (b == 3) c0 = 0x001F, c1 = 0x0000;                 // blue only (end order and blue contraction)
            if (b == 4) c0 = 0xF800, c1 = 0x07E0;                 // red over green: the darker end comes second
            if (c0 == c1) c0 ^= 1;
            if (c0 < c1) std::swap(c0, c1);
            uint32_t idx = 0;
            for (int t = 0; t < 16; t++) idx |= uint32_t((t + b) & 3) << (2 * t);  // every index, shuffled
            uint8_t* p = bc + b * 8;
            p[0] = uint8_t(c0), p[1] = uint8_t(c0 >> 8), p[2] = uint8_t(c1), p[3] = uint8_t(c1 >> 8);
            memcpy(p + 4, &idx, 4);
        }
        uint8_t astc[kBX * kBY * 16];
        TranscodeBc1ToAstc4x4(astc, bc, kBX, kBX, kBY, false);
        std::vector<uint8_t> want(size_t(kW) * kH * 4);
        BcDecode(BcKind::BC1, bc, kBX, kBY, want.data(), kW, kH);

        VkImage img[2] = {};
        VkDeviceMemory img_mem[2] = {};
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory buf_mem = VK_NULL_HANDLE;
        VkCommandBuffer cb = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        void* map = nullptr;
        const VkDeviceSize buf_size = VkDeviceSize(kW) * kH * 4;  // the ASTC data in, the RGBA8 result out
        int worst = -1, bad = 0;
        if (!why) {
            for (int i = 0; i < 2 && !why; i++) {
                VkImageCreateInfo ic{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
                ic.imageType = VK_IMAGE_TYPE_2D;
                ic.format = i == 0 ? astc_fmt : rgba_fmt;
                ic.extent = {uint32_t(kW), uint32_t(kH), 1};
                ic.mipLevels = ic.arrayLayers = 1;
                ic.samples = VK_SAMPLE_COUNT_1_BIT;
                ic.tiling = VK_IMAGE_TILING_OPTIMAL;
                ic.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
                ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                if (vkCreateImage(device_, &ic, nullptr, &img[i]) != VK_SUCCESS) {
                    img[i] = VK_NULL_HANDLE;
                    why = "a test image could not be made";
                    break;
                }
                VkMemoryRequirements req;
                vkGetImageMemoryRequirements(device_, img[i], &req);
                VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                ai.allocationSize = req.size;
                ai.memoryTypeIndex = FindMemory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                if (vkAllocateMemory(device_, &ai, nullptr, &img_mem[i]) != VK_SUCCESS ||
                    vkBindImageMemory(device_, img[i], img_mem[i], 0) != VK_SUCCESS)
                    why = "test image memory could not be allocated";
            }
        }
        if (!why) {
            VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bci.size = buf_size;
            bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            VkMemoryRequirements req{};
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            if (vkCreateBuffer(device_, &bci, nullptr, &buf) != VK_SUCCESS) {
                buf = VK_NULL_HANDLE;
                why = "a test buffer could not be made";
            } else {
                vkGetBufferMemoryRequirements(device_, buf, &req);
                ai.allocationSize = req.size;
                ai.memoryTypeIndex = FindMemory(req.memoryTypeBits, host);
                if ((mem_props_.memoryTypes[ai.memoryTypeIndex].propertyFlags & host) != host ||
                    vkAllocateMemory(device_, &ai, nullptr, &buf_mem) != VK_SUCCESS ||
                    vkBindBufferMemory(device_, buf, buf_mem, 0) != VK_SUCCESS ||
                    vkMapMemory(device_, buf_mem, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS || !map)
                    why = "test buffer memory could not be allocated";
            }
        }
        if (!why) {
            memcpy(map, astc, sizeof(astc));
            VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cai.commandPool = pool_;
            cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cai.commandBufferCount = 1;
            VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if (vkAllocateCommandBuffers(device_, &cai, &cb) != VK_SUCCESS ||
                vkCreateFence(device_, &fci, nullptr, &fence) != VK_SUCCESS)
                why = "no command buffer for the test";
        }
        if (!why) {
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(cb, &bi);
            CmdImageBarrier(cb, img[0], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            CmdImageBarrier(cb, img[1], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy up{};
            up.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            up.imageExtent = {uint32_t(kW), uint32_t(kH), 1};
            vkCmdCopyBufferToImage(cb, buf, img[0], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &up);
            CmdImageBarrier(cb, img[0], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkImageBlit bl{};
            bl.srcSubresource = bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bl.srcOffsets[1] = bl.dstOffsets[1] = {kW, kH, 1};
            vkCmdBlitImage(cb, img[0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, img[1], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1, &bl, VK_FILTER_NEAREST);
            CmdImageBarrier(cb, img[1], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            vkCmdCopyImageToBuffer(cb, img[1], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &up);
            VkBufferMemoryBarrier hb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
            hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            hb.srcQueueFamilyIndex = hb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            hb.buffer = buf;
            hb.size = VK_WHOLE_SIZE;
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &hb,
                                 0, nullptr);
            vkEndCommandBuffer(cb);
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cb;
            if (vkQueueSubmit(queue_, 1, &si, fence) != VK_SUCCESS)
                why = "the test submission failed";
            else if (vkWaitForFences(device_, 1, &fence, VK_TRUE, 2000000000ull) != VK_SUCCESS)
                why = "the test did not finish on the GPU";
        }
        if (!why) {
            const uint8_t* got = static_cast<const uint8_t*>(map);
            for (int i = 0; i < kW * kH; i++)
                for (int ch = 0; ch < 4; ch++) {
                    const int d = std::abs(int(got[i * 4 + ch]) - int(want[size_t(i) * 4 + ch]));
                    worst = std::max(worst, d);
                    if (d > 4) bad++;
                }
            if (bad) why = "the GPU decoded the test blocks differently";
        }
        if (fence) vkDestroyFence(device_, fence, nullptr);
        if (cb) vkFreeCommandBuffers(device_, pool_, 1, &cb);
        if (buf) vkDestroyBuffer(device_, buf, nullptr);
        if (buf_mem) vkFreeMemory(device_, buf_mem, nullptr);
        for (int i = 0; i < 2; i++) {
            if (img[i]) vkDestroyImage(device_, img[i], nullptr);
            if (img_mem[i]) vkFreeMemory(device_, img_mem[i], nullptr);
        }
        bc1_astc_ok_ = !why;
        if (why)
            LOGW(kTag, "bc1_astc self-check failed: %s%s; BC1 textures use ETC2 instead", why,
                 bad ? (" (" + std::to_string(bad) + " channel values off by more than 4, worst " +
                        std::to_string(worst) + ")").c_str()
                     : "");
        else
            LOGI(kTag, "bc1_astc self-check passed: the GPU decodes the rewritten BC1 blocks as BC1 (worst difference "
                       "%d of 255)",
                 worst);
    }
    static void CmdImageBarrier(VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        b.oldLayout = from;
        b.newLayout = to;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &b);
    }
    // Recorder: acquires a swapchain image, copies the frame into it, submits slot i and presents.
    // Diagnostics: how long the recorder spends in the driver's presentation calls and in submissions (a driver whose
    // present or acquire waits for the GPU holds up the next frame's recording: the GPU then idles, malisx2 on a
    // Mali-G68 was 81% busy against 99% with the system driver). Totals and the longest, per 10 s.
    struct CallTime {
        std::atomic<uint64_t> ns{0}, max_ns{0}, calls{0};
        void Add(std::chrono::steady_clock::time_point t0) {
            const uint64_t d = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            std::chrono::steady_clock::now() - t0).count());
            ns.fetch_add(d, std::memory_order_relaxed);
            calls.fetch_add(1, std::memory_order_relaxed);
            uint64_t m = max_ns.load(std::memory_order_relaxed);
            while (d > m && !max_ns.compare_exchange_weak(m, d, std::memory_order_relaxed)) {
            }
        }
        std::string Take() {
            const uint64_t n = calls.exchange(0), t = ns.exchange(0), m = max_ns.exchange(0);
            char buf[96];
            snprintf(buf, sizeof(buf), "%.0f ms in %llu calls (%.2f ms each, longest %.1f ms)", t / 1e6,
                     (unsigned long long)n, n ? t / 1e6 / double(n) : 0.0, m / 1e6);
            return buf;
        }
    };
    CallTime t_acquire_, t_present_, t_submit_;
    // ---- present_mode mailbox pacing (settings.txt mailbox_pacing) ----
    // Mailbox shows the newest finished frame at each refresh: low latency, but on a 60 Hz screen at 60 fps the
    // frames finish at varying moments against the refreshes, so when one finishes close to the moment the
    // compositor takes a frame for a refresh, small variations put two frames in one refresh (one dropped) and none
    // in the next (repeated): a stutter. Paced, the frame limiter starts the game's frames on the display's refresh
    // grid with a phase such that each frame finishes in the middle between two such moments (half a refresh, or
    // mailbox_margin, before its refresh), where a variation of up to half a refresh either way changes nothing.
    // Nothing is held here: holding frames on this thread stalled the game behind them (it then waited at its
    // presents, input already read: a refresh of added latency). Each frame's distance from that middle goes to the
    // frame limiter (ReportPresentSlack), which moves its phase.
    std::atomic<bool> mailbox_{false};  // synced pacing is on (mailbox, or FIFO at a 30 cap): UpdatePacingMode
    int64_t mailbox_shown_ = 0;   // the refresh the previous frame was expected on (steady_clock ns)
    double gpu_est_ms_ = 0;       // GPU time of a frame's submission: rises at once, falls slowly
    std::atomic<uint64_t> pace_frames_{0}, pace_off_us_{0}, pace_dropped_{0}, pace_repeated_{0}, pace_held_{0},
        pace_hold_us_{0};  // read by the report
    static int64_t SteadyNs() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }
    void MailboxHold() {
        if (!mailbox_) return;
        int64_t vs, vp;
        if (!g_vsync.Get(&vs, &vp)) return;
        const int64_t now = SteadyNs();
        if (now - vs > 8 * vp || vs - now > vp) return;  // refresh times stale (paused) or not usable
        const double margin_ms = dsr::GetRuntime().config.mailbox_margin_ms;
        const int64_t margin = margin_ms > 0 ? std::min<int64_t>(int64_t(margin_ms * 1e6), vp - 1'000'000) : vp / 2;
        const int fps = std::max(1, dsr::FrameRateNow());
        constexpr int64_t kMaxHold = 3'000'000;  // early frames held back to their aim, at most this
        const int64_t spacing = std::max<int64_t>(1, std::llround(1e9 / fps / double(vp)));
        // Submitted now, the frame is finished at about now + its GPU time. The aim: `margin` before the nearest
        // refresh.
        const int64_t done = now + int64_t(gpu_est_ms_ * 1e6);
        const int64_t k = (done + margin - vs + (done + margin >= vs ? vp / 2 : -vp / 2)) / vp;  // nearest refresh
        const int64_t err = done - (vs + k * vp - margin);  // > 0: later than the aim; within half a refresh
        // Display timing steers the phase (FeedDisplayMargin): no estimate-based slack and no holding here.
        const bool fed = DisplayFed();
        // Near half a refresh off, the nearest refresh flips from frame to frame: errors of +8 and -8 ms (the same
        // moment, at the edge between two refreshes) averaged to nothing and the frame limiter's phase stayed there,
        // dropping and repeating frames for seconds (Thor, after the intro movie: 13 frames in a row 6-8 ms "late",
        // 7 dropped and 9 repeated in 10 s). There the error counts as late, whichever side it fell on: the phase
        // then moves one way (earlier) until frames are back near their aim.
        const int64_t edge = vp * 3 / 10;
        if (!fed) dsr::ReportPresentSlack(-double(std::llabs(err) > edge ? std::llabs(err) : err) / 1e6);
        pace_off_us_ += uint64_t(std::llabs(err) / 1000);
        // Diagnostics: a frame finishing over 6 ms after its aim (8 ms more and it misses its refresh) logs what the
        // game's threads ran in the 40 ms before (profiler; at most 20 per 10 s).
        if (err > 6'000'000 && !fed) {
            static int64_t window = 0;
            static int logged = 0;
            if (now - window > 10'000'000'000) {
                window = now;
                logged = 0;
            }
            if (logged++ < 20) dsr::profiler::NoteSlowFrame(now - 40'000'000, now, double(err) / 1e6, "frame late for its aim");
        }
        // Which refresh shows it (the first after it is done): two on one refresh drop one, a gap repeats one.
        const int64_t shown = vs + ((done - vs + vp - 1) / vp) * vp;
        if (mailbox_shown_) {
            if (shown <= mailbox_shown_) pace_dropped_++;
            else if (shown > mailbox_shown_ + spacing * vp + vp / 2) pace_repeated_++;
        }
        mailbox_shown_ = shown;
        pace_frames_++;
        // Early: held back to its aim, at most 3 ms (frames can then aim 1.5 ms early on average, the frame limiter
        // keeping them there, and a late one has that much more room before it misses its refresh). Longer holds
        // stalled the game behind them before.
        if (err < 0 && !fed) {
            const int64_t hold = std::min(-err, kMaxHold);
            std::this_thread::sleep_for(std::chrono::nanoseconds(hold));
            pace_held_++;
            pace_hold_us_ += uint64_t(hold / 1000);
        }
    }
    // ---- when frames reached the screen (VK_GOOGLE_display_timing) ----
    bool display_timing_ = false;
    PFN_vkGetPastPresentationTimingGOOGLE get_past_timing_ = nullptr;
    uint32_t present_id_ = 0;
    uint64_t last_shown_ns_ = 0;
    std::vector<VkPastPresentationTimingGOOGLE> past_;
    std::atomic<uint64_t> shown_n_{0}, shown_long_{0}, shown_max_us_{0}, shown_sum_us_{0};
    void CollectDisplayTiming() {
        if (!display_timing_ || !swapchain_) return;
        uint32_t n = 0;
        if (get_past_timing_(device_, swapchain_, &n, nullptr) != VK_SUCCESS || !n) return;
        past_.resize(n);
        if (get_past_timing_(device_, swapchain_, &n, past_.data()) < 0) return;
        int64_t vs = 0, vp = 0;
        g_vsync.Get(&vs, &vp);
        const double refresh_ms = vp > 0 ? vp / 1e6 : 1000.0 / std::max(1, dsr::FrameRateNow());
        for (uint32_t k = 0; k < n; k++) {
            const uint64_t t = past_[k].actualPresentTime;
            if (!t) continue;
            // Frames presented but never reported shown: replaced by a newer one before the screen took them.
            if (last_fed_id_ && past_[k].presentID > last_fed_id_ + 1)
                shown_missing_ += past_[k].presentID - last_fed_id_ - 1;
            if (past_[k].presentID > last_fed_id_) {
                const uint32_t prev = last_fed_id_;
                const int slot = SlotShift(past_[k], prev, last_fed_ns_, vp);
                // Early only if the frame shown before it was on its own refresh: after one shown a refresh late,
                // the next frame on time also has fewer refreshes behind it than frames (Thor 12:49 log: heavier
                // GPU frames, the drop after them reported as "came a refresh early").
                const bool early = slot < 0 && !last_fed_late_;
                last_fed_late_ = slot > 0;
                last_fed_id_ = past_[k].presentID;
                last_fed_ns_ = t;
                PinLearn(past_[k]);
                FeedDisplayMargin(past_[k], vp, early);
                ExplainFrame(past_[k], prev, vp, early);
            }
            if (last_shown_ns_ && t > last_shown_ns_) {
                const double ms = double(t - last_shown_ns_) / 1e6;
                if (ms < 500.0) {  // not a pause
                    dsr::platform::FrameGraphAdd(1, float(ms));
                    shown_n_++;
                    shown_sum_us_ += uint64_t(ms * 1000);
                    if (ms > 1.5 * refresh_ms * std::max(1.0, std::round(1000.0 / std::max(1, dsr::FrameRateNow()) / refresh_ms)))
                        shown_long_++;
                    if (uint64_t(ms * 1000) > shown_max_us_) shown_max_us_ = uint64_t(ms * 1000);
                }
            }
            if (t > last_shown_ns_) last_shown_ns_ = t;
        }
    }
    // Frame pacing synced, with display timing: the limiter's phase follows how early each frame was really ready
    // for the compositor (presentMargin: from the GPU finishing it to the compositor taking it, within a refresh),
    // aiming at half a refresh. Before, it followed an estimate of when the GPU would finish (the time of the frame's
    // last submission), which split submissions made wrong: at a GPU-heavy spot on the Thor the estimate said
    // 1-2 ms while each frame took 13 ms, frames reached the compositor right at its deadline, and a third of them
    // were dropped (375 of 600 shown in 10 s, every game frame on time). The margin is what decides drops; it is
    // measured, the same on every phone, and needs no estimate.
    uint64_t last_fed_id_ = 0, last_fed_ns_ = 0;
    int64_t display_fed_at_ = 0;
    // A frame shown a refresh before the one it was paced for. In mailbox mode a frame is shown at the first refresh
    // after it is ready, and a frame a few ms lighter than usual (GPU time 8.5 instead of 12 ms) could be ready
    // before the refresh ahead of its own: the frame before it was replaced (never shown) and the next refresh
    // repeated it. Seen in the display times: fewer refreshes went by since the previous frame shown than frames
    // were presented (a late frame shows the opposite). Its margin is then small ("just made it": ready just before
    // the earlier refresh) though it was early (Thor, 10:21 log: runs of 8-13 such frames, all parts at or below
    // typical). Holding each frame to its refresh (desiredPresentTime) made it worse: a held frame waits in the
    // mailbox, and the next one, presented ~17 ms later while the GPU is 25 ms deep, replaced it (10:46 log).
    // Refreshes gone by since the previous frame shown, less the frames presented since (in frame periods): below
    // 0 the frame came early, above 0 late (or one before it was), 0 on its refresh or not known.
    bool last_fed_late_ = false;
    int SlotShift(const VkPastPresentationTimingGOOGLE& p, uint32_t prev_id, uint64_t prev_ns, int64_t vp) const {
        if (!prev_id || !prev_ns || vp <= 0 || p.actualPresentTime <= prev_ns || p.presentID <= prev_id) return 0;
        const double period = 1e9 / std::max(1, dsr::FrameRateNow());
        const int64_t spacing = std::llround(period / double(vp));
        if (spacing < 1 || std::fabs(double(spacing * vp) - period) > 0.03 * period) return 0;  // off the grid
        const double slots = double(p.actualPresentTime - prev_ns) / double(spacing * vp);
        if (slots > 4.0) return 0;  // a pause or a hitch: nothing to tell
        return int(std::llround(slots) - int64_t(p.presentID - prev_id));
    }  // steady ns of the last fed margin (MailboxHold stands down while it is fresh)
    std::atomic<uint64_t> margin_n_{0}, margin_sum_us_{0}, margin_edge_{0}, shown_missing_{0};
    void FeedDisplayMargin(const VkPastPresentationTimingGOOGLE& p, int64_t vp, bool early) {
        if (!mailbox_ || vp <= 0 || !p.earliestPresentTime) return;  // no compositor timestamps for it
        const double rd = vp / 1e6;
        const bool pinned = PinnedSlot(p.presentID);
        const int span = pinned ? std::max(2, pinned_span_) : 1;  // refreshes a frame stays on screen
        double margin = pinned ? TrueMargin(p) : double(p.presentMargin) / 1e6;
        const bool usable = margin >= 0.0 && margin <= 4.0 * span * rd;
        if (pinned) {
            // Where it landed against its refresh needs only the time it was shown: judged even when the margin is
            // not usable (Thor 15:50 log: from 15:51 on hardly any held frame gave a usable margin, and nothing was
            // corrected for the rest of the session).
            double gpu[5];
            const bool heavy = FrameParts(p.presentID, gpu, 0) && gpu_typ_ > 0 && gpu[4] > gpu_typ_ + 0.2 * rd;
            PinLanded(p, vp, usable, usable && margin >= 0.9 * rd, span, heavy);
        }
        if (!usable) return;
        if (pinned) {
            // Held to its refresh: it cannot be shown early, so the margin is whole (it waited, it was early).
            const bool waited = margin >= 0.9 * rd;
            if (waited) held_++;
            margin = std::min(margin, (span - 0.01) * rd);
        } else {
            margin = std::fmod(margin, rd);
        }
        margin_n_++;
        margin_sum_us_ += uint64_t(margin * 1000);
        if (margin < 0.15 * rd) margin_edge_++;
        // The aim: half a refresh of margin, more while the GPU time of frames varies. The drops left were frames
        // 1.5-3.5 ms heavier than typical, coming in runs (a heavier scene: shadow map 1.4 -> 3.5 ms, 200 -> 480
        // draws; Thor, 09:31 log): an aim that leaves room for the usual upward swings keeps them on their
        // refresh, at the cost of showing frames that much later. At most a tenth of a refresh (1.7 ms at 60 Hz):
        // with up to a quarter (aim 10-12 ms) a frame only 5 ms lighter than usual reached the refresh before its own
        // (SlotShift); at half a refresh plus a tenth it takes 7.

        double parts[5];
        if (FrameParts(p.presentID, parts, 0) && parts[4] > 0 && parts[4] < 4.0 * rd) {
            const double g = parts[4];
            gpu_typ_ = gpu_typ_ > 0 ? gpu_typ_ + 0.05 * (g - gpu_typ_) : g;
            const double up = std::max(0.0, g - gpu_typ_);  // heavier than typical
            // Rises quickly (a heavier stretch), falls back over a few seconds.
            gpu_swing_ = up > gpu_swing_ ? gpu_swing_ + 0.3 * (up - gpu_swing_) : gpu_swing_ + 0.01 * (up - gpu_swing_);
        }
        // Held frames (a frame on screen for `span` refreshes): the middle of the time they may be ready in.
        const double aim = pinned ? 0.5 * span * rd : 0.5 * rd + std::min(0.1 * rd, 1.5 * gpu_swing_);
        aim_sum_us_ += uint64_t(aim * 1000);
        // Held frames do not steer the frame limiter. A held frame waits for its refresh on purpose, so its margin
        // read "early" and the phase kept moving later (to 33 ms, then wrapping), each move shifting when frames
        // were ready against the refreshes they were held to, and each wrap moving those refreshes a whole frame:
        // 40-60 frames a 10 s a refresh early or late in gameplay (Thor 15:19 log). While frames are held the
        // limiter keeps a fixed phase (SetPacingHold), so the frames' refreshes form a fixed schedule two refreshes
        // apart; only a frame not ready for its refresh moves it (PinLanded: a refresh later after three).
        // The report itself still goes out, neutral (kPacingSlackMs, no correction): the limiter paces on the refresh
        // grid only while reports are fresh. Without them it left the grid every half second, 120 frames a 10 s
        // unpaced and unheld, with 9 restarts (Thor 15:43 log).
        if (pinned) {
            dsr::ReportPresentSlack(1.5);
            display_fed_at_ = SteadyNs();
            return;
        }
        // Slack as the limiter takes it (positive: earlier than its aim; it settles at kPacingSlackMs = 1.5, which
        // this cancels): margin over the aim = early, start later; under = late, start earlier.
        dsr::ReportPresentSlack(1.5 + (margin - aim));
        display_fed_at_ = SteadyNs();
        // Within a fifth of a refresh of either edge: the phase moves 3 ms at once instead of easing over a dozen
        // frames, then waits 3 shown frames (the feedback's delay) before reacting again. The drops left after
        // display-timed pacing came in runs (a stretch of heavier GPU frames, 3-5 ms later each: Thor, 08:33 log,
        // several near misses in a row before the phase had moved); in a simulation of that (GPU-time steps of
        // 3-8 ms, 1.2 ms noise, 3 frames of feedback delay) a third fewer frames were dropped.
        if (early && !pinned) {
            // Shown a refresh early, and the frames after it will be too (as light, as soon ready) until the phase
            // moves: at once all the way to the aim before that earlier refresh, instead of 3 ms per 4 frames while
            // they nearly miss it, one after another. (Moving back later would repeat a frame now.)
            dsr::NudgePacingPhase(-std::max(0.0, aim - margin));
            margin_cooldown_ = 3;
            early_n_++;
        } else if (margin_cooldown_ > 0) {
            margin_cooldown_--;
        } else if (margin < 0.2 * rd) {
            dsr::NudgePacingPhase(-3.0);
            margin_cooldown_ = 3;
            margin_nudges_++;
        } else if (margin > (pinned ? (span - 0.2) * rd : std::min(0.95 * rd, aim + 0.3 * rd))) {
            dsr::NudgePacingPhase(3.0);
            margin_cooldown_ = 3;
            margin_nudges_++;
        }
    }
    // ---- frames held to their refresh, at frame rates of two or more refreshes a frame (synced pacing) ----
    // At 30 fps on 60 Hz each frame is meant to stay two refreshes. In mailbox mode a frame is shown at the first
    // refresh after it is ready, so one ready more than a refresh before its own was shown a refresh early (16.7 +
    // 50 ms), and one a little late a refresh late. And with the GPU taking longer than a refresh (17.5 ms a frame:
    // its clock drops at 30 fps), the margin taken modulo a refresh read "ready 1 ms before" for frames ~18 ms early:
    // the corrections moved the phase for nothing (3 -> 14 -> 9 ms) until frames changed refresh (Thor 13:57 log:
    // a stutter every few seconds). Now each present carries the refresh it is meant for (desiredPresentTime): the
    // newest frame reported shown, `span` refreshes per frame further on, less half a refresh. Android does not show
    // it before then, and the margin is whole (see FeedDisplayMargin). At 60 fps on 60 Hz this was worse: the next
    // frame, presented 17 ms later while the GPU is 25 ms deep, replaced the held one in the mailbox; with two or
    // more refreshes a frame the next one comes a whole frame period later than a frame can be held. (Not so: a frame
    // is handed over ~25 ms before the GPU is done, and held frames were replaced at 30 fps too: held only in FIFO,
    // see WantFifoHold.)
    static constexpr int kPinned = 64;
    uint32_t pinned_ids_[kPinned] = {};  // present IDs sent with a desired time
    uint64_t pinned_at_[kPinned] = {};   // ... and the refresh each was meant for
    int pinned_span_ = 0;                // refreshes per frame of the last held one
    std::atomic<uint64_t> held_{0}, pinned_n_{0};
    bool PinnedSlot(uint32_t id) const { return pinned_ids_[id % kPinned] == id; }
    // From the frame being ready to the compositor latching it, in ms. Android reports it less whole refreshes
    // (presentMargin, with earliestPresentTime moved back by as many): those are added back.
    static double TrueMargin(const VkPastPresentationTimingGOOGLE& p) {
        double m = double(p.presentMargin) / 1e6;
        if (p.earliestPresentTime && p.actualPresentTime >= p.earliestPresentTime)
            m += double(p.actualPresentTime - p.earliestPresentTime) / 1e6;
        return m;
    }
    // The refresh a held frame is meant for: the refresh the frame limiter paced it on (its slot on the refresh
    // grid, LastFrameSlotNs) plus a latency learned once. A chain of its own (each frame's refresh a frame period
    // after the last one's) drifted from the frames: when the limiter's phase wrapped, every frame moved a refresh
    // against it, and the frames landed a refresh early and late in turn while the request time swung 4 -> 25 ms
    // (Thor 14:58 log). Tied to the slot, a frame's refresh moves with it.
    // The latency: the median of (shown - slot) over 16 frames before holding starts, then followed by the frames
    // landing on their refresh (a tenth of each one's offset); three in a row late because not ready add a refresh.
    // What is asked (desiredPresentTime) is the refresh less pin_bias_: Android compares the request with its own
    // expected time of each refresh. Ready yet shown a refresh late: a quarter refresh earlier; shown early: a
    // quarter later.
    static constexpr int kSlotRecs = 64;
    struct SlotRec {
        uint32_t id = 0;
        int64_t slot = 0;
    } slot_by_id_[kSlotRecs];
    std::vector<int64_t> lat_samples_;
    int64_t pin_lat_ = 0;     // shown - slot of a frame on its refresh (ns); 0 = being learned
    int64_t pin_bias_ = 0;    // how much before its refresh a frame is asked for (ns)
    int64_t pin_base_ = 0;    // pin_lat_ as learned (the schedule moves back no earlier than this)
    int pin_late_run_ = 0, pin_calm_ = 0;
    // Late frames that were not ready, by frame number (the last few): a refresh more once 3 fall within 2 s. Scattered
    // misses of a scene whose GPU time sits near the deadline (Thor, ~16 ms of 33) never came 3 in a row.
    uint64_t pin_frame_n_ = 0, pin_late_at_[3] = {};
    uint64_t pin_earlier_at_ = 0;  // frame number of the last move back earlier
    int pin_calm_mult_ = 1;
    std::atomic<uint64_t> pin_not_ready_n_{0}, pin_unknown_n_{0};  // late held frames: not ready / not known        // calm time multiplier: doubled when a move back earlier soon proved too early
    std::atomic<uint64_t> pin_moves_later_{0}, pin_moves_earlier_{0};
    std::atomic<uint64_t> pin_on_target_{0}, pin_late_{0}, pin_early_{0}, pin_overheld_n_{0};
    std::atomic<bool> pin_reset_req_{false};
    void PinReset() {
        pin_lat_ = pin_base_ = 0;
        pin_bias_ = 0;  // set again on the next held frame (half a refresh)
        lat_samples_.clear();
        pin_late_run_ = pin_calm_ = 0;
        pin_late_at_[0] = pin_late_at_[1] = pin_late_at_[2] = 0;
        pin_earlier_at_ = 0;
        pin_calm_mult_ = 1;
    }
    // Every frame shown: before holding starts, the latency is learned from it.
    void PinLearn(const VkPastPresentationTimingGOOGLE& p) {
        if (pin_lat_ || !fifo_hold_) return;
        const SlotRec& r = slot_by_id_[p.presentID % kSlotRecs];
        if (r.id != p.presentID || !r.slot) return;
        const int64_t d = int64_t(p.actualPresentTime) - r.slot;
        if (d <= 0 || d > 200'000'000) return;
        lat_samples_.push_back(d);
        if (lat_samples_.size() < 16) return;
        std::sort(lat_samples_.begin(), lat_samples_.end());
        pin_lat_ = pin_base_ = lat_samples_[lat_samples_.size() / 2];
        lat_samples_.clear();
        LOGI(kTag, "frames held to their refresh from now: shown %.1f ms after the refresh they were paced on",
             pin_lat_ / 1e6);
    }
    // A held frame shown: on its refresh, a refresh (or more) late, or early.
    // Late though ready: asked for too late, a quarter refresh earlier from now, at most three quarters. Asked a whole
    // refresh or more early (up to 1.5 refreshes before), a frame is asked for the refresh before its own, and
    // Android stopped reporting usable margins (Thor 15:50 log: 20.9 ms asked, from then on no held frame gave one).
    // Late again with that much: the schedule moves a refresh later instead. Late and not ready, or late in a
    // GPU-heavier stretch (a frame more than a fifth of a refresh above the typical GPU time): three in a row move the
    // schedule a refresh later (Thor 15:50: GPU 16 -> 22-23 ms a frame, and three slipped a refresh while what was
    // asked went 8.4 -> 20.9 ms).
    // A frame whose margin is not usable says nothing of whether it was ready: it counts for neither. (Counted as not
    // ready, the schedule ran away: the later it was, the earlier frames were ready, the more margins were too long to
    // use, and every three late ones moved it later again: 32.6 -> 199.6 ms in a minute, Thor 16:16 log.) The
    // schedule stays within one refresh of what was learned (32.6 ms at most 49 on a Thor), and comes back: 5 s without a frame late and not ready (or
    // heavy) and it moves a refresh earlier, down to what was learned.
    void PinLanded(const VkPastPresentationTimingGOOGLE& p, int64_t vp, bool usable, bool waited, int span,
                   bool heavy) {
        const int64_t meant = int64_t(pinned_at_[p.presentID % kPinned]);
        const int64_t off = int64_t(p.actualPresentTime) - meant;
        const int64_t refreshes = (off + (off >= 0 ? vp / 2 : -vp / 2)) / vp;
        const double rd = vp / 1e6;
        const int calm_frames = int(5000.0 / (span * rd)) * pin_calm_mult_;
        const uint64_t fn = ++pin_frame_n_;
        const auto move_later = [&] {
            if (pin_lat_ + vp > pin_base_ + vp + vp / 4) return false;
            pin_lat_ += vp;
            pin_moves_later_++;
            pin_late_at_[0] = pin_late_at_[1] = pin_late_at_[2] = 0;
            // Back earlier and soon late again: stay later for longer next time (up to 8 x 5 s).
            if (pin_earlier_at_ && fn - pin_earlier_at_ < uint64_t(2 * calm_frames))
                pin_calm_mult_ = std::min(pin_calm_mult_ * 2, 8);
            return true;
        };
        if (refreshes == 0) {
            pin_on_target_++;
            pin_late_run_ = 0;
            pin_lat_ += off / 10;  // follow the screen's refresh times
        } else if (refreshes > 0) {
            pin_late_++;
            // No usable margin: the earliest time it could have been shown still tells whether it was ready for its
            // refresh (Thor 21:19 log: up to 139 of 300 held frames late, nearly all without a usable margin, and
            // the schedule never moved).
            bool unknown = !usable;
            if (unknown && p.earliestPresentTime && p.earliestPresentTime <= p.actualPresentTime &&
                int64_t(p.earliestPresentTime) > meant + vp / 4) {
                unknown = false;  // could not have been shown on its refresh: not ready
                waited = false;
            }
            if (!unknown && !(waited && !heavy)) pin_not_ready_n_++;
            if (unknown) {
                pin_unknown_n_++;  // not known whether it was ready: neither way
            } else if (waited && !heavy) {  // it was ready: asked for too late
                pin_overheld_n_++;
                if (pin_bias_ < 3 * vp / 4) {
                    pin_bias_ = std::min(pin_bias_ + vp / 4, 3 * vp / 4);
                } else if (move_later()) {
                    pin_bias_ = vp / 2;
                    pin_late_run_ = 0;
                    pin_calm_ = 0;
                }
            } else {
                pin_calm_ = 0;
                // Not ready in time: 3 in a row, or 3 within 2 s (frames take longer now): a refresh more.
                pin_late_at_[0] = pin_late_at_[1];
                pin_late_at_[1] = pin_late_at_[2];
                pin_late_at_[2] = fn;
                const uint64_t window = uint64_t(std::max(3.0, 2000.0 / (span * rd)));
                if (++pin_late_run_ >= 3 || (pin_late_at_[0] && fn - pin_late_at_[0] < window)) {
                    pin_late_run_ = 0;
                    move_later();
                }
            }
        } else {
            pin_early_++;
            pin_late_run_ = 0;
            pin_bias_ = std::max<int64_t>(0, pin_bias_ - vp / 4);
        }
        if (++pin_calm_ >= calm_frames) {
            pin_calm_ = 0;
            if (pin_lat_ - vp >= pin_base_ - vp / 4) {
                pin_lat_ -= vp;
                pin_moves_earlier_++;
                pin_earlier_at_ = fn;
            }
        }
    }
    uint64_t PinnedPresentTime(uint32_t id, int64_t slot) {
        if (pin_reset_req_.exchange(false)) PinReset();
        pinned_ids_[id % kPinned] = 0;
        slot_by_id_[id % kSlotRecs] = {id, slot};
        if (!display_timing_ || !fifo_hold_ || !dsr::GetRuntime().config.mailbox_pacing || !slot ||
            !pin_lat_)
            return 0;
        int64_t vs, vp;
        if (!g_vsync.Get(&vs, &vp) || vp <= 0) return 0;
        const double period = 1e9 / std::max(1, dsr::FrameRateNow());
        const int64_t span = std::llround(period / double(vp));
        if (span < 2 || std::fabs(double(span * vp) - period) > 0.03 * period) return 0;  // 60 fps at 60 Hz
        if (!pin_bias_) pin_bias_ = vp / 2;
        const int64_t meant = slot + pin_lat_;
        const int64_t now = SteadyNs();
        if (meant > now + 8 * span * vp) return 0;  // implausible: as soon as ready
        pinned_ids_[id % kPinned] = id;
        pinned_at_[id % kPinned] = uint64_t(meant);
        pinned_span_ = int(span);
        pinned_n_++;
        return uint64_t(std::max<int64_t>(1, meant - pin_bias_));
    }
    int margin_cooldown_ = 0;
    double gpu_typ_ = 0, gpu_swing_ = 0;  // typical GPU time of a frame, and how far above it frames go (ms)
    std::atomic<uint64_t> margin_nudges_{0}, aim_sum_us_{0}, early_n_{0};
    // ---- late-frame diagnostics: where the time went for frames that nearly missed the compositor or were never
    // shown. Per frame: the game's own work (its frame start to its present), the render thread (translating it, to
    // its Present), the recorder (to the present's submission), and from there to ready for the compositor (the GPU
    // finishing its queue; display timing: when it was shown less its margin, so plus a constant), with the GPU
    // time of the frame. Each part against its typical value (slow average): the part that grew is the cause.
    struct FrameRec {
        uint32_t id = 0;
        uint64_t seq = 0;
        int64_t frame_start = 0, game_present = 0, render_present = 0, submit = 0;
    };
    static constexpr int kFrameRecs = 128;
    FrameRec frame_recs_[kFrameRecs];
    struct GpuRec {
        uint64_t seq = 0;
        float ms = 0;
    } gpu_by_seq_[kFrameRecs];
    double typ_[5] = {0, 0, 0, 0, 0};  // game, render, recorder, to ready, GPU (ms)
    int explained_ = 0;
    int64_t explain_window_ = 0;
    std::atomic<uint64_t> cause_n_[5] = {};
    static constexpr const char* kPartNames[5] = {"game", "render thread", "recorder", "GPU queue", "GPU time"};
    bool FrameParts(uint32_t id, double* parts, int64_t shown_ready) {
        const FrameRec& fr = frame_recs_[id % kFrameRecs];
        if (fr.id != id || !fr.game_present || !fr.frame_start) return false;
        parts[0] = (fr.game_present - fr.frame_start) / 1e6;
        parts[1] = (fr.render_present - fr.game_present) / 1e6;
        parts[2] = (fr.submit - fr.render_present) / 1e6;
        parts[3] = shown_ready ? (shown_ready - fr.submit) / 1e6 : -1.0;
        // The frame's GPU time: every submission since the previous frame's present (the game's command lists, then
        // the present itself).
        const FrameRec& prev = frame_recs_[(id - 1) % kFrameRecs];
        parts[4] = -1.0;
        if (prev.id == id - 1 && prev.seq < fr.seq && fr.seq - prev.seq < kFrameRecs) {
            double sum = 0;
            bool all = true;
            for (uint64_t s = prev.seq + 1; s <= fr.seq; s++) {
                const GpuRec& g = gpu_by_seq_[s % kFrameRecs];
                if (g.seq == s) sum += g.ms;
                else all = false;
            }
            if (all) parts[4] = sum;
        }
        return true;
    }
    void ExplainFrame(const VkPastPresentationTimingGOOGLE& p, uint32_t prev_id, int64_t vp, bool early) {
        if (!mailbox_ || vp <= 0 || !p.earliestPresentTime) return;
        const double rd = vp / 1e6;
        const double margin = PinnedSlot(p.presentID) ? TrueMargin(p) : std::fmod(double(p.presentMargin) / 1e6, rd);
        double parts[5];
        if (!FrameParts(p.presentID, parts, int64_t(p.actualPresentTime) - int64_t(p.presentMargin))) return;
        const bool near_miss = margin < 0.15 * rd;
        const bool after_gap = prev_id && p.presentID > prev_id + 1;
        if (!near_miss && !after_gap) {  // a normal frame: the typical values
            for (int i = 0; i < 5; i++)
                if (parts[i] >= 0) typ_[i] = typ_[i] ? typ_[i] + 0.02 * (parts[i] - typ_[i]) : parts[i];
            return;
        }
        if (!typ_[0]) return;
        auto describe = [&](uint32_t id, const double* v, const char* what, bool by_early = false) {
            int worst = -1;
            double grew = 0;
            std::string s;
            for (int i = 0; i < 5; i++) {
                if (v[i] < 0) continue;
                const double d = v[i] - typ_[i];
                if (i != 4 && d > grew) {  // GPU time is inside the GPU queue part
                    grew = d;
                    worst = i;
                }
                char b[64];
                snprintf(b, sizeof b, "%s%s %.1f (%+.1f)", s.empty() ? "" : ", ", kPartNames[i], v[i], d);
                s += b;
            }
            if (worst == 3 && v[4] >= 0 && v[4] - typ_[4] > 0.5 * grew) worst = 4;  // the frame's own GPU time grew
            if (by_early) worst = -1;
            if (worst >= 0) cause_n_[worst]++;
            const int64_t now = SteadyNs();
            if (now - explain_window_ > 10'000'000'000) {
                explain_window_ = now;
                explained_ = 0;
            }
            if (explained_++ < 12)
                LOGI(kTag, "frame %u %s: ms (vs typical): %s -> %s", id, what, s.c_str(),
                     by_early ? "replaced by the next frame, which came a refresh early"
                              : worst >= 0 ? kPartNames[worst] : "nothing grew (the compositor?)");
        };
        if (after_gap)
            for (uint32_t id = prev_id + 1; id < p.presentID; id++) {
                double v[5];
                if (FrameParts(id, v, 0)) describe(id, v, "never shown", early);
            }
        if (near_miss) {
            char what[64];
            snprintf(what, sizeof what, "nearly missed (ready %.1f ms before the compositor)", margin);
            describe(p.presentID, parts, what);
        }
    }
    bool DisplayFed() const { return display_fed_at_ && SteadyNs() - display_fed_at_ < 300'000'000; }
    void PresentSlot(int i, const PresentJob& pj) {
        uint32_t idx = 0;
        const auto ta = std::chrono::steady_clock::now();
        VkResult r = vkAcquireNextImageKHR(device_, swapchain_, 1000000000ull, acquire_sem_, VK_NULL_HANDLE, &idx);
        t_acquire_.Add(ta);
        NoteLost(r, "vkAcquireNextImageKHR");
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
            if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_ERROR_SURFACE_LOST_KHR) {
                swapchain_dirty_ = true;
            } else {
                static std::atomic<bool> logged{false};
                if (!logged.exchange(true)) LOGW(kTag, "vkAcquireNextImageKHR failed: %d", r);
            }
            SubmitSlot(i, VK_NULL_HANDLE, VK_NULL_HANDLE);  // nothing to show; the slot's fence still signals
            return;
        }
        const VkImage sc = sc_images_[idx];
        CmdImageBarrier(cmd_, sc, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkClearColorValue black{};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        // Fit the game's frame into the screen, keeping its aspect ratio.
        const int dw = int(sc_extent_.width), dh = int(sc_extent_.height);
        int w = dw, h = pj.src ? int(int64_t(dw) * pj.sh / std::max(1, pj.sw)) : 0;
        if (h > dh) {
            h = dh;
            w = int(int64_t(dh) * pj.sw / std::max(1, pj.sh));
        }
        // Within a pixel of the whole image: all of it (and then no clear: the frame covers everything).
        if (pj.src && std::abs(w - dw) <= 1 && std::abs(h - dh) <= 1) {
            w = dw;
            h = dh;
        } else {
            vkCmdClearColorImage(cmd_, sc, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
            // The blit below writes the same image: without a barrier the two transfers may run in any order or
            // overlap. A Mali-G51 (driver 18.0) showed only black whenever the frame did not fill the screen (the
            // clear landed after the blit); newer drivers happened to keep the order.
            VkImageMemoryBarrier wb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            wb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            wb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            wb.oldLayout = wb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            wb.srcQueueFamilyIndex = wb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            wb.image = sc;
            wb.subresourceRange = range;
            vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                                 nullptr, 1, &wb);
        }
        if (pj.src) {
            const int x = (dw - w) / 2, y = (dh - h) / 2;
            VkImageBlit blit{};
            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit.srcOffsets[1] = {pj.sw, pj.sh, 1};
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit.dstOffsets[0] = {x, y, 0};
            blit.dstOffsets[1] = {x + w, y + h, 1};
            vkCmdBlitImage(cmd_, pj.src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                           &blit, w == pj.sw && h == pj.sh ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
        }
        const bool check = pj.src && PresentCheckRecord(sc, pj);
        const VkImageLayout sc_layout = check ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        // The touch controls on top (their render pass leaves the image ready to present).
        if (!TouchDraw(idx, sc, sc_layout)) CmdImageBarrier(cmd_, sc, sc_layout, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        MailboxHold();
        SubmitSlot(i, acquire_sem_, render_sem_);
        {
            FrameRec& fr = frame_recs_[(present_id_ + 1) % kFrameRecs];  // the ID this present gets below
            fr.id = present_id_ + 1;
            fr.seq = pj.seq;
            fr.frame_start = pj.frame_start;
            fr.game_present = pj.game_present;
            fr.render_present = pj.render_present;
            fr.submit = SteadyNs();
        }
        if (check) PresentCheckRead();
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &render_sem_;
        pi.swapchainCount = 1;
        pi.pSwapchains = &swapchain_;
        pi.pImageIndices = &idx;
        ++present_id_;
        VkPresentTimeGOOGLE ptime{present_id_, PinnedPresentTime(present_id_, pj.frame_slot)};
        VkPresentTimesInfoGOOGLE ptimes{VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE};
        if (display_timing_) {
            ptimes.swapchainCount = 1;
            ptimes.pTimes = &ptime;
            pi.pNext = &ptimes;
        }
        const auto tp = std::chrono::steady_clock::now();
        r = vkQueuePresentKHR(queue_, &pi);
        t_present_.Add(tp);
        CollectDisplayTiming();
        NoteLost(r, "vkQueuePresentKHR");
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_ERROR_SURFACE_LOST_KHR) {
            swapchain_dirty_ = true;
        } else if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true)) LOGW(kTag, "vkQueuePresentKHR failed: %d", r);
        }
    }

    // ======================================================================================================
    // device
    // ======================================================================================================
    // A custom driver (settings gpu_driver) that loads but cannot make an instance or a device on this GPU (for
    // example malisx2 or Turnip on a GPU they do not support): the system driver is used instead of no graphics.
    bool EnsureDevice() {
        if (device_) return true;
        if (init_failed_) return false;
        if (EnsureDeviceOnce()) return true;
        if (!g_custom_driver || device_) return false;
        LOGW(kTag, "custom GPU driver %s could not start on this GPU: using the system driver",
             GetRuntime().config.gpu_driver.c_str());
        if (instance_ && vkDestroyInstance) vkDestroyInstance(instance_, nullptr);
        instance_ = VK_NULL_HANDLE;
        phys_ = VK_NULL_HANDLE;
        g_system_driver_only = true;
        g_vk_lib_state = 0;
        init_failed_ = false;
        // The failed driver stays loaded for this run (a library cannot be safely unloaded once its code ran):
        // from the next start on, the system driver alone (two Mali drivers in one process: a crash in a driver
        // thread, vivo / Mali-G925 with malisx2).
        if (dsr::platform::SaveSetting("gpu_driver", "system")) {
            LOGW(kTag, "gpu_driver set back to system in settings.txt for the next start");
            char notice[160];
            snprintf(notice, sizeof(notice), "GPU driver %s does not work on this GPU: switched to System",
                     GetRuntime().config.gpu_driver.c_str());
            dsr::platform::ShowNotice(notice);
        }
        return EnsureDeviceOnce();
    }
    bool EnsureDeviceOnce() {
        if (device_) return true;
        if (init_failed_) return false;
        init_failed_ = true;  // cleared on success
        if (!LoadVulkanLibrary()) {
            LOGE(kTag, "no Vulkan driver — continuing without graphics");
            return false;
        }
        uint32_t inst_version = VK_API_VERSION_1_1;
        auto enum_version = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
            vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"));
        if (enum_version) enum_version(&inst_version);
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "DSR Native";
        app.apiVersion = std::min<uint32_t>(inst_version, VK_API_VERSION_1_3);
        const char* inst_ext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME};
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &app;
        ici.enabledExtensionCount = 2;
        ici.ppEnabledExtensionNames = inst_ext;
        VkResult r = vkCreateInstance(&ici, nullptr, &instance_);
        if (r != VK_SUCCESS) {
            LOGE(kTag, "vkCreateInstance failed: %d — continuing without graphics", r);
            return false;
        }
        LoadInstanceFunctions(instance_);
        uint32_t n = 0;
        vkEnumeratePhysicalDevices(instance_, &n, nullptr);
        if (!n) {
            LOGE(kTag, "no Vulkan GPU found — continuing without graphics");
            return false;
        }
        std::vector<VkPhysicalDevice> pds(n);
        vkEnumeratePhysicalDevices(instance_, &n, pds.data());
        phys_ = pds[0];
        vkGetPhysicalDeviceProperties(phys_, &props_);
        LOGI(kTag, "GPU: %s, Vulkan %u.%u.%u, driver 0x%x (%u.%u)", props_.deviceName, VK_VERSION_MAJOR(props_.apiVersion),
             VK_VERSION_MINOR(props_.apiVersion), VK_VERSION_PATCH(props_.apiVersion), props_.driverVersion,
             VK_VERSION_MAJOR(props_.driverVersion), VK_VERSION_MINOR(props_.driverVersion));
        // mali_bc (Mali only, experimental; the BC support of the malisx2 driver): 0 = native BC when the driver
        // reports it (malisx2 does on Mali-G52 / G57 / G610), 1 = the same after a test of every BC format (then BC
        // textures are used as they are), 2 = never native BC on Mali: converted to ASTC / ETC2 / decoded.
        is_mali_ = props_.vendorID == 0x13B5 || strstr(props_.deviceName, "Mali") != nullptr;
        mali_bc_ = is_mali_ ? GetRuntime().config.mali_bc : 0;
        // Qualcomm's Adreno 6xx drivers (512.x before 512.514) do not expose the BC texture formats the GPU
        // supports; BCeNabler (libadrenotools) patches the driver in memory to expose them, which saves the
        // software decoding (and BC6H/BC7 then look right).
        if (GetRuntime().config.bc_enabler) {
            const adrenotools_bcn_type bcn = adrenotools_get_bcn_type(
                VK_VERSION_MAJOR(props_.driverVersion), VK_VERSION_MINOR(props_.driverVersion), props_.vendorID);
            if (bcn == ADRENOTOOLS_BCN_PATCH) {
                // Once per process: the driver stays patched in memory for a renderer made after a lost GPU.
                static int patched = -1;
                if (patched < 0) {
                    patched = adrenotools_patch_bcn(reinterpret_cast<void*>(vkGetPhysicalDeviceFormatProperties)) ? 1 : 0;
                    LOGI(kTag, "BC textures: driver patched by BCeNabler: %s", patched ? "ok" : "FAILED");
                }
                bc_patched_ = patched == 1;
            }
        }
        vkGetPhysicalDeviceMemoryProperties(phys_, &mem_props_);

        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(phys_, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qf(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(phys_, &qn, qf.data());
        family_ = UINT32_MAX;
        for (uint32_t i = 0; i < qn; i++)
            if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                family_ = i;
                break;
            }
        if (family_ == UINT32_MAX) {
            LOGE(kTag, "no graphics queue — continuing without graphics");
            return false;
        }

        // Features: dynamic rendering is required for draws; the rest are used when present.
        VkPhysicalDeviceVulkan13Features have13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceFeatures2 have{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        const bool v13 = VK_API_VERSION_MINOR(props_.apiVersion) >= 3 && VK_API_VERSION_MINOR(app.apiVersion) >= 3;
        if (v13) have.pNext = &have13;
        vkGetPhysicalDeviceFeatures2(phys_, &have);
        VkPhysicalDeviceFeatures en{};
        en.textureCompressionBC = have.features.textureCompressionBC && mali_bc_ != 2;
        en.textureCompressionETC2 = have.features.textureCompressionETC2;
        en.textureCompressionASTC_LDR = have.features.textureCompressionASTC_LDR;
        en.samplerAnisotropy = have.features.samplerAnisotropy;
        en.shaderImageGatherExtended = have.features.shaderImageGatherExtended;
        en.fillModeNonSolid = have.features.fillModeNonSolid;
        en.independentBlend = have.features.independentBlend;
        en.dualSrcBlend = have.features.dualSrcBlend;
        en.imageCubeArray = have.features.imageCubeArray;
        en.depthClamp = have.features.depthClamp;
        en.depthBiasClamp = have.features.depthBiasClamp;
        en.fragmentStoresAndAtomics = have.features.fragmentStoresAndAtomics;
        en.geometryShader = have.features.geometryShader;  // gl_PrimitiveID in fragment shaders
        en.shaderStorageImageWriteWithoutFormat = have.features.shaderStorageImageWriteWithoutFormat;
        features_ = en;
        VkPhysicalDeviceVulkan13Features en13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        en13.dynamicRendering = have13.dynamicRendering;
        VkPhysicalDeviceFeatures2 en2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        en2.features = en;
        if (v13) en2.pNext = &en13;
        LOGI(kTag, "features: dynamic rendering %d, BC textures %d, ETC2 textures %d, anisotropy %d, gather-extended %d",
             int(en13.dynamicRendering), int(en.textureCompressionBC), int(en.textureCompressionETC2),
             int(en.samplerAnisotropy), int(en.shaderImageGatherExtended));

        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qci.queueFamilyIndex = family_;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;
        const char* dev_ext[3] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, nullptr, nullptr};
        uint32_t ndev_ext = 1;
        // VK_GOOGLE_display_timing (Android's swapchain has it): when each frame really reached the screen, for the
        // frame-time graph and the "on screen" stats (drops and repeats the compositor makes, seen nowhere else).
        {
            uint32_t n = 0;
            vkEnumerateDeviceExtensionProperties(phys_, nullptr, &n, nullptr);
            std::vector<VkExtensionProperties> exts(n);
            vkEnumerateDeviceExtensionProperties(phys_, nullptr, &n, exts.data());
            for (const VkExtensionProperties& e : exts)
                if (!strcmp(e.extensionName, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME)) {
                    dev_ext[ndev_ext++] = VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME;
                    display_timing_ = true;
                }
        }
        // Image format lists (core in 1.2): with them, sRGB/linear-viewable images keep their compression.
        format_list_ = VK_API_VERSION_MINOR(props_.apiVersion) >= 2;
        if (false) {  // VK_KHR_image_format_list on Vulkan 1.1 (Adreno 630): glitches (purple streaks); not used
            uint32_t n = 0;
            vkEnumerateDeviceExtensionProperties(phys_, nullptr, &n, nullptr);
            std::vector<VkExtensionProperties> exts(n);
            vkEnumerateDeviceExtensionProperties(phys_, nullptr, &n, exts.data());
            for (const VkExtensionProperties& e : exts)
                if (!strcmp(e.extensionName, VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME)) {
                    dev_ext[ndev_ext++] = VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME;
                    format_list_ = true;
                }
            LOGI(kTag, "image format lists: %s", format_list_ ? "VK_KHR_image_format_list" : "not available");
        }
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        dci.pNext = &en2;
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = ndev_ext;
        dci.ppEnabledExtensionNames = dev_ext;
        r = vkCreateDevice(phys_, &dci, nullptr, &device_);
        if (r != VK_SUCCESS) {
            LOGE(kTag, "vkCreateDevice failed: %d — continuing without graphics", r);
            device_ = VK_NULL_HANDLE;
            return false;
        }
        LoadDeviceFunctions(device_);
        if (display_timing_) {
            get_past_timing_ = reinterpret_cast<PFN_vkGetPastPresentationTimingGOOGLE>(
                vkGetDeviceProcAddr(device_, "vkGetPastPresentationTimingGOOGLE"));
            display_timing_ = get_past_timing_ != nullptr;
        }
        LOGI(kTag, "display timing (VK_GOOGLE_display_timing): %s", display_timing_ ? "on" : "not offered");
        ProbePatchedBc();
        // A driver may take BC formats one by one without the global feature (malisx2 0.6 on Mali-G57 does for
        // BC1 / BC3): that GPU has BC too (performance mode then does not force texture_mip_skip on).
        bool native_bc = false;
        if (mali_bc_ != 2)
            for (VkFormat f : {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC3_UNORM_BLOCK}) {
                VkFormatProperties p;
                vkGetPhysicalDeviceFormatProperties(phys_, f, &p);
                const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
                if ((p.optimalTilingFeatures & need) == need) native_bc = true;
            }
        dsr::SetGpuHasBc(features_.textureCompressionBC || bc_forced_ || native_bc);
        mip_skip_ = dsr::GetRuntime().config.texture_mip_skip > 0;
        load_skip_ = dsr::GetRuntime().config.pass_load_skip;
        ChooseStagingMemory();
        if (mip_skip_) LOGI(kTag, "texture_mip_skip: big BC textures are loaded without their most detailed level");
        if (const int rw = dsr::GetRuntime().config.render_width, rh = dsr::GetRuntime().config.render_height;
            (rw != 1280 || rh != 720) && rw > 0 && rh > 0 && dsr::GetRuntime().config.hud_box) {
            // The largest 16:9 box in the frame (the whole frame at 16:9, e.g. with a render scale).
            hud_box_w_ = std::min(rw, rh * 16 / 9);
            hud_box_h_ = std::min(rh, hud_box_w_ * 9 / 16);
            LOGI(kTag, "aspect ratio: HUD and menus drawn in a centred %dx%d box of the %dx720 frame", hud_box_w_,
                 hud_box_h_, rw);
        }
        // FXAA and FSR 1 work on the image the HUD is drawn into (the 3D picture filtered into it). FSR 1 enlarges, so
        // it makes that image screen-sized like sharp_hud; FXAA alone keeps it at the game's size (a Mali G68 log:
        // FXAA at 720p, then enlarged to 1080p with the HUD drawn there, ~13 ms a frame more than without FXAA).
        if (const dsr::RuntimeConfig& rc = dsr::GetRuntime().config; rc.sharp_hud || rc.fxaa || rc.fsr) {
            const int rw = rc.render_width, rh = rc.render_height;
            const bool postfx = rc.fxaa || rc.fsr;
            // Performance mode caps the screen-sized image at 720 lines: at 1080 the enlarge, FSR/FXAA and the HUD
            // draws cost a slow GPU about what a 0.75 render scale saves (a Mali G68 log: 1922x1080, ~28 ms frames).
            const int cap_h = rc.performance_mode ? 720 : 1080;
            const int target_h =
                (rc.sharp_hud || rc.fsr)
                    ? std::max(std::min(rc.screen_height > 0 ? rc.screen_height : 1080, cap_h), postfx ? rh : 0)
                    : rh;
            if (rc.performance_mode && target_h <= 720)
                LOGI(kTag, "sharp_hud: performance_mode, the HUD and post-processing image is capped at 720 lines");
            if (rc.render_scale >= 0.999f && !postfx) {
                LOGI(kTag, "sharp_hud: off at a 100%% render resolution (only used below it)");
            } else if (rw > 0 && rh > 0 && (target_h > rh || (postfx && target_h == rh))) {
                sharp_rw_ = rw;
                sharp_rh_ = rh;
                sharp_h_ = target_h;
                sharp_w_ = std::min(4096, int(std::lround(double(target_h) * rw / rh)) & ~1);
                sharp_full_h_ = sharp_h_;  // adaptive_output steps down from here
                sharp_full_w_ = sharp_w_;
                LOGI(kTag, "sharp_hud: the game renders at %dx%d, its HUD, menus and text are drawn at %dx%d%s%s",
                     rw, rh, sharp_w_, sharp_h_, rc.fxaa ? (rc.fxaa >= 2 ? ", FXAA quality" : ", FXAA fast") : "",
                     rc.fsr ? ", FSR 1" : "");
            } else {
                LOGI(kTag, "sharp_hud: off, the render size (%dx%d) is already as sharp as the screen allows (%d lines)", rw,
                     rh, target_h);
            }
        }
        // Samsung Xclipse (AMD RDNA based, Galaxy A55's Xclipse 530, driver 24.0): with dynamic rendering, depth
        // was only written in the top-left part of the screen, the size of the previous depth target (the depth
        // pre-pass and main pass at 1280x720 kept depth only where x < 640 and y < 360 after 640x360 depth passes),
        // so fog, ambient occlusion and lighting were wrong over the rest. Render pass objects fix it (tester).
        const bool xclipse = props_.vendorID == 0x144D || strstr(props_.deviceName, "Xclipse") != nullptr;
        if (en13.dynamicRendering && dsr::GetRuntime().config.render_pass_objects)
            LOGI(kTag, "settings render_pass_objects = 1: render pass objects instead of the driver's dynamic rendering");
        else if (en13.dynamicRendering && xclipse)
            LOGI(kTag, "Samsung Xclipse: render pass objects instead of the driver's dynamic rendering (depth was "
                       "only written in part of the screen with it)");
        else if (en13.dynamicRendering) {
            begin_rendering_ = reinterpret_cast<PFN_vkCmdBeginRendering>(vkGetDeviceProcAddr(device_, "vkCmdBeginRendering"));
            end_rendering_ = reinterpret_cast<PFN_vkCmdEndRendering>(vkGetDeviceProcAddr(device_, "vkCmdEndRendering"));
        }
        if (dsr::GetRuntime().config.bc_astc)
            LOGI(kTag, "settings bc_astc = 1 (experimental): %s", features_.textureCompressionASTC_LDR
                     ? (features_.textureCompressionBC ? "the GPU samples BC textures itself: ASTC not needed"
                                                       : "BC textures re-encoded as ASTC (BC5 as luminance + alpha)")
                     : "the GPU has no ASTC textures: ETC2 / decoded as before");
        mali_barriers_ = dsr::GetRuntime().config.mali_barriers;
        if (mali_barriers_)
            LOGI(kTag, "settings mali_barriers = 1: narrow layout barriers, render targets readable when their pass ends");
        // mali_tile_turbo (experimental, Mali only; from PR #73 by Dann-os3d): see LayoutScope.
        const bool is_mali = is_mali_;
        tile_turbo_ = dsr::GetRuntime().config.mali_tile_turbo && is_mali;
        late_depth_ = dsr::GetRuntime().config.late_depth;
        no_bloom_ = dsr::GetRuntime().config.lighter_post_fx;
        if (late_depth_) LOGI(kTag, "settings late_depth = 1: depth read by shaders is copied at pass ends (no split)");
        if (tile_turbo_)
            LOGI(kTag, "settings mali_tile_turbo = 1: layout-scoped barriers (unknown layouts keep the full barrier)");
        else if (dsr::GetRuntime().config.mali_tile_turbo)
            LOGI(kTag, "settings mali_tile_turbo = 1 ignored: not a Mali GPU");
        if (!begin_rendering_ || !end_rendering_) {
            // Older drivers (Vulkan 1.1, e.g. Adreno 6xx on Android 10/11): render pass and framebuffer objects.
            begin_rendering_ = nullptr;
            end_rendering_ = nullptr;
            rp_fallback_ = true;
            lean_images_ = dsr::GetRuntime().config.gpu_compression;
            LOGI(kTag, "no dynamic rendering: using render pass objects instead%s",
                 lean_images_ ? "; storage usage only on images written as storage images" : "");
        }

        vkGetDeviceQueue(device_, family_, 0, &queue_);
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = family_;
        vkCreateCommandPool(device_, &pci, nullptr, &pool_);
        CreateProgressBuffer();
        // Two sets of per-submission resources: the GPU executes one while the next is recorded.
        for (Slot& sl : slots_) {
            VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cai.commandPool = pool_;
            cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cai.commandBufferCount = 1;
            vkAllocateCommandBuffers(device_, &cai, &sl.cmd);
            VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            vkCreateFence(device_, &fci, nullptr, &sl.fence);
            if (props_.limits.timestampComputeAndGraphics) {
                VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
                qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
                qi.queryCount = 2;
                if (vkCreateQueryPool(device_, &qi, nullptr, &sl.ts) != VK_SUCCESS) sl.ts = VK_NULL_HANDLE;
            }
            if (dsr::GetRuntime().config.skip_hidden) {
                VkQueryPoolCreateInfo oi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
                oi.queryType = VK_QUERY_TYPE_OCCLUSION;
                oi.queryCount = kOccQueries;
                if (vkCreateQueryPool(device_, &oi, nullptr, &sl.occ) != VK_SUCCESS) sl.occ = VK_NULL_HANDLE;
            }
            desc_pool_ = MakeDescriptorPool();
            if (!CreateStream() || !desc_pool_) return false;
            if (!persist_pool_) CreatePersistentPool();
            sl.stream = stream_;
            sl.mem = stream_memory_;
            sl.ptr = stream_ptr_;
            sl.pool = desc_pool_;
        }
        UseSlot(0);
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        vkCreateSemaphore(device_, &sci, nullptr, &acquire_sem_);
        vkCreateSemaphore(device_, &sci, nullptr, &render_sem_);
        dsr::spv::g_safe_spirv = dsr::GetRuntime().config.pvr_safe;
        OpenShaderCache();
        if (dsr::GetRuntime().config.pvr_safe)
            LOGI(kTag, "pvr_safe: plainer shaders (no debug names, no invariant position, no variable "
                       "initializers), no pipeline cache");
        else
            LoadPipelineCache();
        VerifyBc1Astc();
        init_failed_ = false;
        LOGI(kTag, "device ready (queue family %u)", family_);
        return true;
    }

    // Memory for the per-frame staging buffers (the slots' streams, the geometry cache): see settings staging_memory.
    VkMemoryPropertyFlags staging_flags_ = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    void ChooseStagingMemory() {
        std::string types;
        bool cached_coherent = false;
        for (uint32_t i = 0; i < mem_props_.memoryTypeCount; i++) {
            const VkMemoryPropertyFlags f = mem_props_.memoryTypes[i].propertyFlags;
            char t[64];
            snprintf(t, sizeof(t), " %u:%s%s%s%s", i, f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "D" : "",
                     f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? "V" : "", f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT ? "C" : "",
                     f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "$" : "");
            types += t;
            const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                               VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
            if ((f & want) == want) cached_coherent = true;
        }
        const std::string& mode = dsr::GetRuntime().config.staging_memory;
        const bool adreno = props_.vendorID == 0x5143;
        const bool cached = cached_coherent && (mode == "cached" || (mode != "uncached" && adreno));
        if (cached) staging_flags_ |= VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        LOGI(kTag, "memory types (D device-local, V host-visible, C coherent, $ cached):%s | staging memory: %s "
             "(staging_memory %s)", types.c_str(), cached ? "cached" : "first host-visible", mode.c_str());
    }
    // A host-visible, coherent type for staging buffers: cached as chosen above where the buffer allows it.
    uint32_t StagingMemory(uint32_t bits) {
        for (uint32_t i = 0; i < mem_props_.memoryTypeCount; i++)
            if ((bits & (1u << i)) && (mem_props_.memoryTypes[i].propertyFlags & staging_flags_) == staging_flags_) return i;
        return FindMemory(bits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    }
    uint32_t FindMemory(uint32_t bits, VkMemoryPropertyFlags want) {
        for (uint32_t i = 0; i < mem_props_.memoryTypeCount; i++)
            if ((bits & (1u << i)) && (mem_props_.memoryTypes[i].propertyFlags & want) == want) return i;
        for (uint32_t i = 0; i < mem_props_.memoryTypeCount; i++)
            if (bits & (1u << i)) return i;
        return 0;
    }

    // ---- streaming buffer: per-list copies of vertex/index/uniform data and upload staging -------------------
    bool CreateStream() {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = kStreamSize + kMaxUniformRange;  // slack: a uniform range may start anywhere in the stream
        bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                   VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                   VK_BUFFER_USAGE_TRANSFER_DST_BIT;  // destination of texture -> buffer readbacks
        if (vkCreateBuffer(device_, &bi, nullptr, &stream_) != VK_SUCCESS) return false;
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(device_, stream_, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = StagingMemory(req.memoryTypeBits);
        if (vkAllocateMemory(device_, &ai, nullptr, &stream_memory_) != VK_SUCCESS) return false;
        vkBindBufferMemory(device_, stream_, stream_memory_, 0);
        void* p = nullptr;
        if (vkMapMemory(device_, stream_memory_, 0, kStreamSize + kMaxUniformRange, 0, &p) != VK_SUCCESS) return false;
        stream_ptr_ = static_cast<uint8_t*>(p);
        // A zero-filled uniform range for constant buffers the game did not bind.
        zero_offset_ = 0;
        memset(stream_ptr_, 0, kMaxUniformRange);
        return true;
    }
    // Returns the offset of `size` bytes in the stream (aligned), flushing the current list if full.
    // Callers must not hold offsets across a call that may flush (see PrepareDraw).
    VkDeviceSize StreamAlloc(VkDeviceSize size, VkDeviceSize align, bool* flushed = nullptr) {
        if (size > kStreamSize - kMaxUniformRange) return VK_WHOLE_SIZE;
        VkDeviceSize off = (stream_off_ + align - 1) / align * align;
        if (off + size > kStreamSize) {
            Flush();
            if (flushed) *flushed = true;
            off = (stream_off_ + align - 1) / align * align;
        }
        stream_off_ = off + size;
        return off;
    }
    VkDeviceSize StreamRemaining() const { return kStreamSize - stream_off_; }

    // Compiled pipelines are kept on disk so a second run does not stall on them.
    // One file per driver (its pipeline cache UUID): a cache written by another driver (e.g. Turnip, then the
    // phone's own) is never handed to this one. Drivers should reject foreign data themselves, but a stock Adreno
    // driver given Turnip's cache drew garbled geometry.
    std::string PipelineCachePath() const {
        const std::string& dir = dsr::GetRuntime().config.cache_dir;
        if (dir.empty()) return std::string();
        char id[40];
        snprintf(id, sizeof(id), "%08x_", props_.driverVersion);
        for (int i = 0; i < 8; i++) snprintf(id + 9 + i * 2, 3, "%02x", props_.pipelineCacheUUID[i]);
        return dir + "/vk_pipelines_" + id + ".bin";
    }
    // The header Vulkan defines for pipeline cache data: this device and driver, or nothing.
    bool PipelineCacheMatches(const std::vector<uint8_t>& d) const {
        if (d.size() < 32) return false;
        uint32_t h[4];
        memcpy(h, d.data(), sizeof(h));
        return h[0] >= 32 && h[1] == VK_PIPELINE_CACHE_HEADER_VERSION_ONE && h[2] == props_.vendorID &&
               h[3] == props_.deviceID && memcmp(d.data() + 16, props_.pipelineCacheUUID, VK_UUID_SIZE) == 0;
    }
    void LoadPipelineCache() {
        std::vector<uint8_t> data;
        const std::string path = PipelineCachePath();
        if (FILE* f = path.empty() ? nullptr : fopen(path.c_str(), "rb")) {
            fseek(f, 0, SEEK_END);
            long n = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (n > 0 && n < (256l << 20)) {
                data.resize(size_t(n));
                if (fread(data.data(), 1, data.size(), f) != data.size()) data.clear();
            }
            fclose(f);
        }
        if (!data.empty() && !PipelineCacheMatches(data)) {
            LOGW(kTag, "pipeline cache %s was written by another GPU driver: not used", path.c_str());
            data.clear();
        }
        // The single file of earlier versions (any driver): no longer read.
        const std::string& dir = dsr::GetRuntime().config.cache_dir;
        if (!dir.empty()) remove((dir + "/vk_pipelines.bin").c_str());
        VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        ci.initialDataSize = data.size();
        ci.pInitialData = data.empty() ? nullptr : data.data();
        if (vkCreatePipelineCache(device_, &ci, nullptr, &pipeline_cache_) != VK_SUCCESS) {
            ci.initialDataSize = 0;
            ci.pInitialData = nullptr;
            vkCreatePipelineCache(device_, &ci, nullptr, &pipeline_cache_);
        }
        LOGI(kTag, "pipeline cache: %zu bytes loaded", data.size());
    }
    // Written on a background thread: fetching the cache data (megabytes) and writing the file took the render
    // thread tens of milliseconds, 10 s after new scenery came into view (a stutter).
    std::atomic<bool> cache_saving_{false};
    void OpenShaderCache() {
        const std::string& dir = dsr::GetRuntime().config.cache_dir;
        static bool logged = false;
        if (dir.empty()) return;
        shader::ShaderDiskCache& c = shader::DiskCache();
        const bool ok = c.Open(dir + "/shaders_spirv.bin", DSR_BUILD_ID, dsr::spv::g_safe_spirv ? 1u : 0u);
        if (!logged) {
            logged = true;
            if (!ok) LOGW(kTag, "shader disk cache: %s/shaders_spirv.bin cannot be opened: shaders translated each session",
                          dir.c_str());
            else LOGI(kTag, "shader disk cache: %zu translated shaders on disk%s", c.Entries(),
                      c.StartedOver() ? " (started over: written by another build or setting)" : "");
        }
    }
    // New translations written on a background thread (with the 10 s report).
    void SaveShaderCache() {
        if (shader_cache_saving_.exchange(true)) return;
        std::thread([this] {
            shader::DiskCache().Flush();
            shader_cache_saving_ = false;
        }).detach();
    }
    void SavePipelineCache() {
        if (!pipeline_cache_ || cache_saving_.exchange(true)) return;
        std::thread([this] {
            WritePipelineCache();
            cache_saving_ = false;
        }).detach();
    }
    void WritePipelineCache() {
        const std::string path = PipelineCachePath();
        if (!pipeline_cache_ || path.empty()) return;
        size_t n = 0;
        if (vkGetPipelineCacheData(device_, pipeline_cache_, &n, nullptr) != VK_SUCCESS || !n) return;
        std::vector<uint8_t> data(n);
        if (vkGetPipelineCacheData(device_, pipeline_cache_, &n, data.data()) != VK_SUCCESS) return;
        const std::string tmp = path + ".tmp";
        if (FILE* f = fopen(tmp.c_str(), "wb")) {
            const bool ok = fwrite(data.data(), 1, n, f) == n;
            fclose(f);
            if (ok) rename(tmp.c_str(), path.c_str());
        }
    }

    bool CreatePersistentPool() {
        VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 32768},
                                        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 65536},
                                        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2048},
                                        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 65536}};
        VkDescriptorPoolCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = 16384;
        ci.poolSizeCount = 4;
        ci.pPoolSizes = sizes;
        if (vkCreateDescriptorPool(device_, &ci, nullptr, &persist_pool_) != VK_SUCCESS) persist_pool_ = VK_NULL_HANDLE;
        return true;
    }
    VkDescriptorPool MakeDescriptorPool() {
        LOGI(kTag, "uniform buffers: up to %u with dynamic offsets per pipeline layout, alignment %llu, range %u",
             props_.limits.maxDescriptorSetUniformBuffersDynamic,
             (unsigned long long)props_.limits.minUniformBufferOffsetAlignment, props_.limits.maxUniformBufferRange);
        VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16384},
                                        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16384},
                                        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1024},
                                        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 16384}};
        VkDescriptorPoolCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = 4096;
        ci.poolSizeCount = 4;
        ci.pPoolSizes = sizes;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        if (vkCreateDescriptorPool(device_, &ci, nullptr, &pool) != VK_SUCCESS) return VK_NULL_HANDLE;
        return pool;
    }

    // The current slot starts over: its stream (render thread) and its descriptor pools (recorder, in order with
    // the commands; the slot's earlier submission has finished on the GPU).
    void ResetTransient() {
        stream_off_ = kMaxUniformRange;  // [0, 64K) is the zero buffer
        stream_cache_.Clear();
        Rec([this, i = slot_](VkCommandBuffer) {
            Slot& sl = slots_[i];
            rec_slot_ = i;
            desc_pool_ = sl.pool;
            vkResetDescriptorPool(device_, sl.pool, 0);
            for (size_t k = 0; k < sl.extra_used; k++) vkResetDescriptorPool(device_, sl.extra_pools[k], 0);
            sl.extra_used = 0;
            for (VkFramebuffer fb : sl.framebuffers) vkDestroyFramebuffer(device_, fb, nullptr);
            sl.framebuffers.clear();
            desc_cache_.Clear();
        });
    }
    void Begin() {
        if (recording_) return;
        BeginCommands();
        recording_ = true;
    }
    // Submit what is recorded so far and start over (streaming buffer / descriptors exhausted).
    void Flush() {
        if (!recording_) return;
        slots_[slot_].partial = true;  // the list goes on in the next submission
        EndRendering();
        SubmitAndWait(VK_NULL_HANDLE, VK_NULL_HANDLE);
        CollectOcclusion(slots_[slot_]);  // done on the GPU; the same slot's queries are reset by Begin
        recording_ = false;
        Begin();
        flushes_++;
    }

    // ======================================================================================================
    // swapchain
    // ======================================================================================================
    void DestroySwapchain(bool and_surface) {
        if (device_) vkDeviceWaitIdle(device_);
        last_shown_ns_ = 0;
        last_fed_id_ = 0;
        TouchReleaseSwapchain();
        if (swapchain_) vkDestroySwapchainKHR(device_, swapchain_, nullptr);
        swapchain_ = VK_NULL_HANDLE;
        sc_images_.clear();
        if (and_surface && surface_) {
            vkDestroySurfaceKHR(instance_, surface_, nullptr);
            surface_ = VK_NULL_HANDLE;
        }
    }

    // Tells Android the frame rate we present at, so the display runs at a rate that is a multiple of it (on a
    // 120 Hz or 90 Hz panel, 60 fps frames otherwise land on uneven numbers of refreshes: smooth video and
    // camera pans judder). ANativeWindow_setFrameRate is API 30+: looked up at run time.
    void SetWindowFrameRate() {
        using Fn = int32_t (*)(ANativeWindow*, float, int8_t);
        // Looked up in libandroid.so itself: it is not in the global symbol scope our library sees, so a lookup
        // with RTLD_DEFAULT failed on every device (an AYN Thor on Android 13 logged "not available"), and the
        // display kept its own rate (60 fps frames on a faster panel: judder in camera pans).
        static Fn fn = [] {
            void* lib = dlopen("libandroid.so", RTLD_NOW | RTLD_NOLOAD);
            if (!lib) lib = dlopen("libandroid.so", RTLD_NOW);
            void* f = lib ? dlsym(lib, "ANativeWindow_setFrameRate") : nullptr;
            if (!f) f = dlsym(RTLD_DEFAULT, "ANativeWindow_setFrameRate");
            return reinterpret_cast<Fn>(f);
        }();
        const float fps = float(dsr::FixedFps(dsr::GetRuntime().config));
        if (!fn) {
            LOGI(kTag, "ANativeWindow_setFrameRate not available: display rate left to the system");
            return;
        }
        window_fps_ = int(fps);
        const int32_t r = fn(static_cast<ANativeWindow*>(window_), fps, 1 /* FIXED_SOURCE */);
        LOGI(kTag, "window frame rate set to %.0f fps (fixed source): %s", fps, r == 0 ? "ok" : "refused");
    }
    // `present_mode` setting. FIFO is the only mode every device must offer, so it is the fallback.
    // 30 fps with mailbox and synced pacing: the swapchain is FIFO instead, and each frame is held to its refresh
    // (PinnedPresentTime). In mailbox a held frame waits in the queue from its present (handed over ~25 ms before
    // the GPU is done) until its refresh, longer than a frame period once frames aim a refresh early, and the next
    // present replaced it: up to 121 frames a 10 s never shown, 30 fps on the counter and ~20 on screen (Thor 14:39
    // log). FIFO never replaces a frame; the frame limiter keeps one frame in it at a time, so it adds no backlog.
    // Frames held to their refresh: a fixed cap of 30 (or less), synced pacing. In FIFO only.
    static bool HoldWanted() {
        const dsr::RuntimeConfig& c = dsr::GetRuntime().config;
        return c.mailbox_pacing && !c.dynamic_fps && !c.unlocked_fps && dsr::FixedFps(c) <= 30;
    }
    // present_mode mailbox: the swapchain is made FIFO for that, once the screen's refresh times are known (without
    // them nothing is held and mailbox is better).
    bool WantFifoHold() const {
        int64_t vs, vp;
        return dsr::GetRuntime().config.present_mode == "mailbox" && HoldWanted() && g_vsync.Get(&vs, &vp);
    }
    bool sc_fifo_ = false, sc_mailbox_ = false;  // the swapchain's present mode
    bool fifo_switched_ = false;                 // made FIFO instead of mailbox (WantFifoHold when it was made)
    std::atomic<bool> fifo_hold_{false};         // frames are held (FIFO and HoldWanted), see UpdatePacingMode
    // Once per frame (render thread): what the swapchain and the frame rate cap make of the pacing.
    void UpdatePacingMode() {
        const bool hold = sc_fifo_ && HoldWanted();
        const bool synced = (sc_mailbox_ || hold) && dsr::GetRuntime().config.mailbox_pacing;
        if (synced) g_vsync.Start();
        mailbox_ = synced;
        if (hold != fifo_hold_) {
            fifo_hold_ = hold;
            pin_reset_req_ = true;  // done on the recorder (PinnedPresentTime), which uses that state
            LOGI(kTag, hold ? "frame pacing: fifo at a cap of 30, each frame held to its refresh"
                            : "frame pacing: frames no longer held to their refresh");
        }
        dsr::SetPacingHold(hold && synced);
    }
    VkPresentModeKHR ChoosePresentMode() {
        const std::string& want = dsr::GetRuntime().config.present_mode;
        VkPresentModeKHR m = VK_PRESENT_MODE_FIFO_KHR;
        if (want == "mailbox") {
            if (!WantFifoHold()) m = VK_PRESENT_MODE_MAILBOX_KHR;
        } else if (want == "immediate") m = VK_PRESENT_MODE_IMMEDIATE_KHR;
        else if (want == "fifo_relaxed") m = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
        else if (want != "fifo") LOGW(kTag, "present_mode '%s' not recognised: using fifo", want.c_str());
        uint32_t n = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(phys_, surface_, &n, nullptr);
        std::vector<VkPresentModeKHR> modes(n);
        if (n) vkGetPhysicalDeviceSurfacePresentModesKHR(phys_, surface_, &n, modes.data());
        std::string offered;
        for (VkPresentModeKHR x : modes) {
            static const char* kNames[] = {"immediate", "mailbox", "fifo", "fifo_relaxed"};
            offered += x <= 3                                                ? kNames[x]
                       : x == VK_PRESENT_MODE_SHARED_DEMAND_REFRESH_KHR     ? "shared_demand_refresh"
                       : x == VK_PRESENT_MODE_SHARED_CONTINUOUS_REFRESH_KHR ? "shared_continuous_refresh"
                                                                            : std::to_string(int(x)).c_str();
            offered += ' ';
        }
        const bool ok = std::find(modes.begin(), modes.end(), m) != modes.end();
        if (!ok) m = VK_PRESENT_MODE_FIFO_KHR;
        if (!present_mode_logged_) {
            present_mode_logged_ = true;
            LOGI(kTag, "present mode: %s requested, %s used (device offers: %s)", want.c_str(),
                 m == VK_PRESENT_MODE_MAILBOX_KHR     ? "mailbox"
                 : m == VK_PRESENT_MODE_IMMEDIATE_KHR ? "immediate"
                 : m == VK_PRESENT_MODE_FIFO_RELAXED_KHR ? "fifo_relaxed"
                                                         : "fifo",
                 offered.c_str());
        }
        return m;
    }
    bool present_mode_logged_ = false;
    bool EnsureSwapchain() {
        void* w = dsr::video::GetNativeWindow();
        if (w != window_) {
            if (window_) LOGI(kTag, "window changed (%p -> %p)", window_, w);
            DestroySwapchain(true);
            window_ = w;
        }
        if (!window_) return false;
        if (!surface_) {
            VkAndroidSurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
            sci.window = static_cast<ANativeWindow*>(window_);
            VkResult r = vkCreateAndroidSurfaceKHR(instance_, &sci, nullptr, &surface_);
            if (r != VK_SUCCESS) {
                LogOnce("surface", "vkCreateAndroidSurfaceKHR failed: %d", r);
                surface_ = VK_NULL_HANDLE;
                return false;
            }
            SetWindowFrameRate();
        }
        if (swapchain_ && !swapchain_dirty_) return true;
        Drain();  // the recorder acquires and presents with the swapchain
        if (swapchain_) vkQueueWaitIdle(queue_);

        VkSurfaceCapabilitiesKHR caps;
        if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys_, surface_, &caps) != VK_SUCCESS) return false;
        uint32_t nf = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(phys_, surface_, &nf, nullptr);
        std::vector<VkSurfaceFormatKHR> formats(nf);
        vkGetPhysicalDeviceSurfaceFormatsKHR(phys_, surface_, &nf, formats.data());
        if (formats.empty()) return false;
        VkSurfaceFormatKHR fmt = formats[0];
        for (const auto& f : formats)
            if (f.format == VK_FORMAT_R8G8B8A8_UNORM) {
                fmt = f;
                break;
            }
        VkExtent2D extent = caps.currentExtent;
        if (extent.width == UINT32_MAX) {
            auto* aw = static_cast<ANativeWindow*>(window_);
            extent = {uint32_t(ANativeWindow_getWidth(aw)), uint32_t(ANativeWindow_getHeight(aw))};
        }
        // The swapchain is made at the size of the game's frame instead of the screen's (same aspect ratio as the
        // window, so that the frame fits it 1:1): the system compositor then scales it to the screen (in the
        // display hardware, as a rule) instead of the GPU clearing and filling a screen-sized image every frame
        // (2340x1080 from 1560x720 on the OnePlus 6T: twice the pixels of the game's own frame).
        const VkExtent2D window_extent = extent;
        // adaptive_output: the presentation scale (adaptive_max with headroom, adaptive_min under GPU pressure) shrinks
        // the swapchain further, relative to the size it would have; the compositor enlarges it to the screen.
        adaptive_factor_ = AdaptiveFactor();
        if ((dsr::GetRuntime().config.compositor_scaling || adaptive_factor_ < 0.999) && frame_w_ > 0 && frame_h_ > 0 &&
            extent.width && extent.height) {
            const double k = std::min(1.0, std::max(double(frame_w_) / extent.width, double(frame_h_) / extent.height)) *
                             adaptive_factor_;
            if (k < 0.999) {
                extent.width = std::clamp(uint32_t(std::lround(extent.width * k)), std::max(1u, caps.minImageExtent.width),
                                          caps.maxImageExtent.width);
                extent.height = std::clamp(uint32_t(std::lround(extent.height * k)), std::max(1u, caps.minImageExtent.height),
                                           caps.maxImageExtent.height);
            }
        }
        // Identity transform: the compositor rotates for the panel (the AYN Thor reports 90 degrees);
        // such swapchains report SUBOPTIMAL every frame, which is expected.
        VkSurfaceTransformFlagBitsKHR transform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
                                                      ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                                                      : caps.currentTransform;
        VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        for (VkCompositeAlphaFlagBitsKHR a : {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR})
            if (caps.supportedCompositeAlpha & a) {
                alpha = a;
                break;
            }
        uint32_t count = std::max(caps.minImageCount, 3u);
        if (caps.maxImageCount) count = std::min(count, caps.maxImageCount);

        VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        ci.surface = surface_;
        ci.minImageCount = count;
        ci.imageFormat = fmt.format;
        ci.imageColorSpace = fmt.colorSpace;
        ci.imageExtent = extent;
        ci.imageArrayLayers = 1;
        ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        // Readable when the surface allows it: the presentation check (PresentCheckRecord) reads it back.
        sc_readable_ = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
        if (sc_readable_) ci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ci.preTransform = transform;
        ci.compositeAlpha = alpha;
        ci.presentMode = ChoosePresentMode();
        ci.clipped = VK_TRUE;
        ci.oldSwapchain = swapchain_;
        VkSwapchainKHR sc = VK_NULL_HANDLE;
        VkResult r = vkCreateSwapchainKHR(device_, &ci, nullptr, &sc);
        if (r != VK_SUCCESS && ci.presentMode != VK_PRESENT_MODE_FIFO_KHR) {
            LOGW(kTag, "swapchain with present mode %d failed (%d): retrying with fifo", int(ci.presentMode), r);
            ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
            r = vkCreateSwapchainKHR(device_, &ci, nullptr, &sc);
        }
        DestroySwapchain(false);
        if (r != VK_SUCCESS) {
            LogOnce("swapchain", "vkCreateSwapchainKHR failed: %d", r);
            return false;
        }
        swapchain_ = sc;
        swapchain_dirty_ = false;
        sc_fifo_ = ci.presentMode == VK_PRESENT_MODE_FIFO_KHR;
        sc_mailbox_ = ci.presentMode == VK_PRESENT_MODE_MAILBOX_KHR;
        const bool switched = sc_fifo_ && WantFifoHold();
        if (switched != fifo_switched_) {
            fifo_switched_ = switched;
            if (switched) LOGI(kTag, "present mode: fifo while the frame rate is capped at 30 (mailbox otherwise)");
            else LOGI(kTag, "present mode: %s", dsr::GetRuntime().config.present_mode.c_str());
        }
        // Synced pacing (display timing, the limiter on the refresh grid) for mailbox, and for FIFO at a 30 cap
        // (UpdatePacingMode): at 30.00 fps on its own clock against a 59.8 Hz screen (33.44 ms for two refreshes)
        // frames drifted a refresh every 5 s and landed on the wrong one for a few frames each time (Thor 14:53).
        UpdatePacingMode();
        sc_extent_ = extent;
        sc_format_ = fmt.format;
        uint32_t ni = 0;
        vkGetSwapchainImagesKHR(device_, swapchain_, &ni, nullptr);
        sc_images_.resize(ni);
        vkGetSwapchainImagesKHR(device_, swapchain_, &ni, sc_images_.data());
        if (++swapchains_created_ <= 8)
            LOGI(kTag, "swapchain %ux%u (window %ux%u, game frame %dx%d), format %d, %u images", extent.width, extent.height,
                 window_extent.width, window_extent.height, frame_w_, frame_h_, fmt.format, ni);
        return true;
    }

    // ======================================================================================================
    // images
    // ======================================================================================================
    // FindImage is ~4% of the render thread (unordered_map lookups, a division each): a small direct-mapped cache
    // of address -> Image*, emptied whenever an image leaves the map (node pointers stay valid otherwise).
    struct ImageCacheEntry {
        uint64_t addr = 0;
        Image* img = nullptr;
    };
    ImageCacheEntry image_cache_[256];
    void ImageCacheClear() {
        for (ImageCacheEntry& e : image_cache_) e = {};
    }
    Image* FindImage(const TexRef& t) {
        ImageCacheEntry& ce = image_cache_[(t.addr >> 8 ^ t.addr >> 20) & 255];
        Image* found;
        if (ce.addr == t.addr && ce.img) {
            found = ce.img;
        } else {
            auto it = images_.find(t.addr);
            if (it == images_.end()) return nullptr;
            found = &it->second;
            ce = {t.addr, found};
        }
        Image& img = *found;
        const int ow = img.mip_skip ? img.tex.width : img.width, oh = img.mip_skip ? img.tex.height : img.height;
        if (img.nvn_format != t.tex.format || ow != t.tex.width || oh != t.tex.height) {
            const uint64_t key = t.addr ^ (uint64_t(t.tex.format) << 48) ^ (uint64_t(img.nvn_format) << 56);
            if (mismatch_logged_.size() < 24 && mismatch_logged_.insert(key).second)
                LOGW(kTag, "memory @%llx used as fmt %d %dx%d but holds an image of fmt %d %dx%d%s (replaced)",
                     (unsigned long long)t.addr, t.tex.format, t.tex.width, t.tex.height, img.nvn_format, img.width,
                     img.height, img.written ? " that was drawn into" : "");
            return nullptr;
        }
        return &img;
    }

    // Adreno 6xx drivers patched by BCeNabler create and sample BC images, but their format query keeps reporting
    // the formats as unsupported (so every BC texture was still decoded to RGBA8 on the CPU: 4 to 8 times the
    // memory and the sampling bandwidth). Images of each BC format are created here as a test; if all work, BC
    // textures are used as they are.
    void ProbePatchedBc() {
        if (is_mali_) LogMaliBc();
        if (!bc_patched_ && mali_bc_ != 1) return;
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(phys_, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, &fp);
        static const VkFormat kFormats[] = {
            VK_FORMAT_BC1_RGB_UNORM_BLOCK, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC1_RGBA_SRGB_BLOCK,
            VK_FORMAT_BC2_UNORM_BLOCK,     VK_FORMAT_BC3_UNORM_BLOCK,      VK_FORMAT_BC3_SRGB_BLOCK,
            VK_FORMAT_BC4_UNORM_BLOCK,     VK_FORMAT_BC5_UNORM_BLOCK,      VK_FORMAT_BC7_UNORM_BLOCK,
            VK_FORMAT_BC6H_SFLOAT_BLOCK};
        int failed = 0, first_failed = 0;
        for (int mut = 0; mut < 2; mut++) {
            for (VkFormat f : kFormats) {
                if (mut && f != VK_FORMAT_BC1_RGBA_UNORM_BLOCK && f != VK_FORMAT_BC3_UNORM_BLOCK) continue;
                VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
                ci.imageType = VK_IMAGE_TYPE_2D;
                ci.format = f;
                ci.extent = {256, 256, 1};
                ci.mipLevels = 9;
                ci.arrayLayers = 1;
                ci.samples = VK_SAMPLE_COUNT_1_BIT;
                ci.tiling = VK_IMAGE_TILING_OPTIMAL;
                ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
                ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                const VkFormat pair[2] = {f, f == VK_FORMAT_BC1_RGBA_UNORM_BLOCK ? VK_FORMAT_BC1_RGBA_SRGB_BLOCK
                                                                                 : VK_FORMAT_BC3_SRGB_BLOCK};
                VkImageFormatListCreateInfo fl{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
                if (mut) {  // viewed as sRGB or linear, as game textures are
                    ci.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
                    fl.viewFormatCount = 2;
                    fl.pViewFormats = pair;
                    if (format_list_) ci.pNext = &fl;
                }
                VkImage image = VK_NULL_HANDLE;
                // mali_bc = 1: the driver's own answers are truthful (malisx2), so a format it does not take is
                // not even created (a driver may assert on a format it never offered).
                if (!bc_patched_) {
                    VkImageFormatProperties ifp{};
                    if (vkGetPhysicalDeviceImageFormatProperties(phys_, f, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                                                                 ci.usage, ci.flags, &ifp) != VK_SUCCESS) {
                        if (!failed++) first_failed = int(f);
                        continue;
                    }
                }
                const VkResult r = vkCreateImage(device_, &ci, nullptr, &image);
                VkMemoryRequirements req{};
                if (r == VK_SUCCESS) vkGetImageMemoryRequirements(device_, image, &req);
                // BC1 256x256 with all its levels is 43.7 KB; an image stored uncompressed would need 350 KB.
                const bool ok = r == VK_SUCCESS && req.size > 0 && req.size < 300 * 1024;
                if (!ok && !failed++) first_failed = int(f);
                if (image) vkDestroyImage(device_, image, nullptr);
            }
        }
        bc_forced_ = failed == 0;
        LOGI(kTag, "BC textures: %s reports features 0x%x for BC1; test images: %s (%d failed, first format %d)%s",
             bc_patched_ ? "patched driver" : "Mali driver (mali_bc = 1)", fp.optimalTilingFeatures,
             failed ? "FAILED" : "ok", failed, first_failed,
             bc_forced_ ? " - BC textures used as they are (not decoded)"
                        : " - BC textures stay converted (ASTC / ETC2) or decoded on upload");
    }

    // One line per run on Mali: what the driver says about BC and what mali_bc does with it.
    void LogMaliBc() {
        static const VkFormat kFormats[] = {
            VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC3_UNORM_BLOCK, VK_FORMAT_BC4_UNORM_BLOCK,
            VK_FORMAT_BC5_UNORM_BLOCK,      VK_FORMAT_BC6H_UFLOAT_BLOCK, VK_FORMAT_BC7_UNORM_BLOCK};
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        char got[64];
        size_t n = 0;
        static const char* kNames[] = {"BC1", "BC3", "BC4", "BC5", "BC6H", "BC7"};
        for (size_t i = 0; i < 6; i++) {
            VkFormatProperties p{};
            vkGetPhysicalDeviceFormatProperties(phys_, kFormats[i], &p);
            if ((p.optimalTilingFeatures & need) == need)
                n += size_t(snprintf(got + n, sizeof(got) - n, "%s%s", n ? " " : "", kNames[i]));
        }
        if (!n) snprintf(got, sizeof(got), "none");
        LOGI(kTag, "BC textures on Mali: the driver samples %s (feature textureCompressionBC %d), mali_bc = %d (%s)", got,
             int(features_.textureCompressionBC), mali_bc_,
             mali_bc_ == 2 ? "never native: BC converted" : mali_bc_ == 1 ? "tested, then native" : "native when the driver has it");
    }

    // What a BC texture is converted into when the GPU cannot sample BC: ETC2 when the GPU has it (BC1 always;
    // BC3 with settings bc3_etc2), else decoded. ETC2 keeps BC1 textures at their compressed size (8 bytes per
    // 4x4 block; decoded RGBA8 is 4x larger), which saves memory and texture bandwidth on Mali.
    BcTo BcTarget(int nvn_format) {
        const dsr::RuntimeConfig& c = dsr::GetRuntime().config;
        // bc_astc (experimental): BC1 / BC3 as ASTC RGBA and BC5 (normal maps) as ASTC luminance + alpha when the GPU
        // has ASTC (all Mali GPUs); a format it cannot take falls through to the choices below.
        if (c.bc_astc && features_.textureCompressionASTC_LDR &&
            (IsAstcEncodable(nvn_format) || IsAstcLaEncodable(nvn_format))) {
            const BcTo to = IsAstcLaEncodable(nvn_format) ? BcTo::AstcLa : BcTo::Astc;
            VkFormatProperties p;
            vkGetPhysicalDeviceFormatProperties(phys_, ConvertedFormat(nvn_format, to), &p);
            const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
            if ((p.optimalTilingFeatures & need) == need) return to;
        }
        // bc1_astc: BC1 rewritten as ASTC 4x4 block for block (no encoding search; see TranscodeBc1ToAstc4x4).
        if (c.bc1_astc && bc1_astc_ok_ && IsBc1Format(nvn_format) && features_.textureCompressionASTC_LDR) {
            VkFormatProperties p;
            vkGetPhysicalDeviceFormatProperties(phys_, ConvertedFormat(nvn_format, BcTo::Astc, 4), &p);
            const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
            if ((p.optimalTilingFeatures & need) == need) return BcTo::Astc;
        }
        if (!features_.textureCompressionETC2 || !c.bc_etc2) return BcTo::Decoded;
        BcTo to = BcTo::Decoded;
        if (IsEtcEncodable(nvn_format)) to = BcTo::Etc2;
        else if (c.bc3_etc2 && IsEtcRgba8Encodable(nvn_format)) to = BcTo::Etc2Rgba8;
        if (to == BcTo::Decoded) return to;
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(phys_, ConvertedFormat(nvn_format, to), &p);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        return (p.optimalTilingFeatures & need) == need ? to : BcTo::Decoded;
    }

    VkFormat PickFormat(int nvn_format, VkFormatFeatureFlags* features) {
        auto cached = format_cache_.find(nvn_format);
        if (cached != format_cache_.end()) {
            *features = cached->second.second;
            return cached->second.first;
        }
        VkFormatFeatureFlags need = IsDepthFormat(nvn_format) ? VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT
                                                              : (VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                                                                 VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
        VkFormat chosen = VK_FORMAT_UNDEFINED;
        VkFormatFeatureFlags feats = 0;
        for (VkFormat f : ImageCandidates(nvn_format)) {
            if (mali_bc_ == 2 && BcKindOf(nvn_format) != BcKind::None) break;  // mali_bc = 2: BC is converted
            VkFormatProperties p;
            vkGetPhysicalDeviceFormatProperties(phys_, f, &p);
            // Driver patched by BCeNabler: BC images work, though the format query still reports nothing.
            if (bc_forced_ && BcKindOf(nvn_format) != BcKind::None)
                p.optimalTilingFeatures |= need | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
            if ((p.optimalTilingFeatures & need) == need) {
                chosen = f;
                feats = p.optimalTilingFeatures;
                break;
            }
        }
        if (chosen == VK_FORMAT_UNDEFINED && BcKindOf(nvn_format) != BcKind::None) {
            // No BC support (Adreno 6xx and older, Mali): converted on upload, into ETC2 or decoded.
            const BcTo to = BcTarget(nvn_format);
            const VkFormat f = ConvertedFormat(nvn_format, to);
            VkFormatProperties p;
            vkGetPhysicalDeviceFormatProperties(phys_, f, &p);
            if ((p.optimalTilingFeatures & need) == need) {
                chosen = f;
                feats = p.optimalTilingFeatures;
                LOGI(kTag, "NVN format %d (block-compressed) not supported by the GPU: %s on upload (Vulkan format %d)",
                     nvn_format,
                     to == BcTo::Decoded ? "decoded"
                     : to == BcTo::Astc && IsBc1Format(nvn_format) && !dsr::GetRuntime().config.bc_astc
                         ? "rewritten as ASTC 4x4 (bc1_astc, block for block)"
                     : to == BcTo::Astc  ? (AstcBlock() > 4 ? "re-encoded as ASTC (world textures at the astc_block size, "
                                                             "the HUD, text and small textures 4x4)"
                                                           : "re-encoded as ASTC 4x4")
                     : to == BcTo::AstcLa ? "re-encoded as ASTC luminance + alpha (dual plane)"
                                          : "re-encoded as ETC2",
                     int(f));
            }
        }
        if (chosen == VK_FORMAT_UNDEFINED) LOGW(kTag, "NVN format %d has no usable Vulkan format yet", nvn_format);
        format_cache_[nvn_format] = {chosen, feats};
        *features = feats;
        return chosen;
    }

    // Image for a texture, created on first use. For sampling (`upload`), a texture the GPU never wrote is
    // filled from game memory (deswizzled) the first time.
    Image* GetImage(const TexRef& t, bool upload) {
        if (!t.valid || t.tex.width <= 0 || t.tex.height <= 0) return nullptr;
        Image* img = FindImage(t);
        if (!img) img = Unpark(t);
        if (!img) {
            MsTimer tm(lw_.create_ms);
            lw_.creates++;
            img = CreateImage(t, true);
        }
        if (!img) return nullptr;
        if (upload && TakeFrame(*img, t)) return img;
        if (upload && !img->written && !img->uploaded) {
            MsTimer tm(lw_.upload_ms);
            Upload(*img, t);
        } else if (upload && img->cpu_source && img->checked_in_list != list_counter_ &&
                   (list_counter_ >= img->next_check_list ||
                    size_t(img->width) * img->height <= 4096)) {  // small (lookup tables): every list
            // Most game textures never change after loading; hashing every one every frame cost ~15 ms a
            // frame (a 1 MB texture is thousands of cache misses). So checks back off while nothing changes.
            img->checked_in_list = list_counter_;
            const bool big = size_t(img->width) * img->height >= 512 * 512;
            if (big) big_checks_++;
            const auto c0 = std::chrono::steady_clock::now();
            const uint64_t sample = SampleHash(t);
            lw_.check_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c0).count();
            lw_.checks++;
            if (sample == img->sample_hash) {
                img->check_interval = std::min<uint32_t>(img->check_interval * 2, kMaxCheckInterval);
                img->next_check_list = list_counter_ + img->check_interval;
            } else {
                if (big) big_changes_++;
                MsTimer tm(lw_.upload_ms);
                Upload(*img, t);
                if (++reuploads_ <= 8 || reuploads_ % 300 == 0)
                    LOGI(kTag, "texture %dx%d format %d changed in game memory: re-uploaded (%llu so far)", img->width,
                         img->height, img->nvn_format, (unsigned long long)reuploads_);
            }
        }
        return img;
    }

    // Creates the VkImage (and its memory) for an Image's description. `img.twin` = the sRGB/linear counterpart
    // views may use (UNDEFINED: none); it is cleared when the image cannot be viewed that way.
    bool AllocImage(Image& img, bool storage, bool mutable_fmt, VkImage* out_image, VkDeviceMemory* out_memory) {
        const int target = img.target;
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = img.type;
        ci.format = img.vk_format;
        ci.extent = {uint32_t(img.width), uint32_t(img.type == VK_IMAGE_TYPE_1D ? 1 : img.height), uint32_t(img.depth)};
        ci.mipLevels = uint32_t(img.levels);
        ci.arrayLayers = uint32_t(img.layers);
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        if ((target == kTargetCubemap || target == kTargetCubemapArray) && img.layers % 6 == 0 &&
            img.width == img.height)
            ci.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        if (storage) ci.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        img.storage = storage;
        if (IsDepthFormat(img.nvn_format))
            ci.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        else if (img.features & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)
            ci.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        // Formats with an sRGB/linear counterpart may be viewed as either (NVN texture views): mutable, with the
        // pair listed so the driver can keep its compression.
        VkFormat pair[2] = {img.vk_format, img.twin};
        VkImageFormatListCreateInfo fl{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
        // `hole_test` 2/3 (diagnostic): depth images mutable, which makes Adreno store them uncompressed.
        if ((dsr::GetRuntime().config.hole_test & 2) && IsDepthFormat(img.nvn_format))
            ci.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        // `hole_test` 256: colour render targets mutable with no format list (stored uncompressed on Adreno).
        const bool plain_color = (dsr::GetRuntime().config.hole_test & 256) && !IsDepthFormat(img.nvn_format) &&
                                 (ci.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
        img.mutable_fmt = false;
        if (plain_color) {
            ci.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            img.mutable_fmt = true;
        } else if (pair[1] != VK_FORMAT_UNDEFINED && mutable_fmt) {
            img.mutable_fmt = true;
            ci.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            fl.viewFormatCount = 2;
            fl.pViewFormats = pair;
            // The format list is Vulkan 1.2 or VK_KHR_image_format_list (without it Adreno stores mutable images
            // uncompressed).
            if (format_list_) ci.pNext = &fl;
        }
        VkImage image = VK_NULL_HANDLE;
        if (vkCreateImage(device_, &ci, nullptr, &image) != VK_SUCCESS) {
            LogOnce("image", "vkCreateImage failed for %dx%d format %d", img.width, img.height, img.nvn_format);
            return false;
        }
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(device_, image, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = FindMemory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkDeviceMemory memory = VK_NULL_HANDLE;
        if (vkAllocateMemory(device_, &ai, nullptr, &memory) != VK_SUCCESS) {
            vkDestroyImage(device_, image, nullptr);
            LogOnce("memory", "out of GPU memory for %dx%d format %d", img.width, img.height, img.nvn_format);
            return false;
        }
        vkBindImageMemory(device_, image, memory, 0);
        *out_image = image;
        *out_memory = memory;
        return true;
    }

    // Older Adreno GPUs (lean_images_): images are created without the storage usage and the mutable-format
    // flag, which would turn off their bandwidth compression; an image the game writes as a storage image, or
    // views in its sRGB/linear twin format, is re-created with them (contents copied over, the old one retired
    // like a destroyed image, its layout restored).
    bool AddStorage(Image& img) {
        if (!lean_images_ || img.storage || !(img.features & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) return img.storage;
        storage_addrs_.insert(img.addr);
        return Recreate(img, true, img.mutable_fmt, "written as a storage image");
    }
    bool MakeMutable(Image& img) {
        if (img.mutable_fmt || img.twin == VK_FORMAT_UNDEFINED) return img.mutable_fmt;
        mutable_addrs_.insert(img.addr);
        return Recreate(img, img.storage, true, "viewed in its sRGB/linear twin format");
    }
    bool Recreate(Image& img, bool storage, bool mutable_fmt, const char* why) {
        EndRendering();
        const VkImageLayout old_layout = img.layout;
        VkImage ni = VK_NULL_HANDLE;
        VkDeviceMemory nm = VK_NULL_HANDLE;
        const bool was_storage = img.storage, was_mutable = img.mutable_fmt;
        if (!AllocImage(img, storage, mutable_fmt, &ni, &nm)) {
            img.storage = was_storage;
            img.mutable_fmt = was_mutable;
            return false;
        }
        const bool keep = img.written || img.uploaded || img.clear_pending;
        if (keep) Transition(img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        const VkImage old_image = img.image;
        Retired r{submit_seq_ + 1, img.image, img.memory, {}};
        for (auto& [k, v] : img.views) r.views.push_back(v);
        retired_.push_back(std::move(r));
        img.views.clear();
        img.fast_views.Clear();
        img.image = ni;
        img.memory = nm;
        img.layout = VK_IMAGE_LAYOUT_UNDEFINED;
        img.attach_unsynced = false;
        if (keep) {
            Transition(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            std::vector<VkImageCopy> regions;
            for (int l = 0; l < img.levels; l++) {
                VkImageCopy c{};
                c.srcSubresource = {img.aspect, uint32_t(l), 0, uint32_t(img.layers)};
                c.dstSubresource = c.srcSubresource;
                c.extent = {uint32_t(std::max(1, img.width >> l)),
                            uint32_t(img.type == VK_IMAGE_TYPE_1D ? 1 : std::max(1, img.height >> l)),
                            uint32_t(std::max(1, img.depth >> l))};
                regions.push_back(c);
            }
            Rec([regions = std::move(regions), old_image, ni](VkCommandBuffer cb) {
                vkCmdCopyImage(cb, old_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ni,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, uint32_t(regions.size()), regions.data());
            });
        }
        Rec([this](VkCommandBuffer) {
            persist_cache_.Clear();
            desc_cache_.Clear();
        });
        if (keep || old_layout != VK_IMAGE_LAYOUT_UNDEFINED) {
            const VkImageLayout to = old_layout != VK_IMAGE_LAYOUT_UNDEFINED ? old_layout : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            Transition(img, to);
        }
        if (++recreated_ <= 16)
            LOGI(kTag, "image %dx%d format %d is %s: re-created for it (%d so far)", img.width, img.height,
                 img.nvn_format, why, recreated_);
        return true;
    }

    // ---- Drawn images displaced by another use of their memory -------------------------------------------------
    // The game describes some memory as two textures: the player's face is drawn by the GPU into a 128x128 RGBA8
    // target in memory that a 256x512 BC1 texture (loaded from the game files) also names. Each use of the other
    // description replaced the image (FindImage: one image per address), and an image only the GPU had drawn
    // was then made again from game memory, which still held the file's BC1 bytes: the face turned to coloured
    // noise. A drawn image that is displaced is now parked with a hash of the game memory under it, and brought
    // back when its description is used again while that memory is unchanged (changed: the CPU wrote something
    // new there, the drawn image is stale and is dropped).
    struct Parked {
        Image img;
        uint64_t mem_hash = 0;
        uint64_t order = 0;
    };
    std::map<std::tuple<uint64_t, int, int, int>, Parked> parked_;  // addr, NVN format, width, height
    uint64_t park_order_ = 0, parks_ = 0, unparks_ = 0;
    static constexpr size_t kMaxParked = 32;
    void Park(Image& img) {
        if (InOpenPass(&img)) EndRendering();
        small_rts_.erase(&img);
        const auto key = std::make_tuple(img.addr, img.nvn_format, img.width, img.height);
        auto old = parked_.find(key);
        if (old != parked_.end()) {
            DestroyImage(old->second.img);
            parked_.erase(old);
        }
        if (parked_.size() >= kMaxParked) {  // the longest parked goes
            auto oldest = parked_.begin();
            for (auto it = parked_.begin(); it != parked_.end(); ++it)
                if (it->second.order < oldest->second.order) oldest = it;
            DestroyImage(oldest->second.img);
            parked_.erase(oldest);
        }
        TexRef ref;
        ref.valid = true;
        ref.addr = img.addr;
        ref.tex = img.tex;
        Parked& p = parked_[key];
        p.mem_hash = SampleHash(ref);
        p.order = ++park_order_;
        p.img = std::move(img);
        img = Image{};
        if (++parks_ <= 8)
            LOGI(kTag, "drawn image fmt %d %dx%d @%llx kept aside: its memory is used as another texture", p.img.nvn_format,
                 p.img.width, p.img.height, (unsigned long long)p.img.addr);
    }
    Image* Unpark(const TexRef& t) {
        if (parked_.empty()) return nullptr;
        auto it = parked_.find(std::make_tuple(t.addr, t.tex.format, t.tex.width, t.tex.height));
        if (it == parked_.end()) return nullptr;
        TexRef ref;
        ref.valid = true;
        ref.addr = t.addr;
        ref.tex = it->second.img.tex;
        if (SampleHash(ref) != it->second.mem_hash) {  // new data written there since: the drawn image is stale
            DestroyImage(it->second.img);
            parked_.erase(it);
            return nullptr;
        }
        auto cur = images_.find(t.addr);
        if (cur != images_.end()) {
            if (cur->second.written) {
                Park(cur->second);
                it = parked_.find(std::make_tuple(t.addr, t.tex.format, t.tex.width, t.tex.height));
            } else {
                DestroyImage(cur->second);
            }
            images_.erase(cur); ImageCacheClear();
            if (it == parked_.end()) return nullptr;  // made room for the one just parked
        }
        Image img = std::move(it->second.img);
        parked_.erase(it);
        if (++unparks_ <= 8)
            LOGI(kTag, "drawn image fmt %d %dx%d @%llx brought back", img.nvn_format, img.width, img.height,
                 (unsigned long long)img.addr);
        return &images_.emplace(t.addr, std::move(img)).first->second;
    }
    Image* CreateImage(const TexRef& t, bool park_drawn = false) {
        VkFormatFeatureFlags feats = 0;
        VkFormat vf = PickFormat(t.tex.format, &feats);
        if (vf == VK_FORMAT_UNDEFINED) {
            if (unknown_formats_.insert(t.tex.format).second)
                LOGW(kTag, "first texture with unsupported NVN format %d: %dx%dx%d, target %d, %d levels", t.tex.format,
                     t.tex.width, t.tex.height, t.tex.depth, t.tex.target, t.tex.levels);
            return nullptr;
        }
        auto old = images_.find(t.addr);
        if (old != images_.end()) {
            if (park_drawn && old->second.written && old->second.image) Park(old->second);
            else DestroyImage(old->second);  // retired: destroyed once the GPU is done with it
            images_.erase(old); ImageCacheClear();
        }
        const TextureLayout layout = ComputeLayout(t.tex);
        Image img;
        img.nvn_format = t.tex.format;
        img.target = t.tex.target;
        img.addr = t.addr;
        img.tex = t.tex;
        img.vk_format = vf;
        if (BcKindOf(t.tex.format) != BcKind::None)  // a BC texture in a format the GPU has instead: converted
            for (BcTo to : {BcTo::Astc, BcTo::AstcLa, BcTo::Etc2, BcTo::Etc2Rgba8, BcTo::Decoded})
                if (vf == ConvertedFormat(t.tex.format, to) && (to == BcTo::Decoded || vf != BcDecodedFormat(t.tex.format))) {
                    img.bc = BcKindOf(t.tex.format);
                    img.bc_to = to;
                    break;
                }
        img.width = t.tex.width;
        img.height = t.tex.height;
        img.levels = std::max(1, std::min(t.tex.levels, int(layout.levels.size())));
        img.layers = std::max(1, layout.layers);
        // astc_block 6 / 8 is for the game's world art: textures with a long mip chain. The HUD, menus and text
        // (a single level: atlases, fonts, icons, backgrounds) and small textures stay 4x4, where they stay sharp.
        if (img.bc != BcKind::None && (img.bc_to == BcTo::Astc || img.bc_to == BcTo::AstcLa)) {
            int blk = AstcBlock();
            const bool world_art = img.levels >= 4 && std::min(t.tex.width, t.tex.height) >= 128 &&
                                   t.tex.target != kTarget3D && t.tex.target != kTarget1D && t.tex.target != kTarget1DArray;
            if (blk > 4 && !world_art) blk = 4;
            img.astc_block = blk;
            if (blk != AstcBlock()) {
                const VkFormat bf = ConvertedFormat(t.tex.format, img.bc_to, blk);
                VkFormatProperties bp;
                vkGetPhysicalDeviceFormatProperties(phys_, bf, &bp);
                if (bp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) {
                    vf = bf;
                    img.vk_format = vf;
                } else {
                    img.astc_block = AstcBlock();
                }
            }
        }
        // texture_mip_skip: big BC textures (the game's art; never drawn into) without their most detailed level.
        if (mip_skip_ && BcKindOf(t.tex.format) != BcKind::None && img.levels >= 2 && t.tex.width >= 512 &&
            t.tex.height >= 512 && t.tex.target != kTarget3D && t.tex.target != kTarget1D &&
            t.tex.target != kTarget1DArray) {
            img.mip_skip = 1;
            img.width = std::max(1, t.tex.width >> 1);
            img.height = std::max(1, t.tex.height >> 1);
            img.levels -= 1;
            mip_skipped_++;
        }
        img.depth = t.tex.target == kTarget3D ? std::max(1, t.tex.depth) : 1;
        img.aspect = AspectOf(t.tex.format);
        img.features = feats;
        img.type = t.tex.target == kTarget3D ? VK_IMAGE_TYPE_3D
                   : (t.tex.target == kTarget1D || t.tex.target == kTarget1DArray) ? VK_IMAGE_TYPE_1D
                                                                                    : VK_IMAGE_TYPE_2D;
        img.twin = SrgbTwin(vf);
        // Older Adreno GPUs keep no bandwidth compression (UBWC) for images that may be storage images, so there
        // the usage is only added to images the game has written as storage images (see AddStorage).
        const bool storage = (feats & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) && (!lean_images_ || storage_addrs_.count(t.addr));
        const bool mutable_fmt = img.twin != VK_FORMAT_UNDEFINED && (!lean_images_ || mutable_addrs_.count(t.addr));
        if (!AllocImage(img, storage, mutable_fmt, &img.image, &img.memory)) return nullptr;
        img.serial = ++image_serial_;
        if (images_created_++ < 48)
            LOGI(kTag, "image %dx%d%s NVN format %d (target %d, %d levels, %d layers) -> Vulkan format %d", img.width,
                 img.height, img.depth > 1 ? "x3D" : "", img.nvn_format, img.target, img.levels, img.layers, vf);
        img.uid = ++image_uids_;
        return &(images_[t.addr] = img);
    }

    void ResetPersistentSets() {
        if (!persist_pool_) return;
        Drain();
        vkResetDescriptorPool(device_, persist_pool_, 0);
        persist_cache_.Clear();
        desc_cache_.Clear();  // may hold sets from the persistent pool
        InvalidateBoundState();
        persist_resets_++;
    }
    // An image the game no longer uses (its memory now holds another texture). Frames still on the GPU, or
    // still queued for the recorder, may read it: its Vulkan objects are destroyed once the submission being
    // recorded now has finished. (Destroying at once, and emptying the descriptor-set pool the GPU was still
    // reading, showed grey textures for a frame when the game streamed in new textures.)
    struct Retired {
        uint64_t seq;
        VkImage image;
        VkDeviceMemory memory;
        std::vector<VkImageView> views;
    };
    std::deque<Retired> retired_;
    uint64_t submit_seq_ = 0;     // submissions queued (render thread)
    uint64_t completed_seq_ = 0;  // submissions known finished on the GPU
    uint64_t images_retired_ = 0;
    void DestroyImage(Image& img) {
        if (InOpenPass(&img)) EndRendering();  // the pass bookkeeping points at it
        small_rts_.erase(&img);
        Retired r{submit_seq_ + 1, img.image, img.memory, {}};
        for (auto& [k, v] : img.views) r.views.push_back(v);
        retired_.push_back(std::move(r));
        images_retired_++;
        // Cached descriptor sets may name its views: forgotten (their pool is emptied when full, GPU idle).
        Rec([this](VkCommandBuffer) {
            persist_cache_.Clear();
            desc_cache_.Clear();
        });
        img = Image{};
    }
    void ReapRetired() {
        while (!retired_.empty() && retired_.front().seq <= completed_seq_) {
            Retired& r = retired_.front();
            if (rp_fallback_ || post_ready_) ForgetFramebuffers(r.views);
            for (VkImageView v : r.views) vkDestroyImageView(device_, v, nullptr);
            if (r.image) vkDestroyImage(device_, r.image, nullptr);
            if (r.memory) vkFreeMemory(device_, r.memory, nullptr);
            retired_.pop_front();
        }
    }

    // Cheap change detector for game-memory textures: 64 bytes at 64 spots plus both ends.
    uint64_t SampleHash(const TexRef& t) {
        const size_t total = ComputeLayout(t.tex).total;
        if (!total || !GuestRangeValid(t.addr, total)) return 0;
        const uint8_t* p = reinterpret_cast<const uint8_t*>(t.addr);
        uint64_t h = Fnv(p, std::min<size_t>(256, total));
        h = Fnv(p + total - std::min<size_t>(256, total), std::min<size_t>(256, total), h);
        // Large textures (video frames: mostly dark, letterboxed) need many spots or changes go unnoticed.
        const size_t spots = total >= (1u << 20) ? 1024 : 64, len = total >= (1u << 20) ? 32 : 64;
        for (size_t i = 1; i < spots; i++) {
            size_t off = total / spots * i;
            h = Fnv(p + off, std::min<size_t>(len, total - off), h);
        }
        return h;
    }

    // Bytes one level of a converted BC texture takes in the upload stream.
    static size_t ConvertedLevelBytes(const Image& img, int w, int h, int d) {
        switch (img.bc_to) {
            case BcTo::Etc2: return EtcLevelBytes(w, h, d);
            case BcTo::Etc2Rgba8: return EtcRgba8LevelBytes(w, h, d);
            case BcTo::Astc:
            case BcTo::AstcLa: return AstcLevelBytes(w, h, d, img.astc_block);
            default: return size_t(w) * size_t(h) * size_t(d) * size_t(BcDecodedBytes(img.bc));
        }
    }

    // ---- BC texture conversion (GPUs without BC), spread over the CPU cores ------------------------------------
    // From pull request #13 (fernanfez00): a texture's levels used to be converted one after another on the render
    // thread (scenes with many new textures took seconds to load). The blocks of every level are deswizzled first,
    // then converted in bands of block rows by a pool of workers (parallel.h), the render thread helping. ETC2
    // results are also kept in a cache keyed by the source blocks: the game uploads the same textures again.
    struct BcJob {
        BcKind kind;
        BcTo to;
        bool punch;
        const uint8_t* blocks;  // deswizzled, tightly packed rows of `bx` blocks, `brows` rows per slice
        int bx, brows, w, h, depth;
        uint8_t* out;
        size_t out_bytes;
        uint64_t key;  // ETC2 / ASTC cache key (0: not cached)
        int astc;      // ASTC block size (4, 6, 8) when `to` is ASTC
        uint64_t tag = 0;  // second hash of the source blocks, for the texture disk cache (0: not stored on disk)
    };
    struct BcTask {
        uint32_t job;
        int z, row0, rows;
    };
    std::vector<uint8_t> bc_scratch_;
    std::vector<BcJob> bc_jobs_;
    std::vector<BcTask> bc_tasks_;
    uint64_t bc_decoded_bytes_ = 0;
    std::unordered_map<uint64_t, std::vector<uint8_t>> etc_cache_;
    std::deque<uint64_t> etc_order_;  // keys, oldest first (eviction)
    size_t etc_cache_bytes_ = 0;
    uint64_t etc_evicted_ = 0;
    static constexpr size_t kEtcCacheLimit = 96u << 20;
    double bc_convert_ms_ = 0;     // conversion time, for the stats line
    uint64_t bc_cache_hits_ = 0, bc_converted_levels_ = 0;
    uint64_t bc_disk_hits_ = 0;  // levels read back from the texture disk cache (tex_disk_cache.h)
    double bc_disk_ms_ = 0;      // time those reads took (they run on the render thread)

    // BC1 to ASTC 4x4: a block-for-block rewrite (TranscodeBc1ToAstc4x4) about as fast as a plain decode, so it is
    // neither cached (memory or disk) nor deferred to the background with a quick preview.
    static bool DirectBc1(const BcJob& j) { return j.kind == BcKind::BC1 && j.to == BcTo::Astc && AstcBlockDim(j.astc) == 4; }
    // Converts rows [k.row0, k.row0 + k.rows) of one slice of job `j` (quick: the preview encode).
    static void ConvertTask(const BcJob& j, const BcTask& k, bool quick) {
        thread_local std::vector<uint8_t> rgba;
        const int bpb = (j.kind == BcKind::BC1 || j.kind == BcKind::BC4U || j.kind == BcKind::BC4S) ? 8 : 16;
        const uint8_t* blocks = j.blocks + (size_t(k.z) * size_t(j.brows) + size_t(k.row0)) * size_t(j.bx) * bpb;
        const int y0 = k.row0 * 4, hh = std::min(j.h - y0, k.rows * 4);
        const size_t slice = j.out_bytes / size_t(std::max(1, j.depth));
        uint8_t* out = j.out + size_t(k.z) * slice;
        const int bxn = (j.w + 3) / 4;
        const int ab = AstcBlockDim(j.astc), abx = (j.w + ab - 1) / ab;  // ASTC block size, and blocks per row
        switch (j.to) {
            case BcTo::Decoded:
                BcDecode(j.kind, blocks, j.bx, k.rows, out + size_t(y0) * size_t(j.w) * size_t(BcDecodedBytes(j.kind)),
                         j.w, hh);
                break;
            case BcTo::Etc2:
            case BcTo::Etc2Rgba8:
                rgba.resize(size_t(j.w) * size_t(hh) * 4);
                BcDecode(j.kind, blocks, j.bx, k.rows, rgba.data(), j.w, hh);
                if (j.to == BcTo::Etc2)
                    EncodeEtc2Rgb(out + size_t(k.row0) * size_t(bxn) * 8, rgba.data(), j.w, hh, 1, j.punch, quick);
                else
                    EncodeEtc2Rgba8(out + size_t(k.row0) * size_t(bxn) * 16, rgba.data(), j.w, hh, 1, quick);
                break;
            case BcTo::Astc:
                if (DirectBc1(j)) {  // BC1 at 4x4: rewritten block for block
                    TranscodeBc1ToAstc4x4(out + size_t(k.row0) * size_t(bxn) * 16, blocks, j.bx, bxn, (hh + 3) / 4,
                                          j.punch);
                    break;
                }
                rgba.resize(size_t(j.w) * size_t(hh) * 4);
                BcDecode(j.kind, blocks, j.bx, k.rows, rgba.data(), j.w, hh);
                EncodeAstc(out + size_t(y0 / ab) * size_t(abx) * 16, rgba.data(), j.w, hh, 1, ab, quick);
                break;
            case BcTo::AstcLa:  // BC5: decoded to two channels (R8G8), encoded as luminance + alpha
                rgba.resize(size_t(j.w) * size_t(hh) * 2);
                BcDecode(j.kind, blocks, j.bx, k.rows, rgba.data(), j.w, hh);
                EncodeAstcLA(out + size_t(y0 / ab) * size_t(abx) * 16, rgba.data(), j.w, hh, 1, ab, quick);
                break;
        }
    }
    static void MakeTasks(const std::vector<BcJob>& jobs, std::vector<BcTask>* tasks) {
        tasks->clear();
        for (uint32_t j = 0; j < jobs.size(); j++) {
            const BcJob& job = jobs[j];
            int band = std::max(2, 4096 / std::max(1, job.bx));  // ~4096 blocks per task
            if (job.to == BcTo::Astc || job.to == BcTo::AstcLa) {
                // A task writes whole ASTC block rows: its bands are a multiple of lcm(4, block) texel rows.
                const int unit = AstcBlockDim(job.astc) == 6 ? 3 : AstcBlockDim(job.astc) == 8 ? 2 : 1;  // BC block rows
                band = (band + unit - 1) / unit * unit;
            }
            for (int z = 0; z < job.depth; z++)
                for (int r = 0; r < job.brows && r * 4 < job.h; r += band)
                    tasks->push_back({j, z, r, std::min(band, job.brows - r)});
        }
    }
    // Full encodes only (also written to the disk cache when `tag` is set): never the quick previews.
    void CacheEtc(uint64_t key, const uint8_t* data, size_t bytes, uint64_t tag = 0) {
        if (!key) return;
        if (tag) TexDiskCache::Get().Store(key, tag, data, bytes);  // copied, written on its own thread
        // Full: the oldest entries go until this one fits. It used to be emptied at once, and every texture seen
        // again after that was encoded anew (a burst of conversions right after the cache filled).
        while (etc_cache_bytes_ + bytes > kEtcCacheLimit && !etc_order_.empty()) {
            auto old = etc_cache_.find(etc_order_.front());
            etc_order_.pop_front();
            if (old == etc_cache_.end()) continue;
            if (old->first == key) {  // being replaced: it stays, as the newest
                etc_order_.push_back(key);
                if (etc_order_.size() == 1) break;
                continue;
            }
            etc_cache_bytes_ -= old->second.size();
            etc_cache_.erase(old);
            etc_evicted_++;
        }
        auto [it, fresh] = etc_cache_.try_emplace(key);
        if (fresh) etc_order_.push_back(key);
        auto& e = it->second;
        etc_cache_bytes_ += bytes - e.size();
        e.assign(data, data + bytes);
    }

    // quick: preview encodes (not cached; the full ones follow from the background, see DeferBcJobs).
    void RunBcJobs(bool quick = false) {
        if (bc_jobs_.empty()) return;
        const auto t0 = std::chrono::steady_clock::now();
        MakeTasks(bc_jobs_, &bc_tasks_);
        WorkPool::Get().Run(bc_tasks_.size(), [this, quick](size_t i) {
            const BcTask& k = bc_tasks_[i];
            ConvertTask(bc_jobs_[k.job], k, quick);
        });
        for (const BcJob& j : bc_jobs_) {
            bc_converted_levels_++;
            if (!quick) CacheEtc(j.key, j.out, j.out_bytes, j.tag);
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        bc_convert_ms_ += ms;
        lw_.convert_ms += ms;
        lw_.convert_levels += bc_jobs_.size();
        static int logged = 0;
        if (ms > 30 && logged++ < 20)
            LOGI(kTag, "texture conversion: %zu levels in %zu tasks, %.1f ms (%d workers + render thread)%s",
                 bc_jobs_.size(), bc_tasks_.size(), ms, WorkPool::Get().Workers(),
                 quick ? " (quick preview)" : "");
        bc_jobs_.clear();
    }

    // ---- Background conversion of big textures --------------------------------------------------------------
    // A big texture converted to ETC2 on the render thread held the frame for up to half a second (Helio G80:
    // 250-580 ms for a 2048x1024 level): such textures get a quick, coarser encode at once (several times faster)
    // and the full one is made on a background thread, in small batches on the worker pool (a texture the render
    // thread needs meanwhile waits one batch at most). The result replaces the preview at the start of a later
    // command list, unless the texture was re-created or uploaded again in between.
    static constexpr size_t kBgTexels = 512 * 512;  // ETC2 work (texels to convert) from which a texture goes there
    struct BgConversion {
        uint64_t addr = 0, serial = 0, upload_gen = 0;
        std::vector<uint8_t> blocks, out;
        std::vector<BcJob> jobs;                 // blocks / out point into the vectors above
        std::vector<VkBufferImageCopy> regions;  // bufferOffset: into `out`
        double ms = 0;
        std::atomic<bool> stale{false};  // the texture was uploaded again meanwhile: the work is thrown away
    };
    BgConversion* bg_current_ = nullptr;  // the one being converted (bg_mutex_)
    uint64_t bg_superseded_ = 0;          // conversions skipped or stopped: their texture had new data
    std::mutex bg_mutex_;
    std::condition_variable bg_cv_;
    std::deque<std::unique_ptr<BgConversion>> bg_queue_, bg_done_;
    bool bg_started_ = false;
    uint64_t bg_levels_ = 0, bg_dropped_ = 0;
    double bg_ms_ = 0;

    void BgMain() {
        pthread_setname_np(pthread_self(), "dsr-texconv");
        // Light helper threads (cpu_scaling): on the efficiency cores, like the work pool's.
        if (!dsr::platform::LightHelpers() || !dsr::platform::UseSlowCores()) dsr::platform::UseAllCores();
        std::vector<BcTask> tasks;
        for (;;) {
            std::unique_ptr<BgConversion> c;
            {
                std::unique_lock<std::mutex> lk(bg_mutex_);
                bg_cv_.wait(lk, [&] { return !bg_queue_.empty() || quit_.load(); });
                if (bg_queue_.empty()) return;  // Abandon
                c = std::move(bg_queue_.front());
                bg_queue_.pop_front();
                bg_current_ = c.get();
            }
            const auto t0 = std::chrono::steady_clock::now();
            MakeTasks(c->jobs, &tasks);
            // Batches of one task per thread: the pool runs one batch at a time, so the render thread's own
            // conversions get their turn between batches.
            const size_t batch = size_t(WorkPool::Get().Workers()) + 1;
            for (size_t first = 0; first < tasks.size(); first += batch) {
                if (c->stale.load(std::memory_order_relaxed)) break;  // new data for the texture: not worth finishing
                const size_t n = std::min(batch, tasks.size() - first);
                WorkPool::Get().Run(n, [&](size_t i) {
                    const BcTask& k = tasks[first + i];
                    ConvertTask(c->jobs[k.job], k, false);
                });
            }
            c->ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            std::lock_guard<std::mutex> lk(bg_mutex_);
            bg_current_ = nullptr;
            if (c->stale.load(std::memory_order_relaxed)) continue;  // counted when it was marked
            bg_done_.push_back(std::move(c));
        }
    }

    // Moves bc_jobs_ (outputs in the stream, copied by `regions`) to a background conversion; they still get a
    // quick encode into the stream (RunBcJobs(true)).
    void DeferBcJobs(const Image& img, const std::vector<VkBufferImageCopy>& regions) {
        auto c = std::make_unique<BgConversion>();
        c->addr = img.addr;
        c->serial = img.serial;
        c->upload_gen = img.upload_gen;
        size_t blocks = 0, out = 0;
        for (const BcJob& j : bc_jobs_) {
            const int bpb = (j.kind == BcKind::BC1 || j.kind == BcKind::BC4U || j.kind == BcKind::BC4S) ? 8 : 16;
            blocks += size_t(j.bx) * size_t(j.brows) * size_t(j.depth) * size_t(bpb);
            out += (j.out_bytes + 15) & ~size_t(15);
        }
        c->blocks.resize(blocks);
        c->out.resize(out);
        size_t bo = 0, oo = 0;
        for (const BcJob& j : bc_jobs_) {
            const int bpb = (j.kind == BcKind::BC1 || j.kind == BcKind::BC4U || j.kind == BcKind::BC4S) ? 8 : 16;
            const size_t nb = size_t(j.bx) * size_t(j.brows) * size_t(j.depth) * size_t(bpb);
            memcpy(c->blocks.data() + bo, j.blocks, nb);
            BcJob bj = j;
            bj.blocks = c->blocks.data() + bo;
            bj.out = c->out.data() + oo;
            const VkDeviceSize stream_off = VkDeviceSize(j.out - stream_ptr_);
            for (const VkBufferImageCopy& r : regions)
                if (r.bufferOffset == stream_off) {
                    VkBufferImageCopy rr = r;
                    rr.bufferOffset = oo;
                    c->regions.push_back(rr);
                    break;
                }
            c->jobs.push_back(bj);
            bo += nb;
            oo += (j.out_bytes + 15) & ~size_t(15);
        }
        std::lock_guard<std::mutex> lk(bg_mutex_);
        if (!bg_started_) {
            bg_started_ = true;
            std::thread([this] { BgMain(); }).detach();
        }
        // The same texture uploaded again before its earlier conversion ran (streaming during area loads): the earlier
        // one is dropped from the queue, or stopped if it is running. It used to be converted in full and then
        // thrown away when applied (bg_dropped_).
        for (auto it = bg_queue_.begin(); it != bg_queue_.end();)
            if ((*it)->addr == c->addr) {
                it = bg_queue_.erase(it);
                bg_superseded_++;
            } else {
                ++it;
            }
        if (bg_current_ && bg_current_->addr == c->addr && !bg_current_->stale.exchange(true)) bg_superseded_++;
        bg_queue_.push_back(std::move(c));
        bg_cv_.notify_one();
    }

    // Uploads finished background conversions over their previews (start of a command list).
    void ApplyBgConversions() {
        std::deque<std::unique_ptr<BgConversion>> done;
        {
            std::lock_guard<std::mutex> lk(bg_mutex_);
            if (bg_done_.empty()) return;
            done.swap(bg_done_);
        }
        for (auto& c : done) {
            auto it = images_.find(c->addr);
            if (it == images_.end() || it->second.serial != c->serial || it->second.upload_gen != c->upload_gen ||
                c->out.size() > kStreamSize - kMaxUniformRange) {
                bg_dropped_++;
                continue;
            }
            Image& img = it->second;
            Begin();
            EndRendering();
            if (StreamRemaining() < c->out.size() + 1024) Flush();
            const VkDeviceSize off = StreamAlloc(c->out.size(), 16);
            memcpy(stream_ptr_ + off, c->out.data(), c->out.size());
            for (VkBufferImageCopy& r : c->regions) r.bufferOffset += off;
            for (const BcJob& j : c->jobs) CacheEtc(j.key, j.out, j.out_bytes, j.tag);
            Transition(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            Rec([regions = std::move(c->regions), buf = stream_, image = img.image](VkCommandBuffer cb) {
                vkCmdCopyBufferToImage(cb, buf, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, uint32_t(regions.size()),
                                       regions.data());
            });
            bg_levels_ += c->jobs.size();
            bg_ms_ += c->ms;
            static int logged = 0;
            if (logged++ < 20)
                LOGI(kTag, "background texture conversion: %dx%d, %zu levels in %.0f ms (a quick preview was shown "
                     "meanwhile)", img.width, img.height, c->jobs.size(), c->ms);
        }
    }

    // ---- texture data filled in parallel ----------------------------------------------------------------------
    // An area loading in (a bonfire rest, a death, a warp) uploads ~280 textures in one frame: deswizzling them one
    // after another on the render thread held that frame for ~80 ms. Each level's copy is noted when the texture is
    // uploaded (its place in the stream and the copy command are fixed then) and all of them are done together
    // before the commands are submitted, the game memory is written or the list ends (EmitPendingCopies): on the
    // worker pool when there is enough of it.
    struct UploadJob {
        uint8_t* dst;
        const uint8_t* src;
        LevelLayout level;
        bool linear;
        size_t bytes;
    };
    std::vector<UploadJob> upload_jobs_;
    size_t upload_job_bytes_ = 0;
    uint64_t upload_parallel_batches_ = 0, upload_parallel_bytes_ = 0;
    double upload_fill_ms_ = 0;
    void FinishUploads() {
        if (upload_jobs_.empty()) return;
        const auto t0 = std::chrono::steady_clock::now();
        auto run = [this](size_t i) {
            const UploadJob& j = upload_jobs_[i];
            if (j.linear) memcpy(j.dst, j.src, j.bytes);
            else DeswizzleLevel(j.dst, j.src, j.level);
        };
        if (upload_job_bytes_ < (2u << 20) || upload_jobs_.size() < 3) {
            for (size_t i = 0; i < upload_jobs_.size(); i++) run(i);
        } else {
            // Biggest first: the pool's threads take the next job as they finish.
            std::sort(upload_jobs_.begin(), upload_jobs_.end(),
                      [](const UploadJob& a, const UploadJob& b) { return a.bytes > b.bytes; });
            WorkPool::Get().Run(upload_jobs_.size(), run);
            upload_parallel_batches_++;
            upload_parallel_bytes_ += upload_job_bytes_;
        }
        upload_fill_ms_ += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        upload_jobs_.clear();
        upload_job_bytes_ = 0;
    }

    // Fills a sampled texture from game memory: deswizzle each level/layer into the stream, then copy.
    void Upload(Image& img, const TexRef& t) {
        img.uploaded = true;
        img.upload_gen++;
        img.cpu_source = true;
        img.sample_hash = SampleHash(t);
        img.checked_in_list = list_counter_;
        img.check_interval = 1;
        img.next_check_list = list_counter_ + 1;
        const TextureLayout layout = ComputeLayout(t.tex);
        if (!GuestRangeValid(t.addr, layout.total)) {
            LogOnce("upload-range", "texture %dx%d format %d: storage outside known memory, not uploaded",
                    t.tex.width, t.tex.height, t.tex.format);
            return;
        }
        const FormatInfo fi = GetFormatInfo(t.tex.format);
        size_t needed = 0;
        for (int layer = 0; layer < img.layers; layer++)
            for (int lv = 0; lv < img.levels; lv++) {
                const LevelLayout& l = layout.levels[size_t(lv + img.mip_skip)];
                needed += img.bc != BcKind::None ? ConvertedLevelBytes(img, std::max(1, l.width), std::max(1, l.height),
                                                                       l.depth) + 16
                                                 : size_t(l.row_bytes) * l.rows * l.depth + 16;
            }
        if (needed > kStreamSize - kMaxUniformRange) {
            LogOnce("upload-size", "texture too large to upload in one go (%zu bytes)", needed);
            return;
        }
        Begin();
        EndRendering();
        if (StreamRemaining() < needed + 1024) Flush();
        std::vector<VkBufferImageCopy> regions;
        const uint8_t* base = reinterpret_cast<const uint8_t*>(t.addr);
        if (img.bc != BcKind::None) {  // room for every level's deswizzled blocks (converted after the loop)
            size_t scratch = 0;
            for (int layer = 0; layer < img.layers; layer++)
                for (int lv = 0; lv < img.levels; lv++) {
                    const LevelLayout& l = layout.levels[size_t(lv + img.mip_skip)];
                    scratch += size_t(l.row_bytes) * l.rows * l.depth;
                }
            if (bc_scratch_.size() < scratch) bc_scratch_.resize(scratch);
        }
        size_t scratch_used = 0;
        for (int layer = 0; layer < img.layers; layer++) {
            for (int lv = 0; lv < img.levels; lv++) {
                const LevelLayout& l = layout.levels[size_t(lv + img.mip_skip)];
                const size_t n = size_t(l.row_bytes) * l.rows * l.depth;
                const uint8_t* src = base + size_t(layer) * layout.layer_stride + l.offset;
                VkBufferImageCopy r{};
                if (img.bc != BcKind::None) {
                    // Deswizzle the blocks now; they are converted into the upload buffer after the loop (RunBcJobs),
                    // in parallel, or copied from the ETC2 cache.
                    uint8_t* blocks = bc_scratch_.data() + scratch_used;
                    scratch_used += n;
                    if (layout.linear)
                        memcpy(blocks, src, n);
                    else
                        DeswizzleLevel(blocks, src, l);
                    const int w = std::max(1, l.width), h = std::max(1, l.height);
                    const size_t out_bytes = ConvertedLevelBytes(img, w, h, l.depth);
                    VkDeviceSize off = StreamAlloc(out_bytes, 16);
                    BcJob job{img.bc, img.bc_to, EtcHasPunchThrough(img.nvn_format), blocks,
                              int(l.row_bytes / std::max(1, fi.bytes_per_block)), int(l.rows), w, h, l.depth,
                              stream_ptr_ + off, out_bytes, 0, img.astc_block};
                    bool cached = false;
                    if (img.bc_to != BcTo::Decoded && !DirectBc1(job)) {
                        job.key = HashStep(Fnv(blocks, n), uint64_t(img.nvn_format) << 48 ^ uint64_t(w) << 24 ^
                                                               uint64_t(h) ^ uint64_t(l.depth) << 40 ^
                                                               uint64_t(img.bc_to) << 56 ^ uint64_t(img.astc_block) << 60) | 1;
                        auto hit = etc_cache_.find(job.key);
                        if (hit != etc_cache_.end() && hit->second.size() == out_bytes) {
                            memcpy(job.out, hit->second.data(), out_bytes);
                            bc_cache_hits_++;
                            cached = true;
                        } else {
                            // Not in memory: converted in an earlier run? (the cache is opened on first use)
                            const dsr::RuntimeConfig& rc = dsr::GetRuntime().config;
                            TexDiskCache& disk = TexDiskCache::Get();
                            disk.Open(rc.cache_dir, uint64_t(std::max(0, rc.tex_cache_mb)) << 20);
                            if (disk.Enabled()) {
                                const auto d0 = std::chrono::steady_clock::now();
                                job.tag = TexDiskCache::Tag(blocks, n);
                                if (disk.Lookup(job.key, job.tag, job.out, out_bytes)) {
                                    bc_disk_hits_++;
                                    cached = true;
                                }
                                bc_disk_ms_ += std::chrono::duration<double, std::milli>(
                                                   std::chrono::steady_clock::now() - d0).count();
                            }
                        }
                    }
                    if (!cached) bc_jobs_.push_back(job);
                    r.bufferOffset = off;
                    bc_decoded_bytes_ += n;
                } else {
                    VkDeviceSize off = StreamAlloc(n, 16);
                    // Filled with the other uploads before the submission (FinishUploads: in parallel).
                    upload_jobs_.push_back({stream_ptr_ + off, src, l, layout.linear, n});
                    upload_job_bytes_ += n;
                    r.bufferOffset = off;
                    r.bufferRowLength = uint32_t(l.row_bytes / fi.bytes_per_block * fi.block_w);
                    r.bufferImageHeight = uint32_t(l.rows * fi.block_h);
                }
                r.imageSubresource = {img.aspect & ~VK_IMAGE_ASPECT_STENCIL_BIT ? img.aspect & ~VK_IMAGE_ASPECT_STENCIL_BIT
                                                                                 : img.aspect,
                                      uint32_t(lv), uint32_t(layer), 1};
                r.imageExtent = {uint32_t(l.width), uint32_t(img.type == VK_IMAGE_TYPE_1D ? 1 : l.height),
                                 uint32_t(l.depth)};
                regions.push_back(r);
            }
        }
        // The converted texels are in the stream before the copy is recorded. Much ETC2 work: a quick preview now,
        // the full encode in the background.
        bool deferred = false;
        if (img.bc_to != BcTo::Decoded && !bc_jobs_.empty() && !capture_active_) {
            size_t texels = 0;
            for (const BcJob& j : bc_jobs_)
                if (!DirectBc1(j)) texels += size_t(j.w) * size_t(j.h) * size_t(j.depth);
            if (texels >= kBgTexels) {
                DeferBcJobs(img, regions);
                deferred = true;
            }
        }
        RunBcJobs(deferred);
        Transition(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        Rec([regions = std::move(regions), buf = stream_, image = img.image](VkCommandBuffer cb) {
            vkCmdCopyBufferToImage(cb, buf, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, uint32_t(regions.size()),
                                   regions.data());
        });
        img.written = true;
        uploads_++;
        if (img.width == 256 && img.height == 1 && fi.bytes_per_block == 16 && GuestRangeValid(t.addr, 4096)) {
            // Diagnostics (brightness): the final pass's colour lookup table.
            const float* lut = reinterpret_cast<const float*>(t.addr);
            static int logged = 0;
            if (logged++ < 40)
                LOGI(kTag, "lookup table 256x1 @%llx uploaded: [0] %.4f %.4f %.4f | [64] %.4f | [128] %.4f | [255] %.4f %.4f %.4f",
                     (unsigned long long)t.addr, lut[0], lut[1], lut[2], lut[64 * 4], lut[128 * 4], lut[255 * 4],
                     lut[255 * 4 + 1], lut[255 * 4 + 2]);
        }
        if (uploads_ <= 24)
            LOGI(kTag, "uploaded texture %dx%d format %d (%d levels, %d layers, %zu bytes)", img.width, img.height,
                 img.nvn_format, img.levels, img.layers, needed);
    }

    // The Vulkan format a view with NVN format `view_nvn` uses on `img` (UNDEFINED: the image's own).
    VkFormat ViewFormat(const Image& img, int view_nvn) {
        if (!view_nvn || view_nvn == img.nvn_format) return VK_FORMAT_UNDEFINED;
        if (img.bc != BcKind::None && BcKindOf(view_nvn) != BcKind::None) {  // converted: compare converted formats
            const VkFormat f = ConvertedFormat(view_nvn, img.bc_to, img.astc_block);
            if (f == img.vk_format) return VK_FORMAT_UNDEFINED;
            if (f == img.twin && f != VK_FORMAT_UNDEFINED) return f;
        }
        for (VkFormat f : ImageCandidates(view_nvn)) {
            if (f == img.vk_format) return VK_FORMAT_UNDEFINED;
            if (f == img.twin && f != VK_FORMAT_UNDEFINED) {
                if (view_formats_logged_.insert(uint64_t(img.nvn_format) << 32 | uint32_t(view_nvn)).second)
                    LOGI(kTag, "texture of NVN format %d viewed as NVN format %d (Vulkan %d)", img.nvn_format, view_nvn,
                         int(f));
                return f;
            }
        }
        if (view_formats_logged_.insert(uint64_t(img.nvn_format) << 32 | uint32_t(view_nvn) | 1ull << 63).second)
            LOGW(kTag, "texture of NVN format %d viewed as NVN format %d: not supported, its own format is used",
                 img.nvn_format, view_nvn);
        return VK_FORMAT_UNDEFINED;
    }
    std::set<uint64_t> view_formats_logged_;
    VkImageView View(Image& img, VkImageViewType type, uint32_t base_layer, uint32_t layers, uint32_t levels,
                     VkImageAspectFlags aspect, const uint8_t swz[4], uint32_t base_level = 0,
                     VkFormat format = VK_FORMAT_UNDEFINED) {
        Key64 k;
        const uint32_t parts[11] = {uint32_t(type), base_layer, layers, levels, aspect, swz[0], swz[1], swz[2], swz[3],
                                    base_level, uint32_t(format)};
        k.Add(parts, sizeof(parts));
        if (const VkImageView* fast = img.fast_views.Find(k.h)) return *fast;
        std::vector<uint32_t> key(parts, parts + 11);
        auto it = img.views.find(key);
        if (it != img.views.end()) return it->second;
        if (format != VK_FORMAT_UNDEFINED && format != img.vk_format && !img.mutable_fmt && !MakeMutable(img))
            format = VK_FORMAT_UNDEFINED;  // could not re-create: its own format
        VkImageViewCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        ci.image = img.image;
        ci.viewType = type;
        ci.format = format != VK_FORMAT_UNDEFINED ? format : img.vk_format;
        uint8_t sw[4] = {swz[0], swz[1], swz[2], swz[3]};
        if (img.bc != BcKind::None && img.bc_to == BcTo::AstcLa) {
            // BC5 stored as ASTC luminance + alpha reads as (L, L, L, A); BC5 reads as (R, G, 0, 1): R from L, G from A.
            for (uint8_t& c : sw) c = c == 3 ? 5 : c == 4 ? 0 : c == 5 ? 1 : c;
        }
        ci.components = {Swizzle(sw[0]), Swizzle(sw[1]), Swizzle(sw[2]), Swizzle(sw[3])};
        ci.subresourceRange = {aspect, base_level, levels, base_layer, layers};
        VkImageView v = VK_NULL_HANDLE;
        if (vkCreateImageView(device_, &ci, nullptr, &v) != VK_SUCCESS) {
            LogOnce("view", "vkCreateImageView failed (format %d, type %d)", img.nvn_format, int(type));
            v = VK_NULL_HANDLE;
        }
        img.views[key] = v;
        img.fast_views.Insert(k.h, v);
        return v;
    }
    // The level/layer a render target view selects (clamped to the image).
    static uint32_t SubLevel(const Image& img, int level) { return uint32_t(std::clamp(level, 0, img.levels - 1)); }
    static uint32_t SubLayer(const Image& img, int layer) {
        return uint32_t(std::clamp(layer, 0, (img.type == VK_IMAGE_TYPE_3D ? img.depth : img.layers) - 1));
    }
    VkImageView AttachmentView(Image& img, int layer = 0, int level = 0, int view_nvn = 0) {
        static const uint8_t kIdentity[4] = {2, 3, 4, 5};
        return View(img, img.type == VK_IMAGE_TYPE_1D ? VK_IMAGE_VIEW_TYPE_1D : VK_IMAGE_VIEW_TYPE_2D,
                    img.type == VK_IMAGE_TYPE_3D ? 0 : SubLayer(img, layer), 1, 1, img.aspect, kIdentity, SubLevel(img, level),
                    ViewFormat(img, view_nvn));
    }
    // View matching what the shader declared for the slot.
    VkImageView SampledView(Image& img, shader::TexDim dim, bool array, const uint8_t swz[4], const TexRef* ref = nullptr) {
        VkImageViewType type;
        uint32_t layers = 1;
        switch (dim) {
            case shader::TexDim::D1: type = array ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D; break;
            case shader::TexDim::D3: type = VK_IMAGE_VIEW_TYPE_3D; break;
            case shader::TexDim::Cube:
                type = array ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE;
                layers = array ? uint32_t(img.layers / 6 * 6) : 6;
                break;
            default: type = array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D; break;
        }
        // A texture view registered with the texture picks the first level/layer (and counts).
        const uint32_t base_level = ref ? SubLevel(img, ref->level - img.mip_skip) : 0;  // mip_skip: one level less
        uint32_t levels = uint32_t(img.levels) - base_level;
        if (ref && ref->view_levels > 0) levels = std::min<uint32_t>(levels, uint32_t(ref->view_levels));
        uint32_t base_layer = 0;
        if (ref && img.type != VK_IMAGE_TYPE_3D && dim != shader::TexDim::Cube) base_layer = SubLayer(img, ref->layer);
        if (array && dim != shader::TexDim::Cube) {
            layers = uint32_t(img.layers) - base_layer;
            if (ref && ref->view_layers > 0) layers = std::min<uint32_t>(layers, uint32_t(ref->view_layers));
        }
        const bool type_ok = (dim == shader::TexDim::D3) == (img.type == VK_IMAGE_TYPE_3D) &&
                             (dim == shader::TexDim::D1) == (img.type == VK_IMAGE_TYPE_1D) &&
                             (dim != shader::TexDim::Cube || img.layers >= 6) && base_layer + layers <= uint32_t(img.layers);
        if (!type_ok) return VK_NULL_HANDLE;
        VkImageAspectFlags aspect = img.aspect;
        if (aspect & VK_IMAGE_ASPECT_DEPTH_BIT) aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        return View(img, type, base_layer, layers, levels, aspect, swz, base_level,
                    ref ? ViewFormat(img, ref->view_format) : VK_FORMAT_UNDEFINED);
    }

    // Formats the GPU cannot filter linearly (32-bit float on Adreno, unlike the Switch): sampling them with a
    // linear sampler is undefined in Vulkan and reads zeros here. Such textures get a nearest sampler.
    std::unordered_set<uint64_t> manual_filter_logged_;
    bool Filterable(const Image& img) {
        const bool ok = img.features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        if (!ok && unfilterable_logged_.insert(img.nvn_format).second)
            LOGI(kTag, "NVN format %d (Vulkan %d) cannot be filtered linearly on this GPU: sampled with nearest filtering",
                 img.nvn_format, img.vk_format);
        return ok;
    }
    VkSampler Sampler(const SamplerObj& s, bool shadow, bool filterable = true) {
        Key64 fk;
        fk.Add(&s, sizeof(SamplerObj));
        fk.Add(shadow);
        fk.Add(filterable);
        if (const VkSampler* fast = samplers_fast_.Find(fk.h)) return *fast;
        std::vector<uint32_t> key(sizeof(SamplerObj) / 4 + 2);
        memcpy(key.data(), &s, sizeof(SamplerObj));
        key[key.size() - 2] = shadow;
        key.back() = filterable;
        auto it = samplers_.find(key);
        if (it != samplers_.end()) return it->second;
        VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        ci.magFilter = s.mag_filter == 0 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        ci.minFilter = (s.min_filter == 0 || s.min_filter == 2 || s.min_filter == 4) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        ci.mipmapMode = (s.min_filter == 4 || s.min_filter == 5) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        ci.addressModeU = AddressMode(s.wrap[0]);
        ci.addressModeV = AddressMode(s.wrap[1]);
        ci.addressModeW = AddressMode(s.wrap[2]);
        if (!filterable) {
            ci.magFilter = VK_FILTER_NEAREST;
            ci.minFilter = VK_FILTER_NEAREST;
            ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        }
        ci.mipLodBias = s.lod_bias;
        ci.minLod = std::max(0.0f, s.lod_min);
        ci.maxLod = (s.min_filter <= 1) ? 0.25f : std::max(ci.minLod, std::min(s.lod_max, 16.0f));
        // Settings anisotropy 0 / 2-16: the player's choice instead of the game's, on mipmapped linear samplers (the
        // world's textures; the HUD's single-level ones and nearest-filtered lookups are left as they are).
        const int aniso_force = dsr::GetRuntime().config.anisotropy;
        const bool mipmapped_linear = ci.minFilter == VK_FILTER_LINEAR && s.min_filter >= 2 && ci.maxLod > 0.25f;
        if (aniso_force >= 0 && filterable && !shadow && mipmapped_linear) {
            if (aniso_force >= 2 && features_.samplerAnisotropy) {
                ci.anisotropyEnable = VK_TRUE;
                ci.maxAnisotropy = std::min(float(aniso_force), props_.limits.maxSamplerAnisotropy);
            }
            LogOnce(("anisoset" + std::to_string(int(s.max_anisotropy))).c_str(),
                    "settings anisotropy %d: a sampler the game set to %.0fx uses %.0fx", aniso_force, s.max_anisotropy,
                    ci.anisotropyEnable ? ci.maxAnisotropy : 1.0f);
        } else if (filterable && features_.samplerAnisotropy && s.max_anisotropy > 1.0f) {
            ci.anisotropyEnable = VK_TRUE;
            ci.maxAnisotropy = std::min(s.max_anisotropy, props_.limits.maxSamplerAnisotropy);
            // `max_anisotropy` (settings): a lower limit than the game's, for slower GPUs (0 = the game's).
            const int cap = dsr::GetRuntime().config.max_anisotropy;
            if (cap > 0) ci.maxAnisotropy = std::min(ci.maxAnisotropy, float(std::max(cap, 1)));
            LogOnce(("aniso" + std::to_string(int(s.max_anisotropy))).c_str(),
                    "sampler with anisotropic filtering: the game asks for %.0fx, used %.0fx", s.max_anisotropy,
                    ci.maxAnisotropy);
            if (ci.maxAnisotropy <= 1.0f) ci.anisotropyEnable = VK_FALSE;
        }
        if (shadow) {
            ci.compareEnable = VK_TRUE;
            // The game's shadow lookups (GREATER) give the shadow amount: the shaders compute light as 1 - result *
            // strength, so 1 means shadowed (surface farther than the shadow map's texel), as in Vulkan.
            ci.compareOp = s.compare_mode ? CompareOp(s.compare_func) : VK_COMPARE_OP_LESS_OR_EQUAL;
            // shadow_quality 0 (no shadows): every lookup answers "lit" (0: the shaders compute light as 1 - result).
            if (dsr::GetRuntime().config.shadow_quality == 0) ci.compareOp = VK_COMPARE_OP_NEVER;
            else switch (dsr::GetRuntime().config.shadow_compare) {  // diagnostics (settings shadow_compare)
                case 1: ci.compareOp = s.compare_mode ? SwapCompareOperands(CompareOp(s.compare_func)) : VK_COMPARE_OP_GREATER_OR_EQUAL; break;
                case 2: ci.compareOp = VK_COMPARE_OP_ALWAYS; break;
                case 3: ci.compareOp = VK_COMPARE_OP_NEVER; break;
                default: break;
            }
        }
        ci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        VkSampler smp = VK_NULL_HANDLE;
        vkCreateSampler(device_, &ci, nullptr, &smp);
        samplers_[key] = smp;
        samplers_fast_.Insert(fk.h, smp);
        return smp;
    }

    // Viewport, scissor, blend constants and stencil values of a draw.
    struct DynState {
        VkViewport vp;
        VkRect2D sc;
        float blend[4];
        uint32_t stencil[6];
        float bias[3];  // depth bias: constant (units), clamp, slope (factor)
    };
    // One draw for the recorder: everything it needs, worked out on the render thread.
    struct DrawPacket {
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkDescriptorSetLayout set_layouts[2] = {};
        DynState dyn{};
        float push[4] = {};
        VkBuffer index_buf = VK_NULL_HANDLE;
        VkDeviceSize index_off = 0;
        VkIndexType index_type = VK_INDEX_TYPE_UINT32;
        bool indexed = false;
        uint32_t count = 0, instances = 0, first_vertex = 0, base_instance = 0;
        int32_t vertex_offset = 0;
        uint32_t query = UINT32_MAX;  // occlusion query index (captures)
        VkQueryPool occ_pool = VK_NULL_HANDLE;  // skip_hidden: the slot's occlusion pool and query index
        uint32_t occ_q = UINT32_MAX;
        uint16_t n_vb = 0, n_tex = 0, n_ubo = 0;
    };
    // ======================================================================================================
    // recorder thread
    // ======================================================================================================
    // The render thread works out each draw (shaders, textures, uniform and vertex data, pipeline, render pass)
    // and queues the result; the recorder thread builds the descriptor sets and records the Vulkan commands, so
    // the two halves of a draw run on two cores. Commands keep their order: every command goes through Rec(), or
    // through SyncCmd() which first waits for the recorder. The recorder alone uses the command buffer, the
    // descriptor pools and caches and the bound-state trackers while it runs; the render thread touches them only
    // after Drain() (submits, resets, statistics). Diagnostics captures record everything on the render thread.
    using OpRun = void (*)(VulkanBackend*, uint8_t*);
    using OpDestroy = void (*)(uint8_t*);
    struct OpHead {
        OpRun run;
        OpDestroy destroy;
        size_t bytes;  // header and payload
    };
    struct OpBatch {
        std::unique_ptr<uint8_t[]> buf;
        size_t cap = 0, used = 0;
        uint32_t ops = 0;
    };
    static constexpr size_t kHeadBytes = (sizeof(OpHead) + 15) & ~size_t(15);
    static constexpr size_t kBatchBytes = 64 << 10;
    OpBatch* rec_batch_ = nullptr;     // being filled (render thread)
    // Batches handed to the recorder and returned by it: single-producer / single-consumer rings, so a handoff
    // takes no lock (the mutex below is only for the recorder going to sleep and being woken). The lock was
    // taken four times per batch (~12,000 batches per 10 s) and was the render thread's main system-call site.
    template <size_t N>
    struct SpscRing {
        OpBatch* slot[N] = {};
        alignas(64) std::atomic<size_t> head{0};  // next to read (consumer)
        alignas(64) std::atomic<size_t> tail{0};  // next to write (producer)
        bool Push(OpBatch* b) {
            const size_t t = tail.load(std::memory_order_relaxed);
            if (t - head.load(std::memory_order_acquire) >= N) return false;
            slot[t % N] = b;
            tail.store(t + 1, std::memory_order_release);
            return true;
        }
        OpBatch* Pop() {
            const size_t h = head.load(std::memory_order_relaxed);
            if (h == tail.load(std::memory_order_acquire)) return nullptr;
            OpBatch* b = slot[h % N];
            head.store(h + 1, std::memory_order_release);
            return b;
        }
        bool Empty() const { return head.load(std::memory_order_acquire) == tail.load(std::memory_order_acquire); }
    };
    SpscRing<1024> rec_queue_;         // render thread -> recorder
    SpscRing<1024> rec_free_;          // recorder -> render thread (emptied batches to reuse)
    std::atomic<bool> rec_sleeping_{false};  // the recorder waits (or is about to) on rec_cv_
    std::atomic<int> rec_queued_{0};   // batches in rec_queue_
    uint64_t rec_wakes_ = 0;           // render thread: times it had to wake the recorder
    std::atomic<bool> rec_busy_{false};
    std::mutex rec_mutex_;
    std::condition_variable rec_cv_;
    bool rec_started_ = false;
    std::atomic<uint64_t> rec_ns_{0};  // recorder busy time
    double drain_ms_ = 0;              // render thread waiting for the recorder
    uint64_t rec_batches_ = 0;

    bool Async() const { return rec_started_ && !capture_active_; }
    void StartRecorder() {
        if (rec_started_ || !dsr::GetRuntime().config.record_thread) return;
        rec_started_ = true;
        std::thread([this] {
            pthread_setname_np(pthread_self(), "dsr-record");
            profiler::RegisterCurrentThread("dsr-record");
            if (dsr::GetRuntime().config.fast_cores)
                dsr::platform::PreferFastCores("recorder thread");  // also restored if the system resets it
            else
                KeepOffSlowCores();
            // How long to wait awake for the next batch before sleeping: adapts to how often that wait pays off.
            // A fixed 250 us wait caught few batches (they come every ~0.8 ms on average, an AYN Thor log: 12600
            // batches per 10 s) and took ~1.5 s of CPU per 10 s, a third of it reading the clock.
            int spin_us = 60, misses = 0;
            for (;;) {
                if (rec_queued_.load(std::memory_order_acquire) == 0) {
                    const auto spin_until = std::chrono::steady_clock::now() + std::chrono::microseconds(spin_us);
                    bool caught = false;
                    for (int i = 1;; i++) {
                        if (rec_queued_.load(std::memory_order_acquire) != 0) {
                            caught = true;
                            break;
                        }
                        if ((i & 1023) == 0 && std::chrono::steady_clock::now() > spin_until) break;
                        CpuRelax();
                    }
                    if (caught) {
                        misses = 0;
                        spin_us = std::min(spin_us + 20, 200);
                    } else if (++misses >= 4) {
                        misses = 0;
                        spin_us = std::max(spin_us / 2, 15);
                    }
                }
                if (rec_queue_.Empty()) {
                    // Announced before the last look at the queue (both sides use sequentially consistent
                    // operations): a batch published after that look sees the flag and wakes us.
                    std::unique_lock<std::mutex> lk(rec_mutex_);
                    rec_sleeping_.store(true, std::memory_order_seq_cst);
                    std::atomic_thread_fence(std::memory_order_seq_cst);
                    rec_cv_.wait(lk, [&] { return !rec_queue_.Empty() || quit_.load(); });
                    rec_sleeping_.store(false, std::memory_order_relaxed);
                    if (rec_queue_.Empty()) return;  // Abandon
                }
                OpBatch* b = rec_queue_.Pop();
                rec_busy_.store(true, std::memory_order_relaxed);
                rec_queued_.fetch_sub(1, std::memory_order_release);  // publishes rec_busy_ = true
                const auto t0 = std::chrono::steady_clock::now();
                RunBatch(*b);
                rec_ns_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now() - t0).count());
                b->used = 0;
                b->ops = 0;
                if (!rec_free_.Push(b)) delete b;
                rec_busy_.store(false, std::memory_order_release);  // Drain() sees everything recorded so far
            }
        }).detach();
        LOGI(kTag, "recorder thread on: draws are prepared on the render thread and recorded on a second thread");
    }
    void RunBatch(OpBatch& b) {
        for (size_t at = 0; at < b.used;) {
            auto* h = reinterpret_cast<OpHead*>(b.buf.get() + at);
            uint8_t* p = b.buf.get() + at + kHeadBytes;
            h->run(this, p);
            if (h->destroy) h->destroy(p);
            at += h->bytes;
        }
        b.used = 0;
        b.ops = 0;
    }
    // Space for one queued command (render thread).
    uint8_t* RecAlloc(size_t payload, OpRun run, OpDestroy destroy) {
        const size_t total = kHeadBytes + ((payload + 15) & ~size_t(15));
        if (rec_batch_ && rec_batch_->used + total > rec_batch_->cap) Publish();
        if (!rec_batch_) {
            rec_batch_ = rec_free_.Pop();
            if (!rec_batch_) rec_batch_ = new OpBatch;
            const size_t cap = std::max(total, kBatchBytes);
            if (rec_batch_->cap < cap) {
                rec_batch_->buf.reset(new uint8_t[cap]);  // 16-byte aligned (operator new[] on arm64)
                rec_batch_->cap = cap;
            }
        }
        uint8_t* p = rec_batch_->buf.get() + rec_batch_->used;
        *reinterpret_cast<OpHead*>(p) = {run, destroy, total};
        rec_batch_->used += total;
        rec_batch_->ops++;
        return p + kHeadBytes;
    }
    // Hands the batch being filled to the recorder. A sleeping recorder is woken only once two batches wait
    // (`eager`: Drain and full batches wake it at once): waking it cost a system call for ~90% of all batches
    // (~16,000 per 10 s on the AYN Thor), the render thread's main one.
    void Publish(bool eager = true) {
        if (rec_batch_ && rec_batch_->ops) {
            rec_queued_.fetch_add(1, std::memory_order_release);  // before the push: Drain() never sees it idle early
            while (!rec_queue_.Push(rec_batch_)) CpuRelax();     // 1024 batches behind: wait for the recorder
            rec_batch_ = nullptr;
            rec_batches_++;
        }
        // Also with nothing new: a batch published lazily before may still wait for a sleeping recorder.
        if (rec_queued_.load(std::memory_order_relaxed) == 0) return;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (rec_sleeping_.load(std::memory_order_seq_cst) &&
            (eager || rec_queued_.load(std::memory_order_relaxed) >= 2)) {
            rec_wakes_++;
            std::lock_guard<std::mutex> lk(rec_mutex_);
            rec_cv_.notify_one();
        }
    }
    // Publishes small batches so the recorder starts early (about 50 draws' worth).
    void MaybePublish() {
        if (rec_batch_ && (rec_batch_->used >= (40u << 10) || rec_batch_->ops >= 160)) Publish(false);
    }
    // Waits until everything queued is recorded (render thread).
    void Drain() {
        if (!rec_started_) return;
        EmitPendingCopies();  // the slot's copies go to the worker before its submission is queued
        Publish();
        auto idle = [&] {
            return rec_queued_.load(std::memory_order_acquire) == 0 && !rec_busy_.load(std::memory_order_acquire);
        };
        if (idle()) return;
        // The wait is short (the end of the recorder's last batch): spin, so neither thread is put to sleep.
        MsTimer t(drain_ms_);
        for (int i = 0; !idle(); i++) {
            if ((i & 1023) == 1023) std::this_thread::yield();
            else CpuRelax();
        }
    }
    static void CpuRelax() {
#if defined(__aarch64__)
        asm volatile("yield" ::: "memory");
#endif
    }
    // The recorder runs on the performance cores: on the efficiency cores the driver's recording is several
    // times slower, and the render thread would wait for it at every submit.
    static void KeepOffSlowCores() {
#if defined(__linux__)
        long khz[32] = {};
        long lowest = 0, highest = 0;
        for (int cpu = 0; cpu < 32; cpu++) {
            char path[96];
            snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
            if (FILE* f = fopen(path, "r")) {
                if (fscanf(f, "%ld", &khz[cpu]) != 1) khz[cpu] = 0;
                fclose(f);
            }
            if (khz[cpu] > 0 && (!lowest || khz[cpu] < lowest)) lowest = khz[cpu];
            highest = std::max(highest, khz[cpu]);
        }
        if (!lowest || lowest == highest) return;  // one kind of core
        cpu_set_t set;
        CPU_ZERO(&set);
        std::string list;
        for (int cpu = 0; cpu < 32; cpu++)
            if (khz[cpu] > lowest) {
                CPU_SET(cpu, &set);
                list += " " + std::to_string(cpu);
            }
        const int r = sched_setaffinity(0, sizeof(set), &set);
        LOGI(kTag, "recorder thread on CPUs%s: %s", list.c_str(), r == 0 ? "ok" : "refused");
#endif
    }
    // Records `f(command buffer)`: on the recorder, or here when it is off.
    template <class F>
    void Rec(F&& f) {
        using T = std::decay_t<F>;
        static_assert(alignof(T) <= 16, "queued command over-aligned");
        if (!Async()) {
            Drain();
            f(cmd_);
            return;
        }
        OpDestroy destroy = nullptr;
        if constexpr (!std::is_trivially_destructible_v<T>) destroy = [](uint8_t* q) { reinterpret_cast<T*>(q)->~T(); };
        uint8_t* p = RecAlloc(sizeof(T), [](VulkanBackend* self, uint8_t* q) { (*reinterpret_cast<T*>(q))(self->cmd_); },
                              destroy);
        new (p) T(std::forward<F>(f));
        MaybePublish();
    }
    // The command buffer, for recording here directly (diagnostics): the recorder is idle.
    VkCommandBuffer SyncCmd() {
        Drain();
        return cmd_;
    }

    // ======================================================================================================
    // command buffer helpers
    // ======================================================================================================
    // Everything recorded state-skipping relies on starts over with a new command buffer.
    void InvalidateBoundState() {
        bound_pipeline_ = VK_NULL_HANDLE;
        bound_layout_ = VK_NULL_HANDLE;
        bound_sets_[0] = bound_sets_[1] = VK_NULL_HANDLE;
        dyn_valid_ = false;
        for (auto& b : bound_vb_) b = {VK_NULL_HANDLE, 0};
        bound_ib_ = {VK_NULL_HANDLE, 0};
        bound_ib_type_ = VK_INDEX_TYPE_MAX_ENUM;
        push_valid_ = false;
    }
    // Starts the current slot's command buffer (on the recorder: cmd_ is the recorder's).
    void BeginCommands() {
        Rec([this, i = slot_](VkCommandBuffer) {
            cmd_ = slots_[i].cmd;
            InvalidateBoundState();
            vkResetCommandBuffer(cmd_, 0);
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(cmd_, &bi);
            if (VkQueryPool occ = slots_[i].occ) vkCmdResetQueryPool(cmd_, occ, 0, kOccQueries);
            if (VkQueryPool ts = slots_[i].ts) {
                vkCmdResetQueryPool(cmd_, ts, 0, 2);
                vkCmdWriteTimestamp(cmd_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, ts, 0);
            }
        });
    }
    struct Slot;
    // GPU time of a finished submission (its fence has signalled), added to the 10 s statistics.
    double gpu_busy_ms_ = 0;
    double gpu_partial_ms_ = 0;  // GPU time of a list's earlier parts, not yet counted
    // ---- split submissions (settings.txt split_submit) ----
    // A list used to reach the GPU as one submission at its end: the GPU started a frame only once the render thread
    // and the recorder had gone through all of it (~10 ms on a Thor), then drew it (~12 ms). Now, at a draw on other
    // render targets than the one before (its pass would end anyway: no extra tile store / load; before the draw puts
    // anything in the stream) when at least kSplitDraws draws have been recorded since the last submission, what is recorded goes to the GPU and recording goes on in the next slot: the GPU draws the first
    // passes while the rest is still being translated (less latency, steadier finish times). Not when the next
    // slot's previous work has not finished (that wait would stall the render thread), not in profiled or captured
    // frames, at most kMaxSplits per list.
    static constexpr uint64_t kSplitDraws = 300;
    static constexpr int kMaxSplits = 2;
    uint64_t split_from_draw_ = 0;
    uint64_t last_rt_sig_ = 0;  // the previous draw's render targets (Draw)
    int splits_in_list_ = 0;
    uint64_t splits_ = 0;
    void MaybeSplitSubmit() {
        const int mode = dsr::GetRuntime().config.split_submit;
        if (!recording_ || mode == 0 || (mode == 2 && !split_auto_on_) || splits_in_list_ >= kMaxSplits ||
            prof_state_ == kProfRecording || capture_active_ || drawn_ - split_from_draw_ < kSplitDraws)
            return;
        Slot& next = slots_[(slot_ + 1) % kSlots];
        if (next.pending && (next.submits_done.load(std::memory_order_acquire) != next.submits_queued ||
                             vkGetFenceStatus(device_, next.fence) != VK_SUCCESS))
            return;
        split_from_draw_ = drawn_;
        splits_in_list_++;
        splits_++;
        EndRendering();  // what this draw's EnsureRendering would do (its targets differ)
        slots_[slot_].partial = true;
        SubmitAndWait(VK_NULL_HANDLE, VK_NULL_HANDLE);
        CollectOcclusion(slots_[slot_]);  // as Flush: the new slot's earlier queries (done on the GPU)
        recording_ = false;
        Begin();
    }
    // Silent GPU fault: some drivers (MediaTek's Mali driver, "MTK_SUPPRESS_DEVICE_LOST") never report a lost device.
    // After a GPU fault (logcat: "GROUP_ERROR_FATAL") they rebuild the queue themselves; fences still signal and frames
    // still "present", but the GPU no longer runs what is submitted: the picture freezes while the game goes on
    // (Infinix X6871 log: GPU busy 15.5 s per 10 s, then 4 ms).
    // The evidence: every submission ends by having the GPU write a marker (vkCmdFillBuffer into progress_buf_,
    // host-visible). A submission whose fence signalled but whose marker was never written did not run. Timestamps
    // alone are not evidence: the Mali-G610 driver 54.1 (Infinix X6871, 12-02 08:32 log) read 0 for 654 submissions
    // while 59 frames a second reached the screen, and a renderer was restarted for that (08:17 log). Without the
    // marker buffer (it could not be made), zero timestamps are the fallback evidence, as before. Once this renderer
    // has shown the GPU running work, 60 not-run submissions in a row over at least 2 s are handled as a lost GPU.
    VkBuffer progress_buf_ = VK_NULL_HANDLE;
    VkDeviceMemory progress_mem_ = VK_NULL_HANDLE;
    volatile uint32_t* progress_ptr_ = nullptr;
    uint32_t progress_seq_ = 0;  // recorder thread
    void CreateProgressBuffer() {
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = 4 * 16;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (vkCreateBuffer(device_, &bci, nullptr, &progress_buf_) != VK_SUCCESS) {
            progress_buf_ = VK_NULL_HANDLE;
            return;
        }
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(device_, progress_buf_, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex =
            FindMemory(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        void* p = nullptr;
        const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        if ((mem_props_.memoryTypes[ai.memoryTypeIndex].propertyFlags & host) != host || vkAllocateMemory(device_, &ai, nullptr, &progress_mem_) != VK_SUCCESS ||
            vkBindBufferMemory(device_, progress_buf_, progress_mem_, 0) != VK_SUCCESS ||
            vkMapMemory(device_, progress_mem_, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS || !p) {
            if (progress_mem_) vkFreeMemory(device_, progress_mem_, nullptr);
            vkDestroyBuffer(device_, progress_buf_, nullptr);
            progress_buf_ = VK_NULL_HANDLE;
            progress_mem_ = VK_NULL_HANDLE;
            LOGW(kTag, "GPU progress markers unavailable: silent GPU faults judged by timestamps alone");
            return;
        }
        memset(p, 0, size_t(bci.size));
        progress_ptr_ = static_cast<volatile uint32_t*>(p);
    }
    uint64_t gpu_good_timings_ = 0, slot_draw_mark_ = 0;
    int gpu_empty_run_ = 0;
    std::chrono::steady_clock::time_point gpu_empty_since_{};
    uint64_t gpu_empty_total_ = 0, gpu_zero_but_ran_ = 0;
    void CheckSilentFault(const Slot& sl, double ms) {
        if (sl.draws < 50) return;  // too little work to tell
        // -1: no marker to check; 1: the GPU wrote this submission's marker; 0: it did not.
        int marker = -1;
        if (progress_ptr_ && sl.marker) {
            const size_t i = size_t(&sl - slots_);
            marker = i < size_t(kSlots) && progress_ptr_[i] == sl.marker ? 1 : 0;
        }
        const bool ran = marker == 1 || (marker < 0 && ms >= 0.02);
        if (ran) {
            if (ms < 0.02 && gpu_zero_but_ran_++ < 3)
                LOGI(kTag, "a submission of %llu draws read %.3f ms of GPU time but the GPU ran it (its progress "
                           "marker was written): this driver's timestamps are unreliable, not a fault",
                     (unsigned long long)sl.draws, ms);
            gpu_good_timings_++;
            gpu_empty_run_ = 0;
            return;
        }
        gpu_empty_total_++;
        if (gpu_good_timings_ < 100) return;  // this renderer never showed the GPU running work: no judgement
        const auto now = std::chrono::steady_clock::now();
        if (gpu_empty_run_++ == 0) {
            gpu_empty_since_ = now;
            LOGW(kTag, "a submission of %llu draws %s: watching for a silent GPU fault", (unsigned long long)sl.draws,
                 marker == 0 ? "finished without the GPU writing its progress marker" : "took no GPU time");
        }
        if (gpu_empty_run_ >= 60 && now - gpu_empty_since_ >= std::chrono::seconds(2)) {
            int expected = 0;
            if (lost_.compare_exchange_strong(expected, kLostSilent))
                LOGW(kTag, "the GPU has run none of the last %d submissions (%.1f s; %s; the driver hides the fault): "
                           "handled as a lost GPU (the renderer restarts)",
                     gpu_empty_run_, std::chrono::duration<double>(now - gpu_empty_since_).count(),
                     marker == 0 ? "their progress markers were never written" : "no GPU time");
        }
    }
    // split_submit 2 (automatic): splitting a list lets the GPU start while the CPU is still translating the rest,
    // which helps only when the GPU waits for the CPU. A GPU that is busy all the time (the frame rate set by the GPU:
    // most phones below the flagships) gains nothing, and every extra submission costs time in the driver (more on
    // older drivers). Every 5 s: off when the GPU was busy over 90% of the time or a submission took over 0.5 ms on
    // average; on again below 75% with cheap submissions.
    bool split_auto_on_ = true;
    double split_gpu_ms_ = 0;
    std::atomic<uint64_t> split_submit_ns_{0}, split_submit_calls_{0};
    std::chrono::steady_clock::time_point split_window_{};
    int split_changes_logged_ = 0;
    void SplitAutoCheck() {
        if (dsr::GetRuntime().config.split_submit != 2) return;
        const auto now = std::chrono::steady_clock::now();
        if (split_window_ == std::chrono::steady_clock::time_point{}) {
            split_window_ = now;
            return;
        }
        const double ms = std::chrono::duration<double, std::milli>(now - split_window_).count();
        if (ms < 5000.0) return;
        const double busy = split_gpu_ms_ / ms;
        const uint64_t calls = split_submit_calls_.exchange(0), ns = split_submit_ns_.exchange(0);
        const double submit_ms = calls ? ns / 1e6 / double(calls) : 0.0;
        split_gpu_ms_ = 0;
        split_window_ = now;
        const bool on = split_auto_on_ ? (busy <= 0.90 && submit_ms <= 0.5) : (busy < 0.75 && submit_ms <= 0.5);
        if (on != split_auto_on_) {
            split_auto_on_ = on;
            if (split_changes_logged_++ < 20)
                LOGI(kTag, "split_submit auto: %s (GPU busy %.0f%% of the last %.0f s, %.2f ms per submission)",
                     on ? "frames split again (the GPU waited for the CPU)"
                        : busy > 0.90 ? "frames sent whole (the GPU is busy all the time: splitting gains nothing)"
                                      : "frames sent whole (submissions are slow on this driver)",
                     busy * 100.0, ms / 1000.0, submit_ms);
        }
    }
    void CollectGpuTime(Slot& sl) {
        if (!sl.ts || !sl.ts_written) return;
        sl.ts_written = false;
        uint64_t t[2] = {0, 0};
        const VkResult qr = vkGetQueryPoolResults(device_, sl.ts, 0, 2, sizeof(t), t, 8, VK_QUERY_RESULT_64_BIT);
        CheckSilentFault(sl, qr == VK_SUCCESS && t[1] > t[0]
                                 ? double(t[1] - t[0]) * props_.limits.timestampPeriod / 1e6 : 0.0);
        if (qr == VK_SUCCESS && t[1] > t[0]) {
            const double ms = double(t[1] - t[0]) * props_.limits.timestampPeriod / 1e6;
            gpu_busy_ms_ += ms;
            split_gpu_ms_ += ms;
            // A list split into several submissions (split_submit): its parts' time goes with its last part, so a
            // list still counts whole (fps = auto, and the pacing estimate).
            if (sl.partial) {
                gpu_partial_ms_ += ms;
                gpu_by_seq_[sl.seq % kFrameRecs] = {sl.seq, 0.0f};  // counted with the list's last part
                return;
            }
            // The estimate (pacing without display timing) takes the whole list: with the GPU busy, the earlier
            // parts are not done when the last one is submitted (13 ms frames read as 1-2 ms from the last part).
            const double whole = ms + gpu_partial_ms_;
            gpu_by_seq_[sl.seq % kFrameRecs] = {sl.seq, float(whole)};
            gpu_est_ms_ += (whole > gpu_est_ms_ ? 0.5 : 0.05) * (whole - gpu_est_ms_);
            gpu_partial_ms_ = 0;
            dsr::ReportGpuFrameTime(whole);  // fps = auto weighs it against the frame period
        }
    }

    // Submits the current slot's commands and moves to the other slot. The CPU waits only if that slot's
    // previous submission is still running (so CPU recording and GPU execution overlap by one submission).
    // The recorder ends the buffer and submits it once it has recorded everything queued before; the render
    // thread moves on to the next slot without waiting (it waited ~1.5 ms a frame for the recorder's tail).
    void SubmitAndWait(VkSemaphore wait, VkSemaphore signal) {
        EmitPendingCopies();  // before the submission (they fill this slot's stream)
        Slot& sl = slots_[slot_];
        sl.ts_written = sl.ts != VK_NULL_HANDLE;
        sl.draws = drawn_ - slot_draw_mark_;
        slot_draw_mark_ = drawn_;
        sl.pending = true;
        sl.submits_queued++;
        sl.seq = ++submit_seq_;
        Rec([this, i = slot_, wait, signal, copies = copy_batches_queued_](VkCommandBuffer) {
            WaitCopiesRecorder(copies);  // this slot's stream must be filled before the GPU reads it
            SubmitSlot(i, wait, signal);
        });
        Publish();  // the GPU gets it as soon as the recorder is done
        NextSlot();
    }
    // Recorder: ends slot i's command buffer and submits it (its fence always gets signalled).
    void WaitCopiesRecorder(uint64_t target) {
        for (int i = 0; copy_batches_done_.load(std::memory_order_acquire) < target; i++) {
            if ((i & 1023) == 1023) std::this_thread::yield();
            else CpuRelax();
        }
    }
    void SubmitSlot(int i, VkSemaphore wait, VkSemaphore signal) {
        Slot& sl = slots_[i];
        // The GPU writes the submission's marker last (no render pass is open here): proof that it ran it.
        if (progress_buf_) {
            sl.marker = ++progress_seq_;
            vkCmdFillBuffer(cmd_, progress_buf_, VkDeviceSize(i) * 4, 4, sl.marker);
        }
        if (sl.ts) vkCmdWriteTimestamp(cmd_, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, sl.ts, 1);
        vkEndCommandBuffer(cmd_);
        VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd_;
        if (wait) {
            si.waitSemaphoreCount = 1;
            si.pWaitSemaphores = &wait;
            si.pWaitDstStageMask = &stage;
        }
        if (signal) {
            si.signalSemaphoreCount = 1;
            si.pSignalSemaphores = &signal;
        }
        const auto ts = std::chrono::steady_clock::now();
        VkResult r = vkQueueSubmit(queue_, 1, &si, sl.fence);
        t_submit_.Add(ts);
        split_submit_ns_.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now() - ts).count()), std::memory_order_relaxed);
        split_submit_calls_.fetch_add(1, std::memory_order_relaxed);
        NoteLost(r, "vkQueueSubmit");
        if (r != VK_SUCCESS) {
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true)) LOGW(kTag, "vkQueueSubmit failed: %d", r);
            vkQueueSubmit(queue_, 0, nullptr, sl.fence);  // the render thread waits on this fence
        }
        sl.submits_done.fetch_add(1, std::memory_order_release);
    }
    // A slot's fence may be waited on once the recorder has submitted it (a fence must not be used by two
    // threads at once).
    void WaitSubmitted(Slot& sl) {
        if (sl.submits_done.load(std::memory_order_acquire) == sl.submits_queued) return;
        Publish();
        MsTimer t(drain_ms_);
        for (int i = 0; sl.submits_done.load(std::memory_order_acquire) != sl.submits_queued; i++) {
            if ((i & 1023) == 1023) std::this_thread::yield();
            else CpuRelax();
        }
    }
    void UseSlot(int i) {
        slot_ = i;
        stream_ = slots_[i].stream;
        stream_memory_ = slots_[i].mem;
        stream_ptr_ = slots_[i].ptr;
    }
    // Writes the finished readbacks of a slot to game memory (its fence has signalled).
    void DeliverReadbacks(Slot& sl) {
        const bool lost = Lost();  // the GPU's data cannot be trusted: only the CPU's values are written
        for (const Readback& rb : sl.readbacks) {
            if (lost && rb.report < 0) continue;
            if (rb.report >= 0) {
                if (!GuestRangeValid(rb.dst, rb.report ? 16 : 4)) continue;
                if (rb.report == 0) {
                    memcpy(reinterpret_cast<void*>(rb.dst), &rb.value, 4);
                } else if (rb.value == 0) {
                    // Timestamp counter. NVNcounterData: the counter, then a timestamp (GPU ticks, 19.2 MHz like
                    // the CPU's). Other counters (samples passed, ...) are left alone, as before.
                    const int64_t ticks = hle::os::NowTicks();
                    const uint64_t data[2] = {uint64_t(ticks), uint64_t(ticks)};
                    memcpy(reinterpret_cast<void*>(rb.dst), data, 16);
                }
                reports_done_++;
                continue;
            }
            if (rb.texture) {
                // Delivered a few lists after the read (when the slot's fence is waited for). If the game has
                // used that memory as another texture since (streaming in a new area), the render target is
                // gone: writing its old pixels there overwrote the new texture's data, which the game never
                // loads again, and the texture showed as garbage or see-through holes until a restart.
                const auto cur = images_.find(rb.dst);
                if (cur == images_.end() || cur->second.uid != rb.image_uid || cur->second.cpu_source) {
                    stale_writebacks_++;
                    continue;
                }
                const TextureLayout layout = ComputeLayout(rb.tex);
                if (layout.levels.empty() || !GuestRangeValid(rb.dst, layout.levels[0].offset + layout.levels[0].size))
                    continue;
                WriteLevelRegion(reinterpret_cast<uint8_t*>(rb.dst) + layout.levels[0].offset, layout.levels[0],
                                 layout.linear, 0, 0, 0, uint32_t(rb.row), uint32_t(rb.rows), 1, sl.ptr + rb.off, rb.row,
                                 rb.row * rb.rows);
                rt_writebacks_++;
                if (rb.tex.format == 10 && rb.row * rb.rows <= 4096) {  // R32F luminance / exposure (diagnostics)
                    static std::chrono::steady_clock::time_point last;
                    static std::set<uint64_t> seen;
                    const auto now = std::chrono::steady_clock::now();
                    if (seen.insert(rb.dst).second || now - last > std::chrono::seconds(10)) {
                        last = now;
                        const float* f = reinterpret_cast<const float*>(sl.ptr + rb.off);
                        LOGI(kTag, "written back %zux%zu R32F @%llx: texel 0 = %.4f, texel 1 = %.4f",
                             rb.row / 4, rb.rows, (unsigned long long)rb.dst, f[0], f[1]);
                    }
                }
                continue;
            }
            const size_t span = rb.dst_image_stride * (rb.depth - 1) + rb.dst_stride * (rb.rows - 1) + rb.row;
            if (!GuestRangeValid(rb.dst, span)) continue;
            uint8_t* dst = reinterpret_cast<uint8_t*>(rb.dst);
            const uint8_t* src = sl.ptr + rb.off;
            for (size_t z = 0; z < rb.depth; z++)
                for (size_t y = 0; y < rb.rows; y++)
                    memcpy(dst + z * rb.dst_image_stride + y * rb.dst_stride, src + (z * rb.rows + y) * rb.row, rb.row);
            readbacks_done_++;
        }
        sl.readbacks.clear();
    }
    // Slots whose work has finished deliver their readbacks without waiting (called once per list).
    void PollReadbacks() {
        for (Slot& sl : slots_)
            if (sl.pending && !sl.readbacks.empty() &&
                sl.submits_done.load(std::memory_order_acquire) == sl.submits_queued &&
                vkGetFenceStatus(device_, sl.fence) == VK_SUCCESS)
                DeliverReadbacks(sl);
    }
    // Waits until the slot's submission has finished on the GPU. The slot's command buffer, stream memory and
    // descriptor sets are reused right after, so going on while the GPU still runs it overwrites what it is reading:
    // garbage for a frame (vertices, constants: stretched triangles, a menu drawn from the wrong part of its texture,
    // a frame without lighting). The wait used to give up after one 5 s timeout and carry on; a Mali-G68 log showed it
    // giving up (VK_TIMEOUT) after much less than 5 s. Now it waits again until the fence signals (a GPU that is
    // really stuck: up to 60 s, then the whole queue), and every early return is logged.
    uint64_t fence_retries_ = 0;
    void WaitSlotFence(Slot& sl) {
        if (Lost()) return;  // nothing finishes any more (a hung GPU would take the full timeout every time)
        const auto start = std::chrono::steady_clock::now();
        for (int attempt = 0;; attempt++) {
            const VkResult r = vkWaitForFences(device_, 1, &sl.fence, VK_TRUE, 1000000000ull);
            if (r == VK_SUCCESS) return;
            fence_retries_++;
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            static int logged = 0;
            if (logged < 20) {
                logged++;
                LOGW(kTag, "GPU fence wait returned %d after %.0f ms (attempt %d): waiting again", int(r), ms, attempt + 1);
            }
            if (r == VK_ERROR_DEVICE_LOST || Lost()) {
                NoteLost(VK_ERROR_DEVICE_LOST, "fence wait");
                return;
            }
            if (r != VK_TIMEOUT) {
                if (vkGetFenceStatus(device_, sl.fence) == VK_SUCCESS) return;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            // No frame takes seconds on the GPU: one that has not finished in 3 s is a hung GPU, handled like a
            // lost one (the renderer restarts) instead of the game waiting on it for good. It was 10 s: a hung GPU
            // also stalls the app's own Android windows (the touch overlay, notices: HWUI waits on GPU fences, the
            // UI thread with it), and Android ends an app whose UI thread leaves touches unanswered for 5 s ("not
            // responding": Infinix X6871 log 12-02 08:32, "Skipped 610 frames", killed 15 s after the hang began).
            if (ms > 3000.0) {
                int expected = 0;
                if (lost_.compare_exchange_strong(expected, kLostHung))
                    LOGW(kTag, "the GPU has not finished a frame in %.1f s: handled as a lost GPU (the renderer restarts)",
                         ms / 1000.0);
                return;
            }
        }
    }
    void NextSlot() {
        const int n = (slot_ + 1) % kSlots;
        Slot& sl = slots_[n];
        if (sl.pending) {
            WaitSubmitted(sl);
            MsTimer wait_timer(wait_ms_);
            WaitSlotFence(sl);
            DeliverReadbacks(sl);
            CollectGpuTime(sl);
            CollectOcclusion(sl);
            vkResetFences(device_, 1, &sl.fence);
            sl.pending = false;
            completed_seq_ = std::max(completed_seq_, sl.seq);  // one queue: earlier submissions are done too
            ReapRetired();
        }
        // `hole_test` 128 (square holes): the CPU waits for the GPU to finish everything before it writes into the
        // next slot, so nothing the GPU may still read can change under it.
        if (dsr::GetRuntime().config.hole_test & 128) WaitGpuIdle();
        UseSlot(n);
        ResetTransient();
    }
    // Waits for all submitted work (CPU readback of GPU results).
    void WaitGpuIdle() {
        Drain();
        MsTimer wait_timer(wait_ms_);
        if (!Lost()) NoteLost(vkQueueWaitIdle(queue_), "vkQueueWaitIdle");
        for (Slot& sl : slots_)
            if (sl.pending) {
                DeliverReadbacks(sl);
                CollectGpuTime(sl);
                CollectOcclusion(sl);
                vkResetFences(device_, 1, &sl.fence);
                sl.pending = false;
            }
        completed_seq_ = submit_seq_;
        ReapRetired();
    }

    // Stages that use an image in `layout` (settings mali_barriers, from PR #13). A layout transition then holds back
    // only these stages of the commands after it, not ALL_COMMANDS: on a tile-based GPU (Mali) a barrier whose
    // destination includes the vertex stage makes the next pass's vertex/tiler work wait for the previous pass's
    // fragment work, which otherwise overlap. The source stays ALL_COMMANDS: every earlier writer is waited for.
    static VkPipelineStageFlags StagesUsing(VkImageLayout layout) {
        switch (layout) {
            case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL: return VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
                return VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
            case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return VK_PIPELINE_STAGE_TRANSFER_BIT;
            case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
                return VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            default: return VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        }
    }
    bool mali_barriers_ = false;  // settings mali_barriers
    uint64_t vertex_read_barriers_ = 0;

    // ---- mali_tile_turbo (experimental, Mali only; from PR #73 by Dann-os3d) --------------------------------------
    // A layout transition normally waits for all earlier work (ALL_COMMANDS, any memory write) and blocks all later
    // work. When both layouts say exactly how the image is used (attachment, copy, sampled), the barrier is scoped to
    // those stages and accesses instead, so a tile-based GPU can keep unrelated work going across it. GENERAL and
    // other layouts keep the full barrier. The pass-to-pass attachment barrier is likewise narrowed to the kinds of
    // attachment (colour, depth) that have an unsynchronised write.
    bool tile_turbo_ = false;
    uint64_t turbo_scoped_ = 0, turbo_full_ = 0;
    static bool LayoutScope(VkImageLayout layout, bool source, VkPipelineStageFlags* stages, VkAccessFlags* access) {
        switch (layout) {
            case VK_IMAGE_LAYOUT_UNDEFINED:  // contents discarded: nothing to wait for (only valid as the source)
                if (!source) return false;
                *stages = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
                *access = 0;
                return true;
            case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
                *stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                *access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                return true;
            case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
                *stages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                *access = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                return true;
            case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
                *stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
                *access = VK_ACCESS_TRANSFER_READ_BIT;
                return true;
            case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
                *stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
                *access = VK_ACCESS_TRANSFER_WRITE_BIT;
                return true;
            case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:  // sampled by vertex / fragment shaders (no compute here)
                *stages = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
                *access = VK_ACCESS_SHADER_READ_BIT;
                return true;
            default:
                return false;
        }
    }

    void RawBarrier(VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to,
                    uint32_t levels = 1, uint32_t layers = 1) {
        barriers_++;
        VkPipelineStageFlags src_stages = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkPipelineStageFlags dst_stages = mali_barriers_ ? StagesUsing(to) : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkAccessFlags src_access = VK_ACCESS_MEMORY_WRITE_BIT;
        VkAccessFlags dst_access = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        if (tile_turbo_) {
            VkPipelineStageFlags ss = 0, ds = 0;
            VkAccessFlags sa = 0, da = 0;
            if (LayoutScope(from, true, &ss, &sa) && LayoutScope(to, false, &ds, &da)) {
                src_stages = ss;
                dst_stages = ds;
                src_access = sa;
                dst_access = da;
                turbo_scoped_++;
            } else {
                dst_stages = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
                turbo_full_++;
            }
        }
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = src_access;
        b.dstAccessMask = dst_access;
        b.oldLayout = from;
        b.newLayout = to;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {aspect, 0, levels, 0, layers};
        Rec([b, src_stages, dst_stages](VkCommandBuffer cb) {
            vkCmdPipelineBarrier(cb, src_stages, dst_stages, 0, 0, nullptr, 0, nullptr, 1, &b);
        });
    }
    void Transition(Image& img, VkImageLayout to) {
        // Sampled, copied, cleared by a command...: anything but a pass on it reads (or may read) the depth left.
        if (img.store_key && to != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL && !img.clear_pending)
            DepthStoreUsed(img, true);
        if (img.clear_pending) FlushClear(img);
        if (img.layout == to) return;
        RawBarrier(img.image, img.aspect, img.layout, to, uint32_t(img.levels), uint32_t(img.layers));
        img.layout = to;
        img.attach_unsynced = false;
        img.frag_only_sync = false;  // the barrier above waited for every earlier write
    }
    // mali_barriers: a colour target the pass wrote becomes readable by fragment shaders as soon as the pass ends (a
    // barrier outside the pass), so a later draw that samples it needs no pass break to make it readable. Only
    // fragment shaders: fragment -> vertex dependencies are what stop a tile-based GPU from running the next pass's
    // vertex work while this pass shades; a vertex shader sampling a render target is rare (VertexReadBarrier).
    void PassEndBarrier(Image& img) {
        barriers_++;
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img.image;
        b.subresourceRange = {img.aspect, 0, uint32_t(img.levels), 0, uint32_t(img.layers)};
        Rec([b](VkCommandBuffer cb) {
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                                 0, nullptr, 0, nullptr, 1, &b);
        });
        img.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        img.attach_unsynced = false;
        img.frag_only_sync = true;
    }
    // Outside a render pass: lets vertex shaders read a render target PassEndBarrier released to fragment shaders only.
    void VertexReadBarrier(Image& img) {
        barriers_++;
        vertex_read_barriers_++;
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img.image;
        b.subresourceRange = {img.aspect, 0, uint32_t(img.levels), 0, uint32_t(img.layers)};
        Rec([b](VkCommandBuffer cb) {
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0, 0,
                                 nullptr, 0, nullptr, 1, &b);
        });
        img.frag_only_sync = false;
    }

    // ======================================================================================================
    // clears / copies
    // ======================================================================================================
    // Performs a deferred clear (outside a render pass).
    void FlushClear(Image& img, int why = 0) {
        // depth_discard: a clear of the whole image (every aspect; one level and layer) overwrites the depth the last
        // pass left without reading it (the game clears its main depth buffer this way about once a frame).
        if (img.store_key)
            DepthStoreUsed(img, !(img.clear_aspect == img.aspect && img.levels == 1 && img.layers == 1));
        img.clear_pending = false;
        // Predicts the next clear of this image: done early (EarlyClear) only if this one cost a pass. A clear done
        // separately with no pass open costs nothing extra, and predicting from it made the prediction stick: the
        // early clear was never a pass load again, even when it could have been.
        if (why == 0) img.clear_early = rendering_;
        if (rendering_) clears_breaking_++;
        {
            char k[48];
            snprintf(k, sizeof(k), "%ux%u fmt %d %s", img.width, img.height, img.nvn_format,
                     why ? "early" : rendering_ ? "ended a pass" : "no pass open");
            separate_clears_[k]++;
        }
        EndRendering();
        const VkImageLayout dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        if (img.layout != dst) {
            RawBarrier(img.image, img.aspect, img.layout, dst, uint32_t(img.levels), uint32_t(img.layers));
            img.layout = dst;
            img.attach_unsynced = false;
        }
        VkImageSubresourceRange range{img.clear_aspect, SubLevel(img, img.clear_level), 1,
                                      img.type == VK_IMAGE_TYPE_3D ? 0 : SubLayer(img, img.clear_layer), 1};
        Rec([range, image = img.image, v = img.clear_value,
             color = (img.clear_aspect & VK_IMAGE_ASPECT_COLOR_BIT) != 0](VkCommandBuffer cb) {
            if (color)
                vkCmdClearColorImage(cb, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v.color, 1, &range);
            else
                vkCmdClearDepthStencilImage(cb, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v.depthStencil, 1, &range);
        });
        clears_flushed_++;
    }
    // Clears that will not become a pass load (clear_early): done now if no pass is open, else at the next pass
    // boundary (FlushEarlyClears), so they do not end a pass later. Clearing earlier is the same: the game's clear
    // command was already issued, and nothing used the image since.
    std::vector<std::pair<uint64_t, uint64_t>> early_clears_;  // image address, serial
    uint64_t clears_early_ = 0, clears_breaking_ = 0;
    // Queued, not done now: at the next pass boundary it is skipped if that pass draws into the image (its clear
    // becomes the load, and the prediction ends).
    void EarlyClear(Image* img) {
        if (!img->clear_early || capture_active_) return;
        if (early_clears_.size() < 64) early_clears_.push_back({img->addr, img->serial});
    }
    // At a pass boundary (no pass open): the clears EarlyClear queued, except for the images the next pass draws
    // into (`skip`: their clear becomes its load).
    void FlushEarlyClears(const std::vector<Image*>* colors = nullptr, Image* depth = nullptr) {
        if (early_clears_.empty() || rendering_) return;
        for (auto [addr, serial] : early_clears_) {
            auto it = images_.find(addr);
            if (it == images_.end() || it->second.serial != serial || !it->second.clear_pending) continue;
            Image& img = it->second;
            if (&img == depth || (colors && std::find(colors->begin(), colors->end(), &img) != colors->end())) continue;
            FlushClear(img, 1);
            clears_early_++;
        }
        early_clears_.clear();
    }
    std::map<std::string, uint64_t> separate_clears_;  // clears not done as a pass load, by image and why (log)
    uint64_t clears_deferred_ = 0, clears_flushed_ = 0, clears_in_pass_ = 0, pass_barriers_ = 0, lrz_touches_ = 0,
             shader_depth_draws_ = 0;
    // The render pass currently open: its colour images (and subresources) and depth image.
    Image* pass_colors_[8] = {};
    std::pair<int, int> pass_color_sub_[8] = {};
    size_t pass_color_count_ = 0;
    Image* pass_depth_ = nullptr;
    VkExtent2D pass_extent_{};
    bool InOpenPass(const Image* img) const {
        if (!rendering_) return false;
        if (pass_depth_ == img) return true;
        for (size_t i = 0; i < pass_color_count_; i++)
            if (pass_colors_[i] == img) return true;
        return false;
    }
    void ClearColorImage(Image& img, const uint32_t color[4], uint8_t kind, int layer = 0, int level = 0) {
        if (IsDepthFormat(img.nvn_format)) return;
        SharpWritten(&img);
        Transition(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearColorValue v;
        memcpy(v.uint32, color, sizeof(v.uint32));  // float/int/uint share the bits
        VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, SubLevel(img, level), 1,
                                      img.type == VK_IMAGE_TYPE_3D ? 0 : SubLayer(img, layer), 1};
        Rec([v, range, image = img.image](VkCommandBuffer cb) {
            vkCmdClearColorImage(cb, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &range);
        });
        img.written = true;
        img.cpu_source = false;
        if (kind == kClearFloat && clear_colors_logged_ < 16) {
            float f[4];
            memcpy(f, color, sizeof(f));
            uint64_t key = (uint64_t(img.nvn_format) << 48) ^ ((uint64_t(color[0]) * 31 + color[1]) * 31 + color[2]);
            if (logged_clears_.insert(key).second) {
                clear_colors_logged_++;
                LOGI(kTag, "clear %dx%d (format %d) to (%.3f, %.3f, %.3f, %.3f)", img.width, img.height,
                     img.nvn_format, f[0], f[1], f[2], f[3]);
            }
        }
    }

    void ClearDepth(const Cmd& c) {
        if (st_.rts.size() <= size_t(st_.num_rt)) return;
        Image* img = GetImage(st_.rts[size_t(st_.num_rt)], false);
        if (!img) return;
        // shadow_quality 0: nothing is drawn into the shadow map and its lookups answer "lit", so its clear is pointless
        // (left pending it ended the open world pass at the next draw sampling the map). From PR #47.
        if (dsr::GetRuntime().config.shadow_quality == 0 && shadow_maps_.count(ShadowMapKey(*img))) return;
        depth_gen_++;
        VkImageAspectFlags a = 0;
        if (c.depth_mask && HasDepth(img->nvn_format)) a |= VK_IMAGE_ASPECT_DEPTH_BIT;
        if (c.stencil_mask && HasStencil(img->nvn_format)) a |= VK_IMAGE_ASPECT_STENCIL_BIT;
        a &= img->aspect;
        if (!a) return;
        Begin();
        const TexRef& rr = st_.rts[size_t(st_.num_rt)];
        if (a == img->aspect && !capture_active_) {  // every aspect cleared: deferred, or inside the open pass
            VkClearValue v{};
            v.depthStencil = {std::clamp(c.depth, 0.0f, 1.0f), uint32_t(c.stencil)};
            if (rendering_ && pass_depth_ == img) {
                VkClearAttachment ca{a, 0, v};
                const VkClearRect rect{{{0, 0}, pass_extent_}, 0, 1};
                Rec([ca, rect](VkCommandBuffer cb) { vkCmdClearAttachments(cb, 1, &ca, 1, &rect); });
                clears_in_pass_++;
            } else {
                if (InOpenPass(img)) EndRendering();
                if (img->clear_pending) FlushClear(*img);
                img->clear_pending = true;
                img->clear_value = v;
                img->clear_aspect = a;
                img->clear_layer = rr.layer;
                img->clear_level = rr.level;
                clears_deferred_++;
                EarlyClear(img);
            }
            img->written = true;
            img->cpu_source = false;
            return;
        }
        EndRendering();
        Transition(*img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearDepthStencilValue v{std::clamp(c.depth, 0.0f, 1.0f), uint32_t(c.stencil)};
        const TexRef& ref = st_.rts[size_t(st_.num_rt)];
        VkImageSubresourceRange range{a, SubLevel(*img, ref.level), 1, SubLayer(*img, ref.layer), 1};
        Rec([v, range, image = img->image](VkCommandBuffer cb) {
            vkCmdClearDepthStencilImage(cb, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &range);
        });
        img->written = true;
        img->cpu_source = false;
    }

    void CopyImage(Image& src, const CopyRegion& sr, Image& dst, const CopyRegion& dr, int flags) {
        if (IsDepthFormat(src.nvn_format) != IsDepthFormat(dst.nvn_format)) return;
        SharpWritten(&dst);
        auto clampw = [](int v, int def) { return v > 0 ? v : def; };
        int sw = clampw(sr.width, src.width), sh = clampw(sr.height, src.height);
        int dw = clampw(dr.width, dst.width), dh = clampw(dr.height, dst.height);
        Transition(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        Transition(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const bool can_blit = (src.features & VK_FORMAT_FEATURE_BLIT_SRC_BIT) &&
                              (dst.features & VK_FORMAT_FEATURE_BLIT_DST_BIT) &&
                              (!IsDepthFormat(src.nvn_format) || src.vk_format == dst.vk_format);
        if (can_blit) {
            VkImageBlit b{};
            b.srcSubresource = {src.aspect, 0, 0, 1};
            b.srcOffsets[0] = {sr.x, sr.y, 0};
            b.srcOffsets[1] = {sr.x + sw, sr.y + sh, 1};
            b.dstSubresource = {dst.aspect, 0, 0, 1};
            b.dstOffsets[0] = {dr.x, dr.y, 0};
            b.dstOffsets[1] = {dr.x + dw, dr.y + dh, 1};
            if (flags & 0x8) std::swap(b.dstOffsets[0].y, b.dstOffsets[1].y);  // MIRROR_Y
            if (flags & 0x4) std::swap(b.dstOffsets[0].x, b.dstOffsets[1].x);  // MIRROR_X
            VkFilter filter = ((flags & 0x1) && !IsDepthFormat(src.nvn_format) &&
                               (src.features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))
                                  ? VK_FILTER_LINEAR
                                  : VK_FILTER_NEAREST;
            Rec([b, filter, si = src.image, di = dst.image](VkCommandBuffer cb) {
                vkCmdBlitImage(cb, si, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, di, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b,
                               filter);
            });
        } else if (src.vk_format == dst.vk_format && sw == dw && sh == dh) {
            VkImageCopy c{};
            c.srcSubresource = {src.aspect, 0, 0, 1};
            c.srcOffset = {sr.x, sr.y, 0};
            c.dstSubresource = {dst.aspect, 0, 0, 1};
            c.dstOffset = {dr.x, dr.y, 0};
            c.extent = {uint32_t(sw), uint32_t(sh), 1};
            Rec([c, si = src.image, di = dst.image](VkCommandBuffer cb) {
                vkCmdCopyImage(cb, si, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, di, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
            });
        } else {
            LogOnce("copy", "cannot copy format %d -> %d yet", src.nvn_format, dst.nvn_format);
            return;
        }
        dst.written = dst.written || src.written;
        dst.cpu_source = false;
        // Each kind of copy once (sizes and formats), up to 64 kinds (only the first 16 copies were logged: all
        // start-up screen copies, never the per-frame ones).
        const uint64_t kind = uint64_t(sw) << 48 ^ uint64_t(sh) << 32 ^ uint64_t(dw) << 16 ^ uint64_t(dh) ^
                              uint64_t(src.nvn_format) << 24 ^ uint64_t(dst.nvn_format) << 40;
        if (copy_kinds_.size() < 64 && copy_kinds_.insert(kind).second)
            LOGI(kTag, "copy %dx%d (format %d) -> %dx%d (format %d) @%llx -> @%llx, flags 0x%x", sw, sh, src.nvn_format,
                 dw, dh, dst.nvn_format, (unsigned long long)src.addr, (unsigned long long)dst.addr, flags);
    }

    // Linear buffer data (row stride from SetCopyRowStride, 0 = tight) into a texture region.
    // Small tables filled by buffer->texture copies (the gamma ramp: 256x1, filled twice at start-up and never
    // copied again): the copy source is watched, and when the game rewrites it the copy is repeated.
    struct WatchedCopy {
        Cmd cmd;
        uint64_t hash;
        size_t size;
    };
    std::vector<WatchedCopy> watched_copies_;
    void CheckWatchedCopies() {
        for (WatchedCopy& w : watched_copies_) {
            if (!w.cmd.copy || !GuestRangeValid(w.cmd.src_addr, w.size)) continue;
            const uint8_t* p = reinterpret_cast<const uint8_t*>(w.cmd.src_addr);
            const uint64_t h = Fnv(p, w.size);
            if (h == w.hash) continue;
            w.hash = h;
            // Only something that still looks like a ramp is copied (the memory may be a reused upload buffer):
            // one entry per texel (8-bit or 32-bit float channels), each colour channel non-decreasing.
            const int width = w.cmd.copy->dst.tex.width;
            const size_t bpp = width > 0 ? w.size / size_t(width) : 0;
            auto channel = [&](int i, int ch) -> float {
                if (bpp == 4) return p[size_t(i) * 4 + size_t(ch)] / 255.f;
                if (bpp == 16) return reinterpret_cast<const float*>(p)[size_t(i) * 4 + size_t(ch)];
                return -1.f;
            };
            bool ramp = (bpp == 4 || bpp == 16) && width >= 16;
            for (int i = 0; ramp && i < width; i++)
                for (int ch = 0; ch < 3 && ramp; ch++) {
                    const float v = channel(i, ch);
                    ramp = v == v && v >= 0.f && v <= 4.f && (i == 0 || v + 1e-6f >= channel(i - 1, ch));
                }
            static int logged = 0;
            if (logged++ < 30)
                LOGI(kTag, "copy source @%llx of a %dx%d table changed (%zu B/texel): [0] %.3f %.3f %.3f | [%d] %.3f | [%d] %.3f: %s",
                     (unsigned long long)w.cmd.src_addr, width, w.cmd.copy->dst.tex.height, bpp, channel(0, 0),
                     channel(0, 1), channel(0, 2), width / 2, channel(width / 2, 0), width - 1, channel(width - 1, 0),
                     ramp ? "copied again" : "not a ramp, ignored");
            if (!ramp) continue;
            const Cmd c = w.cmd;
            CopyBufferToTexture(c, true);
        }
    }
    // The game's tone-mapping pixel shader (its code hash): its exposure constant is scaled by the `exposure`
    // setting.
    static constexpr uint64_t kToneMapShaderHash = 0x9ea3c1ced6b87f4cull;
    uint64_t readbacks_done_ = 0, readbacks_recorded_ = 0, rt_writebacks_ = 0, reports_done_ = 0;
    // Small render targets (luminance / exposure textures) are copied back to game memory after each list, in
    // the texture's own layout: on Switch the CPU can read what the GPU rendered straight from memory, and the
    // game computes its auto exposure that way (it stayed at its default without it: too dark).
    static constexpr size_t kWritebackTexels = 64 * 64;
    std::unordered_set<Image*> small_rts_;
    std::unordered_set<uint64_t> copy_kinds_;  // copies logged (CopyImage)
    uint64_t image_uids_ = 0, stale_writebacks_ = 0;
    void WriteBackSmallTargets() {
        if (small_rts_.empty()) return;
        for (Image* img : small_rts_) {
            const FormatInfo fi = GetFormatInfo(img->nvn_format);
            if (IsDepthFormat(img->nvn_format) || fi.block_w != 1 || fi.block_h != 1 ||
                VkTexelBytes(img->vk_format) != uint32_t(fi.bytes_per_block) || !img->addr)
                continue;
            const size_t row = size_t(img->width) * size_t(fi.bytes_per_block), rows = size_t(img->height);
            Begin();
            EndRendering();
            if (StreamRemaining() < row * rows + 1024) Flush();
            const VkDeviceSize off = StreamAlloc(row * rows, 16);
            if (off == VK_WHOLE_SIZE) continue;
            VkBufferImageCopy region{};
            region.bufferOffset = off;
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {uint32_t(img->width), uint32_t(img->height), 1};
            Transition(*img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            Rec([region, buf = stream_, image = img->image](VkCommandBuffer cb) {
                vkCmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &region);
            });
            Readback rb{off, img->addr, row, rows, 1, row, row * rows};
            rb.texture = true;
            rb.tex = img->tex;
            rb.image_uid = img->uid;
            slots_[slot_].readbacks.push_back(rb);
        }
        small_rts_.clear();
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        Rec([mb](VkCommandBuffer cb) {
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0,
                                 nullptr);
        });
    }
    static uint32_t VkTexelBytes(VkFormat f) {
        switch (f) {
            case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_UINT: return 1;
            case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R16_UNORM: case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R16_UINT: return 2;
            case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB:
            case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_R16G16_UNORM:
            case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_R8G8B8A8_UINT:
                return 4;
            case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_SFLOAT: case VK_FORMAT_R16G16B16A16_UNORM: return 8;
            case VK_FORMAT_R32G32B32A32_SFLOAT: case VK_FORMAT_R32G32B32A32_UINT: return 16;
            default: return 0;
        }
    }
    void CopyTextureToBuffer(const Cmd& c) {
        if (!c.copy) return;
        const CopyInfo& ci = *c.copy;
        Image* img = GetImage(ci.src, false);
        if (!img) {
            LogOnce("t2b-noimg", "texture-to-buffer copy from a texture never rendered or uploaded: skipped");
            return;
        }
        const FormatInfo fi = GetFormatInfo(img->nvn_format);
        if (IsDepthFormat(img->nvn_format) || fi.block_w != 1 || fi.block_h != 1 ||
            VkTexelBytes(img->vk_format) != uint32_t(fi.bytes_per_block)) {
            LogOnce("t2b-format", "texture-to-buffer copy of NVN format %d (Vulkan %d): layouts differ, skipped",
                    img->nvn_format, int(img->vk_format));
            return;
        }
        const CopyRegion& r = ci.src_region;
        const int w = r.width > 0 ? r.width : img->width, h = r.height > 0 ? r.height : img->height;
        const int d = std::max(1, r.depth);
        const size_t row = size_t(w) * size_t(fi.bytes_per_block), rows = size_t(h);
        const size_t stride = c.f[0] > 0 ? size_t(c.f[0]) : row;
        const size_t image_stride = c.f[1] > 0 ? size_t(c.f[1]) : stride * rows;
        const size_t bytes = row * rows * size_t(d);
        Begin();
        EndRendering();
        if (StreamRemaining() < bytes + 1024) Flush();
        const VkDeviceSize off = StreamAlloc(bytes, 16);
        if (off == VK_WHOLE_SIZE) return;
        VkBufferImageCopy region{};
        region.bufferOffset = off;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, uint32_t(std::max(0, ci.src.level)), 0, 1};
        region.imageOffset = {r.x, r.y, img->type == VK_IMAGE_TYPE_3D ? r.z : 0};
        region.imageExtent = {uint32_t(w), uint32_t(h), uint32_t(img->type == VK_IMAGE_TYPE_3D ? d : 1)};
        if (img->type != VK_IMAGE_TYPE_3D) {
            region.imageSubresource.baseArrayLayer = uint32_t(std::max(0, r.z) + std::max(0, ci.src.layer));
            region.imageSubresource.layerCount = uint32_t(d);
        }
        Transition(*img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        Rec([region, buf = stream_, image = img->image](VkCommandBuffer cb) {
            vkCmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &region);
        });
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        Rec([mb](VkCommandBuffer cb) {
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0,
                                 nullptr);
        });
        slots_[slot_].readbacks.push_back({off, c.dst_addr, row, rows, size_t(d), stride, image_stride});
        readbacks_recorded_++;
        static int logged = 0;
        if (logged++ < 6)
            LOGI(kTag, "texture -> buffer %dx%d at %d,%d (NVN format %d) -> @%llx (row stride %zu)", w, h, r.x, r.y,
                 img->nvn_format, (unsigned long long)c.dst_addr, stride);
    }

    void CopyBufferToTexture(const Cmd& c, bool rerun = false) {
        if (!c.copy) return;
        const CopyInfo& ci = *c.copy;
        Image* img = GetImage(ci.dst, false);
        if (IsWatchedTexture(ci.dst.addr) && watch_logs_++ < 40)
            LOGI(kTag, "face texture diagnostics: buffer @%llx -> texture @%llx (list %llu)", (unsigned long long)c.src_addr,
                 (unsigned long long)ci.dst.addr, (unsigned long long)list_counter_);
        if (!img || IsDepthFormat(img->nvn_format)) return;
        const FormatInfo fi = GetFormatInfo(img->nvn_format);
        const CopyRegion& r = ci.dst_region;
        const int w = r.width > 0 ? r.width : img->width, h = r.height > 0 ? r.height : img->height;
        const int d = std::max(1, r.depth);
        const size_t row = size_t((w + fi.block_w - 1) / fi.block_w) * size_t(fi.bytes_per_block);
        const size_t rows = size_t((h + fi.block_h - 1) / fi.block_h);
        const size_t stride = c.f[0] > 0 ? size_t(c.f[0]) : row;
        const size_t image_stride = c.f[1] > 0 ? size_t(c.f[1]) : stride * rows;
        const size_t src_size = image_stride * size_t(d - 1) + stride * (rows - 1) + row;
        if (!GuestRangeValid(c.src_addr, src_size)) {
            LogOnce("b2t-range", "buffer-to-texture copy source outside known memory");
            return;
        }
        if (!rerun && h == 1 && w <= 1024 && src_size <= 65536) {
            bool known = false;
            for (WatchedCopy& wc : watched_copies_)
                if (wc.cmd.copy && wc.cmd.copy->dst.addr == ci.dst.addr) {
                    wc = {c, Fnv(reinterpret_cast<const uint8_t*>(c.src_addr), src_size), src_size};
                    known = true;
                }
            if (!known && watched_copies_.size() < 16)
                watched_copies_.push_back({c, Fnv(reinterpret_cast<const uint8_t*>(c.src_addr), src_size), src_size});
            LOGI(kTag, "watching the source @%llx (%zu bytes) of a %dx%d table copy", (unsigned long long)c.src_addr,
                 src_size, w, h);
        }
        if (img->bc != BcKind::None) {
            LogOnce("b2t-bc", "buffer-to-texture copy into a block-compressed texture on a GPU without BC support: skipped");
            return;
        }
        Begin();
        EndRendering();
        if (StreamRemaining() < row * rows * size_t(d) + 1024) Flush();
        VkDeviceSize off = StreamAlloc(row * rows * size_t(d), 16);
        const uint8_t* src = reinterpret_cast<const uint8_t*>(c.src_addr);
        for (int z = 0; z < d; z++)
            for (size_t y = 0; y < rows; y++)
                memcpy(stream_ptr_ + off + (size_t(z) * rows + y) * row, src + size_t(z) * image_stride + y * stride, row);
        // The brightness ramp (256x1, 8-bit RGBA) the final pass reads: the `gamma` setting is applied on top.
        const float gamma = dsr::GetRuntime().config.gamma;
        if (gamma != 1.0f && w == 256 && h == 1 && d == 1 && row == 1024) {
            uint8_t* p = stream_ptr_ + off;
            for (int i = 0; i < 256; i++)
                for (int ch = 0; ch < 3; ch++) {
                    const float v = p[i * 4 + ch] / 255.0f;
                    p[i * 4 + ch] = uint8_t(std::lround(255.0f * std::pow(v, 1.0f / gamma)));
                }
        }
        VkBufferImageCopy region{};
        region.bufferOffset = off;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageOffset = {r.x, r.y, img->type == VK_IMAGE_TYPE_3D ? r.z : 0};
        region.imageExtent = {uint32_t(w), uint32_t(h), uint32_t(img->type == VK_IMAGE_TYPE_3D ? d : 1)};
        if (img->type != VK_IMAGE_TYPE_3D) region.imageSubresource.baseArrayLayer = uint32_t(std::max(0, r.z));
        Transition(*img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        Rec([region, buf = stream_, image = img->image](VkCommandBuffer cb) {
            vkCmdCopyBufferToImage(cb, buf, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        });
        img->written = true;
        img->uploaded = true;
        // The game may later rewrite this texture's memory with the CPU (the brightness lookup table is filled
        // by a copy at start-up, then rewritten in place): watch that memory from here on, like an upload.
        img->cpu_source = true;
        img->sample_hash = SampleHash(ci.dst);
        img->checked_in_list = list_counter_;
        img->check_interval = 1;
        img->next_check_list = list_counter_ + 1;
        if (b2t_logged_++ < 8)
            LOGI(kTag, "buffer -> texture %dx%d at %d,%d (format %d)", w, h, r.x, r.y, img->nvn_format);
    }

    // ======================================================================================================
    // rendering
    // ======================================================================================================
    // `line`: the caller (diagnostics: which code path breaks render passes, counted per 10 s).
    void EndRendering(int line = __builtin_LINE()) {
        if (rendering_) {
            Rec([this](VkCommandBuffer cb) {
                if (rp_fallback_)
                    vkCmdEndRenderPass(cb);
                else
                    end_rendering_(cb);
            });
            rendering_ = false;
            pass_breaks_[line]++;
            ended_key_ = rendering_key_;
            ended_line_ = line;
            if (mali_barriers_)
                for (size_t i = 0; i < pass_color_count_; i++) {
                    Image* c = pass_colors_[i];
                    if (c && !c->clear_pending && c->layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) PassEndBarrier(*c);
                }
        }
    }

    // Starts rendering into the current render targets (or keeps the current pass if they match).
    // Layer and level of render target i of the current set (8: depth).
    std::pair<int, int> RtSub(size_t i) const {
        const size_t idx = i == 8 ? size_t(st_.num_rt) : i;
        if (idx >= st_.rts.size() || (i != 8 && int(i) >= st_.num_rt)) return {0, 0};
        return {st_.rts[idx].layer, st_.rts[idx].level};
    }
    struct BeginPass {  // a vkCmdBeginRendering, as queued for the recorder
        VkRenderingAttachmentInfo colors[8];
        VkRenderingAttachmentInfo depth;
        VkFormat color_formats[8] = {};  // for render pass objects (GPUs without dynamic rendering)
        VkFormat depth_format = VK_FORMAT_UNDEFINED;
        uint32_t count = 0;
        bool has_depth = false, has_stencil = false;
        VkRect2D area;
    };
    // ---- Skipping loads of render targets a pass overwrites --------------------------------------------------
    // Most of the game's post-processing passes (bloom, depth of field, tone mapping, downscales: about 40 of the
    // ~60 passes of a frame) draw one full-screen quad without blending into a target that holds an older result,
    // which the pass started by loading: on a tiled GPU (Mali, Adreno) a read of the whole image from memory into
    // the tiles, for nothing. A pass starts with a draw (Draw -> EnsureRendering), so its first draw is known when it
    // begins: a target that draw writes everywhere starts with "don't care" instead of a load (only the pass's render
    // area: the rest of a bigger image is untouched). Settings pass_load_skip 0 turns it off.
    struct FirstDraw {
        const DrawParams* p = nullptr;
        const Shader* fs = nullptr;
        DeviceModes modes{};
        bool has_depth = false, shader_depth_test = false;
    };
    FirstDraw first_draw_;
    // Which of `colors` the first draw covers: a full-screen triangle or quad (3 to 6 vertices, one instance, no
    // index buffer) over the whole target and scissor, every channel, no blending, no fragment dropped by a depth /
    // stencil / alpha test or discard, and the fragment shader writes that target.
    void PassCoverage(const std::vector<Image*>& colors, VkExtent2D extent, bool covered[8]) {
        for (size_t i = 0; i < 8; i++) covered[i] = false;
        const FirstDraw& f = first_draw_;
        if (!load_skip_ || !f.p || !f.fs) return;
        const DrawParams& p = *f.p;
        if (p.index_type >= 0 || p.count < 3 || p.count > 6 || p.instances != 1) return;
        if (f.fs->info.uses_discard || f.fs->info.writes_depth || f.shader_depth_test || st_.color.alpha_func != 8) return;
        if (f.has_depth && (st_.depth.depth_test || st_.depth.stencil_test)) return;
        DynState dyn;
        DynamicState(extent, f.modes, &dyn);
        const float vx0 = std::min(dyn.vp.x, dyn.vp.x + dyn.vp.width), vx1 = std::max(dyn.vp.x, dyn.vp.x + dyn.vp.width);
        const float vy0 = std::min(dyn.vp.y, dyn.vp.y + dyn.vp.height), vy1 = std::max(dyn.vp.y, dyn.vp.y + dyn.vp.height);
        if (vx0 > 0.5f || vy0 > 0.5f || vx1 < float(extent.width) - 0.5f || vy1 < float(extent.height) - 0.5f) return;
        if (dyn.sc.offset.x > 0 || dyn.sc.offset.y > 0 ||
            int64_t(dyn.sc.offset.x) + int64_t(dyn.sc.extent.width) < int64_t(extent.width) ||
            int64_t(dyn.sc.offset.y) + int64_t(dyn.sc.extent.height) < int64_t(extent.height))
            return;
        for (size_t i = 0; i < colors.size() && i < 8; i++)
            covered[i] = colors[i] && !(st_.color.blend_enable >> i & 1) && ((st_.channel.mask >> (4 * i)) & 0xF) == 0xF &&
                         (f.fs->info.output_mask >> i & 1);
    }
    bool load_skip_ = true;
    uint64_t loads_skipped_ = 0;
    // ---- depth_discard: depth not stored when nothing reads it --------------------------------------------------
    // A pass stores its depth when it ends (on a tile-based GPU: every tile written out, 3.7 MB at 1280x720 D24S8).
    // Often nothing reads it: the next pass on the image clears it. Whether one does is only known at that next use,
    // long after the pass's store op was recorded, so it is learned: each pass on a depth image is a slot (the image,
    // and which of its passes this frame); a slot whose depth went unread 30 frames in a row is not stored. A slot
    // whose dropped depth turns out to be read (a sample, a copy, a pass that loads it) is stored from then on
    // (that frame's depth there was lost: at most one wrong frame per slot).
    struct DepthSlot {
        uint32_t unneeded_run = 0;
        uint32_t misses = 0;  // dropped, then read after all: each one doubles the run needed (30, 60, ...)
        bool never = false;   // after 4 of them
    };
    std::unordered_map<uint64_t, DepthSlot> depth_slots_;
    std::unordered_map<uint64_t, uint32_t> depth_pass_ord_;  // image serial -> its passes this frame (not resumed ones)
    std::unordered_map<uint64_t, uint32_t> depth_pass_seg_;  // image serial -> part of its current pass (splits)
    bool begin_resumed_ = false;  // the pass being started continues the one just split
    uint64_t depth_stores_ = 0, depth_unneeded_ = 0, depth_dropped_ = 0, depth_mispredicted_ = 0;
    double depth_dropped_mb_ = 0, depth_unneeded_mb_ = 0;
    static double DepthMb(const Image& img) { return double(img.width) * img.height * 4.0 / (1024.0 * 1024.0); }
    void DepthStoreUsed(Image& img, bool needed) {
        DepthSlot& sl = depth_slots_[img.store_key];
        if (needed) {
            if (img.store_dropped) {
                depth_mispredicted_++;
                // Often a one-off (the frame's passes change at a load or a menu): stored again for a while, for
                // good after the 4th time (Thor log: the main depth's drop stopped for the whole run by one at the
                // first load).
                sl.never = ++sl.misses >= 4;
                LOGW(kTag, "depth_discard: the depth of a %dx%d pass was not stored but then read: that pass stores it "
                           "%s", img.width, img.height, sl.never ? "from now on" : "again for a while");
            }
            sl.unneeded_run = 0;
        } else {
            if (sl.unneeded_run < 1000000) sl.unneeded_run++;
            depth_unneeded_++;
            depth_unneeded_mb_ += DepthMb(img);
        }
        img.store_key = 0;
        img.store_dropped = false;
    }
    VkAttachmentStoreOp DepthStoreOp(Image& depth) {
        // The pass's identity: which of this image's passes this frame (passes resumed after a split not counted,
        // so a split elsewhere does not renumber the rest), and which part of it (0, or the part after the n-th
        // split: only the last part's depth can go unread).
        uint32_t& n = depth_pass_ord_[depth.serial];
        uint32_t& seg = depth_pass_seg_[depth.serial];
        if (begin_resumed_ && n) {
            seg = std::min<uint32_t>(seg + 1, 255);
        } else {
            n++;
            seg = 0;
        }
        const uint32_t ord = std::min<uint32_t>(n - 1, 255);
        const uint64_t key = ((depth.serial << 16) | (uint64_t(ord) << 8) | seg) + 1;
        depth.store_key = key;
        depth.store_dropped = false;
        depth_stores_++;
        if (!dsr::GetRuntime().config.depth_discard || capture_active_ || depth.depth_exported)
            return VK_ATTACHMENT_STORE_OP_STORE;
        auto it = depth_slots_.find(key);
        if (it == depth_slots_.end() || it->second.never || it->second.unneeded_run < (30u << (2 * it->second.misses)))
            return VK_ATTACHMENT_STORE_OP_STORE;
        depth.store_dropped = true;
        depth_dropped_++;
        depth_dropped_mb_ += DepthMb(depth);
        return VK_ATTACHMENT_STORE_OP_DONT_CARE;
    }

    bool EnsureRendering(const std::vector<Image*>& colors, Image* depth, VkExtent2D* extent) {
        std::vector<uint64_t>& key = scratch_rendering_key_;
        key.clear();
        for (size_t i = 0; i < colors.size(); i++) {
            key.push_back(reinterpret_cast<uint64_t>(colors[i] ? colors[i]->image : VK_NULL_HANDLE));
            key.push_back(uint64_t(RtSub(i).first) << 32 | uint32_t(RtSub(i).second));
            key.push_back(i < st_.rts.size() ? uint64_t(uint32_t(st_.rts[i].view_format)) : 0);
        }
        key.push_back(reinterpret_cast<uint64_t>(depth ? depth->image : VK_NULL_HANDLE));
        key.push_back(uint64_t(RtSub(8).first) << 32 | uint32_t(RtSub(8).second));
        uint32_t w = UINT32_MAX, h = UINT32_MAX;
        for (size_t i = 0; i < colors.size(); i++)
            if (Image* c = colors[i]) {
                const uint32_t lv = SubLevel(*c, RtSub(i).second);
                w = std::min(w, std::max(1u, uint32_t(c->width) >> lv));
                h = std::min(h, std::max(1u, uint32_t(c->height) >> lv));
            }
        if (depth) {
            const uint32_t lv = SubLevel(*depth, RtSub(8).second);
            w = std::min(w, std::max(1u, uint32_t(depth->width) >> lv));
            h = std::min(h, std::max(1u, uint32_t(depth->height) >> lv));
        }
        if (w == UINT32_MAX) {
            if (!no_attachment_extent_.width) return false;
            w = no_attachment_extent_.width;
            h = no_attachment_extent_.height;
            key.push_back(uint64_t(w) << 32 | h);
        }
        *extent = {w, h};
        if (rendering_ && key == rendering_key_) return true;
        // A pass that starts again on the targets of the pass ended last, by something other than a change of
        // targets: split (its tiles stored, then loaded again). Counted by what ended it.
        begin_resumed_ = !rendering_ && key == ended_key_ && ended_line_;
        if (begin_resumed_) resumed_passes_[ended_line_]++;
        EndRendering();
        ended_line_ = 0;
        // Work done between passes (and the copies / clears recorded since the last pass started) is its own
        // interval when there is any, not part of the previous pass's time.
        if (!late_depth_q_.empty() || !early_clears_.empty()) ProfStamp("between passes");
        FlushLateDepth();
        EarlyDepthCopy(depth);
        FlushEarlyClears(&colors, depth);
        ProfMark(colors, depth, w, h);
        if (depth && depth->depth_exported && dsr::GetRuntime().config.lrz_workaround) LrzTouch(*depth);
        // An image the previous pass rendered to, used again here in the same layout, gets no layout transition
        // and so had no barrier: without one the GPU may run the passes overlapped. On tiled GPUs (Adreno) a
        // bin of this pass then loads the image before the earlier pass stored that bin, and whatever it drew
        // there is lost: rectangular, bin-sized holes (and LRZ-block squares) in smoke, dust and glow that
        // flicker with timing. One memory barrier covers every attachment of the pass.
        {
            bool color_hazard = false, depth_hazard = false;
            for (Image* c : colors)
                if (c && c->attach_unsynced && c->layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) color_hazard = true;
            if (depth && depth->attach_unsynced && depth->layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL)
                depth_hazard = true;
            if (color_hazard || depth_hazard) {
                pass_barriers_++;
                VkAccessFlags src = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                VkAccessFlags dst = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                VkPipelineStageFlags st = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                          VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                          VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                if (tile_turbo_) {  // only the attachment kinds with a pending write
                    src = dst = 0;
                    st = 0;
                    if (color_hazard) {
                        src |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                        dst |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                        st |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                    }
                    if (depth_hazard) {
                        src |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                        dst |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                        st |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                    }
                }
                Rec([src, dst, st](VkCommandBuffer cb) {
                    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                    mb.srcAccessMask = src;
                    mb.dstAccessMask = dst;
                    vkCmdPipelineBarrier(cb, st, st, 0, 1, &mb, 0, nullptr, 0, nullptr);
                });
            }
        }
        bool covered[8];
        PassCoverage(colors, {w, h}, covered);
        BeginPass bp;
        bp.area = {{0, 0}, {w, h}};
        for (size_t ci = 0; ci < colors.size() && ci < 8; ci++) {
            Image* c = colors[ci];
            VkRenderingAttachmentInfo a{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            if (c) {
                // A pending clear of exactly this subresource, covering the whole render area: the load clears.
                const uint32_t lv = SubLevel(*c, RtSub(ci).second);
                const bool clear_on_load = c->clear_pending && c->clear_layer == RtSub(ci).first &&
                                           c->clear_level == RtSub(ci).second && w == std::max(1u, uint32_t(c->width) >> lv) &&
                                           h == std::max(1u, uint32_t(c->height) >> lv);
                if (clear_on_load) c->clear_pending = c->clear_early = false;
                Transition(*c, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                a.imageView = AttachmentView(*c, RtSub(ci).first, RtSub(ci).second,
                                             ci < st_.rts.size() ? st_.rts[ci].view_format : 0);
                const VkFormat vf = ci < st_.rts.size() && st_.rts[ci].view_format ? ViewFormat(*c, st_.rts[ci].view_format)
                                                                                   : VK_FORMAT_UNDEFINED;
                bp.color_formats[bp.count] = vf != VK_FORMAT_UNDEFINED ? vf : c->vk_format;
                a.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                a.loadOp = c->written ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
                // See PassCoverage: a target the pass's first draw covers is not loaded.
                if (covered[ci] && c->written && !clear_on_load) {
                    a.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                    loads_skipped_++;
                }
                if (clear_on_load) {
                    a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                    a.clearValue = c->clear_value;
                }
                a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                c->attach_unsynced = true;
                c->attach_gen++;
                if (c->attached_list != list_counter_ && IsWatchedTexture(c->addr) && watch_logs_++ < 40)
                    LOGI(kTag, "face texture diagnostics: @%llx is render target %zu (list %llu)", (unsigned long long)c->addr,
                         ci, (unsigned long long)list_counter_);
                c->attached_list = list_counter_;
                NoteWritten(c);
                c->written = true;
                c->cpu_source = false;
                if (size_t(c->width) * size_t(c->height) <= kWritebackTexels && c->type == VK_IMAGE_TYPE_2D)
                    small_rts_.insert(c);
            }
            bp.colors[bp.count++] = a;
        }
        VkRenderingAttachmentInfo da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        if (depth) {
            const uint32_t lv = SubLevel(*depth, RtSub(8).second);
            const bool clear_on_load = depth->clear_pending && depth->clear_layer == RtSub(8).first &&
                                       depth->clear_level == RtSub(8).second &&
                                       w == std::max(1u, uint32_t(depth->width) >> lv) &&
                                       h == std::max(1u, uint32_t(depth->height) >> lv);
            if (clear_on_load) depth->clear_pending = depth->clear_early = false;
            Transition(*depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
            da.imageView = AttachmentView(*depth, RtSub(8).first, RtSub(8).second);
            bp.depth_format = depth->vk_format;
            da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            da.loadOp = depth->written ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
            da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            depth->attach_unsynced = true;
            depth->attach_gen++;
            da.clearValue.depthStencil = {1.0f, 0};
            if (clear_on_load) {
                da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                da.clearValue = depth->clear_value;
            }
            // depth_discard: the depth the last pass on this image left: needed if this pass loads it.
            if (depth->store_key) DepthStoreUsed(*depth, da.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD);
            da.storeOp = DepthStoreOp(*depth);
            NoteWritten(depth);
            depth->written = true;
            depth->cpu_source = false;
        }
        bp.depth = da;
        bp.has_depth = depth && HasDepth(depth->nvn_format);
        bp.has_stencil = depth && HasStencil(depth->nvn_format);
        Rec([this, bp](VkCommandBuffer cb) {
            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea = bp.area;
            ri.layerCount = 1;
            ri.colorAttachmentCount = bp.count;
            ri.pColorAttachments = bp.colors;
            if (bp.has_depth) ri.pDepthAttachment = &bp.depth;
            if (bp.has_stencil) ri.pStencilAttachment = &bp.depth;
            if (rp_fallback_)
                BeginRenderPassObject(cb, bp);
            else
                begin_rendering_(cb, &ri);
        });
        pass_color_count_ = std::min<size_t>(colors.size(), 8);
        for (size_t i = 0; i < pass_color_count_; i++) {
            pass_colors_[i] = colors[i];
            pass_color_sub_[i] = RtSub(i);
        }
        pass_depth_ = depth;
        pass_extent_ = {w, h};
        render_passes_++;
        rendering_ = true;
        rendering_key_ = key;
        return true;
    }

    // ======================================================================================================
    // shaders, layouts, pipelines
    // ======================================================================================================
    // The Vulkan shader for a game shader and translation options. Translated shaders are kept on disk
    // (shader::DiskCache): from the second session on they are loaded instead of translated. A new one is
    // translated on the render thread, or with `async` (async_pipelines) on a pipeline compiler thread: the
    // returned shader is then not ok yet and has a `job` (the draw is skipped, or waits: see Draw), and a later
    // call takes the finished translation. Translating on the render thread took 13-22 ms of a frame whenever new
    // effects came into view (Thor 16:27 log).
    Shader* GetShader(const ShaderCode& code, const shader::TranslateOptions& opt, bool async = false) {
        const uint32_t parts[7] = {uint32_t(code.hash), uint32_t(code.hash >> 32), opt.int_attrib_mask,
                                   opt.signed_attrib_mask, uint32_t(opt.gl_depth_range),
                                   uint32_t(opt.alpha_func) | (opt.debug_outputs ? 0x100u : 0u) |
                                       (uint32_t(opt.depth_test_func) << 12),  // the depth test variant is its own shader
                                   opt.manual_filter_mask};
        Key64 fk;
        fk.Add(parts, sizeof(parts));
        if (Shader* const* fast = shaders_fast_.Find(fk.h)) return *fast;
        std::vector<uint32_t> key(parts, parts + 7);
        auto it = shaders_.find(key);
        if (it != shaders_.end()) {
            Shader& s = it->second;
            if (s.job) {
                if (!s.job->done.load(std::memory_order_acquire)) return &s;
                FinishShader(code, s);
            }
            shaders_fast_.Insert(fk.h, &s);
            return &s;
        }
        Shader& s = shaders_[key];
        memcpy(s.disk_key.w, parts, sizeof(parts));
        s.cacheable = !opt.debug_outputs;
        shader::TranslateResult r;
        if (s.cacheable && shader::DiskCache().Find(s.disk_key, &r)) {
            shaders_from_disk_++;
            MakeModule(code, s, r);
            shaders_fast_.Insert(fk.h, &s);
            return &s;
        }
        if (async) {
            auto job = std::make_shared<XlateJob>();
            job->code = code.code;
            job->opt = opt;
            {
                std::lock_guard<std::mutex> lk(compile_mutex_);
                xlate_queue_.push_back(job);
            }
            StartCompilers();
            compile_cv_.notify_one();
            s.job = job;
            // A short one is used this frame.
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(1000);
            while (!job->done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            if (!job->done.load(std::memory_order_acquire)) {
                shaders_async_++;
                return &s;
            }
            FinishShader(code, s);
            shaders_fast_.Insert(fk.h, &s);
            return &s;
        }
        const auto tr0 = std::chrono::steady_clock::now();
        r = shader::Translate(code.code.data(), code.code.size(), opt);
        translate_ms_ += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tr0).count();
        if (s.cacheable) shader::DiskCache().Add(s.disk_key, r);
        MakeModule(code, s, r);
        if (s.ok) shaders_fast_.Insert(fk.h, &s);
        return &s;
    }
    // A background translation finished: its module.
    void FinishShader(const ShaderCode& code, Shader& s) {
        std::shared_ptr<XlateJob> job = std::move(s.job);
        s.job.reset();
        xlate_ms_ += job->ms;
        if (s.cacheable) shader::DiskCache().Add(s.disk_key, job->result);
        MakeModule(code, s, job->result);
    }
    // Waits for a background translation (a draw that cannot be skipped).
    void WaitShader(const ShaderCode& code, Shader& s) {
        if (!s.job) return;
        while (!s.job->done.load(std::memory_order_acquire)) std::this_thread::sleep_for(std::chrono::microseconds(100));
        FinishShader(code, s);
    }
    static void RunXlate(XlateJob& j) {
        const auto t0 = std::chrono::steady_clock::now();
        j.result = shader::Translate(j.code.data(), j.code.size(), j.opt);
        j.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        j.done.store(true, std::memory_order_release);
    }
    void MakeModule(const ShaderCode& code, Shader& s, const shader::TranslateResult& r) {
        if (!r.ok) {
            s.error = r.error;
            if (shader_failures_logged_++ < 24)
                LOGW(kTag, "shader %016llx not translated: %s", (unsigned long long)code.hash, r.error.c_str());
            return;
        }
        VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        ci.codeSize = r.spirv.size() * 4;
        ci.pCode = r.spirv.data();
        if (vkCreateShaderModule(device_, &ci, nullptr, &s.module) != VK_SUCCESS) {
            s.error = "vkCreateShaderModule failed";
            LogOnce("module", "vkCreateShaderModule failed for shader %016llx", (unsigned long long)code.hash);
            return;
        }
        s.info = r.info;
        s.ok = true;
        if (++shaders_translated_ <= 8 || shaders_translated_ % 100 == 0)
            LOGI(kTag, "shader %s %016llx ready (%u instructions); %d so far (%llu loaded from the disk cache)",
                 r.info.stage == shader::Stage::Vertex ? "vertex" : "pixel", (unsigned long long)code.hash,
                 r.info.instruction_count, shaders_translated_, (unsigned long long)shaders_from_disk_total_());
    }
    uint64_t shaders_from_disk_ = 0, shaders_async_ = 0, shader_waits_ = 0, shader_skips_ = 0;
    uint64_t shaders_from_disk_all_ = 0;
    uint64_t shaders_from_disk_total_() const { return shaders_from_disk_all_ + shaders_from_disk_; }
    double xlate_ms_ = 0;  // background translation time (reported)
    std::deque<std::shared_ptr<XlateJob>> xlate_queue_;  // under compile_mutex_
    std::atomic<bool> shader_cache_saving_{false};

    // Uniform buffers of a stage are bound with dynamic offsets (so descriptor sets do not depend on where this
    // draw's uniform data landed in the stream, and are shared between draws) when the device allows that many.
    bool DynamicUniforms(const shader::ShaderInfo& info) const {
        return uint32_t(__builtin_popcount(info.cbuf_mask)) <= props_.limits.maxDescriptorSetUniformBuffersDynamic / 2;
    }
    VkDescriptorSetLayout SetLayout(VkShaderStageFlags stage, const shader::ShaderInfo& info) {
        const uint32_t stage_key = uint32_t(stage) | (DynamicUniforms(info) ? 0x80000000u : 0);
        const uint64_t fast_key = (uint64_t(info.cbuf_mask) << 40) ^ (uint64_t(info.texture_mask) << 20) ^
                                  (uint64_t(info.shadow_mask) * 0x9E3779B97F4A7C15ull) ^ (uint64_t(info.image_mask) << 58) ^
                                  uint64_t(stage_key);
        auto fast = set_layouts_fast_.find(fast_key);
        if (fast != set_layouts_fast_.end() && fast->second.first.size() == 5 && fast->second.first[0] == stage_key &&
            fast->second.first[1] == info.cbuf_mask && fast->second.first[2] == info.texture_mask &&
            fast->second.first[3] == info.shadow_mask && fast->second.first[4] == info.image_mask)
            return fast->second.second;
        std::vector<uint32_t> key = {stage_key, info.cbuf_mask, info.texture_mask, info.shadow_mask, info.image_mask};
        auto it = set_layouts_.find(key);
        if (it != set_layouts_.end()) set_layouts_fast_[fast_key] = {key, it->second};
        if (it != set_layouts_.end()) return it->second;
        std::vector<VkDescriptorSetLayoutBinding> b;
        for (uint32_t i = 0; i < 18; i++)
            if (info.cbuf_mask >> i & 1)
                b.push_back({i, DynamicUniforms(info) ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                             1, stage, nullptr});
        for (uint32_t i = 0; i < 32; i++) {
            if (info.texture_mask >> i & 1) b.push_back({32 + i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, stage, nullptr});
            if (info.shadow_mask >> i & 1) b.push_back({64 + i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, stage, nullptr});
        }
        for (uint32_t i = 0; i < 8; i++)
            if (info.image_mask >> i & 1) b.push_back({96 + i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, stage, nullptr});
        VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        ci.bindingCount = uint32_t(b.size());
        ci.pBindings = b.data();
        VkDescriptorSetLayout l = VK_NULL_HANDLE;
        vkCreateDescriptorSetLayout(device_, &ci, nullptr, &l);
        set_layouts_[key] = l;
        return l;
    }

    VkPipelineLayout PipelineLayout(VkDescriptorSetLayout vs, VkDescriptorSetLayout fs) {
        if (vs == last_pl_vs_ && fs == last_pl_fs_ && last_pl_) return last_pl_;
        last_pl_vs_ = vs;
        last_pl_fs_ = fs;
        last_pl_ = PipelineLayoutLookup(vs, fs);
        return last_pl_;
    }
    VkPipelineLayout PipelineLayoutLookup(VkDescriptorSetLayout vs, VkDescriptorSetLayout fs) {
        std::vector<uint32_t> key = {uint32_t(reinterpret_cast<uintptr_t>(vs)), uint32_t(uint64_t(reinterpret_cast<uintptr_t>(vs)) >> 32),
                                     uint32_t(reinterpret_cast<uintptr_t>(fs)), uint32_t(uint64_t(reinterpret_cast<uintptr_t>(fs)) >> 32)};
        auto it = pipeline_layouts_.find(key);
        if (it != pipeline_layouts_.end()) return it->second;
        VkDescriptorSetLayout sets[2] = {vs, fs};
        VkPushConstantRange pc{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
        VkPipelineLayoutCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        ci.setLayoutCount = 2;
        ci.pSetLayouts = sets;
        ci.pushConstantRangeCount = 1;
        ci.pPushConstantRanges = &pc;
        VkPipelineLayout l = VK_NULL_HANDLE;
        vkCreatePipelineLayout(device_, &ci, nullptr, &l);
        pipeline_layouts_[key] = l;
        return l;
    }

    struct VertexInput {
        std::vector<VkVertexInputBindingDescription> bindings;
        std::vector<VkVertexInputAttributeDescription> attributes;
        uint32_t extent[16] = {};  // bytes past the element start each stream's attributes read
    };

    // ======================================================================================================
    // draws
    // ======================================================================================================
    // 1x1 opaque white image for the dimension a shader expects (6 layers for cubes).
    // A copy of a depth buffer, refreshed when depth has been written since the last copy.
    // Square holes in smoke, fog and glow: the game makes its half- and quarter-size depth buffers with a
    // full-screen draw writing gl_FragDepth, then depth-tests its particles against them. Frame captures show the
    // same rectangular screen regions missing from every particle pass of a frame while the depth itself is
    // right: Adreno's low-resolution depth buffer (LRZ, which rejects whole blocks of pixels early) is left stale
    // by the depth written from the fragment shader. A copy into a depth image makes the driver drop its LRZ data,
    // so before such an image is attached again one texel is copied out and straight back (value unchanged).
    void LrzTouch(Image& depth) {
        depth.depth_exported = false;
        TexRef t;
        t.valid = true;
        t.addr = 0x400 + uint64_t(uint32_t(depth.nvn_format));  // never a real guest address
        t.tex.format = depth.nvn_format;
        t.tex.width = t.tex.height = 1;
        t.tex.levels = 1;
        t.tex.target = kTarget2D;
        t.tex.depth = 1;
        auto it = images_.find(t.addr);
        Image* one = it != images_.end() ? &it->second : CreateImage(t);
        if (!one || one->vk_format != depth.vk_format) return;
        CopyRegion px;
        px.width = px.height = px.depth = 1;
        const VkImageLayout back = depth.layout;
        CopyImage(depth, px, *one, px, 0);
        CopyImage(*one, px, depth, px, 0);
        Transition(depth, back == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : back);
        lrz_touches_++;
    }

    Image* SampledCopy(Image& src, const TexRef& ref) {
        TexRef copy_ref = ref;
        copy_ref.addr = ref.addr ^ (3ull << 61);
        auto it = images_.find(copy_ref.addr);
        Image* copy = nullptr;
        if (it != images_.end() && it->second.width == src.width && it->second.height == src.height &&
            it->second.vk_format == src.vk_format)
            copy = &it->second;
        else
            copy = CreateImage(copy_ref);
        if (!copy) return nullptr;
        uint64_t& gen = sampled_copy_gen_[copy_ref.addr];
        if (gen != src.attach_gen + 1) {
            EndRendering();
            CopyImage(src, CopyRegion{}, *copy, CopyRegion{}, 0);
            copy->written = true;
            gen = src.attach_gen + 1;
        }
        if (copy->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            EndRendering();
            Transition(*copy, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        return copy;
    }
    std::unordered_map<uint64_t, uint64_t> sampled_copy_gen_;

    Image* DepthSnapshot(Image& depth, const TexRef& ref) {
        TexRef snap_ref = ref;
        snap_ref.addr = ref.addr ^ (1ull << 62);
        auto it = images_.find(snap_ref.addr);
        Image* snap = nullptr;
        if (it != images_.end() && it->second.width == depth.width && it->second.height == depth.height &&
            it->second.vk_format == depth.vk_format)
            snap = &it->second;
        else
            snap = CreateImage(snap_ref);
        if (!snap) return nullptr;
        auto& gen = snapshot_gen_[snap_ref.addr];
        EarlyDepth* ed = nullptr;
        if (auto e = early_depth_.find(depth.serial); e != early_depth_.end()) ed = &e->second;
        if (ed && ed->armed) {
            ed->armed = false;
            if (gen == depth_gen_ + 1) {  // nothing wrote depth since the copy at the pass start: it is current
                early_depth_hits_++;
                ed->miss_run = 0;
                ed->frame = present_count_;  // still needed
            } else if (++ed->miss_run >= 120) {
                ed->off_until = present_count_ + 1800;  // depth always written in between here: rest ~30-60 s
                ed->miss_run = 0;
            }
        }
        if (gen != depth_gen_ + 1 && rendering_ && InOpenPass(&depth) && !capture_active_) {
            // About to split the open pass for a copy: copy at the start of this pass next frame instead (exact
            // when nothing writes depth before this point; checked by depth_gen_ above).
            const uint32_t ord = depth_pass_ord_[depth.serial];
            EarlyDepth& e = early_depth_[depth.serial];
            e.ord = ord ? ord - 1 : 0;
            e.snap = snap_ref.addr;
            e.snap_serial = snap->serial;
            e.frame = present_count_;
        }
        if (gen != depth_gen_ + 1) {
            if (rendering_ && InOpenPass(&depth)) depth_snapshot_splits_++;
            // late_depth: the depth buffer is in the open pass (a copy now splits it: its tiles stored, copied and
            // loaded again, about once a frame). Shaders read the copy taken when that pass ends (last frame's
            // depth, the first time in a frame) and the copy is made then (FlushLateDepth).
            if (late_depth_ && rendering_ && InOpenPass(&depth) && snap->written &&
                snap->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && !capture_active_) {
                bool queued = false;
                for (const LateDepth& l : late_depth_q_) queued |= l.snap == snap_ref.addr;
                if (!queued && late_depth_q_.size() < 8)
                    late_depth_q_.push_back({depth.addr, depth.serial, snap_ref.addr, snap->serial});
                late_depth_reads_++;
                depth_snapshot_splits_--;  // not split: last frame's copy read
                return snap;
            }
            EndRendering();
            CopyImage(depth, CopyRegion{}, *snap, CopyRegion{}, 0);
            snap->written = true;
            gen = depth_gen_ + 1;
            Transition(depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        }
        if (snap->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            EndRendering();
            Transition(*snap, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        return snap;
    }

    // Fragment programs of the bloom chain (identified in frame captures of 1.0.0 and 1.0.3; the same shaders on
    // every device): bright pass, its blurs and the upsampling.
    static bool IsBloomShader(uint64_t h) {
        return h == 0xc3d56b6401ccb572ull || h == 0x512397bbc420f850ull || h == 0x9b44066e84ff04c6ull ||
               h == 0x82aa25701a19c22bull;
    }
    bool no_bloom_ = false;
    uint64_t bloom_skipped_ = 0;
    // A colour target the game would have drawn into, cleared to transparent black instead (a pending clear done at
    // the next pass boundary: no pass of its own).
    void BlackOut(Image& img, int layer, int level) {
        if (InOpenPass(&img)) EndRendering();
        if (img.clear_pending) FlushClear(img);
        img.clear_pending = true;
        img.clear_value = VkClearValue{};
        img.clear_aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        img.clear_layer = layer;
        img.clear_level = level;
        img.clear_early = true;
        img.written = true;
        img.cpu_source = false;
        clears_deferred_++;
        EarlyClear(&img);
    }

    // late_depth (settings, experimental): depth copies for shaders made at pass ends instead of splitting a pass.
    struct LateDepth {
        uint64_t depth, depth_serial, snap, snap_serial;
    };
    bool late_depth_ = false;
    std::vector<LateDepth> late_depth_q_;
    uint64_t late_depth_reads_ = 0, late_depth_copies_ = 0;
    // Early depth copy: a shader reading the depth buffer of the open pass (soft particles, fog) needs a copy of it,
    // and a copy splits the pass (on tile-based GPUs every tile of colour and depth stored, then loaded again; Mali
    // G68 log: about once a frame). When nothing writes depth in that pass before the read (the depth-only pass
    // before it laid it down), the depth then is what it was when the pass started: copied there, between passes,
    // where it splits nothing. Learned per depth image (which of its passes this frame needed the copy); used only
    // when depth_gen_ shows no depth write since (else the pass splits as before).
    struct EarlyDepth {
        uint32_t ord = 0;
        uint64_t snap = 0, snap_serial = 0, frame = 0, off_until = 0;
        uint32_t miss_run = 0;
        bool armed = false;
    };
    std::unordered_map<uint64_t, EarlyDepth> early_depth_;  // depth image serial ->
    uint64_t present_count_ = 0;  // frames presented (early depth copies: what was needed lately)
    uint64_t early_depth_copies_ = 0, early_depth_hits_ = 0, depth_snapshot_splits_ = 0;
    void EarlyDepthCopy(Image* depth) {
        if (!depth || capture_active_ || rendering_ || !dsr::GetRuntime().config.early_depth) return;
        auto it = early_depth_.find(depth->serial);
        if (it == early_depth_.end()) return;
        EarlyDepth& e = it->second;
        if (present_count_ < e.off_until || present_count_ > e.frame + 120) return;  // resting, or not needed lately
        auto ord = depth_pass_ord_.find(depth->serial);
        if ((ord == depth_pass_ord_.end() ? 0u : ord->second) != e.ord) return;  // not the pass that needs it
        if (depth->clear_pending || !depth->written) return;  // the pass starts from a clear: not this depth
        auto sn = images_.find(e.snap);
        if (sn == images_.end() || sn->second.serial != e.snap_serial || sn->second.width != depth->width ||
            sn->second.height != depth->height || sn->second.vk_format != depth->vk_format)
            return;
        Image& snap = sn->second;
        CopyImage(*depth, CopyRegion{}, snap, CopyRegion{}, 0);
        snap.written = true;
        snapshot_gen_[e.snap] = depth_gen_ + 1;
        Transition(*depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        Transition(snap, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        e.armed = true;
        early_depth_copies_++;
    }
    void FlushLateDepth() {
        if (late_depth_q_.empty() || rendering_) return;
        for (const LateDepth& l : late_depth_q_) {
            auto d = images_.find(l.depth), sn = images_.find(l.snap);
            if (d == images_.end() || sn == images_.end() || d->second.serial != l.depth_serial ||
                sn->second.serial != l.snap_serial)
                continue;
            Image& depth = d->second;
            Image& snap = sn->second;
            const VkImageLayout back = depth.layout;
            CopyImage(depth, CopyRegion{}, snap, CopyRegion{}, 0);
            snap.written = true;
            snapshot_gen_[l.snap] = depth_gen_ + 1;
            if (back == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) Transition(depth, back);
            Transition(snap, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            late_depth_copies_++;
        }
        late_depth_q_.clear();
    }

    // 1x1 stand-in of a dimension: white (missing textures) or opaque black (`black`: placeholders of the wrong
    // dimension, like the game's 16x16 black texture bound where a cube map is sampled).
    Image* Fallback(shader::TexDim dim, bool array, bool black = false) {
        const int key = int(dim) * 2 + (array ? 1 : 0) + (black ? 64 : 0);
        auto it = fallbacks_.find(key);
        if (it != fallbacks_.end()) return it->second;
        TexRef t;
        t.valid = true;
        t.addr = 0x100 + uint64_t(key);  // never a real guest address
        t.tex.format = 37;
        t.tex.width = t.tex.height = 1;
        t.tex.levels = 1;
        t.tex.target = dim == shader::TexDim::D1 ? (array ? kTarget1DArray : kTarget1D)
                       : dim == shader::TexDim::D3 ? kTarget3D
                       : dim == shader::TexDim::Cube ? kTargetCubemap
                       : (array ? kTarget2DArray : kTarget2D);
        t.tex.depth = 1;
        Image* img = CreateImage(t);
        if (img) {
            Begin();
            EndRendering();
            Transition(*img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkClearColorValue white;
            white.float32[0] = white.float32[1] = white.float32[2] = black ? 0.0f : 1.0f;
            white.float32[3] = 1.0f;
            VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, uint32_t(img->layers)};
            Rec([white, range, image = img->image](VkCommandBuffer cb) {
                vkCmdClearColorImage(cb, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &white, 1, &range);
            });
            img->written = img->uploaded = true;
        }
        fallbacks_[key] = img;
        return img;
    }

    // This game does not bind textures through NVN: it writes texture handles (from
    // nvnDeviceGetTextureHandle) into its own uniform buffer at binding 10, which shaders read as
    // c[13][0x20 + 8 * slot]. Read the handle from there and resolve it like a bind would.
    FlatMap<BoundTexture> handle_memo_{256};
    uint64_t handle_memo_list_ = ~0ull;
    BoundTexture HandleFromUniforms(int stage, uint32_t slot) {
        BoundTexture bt;
        const BufferRange& r = st_.uniforms[stage][13 - kCbufBase];
        const uint64_t off = 0x20 + 8ull * slot;
        if (!r.address || off + 4 > r.size || !GuestRangeValid(r.address + off, 4)) return bt;
        uint32_t handle;
        memcpy(&handle, reinterpret_cast<const void*>(r.address + off), 4);
        // Resolved once per list (two locked lookups in the shared pools otherwise, for every texture of every
        // draw); registrations are made before the list is submitted.
        if (handle_memo_list_ != list_counter_) {
            handle_memo_.Clear();
            handle_memo_list_ = list_counter_;
        }
        if (const BoundTexture* memo = handle_memo_.Find(handle)) return *memo;
        bt.texture = TextureById(int(handle & 0xFFFFF));
        bt.sampler = SamplerById(int(handle >> 20), reinterpret_cast<const void*>(st_.sampler_pool));
        bt.valid = bt.texture.valid;
        handle_memo_.Insert(handle, bt);
        if (!bt.valid && handles_logged_++ < 8)
            LOGW(kTag, "texture handle 0x%08x (stage %d slot %u) does not name a registered texture", handle, stage, slot);
        return bt;
    }

    void Skip(const char* reason) {
        auto& n = skipped_[reason];
        if (n++ == 0) LOGW(kTag, "draw skipped: %s", reason);
    }

    // Draw-path profile: time spent per phase (reported with the 10 s stats).
    static constexpr const char* kPhaseNames[7] = {"setup", "targets", "textures", "uniforms", "vertices",
                                                   "pipeline", "pass+queue"};
    double phase_ms_[7] = {};
    double translate_ms_ = 0;  // shader translation on the render thread (GetShader), all time
    std::chrono::steady_clock::time_point phase_t_;
    bool phase_timing_ = false;  // one draw in 8 is timed (7 clock reads per draw showed up in profiles)
    void Phase(int finished) {
        if (!phase_timing_) return;
        auto now = std::chrono::steady_clock::now();
        if (finished >= 0) phase_ms_[finished] += 8 * std::chrono::duration<double, std::milli>(now - phase_t_).count();
        phase_t_ = now;
    }
    struct PhaseEnd {
        VulkanBackend* self;
        ~PhaseEnd() {
            self->defer_copies_ = false;  // queued copies are handed over in batches (CopyOut), or before a submission
            self->Phase(6);
        }
    };

    // Per-draw scratch storage (reused, so a draw allocates nothing). Draw only re-enters itself as
    // `return Draw(p)`, after which the outer call uses none of these.
    struct TexWrite {
        uint32_t set, binding;
        VkDescriptorImageInfo info;
    };
    struct UboWrite {
        uint32_t set, binding;
        VkDescriptorBufferInfo info;
        bool dynamic;
        uint32_t dyn_offset;
    };
    std::vector<TexWrite> scratch_tex_writes_;
    std::vector<UboWrite> scratch_ubo_writes_;
    std::vector<Image*> scratch_colors_;
    std::vector<VkFormat> scratch_color_formats_;
    std::vector<uint64_t> scratch_rendering_key_;
    VertexInput scratch_vin_;

    void Draw(const DrawParams& p) {
        phase_timing_ = (drawn_ & 7) == 0;
        Phase(-1);
        PhaseEnd phase_end{this};
        defer_copies_ = Async() && dsr::GetRuntime().config.recorder_copies;
        no_attachment_extent_ = {0, 0};
        if (p.count <= 0 || p.instances <= 0) return;
        if (!begin_rendering_ && !rp_fallback_) return Skip("no dynamic rendering");
        if (!st_.program[0]) return Skip("no vertex program bound");
        const DeviceModes modes = GetDeviceModes();
        // split_submit: a draw on other targets than the previous one starts a new pass (EnsureRendering ends the
        // open one): the split is made here, before this draw puts its data into the stream (it must be in the
        // slot the draw is submitted with).
        {
            uint64_t sig = uint64_t(st_.num_rt) + 1;
            for (const TexRef& t : st_.rts)
                sig = (sig ^ t.addr ^ (uint64_t(uint32_t(t.level)) << 48) ^ (uint64_t(uint32_t(t.layer)) << 56)) *
                      0x100000001B3ull;
            if (sig != last_rt_sig_) {
                last_rt_sig_ = sig;
                if (rendering_) MaybeSplitSubmit();
            }
        }

        // ---- vertex layout and shader options --------------------------------------------------------------
        shader::TranslateOptions vopt, fopt;
        vopt.gl_depth_range = modes.depth_mode == 0;
        for (size_t i = 0; i < st_.attribs.size() && i < 32; i++) {
            VertexFormat vf = VertexFormatOf(st_.attribs[i].format);
            if (vf.is_int) vopt.int_attrib_mask |= 1u << i;
            if (vf.is_signed) vopt.signed_attrib_mask |= 1u << i;
        }
        fopt.alpha_func = st_.color.alpha_func;
        // `hole_test` 1024 (square holes): the smoke / fog / glow fragment shaders show what they computed (see
        // TranslateOptions::debug_outputs), drawn without blending, depth test or the 3 empty targets.
        const bool debug_fx = (dsr::GetRuntime().config.hole_test & 1024) && st_.program[1] &&
                              (st_.program[1]->hash == 0x6f634579337b2b69ull || st_.program[1]->hash == 0x3fc1b1baa8114318ull);
        fopt.debug_outputs = debug_fx;
        // Square holes in smoke, fog and glow: the game makes its half- and quarter-size depth buffers with a
        // full-screen draw that writes gl_FragDepth, and then draws particles testing (not writing) against them.
        // Adreno's hardware depth test then drops whole screen tiles of those particles (frame captures: the same
        // tiles in every effect pass of a frame, different ones each frame; the depth values themselves are right,
        // and with the hardware test off the holes are gone). Such draws test in the fragment shader instead,
        // against a copy of the depth buffer, and the hardware test is off for them.
        const Image* depth_peek = st_.rts.size() > size_t(st_.num_rt) ? GetImage(st_.rts[size_t(st_.num_rt)], false) : nullptr;
        const bool shader_depth_test = dsr::GetRuntime().config.shader_depth_test && depth_peek &&
                                       depth_peek->fragdepth_written && IsDepthFormat(depth_peek->nvn_format) &&
                                       HasDepth(depth_peek->nvn_format) && st_.depth.depth_test && !st_.depth.depth_write &&
                                       st_.program[1] && st_.depth.depth_func != 8 && !debug_fx;
        if (shader_depth_test) fopt.depth_test_func = st_.depth.depth_func;
        // shadow_quality 0 (from PR #47): the shadow map pass (depth only, square target, no colour target) is not
        // drawn; its lookups are answered "lit" by the sampler (Sampler), so the map's contents do not matter. (The
        // game binds 4 empty colour slots in that pass, and its alpha-tested casters have a fragment program.)
        if (dsr::GetRuntime().config.shadow_quality == 0 && depth_peek && IsDepthFormat(depth_peek->nvn_format) &&
            depth_peek->width == depth_peek->height && depth_peek->width >= 256 && depth_peek->width <= 2048) {
            bool no_colour_target = true;
            for (int i = 0; i < st_.num_rt && no_colour_target; i++)
                if (GetImage(st_.rts[size_t(i)], false)) no_colour_target = false;
            if (no_colour_target) {
                if (shadow_maps_.insert(ShadowMapKey(*depth_peek)).second && shadow_skip_logged_++ < 4)
                    LOGI(kTag, "shadow_quality 0: the shadow map pass (%dx%d) is not drawn", depth_peek->width,
                         depth_peek->height);
                shadow_draws_skipped_++;
                return;
            }
        }
        // lighter_post_fx: no bloom. The bloom chain (frame captures: bright pass, blurs at 1/4 and 1/8 size and the
        // upsampling, about ten one-draw passes, ~1.5 ms of GPU time a frame on a Mali-G68) is not drawn; its targets
        // are cleared to black instead (at a pass boundary), so the final combine adds nothing. The game's own
        // switch for it (debug menu "Bloom") is never read.
        if (no_bloom_ && st_.program[1] && IsBloomShader(st_.program[1]->hash)) {
            Begin();
            for (int i = 0; i < st_.num_rt && size_t(i) < st_.rts.size(); i++)
                if (Image* img = GetImage(st_.rts[size_t(i)], false); img && !IsDepthFormat(img->nvn_format))
                    BlackOut(*img, st_.rts[size_t(i)].layer, st_.rts[size_t(i)].level);
            if (bloom_skipped_++ == 0) LOGI(kTag, "lighter post-processing: bloom passes not drawn");
            return;
        }
        const bool async_xlate = dsr::GetRuntime().config.async_pipelines;
        Shader* vs = GetShader(*st_.program[0], vopt, async_xlate);
        // No pixel program: a depth-only pass (shadow maps, depth prepass). Draw with the vertex stage only.
        Shader* fs = st_.program[1] ? GetShader(*st_.program[1], fopt, async_xlate) : &no_fragment_;
        if (vs->job || (st_.program[1] && fs->job)) {
            // Still translating in the background: skipped like a draw whose pipeline is compiling (it appears a
            // frame or two later), except a draw into a target not drawn into in the last 2 lists (drawn once
            // into a texture the game keeps, like the player's face): that one waits.
            bool one_shot = false;
            for (int i = 0; i < st_.num_rt && size_t(i) < st_.rts.size() && !one_shot; i++)
                if (Image* img = GetImage(st_.rts[size_t(i)], false); img && img->attached_list + 2 < list_counter_)
                    one_shot = true;
            if (!one_shot && st_.num_rt == 0 && st_.rts.size() > 0)
                if (Image* img = GetImage(st_.rts[0], false); img && img->attached_list + 2 < list_counter_) one_shot = true;
            if (!one_shot) {
                shader_skips_++;
                return;
            }
            shader_waits_++;
            if (vs->job) WaitShader(*st_.program[0], *vs);
            if (st_.program[1] && fs->job) WaitShader(*st_.program[1], *fs);
        }
        if (!vs->ok || (st_.program[1] && !fs->ok)) return Skip("shader not translated");

        VertexInput& vin = scratch_vin_;
        vin.bindings.clear();
        vin.attributes.clear();
        memset(vin.extent, 0, sizeof(vin.extent));
        uint32_t used_streams = 0;
        for (uint32_t loc = 0; loc < 32; loc++) {
            if (!(vs->info.input_mask >> loc & 1)) continue;
            if (loc >= st_.attribs.size()) return Skip("shader reads an attribute that is not set up");
            const VertexAttribObj& a = st_.attribs[loc];
            VertexFormat vf = VertexFormatOf(a.format);
            if (vf.format == VK_FORMAT_UNDEFINED) {
                LogOnce(("vfmt" + std::to_string(a.format)).c_str(), "unknown vertex format %d", a.format);
                return Skip("unknown vertex format");
            }
            if (a.stream < 0 || a.stream >= 16) return Skip("bad vertex stream");
            if (!VertexFormatSupported(vf.format)) return Skip("vertex format not supported by the GPU");
            vin.attributes.push_back({loc, uint32_t(a.stream), vf.format, uint32_t(a.offset)});
            vin.extent[a.stream] = std::max(vin.extent[a.stream], uint32_t(a.offset) + vf.bytes);
            used_streams |= 1u << a.stream;
        }
        for (uint32_t s = 0; s < 16; s++) {
            if (!(used_streams >> s & 1)) continue;
            const VertexStreamObj vs_ = s < st_.streams.size() ? st_.streams[s] : VertexStreamObj{};
            vin.bindings.push_back({s, uint32_t(vs_.stride),
                                    vs_.divisor ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX});
        }

        Phase(0);
        // ---- render targets ----------------------------------------------------------------------------------
        std::vector<Image*>& colors = scratch_colors_;
        colors.assign(size_t(std::max(0, st_.num_rt)), nullptr);
        for (int i = 0; i < st_.num_rt; i++) {
            Image* img = GetImage(st_.rts[size_t(i)], false);
            if (img && (img->features & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) && !IsDepthFormat(img->nvn_format))
                colors[size_t(i)] = img;
        }
        Image* depth = st_.rts.size() > size_t(st_.num_rt) ? GetImage(st_.rts[size_t(st_.num_rt)], false) : nullptr;
        // `hole_test` 4 (square holes): colour targets this draw cannot write (channel mask 0) are left out of the
        // render pass instead of being loaded and stored back untouched.
        if (dsr::GetRuntime().config.hole_test & 4)
            for (size_t i = 0; i < colors.size(); i++)
                if (((st_.channel.mask >> (4 * i)) & 0xF) == 0) colors[i] = nullptr;
        // `hole_test` 512 (square holes): trailing colour targets with no image (the game binds 4, only the first is
        // usable) are dropped from the render pass and the pipeline, instead of being null attachments.
        if (dsr::GetRuntime().config.hole_test & 512)
            while (!colors.empty() && !colors.back()) colors.pop_back();
        if (depth && !IsDepthFormat(depth->nvn_format)) depth = nullptr;

        // ---- skip_prepass (experimental, for Mali; from PR #47): see PrepassStat ------------------------------------
        struct ForceDepthWrite {
            bool* p = nullptr;
            ~ForceDepthWrite() {
                if (p) *p = false;
            }
        } force_depth_write;
        if (dsr::GetRuntime().config.skip_prepass && depth && depth->width >= 256 && st_.depth.depth_test &&
            !st_.depth.stencil_test && !shader_depth_test && (st_.depth.depth_func == 2 || st_.depth.depth_func == 4) &&
            !(st_.program[1] && fs->info.writes_depth) && !capture_active_) {
            bool any_color = false;
            for (Image* c : colors) any_color |= c != nullptr;
            const bool colour_writes = any_color && (st_.channel.mask & 0xF) != 0;
            const bool depth_only = !colour_writes && st_.depth.depth_write;
            const bool main_like = colour_writes && !st_.depth.depth_write && st_.color.blend_enable == 0;
            if (depth_only || main_like) {
                PrepassStat& ps = prepass_[depth->addr];
                if (ps.frame != occ_frame_) {
                    ps.learned = ps.pre >= 16 && ps.matched >= 16 && uint64_t(ps.matched) * 10 >= uint64_t(ps.pre) * 8;
                    ps.frame = occ_frame_;
                    ps.pre = ps.main = ps.matched = 0;
                }
                if (prepass_keys_frame_ != occ_frame_) {
                    prepass_keys_.clear();
                    prepass_keys_frame_ = occ_frame_;
                }
                const uint64_t pkey = PrepassKey(p, depth->addr);
                if (prepass_skip_keys_frame_ != occ_frame_) {
                    prepass_skip_keys_.clear();
                    prepass_skip_keys_frame_ = occ_frame_;
                }
                if (depth_only) {
                    ps.pre++;
                    if (prepass_keys_.size() < 8192) prepass_keys_.insert(pkey);
                    // 2: only alpha-tested depth-only draws (alpha test, or a shader that discards) are left out.
                    const bool alpha_tested =
                        st_.color.alpha_func != 8 || (st_.program[1] && fs && fs->info.uses_discard);
                    if (ps.learned && (dsr::GetRuntime().config.skip_prepass == 1 || alpha_tested)) {
                        if (prepass_skip_keys_.size() < 8192) prepass_skip_keys_.insert(pkey);
                        prepass_skipped_++;
                        return;
                    }
                    if (ps.learned) prepass_kept_++;
                } else {
                    ps.main++;
                    const bool twin = prepass_keys_.count(pkey) != 0;
                    if (twin) ps.matched++;
                    if (ps.learned && twin && !prepass_skip_keys_.count(pkey)) {
                        // Its depth-only twin was drawn: the depth is already there (the game's state as is).
                    } else if (ps.learned) {
                        if (twin) {
                            st_.depth.depth_write = true;  // restored when this draw is done (ForceDepthWrite)
                            force_depth_write.p = &st_.depth.depth_write;
                            prepass_converted_++;
                        } else {
                            prepass_unmatched_++;
                        }
                    }
                }
            }
        }
        if (depth && depth->width >= 256 && (st_.depth.depth_test || st_.depth.depth_write)) frame_world_draws_++;
        // The player's HUD layout: a 2D draw whose triangles belong to different zones is drawn in pieces (HudSplit).
        // The game's frame buffers are 1920x1080 (the docked limit) with the game drawing into the render size's
        // corner: at 100% the frame is larger than the render size (only the sharp image, below 100%, is that size).
        if (dsr::hud::Active() && HudInWorld() && !hud_splitting_ && !colors.empty() && colors[0] &&
            int(colors[0]->height) >= dsr::GetRuntime().config.render_height &&
            int(colors[0]->width) >= dsr::GetRuntime().config.render_width && HudSplit(p, vin))
            return;
        // ---- skip_hidden (experimental; from PR #47): world draws that covered no pixel lately are left out ----------
        uint64_t occ_key = 0;
        bool occ_query = false;
        if (dsr::GetRuntime().config.skip_hidden && !capture_active_ && OccCandidate(p, colors, depth, shader_depth_test) &&
            OccKey(p, vin, uint32_t(depth->width), &occ_key)) {
            occ_judged_++;
            if (!colors.empty() && colors[0] && occ_cam_frame_ != occ_frame_) OccCamera();
            const int act = OccDecide(occ_key);
            if (act == 2) {
                occ_skipped_++;
                return;
            }
            occ_query = act == 1;
        }

        Begin();
        // Keep enough streaming space for this draw so nothing allocated below is lost to a flush.
        if (StreamRemaining() < (16ull << 20)) Flush();

        // ---- sharp_hud: the HUD, menus and text into sharp images ---------------------------------------------------
        // The game draws its HUD into a render-size image of its own (with the 3D frame already in it) and then copies
        // that image into the frame it shows with one full-screen draw. Draws into a render-size image go into its
        // sharp image (screen size) instead, from the first one this frame that is
        // - a HUD / menu draw (blending, the game's 1280x720 2D projection), or
        // - a draw that samples an image whose sharp image is in use this frame (that copy: it then reads the sharp
        //   image, see the textures below);
        // the image as drawn so far is enlarged into its sharp image first (SharpStart). Positions are scaled up
        // (DynamicState below). A draw that needs the image's depth / stencil buffer (render size) cannot: the image
        // then goes on at its own size this frame (its sharp image is dropped).
        Image* sharp_src = nullptr;
        if (!adaptive_low_ && sharp_w_ && !colors.empty() && colors[0] && colors[0]->width == sharp_rw_ &&
            colors[0]->height == sharp_rh_ && colors[0]->type == VK_IMAGE_TYPE_2D) {
            bool only = true;
            for (size_t i = 1; i < colors.size(); i++) only = only && !colors[i];
            const bool active = SharpActive(*colors[0]) != nullptr;
            const char* why = active ? "in use" : nullptr;
            if (!why && only && (st_.color.blend_enable & 1)) {
                float sx, sy;
                if (Projection2D(&sx, &sy) && std::fabs(sx - 2.0f / 1280.0f) < 1e-6f && std::fabs(sy + 2.0f / 720.0f) < 1e-6f)
                    why = "a HUD draw";
            }
            if (!why && only && st_.program[1])
                for (uint32_t slot = 0; slot < 32 && !why; slot++) {
                    if (!((fs->info.texture_mask | fs->info.shadow_mask) >> slot & 1)) continue;
                    BoundTexture bt = st_.textures[1][slot];
                    if (!bt.valid) bt = HandleFromUniforms(1, slot);
                    if (!bt.valid) continue;
                    if (Image* t = FindImage(bt.texture); t && t != colors[0] && SharpActive(*t)) why = "a copy of a sharp image";
                }
            const bool needs_depth = depth && (st_.depth.depth_test || st_.depth.depth_write || st_.depth.stencil_test);
            if (why && (!only || needs_depth)) {
                if (active) {
                    SharpWritten(colors[0]);
                    sharp_dropped_++;
                    LogOnce("sharp_drop", "sharp_hud: a draw into image %llu after its HUD started needs %s: it goes on at "
                            "its own size this frame", (unsigned long long)colors[0]->serial,
                            only ? "the depth / stencil buffer" : "more render targets");
                }
            } else if (why) {
                // The final copy overwrites its target: what is there is only enlarged, without FXAA / FSR.
                if (Image* sh = SharpStart(*colors[0], why[2] == 'H')) {
                    if (!active && sharp_diag_ < 16 &&
                        sharp_diag_keys_.insert(std::to_string(colors[0]->serial) + why).second) {
                        sharp_diag_++;
                        LOGI(kTag, "sharp_hud: image %llu (%s) goes into its sharp image from %s on", (unsigned long long)colors[0]->serial,
                             colors[0]->presented ? "shown" : "not shown", why);
                    }
                    sharp_src = colors[0];
                    colors[0] = sh;
                    depth = nullptr;
                    sharp_draws_++;
                }
            }
        }

        Phase(1);
        // ---- textures (uploads and layout changes happen outside rendering) ---------------------------------
        std::vector<TexWrite>& tex_writes = scratch_tex_writes_;  // members: no allocation per draw
        tex_writes.clear();
        uint32_t manual_filter = 0;  // fragment texture slots the shader filters itself (TranslateOptions)
        for (int stage = 0; stage < 2; stage++) {
            const shader::ShaderInfo& info = stage == 0 ? vs->info : fs->info;
            for (uint32_t slot = 0; slot < 32; slot++) {
                const bool plain = info.texture_mask >> slot & 1, shadow = info.shadow_mask >> slot & 1;
                if (!plain && !shadow) continue;
                BoundTexture bt = st_.textures[stage][slot];
                Image* img = nullptr;
                if (shader_depth_test && stage == 1 && slot == 31 && depth) {
                    // The depth copy the shader tests against (TranslateOptions::depth_test_func).
                    bt = BoundTexture{};
                    bt.valid = true;
                    bt.texture = st_.rts[size_t(st_.num_rt)];
                    for (int k = 0; k < 4; k++) bt.texture.tex.swizzle[k] = uint8_t(2 + k);
                    img = DepthSnapshot(*depth, st_.rts[size_t(st_.num_rt)]);
                    if (!img) return Skip("no depth copy for the shader depth test");
                    shader_depth_draws_++;
                } else {
                    if (!bt.valid) bt = HandleFromUniforms(stage, slot);
                    img = bt.valid ? GetImage(bt.texture, true) : nullptr;
                }
                if (!img) {
                    // Missing or unsupported texture: draw with a white stand-in rather than dropping the
                    // draw (one skipped pass can blank the whole frame).
                    Skip(bt.valid ? "texture format not supported (white stand-in used)"
                                  : "texture handle not found (white stand-in used)");
                    img = Fallback(info.texture_dim[slot], info.texture_array[slot]);
                    bt.texture.tex.swizzle[0] = 2;
                    bt.texture.tex.swizzle[1] = 3;
                    bt.texture.tex.swizzle[2] = 4;
                    bt.texture.tex.swizzle[3] = 5;
                    if (!img) return Skip("no stand-in texture");
                }
                // sharp_hud: a draw going into a sharp image reads the sharp images of the images it samples.
                bool sharp_tex = false;
                if (sharp_src)
                    if (Image* st = SharpActive(*img)) {
                        img = st;
                        sharp_tex = true;
                    }
                for (Image* c : colors)
                    if (c == img) return Skip("texture is also a render target");
                if (img != depth && IsDepthFormat(img->nvn_format) && (dsr::GetRuntime().config.hole_test & 16)) {
                    // `hole_test` 16 (square holes): depth textures are read from a copy made after their last
                    // render pass, instead of directly.
                    Image* copy = SampledCopy(*img, bt.texture);
                    if (copy) img = copy;
                }
                if (img->store_key) DepthStoreUsed(*img, true);  // read as a texture
                if (depth == img) {
                    // Sampling the bound depth buffer (soft particles, fog): read a snapshot copy instead.
                    img = DepthSnapshot(*depth, st_.rts[size_t(st_.num_rt)]);
                    if (!img) return Skip("texture is also the depth target");
                }
                if (stage == 0 && img->frag_only_sync && img->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
                    !img->clear_pending) {  // mali_barriers: released to fragment shaders only
                    EndRendering();
                    VertexReadBarrier(*img);
                }
                if (img->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL || img->clear_pending) {
                    if (rendering_) {
                        char k[96];
                        snprintf(k, sizeof(k), "fmt %d %dx%d from layout %d%s", img->nvn_format, img->width,
                                 img->height, int(img->layout), img == depth ? " (depth target)" : "");
                        sampled_breaks_[k]++;
                    }
                    EndRendering();
                    Transition(*img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                }
                uint8_t swz[4];
                memcpy(swz, bt.texture.tex.swizzle, 4);
                if (IgnoresAlpha(img->nvn_format))
                    for (uint8_t& c : swz)
                        if (c == 5) c = 1;  // A -> ONE
                if (capture_active_) {
                    if (stage == 0 && slot == 0 && tex_desc_draw_ != drawn_) {
                        pass_tex_desc_.clear();
                        tex_desc_draw_ = drawn_;
                    }
                    char d[200];
                    const SamplerObj& so = bt.sampler;  // wrap s/t/r, min/mag filter: stretched or black surfaces
                    snprintf(d, sizeof(d), " [%s%u: fmt %d %dx%d @%llx%s%s%s wrap %d%d%d filter %d/%d]", stage ? "fs" : "vs",
                             slot, img->nvn_format, img->width, img->height, (unsigned long long)bt.texture.addr,
                             img->written ? " drawn" : "", img->uploaded ? " uploaded" : "", shadow ? " compare" : "",
                             so.wrap[0], so.wrap[1], so.wrap[2], so.min_filter, so.mag_filter);
                    if (tex_desc_draw_ != drawn_) {
                        pass_tex_desc_.clear();
                        tex_desc_draw_ = drawn_;
                    }
                    pass_tex_desc_ += d;
                    if (draw_images_draw_ != drawn_) {
                        draw_images_.clear();
                        draw_images_draw_ = drawn_;
                    }
                    draw_images_.push_back({int(stage), int(slot), img});
                }
                VkImageView view = SampledView(*img, info.texture_dim[slot], info.texture_array[slot], swz,
                                               bt.valid && !sharp_tex ? &bt.texture : nullptr);
                if (!view) {
                    char k[160];
                    snprintf(k, sizeof(k), "view: shader %s%d dim %d array %d | image type %d %dx%dx%d layers %d fmt %d",
                             stage ? "fs" : "vs", int(slot), int(info.texture_dim[slot]), int(info.texture_array[slot]),
                             int(img->type), img->width, img->height, img->depth, img->layers, img->nvn_format);
                    if (view_mismatch_logged_.size() < 16 && view_mismatch_logged_.insert(k).second)
                        LOGW(kTag, "texture view does not match the shader: %s (target %d, view layers %d, layer %d)", k,
                             bt.texture.tex.target, bt.texture.view_layers, bt.texture.layer);
                    // The game binds a placeholder of another dimension (a 16x16 black 2D texture where the shader
                    // samples a cube map); the hardware samples it anyway. A black stand-in of the right dimension
                    // keeps the draw (it was skipped: objects went missing).
                    img = Fallback(info.texture_dim[slot], info.texture_array[slot], true);
                    if (img && img->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                        EndRendering();
                        Transition(*img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                    }
                    view = img ? SampledView(*img, info.texture_dim[slot], info.texture_array[slot], swz, nullptr) : VK_NULL_HANDLE;
                    if (!view) return Skip("texture view does not match the shader");
                    view_standins_++;
                }
                if (plain) {
                    const bool filterable = Filterable(*img);
                    // Linear filtering asked for on a texture that cannot have it (issue #115: the sky's 32-bit float
                    // depth copy on Adreno, blocky with point sampling): the fragment shader blends the texels.
                    if (!filterable && stage == 1 && info.texture_dim[slot] == shader::TexDim::D2 && img->levels == 1 &&
                        (bt.sampler.mag_filter != 0 || !(bt.sampler.min_filter == 0 || bt.sampler.min_filter == 2 ||
                                                         bt.sampler.min_filter == 4)))
                        manual_filter |= 1u << slot;
                    tex_writes.push_back({uint32_t(stage), 32 + slot,
                                          {Sampler(bt.sampler, false, filterable), view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}});
                }
                if (shadow)
                    tex_writes.push_back({uint32_t(stage), 64 + slot,  // point-sampled: the shader filters (2x2 PCF)
                                          {Sampler(bt.sampler, true, info.texture_dim[slot] != shader::TexDim::D2 &&
                                                                         Filterable(*img)),
                                           view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}});
            }
        }
        if (manual_filter && st_.program[1]) {
            // The variant of the pixel shader that filters those slots itself: same resources, same layout.
            shader::TranslateOptions mopt = fopt;
            mopt.manual_filter_mask = manual_filter;
            Shader* mfs = GetShader(*st_.program[1], mopt);
            if (mfs->ok) {
                fs = mfs;
                if (manual_filter_logged_.insert(st_.program[1]->hash).second && manual_filter_logged_.size() <= 8)
                    LOGI(kTag, "pixel shader %016llx: texture slots %#x filtered in the shader (the GPU cannot filter "
                               "their format linearly)",
                         (unsigned long long)st_.program[1]->hash, manual_filter);
            }
        }

        // Storage images the fragment shader writes (SUST). Kept in GENERAL layout while bound.
        for (int stage = 0; stage < 2; stage++) {
            const shader::ShaderInfo& info = stage == 0 ? vs->info : fs->info;
            for (uint32_t slot = 0; slot < 8; slot++) {
                if (!(info.image_mask >> slot & 1)) continue;
                if (!features_.fragmentStoresAndAtomics || !features_.shaderStorageImageWriteWithoutFormat)
                    return Skip("storage image writes not supported by the GPU");
                const TexRef& ref = st_.images[stage][slot];
                Image* img = ref.valid ? GetImage(ref, false) : nullptr;
                if (!img) return Skip("storage image not bound");
                if (!(img->features & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) return Skip("storage image format not supported");
                if (!img->storage && !AddStorage(*img)) return Skip("storage image could not be re-created");
                bool conflict = false;
                for (Image* c : colors) conflict |= c == img;
                if (conflict || depth == img) {
                    // The game leaves the image bound as a colour target while the shader writes it directly
                    // (the shader has no colour outputs). Draw without attachments, sized like the image.
                    if (stage != 1 || fs->info.output_mask != 0) return Skip("storage image is also a render target");
                    colors.clear();
                    if (depth == img) depth = nullptr;
                    no_attachment_extent_ = {uint32_t(img->width), uint32_t(img->height)};
                }
                VkImageViewType type = info.image_dim[slot] == shader::TexDim::D3 ? VK_IMAGE_VIEW_TYPE_3D
                                       : info.image_dim[slot] == shader::TexDim::D1
                                           ? (info.image_array[slot] ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D)
                                           : (info.image_array[slot] ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D);
                const bool type_ok = (type == VK_IMAGE_VIEW_TYPE_3D) == (img->type == VK_IMAGE_TYPE_3D) &&
                                     (info.image_dim[slot] == shader::TexDim::D1) == (img->type == VK_IMAGE_TYPE_1D);
                if (!type_ok) return Skip("storage image dimension does not match the shader");
                if (img->layout != VK_IMAGE_LAYOUT_GENERAL || img->clear_pending) {
                    EndRendering();
                    Transition(*img, VK_IMAGE_LAYOUT_GENERAL);
                }
                img->written = true;
                NoteWritten(img);
                static const uint8_t kIdentity[4] = {2, 3, 4, 5};
                const uint32_t layers = info.image_array[slot] ? uint32_t(img->layers) : 1;
                VkImageView view = View(*img, type, 0, layers, 1, img->aspect, kIdentity);
                if (!view) return Skip("storage image view failed");
                tex_writes.push_back({uint32_t(stage), 96 + slot, {VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL}});
            }
        }
        Phase(2);
        // ---- uniform data ------------------------------------------------------------------------------------
        const bool dyn_stage[2] = {DynamicUniforms(vs->info), DynamicUniforms(fs->info)};
        std::vector<UboWrite>& ubo_writes = scratch_ubo_writes_;
        ubo_writes.clear();
        const VkDeviceSize ubo_align = std::max<VkDeviceSize>(16, props_.limits.minUniformBufferOffsetAlignment);
        for (int stage = 0; stage < 2; stage++) {
            const shader::ShaderInfo& info = stage == 0 ? vs->info : fs->info;
            if (!st_.program[stage]) continue;
            const ShaderCode& code = *st_.program[stage];
            for (uint32_t n = 0; n < 18; n++) {
                if (!(info.cbuf_mask >> n & 1)) continue;
                const uint8_t* src = nullptr;
                size_t size = 0;
                if (n == kCompilerConstants) {
                    ShaderConstants(code, &src, &size);
                } else if (n >= kCbufBase) {
                    const BufferRange& r = st_.uniforms[stage][n - kCbufBase];
                    size = size_t(std::min<uint64_t>(r.size, kMaxUniformRange));
                    // Only what the shader can read.
                    if (info.cbuf_bytes[n]) size = std::min<size_t>(size, info.cbuf_bytes[n]);
                    if (r.address && size && GuestRangeValid(r.address, size))
                        src = reinterpret_cast<const uint8_t*>(r.address);
                    else
                        size = 0;
                }
                VkDescriptorBufferInfo bi{stream_, zero_offset_, kMaxUniformRange};
                if (src && size) {
                    // Pad to 16 bytes from guest memory when possible (the shader reads whole vec4s).
                    size_t padded = (size + 15) & ~size_t(15);
                    if (padded != size && n != kCompilerConstants && GuestRangeValid(uint64_t(uintptr_t(src)), padded)) size = padded;
                    VkDeviceSize off;
                    // `exposure` setting: the tone-mapping pass's exposure constant (fs c3[56].z) is scaled. The
                    // data gets its own copy (cached uploads are shared between draws).
                    const float exposure = dsr::GetRuntime().config.exposure;
                    const bool scale_exposure = exposure != 1.0f && stage == 1 && n == 3 &&
                                                code.hash == kToneMapShaderHash && size >= 56 * 16 + 12;
                    if (scale_exposure) {
                        off = StreamAlloc(padded, ubo_align);
                        if (off != VK_WHOLE_SIZE) {
                            memset(stream_ptr_ + off, 0, padded);
                            memcpy(stream_ptr_ + off, src, size);
                            float e;
                            memcpy(&e, stream_ptr_ + off + 56 * 16 + 8, 4);
                            e *= exposure;
                            memcpy(stream_ptr_ + off + 56 * 16 + 8, &e, 4);
                        }
                    } else if (size == padded) {
                        off = UploadCached(src, size, ubo_align);
                    } else {
                        off = StreamAlloc(padded, ubo_align);
                        if (off != VK_WHOLE_SIZE) {
                            memset(stream_ptr_ + off, 0, padded);
                            memcpy(stream_ptr_ + off, src, size);
                        }
                    }
                    if (off != VK_WHOLE_SIZE) bi = {stream_, off, padded};
                } else {
                    MissingUniform(stage, n);
                }
                if (dyn_stage[stage]) {
                    // Fixed descriptor (whole range from 0); the offset goes in at bind time.
                    ubo_writes.push_back({uint32_t(stage), n, {stream_, 0, kMaxUniformRange}, true, uint32_t(bi.offset)});
                } else {
                    ubo_writes.push_back({uint32_t(stage), n, bi, false, 0});
                }
                if (capture_active_ && src && size && n >= kCbufBase) {
                    if (ubo_desc_draw_ != drawn_) {
                        pass_ubo_desc_.clear();
                        ubo_desc_draw_ = drawn_;
                    }
                    char d[64];
                    snprintf(d, sizeof(d), " %s c%u(%zu B):", stage ? "fs" : "vs", n, size);
                    pass_ubo_desc_ += d;
                    const size_t nf = std::min<size_t>(size / 4, 1024);  // all of it (brightness hunt)
                    for (size_t k = 0; k < nf; k++) {
                        float f;
                        memcpy(&f, src + k * 4, 4);
                        snprintf(d, sizeof(d), " %g", f);
                        pass_ubo_desc_ += d;
                    }
                }
            }
        }

        Phase(3);
        // ---- vertex + index data -------------------------------------------------------------------------------
        // Fast path: the game's own index and vertex buffers are uploaded as they are (each once per list) and
        // the GPU applies the base vertex. Needs u16/u32 indices (or none), a topology Vulkan has, and bound
        // vertex buffers of a reasonable size. Otherwise indices are scanned and rewritten (slow path).
        std::vector<uint32_t> expanded;  // converted index list (slow path)
        const uint64_t geo_resets_before = geo_resets_;
        VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        bool use_indices = false, fast = false;
        VkIndexType index_type = VK_INDEX_TYPE_UINT32;
        uint32_t index_count = 0, first_vertex = 0;
        int32_t vertex_offset = 0;
        VkDeviceSize vb_offsets[16] = {};
        VkBuffer vb_bufs[16] = {};
        VkDeviceSize index_off = 0;
        VkBuffer index_buf = stream_;
        {
            static const int8_t kTopology[14] = {
                VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, -1, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP,
                VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN,
                -1, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN,
                VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY,
                VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY};
            fast = p.mode >= 0 && p.mode < 14 && kTopology[p.mode] >= 0 && (p.index_type < 0 || p.index_type == 1 || p.index_type == 2);
            const uint32_t isz = p.index_type == 1 ? 2 : 4;
            if (fast && p.index_type >= 0 && !GuestRangeValid(p.index_address, size_t(p.count) * isz)) fast = false;
            // Vertex range the draw reads: from the (cached) index scan, or first..first+count.
            int64_t vmin = p.first, vmax = int64_t(p.first) + p.count - 1;
            if (fast && p.index_type >= 0) {
                uint32_t lo, hi;
                IndexRange(p.index_address, uint32_t(p.count), isz, &lo, &hi);
                vmin = int64_t(lo) + p.base_vertex;
                vmax = int64_t(hi) + p.base_vertex;
                if (vmin < 0 || vmax - vmin > (8 << 20)) fast = false;
            }
            for (const VkVertexInputBindingDescription& b : vin.bindings) {
                if (!fast) break;
                const BufferRange& r = st_.vertex_buffers[b.binding];
                const VertexStreamObj so = b.binding < st_.streams.size() ? st_.streams[b.binding] : VertexStreamObj{};
                const int64_t n = so.divisor ? (int64_t(p.instances) + so.divisor - 1) / so.divisor : vmax - vmin + 1;
                const uint64_t bytes = uint64_t(std::max<int64_t>(0, n - 1)) * b.stride + vin.extent[b.binding];
                if (!r.address || bytes > (64u << 20)) {
                    fast = false;
                    break;
                }
            }
            if (fast) {
                topology = VkPrimitiveTopology(kTopology[p.mode]);
                for (const VkVertexInputBindingDescription& b : vin.bindings) {
                    const BufferRange& r = st_.vertex_buffers[b.binding];
                    const VertexStreamObj so = b.binding < st_.streams.size() ? st_.streams[b.binding] : VertexStreamObj{};
                    const int64_t first = so.divisor ? p.base_instance : vmin;
                    const int64_t n = so.divisor ? (int64_t(p.instances) + so.divisor - 1) / so.divisor : vmax - vmin + 1;
                    const uint64_t start = uint64_t(first) * b.stride;
                    const uint64_t bytes = uint64_t(std::max<int64_t>(0, n - 1)) * b.stride + vin.extent[b.binding];
                    VkDeviceSize off;
                    if (start + bytes <= r.size && GuestRangeValid(r.address + start, size_t(bytes))) {
                        const uint8_t* src = reinterpret_cast<const uint8_t*>(r.address + start);
                        off = GeoCached(src, size_t(bytes));
                        vb_bufs[b.binding] = geo_buf_;
                        if (off == VK_WHOLE_SIZE) {
                            off = UploadCached(src, size_t(bytes), 16);
                            vb_bufs[b.binding] = stream_;
                        }
                    } else {
                        off = UploadPadded(r, start, bytes);
                        vb_bufs[b.binding] = stream_;
                    }
                    if (off == VK_WHOLE_SIZE) return Skip("vertex data too large");
                    // Instanced streams start at base_instance: the draw then uses firstInstance 0.
                    vb_offsets[b.binding] = off;
                }
                vertex_offset = int32_t(int64_t(p.base_vertex) - vmin);  // indexed: index + base - vmin
                first_vertex = uint32_t(int64_t(p.first) - vmin);        // non-indexed: 0
                if (p.index_type >= 0) {
                    use_indices = true;
                    index_type = p.index_type == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
                    index_count = uint32_t(p.count);
                    const uint8_t* isrc = reinterpret_cast<const uint8_t*>(p.index_address);
                    index_off = GeoCached(isrc, size_t(p.count) * isz);
                    index_buf = geo_buf_;
                    if (index_off == VK_WHOLE_SIZE) {
                        index_off = UploadCached(isrc, size_t(p.count) * isz, 4);
                        index_buf = stream_;
                    }
                    if (index_off == VK_WHOLE_SIZE) return Skip("index data too large");
                }
                fast_draws_++;
            }
        }
        if (!fast) {
            int topology_mode = p.mode;
            int64_t min_vertex = 0, max_vertex = 0;
            bool indexed = p.index_type >= 0;
            if (indexed) {
                const uint32_t isz = p.index_type == 0 ? 1 : p.index_type == 1 ? 2 : 4;
                if (!GuestRangeValid(p.index_address, size_t(p.count) * isz)) return Skip("index data outside known memory");
                const uint8_t* ib = reinterpret_cast<const uint8_t*>(p.index_address);
                expanded.resize(size_t(p.count));
                min_vertex = INT64_MAX;
                max_vertex = INT64_MIN;
                for (int i = 0; i < p.count; i++) {
                    uint32_t v = isz == 1 ? ib[i] : isz == 2 ? reinterpret_cast<const uint16_t*>(ib)[i]
                                                             : reinterpret_cast<const uint32_t*>(ib)[i];
                    expanded[size_t(i)] = v;
                    int64_t vv = int64_t(v) + p.base_vertex;
                    min_vertex = std::min(min_vertex, vv);
                    max_vertex = std::max(max_vertex, vv);
                }
                if (min_vertex < 0) return Skip("negative vertex index");
                for (uint32_t& v : expanded) v = uint32_t(int64_t(v) + p.base_vertex - min_vertex);
            } else {
                min_vertex = p.first;
                max_vertex = int64_t(p.first) + p.count - 1;
                expanded.resize(size_t(p.count));
                for (int i = 0; i < p.count; i++) expanded[size_t(i)] = uint32_t(i);
            }
            if (max_vertex - min_vertex > (8 << 20)) return Skip("vertex range too large");
            // Primitive conversions Vulkan lacks.
            use_indices = indexed;
            switch (topology_mode) {
                case 0: topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
                case 1: topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
                case 2: {  // line loop -> strip with the first vertex repeated
                    topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
                    expanded.push_back(expanded.front());
                    use_indices = true;
                    break;
                }
                case 3: topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; break;
                case 4: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
                case 5: case 8: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
                case 6: case 9: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; break;
                case 7: {  // quads -> triangles
                    topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
                    std::vector<uint32_t> tris;
                    for (size_t q = 0; q + 3 < expanded.size(); q += 4) {
                        const uint32_t* v = &expanded[q];
                        tris.insert(tris.end(), {v[0], v[1], v[2], v[0], v[2], v[3]});
                    }
                    expanded.swap(tris);
                    use_indices = true;
                    break;
                }
                case 10: topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY; break;
                case 11: topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY; break;
                case 12: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY; break;
                case 13: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY; break;
                default: return Skip("unsupported primitive type");
            }
            if (expanded.empty()) return;
            index_count = uint32_t(expanded.size());

            for (const VkVertexInputBindingDescription& b : vin.bindings) {
                const BufferRange& r = st_.vertex_buffers[b.binding];
                const VertexStreamObj so = b.binding < st_.streams.size() ? st_.streams[b.binding] : VertexStreamObj{};
                int64_t first = so.divisor ? p.base_instance : min_vertex;
                int64_t n = so.divisor ? (int64_t(p.instances) + so.divisor - 1) / so.divisor : max_vertex - min_vertex + 1;
                const uint64_t start = uint64_t(first) * b.stride;
                const uint64_t bytes = uint64_t(std::max<int64_t>(0, n - 1)) * b.stride + vin.extent[b.binding];
                if (!r.address) return Skip("vertex buffer not bound");
                VkDeviceSize off = start + bytes <= r.size && GuestRangeValid(r.address + start, size_t(bytes))
                                       ? UploadCached(reinterpret_cast<const uint8_t*>(r.address + start), size_t(bytes), 16)
                                       : UploadPadded(r, start, bytes);
                if (off == VK_WHOLE_SIZE) return Skip("vertex data too large");
                vb_offsets[b.binding] = off;
                vb_bufs[b.binding] = stream_;
            }
            if (use_indices) {
                index_off = StreamAlloc(expanded.size() * 4, 4);
                memcpy(stream_ptr_ + index_off, expanded.data(), expanded.size() * 4);
            }
        }
        // The geometry cache was emptied during this draw (a new command buffer, other offsets now stale): redo it.
        if (geo_resets_ != geo_resets_before) return Draw(p);
        Phase(4);
        // ---- pipeline ----------------------------------------------------------------------------------------
        VkExtent2D extent;
        // Formats the pipeline renders to (dynamic rendering).
        std::vector<VkFormat>& color_formats = scratch_color_formats_;
        color_formats.clear();
        for (size_t i = 0; i < colors.size(); i++) {
            Image* c = colors[i];
            VkFormat f = c ? c->vk_format : VK_FORMAT_UNDEFINED;
            if (c && i < st_.rts.size() && st_.rts[i].view_format) {  // rendered through a view of another format
                const VkFormat vf = ViewFormat(*c, st_.rts[i].view_format);
                if (vf != VK_FORMAT_UNDEFINED) f = vf;
            }
            color_formats.push_back(f);
        }
        VkFormat depth_format = depth ? depth->vk_format : VK_FORMAT_UNDEFINED;
        VkDescriptorSetLayout vsl = SetLayout(VK_SHADER_STAGE_VERTEX_BIT, vs->info);
        VkDescriptorSetLayout fsl = SetLayout(VK_SHADER_STAGE_FRAGMENT_BIT, fs->info);
        VkPipelineLayout layout = PipelineLayout(vsl, fsl);
        // `hole_test` 1/3 (diagnostic for the square holes): the smoke / fog / glow shaders draw without the depth
        // test, to tell a bad depth buffer from a bad depth texture.
        const bool saved_depth_test = st_.depth.depth_test;
        const auto saved_blend_enable = st_.color.blend_enable;
        const auto saved_mask = st_.channel.mask;
        if (shader_depth_test) st_.depth.depth_test = false;  // done in the fragment shader
        if (debug_fx) {
            st_.depth.depth_test = false;
            st_.color.blend_enable = 0;
            st_.channel.mask = 0xffffffffu;
        }
        // `hole_test` 2048: no depth test for any draw into a reduced-size target that tests without writing.
        if ((dsr::GetRuntime().config.hole_test & 2048) && depth && depth->width <= 640 && !st_.depth.depth_write)
            st_.depth.depth_test = false;
        if ((dsr::GetRuntime().config.hole_test & 1) && st_.program[1] &&
            (st_.program[1]->hash == 0x6f634579337b2b69ull || st_.program[1]->hash == 0x3fc1b1baa8114318ull))
            st_.depth.depth_test = false;
        VkPipeline pipeline = GetPipeline(vs, fs, vin, topology, color_formats, depth ? depth->nvn_format : 0,
                                          depth_format, layout);
        st_.depth.depth_test = saved_depth_test;
        st_.color.blend_enable = saved_blend_enable;
        st_.channel.mask = saved_mask;
        if (!pipeline && pipeline_pending_) pipeline = WaitForOneShot(colors, depth);
        if (!pipeline) {
            if (pipeline_pending_) return;  // compiling in the background: drawn once it is ready
            return Skip("pipeline creation failed");
        }

        Phase(5);
        // ---- queue the draw: the recorder thread builds its descriptor sets and records it --------------------
        LogOneShotDraw(p, colors, depth);
        first_draw_ = {&p, fs, modes, depth != nullptr, shader_depth_test};
        const bool rendering_ok = EnsureRendering(colors, depth, &extent);
        first_draw_ = {};
        if (!rendering_ok) return Skip("no render target");
        if (depth && fs->info.writes_depth && st_.depth.depth_write) depth->depth_exported = depth->fragdepth_written = true;
        DrawPacket d;
        d.pipeline = pipeline;
        d.layout = layout;
        d.set_layouts[0] = vsl;
        d.set_layouts[1] = fsl;
        // sharp_hud: viewport, scissor and HUD box worked out for the frame's own size, then scaled to the sharp image.
        const VkExtent2D dyn_extent = sharp_src ? VkExtent2D{uint32_t(sharp_rw_), uint32_t(sharp_rh_)} : extent;
        DynamicState(dyn_extent, modes, &d.dyn);
        // Other aspect ratios (aspect_ratio): the game lays its HUD and menus out for 1280x720 and stretches that
        // over the whole (wider or narrower) frame. Every draw made with that 1280x720 2D projection (several
        // shaders: quads, text, bars) goes into a centred 16:9 box instead: 1280x720 in the middle of wider frames,
        // the full width and 9/16 of it high on narrower ones, so the HUD keeps its shape and layout. Full-screen
        // quads (fades, dimming behind menus) still cover the whole frame.
        bool hud_boxed_now = false;
        marker_fix_ = false;
        if (hud_box_w_ && int(dyn_extent.height) == dsr::GetRuntime().config.render_height &&
            int(dyn_extent.width) == dsr::GetRuntime().config.render_width && HudBoxed(p, vin)) {
            hud_boxed_now = true;
            const int fh = int(dyn_extent.height);
            const float sx = float(hud_box_w_) / float(dyn_extent.width), sy = float(hud_box_h_) / float(fh);
            const float x0 = float((int(dyn_extent.width) - hud_box_w_) / 2), y0 = float((fh - hud_box_h_) / 2);
            d.dyn.vp.x = x0 + d.dyn.vp.x * sx;
            d.dyn.vp.width *= sx;
            d.dyn.vp.y = y0 + d.dyn.vp.y * sy;
            d.dyn.vp.height *= sy;
            // Clip rectangles (menu text windows) are in the game's 1280x720 layout units, like the vertices; one
            // covering the whole frame (0,0 and the frame size) is the default and becomes the whole box.
            VkRect2D& sc = d.dyn.sc;
            float l = x0, t = y0, r = x0 + float(hud_box_w_), b = y0 + float(hud_box_h_);
            if (st_.scissor_set && st_.scissor[2] > 0 && st_.scissor[3] > 0 &&
                !(st_.scissor[0] <= 0 && st_.scissor[1] <= 0 && st_.scissor[2] >= int(dyn_extent.width) &&
                  st_.scissor[3] >= int(dyn_extent.height))) {
                const float kx = float(hud_box_w_) / 1280.0f, ky = float(hud_box_h_) / 720.0f;
                l = std::max(l, x0 + float(st_.scissor[0]) * kx);
                t = std::max(t, y0 + float(st_.scissor[1]) * ky);
                // The game cuts its rectangles at the frame's edges (960 on a 4:3 frame, 540 high at a 0.75 render
                // scale), which in layout units are not the layout's edges: one ending there runs to them.
                const float right = st_.scissor[0] + st_.scissor[2] >= float(dyn_extent.width) - 0.5f
                                        ? 1280.0f : st_.scissor[0] + st_.scissor[2];
                const float bottom = st_.scissor[1] + st_.scissor[3] >= float(fh) - 0.5f
                                         ? 720.0f : st_.scissor[1] + st_.scissor[3];
                r = std::min(r, x0 + right * kx);
                b = std::min(b, y0 + bottom * ky);
            }
            const int il = int(std::floor(l)), it = int(std::floor(t)), ir = int(std::ceil(r)), ib = int(std::ceil(b));
            sc.offset = {il, it};
            sc.extent = {uint32_t(std::max(0, ir - il)), uint32_t(std::max(0, ib - it))};
            hud_draws_boxed_++;
        } else if (marker_fix_) {
            // A marker on the 3D world goes where the game puts it on the wide frame (its centre), at the HUD's own
            // scale: stretched with the frame it was 1680/1280 as wide (a wide lock-on icon, enemy bars and damage
            // numbers). The game's 2D projection maps layout x to vp.x + vp.width * x / 1280 (y likewise, flipped).
            VkViewport& vp = d.dyn.vp;
            const float kx = float(hud_box_w_) / 1280.0f, ky = float(hud_box_h_) / 720.0f;
            const float X = vp.x + vp.width * marker_ax_ / 1280.0f;
            const float Y = vp.y + vp.height - vp.height * marker_ay_ / 720.0f;
            const float w = kx * 1280.0f * (vp.width < 0 ? -1.0f : 1.0f);
            const float h = -ky * 720.0f * (vp.height < 0 ? 1.0f : -1.0f);
            vp.x = X - w * marker_ax_ / 1280.0f;
            vp.width = w;
            vp.y = Y - h + h * marker_ay_ / 720.0f;
            vp.height = h;
            markers_reshaped_++;
        }
        // The player's HUD layout (settings hud_pos_*, "Edit HUD" in the settings menu): the zone a HUD draw is in
        // moves and grows by its viewport and scissor, in the frame's own size (the sharp image scaling follows).
        if (dsr::hud::Active() && HudInWorld() && int(dyn_extent.height) >= dsr::GetRuntime().config.render_height &&
            int(dyn_extent.width) >= dsr::GetRuntime().config.render_width && (!hud_box_w_ || hud_boxed_now))
            HudLayoutApply(p, vin,
                           VkExtent2D{uint32_t(dsr::GetRuntime().config.render_width),
                                      uint32_t(dsr::GetRuntime().config.render_height)},
                           hud_boxed_now, &d.dyn);
        if (sharp_src) {
            const float kx = float(extent.width) / float(sharp_rw_), ky = float(extent.height) / float(sharp_rh_);
            d.dyn.vp.x *= kx;
            d.dyn.vp.width *= kx;
            d.dyn.vp.y *= ky;
            d.dyn.vp.height *= ky;
            VkRect2D& sc = d.dyn.sc;
            const int l = int(std::floor(float(sc.offset.x) * kx)), t = int(std::floor(float(sc.offset.y) * ky));
            const int r = std::min(int(extent.width), int(std::ceil(float(sc.offset.x + int(sc.extent.width)) * kx)));
            const int b = std::min(int(extent.height), int(std::ceil(float(sc.offset.y + int(sc.extent.height)) * ky)));
            sc.offset = {std::max(0, l), std::max(0, t)};
            sc.extent = {uint32_t(std::max(0, r - sc.offset.x)), uint32_t(std::max(0, b - sc.offset.y))};
        }
        d.push[0] = st_.alpha_ref;
        d.indexed = use_indices;
        d.index_buf = fast ? index_buf : stream_;
        d.index_off = index_off;
        d.index_type = fast ? index_type : VK_INDEX_TYPE_UINT32;
        d.count = use_indices ? index_count : uint32_t(p.count);
        d.first_vertex = fast ? first_vertex : 0;
        d.vertex_offset = fast ? vertex_offset : 0;
        d.instances = uint32_t(p.instances);
        // Instanced streams were uploaded from base_instance on, so the GPU must start at instance 0 (it read
        // them at twice the offset, past the uploaded data).
        bool instanced = false;
        for (const VkVertexInputBindingDescription& b : vin.bindings)
            instanced |= b.inputRate == VK_VERTEX_INPUT_RATE_INSTANCE;
        d.base_instance = instanced ? 0 : uint32_t(p.base_instance);
        if (occ_query && recording_) {
            Slot& osl = slots_[slot_];
            if (osl.occ && osl.occ_used < kOccQueries) {
                d.occ_pool = osl.occ;
                d.occ_q = osl.occ_used++;
                osl.occ_keys.push_back(occ_key);
                occ_queried_++;
            }
        }
        if (occ_query && d.occ_pool == VK_NULL_HANDLE) occ_state_[occ_key].veto = true;  // drawn without a query
        if (capture_active_ && query_pool_ && query_pass_.size() < kMaxQueries) {
            d.query = uint32_t(query_pass_.size());
            query_pass_.push_back(capture_pass_);
        }
        if (capture_active_ && capture_draws_logged_ < 1500) {
            capture_draws_logged_++;
            std::string desc;
            char b[320];
            snprintf(b, sizeof(b), "capture draw q%d (pass %u): vs %016llx, %s count %d, %d instances (base %d), base vertex %d, "
                     "first %d, viewport %g,%g %gx%g scissor %d,%d %ux%u on %ux%u | streams:", d.query == UINT32_MAX ? -1 : int(d.query),
                     capture_pass_, (unsigned long long)st_.program[0]->hash, p.index_type >= 0 ? "indexed" : "arrays",
                     p.count, p.instances, p.base_instance, p.base_vertex, p.first, d.dyn.vp.x, d.dyn.vp.y, d.dyn.vp.width,
                     d.dyn.vp.height, d.dyn.sc.offset.x, d.dyn.sc.offset.y, d.dyn.sc.extent.width, d.dyn.sc.extent.height,
                     extent.width, extent.height);
            desc = b;
            snprintf(b, sizeof(b), " | depth test %d write %d func %d%s", int(st_.depth.depth_test || shader_depth_test),
                     int(st_.depth.depth_write), int(st_.depth.depth_func), shader_depth_test ? " (in the shader)" : "");
            desc += b;
            for (const VkVertexInputBindingDescription& vb_ : vin.bindings) {
                const BufferRange& r = st_.vertex_buffers[vb_.binding];
                snprintf(b, sizeof(b), " s%u stride %u%s @%llx size %llu", vb_.binding, vb_.stride,
                         vb_.inputRate == VK_VERTEX_INPUT_RATE_INSTANCE ? " (instanced)" : "", (unsigned long long)r.address,
                         (unsigned long long)r.size);
                desc += b;
            }
            // HUD draws (the 1280x720 2D projection): where in the layout, which texture and which part of it (world
            // markers such as the lock-on icon and enemy health bars are told apart from the fixed HUD by these).
            {
                float sx, sy, x0, x1, y0, y1;
                if (Projection2D(&sx, &sy) && std::fabs(sx - 2.0f / 1280.0f) < 1e-6f &&
                    std::fabs(sy + 2.0f / 720.0f) < 1e-6f && DrawBounds(p, vin, &x0, &x1, &y0, &y1)) {
                    float u0 = 0, u1 = 0, v0 = 0, v1 = 0;
                    const bool uv = DrawBounds(p, vin, &u0, &u1, &v0, &v1, nullptr, 0, -1, 2);
                    BoundTexture bt = st_.textures[1][0];
                    if (!bt.valid) bt = HandleFromUniforms(1, 0);
                    LOGI(kTag, "capture hud q%d: %.0f..%.0f x %.0f..%.0f, uv %s%.3f..%.3f x %.3f..%.3f, texture %s @%llx "
                               "%dx%d fmt %d, colour blend %d",
                         d.query == UINT32_MAX ? -1 : int(d.query), x0, x1, y0, y1, uv ? "" : "(none) ", u0, u1, v0,
                         v1, bt.valid ? "" : "(none)", (unsigned long long)bt.texture.addr, bt.texture.tex.width,
                         bt.texture.tex.height, bt.texture.tex.format, int(st_.color.blend_enable & 1));
                }
            }
            desc += " | attribs:";
            for (const VkVertexInputAttributeDescription& a : vin.attributes) {
                snprintf(b, sizeof(b), " %u:s%u fmt %d +%u", a.location, a.binding, st_.attribs[a.location].format, a.offset);
                desc += b;
            }
            // Geometry dump (square holes in fog / smoke / glow): for the effect fragment shaders, the draw's index
            // data, the vertices it reads and the vertex shader's c3, so the vertex shader can be run offline on them.
            {
                const uint64_t fs_hash = st_.program[1] ? st_.program[1]->hash : 0;
                const bool effect = fs_hash == 0x6f634579337b2b69ull || fs_hash == 0x3fc1b1baa8114318ull;
                // Map geometry (stretched ground in 1.0.3): its vertex shaders, a few draws.
                const uint64_t vs_hash = st_.program[0] ? st_.program[0]->hash : 0;
                const bool map = (vs_hash == 0xbcef43496f5e76f0ull || vs_hash == 0xe45c8b7260213764ull ||
                                  vs_hash == 0x418df1fd521dac42ull) && map_geo_dumps_ < 8;
                const int isz = p.index_type == 0 ? 1 : p.index_type == 1 ? 2 : p.index_type == 2 ? 4 : 0;
                if (map && isz && p.count > 0 && p.count <= 65536) map_geo_dumps_++;
                if (((effect && extent.width <= 640) || map) && geo_dumps_ < 40 && isz && p.count > 0 &&
                    p.count <= (map ? 65536 : 16384) && p.index_address &&
                    GuestRangeValid(p.index_address, size_t(p.count) * isz) && !vin.bindings.empty()) {
                    geo_dumps_++;
                    const VkVertexInputBindingDescription& vb0 = vin.bindings[0];
                    const BufferRange& r = st_.vertex_buffers[vb0.binding];
                    const uint8_t* ip = reinterpret_cast<const uint8_t*>(p.index_address);
                    uint32_t lo = UINT32_MAX, hi = 0;
                    for (int k = 0; k < p.count; k++) {
                        uint32_t v = isz == 1 ? ip[k] : isz == 2 ? reinterpret_cast<const uint16_t*>(ip)[k]
                                                                  : reinterpret_cast<const uint32_t*>(ip)[k];
                        lo = std::min(lo, v);
                        hi = std::max(hi, v);
                    }
                    const uint64_t vstart = uint64_t(int64_t(lo) + p.base_vertex) * vb0.stride;
                    const uint64_t vbytes = uint64_t(hi - lo + 1) * vb0.stride;
                    const BufferRange& c3 = st_.uniforms[0][0];
                    LOGI(kTag, "capture geo q%d: mode %d, index size %d, count %d, base vertex %d, vertices %u..%u stride %u, "
                         "vs c3 %llu bytes", d.query == UINT32_MAX ? -1 : int(d.query), p.mode, isz, p.count, p.base_vertex,
                         lo, hi, vb0.stride, (unsigned long long)c3.size);
                    const auto dump = [&](const char* what, uint64_t addr, uint64_t bytes) {
                        if (!addr || bytes > (1u << 20) || !GuestRangeValid(addr, size_t(bytes))) {
                            LOGI(kTag, "capture geo q%d %s: unavailable", int(d.query), what);
                            return;
                        }
                        static const char* kB64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
                        const uint8_t* src = reinterpret_cast<const uint8_t*>(addr);
                        std::string out;
                        out.reserve(size_t(bytes) * 4 / 3 + 4);
                        for (uint64_t k = 0; k < bytes; k += 3) {
                            uint32_t v = uint32_t(src[k]) << 16;
                            if (k + 1 < bytes) v |= uint32_t(src[k + 1]) << 8;
                            if (k + 2 < bytes) v |= src[k + 2];
                            out += kB64[v >> 18 & 63];
                            out += kB64[v >> 12 & 63];
                            out += k + 1 < bytes ? kB64[v >> 6 & 63] : '=';
                            out += k + 2 < bytes ? kB64[v & 63] : '=';
                        }
                        for (size_t at = 0, part = 0; at < out.size(); at += 3000, part++)
                            LOGI(kTag, "capture geo q%d %s %zu: %s", int(d.query), what, part, out.substr(at, 3000).c_str());
                    };
                    dump("indices", p.index_address, uint64_t(p.count) * isz);
                    dump("vertices", r.address + vstart, vbytes);
                    dump("c3", c3.address, c3.size);
                }
            }
            desc += " | uniforms:";
            for (int stage = 0; stage < 2; stage++)
                for (int n = 0; n < 15; n++)
                    if (st_.uniforms[stage][n].address) {
                        snprintf(b, sizeof(b), " %s%d %llu", stage ? "fs" : "vs", n + int(kCbufBase),
                                 (unsigned long long)st_.uniforms[stage][n].size);
                        desc += b;
                    }
            LOGI(kTag, "%s", desc.c_str());
        }
        VbBind vb[16];
        for (const VkVertexInputBindingDescription& b : vin.bindings)
            vb[d.n_vb++] = {b.binding, vb_bufs[b.binding], vb_offsets[b.binding]};
        QueueDraw(d, vb, tex_writes, ubo_writes);
        // `hole_test` 8 (square holes): every draw into a reduced-size target gets a render pass of its own.
        if ((dsr::GetRuntime().config.hole_test & 8) && extent.width <= 640) EndRendering();
        if (capture_active_) {
            char d[320];
            snprintf(d, sizeof(d),
                     "vs %016llx | %zu colour targets | alpha test func %d ref %g | blend enable 0x%x | channel mask 0x%08x"
                     " | cull %d front %d | depth test %d write %d | stencil %d",
                     (unsigned long long)(st_.program[0] ? st_.program[0]->hash : 0), colors.size(), st_.color.alpha_func,
                     st_.alpha_ref, st_.color.blend_enable, st_.channel.mask, st_.polygon.cull, st_.polygon.front_face,
                     int(st_.depth.depth_test), int(st_.depth.depth_write), int(st_.depth.stencil_test));
            pass_state_desc_ = d;
            pass_state_desc_ += " | targets:";
            for (size_t i = 0; i < colors.size(); i++) {
                if (!colors[i]) {
                    pass_state_desc_ += " -";
                    continue;
                }
                char t[96];
                snprintf(t, sizeof(t), " %zu:%dx%d f%d @%llx", i, colors[i]->width, colors[i]->height,
                         colors[i]->nvn_format, (unsigned long long)colors[i]->addr);
                pass_state_desc_ += t;
            }
            if (depth) {
                char t[96];
                snprintf(t, sizeof(t), " depth:%dx%d f%d @%llx", depth->width, depth->height, depth->nvn_format,
                         (unsigned long long)depth->addr);
                pass_state_desc_ += t;
            }
        }
        // Diagnostics (darkness): the first few lit world draws of a capture (shadow map + cube map sampled)
        // log their textures and constants, and their sampled textures are captured.
        if (capture_active_ && world_draws_logged_ < 3 && fs->info.shadow_mask) {
            bool cube = false;
            for (int k = 0; k < 32; k++) cube |= fs->info.texture_dim[k] == shader::TexDim::Cube;
            if (cube) {
                world_draws_logged_++;
                LOGI(kTag, "capture world draw %d (pass %u): fs code @%llx vs code @%llx, textures:%s", world_draws_logged_,
                     capture_pass_, (unsigned long long)(st_.program[1] ? st_.program[1]->address : 0),
                     (unsigned long long)(st_.program[0] ? st_.program[0]->address : 0), pass_tex_desc_.c_str());
                for (size_t at = 0; at < pass_ubo_desc_.size(); at += 2800)
                    LOGI(kTag, "capture world draw %d constants%s:%s", world_draws_logged_, at ? " (cont.)" : "",
                         pass_ubo_desc_.substr(at, 2800).c_str());
                for (const DrawImage& di : draw_images_) {
                    if (draw_images_draw_ != drawn_ || di.stage != 1) continue;
                    Image& im = *di.img;
                    // Per layer, the mean of each channel of the game's own copy (deswizzled with our layout code):
                    // shows whether the data is there and whether our layer layout finds it.
                    std::string means;
                    const FormatInfo fi = GetFormatInfo(im.nvn_format);
                    const TextureLayout lay = ComputeLayout(im.tex);
                    if (fi.bytes_per_block == 4 && fi.block_w == 1 && !lay.levels.empty() && !IsDepthFormat(im.nvn_format) &&
                        GuestRangeValid(im.addr, lay.total)) {
                        const LevelLayout& l = lay.levels[0];
                        std::vector<uint8_t> lin(size_t(l.row_bytes) * size_t(l.rows) * size_t(std::max(1, l.depth)));
                        for (int layer = 0; layer < std::min(lay.layers, 6); layer++) {
                            const uint8_t* base = reinterpret_cast<const uint8_t*>(im.addr) + size_t(layer) * lay.layer_stride + l.offset;
                            if (lay.linear) memcpy(lin.data(), base, lin.size());
                            else DeswizzleLevel(lin.data(), base, l);
                            double m[4] = {0, 0, 0, 0};
                            for (size_t q = 0; q + 3 < lin.size(); q += 4)
                                for (int c = 0; c < 4; c++) m[c] += lin[q + c];
                            const double n = double(lin.size() / 4);
                            char b[96];
                            snprintf(b, sizeof(b), " [layer %d: %.1f %.1f %.1f %.1f]", layer, m[0] / n, m[1] / n, m[2] / n, m[3] / n);
                            means += b;
                        }
                    }
                    LOGI(kTag, "capture world draw %d texture fs%d: NVN format %d %dx%d target %d, %d layers (stride %zu), "
                               "%d levels -> item %zu; game memory means:%s",
                         world_draws_logged_, di.slot, im.nvn_format, im.width, im.height, im.target, im.layers,
                         lay.layer_stride, im.levels, capture_items_.size(), means.empty() ? " n/a" : means.c_str());
                    CaptureImage(im);
                }
            }
        }
        drawn_++;
        pass_draws_++;
        if (st_.program[1]) {
            pass_fs_hash_ = st_.program[1]->hash;
            pass_fs_addr_ = st_.program[1]->address;
        }
        if (st_.program[0]) pass_vs_addr_ = st_.program[0]->address;
        if (depth && st_.depth.depth_test && st_.depth.depth_write) depth_gen_++;
        if (drawn_ == 1) LOGI(kTag, "first draw recorded");
    }

    // ---- the recorder's half of a draw ---------------------------------------------------------------------
    struct VbBind {
        uint32_t binding;
        VkBuffer buf;
        VkDeviceSize off;
    };
    // A draw as queued: the packet, then its vertex bindings, texture writes and uniform writes.
    void QueueDraw(DrawPacket& d, const VbBind* vb, const std::vector<TexWrite>& tw, const std::vector<UboWrite>& uw) {
        d.n_tex = uint16_t(tw.size());
        d.n_ubo = uint16_t(uw.size());
        if (!Async()) {
            Drain();
            RecordDraw(d, vb, tw.data(), uw.data());
            return;
        }
        const size_t head = (sizeof(DrawPacket) + 15) & ~size_t(15);
        const size_t vb_bytes = sizeof(VbBind) * d.n_vb, tw_bytes = sizeof(TexWrite) * d.n_tex;
        uint8_t* p = RecAlloc(head + vb_bytes + tw_bytes + sizeof(UboWrite) * d.n_ubo, [](VulkanBackend* self, uint8_t* q) {
            const DrawPacket& d = *reinterpret_cast<const DrawPacket*>(q);
            const uint8_t* at = q + ((sizeof(DrawPacket) + 15) & ~size_t(15));
            const auto* vb = reinterpret_cast<const VbBind*>(at);
            const auto* tw = reinterpret_cast<const TexWrite*>(at + sizeof(VbBind) * d.n_vb);
            const auto* uw = reinterpret_cast<const UboWrite*>(at + sizeof(VbBind) * d.n_vb + sizeof(TexWrite) * d.n_tex);
            self->RecordDraw(d, vb, tw, uw);
        }, nullptr);
        memcpy(p, &d, sizeof(d));
        memcpy(p + head, vb, vb_bytes);
        memcpy(p + head + vb_bytes, tw.data(), tw_bytes);
        memcpy(p + head + vb_bytes + tw_bytes, uw.data(), sizeof(UboWrite) * d.n_ubo);
        MaybePublish();
    }
    // Transient descriptor sets; a full pool continues in another one (reset with the slot).
    bool AllocTransientSets(const VkDescriptorSetLayout layouts[2], VkDescriptorSet sets[2]) {
        VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dai.descriptorSetCount = 2;
        dai.pSetLayouts = layouts;
        for (int tries = 0; tries < 3; tries++) {
            dai.descriptorPool = desc_pool_;
            if (vkAllocateDescriptorSets(device_, &dai, sets) == VK_SUCCESS) return true;
            Slot& sl = slots_[rec_slot_];
            if (sl.extra_used >= sl.extra_pools.size()) {
                const VkDescriptorPool np = MakeDescriptorPool();
                if (!np) return false;
                sl.extra_pools.push_back(np);
                desc_pools_added_++;
            }
            desc_pool_ = sl.extra_pools[sl.extra_used++];
        }
        return false;
    }
    // Descriptor sets, bindings, dynamic state and the draw command (recorder thread, or inline).
    void RecordDraw(const DrawPacket& d, const VbBind* vb, const TexWrite* tex_writes, const UboWrite* ubo_writes) {
        const VkCommandBuffer cb = cmd_;
        VkDescriptorSet sets[2] = {};
        const VkDescriptorSetLayout* layouts = d.set_layouts;
        // Identical bindings (same layouts, buffers, offsets, images and samplers) reuse one pair of sets within
        // the list; the pool is reset with the list.
        Key64 dk;
        dk.Add(layouts[0]);
        dk.Add(layouts[1]);
        uint32_t dyn_offsets[36];
        uint32_t dyn_count = 0;
        bool persistable = true;
        for (uint32_t i = 0; i < d.n_ubo; i++) {
            const UboWrite& u = ubo_writes[i];
            dk.Add(u.set);
            dk.Add(u.binding);
            dk.Add(u.info);  // for dynamic ones: buffer, 0, range (the same for every draw of the list)
            if (u.dynamic && dyn_count < 36) dyn_offsets[dyn_count++] = u.dyn_offset;
            // Only sets whose uniform buffers all take dynamic offsets can outlive the list: a fixed offset
            // points at this list's data in the stream, which a later list overwrites.
            persistable &= u.dynamic;
        }
        for (uint32_t i = 0; i < d.n_tex; i++) {
            const TexWrite& t = tex_writes[i];
            dk.Add(t.set);
            dk.Add(t.binding);
            dk.Add(t.info.sampler);
            dk.Add(t.info.imageView);
            dk.Add(t.info.imageLayout);
        }
        const std::pair<VkDescriptorSet, VkDescriptorSet>* cached_sets = desc_cache_.Find(dk.h);
        if (!cached_sets) {
            if (const auto* ps = persist_cache_.Find(dk.h)) {
                cached_sets = &desc_cache_.Insert(dk.h, *ps);
                persist_hits_++;
            }
        }
        const bool reuse = cached_sets != nullptr;
        if (reuse) {
            sets[0] = cached_sets->first;
            sets[1] = cached_sets->second;
            desc_reused_++;
        } else {
            bool persistent = false;
            if (persist_pool_ && persistable && !persist_full_) {
                VkDescriptorSetAllocateInfo pai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                pai.descriptorPool = persist_pool_;
                pai.descriptorSetCount = 2;
                pai.pSetLayouts = layouts;
                if (vkAllocateDescriptorSets(device_, &pai, sets) == VK_SUCCESS)
                    persistent = true;
                else if (persist_cache_.size() > 64)
                    persist_full_ = true;  // emptied by the render thread after this list (the GPU must be idle)
            }
            if (!persistent && !AllocTransientSets(layouts, sets)) {
                skipped_desc_++;
                return;
            }
            VkWriteDescriptorSet writes[192];  // at most 36 uniform + 144 texture/image bindings
            uint32_t n = 0;
            for (uint32_t i = 0; i < d.n_ubo && n < 192; i++) {
                const UboWrite& u = ubo_writes[i];
                VkWriteDescriptorSet& w = writes[n++];
                w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w.dstSet = sets[u.set];
                w.dstBinding = u.binding;
                w.descriptorCount = 1;
                w.descriptorType = u.dynamic ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                w.pBufferInfo = &u.info;
            }
            for (uint32_t i = 0; i < d.n_tex && n < 192; i++) {
                const TexWrite& t = tex_writes[i];
                VkWriteDescriptorSet& w = writes[n++];
                w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w.dstSet = sets[t.set];
                w.dstBinding = t.binding;
                w.descriptorCount = 1;
                w.descriptorType = t.binding >= 96 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                w.pImageInfo = &t.info;
            }
            if (n) vkUpdateDescriptorSets(device_, n, writes, 0, nullptr);
            desc_cache_.Insert(dk.h, {sets[0], sets[1]});
            if (persistent) persist_cache_.Insert(dk.h, {sets[0], sets[1]});
        }

        if (d.pipeline != bound_pipeline_) {
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, d.pipeline);
            bound_pipeline_ = d.pipeline;
        }
        if (d.layout != bound_layout_ || sets[0] != bound_sets_[0] || sets[1] != bound_sets_[1] ||
            dyn_count != bound_dyn_count_ || memcmp(dyn_offsets, bound_dyn_, dyn_count * 4) != 0) {
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, d.layout, 0, 2, sets, dyn_count, dyn_offsets);
            if (d.layout != bound_layout_) push_valid_ = false;
            bound_layout_ = d.layout;
            bound_sets_[0] = sets[0];
            bound_sets_[1] = sets[1];
            bound_dyn_count_ = dyn_count;
            memcpy(bound_dyn_, dyn_offsets, dyn_count * 4);
        }
        for (uint32_t i = 0; i < d.n_vb; i++) {
            auto& bound = bound_vb_[vb[i].binding];
            if (bound.first == vb[i].buf && bound.second == vb[i].off) continue;
            vkCmdBindVertexBuffers(cb, vb[i].binding, 1, &vb[i].buf, &vb[i].off);
            bound = {vb[i].buf, vb[i].off};
        }
        if (!push_valid_ || memcmp(d.push, bound_push_, sizeof(d.push)) != 0) {
            vkCmdPushConstants(cb, d.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(d.push), d.push);
            memcpy(bound_push_, d.push, sizeof(d.push));
            push_valid_ = true;
        }
        ApplyDynamicState(d.dyn);
        if (d.query != UINT32_MAX) vkCmdBeginQuery(cb, query_pool_, d.query, 0);
        if (d.occ_pool) vkCmdBeginQuery(cb, d.occ_pool, d.occ_q, 0);
        if (d.indexed) {
            if (bound_ib_.first != d.index_buf || bound_ib_.second != d.index_off || bound_ib_type_ != d.index_type) {
                vkCmdBindIndexBuffer(cb, d.index_buf, d.index_off, d.index_type);
                bound_ib_ = {d.index_buf, d.index_off};
                bound_ib_type_ = d.index_type;
            }
            vkCmdDrawIndexed(cb, d.count, d.instances, 0, d.vertex_offset, d.base_instance);
        } else {
            vkCmdDraw(cb, d.count, d.instances, d.first_vertex, d.base_instance);
        }
        if (d.query != UINT32_MAX) vkCmdEndQuery(cb, query_pool_, d.query);
        if (d.occ_pool) vkCmdEndQuery(cb, d.occ_pool, d.occ_q);
    }

    // Viewport, scissor, blend constants and stencil values of the draw (render thread).
    void DynamicState(VkExtent2D extent, const DeviceModes& modes, DynState* out) {
        // Y direction. In NVN's upper-left origin mode (Direct3D style), clip-space +Y is the top of the target
        // (row 0); in Vulkan it is the bottom. A negative-height viewport makes the two agree, so images land in
        // memory the way the game expects, and front faces keep their winding as seen on screen. Without it,
        // every rasterised image is mirrored and every full-screen pass mirrors it again (the parity decides
        // what ends up upside down), and back-face culling is inverted.
        // In the OpenGL-style lower-left mode, row 0 is the bottom and clip +Y the highest row: as in Vulkan.
        const bool flip = modes.origin_mode == 1;
        float vx = 0, vy = 0, vw = float(extent.width), vh = float(extent.height);
        // A negative height (the game flipping Y itself) is kept: Vulkan accepts it the same way.
        if (st_.viewport_set && st_.viewport[2] > 0 && st_.viewport[3] != 0) {
            vx = st_.viewport[0];
            vy = st_.viewport[1];
            vw = st_.viewport[2];
            vh = st_.viewport[3];
        }
        // Logged while few have been seen (the game uses ~10, so a cap alone kept this running on every draw:
        // ~6% of the render thread formatting floats).
        if (st_.viewport_set && viewports_logged_ < 12 && list_counter_ < 2000) {
            uint64_t key;
            memcpy(&key, st_.viewport, 8);
            uint64_t k2;
            memcpy(&k2, st_.viewport + 2, 8);
            key ^= k2 * 0x9E3779B97F4A7C15ull;
            if (viewport_keys_.insert(key).second) {
                viewports_logged_++;
                LOGI(kTag, "viewport (%g, %g, %g, %g) on a %ux%u target", st_.viewport[0], st_.viewport[1], st_.viewport[2],
                     st_.viewport[3], extent.width, extent.height);
            }
        }
        VkViewport vp;
        vp.x = vx;
        vp.width = vw;
        if (flip) {
            vp.y = vy + vh;
            vp.height = -vh;
        } else {
            vp.y = vy;
            vp.height = vh;
        }
        vp.minDepth = std::clamp(st_.depth_range[0], 0.0f, 1.0f);
        vp.maxDepth = std::clamp(st_.depth_range[1], 0.0f, 1.0f);
        VkRect2D sc{{0, 0}, extent};
        if (st_.scissor_set && st_.scissor[2] > 0 && st_.scissor[3] > 0) {
            int x = int(st_.scissor[0]), y = int(st_.scissor[1]), w = int(st_.scissor[2]), h = int(st_.scissor[3]);
            x = std::max(0, x);
            y = std::max(0, y);
            w = std::max(0, std::min(w, int(extent.width) - x));
            h = std::max(0, std::min(h, int(extent.height) - y));
            sc = {{x, y}, {uint32_t(w), uint32_t(h)}};
        }
        out->vp = vp;
        out->sc = sc;
        memcpy(out->blend, st_.blend_color, sizeof(out->blend));
        const uint32_t stencil[6] = {st_.stencil_ref[0], st_.stencil_ref[1], st_.stencil_write[0], st_.stencil_write[1],
                                     st_.stencil_compare[0], st_.stencil_compare[1]};
        memcpy(out->stencil, stencil, sizeof(stencil));
        // Polygon offset: NVN (like OpenGL) offsets by factor * slope + units * r, as Vulkan's depth bias does.
        if (PolygonOffsetOn()) {
            out->bias[0] = st_.poly_offset[1];
            out->bias[1] = features_.depthBiasClamp ? st_.poly_offset[2] : 0.0f;
            out->bias[2] = st_.poly_offset[0];
        } else {
            out->bias[0] = out->bias[1] = out->bias[2] = 0.0f;
        }
    }
    // The polygon state enables the offset per polygon mode (NVN: point 1, line 2, fill 4).
    bool PolygonOffsetOn() const {
        const int mode = st_.polygon.mode;
        const int bit = mode == 0 ? 1 : mode == 1 ? 2 : 4;
        return (st_.polygon.offset_enables & bit) != 0;
    }
    // Dynamic state lasts for the whole command buffer: record only what changed since the last draw (recorder).
    void ApplyDynamicState(const DynState& s) {
        const VkCommandBuffer cb = cmd_;
        const bool all = !dyn_valid_;
        if (all || memcmp(&s.vp, &dyn_.vp, sizeof(s.vp)) != 0) vkCmdSetViewport(cb, 0, 1, &s.vp);
        if (all || memcmp(&s.sc, &dyn_.sc, sizeof(s.sc)) != 0) vkCmdSetScissor(cb, 0, 1, &s.sc);
        if (all || memcmp(s.blend, dyn_.blend, sizeof(dyn_.blend)) != 0) vkCmdSetBlendConstants(cb, s.blend);
        if (all || s.stencil[0] != dyn_.stencil[0]) vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_BIT, s.stencil[0]);
        if (all || s.stencil[1] != dyn_.stencil[1]) vkCmdSetStencilReference(cb, VK_STENCIL_FACE_BACK_BIT, s.stencil[1]);
        if (all || s.stencil[2] != dyn_.stencil[2]) vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_BIT, s.stencil[2]);
        if (all || s.stencil[3] != dyn_.stencil[3]) vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_BACK_BIT, s.stencil[3]);
        if (all || s.stencil[4] != dyn_.stencil[4]) vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_BIT, s.stencil[4]);
        if (all || s.stencil[5] != dyn_.stencil[5]) vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_BACK_BIT, s.stencil[5]);
        if (all || memcmp(s.bias, dyn_.bias, sizeof(s.bias)) != 0) vkCmdSetDepthBias(cb, s.bias[0], s.bias[1], s.bias[2]);
        dyn_ = s;
        dyn_valid_ = true;
    }

    int8_t vertex_format_ok_fast_[256] = {};  // 0 unknown, 1 yes, -1 no (Vulkan vertex formats are below 256)
    bool VertexFormatSupported(VkFormat f) {
        if (uint32_t(f) < 256 && vertex_format_ok_fast_[f]) return vertex_format_ok_fast_[f] > 0;
        if (uint32_t(f) < 256) {
            VkFormatProperties p;
            vkGetPhysicalDeviceFormatProperties(phys_, f, &p);
            const bool ok = p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT;
            if (!ok) LOGW(kTag, "vertex format %d not supported by this GPU", int(f));
            vertex_format_ok_fast_[f] = ok ? 1 : -1;
            return ok;
        }
        auto it = vertex_format_ok_.find(f);
        if (it != vertex_format_ok_.end()) return it->second;
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(phys_, f, &p);
        bool ok = p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT;
        if (!ok) LOGW(kTag, "vertex format %d not supported by this GPU", int(f));
        return vertex_format_ok_[f] = ok;
    }

    // Everything a pipeline is made from, copied so a worker thread can build it.
    struct PipelineJob {
        VkDevice device = VK_NULL_HANDLE;
        VkPipelineCache cache = VK_NULL_HANDLE;
        VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
        std::vector<VkVertexInputBindingDescription> bindings;
        std::vector<VkVertexInputAttributeDescription> attributes;
        VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        std::vector<VkPipelineColorBlendAttachmentState> blend;
        std::vector<VkFormat> color_formats;
        VkFormat depth_format = VK_FORMAT_UNDEFINED, stencil_format = VK_FORMAT_UNDEFINED;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkRenderPass render_pass = VK_NULL_HANDLE;  // set: no dynamic rendering (a compatible render pass)
        // Result.
        std::atomic<bool> done{false};
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkResult result = VK_SUCCESS;
        double ms = 0;
    };
    static void BuildPipeline(PipelineJob& j) {
        const auto t0 = std::chrono::steady_clock::now();
        VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                                     {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = j.vs;
        stages[0].pName = "main";
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = j.fs;
        stages[1].pName = "main";
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        vi.vertexBindingDescriptionCount = uint32_t(j.bindings.size());
        vi.pVertexBindingDescriptions = j.bindings.data();
        vi.vertexAttributeDescriptionCount = uint32_t(j.attributes.size());
        vi.pVertexAttributeDescriptions = j.attributes.data();
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = j.topology;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = 1;
        vp.scissorCount = 1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = uint32_t(j.blend.size());
        cb.pAttachments = j.blend.data();
        VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                                VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
                                VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_DEPTH_BIAS};
        VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = uint32_t(sizeof(dyn) / sizeof(dyn[0]));
        dy.pDynamicStates = dyn;
        VkPipelineRenderingCreateInfo rinfo{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        rinfo.colorAttachmentCount = uint32_t(j.color_formats.size());
        rinfo.pColorAttachmentFormats = j.color_formats.data();
        rinfo.depthAttachmentFormat = j.depth_format;
        rinfo.stencilAttachmentFormat = j.stencil_format;
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        ci.pNext = &rinfo;
        if (j.render_pass) {  // a render pass of the same formats (load / store operations do not matter)
            ci.pNext = nullptr;
            ci.renderPass = j.render_pass;
            ci.subpass = 0;
        }
        ci.stageCount = j.fs != VK_NULL_HANDLE ? 2 : 1;
        ci.pStages = stages;
        ci.pVertexInputState = &vi;
        ci.pInputAssemblyState = &ia;
        ci.pViewportState = &vp;
        ci.pRasterizationState = &j.rs;
        ci.pMultisampleState = &ms;
        ci.pDepthStencilState = &j.ds;
        ci.pColorBlendState = &cb;
        ci.pDynamicState = &dy;
        ci.layout = j.layout;
        j.result = vkCreateGraphicsPipelines(j.device, j.cache, 1, &ci, nullptr, &j.pipeline);
        if (j.result != VK_SUCCESS) j.pipeline = VK_NULL_HANDLE;
        j.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        j.done.store(true, std::memory_order_release);
    }

    // Background compilers: a few threads taking jobs in order.
    std::mutex compile_mutex_;
    std::condition_variable compile_cv_;
    std::deque<std::shared_ptr<PipelineJob>> compile_queue_;
    std::vector<std::thread> compilers_;
    std::unordered_map<uint64_t, std::pair<std::vector<uint32_t>, std::shared_ptr<PipelineJob>>> compiling_;
    uint64_t pipeline_waits_ = 0;  // draws skipped while their pipeline compiled (reported)
    bool pipeline_pending_ = false;  // the last GetPipeline returned null because it is still compiling
    uint64_t pending_key_ = 0;       // its key
    uint64_t one_shot_waits_ = 0;
    // A draw whose pipeline is still compiling is skipped (async_pipelines): fine for what is drawn every frame
    // (it appears a frame or two later), not for something drawn once into a texture the game keeps (the player's
    // face is drawn into its texture when a character loads: skipped, the texture kept garbage). A draw into a
    // target that was not drawn into in the last 2 lists waits for its pipeline.
    // Diagnostics (face texture): draws into small colour targets (up to 256x256) not drawn in the last 2 lists
    // are logged (the first 60 targets). (They were also written back to game memory after the list, for frame
    // captures. Those targets' memory is often reused for streamed textures: a write-back landing after that
    // overwrote textures of the new area. Only the 64x64 exposure targets are written back now.)
    std::unordered_set<uint64_t> one_shot_logged_;
    void LogOneShotDraw(const DrawParams& p, const std::vector<Image*>& colors, const Image* depth) {
        for (size_t i = 0; i < colors.size(); i++) {
            Image* c = colors[i];
            if (!c || c->attached_list + 2 >= list_counter_ || size_t(c->width) * c->height > 256 * 256) continue;
            if (one_shot_logged_.size() >= 60 || !one_shot_logged_.insert(c->addr ^ list_counter_ << 40).second) continue;
            const uint64_t vsh = st_.program[0] ? st_.program[0]->hash : 0, fsh = st_.program[1] ? st_.program[1]->hash : 0;
            LOGI(kTag, "draw into a texture not drawn recently: rt%zu fmt %d %dx%d @%llx (%s) | vs %016llx fs %016llx | "
                 "%s count %u, %u instances | blend %u mask %08x | depth %s, test %d write %d | %d targets",
                 i, c->nvn_format, c->width, c->height, (unsigned long long)c->addr, c->written ? "drawn before" : "new",
                 (unsigned long long)vsh, (unsigned long long)fsh, p.index_type >= 0 ? "indexed" : "arrays", p.count,
                 p.instances, st_.color.blend_enable, st_.channel.mask, depth ? "yes" : "no", st_.depth.depth_test,
                 st_.depth.depth_write, st_.num_rt);
        }
    }
    VkPipeline WaitForOneShot(const std::vector<Image*>& colors, const Image* depth) {
        bool one_shot = false;
        for (const Image* c : colors)
            if (c && c->attached_list + 2 < list_counter_) one_shot = true;
        if (colors.empty() && depth && depth->attached_list + 2 < list_counter_) one_shot = true;
        if (!one_shot) return VK_NULL_HANDLE;
        auto it = compiling_.find(pending_key_);
        if (it == compiling_.end()) return VK_NULL_HANDLE;
        const std::shared_ptr<PipelineJob> job = it->second.second;
        while (!job->done.load(std::memory_order_acquire)) std::this_thread::sleep_for(std::chrono::microseconds(200));
        one_shot_waits_++;
        pipeline_pending_ = false;
        return FinishCompile(pending_key_, it->second);
    }
    void StartCompilers() {
        if (!compilers_.empty()) return;
        // 2 threads up to 7 cores, 3 on 8-9, 4 on 10+: phones with many slow cores build new scenery's
        // pipelines sooner (the draws waiting for them are skipped meanwhile).
        const int hw = dsr::platform::UsableCpus();
        const int count = std::clamp(hw / 2 - 1, 2, 4);
        LOGI(kTag, "%d pipeline compiler threads (%d CPUs)", count, hw);
        for (int i = 0; i < count; i++)
            compilers_.emplace_back([this] {
                // Every CPU: created by a thread kept on the fast cores, they inherited its pin and, at low
                // priority, got almost no time there while the slow cores idled (Helio G80: pipelines took
                // seconds).
                dsr::platform::UseAllCores();
                // Below the render threads: new pipelines are built in the background and must not take CPU
                // time from the frame being drawn (camera turns into new scenery stuttered).
                setpriority(PRIO_PROCESS, 0, 8);
                for (;;) {
                    std::shared_ptr<PipelineJob> j;
                    std::shared_ptr<XlateJob> x;
                    {
                        std::unique_lock<std::mutex> lk(compile_mutex_);
                        compile_cv_.wait(lk, [&] {
                            return !compile_queue_.empty() || !xlate_queue_.empty() || quit_.load();
                        });
                        // Translations first: the pipelines that need them come after.
                        if (!xlate_queue_.empty()) {
                            x = std::move(xlate_queue_.front());
                            xlate_queue_.pop_front();
                        } else if (!compile_queue_.empty()) {
                            j = std::move(compile_queue_.front());
                            compile_queue_.pop_front();
                        } else {
                            return;  // Abandon
                        }
                    }
                    if (x) RunXlate(*x);
                    else BuildPipeline(*j);
                }
            });
        for (auto& t : compilers_) t.detach();
    }
    // Takes a finished background compile into the caches. VK_NULL_HANDLE while it is still running.
    VkPipeline FinishCompile(uint64_t h, std::pair<std::vector<uint32_t>, std::shared_ptr<PipelineJob>>& e) {
        PipelineJob& j = *e.second;
        if (!j.done.load(std::memory_order_acquire)) return VK_NULL_HANDLE;
        compile_ms_ += j.ms;
        if (j.result != VK_SUCCESS) LogOnce("pipeline", "vkCreateGraphicsPipelines failed: %d", j.result);
        const VkPipeline p = j.pipeline;
        pipelines_[e.first] = p;
        if (p) pipelines_fast_.Insert(h, p);
        compiling_.erase(h);
        return p;
    }

    VkPipeline GetPipeline(Shader* vs, Shader* fs, const VertexInput& vin, VkPrimitiveTopology topology,
                           const std::vector<VkFormat>& color_formats, int depth_nvn_format, VkFormat depth_format,
                           VkPipelineLayout layout) {
        // Key: everything that shapes the pipeline. Hashed first (no allocation); the full key only on a miss.
        Key64 fk;
        fk.Add(vs->module);
        fk.Add(fs->module);
        fk.Add(vin.bindings.data(), vin.bindings.size() * sizeof(VkVertexInputBindingDescription));
        fk.Add(uint32_t(0xFFFF));
        fk.Add(vin.attributes.data(), vin.attributes.size() * sizeof(VkVertexInputAttributeDescription));
        fk.Add(topology);
        fk.Add(color_formats.data(), color_formats.size() * sizeof(VkFormat));
        fk.Add(depth_format);
        fk.Add(&st_.polygon, sizeof(st_.polygon));
        fk.Add(&st_.depth, sizeof(st_.depth));
        fk.Add(&st_.color, sizeof(st_.color));
        fk.Add(&st_.channel, sizeof(st_.channel));
        for (size_t i = 0; i < color_formats.size(); i++) fk.Add(&st_.blend[i], sizeof(BlendStateObj));
        fk.Add(layout);
        pipeline_pending_ = false;
        if (const VkPipeline* fast = pipelines_fast_.Find(fk.h)) return *fast;
        auto running = compiling_.find(fk.h);
        if (running != compiling_.end()) {
            VkPipeline p = FinishCompile(fk.h, running->second);
            pipeline_pending_ = !p;
            if (!p) {
                pipeline_waits_++;
                pending_key_ = fk.h;
            }
            return p;
        }
        std::vector<uint32_t> key;
        auto add = [&](const void* p, size_t n) {
            const size_t at = key.size();
            key.resize(at + (n + 3) / 4, 0);
            memcpy(&key[at], p, n);
        };
        uint64_t mods[2] = {reinterpret_cast<uint64_t>(vs->module), reinterpret_cast<uint64_t>(fs->module)};
        add(mods, sizeof(mods));
        add(vin.bindings.data(), vin.bindings.size() * sizeof(VkVertexInputBindingDescription));
        key.push_back(0xFFFF);
        add(vin.attributes.data(), vin.attributes.size() * sizeof(VkVertexInputAttributeDescription));
        key.push_back(uint32_t(topology));
        add(color_formats.data(), color_formats.size() * sizeof(VkFormat));
        key.push_back(uint32_t(depth_format));
        add(&st_.polygon, sizeof(st_.polygon));
        add(&st_.depth, sizeof(st_.depth));
        add(&st_.color, sizeof(st_.color));
        add(&st_.channel, sizeof(st_.channel));
        for (size_t i = 0; i < color_formats.size(); i++) add(&st_.blend[i], sizeof(BlendStateObj));
        auto it = pipelines_.find(key);
        if (it != pipelines_.end()) {
            pipelines_fast_.Insert(fk.h, it->second);
            return it->second;
        }

        auto job = std::make_shared<PipelineJob>();
        PipelineJob& j = *job;
        j.device = device_;
        j.cache = pipeline_cache_;
        j.vs = vs->module;
        j.fs = fs->module;
        const bool has_fragment = fs->module != VK_NULL_HANDLE;
        j.bindings = vin.bindings;
        j.attributes = vin.attributes;
        j.topology = topology;
        VkPipelineRasterizationStateCreateInfo& rs = j.rs;
        rs.polygonMode = (st_.polygon.mode == 0 && features_.fillModeNonSolid) ? VK_POLYGON_MODE_POINT
                         : (st_.polygon.mode == 1 && features_.fillModeNonSolid) ? VK_POLYGON_MODE_LINE
                                                                                 : VK_POLYGON_MODE_FILL;
        rs.cullMode = st_.polygon.cull == 1 ? VK_CULL_MODE_FRONT_BIT
                      : st_.polygon.cull == 2 ? VK_CULL_MODE_BACK_BIT
                      : st_.polygon.cull == 3 ? VK_CULL_MODE_FRONT_AND_BACK
                                              : VK_CULL_MODE_NONE;
        rs.frontFace = st_.polygon.front_face == 0 ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rs.lineWidth = 1.0f;
        rs.depthBiasEnable = PolygonOffsetOn() ? VK_TRUE : VK_FALSE;  // values: dynamic state
        VkPipelineDepthStencilStateCreateInfo& ds = j.ds;
        const bool has_depth = depth_format != VK_FORMAT_UNDEFINED && HasDepth(depth_nvn_format);
        const bool has_stencil = depth_format != VK_FORMAT_UNDEFINED && HasStencil(depth_nvn_format);
        ds.depthTestEnable = has_depth && st_.depth.depth_test;
        ds.depthWriteEnable = has_depth && st_.depth.depth_test && st_.depth.depth_write;
        ds.depthCompareOp = CompareOp(st_.depth.depth_func);
        ds.stencilTestEnable = has_stencil && st_.depth.stencil_test;
        for (int face = 0; face < 2; face++) {
            VkStencilOpState& so = face ? ds.back : ds.front;
            so.failOp = StencilOp(st_.depth.stencil_fail[face]);
            so.passOp = StencilOp(st_.depth.depth_pass[face]);
            so.depthFailOp = StencilOp(st_.depth.depth_fail[face]);
            so.compareOp = CompareOp(st_.depth.stencil_func[face]);
            so.compareMask = 0xFF;
            so.writeMask = 0xFF;
        }
        j.blend.resize(color_formats.size());
        for (size_t i = 0; i < j.blend.size(); i++) {
            VkPipelineColorBlendAttachmentState& b = j.blend[i];
            const BlendStateObj& bs = st_.blend[features_.independentBlend ? i : 0];
            b.blendEnable = (st_.color.blend_enable >> (features_.independentBlend ? i : 0)) & 1;
            b.srcColorBlendFactor = BlendFactor(bs.src_rgb);
            b.dstColorBlendFactor = BlendFactor(bs.dst_rgb);
            b.colorBlendOp = BlendOp(bs.eq_rgb);
            b.srcAlphaBlendFactor = BlendFactor(bs.src_a);
            b.dstAlphaBlendFactor = BlendFactor(bs.dst_a);
            b.alphaBlendOp = BlendOp(bs.eq_a);
            b.colorWriteMask = has_fragment ? ((st_.channel.mask >> (4 * i)) & 0xF) : 0;
        }
        j.color_formats = color_formats;
        j.depth_format = has_depth ? depth_format : VK_FORMAT_UNDEFINED;
        j.stencil_format = has_stencil ? depth_format : VK_FORMAT_UNDEFINED;
        if (rp_fallback_) j.render_pass = CompatRenderPass(j.color_formats, j.depth_format, j.stencil_format);
        j.layout = layout;
        new_pipelines_++;
        // pvr_safe: the first pipelines named before the driver builds them (a driver crash names the last one).
        if (dsr::GetRuntime().config.pvr_safe && ++pvr_logged_ <= 16)
            LOGI(kTag, "pvr_safe: building pipeline %d: vs %016llx fs %016llx, %zu bindings, %zu attributes, "
                 "%zu targets (first format %d), depth format %d, topology %d, %s",
                 pvr_logged_, (unsigned long long)(st_.program[0] ? st_.program[0]->hash : 0),
                 (unsigned long long)(st_.program[1] ? st_.program[1]->hash : 0), j.bindings.size(), j.attributes.size(),
                 j.color_formats.size(), j.color_formats.empty() ? 0 : int(j.color_formats[0]), int(j.depth_format),
                 int(j.topology), j.render_pass ? "render pass object" : "dynamic rendering");

        VkPipeline pipeline = VK_NULL_HANDLE;
        if (dsr::GetRuntime().config.async_pipelines) {
            // Compile in the background. A pipeline the driver has cached comes back within a few ms: wait that
            // long, so it is used this frame. A genuinely new one skips its draws until ready (no frame hitch).
            StartCompilers();
            {
                std::lock_guard<std::mutex> lk(compile_mutex_);
                compile_queue_.push_back(job);
            }
            compile_cv_.notify_one();
            auto& entry = compiling_[fk.h];
            entry = {std::move(key), job};
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(2500);
            while (!job->done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            pipeline = FinishCompile(fk.h, entry);
            if (!pipeline) {
                pipeline_waits_++;
                pipeline_pending_ = true;
                pending_key_ = fk.h;
                return VK_NULL_HANDLE;
            }
        } else {
            BuildPipeline(j);
            compile_ms_ += j.ms;
            pipeline = j.pipeline;
            if (j.result != VK_SUCCESS) LogOnce("pipeline", "vkCreateGraphicsPipelines failed: %d", j.result);
            pipelines_[key] = pipeline;
            if (pipeline) pipelines_fast_.Insert(fk.h, pipeline);
        }
        if (pipeline && pipelines_.size() <= 8)
            LOGI(kTag, "pipeline %zu: %zu attributes, %zu targets, depth format %d, topology %d, blend %s",
                 pipelines_.size(), vin.attributes.size(), color_formats.size(), int(depth_format), int(topology),
                 (st_.color.blend_enable & 1) ? "on" : "off");
        return pipeline;
    }

    // c[1]: the literal constants NVN's compiler stored with the shader. The control section header gives
    // its size (word 5) and the constants' size (word 11); the constants sit at the end of the section.
    void ShaderConstants(const ShaderCode& code, const uint8_t** data, size_t* size) {
        *data = code.constants.empty() ? nullptr : code.constants.data();
        *size = code.constants.size();
    }

    // Smallest and largest index of an index buffer. Scanned once and remembered across frames: index
    // buffers are almost always static. The key includes a sparse checksum so a rewritten buffer is rescanned.
    void IndexRange(uint64_t addr, uint32_t count, uint32_t isz, uint32_t* lo, uint32_t* hi) {
        const uint8_t* ib = reinterpret_cast<const uint8_t*>(addr);
        auto at = [&](uint32_t i) -> uint32_t {
            return isz == 2 ? reinterpret_cast<const uint16_t*>(ib)[i] : reinterpret_cast<const uint32_t*>(ib)[i];
        };
        uint64_t key = (addr * 0x9E3779B97F4A7C15ull) ^ (uint64_t(count) << 32) ^ isz;
        // Within one list (one token: memory the list draws from does not change while it runs) the same index
        // buffer is drawn several times (depth, shadow and colour passes): its range is taken from the first time,
        // without sampling the buffer again.
        const uint64_t memo_key = key;
        if (const IndexMemo* m = index_memo_.Find(memo_key); m && m->token == geo_token_) {
            *lo = m->lo;
            *hi = m->hi;
            return;
        }
        const uint32_t step = std::max<uint32_t>(1, count / 16);
        for (uint32_t i = 0; i < count; i += step) key = (key ^ at(i)) * 0x100000001B3ull;
        key = (key ^ at(count - 1)) * 0x100000001B3ull;
        if (const std::pair<uint32_t, uint32_t>* r = index_ranges_.Find(key)) {
            *lo = r->first;
            *hi = r->second;
            if (index_memo_.size() > 100000) index_memo_.Clear();
            index_memo_.Insert(memo_key, {r->first, r->second, geo_token_});
            return;
        }
        uint32_t mn = UINT32_MAX, mx = 0;
        for (uint32_t i = 0; i < count; i++) {
            const uint32_t v = at(i);
            mn = std::min(mn, v);
            mx = std::max(mx, v);
        }
        if (index_ranges_.size() > 200000) index_ranges_.Clear();
        index_ranges_.Insert(key, {mn, mx});
        if (index_memo_.size() > 100000) index_memo_.Clear();
        index_memo_.Insert(memo_key, {mn, mx, geo_token_});
        *lo = mn;
        *hi = mx;
    }

    // Copies guest data into the stream once per list: the same range bound by several draws (UBOs reused
    // across passes, a mesh drawn into depth, shadow and color) is uploaded once. Guest memory only changes
    // during a list through UpdateUniform, which clears the cache.
    // ---- geometry cache: vertex and index data kept on the GPU across frames -------------------------------
    // Most geometry (the level, characters) never changes after loading, yet was copied into the stream every
    // frame (~30 MB a frame in Undead Burg). Ranges now live in one persistent buffer and are copied again only
    // when their content changed: small ranges (where per-frame data like particles and UI lives) are hashed in
    // full, large ones at 256 spots plus both ends. The buffer is a ring of segments (GeoAlloc): copies go into
    // the current one; when it is full the next one is taken, and the one after that is emptied ahead of time (its
    // copies are forgotten: what is still drawn is copied again into the current segment as it is used, a little at
    // a time). It is reused once the GPU has finished every submission that could still read it, which is long
    // done by then. (It used to be emptied all at once when full: a wait for the GPU and every mesh of the area
    // copied again in the next frames.)
    VkDeviceSize geo_size_ = 192ull << 20;  // settings geo_cache_mb (read when the cache is created)
    VkBuffer geo_buf_ = VK_NULL_HANDLE;
    VkDeviceMemory geo_mem_ = VK_NULL_HANDLE;
    uint8_t* geo_ptr_ = nullptr;
    VkDeviceSize geo_off_ = 0;
    bool geo_failed_ = false;
    struct GeoEntry {
        uint64_t hash;
        VkDeviceSize off;
        uint32_t changes;  // content changes seen; from 2 on the range is streamed instead (volatile)
        uint64_t next_check_list;  // unused (checks every list)
        uint32_t interval;
        uint64_t checked_list = 0;  // content verified in this list already: memory a list draws from cannot change
                                    // while the list runs, so later draws of the same range skip the hash
        const uint8_t* src = nullptr;  // the range (for hashing ahead)
        size_t size = 0;
        // Write tracking (geo_watch, hle/os/write_watch.h): the epoch the range's pages were protected at (0 = not
        // watched), the hash of its partial first / last pages (never protected), and how many lists in a row
        // its hash came out the same.
        uint64_t watch = 0;
        uint64_t edge_hash = 0;
        uint32_t stable = 0;
        uint32_t seg_gen = 0;  // the generation of its segment it was copied in (older: emptied since, see GeoAlloc)
        bool stale = false;    // the full check (GeoCheckTick) found its copy differing: copied again on its next use
    };
    static constexpr int kGeoMaxSegs = 16;
    int geo_segs_ = 8;
    VkDeviceSize geo_seg_size_ = 16ull << 20;
    int geo_cur_seg_ = 0;
    VkDeviceSize geo_seg_off_ = 0;
    uint32_t geo_seg_gen_[kGeoMaxSegs] = {};
    uint64_t geo_seg_free_after_[kGeoMaxSegs] = {};  // submission after whose completion the segment may be rewritten
    uint64_t geo_drains_ = 0, geo_drain_waits_ = 0, geo_compactions_ = 0;
    size_t geo_live_after_thin_ = 0;
    bool GeoLive(const GeoEntry& e) const {
        return e.changes >= 2 || e.seg_gen == geo_seg_gen_[std::min<int>(int(e.off / geo_seg_size_), geo_segs_ - 1)];
    }
    // Space for `need` bytes (a multiple of 64), or VK_WHOLE_SIZE (larger than a segment: streamed). Sets *stalled
    // when it had to submit and wait for the GPU (the draw is then redone: see Draw).
    VkDeviceSize GeoAlloc(VkDeviceSize need, bool* stalled) {
        if (need > geo_seg_size_) return VK_WHOLE_SIZE;
        if (geo_seg_off_ + need > geo_seg_size_) {
            const int next = (geo_cur_seg_ + 1) % geo_segs_;
            if (geo_seg_free_after_[next] > completed_seq_) {
                // Rare (copies filling a segment and a half within one list): the GPU must be done with it first.
                if (geo_seg_free_after_[next] > submit_seq_) Flush();
                WaitGpuIdle();
                geo_drain_waits_++;
                *stalled = true;
            }
            geo_cur_seg_ = next;
            geo_seg_off_ = 0;
            // Emptied ahead: the segment after the next one. Its copies are no longer handed out from now on; the
            // commands recorded so far that use them are in the next submission at the latest.
            const int d = (geo_cur_seg_ + 2) % geo_segs_;
            geo_seg_gen_[d]++;
            geo_seg_free_after_[d] = submit_seq_ + 1;
            geo_drains_++;
            // Forgotten copies stay in the table until they are looked up again: thinned out now and then.
            // Only once it has grown well past what was live last time: a rebuild of a big table costs the render
            // thread several ms (done at every segment switch, it made the frames uneven).
            if (geo_.size() > std::max<size_t>(65536, geo_live_after_thin_ * 3)) {
                geo_.Retain([this](const GeoEntry& e) { return GeoLive(e); });
                geo_live_after_thin_ = geo_.size();
                geo_compactions_++;
            }
        }
        const VkDeviceSize off = VkDeviceSize(geo_cur_seg_) * geo_seg_size_ + geo_seg_off_;
        geo_seg_off_ += need;
        return off;
    }
    // Hash of the parts of a range the write tracking does not protect (its partial first and last pages).
    static uint64_t EdgeHash(const uint8_t* src, size_t size) {
        os::WatchEdge e[2];
        int n = 0;
        os::WatchEdges(src, size, e, &n);
        uint64_t h = 0x84222325cbf29ce4ull;
        for (int i = 0; i < n; i++) h = (h ^ GeoHash(src + e[i].off, e[i].len)) * 0x100000001B3ull;
        return h;
    }
    uint64_t watch_hits_ = 0, watch_hit_bytes_ = 0, watch_armed_ = 0, watch_lost_ = 0, geo_hashed_bytes_ = 0;
    std::atomic<uint64_t> prehash_bytes_{0};
    // Hashing ahead: at the start of a list, the ranges the previous list used (almost all of them are used
    // again) are hashed on worker threads while the render thread works; GeoCached takes a finished result
    // instead of hashing on the render thread (content hashing was ~15% of the render thread).
    struct PrehashJob {
        uint64_t key;
        const uint8_t* src;
        size_t size;
        uint64_t hash;
        std::atomic<bool> done{false};
    };
    std::unique_ptr<PrehashJob[]> prehash_jobs_;
    size_t prehash_capacity_ = 0;
    std::atomic<size_t> prehash_count_{0};
    FlatMap<size_t> prehash_index_;
    std::atomic<size_t> prehash_next_{0};
    std::atomic<int> prehash_active_{0};  // workers inside the job loop
    uint64_t prehash_generation_ = 0;     // under prehash_mutex_
    std::mutex prehash_mutex_;
    std::condition_variable prehash_cv_;
    bool prehash_started_ = false;
    std::vector<uint64_t> geo_used_prev_, geo_used_now_;
    uint64_t prehash_used_ = 0, prehash_inline_ = 0, stat_lists_ = 0;
    static constexpr size_t kNoMoreJobs = SIZE_MAX / 2;
    void PrehashWorker() {
        dsr::profiler::RegisterCurrentThread("dsr-prehash");
        uint64_t seen = 0;
        for (;;) {
            {
                std::unique_lock<std::mutex> lk(prehash_mutex_);
                prehash_cv_.wait(lk, [&] { return prehash_generation_ != seen || quit_.load(); });
                if (quit_.load()) return;  // Abandon
                seen = prehash_generation_;
            }
            prehash_active_.fetch_add(1);
            for (;;) {
                const size_t i = prehash_next_.fetch_add(1);
                if (i >= prehash_count_.load()) break;
                PrehashJob& j = prehash_jobs_[i];
                j.hash = GuestRangeValid(uint64_t(uintptr_t(j.src)), j.size) ? GeoHash(j.src, j.size) : 0;
                prehash_bytes_.fetch_add(j.size, std::memory_order_relaxed);
                prehash_total_.fetch_add(j.size, std::memory_order_relaxed);
                j.done.store(true, std::memory_order_release);
            }
            prehash_active_.fetch_sub(1);
        }
    }
    // At the start of a list (render thread): queue the ranges the previous list used.
    void StartPrehash() {
        if (!prehash_started_) {
            prehash_started_ = true;
            // Light helpers (cpu_scaling): one worker on the efficiency cores; the render thread hashes what it has not
            // done in time itself.
            const int hw = dsr::platform::UsableCpus();
            const bool light = dsr::platform::LightHelpers();
            const int n = light ? 1 : hw >= 6 ? 3 : hw >= 4 ? 2 : 1;
            for (int i = 0; i < n; i++)
                std::thread([this, light] {
                    if (light) dsr::platform::UseSlowCores();
                    PrehashWorker();
                }).detach();
        }
        // Stop the previous generation: no new jobs are taken, and the ones being hashed finish.
        prehash_next_.store(kNoMoreJobs);
        while (prehash_active_.load() != 0) std::this_thread::yield();
        geo_used_prev_.swap(geo_used_now_);
        geo_used_now_.clear();
        prehash_index_.Clear();
        const size_t n = geo_used_prev_.size();
        if (n > prehash_capacity_) {
            prehash_jobs_.reset(new PrehashJob[n * 2]);
            prehash_capacity_ = n * 2;
        }
        size_t count = 0;
        for (uint64_t key : geo_used_prev_) {
            const GeoEntry* e = geo_.Find(key);
            if (!e || e->changes >= 2 || !e->src) continue;
            PrehashJob& j = prehash_jobs_[count];
            j.key = key;
            j.src = e->src;
            j.size = e->size;
            j.done.store(false, std::memory_order_relaxed);
            prehash_index_.Insert(key, count);
            count++;
        }
        prehash_count_.store(count);
        prehash_next_.store(0);
        {
            std::lock_guard<std::mutex> lk(prehash_mutex_);
            prehash_generation_++;
        }
        prehash_cv_.notify_all();
    }
    FlatMap<GeoEntry> geo_;
    // Geometry content is checked once per token: a new token with each list, and whenever the list itself
    // writes game memory (buffer-to-buffer copies, inline buffer updates). Draws after such a write in the same
    // list used the copy checked before it: stale particle quads (holes in smoke and dust). Hashes made ahead
    // by the workers (list start) are not used after such a write either.
    uint64_t geo_token_ = 1, geo_token_list_ = 1;
    uint64_t list_b2b_copies_ = 0, list_updates_ = 0;
    uintptr_t geo_lo_ = UINTPTR_MAX, geo_hi_ = 0;  // span of the geometry checked under the current token
    void MemoryWrittenInList(uint64_t addr, uint64_t size) {
        stream_cache_.Clear();
        index_memo_.Clear();
        if (addr < geo_hi_ && addr + size > geo_lo_) {
            geo_token_++;
            geo_lo_ = UINTPTR_MAX;
            geo_hi_ = 0;
            geo_rechecks_++;
        }
    }
    uint64_t geo_rechecks_ = 0;
    uint64_t geo_hits_ = 0, geo_misses_ = 0, geo_bytes_ = 0, geo_resets_ = 0, geo_volatile_ = 0;

    bool EnsureGeo() {
        if (geo_buf_) return true;
        if (geo_failed_) return false;
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        geo_size_ = VkDeviceSize(std::clamp(dsr::GetRuntime().config.geo_cache_mb, 32, 512)) << 20;
        bi.size = geo_size_;
        bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
        VkMemoryRequirements req;
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        void* p = nullptr;
        if (vkCreateBuffer(device_, &bi, nullptr, &geo_buf_) != VK_SUCCESS) goto fail;
        vkGetBufferMemoryRequirements(device_, geo_buf_, &req);
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = StagingMemory(req.memoryTypeBits);
        if (vkAllocateMemory(device_, &ai, nullptr, &geo_mem_) != VK_SUCCESS) goto fail;
        vkBindBufferMemory(device_, geo_buf_, geo_mem_, 0);
        if (vkMapMemory(device_, geo_mem_, 0, geo_size_, 0, &p) != VK_SUCCESS) goto fail;
        geo_ptr_ = static_cast<uint8_t*>(p);
        // 16 MB segments (the largest range the cache takes; 6 to 16 of them): two are always being emptied or about
        // to be, and with 4 of 24 MB on a 96 MB cache (OnePlus 6T) that was half the cache: twice the copying.
        geo_segs_ = int(std::clamp<VkDeviceSize>(geo_size_ / (16ull << 20), 6, kGeoMaxSegs));
        geo_seg_size_ = (geo_size_ / VkDeviceSize(geo_segs_)) & ~VkDeviceSize(63);
        LOGI(kTag, "geometry cache: %llu MB (%d segments of %llu MB, emptied one at a time)",
             (unsigned long long)(geo_size_ >> 20), geo_segs_, (unsigned long long)(geo_seg_size_ >> 20));
        return true;
    fail:
        LOGW(kTag, "geometry cache unavailable: vertex data is streamed every frame");
        if (geo_buf_) vkDestroyBuffer(device_, geo_buf_, nullptr);
        if (geo_mem_) vkFreeMemory(device_, geo_mem_, nullptr);
        geo_buf_ = VK_NULL_HANDLE;
        geo_mem_ = VK_NULL_HANDLE;
        geo_failed_ = true;
        return false;
    }
    // Full checks of the large ranges (issue #85: map geometry missing up close until a restart, Realme X50).
    // Ranges over kGeoFullHashMax are hashed from samples (both ends and 256 points): a new mesh streamed into part
    // of a large buffer the game already draws from can fall between the samples, and its old copy is then drawn on.
    // Write tracking (geo_watch) catches writes to watched ranges, but not before a range is armed nor on pages
    // written too often to protect. A helper thread compares one large range at a time byte for byte with its copy
    // (every 250 ms, round robin); a copy that differs while the samples still match is copied again on its next use,
    // and counted and logged ("changed between its samples").
    static constexpr size_t kGeoFullHashMax = 512u << 10;
    std::vector<uint64_t> geo_large_;
    std::unordered_set<uint64_t> geo_large_set_;
    size_t geo_large_next_ = 0;
    struct GeoCheckJob {
        uint64_t key = 0, hash = 0;
        const uint8_t* src = nullptr;
        size_t size = 0;
        VkDeviceSize off = 0;
        uint32_t seg_gen = 0;
        bool watched = false;
        int result = 0;  // 0 same, 1 changed and the sampled hash notices, 2 changed between the samples, 3 skipped
    };
    GeoCheckJob geo_check_job_;
    std::atomic<int> geo_check_state_{0};  // 0 idle, 1 queued, 2 running, 3 result ready
    std::mutex geo_check_mutex_;
    std::condition_variable geo_check_cv_;
    bool geo_check_started_ = false;
    std::chrono::steady_clock::time_point geo_check_last_{};
    uint64_t geo_checks_ = 0, geo_check_bytes_ = 0, geo_check_missed_ = 0, geo_check_noticed_ = 0;
    uint64_t geo_check_missed_total_ = 0;
    void GeoCheckWorker() {
        dsr::profiler::RegisterCurrentThread("dsr-geocheck");
        if (dsr::platform::LightHelpers()) dsr::platform::UseSlowCores();
        for (;;) {
            {
                std::unique_lock<std::mutex> lk(geo_check_mutex_);
                geo_check_cv_.wait(lk, [&] { return geo_check_state_.load() == 1 || quit_.load(); });
                if (quit_.load()) return;  // Abandon
                geo_check_state_.store(2, std::memory_order_release);
            }
            GeoCheckJob& j = geo_check_job_;
            if (!geo_ptr_ || !GuestRangeValid(uint64_t(uintptr_t(j.src)), j.size)) {
                j.result = 3;
            } else if (memcmp(j.src, geo_ptr_ + j.off, j.size) == 0) {
                j.result = 0;
            } else {
                j.result = GeoHash(j.src, j.size) == j.hash ? 2 : 1;
            }
            geo_check_state_.store(3, std::memory_order_release);
        }
    }
    // Render thread, at the start of a list: takes a finished check's result, queues the next one.
    void GeoCheckTick() {
        if (!geo_ptr_ || geo_large_.empty()) return;
        int st = geo_check_state_.load(std::memory_order_acquire);
        if (st == 3) {
            const GeoCheckJob& j = geo_check_job_;
            GeoEntry* it = geo_.Find(j.key);
            // Still the copy that was compared (not copied again nor its segment emptied since).
            if (j.result != 3 && it && it->off == j.off && it->seg_gen == j.seg_gen && it->src == j.src &&
                GeoLive(*it)) {
                geo_checks_++;
                geo_check_bytes_ += j.size;
                if (j.result == 1) geo_check_noticed_++;
                if (j.result == 2) {
                    it->stale = true;
                    geo_check_missed_++;
                    if (geo_check_missed_total_++ < 12)
                        LOGW(kTag, "geometry range @%p (%.2f MB%s) changed between its samples: its copy was out of date "
                                   "(drawn as it was: missing or wrong geometry); copied again",
                             static_cast<const void*>(j.src), j.size / 1048576.0,
                             j.watched ? ", watched for writes" : "");
                }
            }
            geo_check_state_.store(0, std::memory_order_release);
            st = 0;
        }
        if (st != 0) return;
        const auto now = std::chrono::steady_clock::now();
        if (now - geo_check_last_ < std::chrono::milliseconds(250)) return;
        geo_check_last_ = now;
        for (int tries = 0; tries < 16 && !geo_large_.empty(); tries++) {
            const size_t i = geo_large_next_++ % geo_large_.size();
            const uint64_t key = geo_large_[i];
            const GeoEntry* e = geo_.Find(key);
            if (!e) {  // gone from the table: dropped from the list
                geo_large_set_.erase(key);
                geo_large_[i] = geo_large_.back();
                geo_large_.pop_back();
                continue;
            }
            if (e->changes >= 2 || !e->src || e->stale || !GeoLive(*e)) continue;
            GeoCheckJob& j = geo_check_job_;
            j.key = key;
            j.hash = e->hash;
            j.src = e->src;
            j.size = e->size;
            j.off = e->off;
            j.seg_gen = e->seg_gen;
            j.watched = e->watch != 0;
            j.result = 0;
            if (!geo_check_started_) {
                geo_check_started_ = true;
                std::thread([this] { GeoCheckWorker(); }).detach();
            }
            {
                std::lock_guard<std::mutex> lk(geo_check_mutex_);
                geo_check_state_.store(1, std::memory_order_release);
            }
            geo_check_cv_.notify_one();
            return;
        }
    }
    static uint64_t GeoHash(const uint8_t* p, size_t n) {
        constexpr uint64_t K = 0x9E3779B97F4A7C15ull;
        auto mix = [](uint64_t h, uint64_t v) { return (h ^ v) * K; };
        uint64_t h = 0xcbf29ce484222325ull ^ n;
        uint64_t v;
        // Up to 512 KB: the whole range, four independent lanes (a single chain is latency bound). Per-frame
        // geometry (particles, effects) lives in ranges like these; sampling them missed partial rewrites and
        // left stale particle quads on screen (flickering squares). Most of this runs on the hash workers.
        if (n <= kGeoFullHashMax) {
            uint64_t a = h, b = h + 1, c = h + 2, d = h + 3;
            size_t i = 0;
            for (; i + 32 <= n; i += 32) {
                uint64_t w[4];
                memcpy(w, p + i, 32);
                a = (a ^ w[0]) * K;
                b = (b ^ w[1]) * K;
                c = (c ^ w[2]) * K;
                d = (d ^ w[3]) * K;
            }
            for (; i + 8 <= n; i += 8) {
                memcpy(&v, p + i, 8);
                a = mix(a, v);
            }
            for (; i < n; i++) b = mix(b, p[i]);
            return mix(mix(mix(a, b >> 1 | b << 63), c >> 2 | c << 62), d >> 3 | d << 61);
        }
        for (size_t i = 0; i < 64; i += 8) {  // both ends
            memcpy(&v, p + i, 8);
            h = mix(h, v);
            memcpy(&v, p + n - 64 + i, 8);
            h = mix(h, v);
        }
        const size_t step = (n - 8) / 256;
        for (size_t k = 0; k < 256; k++) {
            memcpy(&v, p + k * step, 8);
            h = mix(h, v);
        }
        return h;
    }
    // Offset of the range in geo_buf_ (content checked), or VK_WHOLE_SIZE if it cannot be cached.
    VkDeviceSize GeoCached(const uint8_t* src, size_t size) {
        if (size == 0 || size > (16u << 20) || !EnsureGeo()) return VK_WHOLE_SIZE;
        const uint64_t key = (uint64_t(reinterpret_cast<uintptr_t>(src)) * 0x9E3779B97F4A7C15ull) ^ uint64_t(size);
        GeoEntry* it = geo_.Find(key);
        if (it && it->changes >= 2) {
            geo_volatile_++;
            return VK_WHOLE_SIZE;  // rewritten every frame or so: streamed with the list
        }
        // Its copy was in a segment emptied since: copied again below (as unchanged: not counted as a change).
        const bool evicted = it && (!GeoLive(*it) || it->stale);
        if (evicted) {
            it->watch = 0;
            it->checked_list = 0;
        }
        if (it && it->checked_list == geo_token_) {
            geo_hits_++;
            return it->off;
        }
        // Watched (geo_watch): no write reached its protected pages since it was armed, and its unprotected edges
        // hash the same: unchanged without hashing it (nor hashing it ahead next list).
        if (it && it->watch) {
            if (os::WatchClean(src, size, it->watch) && EdgeHash(src, size) == it->edge_hash) {
                geo_hits_++;
                watch_hits_++;
                watch_hit_bytes_ += size;
                it->checked_list = geo_token_;
                geo_lo_ = std::min(geo_lo_, reinterpret_cast<uintptr_t>(src));
                geo_hi_ = std::max(geo_hi_, reinterpret_cast<uintptr_t>(src) + size);
                return it->off;
            }
            it->watch = 0;  // written (or released): checked by its hash below
            it->stable = 0;
            watch_lost_++;
        }
        geo_used_now_.push_back(key);
        geo_lo_ = std::min(geo_lo_, reinterpret_cast<uintptr_t>(src));
        geo_hi_ = std::max(geo_hi_, reinterpret_cast<uintptr_t>(src) + size);
        // Checked every list: skipping checks for ranges that had been stable showed other geometry (memory the
        // game reused for another mesh of the same size) for a few frames: flickering textures. The hash usually
        // comes from a worker thread (hashed at the start of the list).
        uint64_t h;
        const size_t* pre = prehash_index_.Find(key);
        if (pre && geo_token_ == geo_token_list_ && prehash_jobs_[*pre].done.load(std::memory_order_acquire) &&
            prehash_jobs_[*pre].src == src) {
            h = prehash_jobs_[*pre].hash;
            prehash_used_++;
        } else {
            const auto h0 = std::chrono::steady_clock::now();
            h = GeoHash(src, size);
            lw_.hash_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - h0).count();
            lw_.hash_bytes += size;
            geo_hashed_bytes_ += size;
            prehash_inline_++;
        }
        // The same three lists in a row: watched from now on. Its pages are protected first and the range hashed
        // once more after (a write landing while they were being protected is not seen by the fault handler).
        if (it && !evicted && it->hash == h && ++it->stable >= 3 && size >= 8192 && os::WatchEnabled()) {
            const uint64_t epoch = os::WatchArm(src, size);
            it->stable = 0;  // not armed (too small for whole pages, pages written too often): tried again later
            if (epoch) {
                const auto h0 = std::chrono::steady_clock::now();
                h = GeoHash(src, size);
                lw_.hash_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - h0).count();
                lw_.hash_bytes += size;
                geo_hashed_bytes_ += size;
                if (h == it->hash) {
                    it->watch = epoch;
                    it->edge_hash = EdgeHash(src, size);
                    watch_armed_++;
                }
            }
        }
        if (it && !evicted && it->hash == h) {
            geo_hits_++;
            it->checked_list = geo_token_;
            it->interval = std::min<uint32_t>(it->interval * 2, 8);
            it->next_check_list = list_counter_ + it->interval;
            return it->off;
        }
        const uint32_t changes = !it ? 0 : evicted && it->hash == h ? it->changes : it->changes + 1;
        if (changes >= 2) {
            it->changes = changes;
            geo_volatile_++;
            return VK_WHOLE_SIZE;
        }
        const VkDeviceSize need = (size + 63) & ~VkDeviceSize(63);
        bool stalled = false;
        const VkDeviceSize off = GeoAlloc(need, &stalled);
        it = nullptr;  // the table may have been rebuilt
        if (off == VK_WHOLE_SIZE) return VK_WHOLE_SIZE;
        if (stalled) {
            geo_resets_++;  // a submission and a wait: the draw is redone (Draw)
            InvalidateBoundState();
        }
        geo_off_ = off + need;
        {
            MsTimer tm(lw_.copy_ms);
            CopyOut(geo_ptr_ + off, src, size);
        }
        lw_.copy_bytes += size;
        geo_misses_++;
        geo_bytes_ += size;
        // A changed range gets new space (the old copy may still be read by frames in flight).
        GeoEntry e{h, off, changes, list_counter_ + 1, 1, geo_token_, src, size};
        e.seg_gen = geo_seg_gen_[geo_cur_seg_];
        geo_.Insert(key, e);
        if (size > kGeoFullHashMax && geo_large_.size() < 16384 && geo_large_set_.insert(key).second)
            geo_large_.push_back(key);
        return off;
    }

    // Vertex data read past the end of the bound buffer (or of known memory): the part inside is copied and the
    // rest is zeros, as the hardware's out-of-range vertex fetches return. (Such draws were skipped: whole
    // batches of particles went missing, leaving see-through squares in smoke and dust.)
    int map_geo_dumps_ = 0;  // per capture
    uint64_t padded_fetches_ = 0;
    int padded_logged_ = 0;
    VkDeviceSize UploadPadded(const BufferRange& r, uint64_t start, uint64_t bytes) {
        padded_fetches_++;
        if (bytes > kStreamSize / 4) return VK_WHOLE_SIZE;
        const bool in_memory = GuestRangeValid(r.address + start, size_t(bytes));
        if (padded_logged_ < 12) {
            padded_logged_++;
            LOGI(kTag, "vertex fetch past the bound buffer: buffer @%llx size %llu, reading %llu bytes from %llu (%s)",
                 (unsigned long long)r.address, (unsigned long long)r.size, (unsigned long long)bytes,
                 (unsigned long long)start, in_memory ? "inside game memory: read as is" : "outside known memory: zeros");
        }
        // The data is there (the fog wall's tiles drew grey with zeros): the bound size understates the buffer.
        if (in_memory) return UploadCached(reinterpret_cast<const uint8_t*>(r.address + start), size_t(bytes), 16);
        if (StreamRemaining() < bytes + 1024) Flush();
        const VkDeviceSize off = StreamAlloc(bytes, 16);
        if (off == VK_WHOLE_SIZE) return off;
        uint8_t* dst = stream_ptr_ + off;
        uint64_t avail = start < r.size ? std::min<uint64_t>(bytes, r.size - start) : 0;
        // Only memory inside a known pool is read: shrink to what is valid (page granularity is enough).
        while (avail && !GuestRangeValid(r.address + start, size_t(avail))) avail = avail > 4096 ? avail - 4096 : 0;
        if (avail) memcpy(dst, reinterpret_cast<const void*>(r.address + start), size_t(avail));
        memset(dst + avail, 0, size_t(bytes - avail));
        return off;
    }
    // ---- copies done on a worker thread ----------------------------------------------------------------------
    // A draw's uniform and vertex data is copied from game memory into the stream / geometry cache. The render
    // thread finds the place (cache lookups, allocation, flush decisions) and hands the copying to a worker; the
    // recorder waits for the copies of a slot before it submits the slot. Game memory must not change before the
    // worker has copied it: the render thread waits for the worker before it writes game memory itself (in-list
    // buffer copies and updates) and at the end of each list, after which the game may reuse the memory (its syncs
    // signal). (Copying on the recorder itself made that end-of-list wait cover the recorder's whole backlog.)
    struct PendingCopy {
        uint8_t* dst;
        const uint8_t* src;
        size_t size;
    };
    std::vector<PendingCopy> pending_copies_;  // render thread: this draw's
    bool defer_copies_ = false;                // inside Draw, recorder running
    uint64_t deferred_bytes_ = 0, deferred_copies_ = 0;
    std::mutex copy_mutex_;
    std::condition_variable copy_cv_;
    std::deque<std::vector<PendingCopy>> copy_queue_;  // under copy_mutex_
    std::vector<std::vector<PendingCopy>> copy_free_;  // spent batches (their capacity is reused)
    uint64_t copy_batches_queued_ = 0;                 // render thread
    std::atomic<uint64_t> copy_batches_done_{0};
    bool copy_started_ = false;
    void CopyWorker() {
        pthread_setname_np(pthread_self(), "dsr-copy");
        dsr::platform::PreferFastCores("copy thread");
        for (;;) {
            std::vector<PendingCopy> batch;
            {
                std::unique_lock<std::mutex> lk(copy_mutex_);
                copy_cv_.wait(lk, [&] { return !copy_queue_.empty() || quit_.load(); });
                if (copy_queue_.empty()) return;  // Abandon
                batch.swap(copy_queue_.front());
                copy_queue_.pop_front();
            }
            for (const PendingCopy& c : batch) memcpy(c.dst, c.src, c.size);
            batch.clear();
            {
                std::lock_guard<std::mutex> lk(copy_mutex_);
                copy_free_.push_back(std::move(batch));
            }
            copy_batches_done_.fetch_add(1, std::memory_order_release);
        }
    }
    void CopyOut(uint8_t* dst, const uint8_t* src, size_t size) {
        if (defer_copies_ && size >= 64) {
            pending_copies_.push_back({dst, src, size});
            deferred_bytes_ += size;
            deferred_copies_++;
            // Handed over in batches: one per draw (a lock and a thread wake-up each) cost the render thread more
            // than the copies. Copies kept back are handed over before any submission, wait or game-memory write.
            if (pending_copies_.size() >= 256) EmitCopyBatch();
        } else {
            memcpy(dst, src, size);
        }
    }
    void EmitPendingCopies() {
        FinishUploads();  // texture data of this slot's uploads (every caller is before a submission or a write)
        EmitCopyBatch();
    }
    void EmitCopyBatch() {
        if (pending_copies_.empty()) return;
        if (!Async()) {
            for (const PendingCopy& c : pending_copies_) memcpy(c.dst, c.src, c.size);
            pending_copies_.clear();
            return;
        }
        if (!copy_started_) {
            copy_started_ = true;
            std::thread([this] { CopyWorker(); }).detach();
        }
        std::vector<PendingCopy> batch;
        {
            std::lock_guard<std::mutex> lk(copy_mutex_);
            if (!copy_free_.empty()) {
                batch.swap(copy_free_.back());
                copy_free_.pop_back();
            }
            batch.swap(pending_copies_);  // pending_copies_ keeps the spent batch's capacity
            copy_queue_.push_back(std::move(batch));
        }
        copy_batches_queued_++;
        copy_cv_.notify_one();
    }
    // Spins until the worker has done batch `target` (short: memcpy only).
    void WaitCopies(uint64_t target) {
        if (copy_batches_done_.load(std::memory_order_acquire) >= target) return;
        MsTimer t(copy_wait_ms_);
        for (int i = 0; copy_batches_done_.load(std::memory_order_acquire) < target; i++) {
            if ((i & 1023) == 1023) std::this_thread::yield();
            else CpuRelax();
        }
    }
    double copy_wait_ms_ = 0;
    // Before the render thread writes game memory, and at the end of a list: every queued copy is done.
    void FinishCopies() {
        EmitPendingCopies();
        WaitCopies(copy_batches_queued_);
    }
    VkDeviceSize UploadCached(const uint8_t* src, size_t size, VkDeviceSize align) {
        const uint64_t key = (uint64_t(reinterpret_cast<uintptr_t>(src)) * 0x9E3779B97F4A7C15ull) ^ (uint64_t(size) << 1) ^ align;
        if (const VkDeviceSize* hit = stream_cache_.Find(key)) {
            upload_hits_++;
            return *hit;
        }
        bool flushed = false;
        VkDeviceSize off = StreamAlloc(size, align, &flushed);
        if (off == VK_WHOLE_SIZE) return off;
        CopyOut(stream_ptr_ + off, src, size);
        upload_bytes_ += size;
        stream_cache_.Insert(key, off);
        return off;
    }

    void MissingUniform(int stage, uint32_t n) {
        auto key = std::to_string(stage) + ":" + std::to_string(n);
        if (missing_ubo_logged_.insert(key).second && missing_ubo_logged_.size() <= 16)
            LOGW(kTag, "%s shader reads c[%u] but nothing is bound there (zeros used)", stage ? "pixel" : "vertex", n);
    }

    void LogUniformBind(int stage, int index, const BufferRange& r) {
        const uint64_t bit = 1ull << ((stage & 1) * 32 + (index & 31));  // called for every bind: no strings
        if (ubo_binds_seen_ & bit) return;
        ubo_binds_seen_ |= bit;
        LOGI(kTag, "uniform buffer bound: stage %d index %d (%llu bytes)", stage, index, (unsigned long long)r.size);
    }
    uint64_t ubo_binds_seen_ = 0;

    void ReportDraws() {
        auto now = std::chrono::steady_clock::now();
        if (now - last_report_ < std::chrono::seconds(10)) return;
        last_report_ = now;
        Drain();  // the recorder's counters below
        if (rec_started_) {
            LOGI(kTag, "recorder thread: busy %.0f ms in the last 10 s; render thread waited %.0f ms for it; %llu batches "
                 "(%llu woke it); %llu extra descriptor pools; %llu draws without descriptor sets",
                 rec_ns_.exchange(0) / 1e6, drain_ms_, (unsigned long long)rec_batches_, (unsigned long long)rec_wakes_,
                 (unsigned long long)desc_pools_added_, (unsigned long long)skipped_desc_);
            LOGI(kTag, "recorder in the driver (last 10 s): image acquire %s; present %s; submit %s",
                 t_acquire_.Take().c_str(), t_present_.Take().c_str(), t_submit_.Take().c_str());
            if (mailbox_) {
                int64_t vs = 0, vp = 0;
                g_vsync.Get(&vs, &vp);
                const uint64_t pf = pace_frames_.exchange(0), po = pace_off_us_.exchange(0),
                               pd = pace_dropped_.exchange(0), pr = pace_repeated_.exchange(0),
                               ph = pace_held_.exchange(0), phu = pace_hold_us_.exchange(0);
                LOGI(kTag, "mailbox pacing (last 10 s): screen at %.1f Hz, %llu frames finishing %.1f ms from the aim on "
                     "average (GPU time estimate %.1f ms), %llu early ones held %.1f ms on average; expected: %llu dropped, %llu "
                     "repeated",
                     vp ? 1e9 / double(vp) : 0.0, (unsigned long long)pf, pf ? po / 1e3 / double(pf) : 0.0, gpu_est_ms_,
                     (unsigned long long)ph, ph ? phu / 1e3 / double(ph) : 0.0, (unsigned long long)pd,
                     (unsigned long long)pr);
                LOGI(kTag, "%s", dsr::TakeLimiterReport().c_str());
            }
            if (display_timing_) {
                const uint64_t sn = shown_n_.exchange(0), sl = shown_long_.exchange(0), sm = shown_max_us_.exchange(0),
                               ss = shown_sum_us_.exchange(0);
                const uint64_t mn = margin_n_.exchange(0), ms_ = margin_sum_us_.exchange(0), me = margin_edge_.exchange(0),
                               mm = shown_missing_.exchange(0), mj = margin_nudges_.exchange(0);
                LOGI(kTag, "on screen (display timing, last 10 s): %llu frames shown, %.2f ms apart on average; %llu "
                     "came a refresh or more late (a frame repeated or one dropped); %llu never shown (replaced); longest "
                     "gap %.1f ms; ready %.1f ms before the compositor took them on average (%llu within 15%% of a "
                     "refresh of missing it, %llu quick corrections; aim %.1f ms; %llu came a refresh early; %llu held to their "
                     "refresh, %llu of them waited: %llu on it, %llu late (%llu though ready, %llu not ready, %llu not known), %llu early, asked %.1f ms "
                     "before it, shown %.1f ms after the refresh paced on, moved a refresh later %llu times and earlier "
                     "%llu); frame pacing %s%s",
                     (unsigned long long)sn, sn ? ss / 1e3 / double(sn) : 0.0, (unsigned long long)sl,
                     (unsigned long long)mm, sm / 1e3, mn ? ms_ / 1e3 / double(mn) : 0.0, (unsigned long long)me,
                     (unsigned long long)mj, mn ? aim_sum_us_.exchange(0) / 1e3 / double(mn) : 0.0,
                     (unsigned long long)early_n_.exchange(0), (unsigned long long)pinned_n_.exchange(0),
                     (unsigned long long)held_.exchange(0), (unsigned long long)pin_on_target_.exchange(0),
                     (unsigned long long)pin_late_.exchange(0), (unsigned long long)pin_overheld_n_.exchange(0),
                     (unsigned long long)pin_not_ready_n_.exchange(0), (unsigned long long)pin_unknown_n_.exchange(0),
                     (unsigned long long)pin_early_.exchange(0), pin_bias_ / 1e6, pin_lat_ / 1e6,
                     (unsigned long long)pin_moves_later_.exchange(0), (unsigned long long)pin_moves_earlier_.exchange(0),
                     dsr::GetRuntime().config.mailbox_pacing ? "synced" : "classic",
                     DisplayFed() ? " (steered by display timing)" : "");
                std::string causes;
                for (int c = 0; c < 5; c++)
                    if (const uint64_t v = cause_n_[c].exchange(0)) causes += (causes.empty() ? "" : ", ") + std::to_string(v) + " " + kPartNames[c];
                if (!causes.empty())
                    LOGI(kTag, "late or dropped frames by cause (last 10 s): %s; typical ms: game %.1f, render thread %.1f, "
                         "recorder %.1f, GPU queue %.1f, GPU time %.1f", causes.c_str(), typ_[0], typ_[1], typ_[2], typ_[3],
                         typ_[4]);
            }
            drain_ms_ = 0;
            rec_batches_ = 0;
            rec_wakes_ = 0;
        }
        std::string skipped;
        for (auto& [reason, n] : skipped_) skipped += " | " + std::to_string(n) + " " + reason;
        LOGI(kTag, "draws: %llu drawn, %zu pipelines, %d shaders, %d uploads, %d flushes, %llu split submissions (last 10 s)%s",
             (unsigned long long)drawn_, pipelines_.size(), shaders_translated_, uploads_, flushes_,
             (unsigned long long)splits_, skipped.c_str());
        splits_ = 0;
        {
            uint64_t slow = 0, outside = 0;
            size_t pools = 0, blocks = 0;
            uint64_t added = 0, removed = 0, evicted = 0;
            TakeGuestRangeStats(&slow, &outside, &pools, &blocks, &added, &removed, &evicted);
            LOGI(kTag, "game memory checks (last 10 s): %llu not answered by the per-thread cache, %llu of them outside "
                 "every memory pool, %llu replaced another pool's entry (%zu pools: %llu created, %llu destroyed)",
                 (unsigned long long)slow, (unsigned long long)outside, (unsigned long long)evicted, pools,
                 (unsigned long long)added, (unsigned long long)removed);
            uint64_t kept = 0, dropped = 0;
            TakeGuestRangeKeepStats(&kept, &dropped);
            if (kept || dropped)
                LOGI(kTag, "game memory checks: after pools were destroyed, %llu cached entries kept, %llu dropped "
                           "(they overlapped a destroyed pool)",
                     (unsigned long long)kept, (unsigned long long)dropped);
        }
        if (bc_converted_levels_ || bc_cache_hits_ || bc_disk_hits_) {
            LOGI(kTag, "BC textures converted on the CPU: %llu levels in %.0f ms, %llu from the memory cache (%.0f MB)",
                 (unsigned long long)bc_converted_levels_, bc_convert_ms_, (unsigned long long)bc_cache_hits_,
                 etc_cache_bytes_ / 1048576.0);
            if (TexDiskCache::Get().Enabled()) {
                const TexDiskCache::Stats ds = TexDiskCache::Get().GetStats();
                LOGI(kTag, "texture disk cache: %llu levels read back in %.0f ms; on disk %llu levels, %.0f MB "
                           "(%llu stored, %llu dropped, %llu corrupt in total)",
                     (unsigned long long)bc_disk_hits_, bc_disk_ms_, (unsigned long long)ds.entries,
                     ds.data_bytes / 1048576.0, (unsigned long long)ds.stored, (unsigned long long)ds.dropped,
                     (unsigned long long)ds.corrupt);
            }
            bc_converted_levels_ = bc_cache_hits_ = bc_disk_hits_ = 0;
            bc_convert_ms_ = bc_disk_ms_ = 0;
        }
        {
            long rss_kb = 0;
            if (FILE* f = fopen("/proc/self/statm", "r")) {
                long pages = 0, resident = 0;
                if (fscanf(f, "%ld %ld", &pages, &resident) == 2) rss_kb = resident * (sysconf(_SC_PAGESIZE) / 1024);
                fclose(f);
            }
            uint64_t gpu = 0;
            for (auto& [a, img] : images_) {
                VkMemoryRequirements req{};
                if (img.image) vkGetImageMemoryRequirements(device_, img.image, &req);
                gpu += req.size;
            }
            LOGI(kTag, "memory: process %ld MB resident, %zu GPU images using %llu MB, %zu index ranges cached%s", rss_kb / 1024,
                 images_.size(), (unsigned long long)(gpu >> 20), index_ranges_.size(),
                 mip_skip_ ? (", " + std::to_string(mip_skipped_) + " big textures without their top level").c_str() : "");
        }
        if (big_checks_) {
            LOGI(kTag, "game-written textures (>= 512x512): %llu checks, %llu changed and re-uploaded",
                 (unsigned long long)big_checks_, (unsigned long long)big_changes_);
            big_checks_ = big_changes_ = 0;
        }
        {
            std::lock_guard<std::mutex> lk(frames_mutex_);
            if (frames_set_) {
                LOGI(kTag, "video frames: %llu decoded into textures, %llu uploaded (newer ones replace unused ones); "
                     "shown for 0/1/2/3/4+ frames: %llu/%llu/%llu/%llu/%llu",
                     (unsigned long long)frames_set_, (unsigned long long)frames_uploaded_,
                     (unsigned long long)video_cadence_[0], (unsigned long long)video_cadence_[1],
                     (unsigned long long)video_cadence_[2], (unsigned long long)video_cadence_[3],
                     (unsigned long long)video_cadence_[4]);
                frames_set_ = frames_uploaded_ = 0;
                for (uint64_t& c : video_cadence_) c = 0;
            }
        }
        LOGI(kTag, "last 10 s: %llu render passes started, %llu image barriers (%llu for vertex-shader reads of render targets)",
             (unsigned long long)render_passes_, (unsigned long long)barriers_, (unsigned long long)vertex_read_barriers_);
        if (tile_turbo_)
            LOGI(kTag, "mali_tile_turbo: %llu barriers scoped by layout, %llu kept full (other layouts)",
                 (unsigned long long)turbo_scoped_, (unsigned long long)turbo_full_);
        turbo_scoped_ = turbo_full_ = 0;
        vertex_read_barriers_ = 0;
        render_passes_ = barriers_ = 0;
        if (!pass_breaks_.empty()) {
            std::vector<std::pair<uint64_t, int>> v;
            for (auto& [line, n] : pass_breaks_) v.push_back({n, line});
            std::sort(v.rbegin(), v.rend());
            std::string top;
            for (size_t i = 0; i < v.size() && i < 8; i++)
                top += " line " + std::to_string(v[i].second) + ": " + std::to_string(v[i].first) + ";";
            LOGI(kTag, "render passes ended by (source line: count):%s", top.c_str());
            pass_breaks_.clear();
        }
        if (!sampled_breaks_.empty()) {
            std::vector<std::pair<uint64_t, std::string>> v;
            for (auto& [k, n] : sampled_breaks_) v.push_back({n, k});
            std::sort(v.rbegin(), v.rend());
            std::string top;
            for (size_t i = 0; i < v.size() && i < 8; i++) top += " [" + v[i].second + "]: " + std::to_string(v[i].first) + ";";
            LOGI(kTag, "textures that broke a render pass to become readable:%s", top.c_str());
            sampled_breaks_.clear();
        }
        LOGI(kTag, "last 10 s: %.0f ms executing lists (%.0f ms of it waiting for the GPU), %.1f MB streamed, %llu cached uploads; "
             "copied on the copy thread: %llu copies, %.1f MB (render thread waited %.0f ms for it)",
             exec_ms_, wait_ms_, upload_bytes_ / 1048576.0, (unsigned long long)upload_hits_,
             (unsigned long long)deferred_copies_, deferred_bytes_ / 1048576.0, copy_wait_ms_);
        deferred_copies_ = 0;
        deferred_bytes_ = 0;
        if (upload_fill_ms_ > 0)
            LOGI(kTag, "texture data filled: %.0f ms on the render thread (%llu big batches, %.1f MB of them on the "
                 "worker pool)", upload_fill_ms_, (unsigned long long)upload_parallel_batches_,
                 upload_parallel_bytes_ / 1048576.0);
        upload_fill_ms_ = 0;
        upload_parallel_batches_ = 0;
        upload_parallel_bytes_ = 0;
        copy_wait_ms_ = 0;
        LOGI(kTag, "GPU busy %.0f ms in the last 10 s (%.1f ms per list); geometry hashed ahead: %llu of %llu checks%s",
             gpu_busy_ms_, list_counter_ > stat_lists_ ? gpu_busy_ms_ / double(list_counter_ - stat_lists_) : 0.0,
             (unsigned long long)prehash_used_, (unsigned long long)(prehash_used_ + prehash_inline_),
             fence_retries_ ? ("; GPU fence waits repeated: " + std::to_string(fence_retries_)).c_str() : "");
        fence_retries_ = 0;
        gpu_busy_ms_ = 0;
        stat_lists_ = list_counter_;
        if (sharp_w_)
            LOGI(kTag, "sharp_hud: last 10 s: %llu draws into the sharp image, %llu frames enlarged again after a clear / "
                 "copy, %llu frames shown without (a later draw needed the frame's depth buffer)",
                 (unsigned long long)sharp_draws_, (unsigned long long)sharp_restarts_, (unsigned long long)sharp_dropped_);
        sharp_draws_ = sharp_restarts_ = sharp_dropped_ = 0;
        if (dsr::hud::Active()) {
            LOGI(kTag, "hud layout: last 10 s: %llu draws moved (zones tl %llu, tr %llu, bl %llu, br %llu, bc %llu seen); "
                 "%llu markers on the 3D world (lock-on, enemy bars) left in place (%llu kept at the HUD's scale)",
                 (unsigned long long)hud_layout_draws_, (unsigned long long)hud_zone_draws_[0],
                 (unsigned long long)hud_zone_draws_[1], (unsigned long long)hud_zone_draws_[2],
                 (unsigned long long)hud_zone_draws_[3], (unsigned long long)hud_zone_draws_[4],
                 (unsigned long long)std::exchange(world_markers_, 0), (unsigned long long)std::exchange(markers_reshaped_, 0));
            LOGI(kTag, "hud layout: last 10 s: left where the game puts them: %llu unreadable, %llu in no zone, %llu after a "
                 "menu or panel; joined a zone by its box %llu, by the draw before it %llu; %llu draws split by zone, %llu text "
                 "lines kept whole",
                 (unsigned long long)hud_left_[0], (unsigned long long)hud_left_[1], (unsigned long long)hud_left_[2],
                 (unsigned long long)hud_edge_joined_, (unsigned long long)hud_blind_joined_, (unsigned long long)hud_splits_,
                 (unsigned long long)hud_lines_whole_);
            hud_left_[0] = hud_left_[1] = hud_left_[2] = 0;
            hud_edge_joined_ = hud_blind_joined_ = hud_splits_ = hud_lines_whole_ = 0;
            hud_layout_draws_ = 0;
            for (uint64_t& n : hud_zone_draws_) n = 0;
        }
        if (dsr::GetRuntime().config.shadow_quality == 0)
            LOGI(kTag, "shadow_quality 0: %llu shadow map draws left out (last 10 s)", (unsigned long long)shadow_draws_skipped_);
        shadow_draws_skipped_ = 0;
        if (dsr::GetRuntime().config.skip_prepass)
            LOGI(kTag, "skip_prepass %d: %llu depth-only draws left out, %llu kept, %llu colour draws writing the depth, "
                 "%llu colour draws without a twin (unchanged), %zu depth buffers tracked (last 10 s)",
                 dsr::GetRuntime().config.skip_prepass, (unsigned long long)prepass_skipped_,
                 (unsigned long long)prepass_kept_, (unsigned long long)prepass_converted_,
                 (unsigned long long)prepass_unmatched_, prepass_.size());
        prepass_skipped_ = prepass_converted_ = prepass_unmatched_ = prepass_kept_ = 0;
        if (dsr::GetRuntime().config.skip_hidden)
            LOGI(kTag, "skip_hidden %s: %llu draws judged, %llu left out, %llu drawn with a visibility query (%llu of them "
                 "hidden ones while the camera moved), %llu kept until their retest's result, %llu came back into view, "
                 "%zu draws tracked (last 10 s)", dsr::GetRuntime().config.skip_hidden == 1 ? "gentle" : "aggressive",
                 (unsigned long long)occ_judged_, (unsigned long long)occ_skipped_, (unsigned long long)occ_queried_,
                 (unsigned long long)occ_moving_frames_, (unsigned long long)occ_kept_, (unsigned long long)occ_woke_,
                 occ_state_.size());
        occ_judged_ = occ_skipped_ = occ_queried_ = occ_woke_ = occ_moving_frames_ = occ_kept_ = 0;
        prehash_used_ = prehash_inline_ = 0;
        if (geo_buf_) {
            LOGI(kTag, "geometry cache: %llu reused, %llu copied (%.1f MB), %llu volatile (streamed); segment %d of %d "
                 "(%llu MB each), %llu emptied ahead, %llu waits for the GPU, %llu table thinnings",
                 (unsigned long long)geo_hits_, (unsigned long long)geo_misses_, geo_bytes_ / 1048576.0,
                 (unsigned long long)geo_volatile_, geo_cur_seg_ + 1, geo_segs_,
                 (unsigned long long)(geo_seg_size_ >> 20), (unsigned long long)geo_drains_,
                 (unsigned long long)geo_drain_waits_, (unsigned long long)geo_compactions_);
            geo_drains_ = geo_drain_waits_ = geo_compactions_ = 0;
            geo_hits_ = geo_misses_ = geo_bytes_ = geo_volatile_ = 0;
            if (geo_checks_)
                LOGI(kTag, "geometry full checks (last 10 s): %llu large ranges compared with their copies (%.0f MB); "
                           "%llu out of date while their samples matched (copied again), %llu changed and noticed",
                     (unsigned long long)geo_checks_, geo_check_bytes_ / 1048576.0,
                     (unsigned long long)geo_check_missed_, (unsigned long long)geo_check_noticed_);
            geo_checks_ = geo_check_bytes_ = geo_check_missed_ = geo_check_noticed_ = 0;
            const uint64_t pre_bytes = prehash_bytes_.exchange(0);
            if (os::WatchEnabled()) {
                const os::WatchStats ws = os::WatchTakeStats();
                LOGI(kTag, "geometry write tracking: %llu uses unchanged without hashing (%.0f MB), %llu ranges watched "
                     "from now on, %llu written since, %llu write faults, %llu pages protected, %llu pages too busy "
                     "to watch | hashed: %.0f MB on the render thread, %.0f MB ahead (last 10 s)",
                     (unsigned long long)watch_hits_, watch_hit_bytes_ / 1048576.0, (unsigned long long)watch_armed_,
                     (unsigned long long)watch_lost_, (unsigned long long)ws.faults,
                     (unsigned long long)ws.armed_pages, (unsigned long long)ws.busy_pages,
                     geo_hashed_bytes_ / 1048576.0, pre_bytes / 1048576.0);
            } else {
                LOGI(kTag, "geometry hashed: %.0f MB on the render thread, %.0f MB ahead (last 10 s)",
                     geo_hashed_bytes_ / 1048576.0, pre_bytes / 1048576.0);
            }
            watch_hits_ = watch_hit_bytes_ = watch_armed_ = watch_lost_ = geo_hashed_bytes_ = 0;
        }
        std::string phases;
        for (int i = 0; i < 7; i++) {
            phases += " " + std::string(kPhaseNames[i]) + "=" + std::to_string(int(phase_ms_[i]));
            phase_ms_[i] = 0;
        }
        if (readbacks_recorded_ || readbacks_done_) {
            LOGI(kTag, "GPU -> memory copies: %llu recorded, %llu delivered", (unsigned long long)readbacks_recorded_,
                 (unsigned long long)readbacks_done_);
            readbacks_recorded_ = readbacks_done_ = 0;
        }
        LOGI(kTag, "clears: %llu done as render pass loads or deferred, %llu inside passes, %llu performed separately; "
             "%llu barriers between passes reusing an attachment, %llu depth buffers refreshed for LRZ; %llu draws depth-tested "
             "in the shader",
             (unsigned long long)clears_deferred_, (unsigned long long)clears_in_pass_, (unsigned long long)clears_flushed_,
             (unsigned long long)pass_barriers_, (unsigned long long)lrz_touches_, (unsigned long long)shader_depth_draws_);
        clears_deferred_ = clears_in_pass_ = clears_flushed_ = pass_barriers_ = lrz_touches_ = shader_depth_draws_ = 0;
        if (late_depth_reads_ || late_depth_copies_)
            LOGI(kTag, "late_depth: %llu draws read the depth copied at a pass end, %llu copies made there",
                 (unsigned long long)late_depth_reads_, (unsigned long long)late_depth_copies_);
        late_depth_reads_ = late_depth_copies_ = 0;
        if (depth_snapshot_splits_ || early_depth_copies_)
            LOGI(kTag, "depth copies for shaders (last 10 s): %llu passes split for one, %llu copies made early at a pass "
                       "start (%llu used: no split)%s",
                 (unsigned long long)depth_snapshot_splits_, (unsigned long long)early_depth_copies_,
                 (unsigned long long)early_depth_hits_, dsr::GetRuntime().config.early_depth ? "" : " (early_depth off)");
        depth_snapshot_splits_ = early_depth_copies_ = early_depth_hits_ = 0;
        if (early_depth_.size() > 256) early_depth_.clear();
        if (clears_early_ || clears_breaking_)
            LOGI(kTag, "separate clears: %llu done early at a pass boundary, %llu still ended an open pass",
                 (unsigned long long)clears_early_, (unsigned long long)clears_breaking_);
        clears_early_ = clears_breaking_ = 0;
        if (!separate_clears_.empty()) {
            std::vector<std::pair<uint64_t, std::string>> v;
            for (auto& [k, n] : separate_clears_) v.push_back({n, k});
            std::sort(v.rbegin(), v.rend());
            std::string top;
            for (size_t i = 0; i < v.size() && i < 8; i++) top += " " + v[i].second + ": " + std::to_string(v[i].first) + ";";
            LOGI(kTag, "separate clears by image:%s", top.c_str());
            separate_clears_.clear();
        }
        if (!resumed_passes_.empty()) {
            std::vector<std::pair<uint64_t, int>> v;
            for (auto& [line, n] : resumed_passes_) v.push_back({n, line});
            std::sort(v.rbegin(), v.rend());
            std::string top;
            for (size_t i = 0; i < v.size() && i < 8; i++)
                top += " line " + std::to_string(v[i].second) + ": " + std::to_string(v[i].first) + ";";
            LOGI(kTag, "passes split and resumed on the same targets (stored and loaded again), by what ended them:%s",
                 top.c_str());
            resumed_passes_.clear();
        }
        if (depth_stores_) {
            LOGI(kTag, "depth_discard (last 10 s): %llu depth stores, %llu went unread by what came next (%.0f MB); "
                 "%llu not stored (%.0f MB of writes saved)%s, %llu read after all%s",
                 (unsigned long long)depth_stores_, (unsigned long long)depth_unneeded_, depth_unneeded_mb_,
                 (unsigned long long)depth_dropped_, depth_dropped_mb_,
                 dsr::GetRuntime().config.depth_discard ? "" : " (depth_discard off)",
                 (unsigned long long)depth_mispredicted_, depth_slots_.size() > 4096 ? ", slots reset" : "");
            if (depth_slots_.size() > 4096) depth_slots_.clear();  // images come and go (areas)
            depth_stores_ = depth_unneeded_ = depth_dropped_ = depth_mispredicted_ = 0;
            depth_dropped_mb_ = depth_unneeded_mb_ = 0;
        }
        if (load_skip_ && loads_skipped_) {
            LOGI(kTag, "render target loads skipped (passes whose first draw overwrites them): %llu",
                 (unsigned long long)loads_skipped_);
            loads_skipped_ = 0;
        }
        uint64_t superseded = 0;
        {
            std::lock_guard<std::mutex> lk(bg_mutex_);
            superseded = bg_superseded_;
            bg_superseded_ = 0;
        }
        if (bg_levels_ || bg_dropped_ || superseded) {
            LOGI(kTag, "background texture conversion: %llu levels in %.0f ms, %llu dropped (texture replaced), %llu "
                 "skipped or stopped early (new data came first)",
                 (unsigned long long)bg_levels_, bg_ms_, (unsigned long long)bg_dropped_, (unsigned long long)superseded);
            bg_levels_ = bg_dropped_ = 0;
            bg_ms_ = 0;
        }
        if (rt_writebacks_ || reports_done_) {
            LOGI(kTag, "small render targets written back to game memory: %llu (%llu dropped: memory reused); reports "
                 "written: %llu", (unsigned long long)rt_writebacks_, (unsigned long long)stale_writebacks_,
                 (unsigned long long)reports_done_);
            rt_writebacks_ = reports_done_ = stale_writebacks_ = 0;
        }
        LOGI(kTag, "descriptor sets: %llu reused from earlier frames, %zu kept, %llu resets", (unsigned long long)persist_hits_,
             persist_cache_.size(), (unsigned long long)persist_resets_);
        if (list_b2b_copies_ || list_updates_) {
            LOGI(kTag, "game memory written by command lists: %llu buffer copies, %llu buffer updates; geometry re-checked "
                 "after %llu of them", (unsigned long long)list_b2b_copies_, (unsigned long long)list_updates_,
                 (unsigned long long)geo_rechecks_);
            list_b2b_copies_ = list_updates_ = geo_rechecks_ = 0;
        }
        if (padded_fetches_ || view_standins_) {
            LOGI(kTag, "draws reading vertex data past their bound buffer: %llu; with a stand-in for a "
                 "texture of the wrong dimension: %llu", (unsigned long long)padded_fetches_,
                 (unsigned long long)view_standins_);
            padded_fetches_ = view_standins_ = 0;
        }
        if (images_retired_) {
            LOGI(kTag, "images replaced by new textures in the same memory: %llu (destroyed after the GPU is done)",
                 (unsigned long long)images_retired_);
            images_retired_ = 0;
        }
        persist_hits_ = 0;
        LOGI(kTag, "draw time by phase (ms):%s | %d pipelines compiled in %.0f ms (%llu draws waited for one, %llu draws "
             "into a texture not drawn recently waited for theirs) | %llu fast-path draws | %llu descriptor sets reused",
             phases.c_str(), new_pipelines_, compile_ms_, (unsigned long long)pipeline_waits_,
             (unsigned long long)one_shot_waits_, (unsigned long long)fast_draws_, (unsigned long long)desc_reused_);
        pipeline_waits_ = 0;
        one_shot_waits_ = 0;
        desc_reused_ = 0;
        if (new_pipelines_) SavePipelineCache();
        SaveShaderCache();
        if (shaders_from_disk_ || shaders_async_ || shader_skips_ || shader_waits_) {
            LOGI(kTag, "shaders: %llu loaded from the disk cache, %llu translated in the background (%.0f ms), %llu "
                 "draws skipped while theirs translated, %llu waited for it (last 10 s)",
                 (unsigned long long)shaders_from_disk_, (unsigned long long)shaders_async_, xlate_ms_,
                 (unsigned long long)shader_skips_, (unsigned long long)shader_waits_);
            shaders_from_disk_all_ += shaders_from_disk_;
            shaders_from_disk_ = shaders_async_ = shader_skips_ = shader_waits_ = 0;
            xlate_ms_ = 0;
        }
        new_pipelines_ = 0;
        compile_ms_ = 0;
        fast_draws_ = 0;
        exec_ms_ = wait_ms_ = 0;
        upload_bytes_ = upload_hits_ = 0;
    }

    void LogTargets(const std::vector<TexRef>& rts, int num_rt) {
        if (target_sets_logged_ >= 24 || list_counter_ > 2000) return;
        uint64_t key = 1469598103934665603ull;
        bool any = false;
        for (size_t i = 0; i < rts.size(); i++) {
            const TexRef& t = rts[i];
            if (!t.valid) continue;
            any = true;
            key = (key ^ (t.addr + uint64_t(t.tex.format) * 7919 + i)) * 1099511628211ull;
        }
        if (!any || !logged_targets_.insert(key).second) return;
        std::string desc;
        for (size_t i = 0; i < rts.size(); i++) {
            const TexRef& t = rts[i];
            if (!t.valid) continue;
            char buf[64];
            snprintf(buf, sizeof(buf), "%s%s%dx%d fmt %d", desc.empty() ? "" : ", ",
                     int(i) == num_rt ? "depth " : "", t.tex.width, t.tex.height, t.tex.format);
            desc += buf;
        }
        target_sets_logged_++;
        LOGI(kTag, "render targets: %s", desc.c_str());
    }

    template <typename... A>
    void LogOnce(const char* key, const char* fmt, A... args) {
        if (!logged_once_.insert(key).second) return;
        if constexpr (sizeof...(A) == 0)
            LOGW(kTag, "%s", fmt);
        else
            LOGW(kTag, fmt, args...);
    }

    std::mutex m_;
    bool init_failed_ = false;
    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice phys_ = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props_{};
    VkPhysicalDeviceMemoryProperties mem_props_{};
    VkPhysicalDeviceFeatures features_{};
    VkDevice device_ = VK_NULL_HANDLE;
    uint32_t family_ = 0;
    VkQueue queue_ = VK_NULL_HANDLE;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;  // recorder: the command buffer being recorded
    VkSemaphore acquire_sem_ = VK_NULL_HANDLE, render_sem_ = VK_NULL_HANDLE;
    PFN_vkCmdBeginRendering begin_rendering_ = nullptr;
    PFN_vkCmdEndRendering end_rendering_ = nullptr;
    bool rp_fallback_ = false;  // no dynamic rendering: VkRenderPass + VkFramebuffer per pass
    bool format_list_ = false;  // VkImageFormatListCreateInfo usable (Vulkan 1.2 or VK_KHR_image_format_list)
    // Older GPUs (Adreno 6xx): images get VK_IMAGE_USAGE_STORAGE_BIT only once written as storage images, since
    // the usage turns off their bandwidth compression. storage_addrs_: the game addresses of those.
    bool lean_images_ = false;
    std::unordered_set<uint64_t> storage_addrs_, mutable_addrs_;
    int recreated_ = 0;

    // ---- render pass objects (GPUs without dynamic rendering) ----------------------------------------------
    // Render passes are cached by formats + load operations; framebuffers are made per pass and destroyed once
    // the slot that used them has finished on the GPU. Layouts stay what the explicit barriers set (initial =
    // final = attachment layout), so the passes add no transitions of their own.
    std::mutex rp_mutex_;
    std::map<std::vector<uint32_t>, VkRenderPass> render_passes_cache_;
    std::mutex fb_mutex_;
    std::map<std::vector<uint64_t>, VkFramebuffer> fb_cache_;  // {render pass, w<<32|h, views...}
    // Destroys cached framebuffers that use any of `views` (about to be destroyed; the GPU is done with them).
    void ForgetFramebuffers(const std::vector<VkImageView>& views) {
        if (views.empty()) return;
        std::lock_guard<std::mutex> lk(fb_mutex_);
        for (auto it = fb_cache_.begin(); it != fb_cache_.end();) {
            bool uses = false;
            for (size_t i = 2; i < it->first.size() && !uses; i++)
                for (VkImageView v : views)
                    if (it->first[i] == reinterpret_cast<uint64_t>(v)) {
                        uses = true;
                        break;
                    }
            if (uses) {
                vkDestroyFramebuffer(device_, it->second, nullptr);
                it = fb_cache_.erase(it);
            } else {
                ++it;
            }
        }
    }
    VkRenderPass MakeRenderPass(const VkFormat* colors, uint32_t ncolors, VkFormat depth, VkFormat stencil_hint,
                                const VkAttachmentLoadOp* color_load, VkAttachmentLoadOp depth_load,
                                VkAttachmentStoreOp depth_store = VK_ATTACHMENT_STORE_OP_STORE) {
        std::vector<uint32_t> key;
        for (uint32_t i = 0; i < ncolors; i++) {
            key.push_back(uint32_t(colors[i]));
            key.push_back(color_load ? uint32_t(color_load[i]) : 0u);
        }
        key.push_back(0xffffffffu);
        key.push_back(uint32_t(depth));
        key.push_back(uint32_t(depth_load));
        key.push_back(uint32_t(depth_store));
        // The stencil hint decides the depth attachment's stencil load/store: two passes differing only in it need
        // two render passes (it was missing from the key; fix from PR #73 by Dann-os3d).
        key.push_back(uint32_t(stencil_hint));
        std::lock_guard<std::mutex> lk(rp_mutex_);
        auto it = render_passes_cache_.find(key);
        if (it != render_passes_cache_.end()) return it->second;
        std::vector<VkAttachmentDescription> att;
        std::vector<VkAttachmentReference> refs;
        for (uint32_t i = 0; i < ncolors; i++) {
            if (colors[i] == VK_FORMAT_UNDEFINED) {
                refs.push_back({VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED});
                continue;
            }
            VkAttachmentDescription a{};
            a.format = colors[i];
            a.samples = VK_SAMPLE_COUNT_1_BIT;
            a.loadOp = color_load ? color_load[i] : VK_ATTACHMENT_LOAD_OP_LOAD;
            a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            a.initialLayout = a.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            refs.push_back({uint32_t(att.size()), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
            att.push_back(a);
        }
        VkAttachmentReference dref{VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED};
        if (depth != VK_FORMAT_UNDEFINED) {
            VkAttachmentDescription a{};
            a.format = depth;
            a.samples = VK_SAMPLE_COUNT_1_BIT;
            a.loadOp = depth_load;
            a.storeOp = depth_store;
            const bool stencil = stencil_hint != VK_FORMAT_UNDEFINED;
            a.stencilLoadOp = stencil ? depth_load : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            a.stencilStoreOp = stencil ? depth_store : VK_ATTACHMENT_STORE_OP_DONT_CARE;
            a.initialLayout = a.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            dref = {uint32_t(att.size()), VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
            att.push_back(a);
        }
        VkSubpassDescription sub{};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = uint32_t(refs.size());
        sub.pColorAttachments = refs.data();
        if (dref.attachment != VK_ATTACHMENT_UNUSED) sub.pDepthStencilAttachment = &dref;
        VkRenderPassCreateInfo ci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        ci.attachmentCount = uint32_t(att.size());
        ci.pAttachments = att.data();
        ci.subpassCount = 1;
        ci.pSubpasses = &sub;
        VkRenderPass rp = VK_NULL_HANDLE;
        if (vkCreateRenderPass(device_, &ci, nullptr, &rp) != VK_SUCCESS) {
            LogOnce("renderpass", "vkCreateRenderPass failed");
            rp = VK_NULL_HANDLE;
        }
        render_passes_cache_[key] = rp;
        return rp;
    }
    VkRenderPass CompatRenderPass(const std::vector<VkFormat>& colors, VkFormat depth, VkFormat stencil) {
        const VkFormat ds = depth != VK_FORMAT_UNDEFINED ? depth : stencil;
        return MakeRenderPass(colors.data(), uint32_t(colors.size()), ds, stencil, nullptr, VK_ATTACHMENT_LOAD_OP_LOAD);
    }
    // Recorder thread.
    void BeginRenderPassObject(VkCommandBuffer cb, const BeginPass& bp) {
        VkFormat colors[8];
        VkAttachmentLoadOp loads[8];
        VkImageView views[9];
        VkClearValue clears[9];
        uint32_t nviews = 0;
        for (uint32_t i = 0; i < bp.count; i++) {
            const bool used = bp.colors[i].imageView != VK_NULL_HANDLE;
            colors[i] = used ? bp.color_formats[i] : VK_FORMAT_UNDEFINED;
            loads[i] = bp.colors[i].loadOp;
            if (used) {
                clears[nviews] = bp.colors[i].clearValue;
                views[nviews++] = bp.colors[i].imageView;
            }
        }
        const bool ds = (bp.has_depth || bp.has_stencil) && bp.depth.imageView != VK_NULL_HANDLE;
        const VkFormat dfmt = ds ? bp.depth_format : VK_FORMAT_UNDEFINED;
        if (ds) {
            clears[nviews] = bp.depth.clearValue;
            views[nviews++] = bp.depth.imageView;
        }
        VkRenderPass rp = MakeRenderPass(colors, bp.count, dfmt, bp.has_stencil ? dfmt : VK_FORMAT_UNDEFINED, loads,
                                         ds ? bp.depth.loadOp : VK_ATTACHMENT_LOAD_OP_LOAD,
                                         ds ? bp.depth.storeOp : VK_ATTACHMENT_STORE_OP_STORE);
        if (!rp) {
            LogOnce("framebuffer", "no render pass object");
            return;
        }
        const uint32_t fw = std::max(1u, bp.area.extent.width), fh = std::max(1u, bp.area.extent.height);
        // Framebuffers are cached by render pass, size and views (creating one per pass cost the driver an
        // mmap/munmap each, a large part of the recorder thread on Adreno 6xx); they go when a view is destroyed.
        std::vector<uint64_t> key;
        key.reserve(nviews + 2);
        key.push_back(reinterpret_cast<uint64_t>(rp));
        key.push_back(uint64_t(fw) << 32 | fh);
        for (uint32_t i = 0; i < nviews; i++) key.push_back(reinterpret_cast<uint64_t>(views[i]));
        VkFramebuffer fb = VK_NULL_HANDLE;
        {
            std::lock_guard<std::mutex> lk(fb_mutex_);
            auto it = fb_cache_.find(key);
            if (it != fb_cache_.end()) fb = it->second;
        }
        if (!fb) {
            VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
            fi.renderPass = rp;
            fi.attachmentCount = nviews;
            fi.pAttachments = views;
            fi.width = fw;
            fi.height = fh;
            fi.layers = 1;
            if (vkCreateFramebuffer(device_, &fi, nullptr, &fb) != VK_SUCCESS) {
                LogOnce("framebuffer", "vkCreateFramebuffer failed");
                return;
            }
            std::lock_guard<std::mutex> lk(fb_mutex_);
            fb_cache_.emplace(std::move(key), fb);
        }
        VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        bi.renderPass = rp;
        bi.framebuffer = fb;
        bi.renderArea = bp.area;
        bi.clearValueCount = nviews;
        bi.pClearValues = clears;
        vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
    }
    bool recording_ = false, rendering_ = false;
    std::vector<uint64_t> rendering_key_;
    std::vector<uint64_t> ended_key_;  // the key of the pass ended last, and the source line that ended it
    int ended_line_ = 0;
    std::map<int, uint64_t> resumed_passes_;

    VkBuffer stream_ = VK_NULL_HANDLE;
    VkDeviceMemory stream_memory_ = VK_NULL_HANDLE;
    uint8_t* stream_ptr_ = nullptr;
    VkDeviceSize stream_off_ = 0, zero_offset_ = 0;
    FlatMap<VkDeviceSize> stream_cache_;
    uint64_t upload_hits_ = 0, upload_bytes_ = 0;
    uint64_t depth_gen_ = 0;
    // HUD box for other aspect ratios (see Draw): size, 0 = off.
    // Whether a draw on the final frame is one of the game's 2D HUD / menu draws to keep in a 16:9 box: its vertex
    // shader's c3 is the 2D projection for a 1280x720 layout (x * 2/1280 - 1, y * -2/720 + 1), and its vertices do
    // not cover the whole 1280x720 screen (full-screen fades and dimming are left to fill the frame).
    // The game's 2D projection in vertex shader c3 (row-major: x scale, y scale, translation -1 / +1), if it is one.
    bool Projection2D(float* sx, float* sy) {
        const BufferRange& c3 = st_.uniforms[0][0];
        if (!c3.address || c3.size < 64 || !GuestRangeValid(c3.address, 64)) return false;
        float m[16];
        memcpy(m, reinterpret_cast<const void*>(c3.address), sizeof(m));
        if (m[1] != 0.0f || m[4] != 0.0f || std::fabs(m[3] + 1.0f) > 1e-4f || std::fabs(m[7] - 1.0f) > 1e-4f) return false;
        *sx = m[0];
        *sy = m[5];
        return true;
    }
    // Reads the 2D position (attribute location 0) of a draw's vertices from guest memory, one by one.
    struct PosReader {
        const uint8_t* idx = nullptr;
        int isz = 0, fmt = 0, need = 8;
        uint32_t stride = 0, offset = 0;
        uint64_t vb_addr = 0, vb_size = 0;
        int64_t first = 0, base = 0;
    };
    static float HalfToFloat(uint16_t h) {
        const uint32_t sign = uint32_t(h >> 15) << 31;
        uint32_t e = (h >> 10) & 31, m = h & 1023, bits;
        if (e == 0) {
            if (!m) {
                bits = sign;
            } else {  // subnormal
                e = 127 - 14;
                while (!(m & 1024)) {
                    m <<= 1;
                    e--;
                }
                m &= 1023;
                bits = sign | (e << 23) | (m << 13);
            }
        } else if (e == 31) {
            bits = sign | 0x7F800000u | (m << 13);
        } else {
            bits = sign | ((e + 112) << 23) | (m << 13);
        }
        float f;
        memcpy(&f, &bits, 4);
        return f;
    }
    // Position formats the HUD's vertices come in: 1/8-pixel 16-bit integers (21 signed, 20 unsigned, 44 / 45 with
    // 4 components), 16-bit floats (17, 41) and 32-bit floats (22, 34, 46).
    static bool PosFormatOk(int fmt) {
        return fmt == 21 || fmt == 20 || fmt == 44 || fmt == 45 || fmt == 17 || fmt == 41 || fmt == 22 || fmt == 34 ||
               fmt == 46;
    }
    bool PosInit(const DrawParams& p, const VertexInput& vin, PosReader* r, const char** why, uint32_t loc = 0) {
        const char* dummy;
        if (!why) why = &dummy;
        const VkVertexInputAttributeDescription* pos = nullptr;
        for (const VkVertexInputAttributeDescription& a : vin.attributes)
            if (a.location == loc) pos = &a;
        if (!pos) {
            *why = "no position attribute";
            return false;
        }
        if (p.count <= 0 || p.count > 65536) {
            *why = "too many vertices";
            return false;
        }
        if (p.instances != 1) {
            *why = "instanced draw";
            return false;
        }
        uint32_t stride = 0;
        for (const VkVertexInputBindingDescription& b : vin.bindings)
            if (b.binding == pos->binding) stride = b.stride;
        const int fmt = st_.attribs[loc].format;
        if (!PosFormatOk(fmt)) {
            *why = "position format";
            return false;
        }
        const BufferRange& vb = st_.vertex_buffers[pos->binding];
        const int isz = p.index_type == 0 ? 1 : p.index_type == 1 ? 2 : p.index_type == 2 ? 4 : 0;
        if (isz && (!p.index_address || !GuestRangeValid(p.index_address, size_t(p.count) * isz))) {
            *why = "index data";
            return false;
        }
        r->idx = isz ? reinterpret_cast<const uint8_t*>(p.index_address) : nullptr;
        r->isz = isz;
        r->fmt = fmt;
        r->need = (fmt == 21 || fmt == 20 || fmt == 17) ? 4 : 8;
        r->stride = stride;
        r->offset = pos->offset;
        r->vb_addr = vb.address;
        r->vb_size = vb.size;
        r->first = p.first;
        r->base = p.base_vertex;
        return true;
    }
    bool PosAt(const PosReader& r, int k, float* x, float* y) {
        int64_t v;
        if (r.isz) {
            v = r.isz == 1 ? r.idx[k] : r.isz == 2 ? reinterpret_cast<const uint16_t*>(r.idx)[k]
                                                   : int64_t(reinterpret_cast<const uint32_t*>(r.idx)[k]);
            v += r.base;
        } else {
            v = r.first + k;
        }
        if (v < 0) return false;
        const uint64_t at = uint64_t(v) * r.stride + r.offset;
        if (!r.vb_addr || at + uint64_t(r.need) > r.vb_size || !GuestRangeValid(r.vb_addr + at, size_t(r.need)))
            return false;
        const uint8_t* src = reinterpret_cast<const uint8_t*>(r.vb_addr + at);
        switch (r.fmt) {
            case 21:
            case 45: {
                int16_t xy[2];  // 1/8-pixel units (0..10240 x 0..5760 for the whole screen)
                memcpy(xy, src, 4);
                *x = xy[0] / 8.0f;
                *y = xy[1] / 8.0f;
                break;
            }
            case 20:
            case 44: {
                uint16_t xy[2];
                memcpy(xy, src, 4);
                *x = xy[0] / 8.0f;
                *y = xy[1] / 8.0f;
                break;
            }
            case 17:
            case 41: {
                uint16_t xy[2];
                memcpy(xy, src, 4);
                *x = HalfToFloat(xy[0]);
                *y = HalfToFloat(xy[1]);
                break;
            }
            default: {
                float xy[2];
                memcpy(xy, src, 8);
                *x = xy[0];
                *y = xy[1];
                break;
            }
        }
        return std::isfinite(*x) && std::isfinite(*y);
    }
    // The 2D extent of a draw's vertices (position attribute at location 0), read from guest memory; false if it
    // cannot be read (`why` then says what stopped it). `from` / `n`: only that range of the draw's vertices or
    // indices (n < 0: all of them).
    bool DrawBounds(const DrawParams& p, const VertexInput& vin, float* x0, float* x1, float* y0, float* y1,
                    const char** why = nullptr, int from = 0, int n = -1, uint32_t loc = 0) {
        PosReader r;
        if (!PosInit(p, vin, &r, why, loc)) return false;
        if (n < 0) n = p.count - from;
        if (from < 0 || n <= 0 || from + n > p.count) {
            if (why) *why = "vertex range";
            return false;
        }
        *x0 = *y0 = 1e30f;
        *x1 = *y1 = -1e30f;
        for (int k = from; k < from + n; k++) {
            float x, y;
            if (!PosAt(r, k, &x, &y)) {
                if (why) *why = "vertex data";
                return false;
            }
            *x0 = std::min(*x0, x);
            *x1 = std::max(*x1, x);
            *y0 = std::min(*y0, y);
            *y1 = std::max(*y1, y);
        }
        return true;
    }
    // Whether a draw on the final frame is one of the game's 2D HUD / menu draws to keep in a 16:9 box: its vertex
    // shader's c3 is the 2D projection for a 1280x720 layout (x * 2/1280 - 1, y * -2/720 + 1), it blends, and its
    // vertices do not cover the whole 1280x720 screen (full-screen fades and dimming are left to fill the frame).
    // The game's markers on things in the 3D world, drawn with the HUD: the lock-on icon and enemy health bars (and
    // text right next to an enemy's bar). The game places them where the thing is on screen, across the whole
    // (wider) frame: kept out of the 16:9 box and out of the player's HUD layout, they stay on what they mark.
    // Told by the part of the HUD texture they show (2048x1024 HUD atlas, texel coordinates; OnePlus 6T capture,
    // 21:36 log): lock-on icon u 148..185.5 v 65..140; enemy health bar (back, damage, current: the current one
    // narrows) u 263.5..317.5, v 279..297.
    float marker_x0_ = 0, marker_x1_ = 0, marker_y0_ = 0, marker_y1_ = 0;
    int marker_follow_ = 99;  // draws since the last enemy bar this frame (text right after it may belong to it)
    uint64_t world_markers_ = 0;
    bool marker_fix_ = false;                  // this draw is a marker (set by WorldMarker, used by Draw)
    float marker_ax_ = 0, marker_ay_ = 0;      // ... the point it is scaled around (layout units)
    float bar_ax_ = 0, bar_ay_ = 0;            // the current enemy bar's centre
    uint64_t markers_reshaped_ = 0;
    bool WorldMarker(const DrawParams& p, const VertexInput& vin, float x0, float x1, float y0, float y1) {
        if (marker_follow_ < 99) marker_follow_++;
        BoundTexture bt = st_.textures[1][0];
        if (!bt.valid) bt = HandleFromUniforms(1, 0);
        float u0, u1, v0, v1;
        if (bt.valid && bt.texture.tex.width == 2048 && bt.texture.tex.height == 1024 &&
            DrawBounds(p, vin, &u0, &u1, &v0, &v1, nullptr, 0, -1, 2)) {
            const bool lock_on = u0 >= 147.0f && u1 <= 187.0f && v0 >= 64.0f && v1 <= 141.0f;
            const bool enemy_bar = u0 >= 262.0f && u1 <= 319.0f && v0 >= 278.0f && v1 <= 298.0f;
            // The shape fix (Draw) scales each marker around a point: its own centre, but for an enemy bar's
            // pieces the centre of its back (the full-length piece, drawn first: v 293..297), so the narrower
            // pieces stay lined up with its left end.
            marker_ax_ = (x0 + x1) * 0.5f;
            marker_ay_ = (y0 + y1) * 0.5f;
            if (enemy_bar) {
                if (v0 >= 292.0f || marker_follow_ > 3) {
                    bar_ax_ = marker_ax_;
                    bar_ay_ = marker_ay_;
                }
                marker_ax_ = bar_ax_;
                marker_ay_ = bar_ay_;
            }
            if (enemy_bar) {
                marker_x0_ = x0;
                marker_x1_ = x1;
                marker_y0_ = y0;
                marker_y1_ = y1;
                marker_follow_ = 0;
            }
            if (lock_on || enemy_bar) {
                world_markers_++;
                marker_fix_ = true;
                return true;
            }
        }
        // Text next to an enemy's bar (just drawn): its name or the damage dealt.
        if (marker_follow_ <= 3) {
            const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f;
            if (cx >= marker_x0_ - 80.0f && cx <= marker_x1_ + 80.0f && cy >= marker_y0_ - 60.0f &&
                cy <= marker_y1_ + 20.0f) {
                marker_follow_ = 0;
                world_markers_++;
                marker_ax_ = cx;
                marker_ay_ = cy;
                marker_fix_ = true;
                return true;
            }
        }
        return false;
    }
    bool HudBoxed(const DrawParams& p, const VertexInput& vin) {
        float sx, sy;
        if (!Projection2D(&sx, &sy) || std::fabs(sx - 2.0f / 1280.0f) > 1e-6f || std::fabs(sy + 2.0f / 720.0f) > 1e-6f)
            return false;
        // HUD and menu draws blend; the game's final full-screen copy of the frame (same projection) does not.
        if (!(st_.color.blend_enable & 1)) return false;
        float x0, x1, y0, y1;
        if (!DrawBounds(p, vin, &x0, &x1, &y0, &y1)) return true;
        if (WorldMarker(p, vin, x0, x1, y0, y1)) {
            if (hud_box_logged_.insert(st_.program[0]->hash * 4 + 3).second)
                LOGI(kTag, "aspect ratio: HUD vertex shader %016llx: a marker on the 3D world (lock-on, enemy health "
                           "bar) left where the game puts it: %.0f..%.0f x %.0f..%.0f",
                     (unsigned long long)st_.program[0]->hash, x0, x1, y0, y1);
            return false;
        }
        const bool full_w = x0 <= 2.0f && x1 >= 1278.0f, full_h = y0 <= 2.0f && y1 >= 718.0f;
        const bool full = full_w && full_h;
        // A band across the layout's whole width (the darkening behind dialogue, letterbox bars) on a wider frame,
        // or its whole height on a narrower one, spans the frame that way as the game made it: in the box it ended
        // at the box's edges, a hard line across the picture. (Along the other axis the box is the whole frame.)
        const RuntimeConfig& cfg = dsr::GetRuntime().config;
        const bool band = !full && ((full_w && hud_box_w_ < cfg.render_width && hud_box_h_ >= cfg.render_height) ||
                                    (full_h && hud_box_h_ < cfg.render_height && hud_box_w_ >= cfg.render_width));
        const uint64_t hash = st_.program[0]->hash;
        const int kind = full ? 1 : band ? 2 : 0;
        if (hud_box_logged_.insert(hash * 4 + uint64_t(kind)).second)
            LOGI(kTag, "aspect ratio: HUD vertex shader %016llx (%s): %.0f..%.0f x %.0f..%.0f", (unsigned long long)hash,
                 full   ? "full screen, not boxed"
                 : band ? (full_w ? "full-width band, stretched across the frame" : "full-height band, stretched down the frame")
                        : "in the 16:9 box",
                 x0, x1, y0, y1);
        if (full) {
            hud_full_screen_++;
            hud_menu_seen_ = true;  // see HudGroupOf: the player's HUD layout leaves what is drawn after it alone
        }
        // A band is not boxed, so HudGroupOf never sees it: the darkening behind dialogue and subtitles marks what
        // follows (the subtitle line, its speaker's name) as not the player's HUD here.
        if (band && HudMenuPanel(x0, x1, y0, y1, p.count, p, vin)) hud_menu_seen_ = true;
        return !full && !band;
    }
    // The zone (dsr::hud) of the game's 2D HUD draw being made, or -1 when it is not one the player can move: not a
    // HUD draw (not the 1280x720 projection, no blending), a full-screen quad (fade, dimming: it also marks the rest
    // of the frame as a menu, whose draws stay where the game puts them), or outside every zone.
    // The zone comes from the draw's whole box, not only its centre (dsr::hud::ZoneMap): a text line or a glyph just
    // outside a zone's rectangle goes with the zone it sits against, so no letters are left behind when the player
    // moves a zone. A draw whose vertices cannot be read (an unusual vertex format, an instanced draw) joins the zone
    // of the draw just before it when that one used the same vertex shader. Everything that stays where the game puts
    // it is counted and the first of each kind logged (hud layout: ... left in place).
    int HudGroupOf(const DrawParams& p, const VertexInput& vin) {
        float sx, sy;
        if (!Projection2D(&sx, &sy) || std::fabs(sx - 2.0f / 1280.0f) > 1e-6f || std::fabs(sy + 2.0f / 720.0f) > 1e-6f)
            return -1;
        if (!(st_.color.blend_enable & 1)) return -1;
        const uint64_t vs_hash = st_.program[0] ? st_.program[0]->hash : 0;
        float x0, x1, y0, y1;
        const char* why = nullptr;
        if (!DrawBounds(p, vin, &x0, &x1, &y0, &y1, &why)) {
            if (!hud_menu_seen_ && hud_prev_group_ >= 0 && hud_prev_vs_ == vs_hash) {
                hud_zone_draws_[hud_prev_group_]++;
                hud_blind_joined_++;
                return hud_prev_group_;
            }
            HudLeftInPlace(0, why ? why : "unreadable", vs_hash, p.count, 0.0f, 0.0f, 0.0f, 0.0f);
            return -1;
        }
        // Lock-on icon, enemy health bars: on the 3D world, not part of the player's layout (with a box they
        // never get here: HudBoxed left them unboxed).
        if (!hud_box_w_ && WorldMarker(p, vin, x0, x1, y0, y1)) return -1;
        if (HudMenuPanel(x0, x1, y0, y1, p.count, p, vin)) {
            hud_menu_seen_ = true;
            return -1;
        }
        if (hud_menu_seen_) {
            HudLeftInPlace(2, "after a menu or panel", vs_hash, p.count, x0, x1, y0, y1);
            return -1;
        }
        int how = -1;
        int g = hud_zones_.Classify(x0, x1, y0, y1, &how);
        // The boss bar's end caps (its frame's left and right ends, ~80 wide) have their centres in the bottom
        // corner zones, outside the bar's strip, and went with the item slots / souls (Thor 15:33 capture): a piece
        // drawn right after a bottom-centre draw, level with it and touching it, goes with it.
        if (hud_bc_age_ < 99) hud_bc_age_++;
        if ((g == 2 || g == 3) && hud_bc_age_ <= 4) {
            const float cy = (y0 + y1) * 0.5f;
            if (cy >= hud_bc_y0_ - 24.0f && cy <= hud_bc_y1_ + 24.0f && x1 >= hud_bc_x0_ - 16.0f &&
                x0 <= hud_bc_x1_ + 16.0f) {
                g = 4;
                how = 3;
            }
        }
        if (g == 4) {
            if (hud_bc_age_ > 4) {
                hud_bc_x0_ = x0, hud_bc_x1_ = x1, hud_bc_y0_ = y0, hud_bc_y1_ = y1;
            } else {
                hud_bc_x0_ = std::min(hud_bc_x0_, x0), hud_bc_x1_ = std::max(hud_bc_x1_, x1);
                hud_bc_y0_ = std::min(hud_bc_y0_, y0), hud_bc_y1_ = std::max(hud_bc_y1_, y1);
            }
            hud_bc_age_ = 0;
        }
        if (how == 0) hud_zones_.Learn(g, x0, x1, y0, y1);
        hud_prev_group_ = g;
        hud_prev_vs_ = vs_hash;
        if (g >= 0) {
            hud_zone_draws_[g]++;
            if (how > 0) hud_edge_joined_++;
            if (!hud_zone_logged_[g]) {
                hud_zone_logged_[g] = true;
                LOGI(kTag, "hud layout: first draw of zone %s: %.0f..%.0f x %.0f..%.0f (vertex shader %016llx)",
                     dsr::hud::kDefs[g].key, x0, x1, y0, y1, (unsigned long long)vs_hash);
            }
        } else {
            HudLeftInPlace(1, "in no zone", vs_hash, p.count, x0, x1, y0, y1);
        }
        return g;
    }
    // A menu is open: a 2D draw covering a large part of the screen but not all of it (the inventory's parchment,
    // ~1180x660) comes before its contents. Only a full-screen quad counted before, so the inventory's pieces in the
    // corner zones were moved and its text batches split between zones (the jumbled menu). The HUD's own parts are
    // small (bars, icons, a boss bar 1000 wide but thin).
    // A quad covering the whole screen is not one: at 100% the game's frame is put on screen by a full-screen 2D
    // quad whose projection is then 1280x720 like the HUD's (below 100% it is the render size and was never looked
    // at), and every HUD draw after it was left in place (Thor 14:16 log: 6,369 a 10 s, 210 moved). Each new kind
    // that marks a menu is logged.
    // Smaller panels count too when they are one quad whose centre is in no zone: the bonfire / NPC menu's backing
    // (~480x520, 27% of the screen), an item pickup's message box (~470x100), the darkening behind dialogue and
    // subtitles. Their pieces, text and icons reached into the corner zones and were moved away from the panel
    // (Thor 14:14 captures: a bonfire menu's frame and rows split three ways, a picked-up item's icon in the
    // bottom left zone, a subtitle line in three pieces). The HUD's own large quads are in a zone (item slots,
    // boss bar) or thin (life / stamina bars).
    // A message box at the top (a floor message being read: its left part's centre is in the top left zone, its
    // right part's in the top right) is told by its texture instead: the frame of the game's message boxes, in the
    // 2048x2048 menu atlas at u 200..512, v 300..430 (texel coordinates; Thor 15:32 capture; the item pickup box
    // uses the same frame).
    bool MenuFrame(const DrawParams& p, const VertexInput& vin) {
        BoundTexture bt = st_.textures[1][0];
        if (!bt.valid) bt = HandleFromUniforms(1, 0);
        float u0, u1, v0, v1;
        return bt.valid && bt.texture.tex.width == 2048 && bt.texture.tex.height == 2048 &&
               DrawBounds(p, vin, &u0, &u1, &v0, &v1, nullptr, 0, -1, 2) && u0 >= 199.0f && u1 <= 513.0f &&
               v0 >= 299.0f && v1 <= 431.0f;
    }
    bool HudMenuPanel(float x0, float x1, float y0, float y1, int count, const DrawParams& p, const VertexInput& vin) {
        if (x0 <= 2.0f && x1 >= 1278.0f && y0 <= 2.0f && y1 >= 718.0f) return false;  // the whole screen
        const float cx0 = std::max(x0, 0.0f), cx1 = std::min(x1, 1280.0f), cy0 = std::max(y0, 0.0f),
                    cy1 = std::min(y1, 720.0f);
        if (cx1 <= cx0 || cy1 <= cy0) return false;
        const float area = (cx1 - cx0) * (cy1 - cy0);
        const bool big = count <= 6 && cx1 - cx0 >= 300.0f && cy1 - cy0 >= 80.0f;
        const bool panel = big && ((area >= 0.04f * 1280.0f * 720.0f &&
                                    dsr::hud::GroupAt((cx0 + cx1) * 0.5f, (cy0 + cy1) * 0.5f) < 0) ||
                                   MenuFrame(p, vin));
        if (!panel && area < 0.4f * 1280.0f * 720.0f) return false;
        const uint64_t vs = st_.program[0] ? st_.program[0]->hash : 0;
        const uint64_t key = vs ^ (uint64_t(int(x0) & 0xFFFF) << 16) ^ (uint64_t(int(y0) & 0xFFFF) << 32) ^ uint64_t(count);
        if (hud_menu_logged_.size() < 12 && hud_menu_logged_.insert(key).second)
            LOGI(kTag, "hud layout: a menu (or full-screen) draw: %.0f..%.0f x %.0f..%.0f, %d vertices (vertex shader "
                       "%016llx, pixel shader %016llx): what follows this frame stays where the game puts it",
                 x0, x1, y0, y1, count, (unsigned long long)vs,
                 (unsigned long long)(st_.program[1] ? st_.program[1]->hash : 0));
        return true;
    }
    std::unordered_set<uint64_t> hud_menu_logged_;
    int hud_bc_age_ = 99;  // HudGroupOf: draws since the last bottom-centre one this frame
    float hud_bc_x0_ = 0, hud_bc_x1_ = 0, hud_bc_y0_ = 0, hud_bc_y1_ = 0;  // ... the bottom-centre pieces' box
    std::vector<std::pair<float, float>> hud_split_xs_;  // HudSplit: each unit's x extent
    uint64_t hud_lines_whole_ = 0;                       // HudSplit: text lines kept whole
    // The player's HUD layout is for play only: loading screens and the title screen draw no 3D world (no
    // depth-tested draws into a full-size depth buffer) and their text and effects, some in the corner zones, were
    // moved and bunched up. The HUD comes after the world in a frame, so the count is known by then.
    uint64_t frame_world_draws_ = 0;
    bool HudInWorld() const { return frame_world_draws_ >= 64; }
    // Counts a 2D HUD draw that stays where the game puts it (kind 0: its vertices cannot be read, 1: in no zone, 2:
    // drawn after a full-screen draw) and logs the first few different ones: what they are decides whether
    // letters are being left behind.
    void HudLeftInPlace(int kind, const char* why, uint64_t vs_hash, int count, float x0, float x1, float y0, float y1) {
        hud_left_[kind]++;
        const uint64_t key = (vs_hash * 0x9E3779B97F4A7C15ull) ^ (uint64_t(kind) << 60) ^
                             (uint64_t(int64_t(std::floor(x0 / 80.0f)) & 0xFF) << 8) ^
                             (uint64_t(int64_t(std::floor(y0 / 80.0f)) & 0xFF) << 16) ^ uint64_t(count & 0xFF);
        if (hud_left_logged_.size() < 40 && hud_left_logged_.insert(key).second)
            LOGI(kTag, "hud layout: draw left where the game puts it (%s): %.0f..%.0f x %.0f..%.0f, %d vertices (vertex shader %016llx)",
                 why, x0, x1, y0, y1, count, (unsigned long long)vs_hash);
    }
    // A 2D HUD draw whose triangles belong to different zones (one batch holding the text of several corners, a
    // line running across a zone's edge) is drawn in pieces, each piece in its own zone, so every glyph goes with
    // its own part of the HUD. Quads (6 indices) stay whole. Returns true when it drew the pieces; false leaves the
    // draw to the normal path (one zone for the whole draw).
    bool HudSplit(const DrawParams& p, const VertexInput& vin) {
        if (hud_splitting_ || hud_menu_seen_ || p.mode != 4 || p.instances != 1 || p.count < 6 || p.count % 3 != 0) return false;
        float sx, sy;
        if (!Projection2D(&sx, &sy) || std::fabs(sx - 2.0f / 1280.0f) > 1e-6f || std::fabs(sy + 2.0f / 720.0f) > 1e-6f)
            return false;
        if (!(st_.color.blend_enable & 1)) return false;
        PosReader r;
        if (!PosInit(p, vin, &r, nullptr)) return false;
        const int unit = p.count % 6 == 0 ? 6 : 3;
        const int units = p.count / unit;
        std::vector<int>& gs = hud_split_groups_;
        gs.assign(size_t(units), -1);
        std::vector<std::pair<float, float>>& ux = hud_split_xs_;
        ux.clear();
        float ax0 = 1e30f, ax1 = -1e30f, ay0 = 1e30f, ay1 = -1e30f;
        int first_zone = -1;
        bool many = false, blind = false;
        for (int u = 0; u < units; u++) {
            float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
            for (int k = u * unit; k < (u + 1) * unit; k++) {
                float x, y;
                if (!PosAt(r, k, &x, &y)) return false;
                x0 = std::min(x0, x);
                x1 = std::max(x1, x);
                y0 = std::min(y0, y);
                y1 = std::max(y1, y);
            }
            ax0 = std::min(ax0, x0);
            ax1 = std::max(ax1, x1);
            ay0 = std::min(ay0, y0);
            ay1 = std::max(ay1, y1);
            const int g = hud_zones_.Classify(x0, x1, y0, y1);
            gs[size_t(u)] = g;
            ux.push_back({x0, x1});
            if (g >= 0) {
                if (first_zone < 0) first_zone = g;
                else if (g != first_zone) many = true;
            } else {
                blind = true;
            }
        }
        if (HudMenuPanel(ax0, ax1, ay0, ay1, p.count, p, vin)) {  // a menu's backing (or a full-screen quad): what follows stays put
            hud_menu_seen_ = true;
            return false;
        }
        const bool large = ax1 - ax0 >= dsr::hud::ZoneMap::kNearMaxW || ay1 - ay0 >= dsr::hud::ZoneMap::kNearMaxH;
        if (!(many || (first_zone >= 0 && blind && large))) return false;
        // One line of text (one row, no wide gaps between its letters) stays whole: a centred line long enough to
        // reach past the bottom zones' edges (a boss's name, a subtitle) was cut into a left, middle and right
        // piece, each moved with a different zone. The whole line goes by its box (its centre: the boss bar's zone).
        if (ay1 - ay0 <= 60.0f) {
            std::sort(ux.begin(), ux.end());
            float reach = ux[0].second, gap = 0.0f;
            for (size_t i = 1; i < ux.size(); i++) {
                gap = std::max(gap, ux[i].first - reach);
                reach = std::max(reach, ux[i].second);
            }
            if (gap <= 48.0f) {
                hud_lines_whole_++;
                return false;
            }
        }
        // Runs of units with the same zone.
        struct Run {
            int from, n;
        };
        std::vector<Run> runs;
        for (int u = 0; u < units; u++) {
            if (!runs.empty() && gs[size_t(u)] == gs[size_t(u - 1)]) runs.back().n++;
            else runs.push_back({u, 1});
        }
        if (runs.size() <= 1 || runs.size() > 64) return false;
        hud_splits_++;
        const int isz = p.index_type == 0 ? 1 : p.index_type == 1 ? 2 : p.index_type == 2 ? 4 : 0;
        hud_splitting_ = true;
        for (const Run& run : runs) {
            DrawParams sp = p;
            if (isz) sp.index_address = p.index_address + uint64_t(run.from) * unit * isz;
            else sp.first = p.first + run.from * unit;
            sp.count = run.n * unit;
            Draw(sp);
        }
        hud_splitting_ = false;
        return true;
    }
    // Moves and resizes the viewport and scissor of a HUD draw in a zone the player changed. `fe` is the game's
    // frame size; the 1280x720 layout is the whole frame, or the centred 16:9 box when `boxed` (aspect_ratio).
    void HudLayoutApply(const DrawParams& p, const VertexInput& vin, VkExtent2D fe, bool boxed, DynState* dyn) {
        const int g = HudGroupOf(p, vin);
        if (g < 0) return;
        const dsr::hud::Xf t = dsr::hud::Get(g);
        const float fw = float(fe.width), fh = float(fe.height);
        const float bw = boxed ? float(hud_box_w_) : fw, bh = boxed ? float(hud_box_h_) : fh;
        const float bx = boxed ? float((int(fe.width) - hud_box_w_) / 2) : 0.0f;
        const float by = boxed ? float((int(fe.height) - hud_box_h_) / 2) : 0.0f;
        const float kx = bw / 1280.0f, ky = bh / 720.0f;
        const float px = bx + dsr::hud::kDefs[g].px * kx, py = by + dsr::hud::kDefs[g].py * ky;
        const float ox = t.dx * kx, oy = t.dy * ky;
        const auto mx = [&](float v) { return px + (v - px) * t.size + ox; };
        const auto my = [&](float v) { return py + (v - py) * t.size + oy; };
        // The scissor the game set (menu text windows) moves with the draw; with none (or the whole frame) the
        // draw may go anywhere in the frame.
        const bool custom = st_.scissor_set && st_.scissor[2] > 0 && st_.scissor[3] > 0 &&
                            !(st_.scissor[0] <= 0 && st_.scissor[1] <= 0 && st_.scissor[2] >= int(fe.width) &&
                              st_.scissor[3] >= int(fe.height));
        // Either way the draw stays cut at the edges of the layout (moved with it): the game parks hidden pieces
        // outside the 1280x720 layout (small dark squares left of the life bar, x -168), which a moved zone had
        // brought into view (the dark line beside the bars while moving the HUD).
        const float lx0 = std::max(0.0f, mx(bx)), ly0 = std::max(0.0f, my(by));
        const float lx1 = std::min(fw, mx(bx + bw)), ly1 = std::min(fh, my(by + bh));
        VkRect2D& sc = dyn->sc;
        if (custom) {
            const float l = std::max(lx0, mx(float(sc.offset.x))), t0 = std::max(ly0, my(float(sc.offset.y)));
            const float r = std::min(lx1, mx(float(sc.offset.x) + float(sc.extent.width)));
            const float b = std::min(ly1, my(float(sc.offset.y) + float(sc.extent.height)));
            const int il = int(std::floor(l)), it = int(std::floor(t0)), ir = int(std::ceil(r)), ib = int(std::ceil(b));
            sc.offset = {il, it};
            sc.extent = {uint32_t(std::max(0, ir - il)), uint32_t(std::max(0, ib - it))};
        } else {
            const int il = int(std::floor(lx0)), it = int(std::floor(ly0)), ir = int(std::ceil(lx1)), ib = int(std::ceil(ly1));
            sc.offset = {il, it};
            sc.extent = {uint32_t(std::max(0, ir - il)), uint32_t(std::max(0, ib - it))};
        }
        dyn->vp.x = mx(dyn->vp.x);
        dyn->vp.y = my(dyn->vp.y);
        dyn->vp.width *= t.size;
        dyn->vp.height *= t.size;  // may be negative (the game's Y flip): the same transform keeps it right
        hud_layout_draws_++;
    }
    bool bc_patched_ = false, bc_forced_ = false;
    bool is_mali_ = false;       // a Mali GPU (vendor 0x13B5 or "Mali" in its name)
    int mali_bc_ = 0;            // settings mali_bc (Mali only): 0 auto, 1 tested + native, 2 never native
    bool mip_skip_ = false;      // settings texture_mip_skip
    uint64_t mip_skipped_ = 0;   // images created without their top level
    int hud_box_w_ = 0, hud_box_h_ = 0;
    // ---- sharp_hud ------------------------------------------------------------------------------------------
    // With a render scale the game draws its HUD, menus and text at the render size too (blurry once enlarged to the
    // screen). Here they go into a "sharp" image the size of the screen (up to 1080 lines) instead: the game's frame
    // (3D and post-processing, still at the render size) is enlarged into it when its first HUD draw comes (see
    // Draw), and the sharp image is what is shown. One per frame image of the game (it shows 2-3 in turn).
    int sharp_w_ = 0, sharp_h_ = 0;    // the sharp image's size; 0 = off (adaptive_output changes it while playing)
    int sharp_full_w_ = 0, sharp_full_h_ = 0;  // ... as it was made at the start (100%)
    int sharp_rw_ = 0, sharp_rh_ = 0;  // the game's frame size
    struct SharpEntry {
        Image img;
        bool active = false;   // this frame's draws into the source image go into img (cleared at each Present)
        bool started = false;  // was active earlier this frame
    };
    std::unordered_map<uint64_t, SharpEntry> sharp_imgs_;  // by the source image's serial
    uint64_t sharp_draws_ = 0, sharp_dropped_ = 0, sharp_restarts_ = 0;
    int sharp_diag_ = 0;  // diagnostics: images that went sharp, logged so far
    std::set<std::string> sharp_diag_keys_;
    // The sharp image of src, if in use this frame.
    Image* SharpActive(const Image& src) {
        auto it = sharp_imgs_.find(src.serial);
        return it != sharp_imgs_.end() && it->second.active ? &it->second.img : nullptr;
    }
    Image* SharpImage(const Image& src) {
        auto it = sharp_imgs_.find(src.serial);
        if (it != sharp_imgs_.end() && it->second.img.image && it->second.img.vk_format == src.vk_format &&
            it->second.img.width == sharp_w_ && it->second.img.height == sharp_h_)
            return &it->second.img;
        if (it != sharp_imgs_.end()) {
            DestroyImage(it->second.img);
            sharp_imgs_.erase(it);
        }
        constexpr VkFormatFeatureFlags kNeed = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
                                               VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                                               VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
        if ((src.features & kNeed) != kNeed || src.type != VK_IMAGE_TYPE_2D) {
            LogOnce(("sharp_fmt" + std::to_string(src.nvn_format)).c_str(),
                    "sharp_hud: images of format %d cannot be enlarged here (left at their own size)", src.nvn_format);
            return nullptr;
        }
        // Images the game no longer has (re-created ones get a new serial): sharp images not in use go.
        if (sharp_imgs_.size() >= 8)
            for (auto i = sharp_imgs_.begin(); i != sharp_imgs_.end();) {
                if (i->second.active) {
                    ++i;
                    continue;
                }
                DestroyImage(i->second.img);
                i = sharp_imgs_.erase(i);
            }
        Image img;
        img.nvn_format = src.nvn_format;
        img.target = kTarget2D;
        img.vk_format = src.vk_format;
        img.twin = src.twin;
        img.width = sharp_w_;
        img.height = sharp_h_;
        img.aspect = src.aspect;
        img.features = src.features;
        img.type = VK_IMAGE_TYPE_2D;
        if (!AllocImage(img, false, src.mutable_fmt, &img.image, &img.memory)) {
            sharp_w_ = 0;
            return nullptr;
        }
        img.serial = ++image_serial_;
        img.written = true;
        LOGI(kTag, "sharp_hud: sharp image %dx%d for the game's %dx%d image %llu (format %d)", img.width, img.height,
             src.width, src.height, (unsigned long long)src.serial, src.nvn_format);
        SharpEntry& e = sharp_imgs_[src.serial];
        e.img = img;
        return &e.img;
    }
    // The sharp image for image src, in use from here on this frame: holding src as drawn so far (enlarged into it
    // when it starts being used); null if there is none (sharp_hud off, or the format cannot be enlarged).
    Image* SharpStart(Image& src, bool post = true) {
        if (Image* a = SharpActive(src)) return a;
        Image* sh = SharpImage(src);
        if (!sh) return nullptr;
        if (InOpenPass(&src) || InOpenPass(sh)) EndRendering();
        SharpEnlarge(src, *sh, post);
        SharpEntry& e = sharp_imgs_[src.serial];
        if (e.started) sharp_restarts_++;  // the image changed after it went sharp this frame
        e.active = e.started = true;
        return sh;
    }
    // ---- touch controls drawn on the GPU (settings touch_gpu) ---------------------------------------------------
    // Android drew them on the CPU into a window above the game's (GameActivity is not hardware accelerated: Android's
    // OpenGL drawing next to our driver failed on an Adreno 630), redrawing a screen-sized layer at each touch and
    // the compositor blending it over every frame. Now Java draws each control's look once into an atlas
    // (platform::SetTouchAtlas) and sends only where each one is (platform::SetTouchQuads); the recorder draws them
    // onto the swapchain image after the frame is copied in: one small render pass, a quad per control.
    VkShaderModule touch_vs_ = VK_NULL_HANDLE, touch_fs_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout touch_set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout touch_layout_ = VK_NULL_HANDLE;
    VkDescriptorPool touch_pool_ = VK_NULL_HANDLE;
    VkDescriptorSet touch_set_ = VK_NULL_HANDLE;
    VkSampler touch_sampler_ = VK_NULL_HANDLE;
    VkRenderPass touch_rp_ = VK_NULL_HANDLE;
    VkPipeline touch_pipe_ = VK_NULL_HANDLE;
    VkFormat touch_fmt_ = VK_FORMAT_UNDEFINED;
    VkImage touch_img_ = VK_NULL_HANDLE;
    VkDeviceMemory touch_mem_ = VK_NULL_HANDLE;
    VkImageView touch_view_ = VK_NULL_HANDLE;
    VkBuffer touch_stage_ = VK_NULL_HANDLE;
    VkDeviceMemory touch_stage_mem_ = VK_NULL_HANDLE;
    int touch_aw_ = 0, touch_ah_ = 0;
    uint64_t touch_ver_ = 0;  // atlas version uploaded (0: none)
    std::vector<VkImageView> touch_sc_views_;
    std::vector<VkFramebuffer> touch_fbs_;
    std::vector<uint8_t> touch_atlas_;
    std::vector<float> touch_quads_;
    bool touch_ready_ = false, touch_failed_ = false;
    VkFormat sc_format_ = VK_FORMAT_UNDEFINED;

    void TouchFail(const char* why) {
        touch_failed_ = true;
        LOGW(kTag, "touch controls on the GPU: %s: Android draws them", why);
        dsr::platform::SetTouchGpuState(-1);
    }
    // The swapchain's views and framebuffers (DestroySwapchain, after the device is idle).
    void TouchReleaseSwapchain() {
        for (VkFramebuffer fb : touch_fbs_)
            if (fb) vkDestroyFramebuffer(device_, fb, nullptr);
        for (VkImageView v : touch_sc_views_)
            if (v) vkDestroyImageView(device_, v, nullptr);
        touch_fbs_.clear();
        touch_sc_views_.clear();
    }
    void TouchReleaseAtlas() {
        if (touch_view_) vkDestroyImageView(device_, touch_view_, nullptr);
        if (touch_img_) vkDestroyImage(device_, touch_img_, nullptr);
        if (touch_mem_) vkFreeMemory(device_, touch_mem_, nullptr);
        if (touch_stage_) vkDestroyBuffer(device_, touch_stage_, nullptr);
        if (touch_stage_mem_) vkFreeMemory(device_, touch_stage_mem_, nullptr);
        touch_view_ = VK_NULL_HANDLE;
        touch_img_ = VK_NULL_HANDLE;
        touch_mem_ = touch_stage_mem_ = VK_NULL_HANDLE;
        touch_stage_ = VK_NULL_HANDLE;
    }
    // Everything (ReleaseGpu: the device is going).
    void TouchReleaseAll() {
        if (!device_) return;
        TouchReleaseSwapchain();
        TouchReleaseAtlas();
        if (touch_pipe_) vkDestroyPipeline(device_, touch_pipe_, nullptr);
        if (touch_rp_) vkDestroyRenderPass(device_, touch_rp_, nullptr);
        if (touch_layout_) vkDestroyPipelineLayout(device_, touch_layout_, nullptr);
        if (touch_pool_) vkDestroyDescriptorPool(device_, touch_pool_, nullptr);
        if (touch_set_layout_) vkDestroyDescriptorSetLayout(device_, touch_set_layout_, nullptr);
        if (touch_sampler_) vkDestroySampler(device_, touch_sampler_, nullptr);
        for (VkShaderModule m : {touch_vs_, touch_fs_})
            if (m) vkDestroyShaderModule(device_, m, nullptr);
        touch_pipe_ = VK_NULL_HANDLE;
        touch_rp_ = VK_NULL_HANDLE;
        touch_layout_ = VK_NULL_HANDLE;
        touch_pool_ = VK_NULL_HANDLE;
        touch_set_layout_ = VK_NULL_HANDLE;
        touch_sampler_ = VK_NULL_HANDLE;
        touch_vs_ = touch_fs_ = VK_NULL_HANDLE;
        touch_set_ = VK_NULL_HANDLE;
        touch_ready_ = false;
    }
    // The fixed objects (once), and the render pass and pipeline for the swapchain's format (again if it changes).
    bool TouchInit() {
        if (touch_failed_) return false;
        if (!touch_ready_) {
#ifdef DSR_HAVE_FSR1
            auto module = [&](const void* code, size_t bytes, VkShaderModule* out) {
                VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                ci.codeSize = bytes;
                ci.pCode = reinterpret_cast<const uint32_t*>(code);
                return vkCreateShaderModule(device_, &ci, nullptr, out) == VK_SUCCESS;
            };
            if (!module(kTouchVertSpv, sizeof kTouchVertSpv, &touch_vs_) ||
                !module(kTouchFragSpv, sizeof kTouchFragSpv, &touch_fs_)) {
                TouchFail("a shader module could not be made");
                return false;
            }
#else
            TouchFail("its shaders are not in this build (no glslc)");
            return false;
#endif
            VkDescriptorSetLayoutBinding bind{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                              VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
            VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            li.bindingCount = 1;
            li.pBindings = &bind;
            VkPushConstantRange pr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48};
            VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            pl.setLayoutCount = 1;
            pl.pSetLayouts = &touch_set_layout_;
            pl.pushConstantRangeCount = 1;
            pl.pPushConstantRanges = &pr;
            VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
            VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            dp.maxSets = 1;
            dp.poolSizeCount = 1;
            dp.pPoolSizes = &ps;
            VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
            sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
            sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
            if (vkCreateDescriptorSetLayout(device_, &li, nullptr, &touch_set_layout_) != VK_SUCCESS ||
                vkCreatePipelineLayout(device_, &pl, nullptr, &touch_layout_) != VK_SUCCESS ||
                vkCreateDescriptorPool(device_, &dp, nullptr, &touch_pool_) != VK_SUCCESS ||
                vkCreateSampler(device_, &sci, nullptr, &touch_sampler_) != VK_SUCCESS) {
                TouchFail("its pipeline layout could not be made");
                return false;
            }
            VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            dai.descriptorPool = touch_pool_;
            dai.descriptorSetCount = 1;
            dai.pSetLayouts = &touch_set_layout_;
            if (vkAllocateDescriptorSets(device_, &dai, &touch_set_) != VK_SUCCESS) {
                TouchFail("no descriptor set");
                return false;
            }
            touch_ready_ = true;
        }
        if (touch_pipe_ && touch_fmt_ == sc_format_) return true;
        if (touch_pipe_) vkDestroyPipeline(device_, touch_pipe_, nullptr);
        if (touch_rp_) vkDestroyRenderPass(device_, touch_rp_, nullptr);
        touch_pipe_ = VK_NULL_HANDLE;
        touch_rp_ = VK_NULL_HANDLE;
        touch_fmt_ = sc_format_;
        // Loads the frame, leaves the image ready to present.
        VkAttachmentDescription att{};
        att.format = sc_format_;
        att.samples = VK_SAMPLE_COUNT_1_BIT;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sub{};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &ref;
        VkRenderPassCreateInfo rci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        rci.attachmentCount = 1;
        rci.pAttachments = &att;
        rci.subpassCount = 1;
        rci.pSubpasses = &sub;
        if (vkCreateRenderPass(device_, &rci, nullptr, &touch_rp_) != VK_SUCCESS) {
            TouchFail("its render pass could not be made");
            return false;
        }
        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = touch_vs_;
        stages[0].pName = "main";
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = touch_fs_;
        stages[1].pName = "main";
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState blend{};
        blend.blendEnable = VK_TRUE;
        blend.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;  // premultiplied
        blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        blend.colorBlendOp = VK_BLEND_OP_ADD;
        blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        blend.alphaBlendOp = VK_BLEND_OP_ADD;
        blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                               VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1;
        cb.pAttachments = &blend;
        const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = 2;
        dy.pDynamicStates = dyn;
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        ci.stageCount = 2;
        ci.pStages = stages;
        ci.pVertexInputState = &vi;
        ci.pInputAssemblyState = &ia;
        ci.pViewportState = &vp;
        ci.pRasterizationState = &rs;
        ci.pMultisampleState = &ms;
        ci.pColorBlendState = &cb;
        ci.pDynamicState = &dy;
        ci.layout = touch_layout_;
        ci.renderPass = touch_rp_;
        if (vkCreateGraphicsPipelines(device_, pipeline_cache_, 1, &ci, nullptr, &touch_pipe_) != VK_SUCCESS) {
            touch_pipe_ = VK_NULL_HANDLE;
            TouchFail("its pipeline could not be made");
            return false;
        }
        LOGI(kTag, "touch controls drawn on the GPU (swapchain format %d)", int(sc_format_));
        dsr::platform::SetTouchGpuState(1);
        return true;
    }
    // Recorder: a new atlas into a new image (the old one freed once the GPU is idle: changes are rare, a layout
    // edit or a new skin). The copy goes into this frame's command buffer, before the controls are drawn.
    bool TouchUpload(int w, int h) {
        if (w <= 0 || h <= 0 || touch_atlas_.size() < size_t(w) * size_t(h) * 4) return false;
        if (w > int(props_.limits.maxImageDimension2D) || h > int(props_.limits.maxImageDimension2D)) {
            TouchFail("its atlas is too large");
            return false;
        }
        if (touch_img_ || touch_stage_) {
            vkQueueWaitIdle(queue_);  // earlier frames may still sample the old atlas
            TouchReleaseAtlas();
        }
        const VkDeviceSize bytes = VkDeviceSize(w) * VkDeviceSize(h) * 4;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = bytes;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        if (vkCreateBuffer(device_, &bci, nullptr, &touch_stage_) != VK_SUCCESS) return false;
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(device_, touch_stage_, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex =
            FindMemory(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        void* ptr = nullptr;
        if (vkAllocateMemory(device_, &ai, nullptr, &touch_stage_mem_) != VK_SUCCESS ||
            vkBindBufferMemory(device_, touch_stage_, touch_stage_mem_, 0) != VK_SUCCESS ||
            vkMapMemory(device_, touch_stage_mem_, 0, bytes, 0, &ptr) != VK_SUCCESS) {
            TouchReleaseAtlas();
            return false;
        }
        memcpy(ptr, touch_atlas_.data(), size_t(bytes));
        vkUnmapMemory(device_, touch_stage_mem_);
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_R8G8B8A8_UNORM;
        ici.extent = {uint32_t(w), uint32_t(h), 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(device_, &ici, nullptr, &touch_img_) != VK_SUCCESS) {
            TouchReleaseAtlas();
            return false;
        }
        vkGetImageMemoryRequirements(device_, touch_img_, &req);
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = FindMemory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = touch_img_;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = VK_FORMAT_R8G8B8A8_UNORM;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkAllocateMemory(device_, &ai, nullptr, &touch_mem_) != VK_SUCCESS ||
            vkBindImageMemory(device_, touch_img_, touch_mem_, 0) != VK_SUCCESS ||
            vkCreateImageView(device_, &vci, nullptr, &touch_view_) != VK_SUCCESS) {
            TouchReleaseAtlas();
            return false;
        }
        CmdImageBarrier(cmd_, touch_img_, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {uint32_t(w), uint32_t(h), 1};
        vkCmdCopyBufferToImage(cmd_, touch_stage_, touch_img_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        CmdImageBarrier(cmd_, touch_img_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        VkDescriptorImageInfo ii{touch_sampler_, touch_view_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        wr.dstSet = touch_set_;
        wr.descriptorCount = 1;
        wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wr.pImageInfo = &ii;
        vkUpdateDescriptorSets(device_, 1, &wr, 0, nullptr);
        touch_aw_ = w;
        touch_ah_ = h;
        static int logged = 0;
        if (logged++ < 5) LOGI(kTag, "touch controls: atlas %dx%d uploaded", w, h);
        return true;
    }
    // Recorder (PresentSlot): draws the controls onto swapchain image `idx`, now in `layout`. False when nothing was
    // drawn (the caller makes the image ready to present itself).
    bool TouchDraw(uint32_t idx, VkImage sc, VkImageLayout layout) {
        if (!dsr::GetRuntime().config.touch_gpu || touch_failed_) return false;
        int aw = 0, ah = 0, vw = 1, vh = 1;
        const uint64_t ver =
            dsr::platform::TakeTouchOverlay(touch_ver_, &touch_atlas_, &aw, &ah, &touch_quads_, &vw, &vh);
        if (ver == 0) return false;  // Java has not sent its controls (yet)
        if (!TouchInit()) return false;
        if (ver != touch_ver_) {
            touch_ver_ = ver;  // not retried if it fails (until the next atlas)
            if (!TouchUpload(aw, ah)) LOGW(kTag, "touch controls: atlas %dx%d could not be uploaded", aw, ah);
            touch_atlas_.clear();
            touch_atlas_.shrink_to_fit();
        }
        const size_t n = touch_quads_.size() / 9;
        if (!n || !touch_img_ || idx >= sc_images_.size()) return false;
        if (touch_fbs_.size() != sc_images_.size()) {
            TouchReleaseSwapchain();
            touch_fbs_.assign(sc_images_.size(), VK_NULL_HANDLE);
            touch_sc_views_.assign(sc_images_.size(), VK_NULL_HANDLE);
        }
        if (!touch_fbs_[idx]) {
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vci.image = sc;
            vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vci.format = sc_format_;
            vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            if (vkCreateImageView(device_, &vci, nullptr, &touch_sc_views_[idx]) != VK_SUCCESS) return false;
            VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
            fi.renderPass = touch_rp_;
            fi.attachmentCount = 1;
            fi.pAttachments = &touch_sc_views_[idx];
            fi.width = sc_extent_.width;
            fi.height = sc_extent_.height;
            fi.layers = 1;
            if (vkCreateFramebuffer(device_, &fi, nullptr, &touch_fbs_[idx]) != VK_SUCCESS) return false;
        }
        CmdImageBarrier(cmd_, sc, layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        const VkRect2D area{{0, 0}, sc_extent_};
        VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        bi.renderPass = touch_rp_;
        bi.framebuffer = touch_fbs_[idx];
        bi.renderArea = area;
        vkCmdBeginRenderPass(cmd_, &bi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, touch_pipe_);
        vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, touch_layout_, 0, 1, &touch_set_, 0, nullptr);
        const VkViewport vp{0.0f, 0.0f, float(sc_extent_.width), float(sc_extent_.height), 0.0f, 1.0f};
        vkCmdSetViewport(cmd_, 0, 1, &vp);
        vkCmdSetScissor(cmd_, 0, 1, &area);
        const float sx = 2.0f / float(vw), sy = 2.0f / float(vh);
        const float su = 1.0f / float(std::max(1, touch_aw_)), sv = 1.0f / float(std::max(1, touch_ah_));
        for (size_t i = 0; i < n; i++) {
            const float* q = &touch_quads_[i * 9];
            if (q[8] <= 0.0f) continue;
            const float push[12] = {q[0] * sx - 1.0f, q[1] * sy - 1.0f, q[2] * sx - 1.0f, q[3] * sy - 1.0f,
                                    q[4] * su,        q[5] * sv,        q[6] * su,        q[7] * sv,
                                    std::min(1.0f, q[8]), 0.0f, 0.0f, 0.0f};
            vkCmdPushConstants(cmd_, touch_layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                               sizeof(push), push);
            vkCmdDraw(cmd_, 4, 1, 0, 0);
        }
        vkCmdEndRenderPass(cmd_);
        InvalidateBoundState();
        return true;
    }

    // ---- post-processing of the enlarged 3D picture: FXAA 3.11 and FSR 1 (from pull request #47 by fernanfez00) ---
    // When the 3D picture is enlarged into a sharp image (SharpEnlarge), FXAA (settings fxaa: 1 fast, 2 quality) runs
    // on it at the render size first, and FSR 1 (settings fsr: EASU edge-adaptive upscaling, then RCAS sharpening)
    // replaces the bilinear blit. Fragment passes over a full-screen triangle in render pass objects (every driver has
    // them): no compute, no storage images. FXAA's SPIR-V is checked in (postfx_spv.h); FSR's is compiled from
    // src/hle/nvn/shaders at build time (DSR_HAVE_FSR1; without glslc the build leaves FSR out).
    enum PostKind { kPostFxaaFast, kPostFxaaQuality, kPostEasu, kPostRcas, kPostKinds };
    struct PostPipe {
        VkPipeline pipe = VK_NULL_HANDLE;
        VkRenderPass rp = VK_NULL_HANDLE;
        VkFormat fmt = VK_FORMAT_UNDEFINED;
        int kind = 0;
    };
    struct PostJob {  // one pass, as queued for the recorder
        VkPipeline pipe;
        VkRenderPass rp;
        VkFramebuffer fb;
        VkImageView src_view;
        uint32_t w, h, push_size;
        uint32_t push[20];
    };
    VkShaderModule post_vs_ = VK_NULL_HANDLE, post_fsr_vs_ = VK_NULL_HANDLE, post_fs_[kPostKinds] = {};
    VkDescriptorSetLayout post_set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout post_layout_ = VK_NULL_HANDLE;
    VkSampler post_sampler_ = VK_NULL_HANDLE;
    std::vector<PostPipe> post_pipes_;
    bool post_ready_ = false, post_failed_ = false, fsr_ready_ = false;
    Image post_fxaa_img_;  // FXAA's output at the game's render size
    Image post_fsr_tmp_;   // EASU's output (RCAS reads it)
    uint64_t post_frames_ = 0;
    static uint32_t FloatBits(float v) {
        uint32_t u;
        memcpy(&u, &v, sizeof(u));
        return u;
    }
    // Linear-light formats (sRGB views and float formats sample as linear values): FXAA works in gamma 2.0 space.
    static bool PostPerceptual(VkFormat f) {
        switch (f) {
            case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
            case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
            case VK_FORMAT_R32G32B32A32_SFLOAT:
                return true;
            default:
                return false;
        }
    }
    bool PostInit() {
        if (post_ready_) return true;
        if (post_failed_) return false;
        post_failed_ = true;  // until everything below is made
        if (props_.limits.maxPushConstantsSize < 80) {
            LOGW(kTag, "post-processing off: push constants of %u bytes only", props_.limits.maxPushConstantsSize);
            return false;
        }
        auto module = [&](const void* code, size_t bytes, VkShaderModule* out) {
            VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            ci.codeSize = bytes;
            ci.pCode = reinterpret_cast<const uint32_t*>(code);
            return vkCreateShaderModule(device_, &ci, nullptr, out) == VK_SUCCESS;
        };
        namespace sp = postfx_spv;
        if (!module(sp::kFullscreenVert, sp::kFullscreenVertSize, &post_vs_) ||
            !module(sp::kFxaaFastFrag, sp::kFxaaFastFragSize, &post_fs_[kPostFxaaFast]) ||
            !module(sp::kFxaaQualityFrag, sp::kFxaaQualityFragSize, &post_fs_[kPostFxaaQuality])) {
            LOGW(kTag, "post-processing off: a shader module could not be made");
            return false;
        }
#ifdef DSR_HAVE_FSR1
        {
            const bool half = dsr::GetRuntime().config.fsr_half;
            fsr_ready_ = module(kFsr1VertSpv, sizeof kFsr1VertSpv, &post_fsr_vs_) &&
                         (half ? module(kFsr1EasuSpv, sizeof kFsr1EasuSpv, &post_fs_[kPostEasu])
                               : module(kFsr1EasuFullSpv, sizeof kFsr1EasuFullSpv, &post_fs_[kPostEasu])) &&
                         (half ? module(kFsr1RcasSpv, sizeof kFsr1RcasSpv, &post_fs_[kPostRcas])
                               : module(kFsr1RcasFullSpv, sizeof kFsr1RcasFullSpv, &post_fs_[kPostRcas]));
            if (fsr_ready_ && dsr::GetRuntime().config.fsr)
                LOGI(kTag, "FSR 1 shaders: %s", half ? "half precision (fsr_half 1)" : "full precision (fsr_half 0)");
        }
#endif
        VkDescriptorSetLayoutBinding bind{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
                                          nullptr};
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = 1;
        li.pBindings = &bind;
        if (vkCreateDescriptorSetLayout(device_, &li, nullptr, &post_set_layout_) != VK_SUCCESS) return false;
        VkPushConstantRange pr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 80};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &post_set_layout_;
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &pr;
        if (vkCreatePipelineLayout(device_, &pl, nullptr, &post_layout_) != VK_SUCCESS) return false;
        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.maxLod = 0.0f;
        sci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        if (vkCreateSampler(device_, &sci, nullptr, &post_sampler_) != VK_SUCCESS) return false;
        post_failed_ = false;
        post_ready_ = true;
        LOGI(kTag, "post-processing ready: FXAA fast / quality%s", fsr_ready_ ? ", FSR 1" : " (FSR 1 not in this build)");
        return true;
    }
    // Whether the passes can work on `f` (sampled or drawn): a filterable, drawable plain 2D colour image.
    bool PostFxUsable(const Image& f) {
        if (!PostInit()) return false;
        constexpr VkFormatFeatureFlags kNeed = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                               VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                                               VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
        return f.type == VK_IMAGE_TYPE_2D && f.levels == 1 && f.layers == 1 && f.aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
               (f.features & kNeed) == kNeed;
    }
    // An image like `f` at w x h in `slot`, made (again) when its size or format changed; retired like any image.
    bool PostEnsureImage(Image& slot, const Image& f, int w, int h) {
        if (slot.image && slot.width == w && slot.height == h && slot.vk_format == f.vk_format) return true;
        if (slot.image) DestroyImage(slot);
        Image n;
        n.vk_format = f.vk_format;
        n.nvn_format = f.nvn_format;
        n.target = kTarget2D;
        n.type = VK_IMAGE_TYPE_2D;
        n.width = w;
        n.height = h;
        n.aspect = f.aspect;
        n.features = f.features;
        if (!AllocImage(n, false, false, &n.image, &n.memory)) return false;
        n.serial = ++image_serial_;
        slot = n;
        LOGI(kTag, "post-processing image %dx%d (format %d)", w, h, int(slot.vk_format));
        return true;
    }
    VkPipeline PostPipeline(int kind, VkFormat fmt, VkRenderPass* rp_out) {
        for (const PostPipe& pp : post_pipes_)
            if (pp.kind == kind && pp.fmt == fmt) {
                *rp_out = pp.rp;
                return pp.pipe;
            }
        if (!post_fs_[kind]) return VK_NULL_HANDLE;
        const VkAttachmentLoadOp dont_care = VK_ATTACHMENT_LOAD_OP_DONT_CARE;  // every pass covers its whole target
        VkRenderPass rp = MakeRenderPass(&fmt, 1, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, &dont_care,
                                         VK_ATTACHMENT_LOAD_OP_LOAD);
        if (!rp) return VK_NULL_HANDLE;
        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = kind == kPostEasu || kind == kPostRcas ? post_fsr_vs_ : post_vs_;
        stages[0].pName = "main";
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = post_fs_[kind];
        stages[1].pName = "main";
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState att{};
        att.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                             VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1;
        cb.pAttachments = &att;
        const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = 2;
        dy.pDynamicStates = dyn;
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        ci.stageCount = 2;
        ci.pStages = stages;
        ci.pVertexInputState = &vi;
        ci.pInputAssemblyState = &ia;
        ci.pViewportState = &vp;
        ci.pRasterizationState = &rs;
        ci.pMultisampleState = &ms;
        ci.pColorBlendState = &cb;
        ci.pDynamicState = &dy;
        ci.layout = post_layout_;
        ci.renderPass = rp;
        VkPipeline pipe = VK_NULL_HANDLE;
        if (vkCreateGraphicsPipelines(device_, pipeline_cache_, 1, &ci, nullptr, &pipe) != VK_SUCCESS) {
            LOGW(kTag, "post-processing pipeline %d (format %d) failed", kind, int(fmt));
            pipe = VK_NULL_HANDLE;
        }
        post_pipes_.push_back({pipe, rp, fmt, kind});
        *rp_out = rp;
        return pipe;
    }
    VkFramebuffer PostFramebuffer(VkRenderPass rp, VkImageView view, uint32_t w, uint32_t h) {
        // Cached like the draws' framebuffers (forgotten when the view is destroyed with its image: ReapRetired).
        std::vector<uint64_t> key{reinterpret_cast<uint64_t>(rp), uint64_t(w) << 32 | h, reinterpret_cast<uint64_t>(view)};
        {
            std::lock_guard<std::mutex> lk(fb_mutex_);
            auto it = fb_cache_.find(key);
            if (it != fb_cache_.end()) return it->second;
        }
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fi.renderPass = rp;
        fi.attachmentCount = 1;
        fi.pAttachments = &view;
        fi.width = w;
        fi.height = h;
        fi.layers = 1;
        VkFramebuffer fb = VK_NULL_HANDLE;
        if (vkCreateFramebuffer(device_, &fi, nullptr, &fb) != VK_SUCCESS) return VK_NULL_HANDLE;
        std::lock_guard<std::mutex> lk(fb_mutex_);
        fb_cache_.emplace(std::move(key), fb);
        return fb;
    }
    // Recorder thread: a descriptor set of post_set_layout_ from the slot's pool (a full pool continues in another).
    bool AllocPostSet(VkDescriptorSet* set) {
        VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &post_set_layout_;
        for (int tries = 0; tries < 3; tries++) {
            dai.descriptorPool = desc_pool_;
            if (vkAllocateDescriptorSets(device_, &dai, set) == VK_SUCCESS) return true;
            Slot& sl = slots_[rec_slot_];
            if (sl.extra_used >= sl.extra_pools.size()) {
                const VkDescriptorPool np = MakeDescriptorPool();
                if (!np) return false;
                sl.extra_pools.push_back(np);
                desc_pools_added_++;
            }
            desc_pool_ = sl.extra_pools[sl.extra_used++];
        }
        return false;
    }
    // Recorder thread: one full-target pass sampling job.src_view.
    void RecordPostPass(VkCommandBuffer cb, const PostJob& j) {
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (!AllocPostSet(&set)) {
            LogOnce("postfx_set", "post-processing: no descriptor set");
            return;
        }
        VkDescriptorImageInfo ii{post_sampler_, j.src_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        wr.dstSet = set;
        wr.descriptorCount = 1;
        wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wr.pImageInfo = &ii;
        vkUpdateDescriptorSets(device_, 1, &wr, 0, nullptr);
        const VkRect2D area{{0, 0}, {j.w, j.h}};
        VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        bi.renderPass = j.rp;
        bi.framebuffer = j.fb;
        bi.renderArea = area;
        vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, j.pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, post_layout_, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cb, post_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, j.push_size, j.push);
        const VkViewport vp{0.0f, 0.0f, float(j.w), float(j.h), 0.0f, 1.0f};
        vkCmdSetViewport(cb, 0, 1, &vp);
        vkCmdSetScissor(cb, 0, 1, &area);
        vkCmdDraw(cb, 3, 1, 0, 0);
        vkCmdEndRenderPass(cb);
        // The pass bound its own pipeline, sets, dynamic state and push constants: the draws' cached state is stale.
        InvalidateBoundState();
    }
    // One pass: `src` (sampled) into `dst` (drawn), both whole. False (nothing recorded) when it cannot be done.
    bool PostPass(int kind, Image& src, Image& dst, const uint32_t* push, uint32_t push_words) {
        VkRenderPass rp = VK_NULL_HANDLE;
        const VkPipeline pipe = PostPipeline(kind, dst.vk_format, &rp);
        if (!pipe) return false;
        static const uint8_t kIdentity[4] = {2, 3, 4, 5};
        Transition(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        Transition(dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        const VkImageView sv = View(src, VK_IMAGE_VIEW_TYPE_2D, 0, 1, 1, src.aspect, kIdentity);
        const VkImageView dv = AttachmentView(dst);
        const VkFramebuffer fb = dv ? PostFramebuffer(rp, dv, uint32_t(dst.width), uint32_t(dst.height)) : VK_NULL_HANDLE;
        if (!sv || !fb) return false;
        PostJob j{};
        j.pipe = pipe;
        j.rp = rp;
        j.fb = fb;
        j.src_view = sv;
        j.w = uint32_t(dst.width);
        j.h = uint32_t(dst.height);
        j.push_size = push_words * 4;
        memcpy(j.push, push, push_words * 4);
        Rec([this, j](VkCommandBuffer cb) { RecordPostPass(cb, j); });
        dst.written = true;
        // The next user of `dst` either samples it (a layout change: Transition's barrier) or draws into it in the same
        // layout (the HUD), which needs a barrier first (BeginRendering).
        dst.attach_unsynced = true;
        return true;
    }
    // FXAA / FSR 1 for the 3D picture `src` enlarged into the sharp image `dst`; false: not done (the plain blit).
    bool PostEnlarge(Image& src, Image& dst) {
        const dsr::RuntimeConfig& c = dsr::GetRuntime().config;
        if (!c.fxaa && !c.fsr) return false;
        if (!PostFxUsable(src) || !PostFxUsable(dst)) {
            LogOnce("postfx_fmt", "post-processing: the frame (format %d) cannot be filtered here: plain blit", src.nvn_format);
            return false;
        }
        // FXAA alone into an image of the picture's own size: straight into it, one pass (no FXAA image then a blit).
        if (c.fxaa && !c.fsr && dst.width == src.width && dst.height == src.height) {
            const uint32_t push[1] = {PostPerceptual(src.vk_format) ? 1u : 0u};
            if (PostPass(c.fxaa >= 2 ? kPostFxaaQuality : kPostFxaaFast, src, dst, push, 1)) {
                if (post_frames_++ == 0)
                    LOGI(kTag, "post-processing active: %s in one pass, %dx%d", c.fxaa >= 2 ? "FXAA quality" : "FXAA fast",
                         src.width, src.height);
                return true;
            }
        }
        Image* in = &src;
        if (c.fxaa && PostEnsureImage(post_fxaa_img_, src, src.width, src.height)) {
            const uint32_t push[1] = {PostPerceptual(src.vk_format) ? 1u : 0u};
            if (PostPass(c.fxaa >= 2 ? kPostFxaaQuality : kPostFxaaFast, src, post_fxaa_img_, push, 1)) in = &post_fxaa_img_;
        }
        bool done = false;
        if (c.fsr && fsr_ready_ && PostEnsureImage(post_fsr_tmp_, dst, dst.width, dst.height)) {
            // AMD's ffxFsrPopulateEasuConstants with the whole image as input; RCAS at 70% sharpness (PR #47's default).
            const float iw = float(in->width), ih = float(in->height), ow = float(dst.width), oh = float(dst.height);
            const uint32_t easu[16] = {FloatBits(iw / ow), FloatBits(ih / oh), FloatBits(0.5f * iw / ow - 0.5f),
                                       FloatBits(0.5f * ih / oh - 0.5f), FloatBits(1.0f / iw), FloatBits(1.0f / ih),
                                       FloatBits(1.0f / iw), FloatBits(-1.0f / ih), FloatBits(-1.0f / iw),
                                       FloatBits(2.0f / ih), FloatBits(1.0f / iw), FloatBits(2.0f / ih), FloatBits(0.0f),
                                       FloatBits(4.0f / ih), 0, 0};
            const float stops = 2.0f * (1.0f - 0.70f);  // 0 stops = the sharpest
            const uint32_t rcas[4] = {FloatBits(std::exp2(-stops)), 0, 0, 0};
            done = PostPass(kPostEasu, *in, post_fsr_tmp_, easu, 16) && PostPass(kPostRcas, post_fsr_tmp_, dst, rcas, 4);
        } else if (c.fsr && !fsr_ready_) {
            LogOnce("fsr_missing", "fsr: FSR 1 is not available (not in this build, or its shaders failed): plain blit");
        }
        if (!done && in == &src) return false;  // nothing applied: the caller's blit
        if (!done) SharpBlit(*in, dst);         // FXAA only: its result enlarged by the blit
        if (post_frames_++ == 0)
            LOGI(kTag, "post-processing active: %s%s, %dx%d -> %dx%d", in != &src ? (c.fxaa >= 2 ? "FXAA quality" : "FXAA fast") : "",
                 done ? (in != &src ? " + FSR 1" : "FSR 1") : " + blit", src.width, src.height, dst.width, dst.height);
        return true;
    }
    void SharpBlit(Image& from, Image& to) {
        Transition(from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        Transition(to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit b{};
        b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        b.srcOffsets[1] = {from.width, from.height, 1};
        b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        b.dstOffsets[1] = {to.width, to.height, 1};
        Rec([b, si = from.image, di = to.image](VkCommandBuffer cb) {
            vkCmdBlitImage(cb, si, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, di, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b,
                           VK_FILTER_LINEAR);
        });
        barriers_ += 2;
    }

    // ---- shadow_quality 0 (from PR #47) ----------------------------------------------------------------------------
    int shadow_skip_logged_ = 0;
    uint64_t shadow_draws_skipped_ = 0;
    // Depth images whose pass was left out as a shadow map: address and size, so a different image that later lands on
    // the same memory is not taken for one.
    std::unordered_set<uint64_t> shadow_maps_;
    static uint64_t ShadowMapKey(const Image& i) { return i.addr | (uint64_t(i.width) << 44); }

    // ---- skip_prepass (experimental, for Mali; from PR #47) --------------------------------------------------------
    // Frame captures: the world is drawn twice on the same depth buffer, first without colour (depth func LEQUAL,
    // write on), then with colour (LEQUAL, write off), the same draws. On a tile-based GPU the second pass needs no
    // prepass (hidden surface removal), so the first one only repeats the vertex work and the binning. A depth buffer
    // that had >= 16 depth-only draws last frame, >= 80% of them matched by a colour draw of the same mesh, is treated
    // this way this frame: its depth-only draws are left out and the matched colour draws write the depth. Colour
    // draws without a twin (decals, sky, overlays) keep the game's state.
    struct PrepassStat {
        uint32_t frame = 0, pre = 0, main = 0, matched = 0;
        bool learned = false;
    };
    std::unordered_map<uint64_t, PrepassStat> prepass_;
    std::unordered_set<uint64_t> prepass_keys_;  // this frame's depth-only draws (mesh identity + depth buffer)
    uint32_t prepass_keys_frame_ = ~0u;
    uint64_t prepass_skipped_ = 0, prepass_converted_ = 0, prepass_unmatched_ = 0, prepass_kept_ = 0;
    std::unordered_set<uint64_t> prepass_skip_keys_;  // this frame's depth-only draws left out (their twin writes depth)
    uint32_t prepass_skip_keys_frame_ = ~0u;
    static uint64_t PrepassKey(const DrawParams& p, uint64_t depth_addr) {
        uint64_t h = 1469598103934665603ull;
        const auto mix = [&h](uint64_t v) {
            h ^= v;
            h *= 1099511628211ull;
            h ^= h >> 29;
        };
        mix(depth_addr);
        mix(p.index_address);
        mix(uint64_t(p.count) | (uint64_t(p.index_type) << 40));
        mix(uint64_t(int64_t(p.base_vertex)));
        mix(uint64_t(uint32_t(p.mode)));
        mix(uint64_t(int64_t(p.first)));
        mix(uint64_t(uint32_t(p.instances)));
        return h;
    }

    // ---- skip_hidden (experimental; from PR #47, its level 1) ------------------------------------------------------
    // Frame captures (Mali-G57): most draws of the big world passes cover no pixel at all yet are still vertex-shaded
    // and tiled. Draws of the world passes get an occlusion query; its result (read when the submission has finished)
    // says whether the draw produced any sample. A draw that produced none twice running is left out, and is drawn
    // again (with a query) every kOccRetest frames (staggered by key), so something that comes into view shows up a few
    // frames late at most. A draw is recognised by its shaders, index data, vertex buffer and target width (not the
    // object's constants, which change every frame while the camera moves: draws sharing a mesh share a key, and the
    // key counts as hidden only when none of them produced a sample).
    struct OccState {
        uint32_t last_test = 0;  // frame of the last draw that had a query
        uint32_t last_seen = 0;
        uint8_t hidden = 0;      // consecutive tests with no samples
        bool veto = false;       // a draw of this key was drawn without a query: its visibility is unknown
        uint64_t test_seq = 0;   // gentle: the submission whose query result settles the last retest
    };
    static constexpr uint32_t kOccQueries = 2048;
    static constexpr uint8_t kOccHiddenTests = 2;
    static constexpr uint32_t kOccRetest = 3;
    std::unordered_map<uint64_t, OccState> occ_state_;
    uint32_t occ_frame_ = 0;
    uint64_t occ_skipped_ = 0, occ_queried_ = 0, occ_judged_ = 0, occ_woke_ = 0;
    std::vector<uint64_t> occ_results_;
    std::unordered_map<uint64_t, bool> occ_agg_;
    // Only opaque world geometry: indexed triangles (lists or strips), depth tested, into a depth target at least 256
    // wide, no stencil, no blending, writing colour or depth. Everything else (the game's own visibility tests, effects)
    // is always drawn.
    bool OccCandidate(const DrawParams& p, const std::vector<Image*>& colors, const Image* depth, bool shader_depth_test) {
        if (shader_depth_test || p.index_type < 0 || (p.mode != 4 && p.mode != 5) || p.count < 3) return false;
        if (!depth || depth->width < 256 || !st_.depth.depth_test || st_.depth.stencil_test) return false;
        if (st_.color.blend_enable != 0) return false;
        return st_.depth.depth_write || (!colors.empty() && colors[0] && (st_.channel.mask & 0xF) != 0);
    }
    bool OccKey(const DrawParams& p, const VertexInput& vin, uint32_t target_w, uint64_t* out) {
        if (!st_.program[0] || vin.bindings.empty()) return false;
        uint64_t h = 1469598103934665603ull;
        const auto mix = [&h](uint64_t v) {
            h ^= v;
            h *= 1099511628211ull;
            h ^= h >> 29;
        };
        mix(st_.program[0]->hash);
        mix(st_.program[1] ? st_.program[1]->hash : 0);
        mix(uint64_t(p.count) | (uint64_t(p.index_type) << 40) | (uint64_t(st_.depth.depth_write) << 48));
        mix(p.index_address);
        mix(uint64_t(int64_t(p.base_vertex)));
        mix(uint64_t(uint32_t(p.mode)));
        mix(st_.vertex_buffers[vin.bindings[0].binding].address);
        mix(uint64_t(target_w));
        *out = h;
        return true;
    }
    // skip_hidden 1 (gentle, the default): what popped in while the camera turns was geometry at the screen's edges,
    // hidden only because it was off screen, whose retest came 3 frames later and its result 2 more. Now:
    // - while the camera moves (its matrix, the first 64 bytes of a world draw's vertex constants, changed this
    //   frame or in the last kOccStillFrames frames) nothing is left out: every draw is drawn, with a query;
    // - a draw needs kOccGentleTests empty results in a row (not 2) before it is left out;
    // - a retested draw stays drawn (without a query) until its result is in, so it never blinks in for a frame.
    // skip_hidden 2 (aggressive) is the first version: more saving, more pop-in.
    static constexpr uint8_t kOccGentleTests = 4;
    static constexpr uint32_t kOccGentleRetest = 4;
    static constexpr uint32_t kOccStillFrames = 8;
    float occ_cam_[16] = {};
    uint32_t occ_cam_frame_ = ~0u;  // frame of the last camera sample
    uint32_t occ_still_ = 0;        // frames the camera has not moved
    uint64_t occ_moving_frames_ = 0, occ_kept_ = 0;
    // The camera of this frame's first world draw with a colour target: moved since the last sample?
    void OccCamera() {
        occ_cam_frame_ = occ_frame_;
        const BufferRange& c3 = st_.uniforms[0][0];
        if (!c3.address || c3.size < 64 || !GuestRangeValid(c3.address, 64)) return;
        float m[16];
        memcpy(m, reinterpret_cast<const void*>(c3.address), sizeof(m));
        bool moved = false;
        for (int i = 0; i < 16 && !moved; i++) {
            const float d = std::fabs(m[i] - occ_cam_[i]);
            moved = !(d <= 1e-4f * std::max(1.0f, std::fabs(m[i])));  // (NaN counts as moved)
        }
        memcpy(occ_cam_, m, sizeof(m));
        if (moved) occ_still_ = 0;
    }
    // 0: draw, 1: draw with a query, 2: leave out.
    int OccDecide(uint64_t key) {
        if (occ_state_.size() > 40000) occ_state_.clear();  // keys that never repeat: start over
        OccState& s = occ_state_[key];
        s.last_seen = occ_frame_;
        const bool gentle = dsr::GetRuntime().config.skip_hidden == 1;
        if (s.hidden >= (gentle ? kOccGentleTests : kOccHiddenTests)) {
            if (s.last_test == occ_frame_) return 1;  // every draw of this key on its retest frame
            if (gentle && occ_still_ < kOccStillFrames) {  // the camera moves: drawn, and tested again
                s.last_test = occ_frame_;
                s.test_seq = submit_seq_ + 1;
                occ_moving_frames_++;
                return 1;
            }
            if (gentle && s.test_seq > completed_seq_) {  // its retest's result is not in yet: stays drawn
                occ_kept_++;
                return 0;
            }
            // Retests staggered by key, so the hidden geometry does not all come back on the same frame.
            const uint32_t retest = gentle ? kOccGentleRetest : kOccRetest;
            const uint32_t since = occ_frame_ - s.last_test;
            if (since < retest || (occ_frame_ + uint32_t(key >> 7)) % retest != 0) return 2;
            s.test_seq = submit_seq_ + 1;
        }
        s.last_test = occ_frame_;
        return 1;
    }
    // The results of a finished submission's queries (its fence has signalled): render thread.
    void CollectOcclusion(Slot& sl) {
        const uint32_t n = std::min<uint32_t>(sl.occ_used, uint32_t(sl.occ_keys.size()));
        sl.occ_used = 0;
        if (!sl.occ || !n) {
            sl.occ_keys.clear();
            return;
        }
        std::vector<uint64_t>& res = occ_results_;
        res.assign(size_t(n) * 2, 0);
        const VkResult r = vkGetQueryPoolResults(device_, sl.occ, 0, n, res.size() * 8, res.data(), 16,
                                                 VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        if (r == VK_SUCCESS || r == VK_NOT_READY) {
            occ_agg_.clear();
            for (uint32_t i = 0; i < n; i++) {
                if (!res[size_t(i) * 2 + 1]) continue;  // never ran (the draw was dropped later)
                bool& vis = occ_agg_[sl.occ_keys[i]];
                vis = vis || res[size_t(i) * 2] != 0;
            }
            for (const auto& kv : occ_agg_) {
                auto it = occ_state_.find(kv.first);
                if (it == occ_state_.end()) continue;
                if (kv.second || it->second.veto) {
                    if (kv.second && it->second.hidden >= kOccHiddenTests) occ_woke_++;
                    it->second.hidden = 0;
                    it->second.veto = false;
                } else if (it->second.hidden < 255) {
                    it->second.hidden++;
                }
            }
        }
        sl.occ_keys.clear();
    }

    // A new frame: no sharp image in use.
    void SharpFrameEnd() {
        for (auto& [serial, e] : sharp_imgs_) e.active = e.started = false;
    }
    // post: the 3D picture is being enlarged (the HUD is about to be drawn on it, or none was): FXAA and FSR 1 apply.
    void SharpEnlarge(Image& src, Image& dst, bool post = true) {
        EndRendering();  // a blit or a pass cannot be recorded inside the open render pass
        if (post && PostEnlarge(src, dst)) return;
        Image* sh = &dst;
        Transition(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        Transition(*sh, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit b{};
        b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        b.srcOffsets[1] = {src.width, src.height, 1};
        b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        b.dstOffsets[1] = {sh->width, sh->height, 1};
        Rec([b, si = src.image, di = sh->image](VkCommandBuffer cb) {
            vkCmdBlitImage(cb, si, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, di, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b,
                           VK_FILTER_LINEAR);
        });
        barriers_ += 2;
    }
    // The game cleared or copied into image img: if this frame's HUD went into a sharp image, that is out of date
    // (the next HUD draw enlarges the frame again).
    void SharpWritten(const Image* img) {
        if (!img) return;
        auto it = sharp_imgs_.find(img->serial);
        if (it != sharp_imgs_.end()) it->second.active = false;
    }
    std::unordered_set<uint64_t> hud_box_logged_;
    uint64_t hud_full_screen_ = 0;
    uint64_t hud_draws_boxed_ = 0;
    // The player's HUD layout (hud_layout.h): a full-screen quad this frame marks the rest of it as a menu.
    bool hud_menu_seen_ = false;
    uint64_t hud_layout_draws_ = 0;
    uint64_t hud_zone_draws_[dsr::hud::kGroups] = {};
    bool hud_zone_logged_[dsr::hud::kGroups] = {};
    dsr::hud::ZoneMap hud_zones_;             // learned extents of the zones (render thread only)
    int hud_prev_group_ = -1;                 // zone of the last measured HUD draw of this frame
    uint64_t hud_prev_vs_ = 0;                // its vertex shader
    bool hud_splitting_ = false;              // HudSplit is drawing its pieces
    std::vector<int> hud_split_groups_;
    uint64_t hud_left_[3] = {};               // HUD draws left in place (cannot be read / no zone / after a menu draw)
    uint64_t hud_blind_joined_ = 0, hud_edge_joined_ = 0, hud_splits_ = 0;
    std::set<uint64_t> hud_left_logged_;
    int viewports_logged_ = 0;
    int image_binds_logged_ = 0;
    std::set<uint64_t> mismatch_logged_;
    std::set<int> unfilterable_logged_;
    // frame capture
    bool capture_active_ = false, capture_clock_started_ = false;
    int captures_done_ = 0;
    std::atomic<int64_t> capture_request_ms_{0};
    uint32_t capture_pass_ = 0, pass_draws_ = 0;
    uint64_t pass_fs_hash_ = 0, last_list_draws_ = 0, list_start_draws_ = 0;
    uint64_t pass_fs_addr_ = 0, pass_vs_addr_ = 0;
    std::chrono::steady_clock::time_point next_capture_;
    std::vector<Image*> pass_written_;
    std::string pass_tex_desc_, pass_ubo_desc_, pass_state_desc_;
    static constexpr uint32_t kMaxQueries = 2048;
    VkQueryPool query_pool_ = VK_NULL_HANDLE;
    static constexpr uint32_t kMaxTimestamps = 256;
    VkQueryPool ts_pool_ = VK_NULL_HANDLE;
    uint32_t ts_count_ = 0, ts_pass_[kMaxTimestamps] = {};
    uint64_t render_passes_ = 0, barriers_ = 0;
    std::map<int, uint64_t> pass_breaks_;
    std::map<std::string, uint64_t> sampled_breaks_;
    std::vector<uint32_t> query_pass_;
    uint64_t ubo_desc_draw_ = ~0ull;
    int world_draws_logged_ = 0;
    struct DrawImage {
        int stage, slot;
        Image* img;
    };
    std::vector<DrawImage> draw_images_;  // textures resolved for the current draw (captures only)
    uint64_t draw_images_draw_ = ~0ull;
    uint64_t tex_desc_draw_ = ~0ull;
    std::vector<CaptureItem> capture_items_;
    VkExtent2D no_attachment_extent_{0, 0};  // render area for a draw with no attachments (storage-only)
    uint64_t fast_draws_ = 0, big_checks_ = 0, big_changes_ = 0;
    FlatMap<std::pair<uint32_t, uint32_t>> index_ranges_;
    struct IndexMemo {
        uint32_t lo, hi;
        uint64_t token;  // geo_token_ it was found under
    };
    FlatMap<IndexMemo> index_memo_;
    VkPipelineCache pipeline_cache_ = VK_NULL_HANDLE;
    int new_pipelines_ = 0;
    int pvr_logged_ = 0;  // pvr_safe: pipelines logged before they were built
    double compile_ms_ = 0;
    std::unordered_set<uint64_t> viewport_keys_;
    std::set<std::string> view_mismatch_logged_;
    uint64_t view_standins_ = 0;
    int capture_draws_logged_ = 0;
    int geo_dumps_ = 0;
    std::unordered_map<uint64_t, uint64_t> snapshot_gen_;
    double exec_ms_ = 0, wait_ms_ = 0;
    VkDescriptorPool desc_pool_ = VK_NULL_HANDLE;

    void* window_ = nullptr;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    // adaptive_output (settings adaptive_output / adaptive_min / adaptive_max): the output resolution follows the GPU's
    // load while playing. "Output" is the sharp image (the HUD, menus and text, and what FXAA / FSR enlarge the 3D
    // picture into): its size goes down in steps of 0.85x (adaptive_max at the top, never under adaptive_min nor the
    // game's own render size) after 60 frames of GPU time over 95% of the frame period, and one step back up after
    // 360 frames under 65% (more if it keeps bouncing). Below the last step the sharp image is bypassed altogether
    // (adaptive_low_: no FXAA / FSR / sharp HUD, the game's frame is enlarged by the final blit). The swapchain keeps
    // its size (the blit scales to it), so no step remakes it. The game's own render resolution is fixed when it
    // starts (render_scale) and cannot change while it runs.
    bool adaptive_low_ = false;
    int adaptive_level_ = 0;  // 0 = top; AdaptiveSteps() = bypassed
    int adaptive_down_streak_ = 0, adaptive_up_streak_ = 0;
    int adaptive_up_need_ = 360;          // frames of headroom before going back up (grows when it bounces)
    uint64_t adaptive_up_at_ = 0;         // presented_ when it last went back up (0 = never)
    double adaptive_factor_ = 1.0;        // the swapchain's presentation scale: always 1 (see above)
    double AdaptiveFactor() const { return 1.0; }
    // The levels that keep a sharp image: 0 .. n-1. Level n is the bypass.
    int AdaptiveSteps() const {
        const dsr::RuntimeConfig& c = dsr::GetRuntime().config;
        const double lo = std::clamp(double(c.adaptive_min), 0.25, 1.0);
        const double hi = std::clamp(double(c.adaptive_max), lo, 1.0);
        int n = 1;
        while (n < 8) {
            const double sc = hi * std::pow(0.85, n);
            if (sc < lo - 1e-6 || double(sharp_full_h_) * sc < double(sharp_rh_) * 1.1) break;
            n++;
        }
        return n;
    }
    int last_game_w_ = 0, last_game_h_ = 0;  // the game's frame size last presented (logged when it changes)
    // The sharp images of another size go (they are made again, at the size now wanted, when next used).
    void SharpDropAll() {
        for (auto it = sharp_imgs_.begin(); it != sharp_imgs_.end();) {
            if (it->second.active) {
                ++it;
                continue;
            }
            DestroyImage(it->second.img);
            it = sharp_imgs_.erase(it);
        }
    }
    // Sets the output size for adaptive_level_ (or the full size when adaptive_output is off).
    void AdaptiveApplyLevel() {
        if (sharp_w_ <= 0 || sharp_full_h_ <= 0 || sharp_rw_ <= 0 || sharp_rh_ <= 0) return;
        const dsr::RuntimeConfig& c = dsr::GetRuntime().config;
        const bool on = c.adaptive_output;
        const int steps = on ? AdaptiveSteps() : 0;
        adaptive_level_ = on ? std::clamp(adaptive_level_, 0, steps) : 0;
        const bool low = on && adaptive_level_ >= steps;
        double scale = 1.0;
        if (on) {
            const double lo = std::clamp(double(c.adaptive_min), 0.25, 1.0);
            const double hi = std::clamp(double(c.adaptive_max), lo, 1.0);
            scale = hi * std::pow(0.85, std::min(adaptive_level_, steps - 1));  // bypassed: the last step's size
        }
        const int h = std::clamp(int(std::lround(double(sharp_full_h_) * scale)) & ~1, sharp_rh_, sharp_full_h_);
        const int w = std::min(4096, int(std::lround(double(h) * sharp_rw_ / sharp_rh_)) & ~1);
        const bool resized = h != sharp_h_ || w != sharp_w_;
        if (resized) {
            sharp_h_ = h;
            sharp_w_ = w;
            SharpDropAll();
        }
        if (resized || low != adaptive_low_) {
            adaptive_low_ = low;
            LOGI(kTag, "adaptive output: level %d of %d%s, output image %dx%d (GPU %.1f ms of %.1f ms)", adaptive_level_,
                 steps, low ? " (sharp HUD / FXAA / FSR bypassed)" : "", low ? sharp_rw_ : sharp_w_,
                 low ? sharp_rh_ : sharp_h_, dsr::GpuFrameMs(), 1000.0 / std::max(1, dsr::FrameRateNow()));
        }
    }
    // Once per presented frame (render thread).
    void AdaptiveOutputUpdate() {
        const dsr::RuntimeConfig& c = dsr::GetRuntime().config;
        const bool can = c.adaptive_output && sharp_w_ > 0 && sharp_full_h_ > 0 && sharp_rh_ > 0;
        if (c.adaptive_output && !can && presented_ > 60)
            LogOnce("adaptive_nosharp",
                    "adaptive output: nothing to adapt (it works on the sharp HUD / FXAA / FSR image: turn one of them on)");
        if (can) {
            if (!dsr::platform::IsPaused()) {
                const int steps = AdaptiveSteps();
                const double gpu = dsr::GpuFrameMs(), budget = 1000.0 / std::max(1, dsr::FrameRateNow());
                const bool want_down = gpu > 0 && gpu > budget * 0.95 && adaptive_level_ < steps;
                const bool want_up = gpu > 0 && gpu < budget * 0.65 && adaptive_level_ > 0;
                adaptive_down_streak_ = want_down ? adaptive_down_streak_ + 1 : 0;
                adaptive_up_streak_ = want_up ? adaptive_up_streak_ + 1 : 0;
                if (adaptive_down_streak_ >= 60) {
                    adaptive_down_streak_ = 0;
                    // Back under pressure soon after going up (within ~30 s): wait twice as long next time, so a
                    // scene on the edge does not change the size every few seconds.
                    adaptive_up_need_ = adaptive_up_at_ && presented_ - adaptive_up_at_ < 1800
                                            ? std::min(adaptive_up_need_ * 2, 2880) : 360;
                    adaptive_level_++;
                } else if (adaptive_up_streak_ >= adaptive_up_need_) {
                    adaptive_up_streak_ = 0;
                    adaptive_up_at_ = presented_;
                    adaptive_level_--;
                }
            }
            AdaptiveApplyLevel();  // also when min / max were edited in the menu while playing
        } else if (adaptive_level_ != 0 || adaptive_low_ || (sharp_w_ > 0 && sharp_h_ != sharp_full_h_)) {
            adaptive_level_ = 0;  // turned off: back to the full size
            adaptive_down_streak_ = adaptive_up_streak_ = 0;
            AdaptiveApplyLevel();
        }
        if (swapchain_ && std::fabs(AdaptiveFactor() - adaptive_factor_) > 0.001) swapchain_dirty_ = true;
    }
    std::atomic<bool> swapchain_dirty_{false};  // set by the recorder (acquire/present), read by the render thread
    VkExtent2D sc_extent_{};
    int window_fps_ = 0;  // the rate last given to ANativeWindow_setFrameRate
    int frame_w_ = 0, frame_h_ = 0;  // the game's presented frame the swapchain is sized for (compositor_scaling)
    std::vector<VkImage> sc_images_;

    DrawState st_;
    Shader no_fragment_;  // stands in for an absent pixel program (ok = false, no module)
    std::unordered_map<uint64_t, Image> images_;
    std::unordered_map<int, std::pair<VkFormat, VkFormatFeatureFlags>> format_cache_;
    std::unordered_map<VkFormat, bool> vertex_format_ok_;
    std::unordered_map<std::vector<uint32_t>, Shader, VecHash> shaders_;
    std::unordered_map<std::vector<uint32_t>, VkDescriptorSetLayout, VecHash> set_layouts_;
    std::unordered_map<std::vector<uint32_t>, VkPipelineLayout, VecHash> pipeline_layouts_;
    std::unordered_map<std::vector<uint32_t>, VkPipeline, VecHash> pipelines_;
    std::map<std::vector<uint32_t>, VkSampler> samplers_;
    // A texture -> buffer copy: the GPU copies into the slot's stream; once the slot's work has finished the
    // rows are written to game memory.
    struct Readback {
        VkDeviceSize off;
        uint64_t dst;
        size_t row, rows, depth, dst_stride, dst_image_stride;
        bool texture = false;  // dst is a texture's storage: written in its own layout (level 0, layer 0)
        TextureState tex{};
        int report = -1;       // 0: write the 32-bit `value`; 1: write a counter report {counter, timestamp}
        uint32_t value = 0;
        uint64_t image_uid = 0;  // texture write-backs: the image read (Image::uid)
    };
    struct Slot {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        bool pending = false;
        std::vector<Readback> readbacks;
        VkQueryPool ts = VK_NULL_HANDLE;  // GPU time of the submission (start, end)
        VkQueryPool occ = VK_NULL_HANDLE;  // skip_hidden: occlusion queries of the submission's draws
        uint32_t occ_used = 0;
        std::vector<uint64_t> occ_keys;    // the draw key of each query
        bool ts_written = false;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        std::vector<VkDescriptorPool> extra_pools;  // when `pool` fills up (recorder thread)
        std::vector<VkFramebuffer> framebuffers;    // render pass fallback: destroyed when the slot is reused
        uint64_t submits_queued = 0;                // render thread
        uint64_t draws = 0;                         // draws recorded into the submission (silent GPU fault check)
        uint32_t marker = 0;                        // the value its last submission writes to progress_buf_ (recorder)
        bool partial = false;                       // a list's earlier part (split_submit): GPU time counted with the rest
        uint64_t seq = 0;                           // submit_seq_ of its last submission
        std::atomic<uint64_t> submits_done{0};      // recorder, after vkQueueSubmit
        size_t extra_used = 0;
        VkBuffer stream = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        uint8_t* ptr = nullptr;
    };
    // Each frame makes two submissions (its command list, then the present): four slots let the next frame
    // record while the previous frame is still on the GPU (with two, it waited for the frame just submitted).
    static constexpr int kSlots = 4;
    Slot slots_[kSlots];
    int slot_ = 0;      // render thread: the slot being filled
    int rec_slot_ = 0;  // recorder: the slot whose descriptor pools it allocates from
    // Hashed fronts of the caches above (no allocation per lookup).
    FlatMap<VkSampler> samplers_fast_;
    FlatMap<Shader*> shaders_fast_;
    FlatMap<VkPipeline> pipelines_fast_;
    std::unordered_map<uint64_t, std::pair<std::vector<uint32_t>, VkDescriptorSetLayout>> set_layouts_fast_;
    VkDescriptorSetLayout last_pl_vs_ = VK_NULL_HANDLE, last_pl_fs_ = VK_NULL_HANDLE;
    VkPipelineLayout last_pl_ = VK_NULL_HANDLE;
    FlatMap<std::pair<VkDescriptorSet, VkDescriptorSet>> desc_cache_;
    // Descriptor sets kept across lists (most draws bind the same textures frame after frame): their own pool,
    // emptied when an image is destroyed (the GPU is idle then) or when it is full.
    VkDescriptorPool persist_pool_ = VK_NULL_HANDLE;
    FlatMap<std::pair<VkDescriptorSet, VkDescriptorSet>> persist_cache_;
    uint64_t persist_hits_ = 0, persist_resets_ = 0;
    uint64_t desc_reused_ = 0;
    VkPipeline bound_pipeline_ = VK_NULL_HANDLE;
    // Last recorded dynamic state, vertex/index bindings and push constants (skipped when unchanged).
    DynState dyn_{};
    bool dyn_valid_ = false;
    std::atomic<bool> persist_full_{false};  // set by the recorder; the render thread empties the pool
    uint64_t skipped_desc_ = 0, desc_pools_added_ = 0;
    std::pair<VkBuffer, VkDeviceSize> bound_vb_[16] = {};
    std::pair<VkBuffer, VkDeviceSize> bound_ib_ = {};
    VkIndexType bound_ib_type_ = VK_INDEX_TYPE_MAX_ENUM;
    float bound_push_[4] = {};
    bool push_valid_ = false;
    VkPipelineLayout bound_layout_ = VK_NULL_HANDLE;
    VkDescriptorSet bound_sets_[2] = {};
    uint32_t bound_dyn_[36] = {};
    uint32_t bound_dyn_count_ = 0;

    // diagnostics
    uint64_t last_video_present_ = 0, video_cadence_[5] = {};
    uint64_t presented_ = 0, drawn_ = 0, list_counter_ = 0, reuploads_ = 0;
    uint64_t image_serial_ = 0;
    int swapchains_created_ = 0, images_created_ = 0, clear_colors_logged_ = 0,
        target_sets_logged_ = 0, shaders_translated_ = 0, shader_failures_logged_ = 0, uploads_ = 0, flushes_ = 0,
        b2t_logged_ = 0, constants_logged_ = 0, handles_logged_ = 0;
    bool logged_first_image_ = false;
    std::map<std::string, uint64_t> skipped_;
    std::set<int> unknown_formats_, program_binds_logged_;
    std::map<int, Image*> fallbacks_;
    std::set<uint64_t> logged_clears_, logged_targets_;
    std::set<std::string> logged_once_, missing_ubo_logged_, ubo_binds_logged_;
    std::chrono::steady_clock::time_point last_report_ = std::chrono::steady_clock::now();
};

// The backend the game talks to: a VulkanBackend, replaced by a new one when the GPU is lost (see VulkanBackend::Lost).
// Execute and Present run on the render thread only, so the swap happens between two of its tasks. A replaced
// backend is kept (stopped, its GPU objects freed): another thread may still be inside one of its thread-safe calls.
class RecoveringBackend final : public Backend {
public:
    RecoveringBackend() : cur_(new VulkanBackend) {}
    const char* Name() const override { return "vulkan"; }
    void Execute(const CmdList& cmds) override { Current()->Execute(cmds); }
    void Present(const TexRef& texture) override { Current()->Present(texture); }
    void NoteGamePresent(int64_t fs, int64_t gp, int64_t slot) override {
        static_cast<Backend*>(Current())->NoteGamePresent(fs, gp, slot);
    }
    void RequestCapture(int delay_s) override { cur_.load(std::memory_order_acquire)->RequestCapture(delay_s); }
    void MarkTextureDirty(uint64_t addr) override { cur_.load(std::memory_order_acquire)->MarkTextureDirty(addr); }
    void SetTextureFrame(uint64_t addr, std::shared_ptr<const std::vector<uint8_t>> rgba, int w, int h) override {
        cur_.load(std::memory_order_acquire)->SetTextureFrame(addr, std::move(rgba), w, h);
    }

private:
    VulkanBackend* Current() {
        VulkanBackend* b = cur_.load(std::memory_order_relaxed);
        if (b->Lost()) return Replace(b, b->LostReason() == VulkanBackend::kLostTest ? "test_gpu_lost"
                                         : b->LostReason() == VulkanBackend::kLostHung ? "the GPU hung"
                                         : b->LostReason() == VulkanBackend::kLostSilent
                                               ? "the GPU stopped running work (a fault the driver did not report)"
                                                                                       : "the GPU device was lost");
        // A renderer made after a loss that could not start (the driver not ready yet): tried again, a few times.
        if (generation_ > 1 && failed_tries_ < 10 && b->InitFailed() &&
            std::chrono::steady_clock::now() - made_ > std::chrono::seconds(2)) {
            failed_tries_++;
            return Replace(b, "the new renderer could not start");
        }
        return b;
    }
    VulkanBackend* Replace(VulkanBackend* old, const char* why) {
        generation_++;
        LOGW(kTag, "GPU recovery %d: %s, restarting the renderer", generation_ - 1, why);
        // Told on screen (not for the test setting): the picture may have frozen for a few seconds.
        if (old->LostReason() != VulkanBackend::kLostTest && old->LostReason() != 0) {
            const auto now = std::chrono::steady_clock::now();
            recent_.push_back(now);
            while (!recent_.empty() && now - recent_.front() > std::chrono::minutes(10)) recent_.erase(recent_.begin());
            // Shown once the new renderer has a frame on screen: a notice is drawn by Android with the GPU, and
            // while the old renderer's work still holds the GPU it would stall the app's UI thread with it.
            PendingNotice().store(recent_.size() >= 3
                                      ? "The GPU driver keeps failing: the renderer was restarted again. Lowering the "
                                        "render scale, the FPS cap or turning off experimental GPU settings may help."
                                      : "GPU driver error: the renderer was restarted.",
                                  std::memory_order_release);
        }
        const DrawState st = old->TakeState();
        old->Abandon();
        retired_.push_back(old);
        VulkanBackend* n = new VulkanBackend;
        n->SetGeneration(generation_);
        n->AdoptState(st);
        old->HandOverTableCopies(n);
        made_ = std::chrono::steady_clock::now();
        cur_.store(n, std::memory_order_release);
        return n;
    }
    std::atomic<VulkanBackend*> cur_;
    std::vector<VulkanBackend*> retired_;
    int generation_ = 1, failed_tries_ = 0;
    std::chrono::steady_clock::time_point made_{};
    std::vector<std::chrono::steady_clock::time_point> recent_;  // recoveries in the last 10 minutes
};

}  // namespace

Backend* CreatePlatformBackend() { return new RecoveringBackend; }

}  // namespace dsr::hle::nvn

#endif  // __ANDROID__
