#pragma once
// Translated shaders kept on disk (the render thread translated every shader the game used again each session:
// 13-22 ms frames whenever new effects came into view, Thor 16:27 log).
//
// One file in the cache folder, entries appended as shaders are translated: the key (the game shader's code hash
// and the translation options), the ShaderInfo and the SPIR-V. The header names the build that wrote it and the
// pvr_safe flag (both change the SPIR-V): a file from another build or setting is started over. Opening reads
// only the entries' keys and offsets; an entry is read when its shader is needed (pread, checksummed). A torn
// last entry (the app killed mid-write) is cut off. Shared by every renderer of the process (a GPU recovery makes
// a new one), thread-safe.

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "hle/nvn/shader/translator.h"

namespace dsr::hle::nvn::shader {

class ShaderDiskCache {
public:
    static constexpr int kKeyWords = 7;
    struct Key {
        uint32_t w[kKeyWords];
        bool operator==(const Key& o) const { return memcmp(w, o.w, sizeof(w)) == 0; }
    };
    struct KeyHash {
        size_t operator()(const Key& k) const {
            uint64_t h = 1469598103934665603ull;
            for (uint32_t v : k.w) h = (h ^ v) * 1099511628211ull;
            return size_t(h);
        }
    };

    // Opens (or creates) the file; false when it cannot be used (the cache is then off).
    bool Open(const std::string& path, const char* build, uint32_t flags) {
        std::lock_guard<std::mutex> lk(m_);
        if (fd_ >= 0) return true;
        fd_ = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (fd_ < 0) return false;
        Header want{};
        memcpy(want.magic, "DSRSHC01", 8);
        snprintf(want.build, sizeof(want.build), "%s", build ? build : "");
        want.info_size = uint32_t(sizeof(ShaderInfo));
        want.flags = flags;
        Header have{};
        struct stat st {};
        fstat(fd_, &st);
        const bool ok = st.st_size >= off_t(sizeof(Header)) && pread(fd_, &have, sizeof(have), 0) == ssize_t(sizeof(have)) &&
                        memcmp(&have, &want, sizeof(Header)) == 0 && st.st_size < kMaxBytes;
        if (!ok) {
            started_over_ = st.st_size > 0;
            if (ftruncate(fd_, 0) != 0 || pwrite(fd_, &want, sizeof(want), 0) != ssize_t(sizeof(want))) {
                close(fd_);
                fd_ = -1;
                return false;
            }
            end_ = sizeof(Header);
            return true;
        }
        // Index the entries.
        off_t at = sizeof(Header);
        while (at + off_t(sizeof(EntryHead)) <= st.st_size) {
            EntryHead e{};
            if (pread(fd_, &e, sizeof(e), at) != ssize_t(sizeof(e)) || e.magic != kEntryMagic ||
                e.info_size != sizeof(ShaderInfo) || e.words > (1u << 22))
                break;
            const off_t body = at + off_t(sizeof(e));
            const off_t next = body + off_t(sizeof(ShaderInfo)) + off_t(e.words) * 4;
            if (next > st.st_size) break;
            index_[e.key] = {body, e.words, e.sum};
            at = next;
        }
        if (at < st.st_size && ftruncate(fd_, at) != 0) {
            close(fd_);
            fd_ = -1;
            return false;
        }
        end_ = at;
        return true;
    }
    size_t Entries() {
        std::lock_guard<std::mutex> lk(m_);
        return index_.size();
    }
    bool StartedOver() const { return started_over_; }

    // The cached translation, or false.
    bool Find(const Key& key, TranslateResult* out) {
        std::lock_guard<std::mutex> lk(m_);
        if (fd_ < 0) return false;
        auto it = index_.find(key);
        if (it == index_.end()) return false;
        const Loc& l = it->second;
        std::vector<uint8_t> body(sizeof(ShaderInfo) + size_t(l.words) * 4);
        if (pread(fd_, body.data(), body.size(), l.at) != ssize_t(body.size()) || Sum(body.data(), body.size()) != l.sum) {
            index_.erase(it);
            return false;
        }
        memcpy(&out->info, body.data(), sizeof(ShaderInfo));
        out->spirv.resize(l.words);
        memcpy(out->spirv.data(), body.data() + sizeof(ShaderInfo), size_t(l.words) * 4);
        out->ok = true;
        out->error.clear();
        return true;
    }

    // Queues a translation for the file (Flush writes it).
    void Add(const Key& key, const TranslateResult& r) {
        if (!r.ok || r.spirv.empty()) return;
        std::lock_guard<std::mutex> lk(m_);
        if (fd_ < 0 || index_.count(key) || end_ > kMaxBytes) return;
        for (const Pending& p : pending_)
            if (p.key == key) return;
        // Laid out here (a copy), checksummed by Flush (off the render thread).
        Pending p;
        p.key = key;
        p.bytes.resize(sizeof(EntryHead) + sizeof(ShaderInfo) + r.spirv.size() * 4);
        memcpy(p.bytes.data() + sizeof(EntryHead), &r.info, sizeof(ShaderInfo));
        memcpy(p.bytes.data() + sizeof(EntryHead) + sizeof(ShaderInfo), r.spirv.data(), r.spirv.size() * 4);
        pending_.push_back(std::move(p));
    }
    // Writes the queued entries (any thread; a few hundred KB at most). Returns how many.
    size_t Flush() {
        std::vector<Pending> todo;
        {
            std::lock_guard<std::mutex> lk(m_);
            todo.swap(pending_);
        }
        for (Pending& p : todo) {
            EntryHead e{};
            e.magic = kEntryMagic;
            e.key = p.key;
            e.info_size = sizeof(ShaderInfo);
            e.words = uint32_t((p.bytes.size() - sizeof(EntryHead) - sizeof(ShaderInfo)) / 4);
            e.sum = Sum(p.bytes.data() + sizeof(e), p.bytes.size() - sizeof(e));
            memcpy(p.bytes.data(), &e, sizeof(e));
        }
        size_t n = 0;
        for (Pending& p : todo) {
            std::lock_guard<std::mutex> lk(m_);
            if (fd_ < 0 || index_.count(p.key)) continue;
            if (pwrite(fd_, p.bytes.data(), p.bytes.size(), end_) != ssize_t(p.bytes.size())) {
                if (ftruncate(fd_, end_) != 0) {
                }
                break;
            }
            EntryHead e;
            memcpy(&e, p.bytes.data(), sizeof(e));
            index_[p.key] = {end_ + off_t(sizeof(EntryHead)), e.words, e.sum};
            end_ += off_t(p.bytes.size());
            n++;
        }
        return n;
    }

private:
    static constexpr off_t kMaxBytes = 96l << 20;
    static constexpr uint32_t kEntryMagic = 0x53485845;  // "EXHS"
    struct Header {
        char magic[8];
        char build[24];
        uint32_t info_size;
        uint32_t flags;
    };
    struct EntryHead {
        uint32_t magic;
        Key key;
        uint32_t info_size;
        uint32_t words;
        uint32_t sum;
    };
    struct Loc {
        off_t at;
        uint32_t words;
        uint32_t sum;
    };
    struct Pending {
        Key key;
        std::vector<uint8_t> bytes;
    };
    // 8 bytes a step (a byte-wise hash of every shader read took the render thread ~60 us each).
    static uint32_t Sum(const uint8_t* p, size_t n) {
        uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
        size_t i = 0;
        for (; i + 8 <= n; i += 8) {
            uint64_t w;
            memcpy(&w, p + i, 8);
            h = (h ^ w) * 0xff51afd7ed558ccdull;
            h ^= h >> 32;
        }
        for (; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
        return uint32_t(h ^ (h >> 32));
    }

    std::mutex m_;
    int fd_ = -1;
    off_t end_ = 0;
    bool started_over_ = false;
    std::unordered_map<Key, Loc, KeyHash> index_;
    std::vector<Pending> pending_;
};

// The process's cache (every renderer uses this one).
inline ShaderDiskCache& DiskCache() {
    static ShaderDiskCache c;
    return c;
}

}  // namespace dsr::hle::nvn::shader
