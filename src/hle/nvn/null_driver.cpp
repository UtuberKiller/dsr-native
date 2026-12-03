// "Null" NVN driver: accepts every NVN call, tracks the object state the game reads back (sizes,
// mapped pointers, GPU addresses, texture dimensions), and renders nothing. It lets the game get past
// graphics initialization so the rest of the runtime can be exercised, and it is the skeleton the
// Vulkan backend will fill in.
//
// Functions not listed here still get a logging stub (see nvn.cpp); stubs of names containing
// "Initialize" or ending in "SetShaders" report success.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include <unordered_map>
#include <thread>

#include "common/platform.h"
#include "common/log.h"
#include "common/profiler.h"
#include "hle/nvn.h"
#include "hle/nvn/backend.h"
#include "runtime/runtime.h"
#include "hle/nvn/layout.h"
#include "hle/nvn/state.h"
#include "hle/nvn/shader_dump.h"
#include "hle/nvn/nvn_types.h"
#include "hle/fs.h"
#include "hle/game_steps.h"
#include "hle/os/os.h"

namespace dsr::hle::nvn {

// ---- formats ------------------------------------------------------------------------------------
FormatInfo GetFormatInfo(int f) {
    if (f >= 1 && f <= 4) return {1, 1, 1};     // R8*
    if (f >= 5 && f <= 9) return {1, 1, 2};     // R16*
    if (f >= 10 && f <= 12) return {1, 1, 4};   // R32*
    if (f >= 13 && f <= 16) return {1, 1, 2};   // RG8*
    if (f >= 17 && f <= 21) return {1, 1, 4};   // RG16*
    if (f >= 22 && f <= 24) return {1, 1, 8};   // RG32*
    if (f >= 25 && f <= 28) return {1, 1, 4};   // RGB8* (padded)
    if (f >= 29 && f <= 33) return {1, 1, 8};   // RGB16*
    if (f >= 34 && f <= 36) return {1, 1, 16};  // RGB32*
    if (f >= 37 && f <= 40) return {1, 1, 4};   // RGBA8*
    if (f >= 41 && f <= 45) return {1, 1, 8};   // RGBA16*
    if (f >= 46 && f <= 48) return {1, 1, 16};  // RGBA32*
    if (f == 49) return {1, 1, 1};              // STENCIL8
    if (f == 50) return {1, 1, 2};              // DEPTH16
    if (f >= 51 && f <= 53) return {1, 1, 4};   // DEPTH24, DEPTH32F, D24S8
    if (f == 54) return {1, 1, 8};              // D32F_S8
    if (f == 55 || f == 56) return {1, 1, 4};   // RGBX8/RGBA8 sRGB
    if (f >= 57 && f <= 60) return {1, 1, 2};   // RGBA4, RGB5, RGB5A1, RGB565
    if (f >= 61 && f <= 64) return {1, 1, 4};   // RGB10A2, R11G11B10F, RGB9E5
    if (f == 65 || f == 66 || f == 69 || f == 70 || f == 73 || f == 74) return {4, 4, 8};  // DXT1, RGTC1
    if (f >= 65 && f <= 80) return {4, 4, 16};  // DXT3/5, RGTC2, BPTC
    if (f >= 109 && f <= 112) return {1, 1, 4};   // RGBX8 (unorm, snorm, uint, sint)
    if (f >= 113 && f <= 117) return {1, 1, 8};   // RGBX16
    if (f >= 118 && f <= 120) return {1, 1, 16};  // RGBX32
    return {1, 1, 8};                           // unknown: generous
}

// Bumped when registered memory shrinks (a pool destroyed or re-created smaller): GuestRangeValid's per-thread
// caches (backend.h) start over.
std::atomic<uint64_t> g_pool_ranges_version{1};
namespace {
std::atomic<uint64_t> g_pool_ranges_added{0};  // pools created: refreshes the pool list, keeps the caches
std::atomic<uint64_t> g_pool_removed_stat{0}, g_range_evicted{0};
}  // namespace

namespace {
constexpr const char* kTag = "nvn.null";

Table<MemoryPoolState> g_pool_builders, g_pools;
Table<BufferState> g_buffer_builders, g_buffers;
Table<TextureState> g_texture_builders, g_textures;
std::mutex g_tex_addr_mutex;
std::unordered_map<uint64_t, TextureState> g_tex_by_addr;  // textures by storage address
Table<WindowState> g_window_builders, g_windows;
Table<QueueBuilderState> g_queue_builders;

size_t AlignUp(size_t v, size_t a) { return (v + a - 1) / a * a; }

// Exact Tegra block-linear (or pitch) size, so pool allocations and packaged data line up.
size_t StorageSize(const TextureState& t) { return AlignUp(std::max<size_t>(ComputeLayout(t).total, 512), 512); }

uintptr_t PoolBase(const void* pool) { return reinterpret_cast<uintptr_t>(g_pools.Copy(pool).storage); }

// ---- face texture diagnostics (see IsWatchedTexture) ----------------------------------------------------
struct Watched {
    uint64_t addr = 0;
    size_t size = 0;
    uint64_t hash = 0;
    int changes = 0;
};
std::mutex g_watch_mutex;
std::vector<Watched> g_watched;
std::atomic<int> g_watch_count{0};

uint64_t HashBytes(const uint8_t* p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i += 8) {
        uint64_t v;
        memcpy(&v, p + i, std::min<size_t>(8, n - i));
        h = (h ^ v) * 1099511628211ull;
    }
    return h;
}

// The guest code that called into NVN: return addresses up the guest's frame-record chain, as main+offset.
std::string GuestCallers(const void* host_frame) {
    const loader::Module& m = dsr::GetRuntime().main;
    std::string out;
    const uint64_t* fp = static_cast<const uint64_t*>(host_frame);
    const uintptr_t lo = reinterpret_cast<uintptr_t>(host_frame);
    for (int depth = 0; depth < 10 && fp; depth++) {
        const uintptr_t next = uintptr_t(fp[0]), ra = uintptr_t(fp[1]);
        if (m.Contains(ra)) {
            char buf[32];
            snprintf(buf, sizeof(buf), " main+0x%lx", (unsigned long)(ra - m.base()));
            out += buf;
        }
        // Frame records go up the same stack: stop at anything that does not.
        if (next <= uintptr_t(fp) || next > lo + (1u << 20) || (next & 15)) break;
        fp = reinterpret_cast<const uint64_t*>(next);
    }
    return out.empty() ? " (unknown)" : out;
}

void WatchTexture(const TextureState& t, uint64_t addr, const void* host_frame) {
    const size_t size = ComputeLayout(t).total;
    const int n = g_watch_count.fetch_add(1);
    MemoryPoolState pool = g_pools.Copy(t.pool);
    const uint64_t hash = GuestRangeValid(addr, size) ? HashBytes(reinterpret_cast<const uint8_t*>(addr), size) : 0;
    if (n < 24)
        LOGI(kTag, "face texture diagnostics: %dx%d format %d (flags 0x%x, levels %d, stride %d) created @%llx, pool flags "
             "0x%x, memory hash %016llx, from%s", t.width, t.height, t.format, t.flags, t.levels, t.stride,
             (unsigned long long)addr, pool.flags, (unsigned long long)hash, GuestCallers(host_frame).c_str());
    std::lock_guard<std::mutex> lk(g_watch_mutex);
    for (Watched& w : g_watched)
        if (w.addr == addr) {
            w = {addr, size, hash, 0};
            return;
        }
    if (g_watched.size() >= 8) g_watched.erase(g_watched.begin());
    g_watched.push_back({addr, size, hash, 0});
}

// ---- device ----------------------------------------------------------------------------------------
// Returns 0 so getters that fall back to it never hand garbage to the game.
uint64_t Nop() { return 0; }
// CPU reads of texture contents: not emulated (GPU-rendered contents never reach game memory this way).
uint64_t TexReadTexels(const void* tex) {
    static std::atomic<int> n{0};
    if (n++ < 4) LOGI(kTag, "nvnTextureReadTexels(%p): not emulated", tex);
    return 0;
}
bool True() { return true; }

bool DeviceInitialize(void* device, const void* builder) {
    LOGI(kTag, "nvnDeviceInitialize(%p) — null renderer (no GPU output yet)", device);
    return true;
}

void DeviceGetInteger(const void* device, int pname, int* v) {
    switch (pname) {
        case kApiMajorVersion: *v = 53; break;
        case kApiMinorVersion: *v = 105; break;
        case 2: *v = 14; break;       // uniform buffer bindings per stage
        case 3: *v = 65536; break;    // max uniform buffer size
        case kUniformBufferAlignment: *v = 256; break;
        case 5: *v = 8; break;        // color buffer bindings
        case 6: *v = 16; break;       // vertex buffer bindings
        case 7: *v = 4; break;        // transform feedback bindings
        case 8: *v = 16; break;       // storage buffer bindings per stage
        case 9: *v = 32; break;       // texture bindings per stage
        case 10: *v = 16; break;      // counter alignment
        case 11: case 12: case 13: *v = 4; break;
        case 14: *v = 16; break;      // vertex attributes
        case kTextureDescriptorSize: *v = 32; break;
        case kSamplerDescriptorSize: *v = 32; break;
        case 17: case 18: *v = 256; break;  // reserved texture/sampler descriptors
        case kCommandBufferCommandAlignment: *v = 4; break;
        case kCommandBufferControlAlignment: *v = 8; break;
        case 21: *v = 4096; break;    // min command size
        case 22: *v = 4096; break;    // min control size
        case 23: *v = 128; break;     // scratch scale factor minimum
        case 24: *v = 256; break;     // scratch scale factor recommended
        case 25: *v = 4096; break;    // scratch alignment
        case 26: *v = 128 * 1024; break;  // scratch granularity
        case 27: *v = 16; break;      // max anisotropy
        case 36: *v = 1 << 20; break; // max texture pool size
        case 37: *v = 4096; break;    // max sampler pool size
        case 38: *v = 16; break;      // max viewports
        case 39: *v = 4096; break;    // texture object page alignment
        case 43: *v = 256 * 1024; break;  // L2 size
        case 44: *v = 15; break;      // max texture levels
        case 45: *v = 2048; break;    // max texture layers
        case kLinearTextureStrideAlignment: *v = 32; break;
        case 57: *v = 128; break;     // linear render target stride alignment
        case 58: *v = 4096; break;    // memory pool page size
        case kQueueCommandMemoryDefaultSize: *v = 0x10000; break;
        default:
            // Leave the caller's pre-filled default untouched.
            LOGD(kTag, "nvnDeviceGetInteger: unknown pname %d (left at %d)", pname, *v);
            break;
    }
}

uint64_t DeviceGetTextureHandle(const void*, int texture_id, int sampler_id) {
    return (uint64_t(uint32_t(sampler_id)) << 20) | uint32_t(texture_id);
}
uint64_t DeviceGetImageHandle(const void*, int image_id) { return uint32_t(image_id); }
uint64_t DeviceGetSeparateHandle(const void*, int id) { return uint32_t(id); }
uint64_t DeviceGetTimestampNs(const void*) { return uint64_t(os::NowNs()); }

// ---- memory pools ------------------------------------------------------------------------------------
void PoolBuilderSetDefaults(void* b) { g_pool_builders.Reset(b); }
void PoolBuilderSetFlags(void* b, int flags) { g_pool_builders.Get(b).flags = flags; }
void PoolBuilderSetStorage(void* b, void* mem, size_t size) {
    auto& s = g_pool_builders.Get(b);
    s.storage = static_cast<uint8_t*>(mem);
    s.size = size;
}
std::mutex g_pool_range_mutex;
std::map<uintptr_t, size_t> g_pool_ranges;  // storage base -> size
// The memory that left the pool list, by the version it was removed under (g_pool_range_mutex): a thread that
// sees the version change drops only the cached blocks that overlapped it and keeps the rest. Destroying a few
// hundred pools at once (a level's assets unloaded) emptied every thread's cache, and the render thread then
// spent ~50 ms finding its pools again. A thread more than kRemovedLog versions behind starts over.
struct RemovedRange {
    uint64_t version;
    uintptr_t lo, hi;
};
constexpr size_t kRemovedLog = 4096;
RemovedRange g_removed_log[kRemovedLog];
void LogRemoved(uintptr_t lo, uintptr_t hi) {  // g_pool_range_mutex held
    const uint64_t v = ++g_pool_ranges_version;
    g_removed_log[v % kRemovedLog] = {v, lo, hi};
}

bool PoolInitialize(void* pool, const void* b) {
    MemoryPoolState s = g_pool_builders.Copy(b);
    g_pools.Get(pool) = s;
    if (s.storage) {
        std::lock_guard<std::mutex> lk(g_pool_range_mutex);
        auto [it, fresh] = g_pool_ranges.try_emplace(reinterpret_cast<uintptr_t>(s.storage), s.size);
        if (!fresh && it->second != s.size) {  // re-created at the same address without being destroyed
            if (s.size < it->second)
                LogRemoved(it->first + s.size, it->first + it->second);
            it->second = s.size;
        }
        // A new pool leaves every cached answer true: only the pool list is refreshed (on a thread's next miss),
        // the per-thread caches are kept (they were emptied on every pool the game created).
        g_pool_ranges_added.fetch_add(1, std::memory_order_release);
    }
    return true;
}
void PoolFinalize(void* pool) {
    MemoryPoolState s = g_pools.Copy(pool);
    if (s.storage) {
        std::lock_guard<std::mutex> lk(g_pool_range_mutex);
        const auto it = g_pool_ranges.find(reinterpret_cast<uintptr_t>(s.storage));
        if (it != g_pool_ranges.end()) {
            LogRemoved(it->first, it->first + it->second);
            g_pool_ranges.erase(it);
        }
        g_pool_removed_stat.fetch_add(1, std::memory_order_relaxed);
    }
    g_pools.Erase(pool);
}
void* PoolMap(const void* pool) { return g_pools.Copy(pool).storage; }
uint64_t PoolGetBufferAddress(const void* pool) { return PoolBase(pool); }
size_t PoolGetSize(const void* pool) { return g_pools.Copy(pool).size; }
int PoolGetFlags(const void* pool) { return g_pools.Copy(pool).flags; }

// ---- buffers -------------------------------------------------------------------------------------------
void BufferBuilderSetDefaults(void* b) { g_buffer_builders.Reset(b); }
void BufferBuilderSetStorage(void* b, const void* pool, int64_t offset, size_t size) {
    g_buffer_builders.Get(b) = {pool, offset, size};
}
// GPU address -> buffer size, so shader code handed over by address can be sized exactly.
std::mutex g_buffer_addr_mutex;
std::map<uint64_t, size_t> g_buffer_by_addr;

bool BufferInitialize(void* buf, const void* b) {
    BufferState s = g_buffer_builders.Copy(b);
    g_buffers.Get(buf) = s;
    std::lock_guard<std::mutex> lk(g_buffer_addr_mutex);
    g_buffer_by_addr[PoolBase(s.pool) + uint64_t(s.offset)] = s.size;
    return true;
}
// Size of the buffer region containing addr (0 if none).
size_t BufferBytesFrom(uint64_t addr) {
    std::lock_guard<std::mutex> lk(g_buffer_addr_mutex);
    auto it = g_buffer_by_addr.upper_bound(addr);
    if (it == g_buffer_by_addr.begin()) return 0;
    --it;
    if (addr >= it->first + it->second) return 0;
    return size_t(it->first + it->second - addr);
}

// nvnProgramSetShaders(program, count, const NVNshaderData*): NVNshaderData = { u64 code address; const
// void* control }. The code is kept per program for the backend (and dumped for offline work).
struct ShaderData {
    uint64_t address;
    const void* control;
};
// Stalled loads (issue #134): the game's main thread kept running a shader-bundle load (.vpo / .fpo programs,
// main+0x1bb83c in the Thor's version) while the loading screen never ended. Counted per 10 s: whether the same
// programs are made again and again (a load that is retried) or new ones (a load that is slow).
std::atomic<uint64_t> g_set_shaders{0}, g_set_shaders_again{0};
std::mutex g_set_shaders_mutex;
std::unordered_map<uint64_t, uint32_t> g_set_shaders_seen;  // code address -> times set
bool ProgramSetShaders(void* program, int count, const ShaderData* stages) {
    g_set_shaders.fetch_add(1, std::memory_order_relaxed);
    if (stages && count > 0) {
        std::lock_guard<std::mutex> lk(g_set_shaders_mutex);
        if (g_set_shaders_seen[stages[0].address]++) g_set_shaders_again.fetch_add(1, std::memory_order_relaxed);
    }
    for (int i = 0; i < count && stages; i++) {
        uint64_t a = stages[i].address;
        size_t n = BufferBytesFrom(a);
        if (!n || n > (4u << 20)) {
            // Not inside a known buffer: scan for the end-of-program self-branch (BRA to itself).
            n = 0;
            const uint64_t* q = reinterpret_cast<const uint64_t*>(a);
            for (size_t k = 0; a && k < 0x4000 / 8; k++)
                if ((q[k] & 0xFFFFFFFFFF0FFFFFull) == 0xE2400FFFFF07000Full) {
                    n = (k + 1) * 8;
                    break;
                }
        }
        // Control section: header word 5 is its size (magic 0x98761234).
        size_t control_size = 0;
        if (stages[i].control) {
            uint32_t hdr[6];
            memcpy(hdr, stages[i].control, sizeof(hdr));
            control_size = (hdr[0] == 0x98761234u && hdr[5] >= 24 && hdr[5] <= 0x10000) ? hdr[5] : 0x800;
        }
        // The whole GPU section (control header word 8) extends past the code; dump it so the location of
        // the compiler's constant pool (read by shaders as c[1]) can be found.
        size_t section = n;
        if (stages[i].control) {
            uint32_t hdr[9];
            memcpy(hdr, stages[i].control, sizeof(hdr));
            if (hdr[0] == 0x98761234u && hdr[8] > n && hdr[8] <= 0x10000 && GuestRangeValid(a, hdr[8])) section = hdr[8];
        }
        DumpShader(a, reinterpret_cast<const void*>(a), section, stages[i].control, control_size);
        if (a && n >= 0x88) {
            auto sc = std::make_shared<ShaderCode>();
            const uint8_t* p = reinterpret_cast<const uint8_t*>(a);
            sc->code.assign(p, p + n);
            sc->address = a;
            if (stages[i].control) {
                const uint8_t* c = static_cast<const uint8_t*>(stages[i].control);
                sc->control.assign(c, c + control_size);
                if (control_size >= 0x704) {
                    uint32_t csize, coff;
                    memcpy(&csize, c + 0x6fc, 4);
                    memcpy(&coff, c + 0x700, 4);
                    if (csize && csize <= 0x10000 && coff >= n && coff < 0x100000 && GuestRangeValid(a + coff, csize))
                        sc->constants.assign(p + coff, p + coff + csize);
                    static int logged = 0;
                    if (csize && logged < 6) {
                        logged++;
                        float f[2] = {};
                        if (sc->constants.size() >= 8) memcpy(f, sc->constants.data(), 8);
                        LOGI("nvn.null", "shader constants: %u bytes at +0x%x%s (%g, %g, ...)", csize, coff,
                             sc->constants.empty() ? " NOT READABLE" : "", f[0], f[1]);
                    }
                }
            }
            uint64_t h = 1469598103934665603ull;
            for (uint8_t c : sc->code) h = (h ^ c) * 1099511628211ull;
            sc->hash = h;
            uint32_t sph0;
            memcpy(&sph0, p + 0x30, 4);
            const uint32_t type = (sph0 >> 10) & 0xF;
            sc->stage = type == 1 ? 0 : type == 5 ? 1 : -1;
            SetProgramCode(program, std::move(sc));
        }
    }
    return true;
}
void BufferFinalize(void* buf) { g_buffers.Erase(buf); }
void* BufferMap(const void* buf) {
    BufferState s = g_buffers.Copy(buf);
    uintptr_t base = PoolBase(s.pool);
    return base ? reinterpret_cast<void*>(base + s.offset) : nullptr;
}
uint64_t BufferGetAddress(const void* buf) {
    BufferState s = g_buffers.Copy(buf);
    return PoolBase(s.pool) + uint64_t(s.offset);
}
size_t BufferGetSize(const void* buf) { return g_buffers.Copy(buf).size; }

// ---- textures --------------------------------------------------------------------------------------------
void TexBuilderSetDefaults(void* b) { g_texture_builders.Reset(b); }
void TexBuilderSetFlags(void* b, int v) { g_texture_builders.Get(b).flags = v; }
void TexBuilderSetTarget(void* b, int v) { g_texture_builders.Get(b).target = v; }
void TexBuilderSetWidth(void* b, int v) { g_texture_builders.Get(b).width = v; }
void TexBuilderSetHeight(void* b, int v) { g_texture_builders.Get(b).height = v; }
void TexBuilderSetDepth(void* b, int v) { g_texture_builders.Get(b).depth = v; }
void TexBuilderSetSize1D(void* b, int w) {
    auto& t = g_texture_builders.Get(b);
    t.width = w;
    t.height = t.depth = 1;
}
void TexBuilderSetSize2D(void* b, int w, int h) {
    auto& t = g_texture_builders.Get(b);
    t.width = w;
    t.height = h;
    t.depth = 1;
}
void TexBuilderSetSize3D(void* b, int w, int h, int d) {
    auto& t = g_texture_builders.Get(b);
    t.width = w;
    t.height = h;
    t.depth = d;
}
void TexBuilderSetLevels(void* b, int v) { g_texture_builders.Get(b).levels = v; }
void TexBuilderSetFormat(void* b, int v) { g_texture_builders.Get(b).format = v; }
void TexBuilderSetSamples(void* b, int v) { g_texture_builders.Get(b).samples = v; }
void TexBuilderSetStride(void* b, int64_t v) { g_texture_builders.Get(b).stride = int(v); }
void TexBuilderSetStorage(void* b, const void* pool, int64_t offset) {
    auto& t = g_texture_builders.Get(b);
    t.pool = pool;
    t.offset = offset;
}
void TexBuilderSetSwizzle(void* b, int r, int g, int bl, int a) {
    auto& t = g_texture_builders.Get(b);
    t.swizzle[0] = uint8_t(r);
    t.swizzle[1] = uint8_t(g);
    t.swizzle[2] = uint8_t(bl);
    t.swizzle[3] = uint8_t(a);
}
void TexBuilderSetPackagedData(void* b, const void* data) { g_texture_builders.Get(b).packaged_data = data; }
void TexBuilderSetPackagedLayout(void* b, const void* layout) {
    if (layout) memcpy(g_texture_builders.Get(b).packaged_layout, layout, 8);
}
size_t TexBuilderGetStorageSize(const void* b) { return StorageSize(g_texture_builders.Copy(b)); }
size_t TexBuilderGetStorageAlignment(const void* b) { return 512; }
int TexBuilderGetWidth(const void* b) { return g_texture_builders.Copy(b).width; }
int TexBuilderGetHeight(const void* b) { return g_texture_builders.Copy(b).height; }
int TexBuilderGetDepth(const void* b) { return g_texture_builders.Copy(b).depth; }
int TexBuilderGetLevels(const void* b) { return g_texture_builders.Copy(b).levels; }
int TexBuilderGetFormat(const void* b) { return g_texture_builders.Copy(b).format; }
int TexBuilderGetTarget(const void* b) { return g_texture_builders.Copy(b).target; }

bool TexInitialize(void* tex, const void* b) {
    TextureState t = g_texture_builders.Copy(b);
    // Textures built from a texture package: NVN copies the (already tiled) data into the storage.
    if (t.packaged_data && t.pool) {
        uint8_t* dst = reinterpret_cast<uint8_t*>(PoolBase(t.pool) + uint64_t(t.offset));
        const size_t n = ComputeLayout(t).total;
        if (dst && dst != t.packaged_data) memcpy(dst, t.packaged_data, n);
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 6)
            LOGI(kTag, "packaged texture %dx%dx%d format %d levels %d: %zu bytes, layout %02x %02x %02x %02x %02x %02x %02x %02x",
                 t.width, t.height, t.depth, t.format, t.levels, n, t.packaged_layout[0], t.packaged_layout[1],
                 t.packaged_layout[2], t.packaged_layout[3], t.packaged_layout[4], t.packaged_layout[5],
                 t.packaged_layout[6], t.packaged_layout[7]);
    }
    t.packaged_data = nullptr;
    g_textures.Get(tex) = t;
    // A new texture at this storage (the game reuses texture memory as it streams textures in): check the
    // memory at the texture's next use.
    if (t.pool) GetBackend().MarkTextureDirty(PoolBase(t.pool) + uint64_t(t.offset));
    if (t.pool) {
        std::lock_guard<std::mutex> lk(g_tex_addr_mutex);
        g_tex_by_addr[PoolBase(t.pool) + uint64_t(t.offset)] = t;
    }
    if (t.pool && t.width == 128 && t.height == 128 && t.format == 37 && t.target == kTarget2D)
        WatchTexture(t, PoolBase(t.pool) + uint64_t(t.offset), __builtin_frame_address(0));
    return true;
}

// The texture (storage address or NVNtexture object) the video decoder fills: its storage address, if it is
// a single-level-0-writable RGBA8 texture at least w x h. 0 otherwise.
uint64_t VideoTextureStorage(uint64_t addr, int w, int h) {
    TextureState t;
    {
        std::lock_guard<std::mutex> lk(g_tex_addr_mutex);
        auto it = g_tex_by_addr.find(addr);
        if (it != g_tex_by_addr.end()) t = it->second;
    }
    if (!t.pool) {
        // Not a storage address: an NVNtexture object (the movie decoder gets the game's texture object).
        t = g_textures.Copy(reinterpret_cast<const void*>(addr));
        if (!t.pool) return 0;
        addr = PoolBase(t.pool) + uint64_t(t.offset);
    }
    const FormatInfo fi = GetFormatInfo(t.format);
    if (fi.bytes_per_block != 4 || fi.block_w != 1 || fi.block_h != 1) return 0;
    if (t.width != w || t.height != h) return 0;
    return addr;
}
void TexFinalize(void* tex) {
    if (g_watch_count.load(std::memory_order_relaxed)) {
        const TextureState t = g_textures.Copy(tex);
        const uint64_t addr = t.pool ? PoolBase(t.pool) + uint64_t(t.offset) : 0;
        if (addr && IsWatchedTexture(addr))
            LOGI(kTag, "face texture diagnostics: %dx%d format %d @%llx finalized, from%s", t.width, t.height, t.format,
                 (unsigned long long)addr, GuestCallers(__builtin_frame_address(0)).c_str());
    }
    g_textures.Erase(tex);
}
int TexGetWidth(const void* t) { return g_textures.Copy(t).width; }
int TexGetHeight(const void* t) { return g_textures.Copy(t).height; }
int TexGetDepth(const void* t) { return g_textures.Copy(t).depth; }
int TexGetLevels(const void* t) { return g_textures.Copy(t).levels; }
int TexGetFormat(const void* t) { return g_textures.Copy(t).format; }
int TexGetSamples(const void* t) { return g_textures.Copy(t).samples; }
int TexGetTarget(const void* t) { return g_textures.Copy(t).target; }
size_t TexGetStorageSize(const void* t) { return StorageSize(g_textures.Copy(t)); }
uint64_t TexGetTextureAddress(const void* t) {
    TextureState s = g_textures.Copy(t);
    return PoolBase(s.pool) + uint64_t(s.offset);
}

// nvnTextureWriteTexels: the CPU writes linear texel data into the texture's (tiled) storage, as the
// real driver does. The backend notices the changed storage and re-uploads (video frames use this).
void TexWriteTexelsStrided(const void* tex, const void* /*view*/, const CopyRegion* region, const void* data,
                           int64_t row_stride, int64_t image_stride) {
    if (!tex || !region || !data) return;
    TextureState t = g_textures.Copy(tex);
    uint8_t* base = reinterpret_cast<uint8_t*>(PoolBase(t.pool) + uint64_t(t.offset));
    if (!t.pool || !base) return;
    const TextureLayout layout = ComputeLayout(t);
    if (layout.levels.empty()) return;
    const LevelLayout& l = layout.levels[0];
    const FormatInfo fi = GetFormatInfo(t.format);
    const bool is_3d = t.target == kTarget3D;
    const int w = std::max(0, region->width), h = std::max(1, region->height), d = std::max(1, region->depth);
    const uint32_t x_bytes = uint32_t(region->x / fi.block_w * fi.bytes_per_block);
    const uint32_t y = uint32_t(region->y / fi.block_h);
    const uint32_t w_bytes = uint32_t((w + fi.block_w - 1) / fi.block_w * fi.bytes_per_block);
    const uint32_t rows = uint32_t((h + fi.block_h - 1) / fi.block_h);
    if (x_bytes + w_bytes > uint32_t(l.row_bytes) || y + rows > uint32_t(l.rows)) return;
    const size_t row_pitch = row_stride > 0 ? size_t(row_stride) : w_bytes;
    const size_t slice_pitch = image_stride > 0 ? size_t(image_stride) : row_pitch * rows;
    const uint8_t* src = static_cast<const uint8_t*>(data);
    if (is_3d) {
        WriteLevelRegion(base + l.offset, l, layout.linear, x_bytes, y, uint32_t(region->z), w_bytes, rows,
                         uint32_t(d), src, row_pitch, slice_pitch);
    } else {  // array layers / cube faces are separate layers
        for (int z = 0; z < d; z++) {
            const int layer = region->z + z;
            if (layer < 0 || layer >= layout.layers) break;
            WriteLevelRegion(base + size_t(layer) * layout.layer_stride + l.offset, l, layout.linear, x_bytes, y, 0,
                             w_bytes, rows, 1, src + size_t(z) * slice_pitch, row_pitch, slice_pitch);
        }
    }
    GetBackend().MarkTextureDirty(uint64_t(reinterpret_cast<uintptr_t>(base)));
    if (IsWatchedTexture(uint64_t(reinterpret_cast<uintptr_t>(base))))
        LOGI(kTag, "face texture diagnostics: nvnTextureWriteTexels %dx%d into it, from%s", w, h,
             GuestCallers(__builtin_frame_address(0)).c_str());
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 4)
        LOGI(kTag, "nvnTextureWriteTexels %dx%d at %d,%d into %dx%d format %d", w, h, region->x, region->y, t.width,
             t.height, t.format);
}
void TexWriteTexels(const void* tex, const void* view, const CopyRegion* region, const void* data) {
    TexWriteTexelsStrided(tex, view, region, data, 0, 0);
}

// ---- queues ------------------------------------------------------------------------------------------------
void QueueBuilderSetDefaults(void* b) { g_queue_builders.Reset(b); }
void QueueBuilderSetCommandMemorySize(void* b, size_t s) { g_queue_builders.Get(b).command_memory = s; }
void QueueBuilderSetComputeMemorySize(void* b, size_t s) { g_queue_builders.Get(b).compute_memory = s; }
size_t QueueBuilderGetQueueMemorySize(const void* b) {
    QueueBuilderState s = g_queue_builders.Copy(b);
    return AlignUp(s.command_memory + s.compute_memory + 0x10000, 0x1000);
}
bool QueueInitialize(void* q, const void* b) {
    LOGI(kTag, "nvnQueueInitialize(%p)", q);
    return true;
}

// Present: pace to the configured rate (settings: 30 as on Switch, or 60), then let the backend show the
// window texture. Every 10 s, report what the game submitted per frame and how even the frame times were.
// Queue position of each window texture's latest present (window acquire syncs wait for it).
std::mutex g_present_seq_mutex;
std::map<std::pair<const void*, int>, uint64_t> g_present_seqs;
void NoteWindowTexturePresent(const void* window, int index, uint64_t seq) {
    std::lock_guard<std::mutex> lk(g_present_seq_mutex);
    g_present_seqs[{window, index}] = seq;
}
uint64_t WindowTexturePresentSeq(const void* window, int index) {
    std::lock_guard<std::mutex> lk(g_present_seq_mutex);
    auto it = g_present_seqs.find({window, index});
    return it == g_present_seqs.end() ? 0 : it->second;
}

void QueuePresentTexture(void* queue, void* window, int index) {
    using clock = std::chrono::steady_clock;
    static thread_local clock::time_point next = clock::now();
    static std::atomic<uint64_t> frames{0};
    static clock::time_point report = clock::now();
    static GpuStats last{};
    // In the background the game's render thread waits here, which holds the whole frame loop.
    const bool was_paused = dsr::platform::WaitWhilePaused() > 0;
    const int fps = dsr::FrameRateNow();  // 30 while a movie plays
    const auto frame = std::chrono::microseconds(1000000 / fps);
    auto now = clock::now();
    // Frame times (present to present): average, worst, and how many took over twice the target (hitches).
    static clock::time_point last_present = now;
    if (was_paused) {  // the pause is not a slow frame
        last_present = now;
        next = now;
    }
    static double ft_sum = 0, ft_max = 0;
    static uint64_t ft_n = 0, ft_hitches = 0;
    static double step_sum = 0;
    {
        const double ms = std::chrono::duration<double, std::milli>(now - last_present).count();
        last_present = now;
        if (!was_paused) dsr::platform::FrameGraphAdd(0, float(ms));
        ft_sum += ms;
        ft_max = std::max(ft_max, ms);
        ft_n++;
        if (ms > 2.0 * 1000.0 / fps) ft_hitches++;
        step_sum += dsr::GameFrameTime();  // set by the game's frame limiter (60 fps mode)

        // Diagnostics (a loading screen that never ends, G68 log: 90 s after a death with the loader threads idle):
        // once the game has drawn the world (a frame of 300+ draws), 12 s of light frames (under 200 draws: loading
        // screens, the title screen) log what every game thread is waiting in; again every 30 s while it lasts (4
        // times at most), until a frame of 200+ draws. A few log lines; nothing is measured on the way.
        static uint64_t last_draws = 0;
        static bool world_seen = false;
        static double light_s = 0, next_dump_s = 25;
        static int dumps = 0;
        const uint64_t draws = Stats().draws, frame_draws = draws - last_draws;
        last_draws = draws;
        if (frame_draws >= 300) world_seen = true;
        // The first load from the title screen counts too (Thor 19:07 log: a first load stalled with the loaders
        // idle and nothing logged, the world never drawn): before any world frame, after 25 s of light frames.
        // The stall experiment (issue #134, stall_kick): after 10 s of light frames, every game thread asleep on a
        // condition variable for 5 s or more is woken once. If a lost wake-up held the loading screen, loading goes
        // on: the first frame of 200+ draws after it is logged with the time since the kick.
        // Counted per screen: the title screen (7 draws a frame) is light too, and idling there must not use up the
        // kick before Continue; a change of 20+ draws a frame starts the count again (3 kicks at most a light spell).
        static bool kicked = false;
        static double kick_at_s = -1, screen_s = 0;
        static uint64_t screen_draws = 0;
        static int kicks = 0;
        if (frame_draws >= 200) {
            if (kick_at_s >= 0)
                LOGW(kTag, "stall experiment: a frame of %llu draws %.1f s after waking the condition variable sleepers "
                           "(the loading screen moved on)",
                     (unsigned long long)frame_draws, light_s - kick_at_s);
            kick_at_s = -1;
            kicked = false;
            kicks = 0;
            screen_s = 0;
            light_s = 0;
            next_dump_s = world_seen ? 12 : 25;
            dumps = 0;
        } else {
            light_s += std::min(ms, 100.0) / 1000.0;  // a pause or a stall counts as one frame
            if (frame_draws + 20 < screen_draws || frame_draws > screen_draws + 20) {
                screen_draws = frame_draws;
                screen_s = 0;
                kicked = false;
            }
            screen_s += std::min(ms, 100.0) / 1000.0;
            if (!kicked && kicks < 3 && screen_s >= 10.0 && dsr::GetRuntime().config.stall_kick) {
                kicked = true;
                kicks++;
                kick_at_s = light_s;
                LOGW(kTag, "stall experiment: 10 s on a light screen (%llu draws a frame): waking the threads asleep on condition "
                           "variables for 5 s or more",
                     (unsigned long long)frame_draws);
                const int n = os::KickConditionVariableSleepers(5'000'000'000ll);
                LOGW(kTag, "stall experiment: woke %d threads", n);
            }
            if (light_s >= next_dump_s && dumps < 4) {
                dumps++;
                next_dump_s += 30;
                char why[96];
                std::snprintf(why, sizeof why, "%.0f s of light frames (%llu draws): a loading screen?", light_s,
                              (unsigned long long)frame_draws);
                os::DumpGuestThreads(why);
                dsr::hle::fs::LogRecentFileActivity();
                // Which step of the game's map-loading state machine the loading screen sits in (issue #134).
                dsr::hle::game::LogLoadingSteps();
                // What the game's main thread loops on meanwhile (its code polls something that never comes:
                // issue #134, Thor 19:07): its call chains, for reading the game's code at those addresses.
                dsr::profiler::RequestChains("MainThread", why);
            }
        }
    }
    static bool caller_logged = false;
    if (!caller_logged) {
        caller_logged = true;
        const loader::Module& m = dsr::GetRuntime().main;
        const uintptr_t ra = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
        LOGI(kTag, "presenting at up to %d fps (settings); nvnQueuePresentTexture called from main+0x%lx", fps,
             (unsigned long)(m.Contains(ra) ? ra - m.base() : 0));
    }
    // A second pace at the present, on its own 60.000 fps timeline. Not while the frame limiter paces to the display
    // (present_mode mailbox): it then starts frames on the screen's refresh grid (59.8 Hz on a Thor), and this one
    // delaying the frames after a slow one (the catch-up) by its own schedule put them late for their refreshes.
    // Where the game turns its limiter off (loading screens, some menus) this one caps the frames again (they ran
    // uncapped: ~100 fps on a Thor, frames the screen never showed).
    if (dsr::LimiterPacedRecently())
        next = now;
    else if (next > now)
        std::this_thread::sleep_until(next);
    else if (now - next > frame * 4)
        next = now;  // fell behind (loading): resync instead of bursting
    next += frame;

    TexRef tex = WindowTexture(window, index);
    // Present on the render thread, after the frame's commands. At most two frames queued ahead.
    static uint64_t presents[2] = {0, 0};
    GpuWait(presents[0]);
    presents[0] = presents[1];
    const int64_t fs = dsr::LastFrameStartNs(), gp = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                          std::chrono::steady_clock::now().time_since_epoch()).count();
    const int64_t slot = dsr::LastFrameSlotNs();
    presents[1] = GpuEnqueue([tex, fs, gp, slot] {
        GetBackend().NoteGamePresent(fs, gp, slot);
        GetBackend().Present(tex);
    });
    NoteWindowTexturePresent(window, index, presents[1]);

    static uint64_t frames_at_report = 0;
    uint64_t n = ++frames;
    if (n == 1)
        LOGI(kTag, "first frame presented (window %p, texture %d: %dx%d format %d)", window, index, tex.tex.width,
             tex.tex.height, tex.tex.format);
    if (clock::now() - report > std::chrono::seconds(10)) {
        report = clock::now();
        double wait_present = 0, wait_sync = 0;
        TakeGameWaits(&wait_present, &wait_sync);
        if (ft_n)
            LOGI(kTag, "frame times: %.1f ms average, %.1f ms worst, %llu over %.0f ms (hitches); game step %.1f ms average; "
                 "game waited for the render thread %.0f ms at presents, %.0f ms in sync waits (last 10 s); cap %d fps%s",
                 ft_sum / ft_n, ft_max, (unsigned long long)ft_hitches, 2.0 * 1000.0 / fps, 1000.0 * step_sum / ft_n,
                 wait_present, wait_sync, dsr::FrameRateNow(), dsr::GetRuntime().config.dynamic_fps ? " (auto)" : "");
        ft_sum = ft_max = step_sum = 0;
        ft_n = ft_hitches = 0;
        if (const uint64_t sets = g_set_shaders.exchange(0)) {
            const uint64_t again = g_set_shaders_again.exchange(0);
            std::string most;
            {
                std::lock_guard<std::mutex> lk(g_set_shaders_mutex);
                std::vector<std::pair<uint32_t, uint64_t>> v;
                for (auto& [a, c] : g_set_shaders_seen)
                    if (c > 1) v.push_back({c, a});
                std::sort(v.rbegin(), v.rend());
                for (size_t i = 0; i < v.size() && i < 4; i++) {
                    char b[64];
                    snprintf(b, sizeof(b), "%s@%llx x%u", i ? ", " : "", (unsigned long long)v[i].second, v[i].first);
                    most += b;
                }
            }
            LOGI(kTag, "shader programs set (nvnProgramSetShaders): %llu in the last 10 s, %llu of them with code set "
                 "before%s%s", (unsigned long long)sets, (unsigned long long)again, most.empty() ? "" : "; most often: ",
                 most.c_str());
        }
        GpuStats s = Stats();
        double f = double(std::max<uint64_t>(1, n - frames_at_report));
        LOGI(kTag,
             "%llu frames presented | per frame: %.1f recorded, %.1f submit calls, %.1f lists run, %.1f draws, "
             "%.1f clears, %.1f copies, %.1f target binds%s",
             (unsigned long long)n, (s.recordings - last.recordings) / f, (s.submit_calls - last.submit_calls) / f,
             (s.submits - last.submits) / f, (s.draws - last.draws) / f, (s.clears - last.clears) / f,
             (s.copies - last.copies) / f, (s.rt_binds - last.rt_binds) / f,
             s.unknown_handles != last.unknown_handles ? " (some handles unknown)" : "");
        last = s;
        frames_at_report = n;
    }
}

// ---- command buffers -----------------------------------------------------------------------------------------
size_t CmdPlenty(const void*) { return 16u << 20; }

// ---- sync ------------------------------------------------------------------------------------------------------

// ---- window ------------------------------------------------------------------------------------------------------
void WindowBuilderSetDefaults(void* b) { g_window_builders.Reset(b); }
void WindowBuilderSetTextures(void* b, int n, const void* const* textures) {
    auto& w = g_window_builders.Get(b);
    w.num_textures = std::min(n, 4);
    for (int i = 0; i < w.num_textures; i++) w.textures[i] = textures[i];
}
void WindowBuilderSetPresentInterval(void* b, int v) {
    LOGI(kTag, "game asks for present interval %d (window builder); pacing follows settings instead", v);
    g_window_builders.Get(b).present_interval = v;
}
void WindowSetPresentInterval(void* /*window*/, int v) {
    static int last = -1;
    if (v != last) LOGI(kTag, "game asks for present interval %d; pacing follows settings instead", v);
    last = v;
}
bool WindowInitialize(void* w, const void* b) {
    WindowState s = g_window_builders.Copy(b);
    g_windows.Get(w) = s;
    TextureState t = g_textures.Copy(s.textures[0]);
    LOGI(kTag, "nvnWindowInitialize: %d textures, %dx%d format %d", s.num_textures, t.width, t.height, t.format);
    return true;
}
void WindowFinalize(void* w) { g_windows.Erase(w); }
int WindowAcquireTexture(void* w, void* sync, int* index) {
    auto& s = g_windows.Get(w);
    int n = std::max(1, s.num_textures);
    *index = s.next;
    s.next = (s.next + 1) % n;
    // The sync is signalled once the texture's previous present has run (it was left signalled: a game that
    // paces its per-frame buffers on it could overwrite data the render thread had not read yet).
    if (sync) SetSyncTarget(sync, WindowTexturePresentSeq(w, *index));
    return 0;  // success
}
int WindowGetNumTextures(const void* w) { return g_windows.Copy(w).num_textures; }

}  // namespace

bool SubmitTextureFrame(uint64_t addr, std::shared_ptr<const std::vector<uint8_t>> rgba, int w, int h) {
    const uint64_t storage = VideoTextureStorage(addr, w, h);
    if (!storage || !rgba || rgba->size() < size_t(w) * size_t(h) * 4) return false;
    GetBackend().SetTextureFrame(storage, std::move(rgba), w, h);
    return true;
}
bool IsWatchedTexture(uint64_t addr, size_t size) {
    if (!g_watch_count.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> lk(g_watch_mutex);
    for (const Watched& w : g_watched)
        if (addr < w.addr + w.size && w.addr < addr + std::max<size_t>(size, 1)) return true;
    return false;
}

void CheckWatchedTextures() {
    if (!g_watch_count.load(std::memory_order_relaxed)) return;
    static int calls = 0;
    if (++calls % 30) return;  // twice a second or so
    std::lock_guard<std::mutex> lk(g_watch_mutex);
    for (Watched& w : g_watched) {
        if (!GuestRangeValid(w.addr, w.size)) continue;
        const uint8_t* p = reinterpret_cast<const uint8_t*>(w.addr);
        const uint64_t h = HashBytes(p, w.size);
        if (h == w.hash) continue;
        w.hash = h;
        if (++w.changes > 6) continue;
        uint64_t sum[4] = {};
        for (size_t i = 0; i + 4 <= w.size; i += 4)
            for (int c = 0; c < 4; c++) sum[c] += p[i + c];
        const double n = double(w.size / 4);
        LOGI(kTag, "face texture diagnostics: memory @%llx changed (change %d): byte means %.1f %.1f %.1f %.1f",
             (unsigned long long)w.addr, w.changes, sum[0] / n, sum[1] / n, sum[2] / n, sum[3] / n);
    }
}

std::atomic<uint64_t> g_range_slow{0}, g_range_outside{0}, g_range_kept{0}, g_range_dropped{0};
std::atomic<size_t> g_range_merged{0};  // the pools merged into contiguous blocks (last rebuild)
void TakeGuestRangeStats(uint64_t* slow, uint64_t* outside, size_t* pools, size_t* blocks, uint64_t* added,
                         uint64_t* removed, uint64_t* evicted) {
    static uint64_t last_added = 0;
    const uint64_t a = g_pool_ranges_added.load(std::memory_order_relaxed);
    *added = a - last_added;
    last_added = a;
    *removed = g_pool_removed_stat.exchange(0, std::memory_order_relaxed);
    *evicted = g_range_evicted.exchange(0, std::memory_order_relaxed);
    *blocks = g_range_merged.load(std::memory_order_relaxed);
    *slow = g_range_slow.exchange(0, std::memory_order_relaxed);
    *outside = g_range_outside.exchange(0, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(g_pool_range_mutex);
    *pools = g_pool_ranges.size();
}
void TakeGuestRangeKeepStats(uint64_t* kept, uint64_t* dropped) {
    *kept = g_range_kept.exchange(0, std::memory_order_relaxed);
    *dropped = g_range_dropped.exchange(0, std::memory_order_relaxed);
}
// One per thread that checks game memory, kept for the thread's life (a few threads: 320 KB each).
GuestRangeCache* NewGuestRangeCache() { return new GuestRangeCache(); }

bool GuestRangeValidSlow(uint64_t addr, size_t size, GuestRangeCache* cache) {
    g_range_slow.fetch_add(1, std::memory_order_relaxed);
    // Called many times per draw (~5% of the render thread with a 4-entry cache and a lock on misses): each
    // thread keeps a copy of the sorted pool list, refreshed only when pools change, and searches it lock-free.
    // The inline fast path (backend.h) answers repeats inside the pool found last without a call; this fills it.
    struct Range {
        uintptr_t lo, hi;
        uint64_t version;  // removed under this version (pending)
    };
    thread_local uint64_t cached_version = 0, cached_added = ~uint64_t(0), rebuilt_version = 0;
    thread_local std::vector<Range> ranges;
    // Memory removed since the list was rebuilt (at rebuilt_version): a destroyed pool neither rebuilds the list
    // (~6,000 pools, once per pool when the game unloads hundreds at once) nor goes through the whole cache. A
    // cached entry that no longer matches the version is checked against the removals made since it was found,
    // when it is next asked for, and carried over or dropped (it was all 16,384 entries per destroyed pool: 691
    // pools destroyed at once still cost the render thread ~25 ms, Thor 10:21 log). Answers that touch a removed
    // range rebuild the list first.
    constexpr size_t kMaxPending = 128;
    thread_local std::vector<Range> pending;
    if (addr + size < addr) return false;
    const uintptr_t lo = uintptr_t(addr), hi = uintptr_t(addr + size);
    auto rebuild = [&] {  // g_pool_range_mutex held
        cached_added = g_pool_ranges_added.load(std::memory_order_relaxed);
        ranges.clear();
        pending.clear();
        // The game places thousands of pools back to back in a few large heap blocks: touching or overlapping
        // pools are merged, so one cache entry covers a whole block (a range spanning two adjacent pools is
        // still inside guest memory the game registered).
        for (const auto& [base, sz] : g_pool_ranges) {
            const uintptr_t b = uintptr_t(base), e = uintptr_t(base + sz);
            if (!ranges.empty() && b <= ranges.back().hi) ranges.back().hi = std::max(ranges.back().hi, e);
            else ranges.push_back({b, e, 0});
        }
        g_range_merged.store(ranges.size(), std::memory_order_relaxed);
        rebuilt_version = g_pool_ranges_version.load(std::memory_order_relaxed);
    };
    const uint64_t version = g_pool_ranges_version.load(std::memory_order_acquire);
    const uint64_t added = g_pool_ranges_added.load(std::memory_order_acquire);
    if (version != cached_version || added != cached_added) {
        std::lock_guard<std::mutex> lk(g_pool_range_mutex);
        const uint64_t now_version = g_pool_ranges_version.load(std::memory_order_relaxed);
        bool full = !cached_version || g_pool_ranges_added.load(std::memory_order_relaxed) != cached_added ||
                    now_version < cached_version || now_version - cached_version >= kRemovedLog;
        for (uint64_t v = cached_version + 1; !full && v <= now_version; v++) {
            const RemovedRange& rr = g_removed_log[v % kRemovedLog];
            if (rr.version != v || pending.size() >= kMaxPending) full = true;
            else pending.push_back({rr.lo, rr.hi, v});
        }
        if (full) rebuild();
        cached_version = now_version;
    }
    // A cached entry found under an older version, covering the question: still valid if none of the memory
    // removed since then overlaps it.
    const unsigned slot = GuestRangeCache::Slot(lo);
    if (cache->hi[slot] && lo >= cache->lo[slot] && hi <= cache->hi[slot] &&
        int32_t(cache->version[slot] - uint32_t(rebuilt_version)) >= 0) {
        const uint32_t found = cache->version[slot];
        bool overlap = false;
        for (const Range& d : pending)
            if (int32_t(uint32_t(d.version) - found) > 0 && d.lo < cache->hi[slot] && d.hi > cache->lo[slot]) {
                overlap = true;
                break;
            }
        if (!overlap) {
            cache->version[slot] = uint32_t(cached_version);
            g_range_kept.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        cache->hi[slot] = 0;
        g_range_dropped.fetch_add(1, std::memory_order_relaxed);
    }
    for (int attempt = 0; attempt < 2; attempt++) {
        // The last pool starting at or below addr.
        size_t l = 0, r = ranges.size();
        while (l < r) {
            const size_t m = (l + r) / 2;
            if (ranges[m].lo <= lo) l = m + 1;
            else r = m;
        }
        if (l == 0 || hi > ranges[l - 1].hi) {
            g_range_outside.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        Range p = ranges[l - 1];
        // Narrow the block to the part between removed ranges; one that overlaps the question means the list is
        // out of date there: rebuild it and look again.
        bool touched = false;
        for (const Range& d : pending) {
            if (d.hi <= p.lo || d.lo >= p.hi) continue;
            if (d.hi <= lo) p.lo = std::max(p.lo, d.hi);
            else if (d.lo >= hi) p.hi = std::min(p.hi, d.lo);
            else {
                touched = true;
                break;
            }
        }
        if (touched) {
            if (attempt == 0) {
                std::lock_guard<std::mutex> lk(g_pool_range_mutex);
                rebuild();
                cached_version = g_pool_ranges_version.load(std::memory_order_relaxed);
                continue;
            }
            return false;
        }
        if (cache->hi[slot] && cache->version[slot] == uint32_t(cached_version))
            g_range_evicted.fetch_add(1, std::memory_order_relaxed);
        cache->lo[slot] = p.lo;
        cache->hi[slot] = p.hi;
        cache->version[slot] = uint32_t(cached_version);
        return true;
    }
    return false;
}

TexRef MakeTexRef(const void* nvn_texture) {
    TexRef r;
    if (!nvn_texture) return r;
    r.tex = g_textures.Copy(nvn_texture);
    r.addr = PoolBase(r.tex.pool) + uint64_t(r.tex.offset);
    r.valid = r.tex.pool != nullptr;
    return r;
}
TexRef WindowTexture(const void* nvn_window, int index) {
    WindowState w = g_windows.Copy(nvn_window);
    if (index < 0 || index >= w.num_textures) return {};
    return MakeTexRef(w.textures[index]);
}

namespace {
struct Proc {
    const char* name;
    void* fn;
};
#define P(n, f) {n, reinterpret_cast<void*>(&f)}

const Proc kProcs[] = {
    // device
    P("nvnDeviceBuilderSetDefaults", Nop), P("nvnDeviceBuilderSetFlags", Nop),
    P("nvnDeviceInitialize", DeviceInitialize), P("nvnDeviceFinalize", Nop),
    P("nvnDeviceGetInteger", DeviceGetInteger), P("nvnDeviceGetTextureHandle", DeviceGetTextureHandle),
    P("nvnDeviceGetImageHandle", DeviceGetImageHandle),
    P("nvnDeviceGetTexelFetchHandle", DeviceGetSeparateHandle),
    P("nvnDeviceGetSeparateTextureHandle", DeviceGetSeparateHandle),
    P("nvnDeviceGetSeparateSamplerHandle", DeviceGetSeparateHandle),
    P("nvnDeviceGetCurrentTimestampInNanoseconds", DeviceGetTimestampNs),
    
    // memory pools
    P("nvnMemoryPoolBuilderSetDefaults", PoolBuilderSetDefaults), P("nvnMemoryPoolBuilderSetDevice", Nop),
    P("nvnMemoryPoolBuilderSetFlags", PoolBuilderSetFlags), P("nvnMemoryPoolBuilderSetStorage", PoolBuilderSetStorage),
    P("nvnMemoryPoolInitialize", PoolInitialize), P("nvnMemoryPoolFinalize", PoolFinalize),
    P("nvnMemoryPoolMap", PoolMap), P("nvnMemoryPoolGetBufferAddress", PoolGetBufferAddress),
    P("nvnMemoryPoolGetSize", PoolGetSize), P("nvnMemoryPoolGetFlags", PoolGetFlags),
    P("nvnMemoryPoolFlushMappedRange", Nop), P("nvnMemoryPoolInvalidateMappedRange", Nop),
    // buffers
    P("nvnBufferBuilderSetDefaults", BufferBuilderSetDefaults), P("nvnBufferBuilderSetDevice", Nop),
    P("nvnBufferBuilderSetStorage", BufferBuilderSetStorage), P("nvnBufferInitialize", BufferInitialize),
    P("nvnBufferFinalize", BufferFinalize), P("nvnBufferMap", BufferMap), P("nvnBufferGetAddress", BufferGetAddress),
    P("nvnBufferGetSize", BufferGetSize), P("nvnBufferFlushMappedRange", Nop), P("nvnBufferInvalidateMappedRange", Nop),
    // textures
    P("nvnTextureBuilderSetDefaults", TexBuilderSetDefaults), P("nvnTextureBuilderSetDevice", Nop),
    P("nvnTextureBuilderSetFlags", TexBuilderSetFlags), P("nvnTextureBuilderSetTarget", TexBuilderSetTarget),
    P("nvnTextureBuilderSetWidth", TexBuilderSetWidth), P("nvnTextureBuilderSetHeight", TexBuilderSetHeight),
    P("nvnTextureBuilderSetDepth", TexBuilderSetDepth), P("nvnTextureBuilderSetSize1D", TexBuilderSetSize1D),
    P("nvnTextureBuilderSetSize2D", TexBuilderSetSize2D), P("nvnTextureBuilderSetSize3D", TexBuilderSetSize3D),
    P("nvnTextureBuilderSetLevels", TexBuilderSetLevels), P("nvnTextureBuilderSetFormat", TexBuilderSetFormat),
    P("nvnTextureBuilderSetSamples", TexBuilderSetSamples), P("nvnTextureBuilderSetStride", TexBuilderSetStride),
    P("nvnTextureBuilderSetStorage", TexBuilderSetStorage), P("nvnTextureBuilderSetPackagedTextureData", TexBuilderSetPackagedData),
    P("nvnTextureBuilderSetPackagedTextureLayout", TexBuilderSetPackagedLayout), P("nvnTextureBuilderSetSwizzle", TexBuilderSetSwizzle),
    P("nvnTextureBuilderSetDepthStencilMode", Nop), P("nvnTextureBuilderSetGLTextureName", Nop),
    P("nvnTextureBuilderGetStorageSize", TexBuilderGetStorageSize),
    P("nvnTextureBuilderGetStorageAlignment", TexBuilderGetStorageAlignment),
    P("nvnTextureBuilderGetWidth", TexBuilderGetWidth), P("nvnTextureBuilderGetHeight", TexBuilderGetHeight),
    P("nvnTextureBuilderGetDepth", TexBuilderGetDepth), P("nvnTextureBuilderGetLevels", TexBuilderGetLevels),
    P("nvnTextureBuilderGetFormat", TexBuilderGetFormat), P("nvnTextureBuilderGetTarget", TexBuilderGetTarget),
    P("nvnTextureInitialize", TexInitialize), P("nvnTextureFinalize", TexFinalize),
    P("nvnTextureGetWidth", TexGetWidth), P("nvnTextureGetHeight", TexGetHeight),
    P("nvnTextureGetDepth", TexGetDepth), P("nvnTextureGetLevels", TexGetLevels),
    P("nvnTextureGetFormat", TexGetFormat), P("nvnTextureGetSamples", TexGetSamples),
    P("nvnTextureGetTarget", TexGetTarget), P("nvnTextureGetStorageSize", TexGetStorageSize),
    P("nvnTextureGetTextureAddress", TexGetTextureAddress), P("nvnTextureFlushTexels", Nop),
    P("nvnTextureInvalidateTexels", Nop), P("nvnTextureWriteTexels", TexWriteTexels),
    P("nvnTextureWriteTexelsStrided", TexWriteTexelsStrided), P("nvnTextureReadTexels", TexReadTexels),
    P("nvnTextureReadTexelsStrided", TexReadTexels),
    // pools of descriptors, samplers, programs
    P("nvnTexturePoolInitialize", True), P("nvnTexturePoolFinalize", Nop),  P("nvnSamplerPoolInitialize", True), P("nvnSamplerPoolFinalize", Nop),
   
    P("nvnProgramInitialize", True), P("nvnProgramFinalize", Nop), P("nvnProgramSetShaders", ProgramSetShaders),
    P("nvnEventInitialize", True), P("nvnEventFinalize", Nop),
    // queues
    P("nvnQueueBuilderSetDefaults", QueueBuilderSetDefaults), P("nvnQueueBuilderSetDevice", Nop),
    P("nvnQueueBuilderSetFlags", Nop), P("nvnQueueBuilderSetCommandMemorySize", QueueBuilderSetCommandMemorySize),
    P("nvnQueueBuilderSetComputeMemorySize", QueueBuilderSetComputeMemorySize),
    P("nvnQueueBuilderSetCommandFlushThreshold", Nop), P("nvnQueueBuilderSetQueueMemory", Nop),
    P("nvnQueueBuilderGetQueueMemorySize", QueueBuilderGetQueueMemorySize),
    P("nvnQueueInitialize", QueueInitialize), P("nvnQueueFinalize", Nop), P("nvnQueueFlush", Nop), P("nvnQueueWaitSync", Nop),
    P("nvnQueuePresentTexture", QueuePresentTexture),
    // command buffers (recording is a no-op)
    P("nvnCommandBufferInitialize", True), P("nvnCommandBufferFinalize", Nop),
    P("nvnCommandBufferGetCommandMemoryFree", CmdPlenty), P("nvnCommandBufferGetControlMemoryFree", CmdPlenty),
    P("nvnCommandBufferGetCommandMemorySize", CmdPlenty), P("nvnCommandBufferGetControlMemorySize", CmdPlenty),
    // sync
    
    // window
    P("nvnWindowBuilderSetDefaults", WindowBuilderSetDefaults), P("nvnWindowBuilderSetDevice", Nop),
    P("nvnWindowBuilderSetNativeWindow", Nop), P("nvnWindowBuilderSetTextures", WindowBuilderSetTextures),
    P("nvnWindowBuilderSetPresentInterval", WindowBuilderSetPresentInterval),
    P("nvnWindowInitialize", WindowInitialize), P("nvnWindowFinalize", WindowFinalize),
    P("nvnWindowAcquireTexture", WindowAcquireTexture), P("nvnWindowGetNumActiveTextures", WindowGetNumTextures),
    P("nvnWindowGetNumTextures", WindowGetNumTextures), P("nvnWindowSetPresentInterval", WindowSetPresentInterval),
    P("nvnWindowSetCrop", Nop), P("nvnWindowSetNumActiveTextures", Nop),
};
#undef P

// Every other nvnCommandBuffer*/state-object setter is a no-op with no return value worth tracking.
const char* const kNopPrefixes[] = {
    "nvnCommandBuffer", "nvnBlendState", "nvnChannelMaskState", "nvnColorState", "nvnDepthStencilState",
    "nvnMultisampleState", "nvnPolygonState", "nvnVertexAttribState", "nvnVertexStreamState",
    "nvnSamplerBuilder", "nvnTextureView",
};

struct Registrar {
    Registrar() {
        for (const Proc& p : kProcs) RegisterNvnProc(p.name, p.fn);
        for (const char* prefix : kNopPrefixes) RegisterNvnPrefix(prefix, reinterpret_cast<void*>(&Nop));
    }
} g_registrar;

}  // namespace
}  // namespace dsr::hle::nvn
