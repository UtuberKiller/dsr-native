// Self-contained tests for the loader and HLE runtime (no game files needed).
// Portable tests run everywhere; ABI tests (x18 handling, thunks, setjmp) run only on arm64.
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "arch/arch.h"
#include "hle/nvn.h"
#include "hle/nvn/backend.h"
#include "hle/nvn/state.h"
#include "hle/nvn/layout.h"
#include "hle/nvn/shader/translator.h"
#include "hle/nvn/shader/shader_disk_cache.h"
#include "hle/registry.h"
#include "hle/os/os.h"
#include "loader/dynamic_thunks.h"
#include "loader/nso.h"
#include "loader/sha256.h"

static int g_failures = 0;
#include "hle/nvn/astc_encode.h"
#include "hle/nvn/flat_map.h"
#include "hle/nvn/etc_encode.h"
#include "hle/nvn/parallel.h"
#include "hle/nvn/bc_decode.h"
#include "hle/nvn/tex_disk_cache.h"
#include "runtime/cheat_vm.h"

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "  FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                                        \
        }                                                                        \
    } while (0)

template <typename F>
F Hle(const char* mangled) {
    void* p = dsr::hle::FindFunction(mangled);
    if (!p) {
        fprintf(stderr, "  missing HLE function %s\n", mangled);
        exit(1);
    }
    return reinterpret_cast<F>(p);
}

// ---- loader ------------------------------------------------------------------------------------
static void TestLz4() {
    const uint8_t lit[] = {0x50, 'h', 'e', 'l', 'l', 'o'};
    uint8_t out[16] = {};
    CHECK(dsr::loader::Lz4DecompressBlock(lit, sizeof(lit), out, 5));
    CHECK(memcmp(out, "hello", 5) == 0);
    // "abc" + match(offset 3, length 6) -> "abcabcabc" (overlapping copy)
    const uint8_t match[] = {0x32, 'a', 'b', 'c', 0x03, 0x00};
    CHECK(dsr::loader::Lz4DecompressBlock(match, sizeof(match), out, 9));
    CHECK(memcmp(out, "abcabcabc", 9) == 0);
    // wrong output size must be rejected
    CHECK(!dsr::loader::Lz4DecompressBlock(match, sizeof(match), out, 8));
}

static void TestSha256() {
    uint8_t d[32];
    dsr::loader::Sha256(reinterpret_cast<const uint8_t*>("abc"), 3, d);
    const uint8_t expect[4] = {0xba, 0x78, 0x16, 0xbf};
    CHECK(memcmp(d, expect, 4) == 0);
    std::vector<uint8_t> big(1000, 'a');
    dsr::loader::Sha256(big.data(), big.size(), d);  // exercises the two-block tail path
    const uint8_t expect2[4] = {0x41, 0xed, 0xec, 0xe4};
    CHECK(memcmp(d, expect2, 4) == 0);
}

// ---- nn::mem::StandardAllocator ----------------------------------------------------------------
static void TestStandardAllocator() {
    using Ctor = void (*)(void*);
    using Init = void (*)(void*, void*, size_t);
    using Alloc = void* (*)(void*, size_t, size_t);
    using Free = void (*)(void*, void*);
    using FreeSize = size_t (*)(void*);
    auto ctor = Hle<Ctor>("_ZN2nn3mem17StandardAllocatorC1Ev");
    auto init = Hle<Init>("_ZN2nn3mem17StandardAllocator10InitializeEPvm");
    auto alloc = Hle<Alloc>("_ZN2nn3mem17StandardAllocator8AllocateEmm");
    auto free_ = Hle<Free>("_ZN2nn3mem17StandardAllocator4FreeEPv");
    auto free_size = Hle<FreeSize>("_ZNK2nn3mem17StandardAllocator16GetTotalFreeSizeEv");

    alignas(16) uint8_t obj[64];
    const size_t region_size = 8 << 20;
    auto* region = static_cast<uint8_t*>(malloc(region_size));
    ctor(obj);
    init(obj, region, region_size);
    const size_t initial_free = free_size(obj);

    std::mt19937 rng(1234);
    struct A { uint8_t* p; size_t n; uint8_t tag; };
    std::vector<A> live;
    for (int i = 0; i < 20000; i++) {
        if (live.empty() || rng() % 3) {
            size_t n = 1 + rng() % 4096;
            size_t align = size_t(1) << (4 + rng() % 9);  // 16..4096
            auto* p = static_cast<uint8_t*>(alloc(obj, n, align));
            if (!p) continue;
            CHECK((reinterpret_cast<uintptr_t>(p) & (align - 1)) == 0);
            CHECK(p >= region && p + n <= region + region_size);
            uint8_t tag = uint8_t(rng());
            memset(p, tag, n);
            live.push_back({p, n, tag});
        } else {
            size_t k = rng() % live.size();
            A a = live[k];
            for (size_t j = 0; j < a.n; j++)
                if (a.p[j] != a.tag) {
                    CHECK(!"allocation was overwritten");
                    break;
                }
            free_(obj, a.p);
            live[k] = live.back();
            live.pop_back();
        }
    }
    for (const A& a : live) free_(obj, a.p);
    CHECK(free_size(obj) == initial_free);  // everything coalesced back
    free(region);
}

// ---- nn::os sync primitives (operate on SDK struct layouts) ---------------------------------------
static void TestOsSync() {
    using MutexInit = void (*)(void*, bool, int);
    using MutexOp = void (*)(void*);
    auto minit = Hle<MutexInit>("_ZN2nn2os15InitializeMutexEPNS0_9MutexTypeEbi");
    auto lock = Hle<MutexOp>("_ZN2nn2os9LockMutexEPNS0_9MutexTypeE");
    auto unlock = Hle<MutexOp>("_ZN2nn2os11UnlockMutexEPNS0_9MutexTypeE");

    alignas(8) uint8_t mutex[0x20];
    minit(mutex, true, 0);
    lock(mutex);
    lock(mutex);  // recursive
    unlock(mutex);
    unlock(mutex);

    long counter = 0;
    std::vector<std::thread> ts;
    for (int t = 0; t < 4; t++)
        ts.emplace_back([&] {
            for (int i = 0; i < 20000; i++) {
                lock(mutex);
                counter++;
                unlock(mutex);
            }
        });
    for (auto& t : ts) t.join();
    CHECK(counter == 80000);

    // Diagnostics: a thread blocked on a held mutex is listed with its wait (DumpGuestThreads must not crash).
    lock(mutex);
    std::atomic<bool> got_lock{false};
    std::thread blocked([&] {
        lock(mutex);
        got_lock = true;
        unlock(mutex);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    dsr::hle::os::DumpGuestThreads("test");
    CHECK(!got_lock);
    unlock(mutex);
    blocked.join();
    CHECK(got_lock);

    // Event: auto-clear wakes exactly one waiter per signal.
    using EventInit = void (*)(void*, bool, int);
    using EventOp = void (*)(void*);
    using EventTimed = bool (*)(void*, int64_t);
    auto einit = Hle<EventInit>("_ZN2nn2os15InitializeEventEPNS0_9EventTypeEbNS0_14EventClearModeE");
    auto signal = Hle<EventOp>("_ZN2nn2os11SignalEventEPNS0_9EventTypeE");
    auto timed = Hle<EventTimed>("_ZN2nn2os14TimedWaitEventEPNS0_9EventTypeENS_8TimeSpanE");
    alignas(8) uint8_t ev[0x28];
    einit(ev, false, 1);
    CHECK(!timed(ev, 1'000'000));
    std::thread waker([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        signal(ev);
    });
    CHECK(timed(ev, 2'000'000'000));
    CHECK(!timed(ev, 1'000'000));  // auto-cleared
    waker.join();

    // Semaphore producer/consumer.
    using SemInit = void (*)(void*, int, int);
    using SemOp = void (*)(void*);
    auto sinit = Hle<SemInit>("_ZN2nn2os19InitializeSemaphoreEPNS0_13SemaphoreTypeEii");
    auto acquire = Hle<SemOp>("_ZN2nn2os16AcquireSemaphoreEPNS0_13SemaphoreTypeE");
    auto release = Hle<SemOp>("_ZN2nn2os16ReleaseSemaphoreEPNS0_13SemaphoreTypeE");
    alignas(8) uint8_t sem[0x28];
    sinit(sem, 0, 1000);
    std::atomic<int> got{0};
    std::thread consumer([&] {
        for (int i = 0; i < 500; i++) {
            acquire(sem);
            got++;
        }
    });
    for (int i = 0; i < 500; i++) release(sem);
    consumer.join();
    CHECK(got == 500);
}

// ---- null NVN driver ---------------------------------------------------------------------------
template <typename F>
F Nvn(const char* name) {
    void* p = dsr::hle::nvn::FindNvnImpl(name);
    if (!p) {
        fprintf(stderr, "  missing NVN proc %s\n", name);
        exit(1);
    }
    return reinterpret_cast<F>(p);
}

static void TestNullNvn() {
    // Version check the game performs before anything else.
    auto get_int = Nvn<void (*)(const void*, int, int*)>("nvnDeviceGetInteger");
    int major = 0, minor = 0, ubo = 0, unknown = 1234;
    get_int(nullptr, 0, &major);
    get_int(nullptr, 1, &minor);
    get_int(nullptr, 4, &ubo);
    get_int(nullptr, 9999, &unknown);
    CHECK(major == 53 && minor > 104 && ubo == 256);
    CHECK(unknown == 1234);  // unknown queries keep the caller's default

    // Memory pool -> buffer: mapped pointer and GPU address must follow pool storage + offset.
    alignas(16) static uint8_t storage[0x4000];
    uint8_t pool_builder[64], pool[256], buf_builder[64], buf[64];
    Nvn<void (*)(void*)>("nvnMemoryPoolBuilderSetDefaults")(pool_builder);
    Nvn<void (*)(void*, void*, size_t)>("nvnMemoryPoolBuilderSetStorage")(pool_builder, storage, sizeof(storage));
    CHECK(Nvn<bool (*)(void*, const void*)>("nvnMemoryPoolInitialize")(pool, pool_builder));
    CHECK(Nvn<void* (*)(const void*)>("nvnMemoryPoolMap")(pool) == storage);
    Nvn<void (*)(void*)>("nvnBufferBuilderSetDefaults")(buf_builder);
    Nvn<void (*)(void*, const void*, int64_t, size_t)>("nvnBufferBuilderSetStorage")(buf_builder, pool, 0x100, 0x200);
    CHECK(Nvn<bool (*)(void*, const void*)>("nvnBufferInitialize")(buf, buf_builder));
    CHECK(Nvn<void* (*)(const void*)>("nvnBufferMap")(buf) == storage + 0x100);
    CHECK(Nvn<uint64_t (*)(const void*)>("nvnBufferGetAddress")(buf) == reinterpret_cast<uint64_t>(storage) + 0x100);

    // Texture builder -> texture: dimensions read back, storage estimate covers the data.
    uint8_t tb[128], tex[192];
    Nvn<void (*)(void*)>("nvnTextureBuilderSetDefaults")(tb);
    Nvn<void (*)(void*, int, int)>("nvnTextureBuilderSetSize2D")(tb, 1280, 720);
    Nvn<void (*)(void*, int)>("nvnTextureBuilderSetFormat")(tb, 37);  // RGBA8
    Nvn<void (*)(void*, int)>("nvnTextureBuilderSetLevels")(tb, 1);
    size_t sz = Nvn<size_t (*)(const void*)>("nvnTextureBuilderGetStorageSize")(tb);
    CHECK(sz >= size_t(1280) * 720 * 4);
    CHECK(Nvn<bool (*)(void*, const void*)>("nvnTextureInitialize")(tex, tb));
    CHECK(Nvn<int (*)(const void*)>("nvnTextureGetWidth")(tex) == 1280);
    CHECK(Nvn<int (*)(const void*)>("nvnTextureGetHeight")(tex) == 720);

    // Prefix fallback covers command-buffer setters; creation calls report success.
    CHECK(dsr::hle::nvn::FindNvnImpl("nvnCommandBufferSetViewport") != nullptr);
    CHECK(Nvn<bool (*)(void*, const void*)>("nvnSamplerPoolInitialize")(pool, nullptr));
}

// Command recording: what the game records must reach the backend in order, with textures resolved.
namespace {
struct RecordingBackend final : dsr::hle::nvn::Backend {
    std::vector<dsr::hle::nvn::CmdList> executed;
    int presents = 0;
    dsr::hle::nvn::TexRef last_present;
    void Execute(const dsr::hle::nvn::CmdList& c) override { executed.push_back(c); }
    void Present(const dsr::hle::nvn::TexRef& t) override {
        presents++;
        last_present = t;
    }
    const char* Name() const override { return "test"; }
};
}  // namespace

static void TestNvnCommands() {
    using namespace dsr::hle::nvn;
    RecordingBackend be;
    SetBackendForTesting(&be);

    alignas(16) static uint8_t storage[0x400000];
    uint8_t pool_builder[64], pool[256], tb[128], color[192], depth[192], cb[256], wb[64], window[128];
    Nvn<void (*)(void*)>("nvnMemoryPoolBuilderSetDefaults")(pool_builder);
    Nvn<void (*)(void*, void*, size_t)>("nvnMemoryPoolBuilderSetStorage")(pool_builder, storage, sizeof(storage));
    CHECK(Nvn<bool (*)(void*, const void*)>("nvnMemoryPoolInitialize")(pool, pool_builder));
    auto make_tex = [&](void* t, int w, int h, int fmt, int64_t off) {
        Nvn<void (*)(void*)>("nvnTextureBuilderSetDefaults")(tb);
        Nvn<void (*)(void*, int, int)>("nvnTextureBuilderSetSize2D")(tb, w, h);
        Nvn<void (*)(void*, int)>("nvnTextureBuilderSetFormat")(tb, fmt);
        Nvn<void (*)(void*, const void*, int64_t)>("nvnTextureBuilderSetStorage")(tb, pool, off);
        CHECK(Nvn<bool (*)(void*, const void*)>("nvnTextureInitialize")(t, tb));
    };
    make_tex(color, 1280, 720, 37, 0);
    make_tex(depth, 1280, 720, 53, 0x200000);

    const void* colors[1] = {color};
    const float red[4] = {1, 0, 0, 1};
    Nvn<void (*)(void*)>("nvnCommandBufferBeginRecording")(cb);
    CHECK(Nvn<bool (*)(const void*)>("nvnCommandBufferIsRecording")(cb));
    Nvn<void (*)(void*, int, const void* const*, const void* const*, const void*, const void*)>(
        "nvnCommandBufferSetRenderTargets")(cb, 1, colors, nullptr, depth, nullptr);
    Nvn<void (*)(void*, int, const float*, int)>("nvnCommandBufferClearColor")(cb, 0, red, 0xF);
    Nvn<void (*)(void*, float, bool, int, int)>("nvnCommandBufferClearDepthStencil")(cb, 1.0f, true, 0, 0xFF);
    Nvn<void (*)(void*)>("nvnCommandBufferDrawArrays")(cb);
    // The game only submits buffers that report command memory use.
    CHECK(Nvn<size_t (*)(const void*)>("nvnCommandBufferGetCommandMemoryUsed")(cb) > 0);
    uint64_t h = Nvn<uint64_t (*)(void*)>("nvnCommandBufferEndRecording")(cb);
    CHECK(h != 0);
    CHECK(!Nvn<bool (*)(const void*)>("nvnCommandBufferIsRecording")(cb));

    // A second buffer that inlines the first one.
    uint8_t cb2[256];
    Nvn<void (*)(void*)>("nvnCommandBufferBeginRecording")(cb2);
    Nvn<void (*)(void*, int, const uint64_t*)>("nvnCommandBufferCallCommands")(cb2, 1, &h);
    uint64_t h2 = Nvn<uint64_t (*)(void*)>("nvnCommandBufferEndRecording")(cb2);

    uint64_t handles[2] = {h, h2};
    Nvn<void (*)(void*, int, const uint64_t*)>("nvnQueueSubmitCommands")(nullptr, 2, handles);
    CHECK(be.executed.size() == 2);
    if (be.executed.size() == 2) {
        const CmdList& l = be.executed[0];
        CHECK(l.size() == 4);
        CHECK(l.size() == 4 && l[0].type == CmdType::SetRenderTargets && l[0].num_rt == 1);
        if (l.size() == 4 && l[0].rts && l[0].rts->size() == 2) {
            CHECK((*l[0].rts)[0].valid && (*l[0].rts)[0].tex.width == 1280 && (*l[0].rts)[0].tex.format == 37);
            CHECK((*l[0].rts)[0].addr == reinterpret_cast<uint64_t>(storage));
            CHECK((*l[0].rts)[1].addr == reinterpret_cast<uint64_t>(storage) + 0x200000 && (*l[0].rts)[1].tex.format == 53);
        } else {
            CHECK(!"render targets not captured");
        }
        float got[4];
        if (l.size() == 4) memcpy(got, l[1].color, sizeof(got));
        CHECK(l.size() == 4 && l[1].type == CmdType::ClearColor && got[0] == 1.0f && got[1] == 0.0f && l[1].mask == 0xF);
        CHECK(l.size() == 4 && l[2].type == CmdType::ClearDepthStencil && l[2].depth == 1.0f && l[2].depth_mask);
        CHECK(l.size() == 4 && l[3].type == CmdType::Draw);
        // The second list calls the first (referenced, not copied): the same four commands.
        size_t called = 0;
        dsr::hle::nvn::ForEachCmd(be.executed[1], [&](const dsr::hle::nvn::Cmd&) { called++; });
        CHECK(be.executed[1].size() == 1 && be.executed[1][0].type == CmdType::CallList && called == 4);
    }

    // Presenting window texture 0 resolves to the color texture.
    const void* wtex[2] = {color, depth};
    Nvn<void (*)(void*)>("nvnWindowBuilderSetDefaults")(wb);
    Nvn<void (*)(void*, int, const void* const*)>("nvnWindowBuilderSetTextures")(wb, 2, wtex);
    CHECK(Nvn<bool (*)(void*, const void*)>("nvnWindowInitialize")(window, wb));
    Nvn<void (*)(void*, void*, int)>("nvnQueuePresentTexture")(nullptr, window, 0);
    CHECK(be.presents == 1 && be.last_present.valid && be.last_present.addr == reinterpret_cast<uint64_t>(storage));

    // Sampler ids are per sampler pool: the same id in two pools names two samplers, and a texture handle
    // resolves its sampler in the pool the command buffer has bound (in later recordings too).
    {
        alignas(16) uint8_t sb[96], spool_a[64], spool_b[64], tpool[64], cb3[256];
        auto reg = [&](void* sp, int wrap) {
            Nvn<void (*)(void*)>("nvnSamplerBuilderSetDefaults")(sb);
            Nvn<void (*)(void*, int, int, int)>("nvnSamplerBuilderSetWrapMode")(sb, wrap, wrap, wrap);
            Nvn<void (*)(void*, int, const void*)>("nvnSamplerPoolRegisterSamplerBuilder")(sp, 5, sb);
        };
        reg(spool_a, 5);
        reg(spool_b, 7);
        Nvn<void (*)(void*, int, const void*, const void*)>("nvnTexturePoolRegisterTexture")(tpool, 300, color, nullptr);
        const uint64_t handle = (uint64_t(5) << 20) | 300;
        auto record = [&](void* sp) {
            Nvn<void (*)(void*)>("nvnCommandBufferBeginRecording")(cb3);
            if (sp) Nvn<void (*)(void*, const void*)>("nvnCommandBufferSetSamplerPool")(cb3, sp);
            Nvn<void (*)(void*, int, int, uint64_t)>("nvnCommandBufferBindTexture")(cb3, 1, 0, handle);
            return Nvn<uint64_t (*)(void*)>("nvnCommandBufferEndRecording")(cb3);
        };
        uint64_t hs[3] = {record(spool_a), record(spool_b), record(nullptr)};
        be.executed.clear();
        Nvn<void (*)(void*, int, const uint64_t*)>("nvnQueueSubmitCommands")(nullptr, 3, hs);
        auto wrap_of = [&](size_t i) {
            int w = -1, pools = 0;
            if (i < be.executed.size())
                ForEachCmd(be.executed[i], [&](const Cmd& c) {
                    if (c.type == CmdType::SetSamplerPool) pools++;
                    if (c.type == CmdType::BindTextures)
                        w = One<BoundTexture>(c).sampler.wrap[0];
                });
            return std::make_pair(w, pools);
        };
        CHECK(wrap_of(0).first == 5);
        CHECK(wrap_of(1).first == 7);
        CHECK(wrap_of(2).first == 7 && wrap_of(2).second == 1);  // pool b still bound, re-bound at the start
        CHECK(SamplerById(5, spool_a).wrap[0] == 5 && SamplerById(5, spool_b).wrap[0] == 7);
    }

    // An upload list (staging buffer -> texture) recorded at load time is still there to be called after
    // many more recordings (the engine's CPU-writable textures: the player's face).
    {
        uint8_t cb4[256], cb5[256];
        CopyRegion region{0, 0, 0, 16, 16, 1};
        Nvn<void (*)(void*)>("nvnCommandBufferBeginRecording")(cb4);
        Nvn<void (*)(void*, uint64_t, const void*, const void*, const CopyRegion*, int)>(
            "nvnCommandBufferCopyBufferToTexture")(cb4, reinterpret_cast<uint64_t>(storage) + 0x300000, color, nullptr,
                                                   &region, 0);
        const uint64_t upload = Nvn<uint64_t (*)(void*)>("nvnCommandBufferEndRecording")(cb4);
        for (int i = 0; i < 3000; i++) {
            Nvn<void (*)(void*)>("nvnCommandBufferBeginRecording")(cb5);
            Nvn<void (*)(void*)>("nvnCommandBufferDrawArrays")(cb5);
            Nvn<uint64_t (*)(void*)>("nvnCommandBufferEndRecording")(cb5);
        }
        Nvn<void (*)(void*)>("nvnCommandBufferBeginRecording")(cb5);
        Nvn<void (*)(void*, int, const uint64_t*)>("nvnCommandBufferCallCommands")(cb5, 1, &upload);
        const uint64_t frame = Nvn<uint64_t (*)(void*)>("nvnCommandBufferEndRecording")(cb5);
        be.executed.clear();
        Nvn<void (*)(void*, int, const uint64_t*)>("nvnQueueSubmitCommands")(nullptr, 1, &frame);
        int copies = 0;
        if (be.executed.size() == 1)
            ForEachCmd(be.executed[0], [&](const Cmd& c) { copies += c.type == CmdType::CopyBufferToTexture; });
        CHECK(copies == 1);
    }

    SetBackendForTesting(nullptr);
}

// Shader translator: a hand-assembled pass-through vertex shader and a texture * color pixel shader
// (the shape of the game's menu shaders) must translate and report their interface.
static std::vector<uint8_t> MakeShader(uint32_t sph_type, uint32_t omap, const std::vector<uint64_t>& insts) {
    std::vector<uint8_t> code(0x80, 0);
    uint32_t w0 = (sph_type << 10) | (3u << 5) | 1u;
    memcpy(&code[0x30], &w0, 4);
    memcpy(&code[0x30 + 18 * 4], &omap, 4);
    size_t n = 0;
    for (uint64_t inst : insts) {
        if (n % 4 == 0) {  // scheduling word
            uint64_t sched = 0x001f8000fc0007e0ull;
            code.insert(code.end(), reinterpret_cast<uint8_t*>(&sched), reinterpret_cast<uint8_t*>(&sched) + 8);
            n++;
        }
        code.insert(code.end(), reinterpret_cast<const uint8_t*>(&inst), reinterpret_cast<const uint8_t*>(&inst) + 8);
        n++;
    }
    return code;
}

// Tiny Maxwell encoder for tests: opcode bits + the operand fields the translator reads.
namespace enc {
constexpr uint64_t kPT = 7ull << 16, kRZ = 255;
uint64_t Ald(uint32_t d, uint32_t addr) { return (0xefd8ull << 48) | (uint64_t(addr) << 20) | (kRZ << 8) | kPT | d; }
uint64_t Ast(uint32_t s, uint32_t addr) { return (0xeff0ull << 48) | (uint64_t(addr) << 20) | (kRZ << 8) | kPT | s; }
uint64_t MovCbuf(uint32_t d, uint32_t idx, uint32_t off) {
    return (0x4c98ull << 48) | (uint64_t(idx) << 34) | (uint64_t(off / 4) << 20) | kPT | d;
}
uint64_t Ipa(uint32_t d, uint32_t attr, uint32_t mode, uint32_t mul) {
    return (0xe0ull << 56) | (uint64_t(mode) << 54) | (uint64_t(attr) << 28) | (uint64_t(mul) << 20) | (kRZ << 8) | kPT | d;
}
uint64_t Mufu(uint32_t d, uint32_t a, uint32_t op) { return (0x5080ull << 48) | (uint64_t(op) << 20) | (a << 8) | kPT | d; }
uint64_t Fmul(uint32_t d, uint32_t a, uint32_t b) { return (0x5c68ull << 48) | (uint64_t(b) << 20) | (a << 8) | kPT | d; }
uint64_t TexB(uint32_t d, uint32_t coord, uint32_t meta, uint32_t type, uint32_t mask) {
    return (0xdeb8ull << 48) | (uint64_t(mask) << 31) | (uint64_t(type) << 28) | (uint64_t(meta) << 20) |
           (coord << 8) | kPT | d;
}
constexpr uint64_t kExit = (0xe300ull << 48) | kPT | 0xf;
constexpr uint64_t kBra = (0xe240ull << 48) | kPT | 0xf;
}  // namespace enc

static void TestShaderTranslator() {
    using namespace dsr::hle::nvn::shader;
    using namespace enc;
    // Vertex: position from attribute 0, varying 0 from attribute 1.
    auto vs = MakeShader(1, 0, {Ald(0, 0x80), Ald(1, 0x84), Ald(2, 0x88), Ald(3, 0x8c), Ast(0, 0x70), Ast(1, 0x74),
                                Ast(2, 0x78), Ast(3, 0x7c), Ald(4, 0x90), Ast(4, 0x80), kExit});
    TranslateResult v = Translate(vs.data(), vs.size(), TranslateOptions{});
    if (!v.ok) fprintf(stderr, "  vertex: %s\n", v.error.c_str());
    CHECK(v.ok);
    CHECK(v.ok && v.info.stage == Stage::Vertex && v.info.input_mask == 0x3 && v.info.output_mask == 0x1);
    CHECK(v.ok && v.spirv.size() > 5 && v.spirv[0] == 0x07230203);

    // Fragment, shaped like the game's menu shader: handle from the texture table, perspective divide,
    // 2D rgba sample, multiply by the interpolated color, write render target 0.
    auto fs = MakeShader(5, 0xF, {MovCbuf(11, 13, 0x20), Ipa(10, 0x7c, 0, 255), Ipa(4, 0x80, 0, 255),
                                  Ipa(5, 0x84, 0, 255), Mufu(10, 10, 4), Fmul(4, 10, 4), Fmul(5, 10, 5),
                                  TexB(0, 4, 11, 2, 0xF), Ipa(6, 0x90, 1, 10), Fmul(0, 0, 6), kExit});
    TranslateResult f = Translate(fs.data(), fs.size(), TranslateOptions{});
    if (!f.ok) fprintf(stderr, "  fragment: %s\n", f.error.c_str());
    CHECK(f.ok);
    CHECK(f.ok && f.info.stage == Stage::Fragment && f.info.texture_mask == 0x1 && f.info.output_mask == 0x1);
    CHECK(f.ok && f.info.texture_dim[0] == TexDim::D2 && f.info.cbuf_mask == 0);  // the handle needs no buffer
    CHECK(f.ok && f.info.input_mask == 0x3);

    // The same shader filtering slot 0 itself (a format the GPU cannot filter): four point samples of level 0,
    // blended, with the image size queried.
    TranslateOptions mf;
    mf.manual_filter_mask = 1;
    TranslateResult m = Translate(fs.data(), fs.size(), mf);
    if (!m.ok) fprintf(stderr, "  fragment, filtered in the shader: %s\n", m.error.c_str());
    CHECK(m.ok && m.info.texture_mask == 0x1 && m.spirv.size() > f.spirv.size());
    auto count_op = [](const std::vector<uint32_t>& w, uint32_t op) {
        int n = 0;
        for (size_t i = 5; i < w.size() && (w[i] >> 16); i += w[i] >> 16) n += (w[i] & 0xffff) == op;
        return n;
    };
    CHECK(m.ok && count_op(m.spirv, 88 /* OpImageSampleExplicitLod */) == 4 && count_op(m.spirv, 103 /* QuerySizeLod */) == 1);
    CHECK(f.ok && count_op(f.spirv, 88) == 0);

    // A texture handle that does not come from the binding table is reported, not guessed.
    auto bad = MakeShader(5, 0xF, {Ipa(4, 0x80, 0, 255), TexB(0, 4, 4, 2, 0xF), kExit});
    CHECK(!Translate(bad.data(), bad.size(), TranslateOptions{}).ok);
    // Loops (backward branches) are reported, not mistranslated.
    auto br = MakeShader(5, 0xF, {Ipa(4, 0x80, 0, 255), kBra | (0xFFFFE8ull << 20), kExit});
    CHECK(!Translate(br.data(), br.size(), TranslateOptions{}).ok);
}

// Block-linear layout: exact sizes and a swizzle/deswizzle round trip over awkward sizes and mips.
static void TestBlockLinear() {
    using namespace dsr::hle::nvn;
    TextureState t;
    t.width = 1280;
    t.height = 720;
    t.format = 37;  // RGBA8: 5120-byte rows = 80 GOBs; 720 rows -> 16-GOB blocks (128 rows) x 6
    TextureLayout l = ComputeLayout(t);
    CHECK(l.levels.size() == 1 && l.levels[0].bh_log2 == 4);
    CHECK(l.total == size_t(80) * 6 * 512 * 16);

    for (auto [w, h, d, fmt, levels, target] : std::vector<std::tuple<int, int, int, int, int, int>>{
             {37, 13, 1, 37, 3, kTarget2D}, {256, 256, 1, 68, 9, kTarget2D}, {64, 64, 6, 37, 1, kTargetCubemap},
             {32, 16, 8, 41, 2, kTarget3D}, {100, 3, 4, 1, 1, kTarget2DArray}}) {
        TextureState s;
        s.width = w;
        s.height = h;
        s.depth = d;
        s.format = fmt;
        s.levels = levels;
        s.target = target;
        TextureLayout tl = ComputeLayout(s);
        std::vector<uint8_t> swz(tl.total, 0);
        for (size_t layer = 0; layer < size_t(tl.layers); layer++)
            for (const LevelLayout& lv : tl.levels) {
                const size_t n = size_t(lv.row_bytes) * lv.rows * lv.depth;
                CHECK(lv.offset + lv.size <= tl.layer_stride);
                std::vector<uint8_t> lin(n), back(n);
                for (size_t k = 0; k < n; k++) lin[k] = uint8_t(k * 131 + layer * 7 + lv.offset);
                uint8_t* base = swz.data() + layer * tl.layer_stride + lv.offset;
                SwizzleLevel(base, lin.data(), lv);
                DeswizzleLevel(back.data(), base, lv);
                CHECK(lin == back);
                // Region writes (nvnTextureWriteTexels) in two halves must give the same bytes.
                std::vector<uint8_t> by_region(lv.size + 64, 0), whole(lv.size + 64, 0);
                SwizzleLevel(whole.data(), lin.data(), lv);
                const uint32_t half = uint32_t(lv.rows / 2);
                WriteLevelRegion(by_region.data(), lv, false, 0, 0, 0, uint32_t(lv.row_bytes), half, uint32_t(lv.depth),
                                 lin.data(), size_t(lv.row_bytes), size_t(lv.row_bytes) * lv.rows);
                WriteLevelRegion(by_region.data(), lv, false, 0, half, 0, uint32_t(lv.row_bytes), uint32_t(lv.rows) - half,
                                 uint32_t(lv.depth), lin.data() + size_t(half) * lv.row_bytes, size_t(lv.row_bytes),
                                 size_t(lv.row_bytes) * lv.rows);
                CHECK(by_region == whole);
            }
    }
}

// ---- arm64 ABI glue ----------------------------------------------------------------------------
#if defined(__aarch64__)
extern "C" {
uint64_t test_guest_call_import(void* thunk, uint64_t arg);
uint64_t test_guest_sum7(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
double test_guest_fp(double, double);
int dsr_setjmp(void*) __attribute__((returns_twice));
}

static uint64_t g_seen_x18 = 0;
extern "C" uint64_t test_host_import(uint64_t a) {
    uint64_t v;
    asm volatile("mov %0, x18" : "=r"(v));
    g_seen_x18 = v;
    return a * 2;
}

static uint64_t ReadX18() {
    uint64_t v;
    asm volatile("mov %0, x18" : "=r"(v));
    return v;
}
// Loads a sentinel into x18 immediately before the call. This file is built with -ffixed-x18, so the
// compiler does not touch x18 between this and dsr_guest_call (which records it as the host value).
static void SetX18(uint64_t v) { asm volatile("mov x18, %0" ::"r"(v)); }

static void TestAbi() {
    using dsr::arch::GuestCall;
    constexpr uint64_t kSentinel = 0x5C5C5C5C12345678ull;

    // guest -> import thunk -> host: host must see its own x18 again, and get x18 back afterwards.
    void* thunk = dsr::loader::MakeDynamicThunk(reinterpret_cast<void*>(&test_host_import), 0);
    SetX18(kSentinel);
    uint64_t r = GuestCall<uint64_t>(reinterpret_cast<void*>(&test_guest_call_import), thunk, uint64_t(20));
    uint64_t after = ReadX18();
    CHECK(r == 41);
    CHECK(g_seen_x18 == kSentinel);
    CHECK(after == kSentinel);

    // Unimplemented stub returns 0 (so the guest computes 0 + 1).
    void* stub = dsr::loader::MakeDynamicThunk(dsr::arch::UnimplementedNamedEntry(),
                                               reinterpret_cast<uint64_t>("test::Unimplemented"));
    SetX18(kSentinel);
    r = GuestCall<uint64_t>(reinterpret_cast<void*>(&test_guest_call_import), stub, uint64_t(5));
    after = ReadX18();
    CHECK(r == 1);
    CHECK(after == kSentinel);

    // Argument shifting for 7 integer args (guest clobbers x18), and FP passthrough.
    SetX18(kSentinel);
    r = GuestCall<uint64_t>(reinterpret_cast<void*>(&test_guest_sum7), uint64_t(1), uint64_t(2), uint64_t(3),
                            uint64_t(4), uint64_t(5), uint64_t(6), uint64_t(7));
    after = ReadX18();
    CHECK(r == 28);
    CHECK(after == kSentinel);
    double d = GuestCall<double>(reinterpret_cast<void*>(&test_guest_fp), 1.5, 4.0);
    CHECK(d == 6.0);

    // musl-layout setjmp/longjmp.
    alignas(16) static uint8_t buf[312];
    volatile int stage = 0;
    int v = dsr_setjmp(buf);
    if (v == 0) {
        stage = 1;
        dsr_longjmp(buf, 7);
    }
    CHECK(stage == 1 && v == 7);
}
#endif

// BC -> ETC2 re-encoding (GPUs without BC): blocks decode back close to the source (spec decoder), cut-out alpha is
// kept exactly in the punch-through format (no individual mode there), and the work pool runs every task once.
// ASTC encoder tests from pull request #47 (fernanfez00).
// BC1 rewritten as ASTC 4x4 (TranscodeBc1ToAstc4x4): four-colour blocks match the BC1 decode within the
// thirds' rounding; three-colour blocks go through the encoder (cut-outs stay transparent with punch-through,
// index 3 stays opaque black without).
// FlatMap (hle/nvn/flat_map.h): growth spread over later inserts must lose nothing; Clear, Retain and replacing
// an entry that still sits in the old storage too.
static void TestFlatMap() {
    using dsr::hle::nvn::FlatMap;
    struct Big {
        uint64_t a, b;
        uint32_t c;
        bool d = false;
    };
    FlatMap<Big> m(16);
    const uint64_t N = 200000;
    for (uint64_t k = 1; k <= N; k++) {
        m.Insert(k * 7919, Big{k, k * 3, uint32_t(k), false});
        if (k % 997 == 0) {  // a replace, often of an entry still in the old storage
            m.Insert((k / 2) * 7919, Big{k / 2, 0, 1, true});
        }
    }
    CHECK(m.size() == N);
    bool ok = true;
    for (uint64_t k = 1; k <= N; k++) {
        const Big* b = m.Find(k * 7919);
        ok = ok && b && b->a == k;
    }
    CHECK(ok);
    CHECK(!m.Find(12345678901ull));
    m.Retain([](const Big& b) { return b.a % 2 == 0; });
    CHECK(m.size() == N / 2);
    CHECK(m.Find(2 * 7919) && !m.Find(3 * 7919));
    m.Clear();
    CHECK(m.size() == 0 && !m.Find(2 * 7919));
    m.Insert(5, Big{5, 0, 0, false});
    CHECK(m.size() == 1 && m.Find(5) && m.Find(5)->a == 5);
    FlatMap<std::pair<uint32_t, uint32_t>> p(8);  // not a plain value: the constructed storage
    for (uint32_t k = 1; k <= 5000; k++) p.Insert(k, {k, k + 1});
    bool ok2 = true;
    for (uint32_t k = 1; k <= 5000; k++) ok2 = ok2 && p.Find(k) && p.Find(k)->second == k + 1;
    CHECK(ok2 && p.size() == 5000);
    FlatMap<Big> copy = m;  // a copy keeps the entries
    CHECK(copy.size() == 1 && copy.Find(5));
    p = decltype(p){};
    CHECK(p.size() == 0);
}

static void TestBc1ToAstc() {
    using namespace dsr::hle::nvn;
    const int W = 37, H = 29, BXN = (W + 3) / 4, BYN = (H + 3) / 4, STRIDE = BXN + 2;  // padded source rows
    uint32_t seed = 5;
    auto rnd = [&] { return (seed = seed * 1103515245u + 12345u) >> 16; };
    std::vector<uint8_t> bc(size_t(STRIDE) * BYN * 8);
    for (int b = 0; b < STRIDE * BYN; b++) {
        uint16_t c0 = uint16_t(rnd()), c1 = uint16_t(rnd());
        if (b % 5 != 0 && c0 <= c1) std::swap(c0, c1), c0 = c0 == c1 ? uint16_t(c0 | 1) : c0, c1 = c0 == c1 ? 0 : c1;
        if (b % 5 == 0 && c0 > c1) std::swap(c0, c1);  // every fifth block: three-colour mode
        const uint32_t idx = rnd() | rnd() << 16;
        uint8_t* p = &bc[size_t(b) * 8];
        p[0] = uint8_t(c0), p[1] = uint8_t(c0 >> 8), p[2] = uint8_t(c1), p[3] = uint8_t(c1 >> 8);
        memcpy(p + 4, &idx, 4);
    }
    for (int punch = 0; punch < 2; punch++) {
        std::vector<uint8_t> out(size_t(BXN) * BYN * 16), ref(size_t(STRIDE) * 4 * size_t(BYN) * 4 * 4);
        const size_t encoded = TranscodeBc1ToAstc4x4(out.data(), bc.data(), STRIDE, BXN, BYN, punch != 0);
        CHECK(encoded > 0 && encoded < size_t(BXN) * BYN / 3);
        BcDecode(BcKind::BC1, bc.data(), STRIDE, BYN, ref.data(), STRIDE * 4, BYN * 4);
        int max4 = 0;
        bool ok = true;
        for (int by = 0; by < BYN; by++)
            for (int bx = 0; bx < BXN; bx++) {
                const uint8_t* s = &bc[(size_t(by) * STRIDE + bx) * 8];
                const bool four = (s[0] | s[1] << 8) > (s[2] | s[3] << 8);
                uint8_t d[16][4];
                ok = ok && DecodeAstc4x4Block(&out[(size_t(by) * BXN + bx) * 16], d);
                for (int t = 0; t < 16; t++) {
                    const uint8_t* r = &ref[((size_t(by) * 4 + t / 4) * STRIDE * 4 + bx * 4 + t % 4) * 4];
                    if (four) {
                        for (int c = 0; c < 3; c++) max4 = std::max(max4, std::abs(int(d[t][c]) - int(r[c])));
                        ok = ok && d[t][3] == 255;
                    } else {
                        const int ri = (s[4 + t / 4] >> (2 * (t % 4))) & 3;
                        if (ri == 3) ok = ok && (punch ? d[t][3] < 64 : d[t][3] == 255);
                    }
                }
            }
        CHECK(ok);
        CHECK(max4 <= 3);
    }
}

static void TestAstcEncode() {
    using namespace dsr::hle::nvn;
    CHECK(IsAstcEncodable(65) && IsAstcEncodable(72) && !IsAstcEncodable(73) && IsAstcEncodable(77) && IsAstcEncodable(78) && !IsAstcEncodable(79));
    CHECK(AstcLevelBytes(37, 29, 1) == size_t(10) * 8 * 16 && AstcLevelBytes(1, 1, 1) == 16);
    const int W = 37, H = 29;  // edges not on block boundaries
    uint32_t seed = 11;
    auto rnd = [&] { return (seed = seed * 1103515245u + 12345u) >> 16; };
    // A BC1-like picture: every block has two colours (565-expanded) and texels at 0, 1/3, 2/3, 1 between them.
    std::vector<uint8_t> pal(size_t(W) * H * 4);
    for (int by = 0; by < (H + 3) / 4; by++)
        for (int bx = 0; bx < (W + 3) / 4; bx++) {
            int c0[3], c1[3];
            for (int c = 0; c < 3; c++) {
                const int a = int(rnd() & 31), b = int(rnd() & 31);
                c0[c] = a << 3 | a >> 2;
                c1[c] = b << 3 | b >> 2;
            }
            for (int y = 0; y < 4; y++)
                for (int x = 0; x < 4; x++) {
                    const int px = bx * 4 + x, py = by * 4 + y, i = int(rnd() & 3);
                    if (px >= W || py >= H) continue;
                    uint8_t* p = &pal[(size_t(py) * W + px) * 4];
                    for (int c = 0; c < 3; c++)
                        p[c] = uint8_t(i == 0 ? c0[c] : i == 3 ? c1[c] : i == 1 ? (2 * c0[c] + c1[c]) / 3 : (c0[c] + 2 * c1[c]) / 3);
                    p[3] = 255;
                }
        }
    // A smooth picture (as most art is) with a cut-out: texels of alpha 0 (black, as BC1 decodes them) in a pattern.
    std::vector<uint8_t> cut(size_t(W) * H * 4);
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            uint8_t* p = &cut[(size_t(y) * W + x) * 4];
            const bool hole = (x / 3 + y / 5) % 3 == 0;
            p[0] = hole ? 0 : uint8_t(x * 6 + rnd() % 9);
            p[1] = hole ? 0 : uint8_t(y * 8 + rnd() % 9);
            p[2] = hole ? 0 : uint8_t(((x ^ y) & 8) ? 220 : 30);
            p[3] = hole ? 0 : 255;
        }
    for (int run = 0; run < 4; run++) {  // runs 2, 3: the quick (preview) encode
        const int mode = run & 1;
        const bool quick = run >= 2;
        const std::vector<uint8_t>& img = mode ? cut : pal;
        const int bxn = (W + 3) / 4, byn = (H + 3) / 4;
        std::vector<uint8_t> out(AstcLevelBytes(W, H, 1));
        EncodeAstc4x4(out.data(), img.data(), W, H, 1, quick);
        double se = 0;
        long n = 0;
        int alpha_wrong = 0;
        bool understood = true;
        for (int by = 0; by < byn; by++)
            for (int bx = 0; bx < bxn; bx++) {
                uint8_t d[16][4];
                understood = understood && DecodeAstc4x4Block(&out[(size_t(by) * bxn + bx) * 16], d);
                for (int y = 0; y < 4; y++)
                    for (int x = 0; x < 4; x++) {
                        const int sx = bx * 4 + x, sy = by * 4 + y;
                        if (sx >= W || sy >= H) continue;
                        const uint8_t* p = &img[(size_t(sy) * W + sx) * 4];
                        const uint8_t* q = d[y * 4 + x];
                        if ((p[3] >= 128) != (q[3] >= 128)) alpha_wrong++;
                        if (p[3] >= 128)
                            for (int c = 0; c < 3; c++) {
                                const double e = double(q[c]) - p[c];
                                se += e * e;
                                n++;
                            }
                    }
            }
        CHECK(understood);
        CHECK(alpha_wrong == 0);
        CHECK(n > 0 && se / n < (mode ? 40.0 * 40.0 / 4 : 4.0 * 4.0) * (quick ? 3 : 1));  // palettes: PSNR ~36 dB; noisy cut-out picture: ~28 dB
    }
}

// ASTC 6x6 / 8x8 and BC5 as luminance + alpha (settings astc_block, bc5_astc): every block is one this file's decoder
// understands, sizes are as many bytes as 16 per block, and the pictures come back close to the source.
static void TestAstcBlockSizes() {
    using namespace dsr::hle::nvn;
    CHECK(AstcBlockDim(6) == 6 && AstcBlockDim(8) == 8 && AstcBlockDim(5) == 4 && AstcBlockDim(0) == 4);
    CHECK(AstcLevelBytes(37, 29, 1, 6) == size_t(7) * 5 * 16 && AstcLevelBytes(37, 29, 1, 8) == size_t(5) * 4 * 16);
    CHECK(IsAstcLaEncodable(75) && !IsAstcLaEncodable(76) && !IsAstcLaEncodable(73));
    const int W = 61, H = 45;
    std::vector<uint8_t> rgba(size_t(W) * H * 4), rg(size_t(W) * H * 2);
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            uint8_t* p = &rgba[(size_t(y) * W + x) * 4];
            p[0] = uint8_t(x * 4);
            p[1] = uint8_t(y * 5);
            p[2] = uint8_t(100 + ((x + y) & 7));
            p[3] = 255;
            rg[(size_t(y) * W + x) * 2] = uint8_t(128 + 100 * std::sin(x * 0.2) * std::cos(y * 0.15));
            rg[(size_t(y) * W + x) * 2 + 1] = uint8_t(128 + 100 * std::cos(x * 0.1 + y * 0.12));
        }
    for (int bw : {4, 6, 8}) {
        const int bxn = (W + bw - 1) / bw, byn = (H + bw - 1) / bw;
        for (int la = 0; la < 2; la++) {
            std::vector<uint8_t> out(AstcLevelBytes(W, H, 1, bw));
            if (la) EncodeAstcLA(out.data(), rg.data(), W, H, 1, bw);
            else EncodeAstc(out.data(), rgba.data(), W, H, 1, bw);
            double se = 0, n = 0;
            bool understood = true;
            for (int by = 0; by < byn; by++)
                for (int bx = 0; bx < bxn; bx++) {
                    uint8_t d[64][4];
                    understood = understood && DecodeAstcBlock(&out[(size_t(by) * bxn + bx) * 16], bw, d);
                    for (int y = 0; y < bw; y++)
                        for (int x = 0; x < bw; x++) {
                            const int sx = bx * bw + x, sy = by * bw + y;
                            if (sx >= W || sy >= H) continue;
                            for (int c = 0; c < (la ? 2 : 3); c++) {
                                const double e = double(d[y * bw + x][la ? (c ? 3 : 0) : c]) - (la ? rg[(size_t(sy) * W + sx) * 2 + c] : rgba[(size_t(sy) * W + sx) * 4 + c]);
                                se += e * e;
                                n++;
                            }
                        }
                }
            CHECK(understood);
            CHECK(n > 0 && se / n < 20.0 * 20.0);  // smooth pictures: well above 22 dB even in 8x8 blocks
        }
    }
}

static void TestEtcEncode() {
    using namespace dsr::hle::nvn;
    const int W = 37, H = 29;  // edges not on block boundaries
    std::vector<uint8_t> img(size_t(W) * H * 4);
    uint32_t seed = 7;
    auto rnd = [&] { return (seed = seed * 1103515245u + 12345u) >> 16; };
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            uint8_t* p = &img[(size_t(y) * W + x) * 4];
            p[0] = uint8_t(x * 6 + rnd() % 9);
            p[1] = uint8_t(y * 8 + rnd() % 9);
            p[2] = uint8_t(((x ^ y) & 8) ? 220 : 30);
            p[3] = ((x / 3 + y / 5) % 3 == 0) ? 0 : 255;
        }
    for (int mode = 0; mode < 6; mode++) {  // 3..5: the quick (preview) encode
        const bool punch = mode % 3 == 1, rgba = mode % 3 == 2, quick = mode >= 3;
        const int bpb = rgba ? 16 : 8, bxn = (W + 3) / 4, byn = (H + 3) / 4;
        std::vector<uint8_t> out(size_t(bxn) * byn * bpb);
        CHECK(out.size() == (rgba ? EtcRgba8LevelBytes(W, H, 1) : EtcLevelBytes(W, H, 1)));
        if (rgba)
            EncodeEtc2Rgba8(out.data(), img.data(), W, H, 1, quick);
        else
            EncodeEtc2Rgb(out.data(), img.data(), W, H, 1, punch, quick);
        double se = 0;
        long n = 0;
        int alpha_wrong = 0;
        for (int by = 0; by < byn; by++)
            for (int bx = 0; bx < bxn; bx++) {
                const uint8_t* b = &out[(size_t(by) * bxn + bx) * bpb];
                uint8_t d[16][4], a[16];
                DecodeEtc2RgbBlock(rgba ? b + 8 : b, punch, d);
                if (rgba) DecodeEacAlphaBlock(b, a);
                for (int y = 0; y < 4; y++)
                    for (int x = 0; x < 4; x++) {
                        const int sx = bx * 4 + x, sy = by * 4 + y;
                        if (sx >= W || sy >= H) continue;
                        const uint8_t* p = &img[(size_t(sy) * W + sx) * 4];
                        const uint8_t* q = d[y * 4 + x];
                        const int src_a = (punch || rgba) ? p[3] : 255, dec_a = rgba ? a[y * 4 + x] : q[3];
                        if ((src_a >= 128) != (dec_a >= 128)) alpha_wrong++;
                        if (src_a >= 128)
                            for (int c = 0; c < 3; c++) {
                                const double e = double(q[c]) - p[c];
                                se += e * e;
                                n++;
                            }
                    }
            }
        CHECK(alpha_wrong == 0);
        // PSNR above ~28 dB on this noisy, hard-edged picture (quick: ~24 dB)
        CHECK(n > 0 && se / n < (quick ? 64.0 * 64.0 / 4 : 40.0 * 40.0 / 4));
    }
    std::vector<int> hits(1000);
    WorkPool::Get().Run(hits.size(), [&](size_t i) { hits[i]++; });
    bool once = true;
    for (int h : hits) once = once && h == 1;
    CHECK(once);
}

// Cheat codes (Atmosphère format): parsing and the machine, on a fake memory with main at 0x1000 and the heap at
// 0x100000.
namespace {
class FakeMemory final : public dsr::cheats::Memory {
public:
    std::vector<uint8_t> main = std::vector<uint8_t>(0x1000), heap = std::vector<uint8_t>(0x1000);
    uint64_t RegionBase(int r) override { return r == 0 ? 0x1000 : r == 1 ? 0x100000 : 0; }
    uint8_t* At(uint64_t a, size_t n) {
        if (a >= 0x1000 && a + n <= 0x2000) return &main[a - 0x1000];
        if (a >= 0x100000 && a + n <= 0x101000) return &heap[a - 0x100000];
        return nullptr;
    }
    bool Read(uint64_t a, void* out, size_t n) override {
        uint8_t* p = At(a, n);
        if (p) memcpy(out, p, n);
        return p != nullptr;
    }
    bool Write(uint64_t a, const void* in, size_t n) override {
        uint8_t* p = At(a, n);
        if (p) memcpy(p, in, n);
        return p != nullptr;
    }
    void Log(const std::string&) override {}
    uint32_t U32(uint64_t a) {
        uint32_t v = 0;
        Read(a, &v, 4);
        return v;
    }
};
}  // namespace

// BC7 / BC6H software decoding (pull request #94): blocks written bit by bit from the format specification
// (independently of the decoder's tables), decoded, compared with the specification's arithmetic.
struct BitWriter {
    uint8_t b[16] = {};
    int pos = 0;
    void Put(uint32_t v, int n) {
        for (int i = 0; i < n; i++, pos++)
            if ((v >> i) & 1) b[pos >> 3] |= uint8_t(1 << (pos & 7));
    }
};
static int Interp(int a, int c, int w) { return (a * (64 - w) + c * w + 32) >> 6; }
// The row-copy BcDecode against the earlier texel-by-texel one: random blocks of every kind, sizes with and without
// edge blocks.
// Game memory checks after pools are destroyed: only the destroyed memory stops being valid, whether the thread's
// cache entries are carried over or the pool list is rebuilt (more removals than are kept pending).
static void TestGuestRangeAfterDestroy() {
    using dsr::hle::nvn::GuestRangeValid;
    constexpr int kPools = 80;
    constexpr size_t kSize = 0x1000;
    alignas(4096) static uint8_t storage[kPools * kSize];
    static uint8_t builders[kPools][64], pools[kPools][256];
    for (int i = 0; i < kPools; i++) {
        Nvn<void (*)(void*)>("nvnMemoryPoolBuilderSetDefaults")(builders[i]);
        Nvn<void (*)(void*, void*, size_t)>("nvnMemoryPoolBuilderSetStorage")(builders[i], storage + i * kSize, kSize);
        CHECK(Nvn<bool (*)(void*, const void*)>("nvnMemoryPoolInitialize")(pools[i], builders[i]));
    }
    auto at = [&](int i, size_t off = 0) { return uint64_t(reinterpret_cast<uintptr_t>(storage + i * kSize + off)); };
    // Fill the cache with the whole block, then destroy pool 10.
    for (int i = 0; i < kPools; i++) CHECK(GuestRangeValid(at(i, 16), 64));
    CHECK(GuestRangeValid(at(0), kPools * kSize));
    auto finalize = Nvn<void (*)(void*)>("nvnMemoryPoolFinalize");
    finalize(pools[10]);
    CHECK(GuestRangeValid(at(9, 16), 64));
    CHECK(GuestRangeValid(at(11, 16), 64));
    CHECK(!GuestRangeValid(at(10, 16), 64));
    CHECK(!GuestRangeValid(at(9, 16), kSize));  // runs into the destroyed pool
    CHECK(GuestRangeValid(at(30, 16), 64));
    CHECK(GuestRangeValid(at(11), (kPools - 11) * kSize));
    // Many more destroyed at once than are kept pending: the list is rebuilt.
    for (int i = 20; i < kPools; i += 1)
        if (i != 70) finalize(pools[i]);
    CHECK(!GuestRangeValid(at(30, 16), 64));
    CHECK(GuestRangeValid(at(70, 16), 64));
    CHECK(GuestRangeValid(at(15, 16), 64));
    CHECK(!GuestRangeValid(at(69, 16), 64));
    finalize(pools[70]);
    CHECK(!GuestRangeValid(at(70, 16), 64));
    for (int i = 0; i < 20; i++)
        if (i != 10) finalize(pools[i]);
    CHECK(!GuestRangeValid(at(0, 16), 64));
}

static void TestBcDecodeRows() {
    using dsr::hle::nvn::BcKind;
    uint32_t seed = 12345;
    auto rnd = [&] {
        seed = seed * 1664525u + 1013904223u;
        return uint8_t(seed >> 24);
    };
    const BcKind kinds[] = {BcKind::BC1, BcKind::BC2, BcKind::BC3, BcKind::BC4U, BcKind::BC4S, BcKind::BC5U,
                            BcKind::BC5S, BcKind::BC6H_U, BcKind::BC6H_S, BcKind::BC7};
    const int sizes[][2] = {{4, 4}, {16, 8}, {13, 7}, {1, 1}, {5, 9}, {64, 3}};
    for (BcKind k : kinds)
        for (auto& sz : sizes) {
            const int w = sz[0], h = sz[1], bx = (w + 3) / 4, by = (h + 3) / 4;
            const int bb = (k == BcKind::BC1 || k == BcKind::BC4U || k == BcKind::BC4S) ? 8 : 16;
            std::vector<uint8_t> blocks(size_t(bx) * by * bb);
            for (auto& v : blocks) v = rnd();
            const size_t n = size_t(w) * h * dsr::hle::nvn::BcDecodedBytes(k);
            std::vector<uint8_t> a(n + 64, 0xAB), b(n + 64, 0xAB);
            dsr::hle::nvn::BcDecode(k, blocks.data(), bx, by, a.data(), w, h);
            dsr::hle::nvn::BcDecodeReference(k, blocks.data(), bx, by, b.data(), w, h);
            CHECK(a == b);  // the same texels, and nothing written past the image
        }
}
static void TestBc7Bc6h() {
    using dsr::hle::nvn::BcDecode;
    using dsr::hle::nvn::BcKind;
    static const int kW2[4] = {0, 21, 43, 64}, kW3[8] = {0, 9, 18, 27, 37, 46, 55, 64},
                     kW4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
    uint8_t out[16 * 8];
    // BC7 mode 6: one subset, RGBA 7 bits + a p-bit per endpoint, 4-bit indices (texel 0: 3 bits).
    {
        const int e0[4] = {10, 100, 50, 127}, e1[4] = {120, 5, 90, 64}, p0 = 1, p1 = 0;
        BitWriter w;
        w.Put(1u << 6, 7);
        for (int c = 0; c < 4; c++) {
            w.Put(uint32_t(e0[c]), 7);
            w.Put(uint32_t(e1[c]), 7);
        }
        w.Put(p0, 1);
        w.Put(p1, 1);
        int idx[16];
        for (int i = 0; i < 16; i++) idx[i] = i == 0 ? 5 : (i * 7) & 15;
        for (int i = 0; i < 16; i++) w.Put(uint32_t(idx[i]), i == 0 ? 3 : 4);
        CHECK(w.pos == 128);
        BcDecode(BcKind::BC7, w.b, 1, 1, out, 4, 4);
        bool ok = true;
        for (int i = 0; i < 16; i++)
            for (int c = 0; c < 4; c++)
                ok &= out[i * 4 + c] == Interp(e0[c] << 1 | p0, e1[c] << 1 | p1, kW4[idx[i]]);
        CHECK(ok);
    }
    // BC7 mode 5: rotation 0, RGB 7 bits (expanded), alpha 8 bits, separate 2-bit colour and alpha indices.
    {
        const int e0[3] = {3, 64, 127}, e1[3] = {90, 0, 33}, a0 = 200, a1 = 17;
        BitWriter w;
        w.Put(1u << 5, 6);
        w.Put(0, 2);
        for (int c = 0; c < 3; c++) {
            w.Put(uint32_t(e0[c]), 7);
            w.Put(uint32_t(e1[c]), 7);
        }
        w.Put(a0, 8);
        w.Put(a1, 8);
        int ci[16], ai[16];
        for (int i = 0; i < 16; i++) ci[i] = i == 0 ? 1 : i & 3, ai[i] = i == 0 ? 0 : (3 - (i & 3));
        for (int i = 0; i < 16; i++) w.Put(uint32_t(ci[i]), i == 0 ? 1 : 2);
        for (int i = 0; i < 16; i++) w.Put(uint32_t(ai[i]), i == 0 ? 1 : 2);
        CHECK(w.pos == 128);
        BcDecode(BcKind::BC7, w.b, 1, 1, out, 4, 4);
        auto x7 = [](int v) { return v << 1 | v >> 6; };
        bool ok = true;
        for (int i = 0; i < 16; i++) {
            for (int c = 0; c < 3; c++) ok &= out[i * 4 + c] == Interp(x7(e0[c]), x7(e1[c]), kW2[ci[i]]);
            ok &= out[i * 4 + 3] == Interp(a0, a1, kW2[ai[i]]);
        }
        CHECK(ok);
    }
    // BC7 mode 1, partition 0 (texels in columns 2-3 are subset 1; anchors 0 and 15): RGB 6 bits + a shared
    // p-bit per subset, 3-bit indices.
    {
        const int e[4][3] = {{1, 20, 63}, {40, 33, 0}, {63, 10, 5}, {7, 50, 31}}, pb[2] = {1, 0};
        BitWriter w;
        w.Put(1u << 1, 2);
        w.Put(0, 6);
        for (int c = 0; c < 3; c++)
            for (int k = 0; k < 4; k++) w.Put(uint32_t(e[k][c]), 6);
        w.Put(pb[0], 1);
        w.Put(pb[1], 1);
        int idx[16];
        for (int i = 0; i < 16; i++) idx[i] = (i == 0 || i == 15) ? 3 : (i * 3) & 7;
        for (int i = 0; i < 16; i++) w.Put(uint32_t(idx[i]), (i == 0 || i == 15) ? 2 : 3);
        CHECK(w.pos == 128);
        BcDecode(BcKind::BC7, w.b, 1, 1, out, 4, 4);
        auto ep = [&](int k, int c) {
            const int v = e[k][c] << 1 | pb[k / 2];
            return v << 1 | v >> 6;
        };
        bool ok = true;
        for (int i = 0; i < 16; i++) {
            const int s = (i & 3) >= 2;
            for (int c = 0; c < 3; c++) ok &= out[i * 4 + c] == Interp(ep(2 * s, c), ep(2 * s + 1, c), kW3[idx[i]]);
            ok &= out[i * 4 + 3] == 255;
        }
        CHECK(ok);
    }
    // BC6H unsigned, mode 11 (bits 00011): one subset, 10-bit endpoints, no delta transform, 4-bit indices.
    {
        const int e0[3] = {0, 300, 1023}, e1[3] = {512, 1, 77};
        BitWriter w;
        w.Put(0x03, 5);
        for (int c = 0; c < 3; c++) w.Put(uint32_t(e0[c]), 10);
        for (int c = 0; c < 3; c++) w.Put(uint32_t(e1[c]), 10);
        int idx[16];
        for (int i = 0; i < 16; i++) idx[i] = i == 0 ? 6 : (i * 5) & 15;
        for (int i = 0; i < 16; i++) w.Put(uint32_t(idx[i]), i == 0 ? 3 : 4);
        CHECK(w.pos == 128);
        BcDecode(BcKind::BC6H_U, w.b, 1, 1, out, 4, 4);
        auto unq = [](int v) { return v == 0 ? 0 : v == 1023 ? 0xffff : ((v << 16) + 0x8000) >> 10; };
        bool ok = true;
        for (int i = 0; i < 16; i++) {
            uint16_t h[4];
            memcpy(h, out + i * 8, 8);
            for (int c = 0; c < 3; c++) ok &= h[c] == uint16_t((Interp(unq(e0[c]), unq(e1[c]), kW4[idx[i]]) * 31) >> 6);
            ok &= h[3] == 0x3c00;
        }
        CHECK(ok);
    }
    // Reserved BC7 mode (first byte 0): transparent black, not garbage.
    {
        uint8_t z[16] = {};
        memset(out, 0xab, sizeof(out));
        BcDecode(BcKind::BC7, z, 1, 1, out, 4, 4);
        bool ok = true;
        for (int i = 0; i < 64; i++) ok &= out[i] == 0;
        CHECK(ok);
    }
}

static void TestTexDiskCache() {
    using dsr::hle::nvn::TexDiskCache;
    char tmpl[] = "/tmp/dsr_tex_cache_XXXXXX";
    const char* dir = mkdtemp(tmpl);
    CHECK(dir != nullptr);
    if (!dir) return;
    const std::string d = dir;
    std::mt19937 rng(1234);
    struct Level { uint64_t key, tag; std::vector<uint8_t> data; };
    std::vector<Level> levels;
    for (int i = 0; i < 200; i++) {
        Level l;
        l.key = (uint64_t(rng()) << 32 | rng()) | 1;
        l.tag = uint64_t(rng()) << 32 | rng();
        l.data.resize(8 + rng() % 5000);
        for (auto& b : l.data) b = uint8_t(rng());
        levels.push_back(std::move(l));
    }
    {   // store, read back
        TexDiskCache c;
        c.Open(d, 64u << 20);
        CHECK(c.Enabled());
        for (auto& l : levels) c.Store(l.key, l.tag, l.data.data(), l.data.size());
        c.Flush();
        bool all = true;
        for (auto& l : levels) {
            std::vector<uint8_t> out(l.data.size());
            all = all && c.Lookup(l.key, l.tag, out.data(), out.size()) && out == l.data;
        }
        CHECK(all);
        std::vector<uint8_t> out(levels[0].data.size());
        CHECK(!c.Lookup(levels[0].key, levels[0].tag ^ 1, out.data(), out.size()));      // other source blocks
        CHECK(!c.Lookup(levels[0].key, levels[0].tag, out.data(), out.size() - 1));      // other size
        CHECK(!c.Lookup(0x1234567, levels[0].tag, out.data(), out.size()));              // unknown key
        CHECK(c.GetStats().entries == levels.size());
    }
    {   // a new run (new instance) finds everything again
        TexDiskCache c;
        c.Open(d, 64u << 20);
        bool all = true;
        for (auto& l : levels) {
            std::vector<uint8_t> out(l.data.size());
            all = all && c.Lookup(l.key, l.tag, out.data(), out.size()) && out == l.data;
        }
        CHECK(all);
        // storing the same level again does not grow the files
        const uint64_t before = c.GetStats().data_bytes;
        for (auto& l : levels) c.Store(l.key, l.tag, l.data.data(), l.data.size());
        c.Flush();
        CHECK(c.GetStats().data_bytes == before);
    }
    {   // a flipped byte in the data file is a miss, not a wrong texture
        FILE* f = fopen((d + "/tex_cache.dat").c_str(), "r+b");
        CHECK(f != nullptr);
        if (f) {
            fseek(f, 3, SEEK_SET);   // inside the first stored level
            int b = fgetc(f);
            fseek(f, 3, SEEK_SET);
            fputc(b ^ 0xff, f);
            fclose(f);
        }
        TexDiskCache c;
        c.Open(d, 64u << 20);
        std::vector<uint8_t> out(levels[0].data.size());
        CHECK(!c.Lookup(levels[0].key, levels[0].tag, out.data(), out.size()));
        CHECK(c.GetStats().corrupt == 1);
        std::vector<uint8_t> out1(levels[1].data.size());
        CHECK(c.Lookup(levels[1].key, levels[1].tag, out1.data(), out1.size()) && out1 == levels[1].data);
    }
    {   // a half-written index entry and a data file cut short: loads what is intact
        FILE* f = fopen((d + "/tex_cache.idx").c_str(), "ab");
        CHECK(f != nullptr);
        if (f) { const char junk[17] = {1}; fwrite(junk, 1, sizeof(junk), f); fclose(f); }
        CHECK(truncate((d + "/tex_cache.dat").c_str(), 4000) == 0);
        TexDiskCache c;
        c.Open(d, 64u << 20);
        const auto s = c.GetStats();
        CHECK(s.entries > 0 && s.entries < levels.size());
        struct stat st {};
        CHECK(stat((d + "/tex_cache.idx").c_str(), &st) == 0 && (st.st_size - 16) % 40 == 0);
        bool intact = true;
        for (auto& l : levels) {   // whatever the index still lists is correct
            std::vector<uint8_t> out(l.data.size());
            if (c.Lookup(l.key, l.tag, out.data(), out.size())) intact = intact && out == l.data;
        }
        CHECK(intact);
    }
    {   // another codec revision: the old contents are discarded
        FILE* f = fopen((d + "/tex_cache.idx").c_str(), "r+b");
        CHECK(f != nullptr);
        if (f) { fseek(f, 8, SEEK_SET); uint32_t rev = TexDiskCache::kCodecRevision + 1; fwrite(&rev, 4, 1, f); fclose(f); }
        TexDiskCache c;
        c.Open(d, 64u << 20);
        CHECK(c.GetStats().entries == 0 && c.GetStats().data_bytes == 0);
    }
    {   // size limit: levels beyond it are dropped, and what fit is still readable
        TexDiskCache c;
        c.Open(d, 20000);
        for (auto& l : levels) c.Store(l.key, l.tag, l.data.data(), l.data.size());
        c.Flush();
        const auto s = c.GetStats();
        CHECK(s.data_bytes <= 20000 && s.dropped > 0 && s.entries > 0);
    }
    {   // several threads storing and reading at once
        TexDiskCache c;
        c.Open(d + "/missing_dir", 1u << 20);   // cannot be opened: stays off, calls are harmless
        CHECK(!c.Enabled());
        CHECK(!c.Lookup(1, 2, nullptr, 0));
        c.Store(1, 2, nullptr, 0);
        TexDiskCache c2;
        c2.Open(d, 64u << 20);
        std::atomic<int> bad{0};
        std::vector<std::thread> ts;
        for (int t = 0; t < 4; t++)
            ts.emplace_back([&, t] {
                for (size_t i = size_t(t); i < levels.size(); i += 4) {
                    auto& l = levels[i];
                    c2.Store(l.key, l.tag, l.data.data(), l.data.size());
                    std::vector<uint8_t> out(l.data.size());
                    if (c2.Lookup(l.key, l.tag, out.data(), out.size()) && out != l.data) bad++;
                }
            });
        for (auto& t : ts) t.join();
        c2.Flush();
        CHECK(bad == 0);
        for (auto& l : levels) {
            std::vector<uint8_t> out(l.data.size());
            CHECK(c2.Lookup(l.key, l.tag, out.data(), out.size()) && out == l.data);
        }
    }
    unlink((d + "/tex_cache.dat").c_str());
    unlink((d + "/tex_cache.idx").c_str());
    rmdir(d.c_str());
}

static void TestCheats() {
    using namespace dsr::cheats;
    const std::string file =
        "Title line\r\n"
        "{Master}\r\n"
        "04000000 00000010 0000002A\r\n"  // main+0x10 = 42 (4 bytes)
        "\n"
        "[Pointer]\n"
        "58000000 00000100\n"            // r0 = [main+0x100] (8 bytes)
        "78000000 00000020\n"            // r0 += 0x20
        "64000000 00000000 12345678\n"   // [r0] = 0x12345678 (4 bytes)
        "[Keys]\n"
        "80000001\n"                     // if A held
        "04100000 00000008 00000001\n"   //   heap+8 = 1
        "21000000\n"                     // else
        "04100000 00000008 00000002\n"   //   heap+8 = 2
        "20000000\n"
        "[Loop] 30000000 00000003 04100000 0000000C 00000000 3100000\n"
        "[Bad]\n"
        "0400000 00000010\n";
    std::vector<Cheat> c = Parse(file);
    CHECK(c.size() == 5);
    CHECK(c[0].master && c[0].name == "Master" && c[0].error.empty() && c[0].code.size() == 3);
    CHECK(c[1].name == "Pointer" && c[1].error.empty() && c[1].code.size() == 7);
    CHECK(c[2].error.empty() && OpenBlocks(c[2].code) == 0);
    CHECK(!c[3].error.empty());  // "3100000" is 7 digits
    CHECK(!c[4].error.empty());
    CHECK(file.substr(c[1].begin, c[1].end - c[1].begin) == c[1].text && c[1].text.rfind("[Pointer]", 0) == 0);

    FakeMemory mem;
    const uint64_t ptr = 0x100100;
    memcpy(&mem.main[0x100], &ptr, 8);
    // Cheats run as one program (as on the Switch): registers carry over from one cheat to the next.
    std::vector<uint32_t> prog = c[0].code;
    prog.insert(prog.end(), c[1].code.begin(), c[1].code.end());
    Vm vm;
    CHECK(vm.Execute(prog, mem, 0, 0));
    CHECK(mem.U32(0x1010) == 42);
    CHECK(mem.U32(0x100120) == 0x12345678);
    CHECK(vm.Register(0) == 0x100120);
    CHECK(vm.Execute(c[2].code, mem, 0, 0));
    CHECK(mem.U32(0x100008) == 2);  // A not held: else branch
    CHECK(vm.Execute(c[2].code, mem, 1, 0));
    CHECK(mem.U32(0x100008) == 1);

    // Loop: heap+0x10.. 4 words = 7 via register 1 as a moving pointer (type A with increment).
    std::vector<uint32_t> loop = {0x40010000, 0x00000000, 0x00100010,  // r1 = 0x100010
                                  0x30020000, 0x00000004,              // loop r2 = 4
                                  0x40030000, 0x00000000, 0x00000007,  //   r3 = 7
                                  0xA4311000,                          //   [r1] = r3 (4 bytes), r1 += 4
                                  0x31020000};                         // end loop
    CHECK(Validate(loop).empty());
    CHECK(vm.Execute(loop, mem, 0, 0));
    for (int i = 0; i < 4; i++) CHECK(mem.U32(0x100010 + i * 4) == 7);
    CHECK(mem.U32(0x100020) == 0);

    // Register conditional (C0) against a static value, 9 arithmetic with an immediate, nested blocks.
    std::vector<uint32_t> cond = {0x40050000, 0x00000000, 0x00000005,      // r5 = 5
                                  0x94055100, 0x00000003,                  // r5 = r5 + 3 (4 bytes)
                                  0xC0455400, 0x00000008,                  // if r5 == 8
                                  0x80000002,                              //   if B held
                                  0x04100000, 0x00000030, 0x00000063,      //     heap+0x30 = 99
                                  0x20000000,
                                  0x04100000, 0x00000034, 0x00000058,      //   heap+0x34 = 88
                                  0x20000000};
    CHECK(Validate(cond).empty());
    CHECK(vm.Execute(cond, mem, 0, 0));
    CHECK(mem.U32(0x100030) == 0 && mem.U32(0x100034) == 88);
    CHECK(vm.Execute(cond, mem, 2, 0));
    CHECK(mem.U32(0x100030) == 99);

    // Outside the memory: counted, nothing breaks; an endless loop stops at the step limit.
    const size_t before = vm.failed_writes();
    CHECK(vm.Execute({0x04000000, 0x00009000, 0x00000001}, mem, 0, 0));
    CHECK(vm.failed_writes() == before + 1);
    CHECK(!vm.Execute({0x30000000, 0xFFFFFFFF, 0x31000000}, mem, 0, 0, 1000));
    CHECK(!Validate({0x04000000, 0x00000010}).empty());  // cut off
    CHECK(!Validate({0xE0000000}).empty());              // unknown type
}

// Translated shaders on disk: kept across opens, keyed, a torn last entry cut off, another build starts over.
static void TestShaderDiskCache() {
    using dsr::hle::nvn::shader::ShaderDiskCache;
    using dsr::hle::nvn::shader::TranslateResult;
    char path[] = "/tmp/dsr_shc_testXXXXXX";
    const int tfd = mkstemp(path);
    CHECK(tfd >= 0);
    close(tfd);
    ShaderDiskCache::Key k1{{1, 2, 3, 4, 5, 6, 7}}, k2{{1, 2, 3, 4, 5, 6, 8}};
    TranslateResult r;
    r.ok = true;
    r.info.instruction_count = 42;
    r.info.cbuf_mask = 5;
    r.spirv = {0x07230203, 1, 2, 3, 4};
    {
        ShaderDiskCache c;
        CHECK(c.Open(path, "abc", 0));
        TranslateResult o;
        CHECK(!c.Find(k1, &o));
        c.Add(k1, r);
        r.spirv.push_back(9);
        c.Add(k2, r);
        CHECK(c.Flush() == 2);
        CHECK(c.Find(k1, &o) && o.spirv.size() == 5 && o.info.instruction_count == 42 && o.info.cbuf_mask == 5);
    }
    {
        // A torn write after the two entries.
        FILE* f = fopen(path, "ab");
        CHECK(f);
        fwrite("\x45\x58\x48\x53garbage", 1, 11, f);
        fclose(f);
        ShaderDiskCache c;
        CHECK(c.Open(path, "abc", 0));
        CHECK(c.Entries() == 2);
        TranslateResult o;
        CHECK(c.Find(k2, &o) && o.spirv.size() == 6 && o.spirv[5] == 9);
    }
    {
        ShaderDiskCache c;
        CHECK(c.Open(path, "abd", 0));
        CHECK(c.Entries() == 0 && c.StartedOver());
    }
    unlink(path);
}

int main() {
    struct T { const char* name; void (*fn)(); } tests[] = {
        {"lz4", TestLz4},
        {"shader_disk_cache", TestShaderDiskCache},
        {"sha256", TestSha256},
        {"standard_allocator", TestStandardAllocator},
        {"os_sync", TestOsSync},
        {"null_nvn", TestNullNvn},
        {"nvn_commands", TestNvnCommands},
        {"shader_translator", TestShaderTranslator},
        {"block_linear", TestBlockLinear},
        {"etc_encode", TestEtcEncode},
        {"astc_encode", TestAstcEncode},
        {"bc1_to_astc", TestBc1ToAstc},
        {"flat_map", TestFlatMap},
        {"astc_block_sizes", TestAstcBlockSizes},
        {"bc7_bc6h", TestBc7Bc6h},
        {"guest_range_after_destroy", TestGuestRangeAfterDestroy},
        {"bc_decode_rows", TestBcDecodeRows},
        {"tex_disk_cache", TestTexDiskCache},
        {"cheats", TestCheats},
#if defined(__aarch64__)
        {"abi_arm64", TestAbi},
#endif
    };
    for (const T& t : tests) {
        int before = g_failures;
        t.fn();
        printf("%-20s %s\n", t.name, g_failures == before ? "ok" : "FAILED");
    }
#if !defined(__aarch64__)
    printf("%-20s skipped (not arm64)\n", "abi_arm64");
#endif
    printf("%d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
