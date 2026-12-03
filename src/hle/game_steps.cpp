// The game's map-loading state machine, logged during stalled loading screens (issue #134).
//
// The engine loads a map through a "MoveMapStep" object: a small state machine whose current step (an int at +0xc;
// the step functions are a table at +0x20) runs once a frame from the main thread. Version 1.0.3 of the game keeps
// the step names (STEP_BeginInit, STEP_MsbLoad, STEP_MsbLoadWait, STEP_WorldResWait, ... STEP_MoveMap, STEP_Finish)
// in a table right after the class's vtable; 1.0.0 has the same class without the names. A stalled loading screen
// sits in one of the Wait / Check steps: which one says what the game waits for.
//
// Nothing here depends on a game build's addresses: the class is found in the loaded game by its name. The function
// returning the name (adrp x0 / add x0 / ret) is the vtable's slot 5 (vtable + 0x28); its step-name getter and step
// update follow, then (1.0.3) the name table at vtable + 0x40. Objects are found by scanning the guest heap for
// that vtable pointer. Memory is read through /proc/self/mem (a page that cannot be read is skipped, not a crash).
#include <fcntl.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "common/log.h"
#include "hle/os/heap.h"
#include "runtime/runtime.h"

namespace dsr::hle::game {
namespace {
constexpr const char* kTag = "game";

int MemFd() {
    static int fd = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
    return fd;
}
bool Read(uintptr_t a, void* out, size_t n) {
    const int fd = MemFd();
    return fd >= 0 && pread64(fd, out, n, off64_t(a)) == ssize_t(n);
}
template <typename F>
void ForChunks(uintptr_t begin, size_t size, size_t overlap, F&& f) {
    constexpr size_t kChunk = 4u << 20;
    std::vector<uint8_t> buf(kChunk + overlap);
    for (size_t off = 0; off < size; off += kChunk) {
        const size_t n = std::min(kChunk + overlap, size - off);
        if (Read(begin + off, buf.data(), n)) {
            if (!f(begin + off, buf.data(), n)) return;
            continue;
        }
        // Part of it unreadable: 64 KB at a time, the unreadable pieces skipped.
        constexpr size_t kPiece = 64u << 10;
        for (size_t p = 0; p < n; p += kPiece) {
            const size_t m = std::min(kPiece + overlap, n - p);
            if (Read(begin + off + p, buf.data(), m) && !f(begin + off + p, buf.data(), m)) return;
        }
    }
}
std::string CString(uintptr_t a) {
    char s[64] = {};
    if (!Read(a, s, sizeof s - 1)) return "";
    return std::string(s, strnlen(s, sizeof s - 1));
}

struct StepClass {
    const char* name;
    bool searched = false;
    uintptr_t vtable = 0;
    std::vector<std::string> steps;  // names, when the game has them
    std::vector<uintptr_t> last;     // objects found by the last scan (checked first: the scan reads the whole heap)
};

std::string Hex(uintptr_t a, size_t n) {
    std::vector<uint64_t> w((n + 7) / 8);
    if (!Read(a, w.data(), w.size() * 8)) return "(unreadable)";
    std::string s;
    char b[20];
    for (uint64_t v : w) {
        snprintf(b, sizeof b, "%s%016llx", s.empty() ? "" : " ", (unsigned long long)v);
        s += b;
    }
    return s;
}

// STEP_AreaResCheck / STEP_BlockResCheck (1.0.3): the step calls two checks on the object at +0x60 (call it A) and
// moves on once both pass. One of them (main+0x34ec64) walks a list in A->+0x8 (M): count at M+0xd70, entries of
// 0xd8 bytes at M+0xd78, and passes when every entry's state (+0x2c) is 0 or 6. The other (main+0x3426e8) reads
// A+0x10 and A+0x70. Logged raw: which entry is stuck, in which state, says what the area waits for.
void LogAreaRes(uintptr_t obj) {
    uint64_t a = 0, m = 0;
    if (!Read(obj + 0x60, &a, 8) || !a) return;
    LOGW(kTag, "  area resources A=0x%llx: %s", (unsigned long long)a, Hex(a, 0x80).c_str());
    if (!Read(a + 0x8, &m, 8) || !m) return;
    int32_t n = 0, n2 = 0;
    uint64_t arr = 0, arr2 = 0;
    Read(m + 0xd70, &n, 4);
    Read(m + 0xd78, &arr, 8);
    Read(m + 0xd88, &n2, 4);
    Read(m + 0xd90, &arr2, 8);
    LOGW(kTag, "  M=0x%llx: %d entries at 0x%llx, %d blocks at 0x%llx | M+0xd70..0xdb0: %s", (unsigned long long)m, n,
         (unsigned long long)arr, n2, (unsigned long long)arr2, Hex(m + 0xd70, 0x40).c_str());
    for (int i = 0; arr && i < n && i < 24; i++) {
        const uintptr_t e = arr + uintptr_t(i) * 0xd8;
        int32_t st = -1;
        Read(e + 0x2c, &st, 4);
        LOGW(kTag, "    entry %d state %d%s: %s", i, st, st == 0 || st == 6 ? "" : "  <- not done",
             Hex(e, 0x60).c_str());
    }
    for (int i = 0; arr2 && i < n2 && i < 24; i++) {
        const uintptr_t e = arr2 + uintptr_t(i) * 0x268;
        int32_t st = -1;
        Read(e + 0x78, &st, 4);
        LOGW(kTag, "    block %d state %d: %s", i, st, Hex(e + 0x20, 0x60).c_str());
    }
}
StepClass g_classes[] = {{"MoveMapStep"}, {"NetworkCheckStep"}};

void Locate(StepClass& c) {
    c.searched = true;
    const loader::Module& m = dsr::GetRuntime().main;
    const uintptr_t base = m.base();
    const size_t size = m.size();
    // The class name, as a whole string.
    const std::string want = std::string(1, '\0') + c.name + std::string(1, '\0');
    uintptr_t str = 0;
    ForChunks(base, size, 64, [&](uintptr_t at, const uint8_t* p, size_t n) {
        const void* hit = memmem(p, n, want.data(), want.size());
        if (hit) str = at + (static_cast<const uint8_t*>(hit) - p) + 1;
        return !hit;
    });
    if (!str) return;
    // The function returning it: adrp x0, page; add x0, x0, #lo; ret.
    uintptr_t fn = 0;
    ForChunks(base, size, 12, [&](uintptr_t at, const uint8_t* p, size_t n) {
        for (size_t i = 0; i + 12 <= n; i += 4) {
            uint32_t w[3];
            memcpy(w, p + i, 12);
            if ((w[0] & 0x9f00001f) != 0x90000000 || w[2] != 0xd65f03c0 || (w[1] & 0xffc003ff) != 0x91000000) continue;
            const uintptr_t pc = at + i;
            int64_t imm = int64_t((((w[0] >> 5) & 0x7ffff) << 2) | ((w[0] >> 29) & 3));
            if (imm & (1 << 20)) imm -= 1 << 21;
            const uintptr_t t = (pc & ~uintptr_t(0xfff)) + uintptr_t(imm << 12) + ((w[1] >> 10) & 0xfff);
            if (t == str) {
                fn = pc;
                return false;
            }
        }
        return true;
    });
    if (!fn) return;
    // The vtable slot holding it (slot 5), checked: the next two slots point into the game too.
    ForChunks(base, size, 8, [&](uintptr_t at, const uint8_t* p, size_t n) {
        for (size_t i = 0; i + 8 <= n; i += 8) {
            uint64_t v;
            memcpy(&v, p + i, 8);
            if (v != fn) continue;
            uint64_t next[2];
            if (!Read(at + i + 8, next, sizeof next) || !m.Contains(next[0]) || !m.Contains(next[1])) continue;
            c.vtable = at + i - 0x28;
            return false;
        }
        return true;
    });
    if (!c.vtable) return;
    // Step names (1.0.3): a table of string pointers right after the vtable's slots.
    for (int i = 0; i < 32; i++) {
        uint64_t p = 0;
        if (!Read(c.vtable + 0x40 + 8 * i, &p, 8) || !m.Contains(p)) break;
        const std::string s = CString(p);
        if (s.rfind("STEP_", 0) != 0) break;
        c.steps.push_back(s);
    }
    LOGI(kTag, "%s: vtable main+0x%lx, %zu step names", c.name, (unsigned long)(c.vtable - base), c.steps.size());
}
}  // namespace

void LogLoadingSteps() {
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    uintptr_t heap = 0;
    size_t heap_size = 0;
    os::GuestHeapRange(&heap, &heap_size);
    if (!heap) return;
    const uintptr_t base = dsr::GetRuntime().main.base();
    for (StepClass& c : g_classes) {
        if (!c.searched) Locate(c);
        if (!c.vtable) {
            LOGW(kTag, "%s: not found in this game build", c.name);
            continue;
        }
        int found = 0;
        auto report = [&](uintptr_t obj) {
            uint64_t f[12] = {};
            if (!Read(obj, f, sizeof f) || f[0] != c.vtable) return false;
            const int step = int32_t(f[1] >> 32);  // +0xc
            const char* name = step >= 0 && size_t(step) < c.steps.size() ? c.steps[size_t(step)].c_str()
                               : c.steps.empty()                            ? "(this build has no step names)"
                                                                            : "(out of range)";
            LOGW(kTag, "%s @0x%lx: step %d %s | +0x00..0x58: %016llx %016llx %016llx %016llx %016llx %016llx "
                       "%016llx %016llx %016llx %016llx %016llx %016llx",
                 c.name, (unsigned long)obj, step, name, (unsigned long long)(f[0] - base),
                 (unsigned long long)f[1], (unsigned long long)f[2], (unsigned long long)f[3],
                 (unsigned long long)f[4], (unsigned long long)f[5], (unsigned long long)f[6],
                 (unsigned long long)f[7], (unsigned long long)f[8], (unsigned long long)f[9],
                 (unsigned long long)f[10], (unsigned long long)f[11]);
            if (strstr(name, "ResCheck")) LogAreaRes(obj);
            found++;
            return true;
        };
        // The objects found last time, if they are still there; otherwise a scan of the heap (seconds of reads).
        std::vector<uintptr_t> now;
        for (uintptr_t obj : c.last)
            if (report(obj)) now.push_back(obj);
        if (now.empty())
            ForChunks(heap, heap_size, 0, [&](uintptr_t at, const uint8_t* p, size_t n) {
                for (size_t i = 0; i + 8 <= n; i += 8) {
                    uint64_t v;
                    memcpy(&v, p + i, 8);
                    if (v == c.vtable && report(at + i)) now.push_back(at + i);
                    if (now.size() >= 6) return false;
                }
                return true;
            });
        c.last = now;
        if (!found) LOGW(kTag, "%s: no object in the guest heap (not loading a map through it)", c.name);
    }
}

}  // namespace dsr::hle::game
