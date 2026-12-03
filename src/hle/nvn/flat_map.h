#pragma once
// Open-addressing hash table from 64-bit keys to V, for the per-draw caches the render thread looks up several
// times per draw (uploads, geometry, index ranges): no allocation per entry (std::unordered_map allocated a node
// for each of the thousands of entries a frame adds; operator new and free were ~5% of the render thread) and
// Clear() is O(1) (a generation counter), as the upload cache is emptied at every list and every in-list write.
// Find()'s pointer is valid until the next Insert().
//
// Growing is spread out. A table that doubled in one go re-inserted every entry and touched every byte of the new
// storage at once: the geometry table (~110-byte slots) going from 262144 to 524288 slots took the render thread
// ~45 ms (Thor log 12-03 12:45:46 and 12:52:30: 33 ms frames with nothing loading; FlatMap<GeoEntry>::Insert and
// the vector's allocation in the profile, then munmap of the old storage). Now a grow allocates the new storage
// (for plain values: calloc, zero pages handed out as they are first written; a zero slot is an empty one), and
// each later Insert moves a few dozen entries from the old storage, which is freed once empty. Until then Find
// looks in both.
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>
#include <type_traits>
#include <utility>

namespace dsr::hle::nvn {

template <typename V>
class FlatMap {
    struct Slot {
        uint64_t key;
        uint32_t gen;  // == the table's gen: occupied; kMoved: an entry moved to the new storage (keeps probe chains)
        V val;
    };
    static constexpr uint32_t kMoved = 0xFFFFFFFFu;
    static constexpr bool kPlain = std::is_trivially_copyable_v<V> && std::is_trivially_destructible_v<V>;
    static constexpr size_t kMovePerInsert = 32;

    struct Table {
        Slot* slots = nullptr;
        size_t cap = 0, mask = 0, count = 0;  // count: occupied slots
        int shift = 64;
        uint32_t gen = 1;
        size_t scan = 0;  // the old table: next slot to move
    };

public:
    explicit FlatMap(size_t capacity = 1024) { Alloc(cur_, capacity); }  // a power of two
    ~FlatMap() {
        Free(cur_);
        Free(old_);
    }
    // Copies (Image holds one and is copied): the current storage after moving whatever is left of the old.
    FlatMap(const FlatMap& o) { CopyFrom(o); }
    FlatMap& operator=(const FlatMap& o) {
        if (this != &o) {
            Free(cur_);
            Free(old_);
            CopyFrom(o);
        }
        return *this;
    }
    FlatMap(FlatMap&& o) noexcept { Swap(o); }
    FlatMap& operator=(FlatMap&& o) noexcept {
        if (this != &o) {
            Free(cur_);
            Free(old_);
            cur_ = Table{};
            old_ = Table{};
            Swap(o);
        }
        return *this;
    }

    V* Find(uint64_t key) {
        if (Slot* s = FindSlot(cur_, key)) return &s->val;
        if (old_.slots)
            if (Slot* s = FindSlot(old_, key)) return &s->val;
        return nullptr;
    }
    V& Insert(uint64_t key, const V& v) {
        if (old_.slots) {
            MoveSome(kMovePerInsert);
            if (old_.slots)
                if (Slot* s = FindSlot(old_, key)) {  // replaced: the old copy goes
                    s->gen = kMoved;
                    old_.count--;
                    if (!old_.count) Free(old_);
                }
        }
        if ((size() + 1) * 2 > cur_.cap) {
            if (old_.slots) MoveSome(old_.cap);  // still moving from the last grow: finish it first
            old_ = cur_;
            old_.scan = 0;
            cur_ = Table{};
            Alloc(cur_, old_.cap * 2);
            MoveSome(kMovePerInsert);
        }
        return Put(cur_, key, v);
    }
    void Clear() {
        if (old_.slots) Free(old_);
        if (!cur_.count) return;
        cur_.count = 0;
        if (++cur_.gen == 0 || cur_.gen == kMoved) {  // wrapped: forget every slot for real
            for (size_t i = 0; i < cur_.cap; i++) cur_.slots[i].gen = 0;
            cur_.gen = 1;
        }
    }
    size_t size() const { return cur_.count + old_.count; }
    // Keeps the entries `keep(value)` accepts (a rebuild: pointers from Find are invalid after it).
    template <typename F>
    void Retain(F keep) {
        if (old_.slots) MoveSome(old_.cap);
        Table old = cur_;
        size_t live = 0;
        for (size_t i = 0; i < old.cap; i++)
            if (old.slots[i].gen == old.gen && keep(old.slots[i].val)) live++;
        size_t cap = 1024;
        while (cap < live * 2 + 2) cap *= 2;
        cur_ = Table{};
        Alloc(cur_, cap);
        for (size_t i = 0; i < old.cap; i++)
            if (old.slots[i].gen == old.gen && keep(old.slots[i].val)) Put(cur_, old.slots[i].key, old.slots[i].val);
        Free(old);
    }

private:
    Table cur_, old_;

    void CopyFrom(const FlatMap& o) {
        Alloc(cur_, o.cur_.cap);
        for (const Table* t : {&o.old_, &o.cur_})
            for (size_t i = 0; t->slots && i < t->cap; i++)
                if (t->slots[i].gen == t->gen) Put(cur_, t->slots[i].key, t->slots[i].val);
    }
    void Swap(FlatMap& o) {
        std::swap(cur_, o.cur_);
        std::swap(old_, o.old_);
    }
    static size_t Index(const Table& t, uint64_t key) { return size_t((key * 0x9E3779B97F4A7C15ull) >> t.shift); }
    static Slot* FindSlot(Table& t, uint64_t key) {
        for (size_t i = Index(t, key);; i = (i + 1) & t.mask) {
            Slot& s = t.slots[i];
            if (s.gen == t.gen) {
                if (s.key == key) return &s;
            } else if (s.gen != kMoved) {
                return nullptr;  // empty: the end of the chain
            }
        }
    }
    static V& Put(Table& t, uint64_t key, const V& v) {
        for (size_t i = Index(t, key);; i = (i + 1) & t.mask) {
            Slot& s = t.slots[i];
            if (s.gen != t.gen) {  // the new table has no moved markers: anything else is free
                s.gen = t.gen;
                s.key = key;
                s.val = v;
                t.count++;
                return s.val;
            }
            if (s.key == key) {
                s.val = v;
                return s.val;
            }
        }
    }
    // Moves up to n slots' worth of the old table's entries into the current one; frees it once empty.
    void MoveSome(size_t n) {
        Table& o = old_;
        for (size_t k = 0; k < n && o.scan < o.cap; k++, o.scan++) {
            Slot& s = o.slots[o.scan];
            if (s.gen != o.gen) continue;
            Put(cur_, s.key, s.val);
            s.gen = kMoved;
            o.count--;
        }
        if (o.scan >= o.cap || !o.count) Free(o);
    }
    static void Alloc(Table& t, size_t cap) {
        if constexpr (kPlain) {
            t.slots = static_cast<Slot*>(std::calloc(cap, sizeof(Slot)));  // zero pages until written
            if (!t.slots) std::abort();
        } else {
            t.slots = static_cast<Slot*>(::operator new(cap * sizeof(Slot)));
            for (size_t i = 0; i < cap; i++) new (&t.slots[i]) Slot{0, 0, V{}};
        }
        t.cap = cap;
        t.mask = cap - 1;
        t.shift = 64 - __builtin_ctzll(cap);
        t.gen = 1;
        t.count = 0;
        t.scan = 0;
    }
    static void Free(Table& t) {
        if (!t.slots) return;
        if constexpr (kPlain) {
            std::free(t.slots);
        } else {
            for (size_t i = 0; i < t.cap; i++) t.slots[i].~Slot();
            ::operator delete(t.slots);
        }
        t = Table{};
    }
};

}  // namespace dsr::hle::nvn
