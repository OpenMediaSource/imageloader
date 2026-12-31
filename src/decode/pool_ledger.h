#ifndef IMAGELOADER_POOL_LEDGER_H
#define IMAGELOADER_POOL_LEDGER_H

// The device-side resident pool's bookkeeping, without the pool: what is idle,
// what a request may reuse, and which slots the budget no longer holds (design
// §7.2.6).
//
// The pool itself cannot be tested where no device exists — it hands out
// ID3D12Decoder/ID3D12Resource objects. Every rule that decides whether a decode
// pays for a rebuild, though, is arithmetic over (kind, key, bytes): the exact-key
// match, the "at least this size" match for buffers, the release-order eviction,
// the byte budget and the generation drop. Those live here, hardware-free, so
// `imageloader_pool_ledger_test` can assert them in a CPU-only build. The backend
// keeps the objects in one id-keyed map per kind and only translates ledger
// verdicts into COM and GpuContext calls.
//
// No d3d12.h/guiddef.h: a heap type stays a plain uint32 and a profile identity is
// the catalog's own ProfileId.

#include <cstdint>
#include <vector>

#include "profile_catalog.h"

namespace imageloader
{
namespace pool
{
    // What a pooled object is. The kind decides how a later request matches it.
    enum class Kind
    {
        // A decoder and its heap, keyed on profile and geometry.
        Decoder,
        // An NV12 output surface, keyed on geometry.
        Surface,
        // A staging buffer, keyed on heap type and "at least this many bytes, and
        // at most kStagingWasteFactor times that". The second half is what keeps a
        // 4K read-back from being pinned by every 1080p request.
        Buffer,
        // An allocator/list pair, taken in release order: any idle pair serves any
        // request, because a video decode list carries no size.
        Command,
    };

    // What a request needs from a slot. Only the fields its kind reads are used.
    struct Key
    {
        Kind kind = Kind::Surface;
        // The device slot the object must belong to: with codecs spread over more
        // than one adapter (N-17c) the same profile and geometry exist on each, and
        // a surface from one card can never be handed to a decode on another.
        uint32_t device = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        profile::ProfileId profile{};
        bool has_profile = false;
        // Buffer: the smallest acceptable size.
        uint64_t bytes = 0;
        // Buffer: D3D12_HEAP_TYPE as an integer, so this header stays D3D-free.
        uint32_t heap = 0;
    };

    // One idle object: the caller's handle plus what a match and the budget need.
    // Ids are assigned by the caller and never 0, so 0 can mean "no slot".
    struct Slot
    {
        uint64_t id = 0;
        Key key;
        uint64_t bytes = 0;
    };

    class Ledger
    {
    public:
        static constexpr uint64_t kDefaultBudgetBytes = 64ull * 1024ull * 1024ull;
        static constexpr uint64_t kDefaultStagingBudgetBytes =
            64ull * 1024ull * 1024ull;
        // How much larger than the request a reused transfer buffer may be. A 4K
        // read-back is 33 MB and a 1080p one 8.3 MB, so "any buffer at least this
        // big" let the small request pin the large buffer and the next 4K block
        // rebuild it; capping the waste means the two sizes live side by side.
        static constexpr uint64_t kStagingWasteFactor = 2;

        // IMAGELOADER_D3D12_POOL_MB (device book) and IMAGELOADER_D3D12_STAGING_MB
        // (staging book) in bytes. Absent, empty or unparsable text keeps the
        // fallback, so a typo never silently turns pooling off; 0 on the device
        // book disables pooling entirely (the pre-pool path, for A/B), 0 on the
        // staging book means transfer buffers are never kept.
        static uint64_t BudgetFromEnv(const char* text,
            uint64_t fallback = kDefaultBudgetBytes);

        // Two books (P1-4b). The objects a decode keeps resident have different
        // lifetimes and different reasons to be bounded: decoder pairs, surfaces
        // and command pairs are the decode's working set, while read-back and
        // upload buffers are the transfer path. Sharing one cap made them
        // compete — a 4K read-back (33 MB) alone ate half of the 64 MiB device
        // budget and the working set sat at 60/64 (design §7.2.4).
        explicit Ledger(uint64_t device_bytes,
            uint64_t staging_bytes = kDefaultStagingBudgetBytes);

        Ledger(const Ledger&) = delete;
        Ledger& operator=(const Ledger&) = delete;

        uint64_t Budget() const { return budget_; }
        uint64_t StagingBudget() const { return staging_budget_; }

        // True when nothing may be kept: every object goes back to the device.
        // The device book is the switch, so `IMAGELOADER_D3D12_POOL_MB=0` still
        // means "pooling off" rather than "half of it off".
        bool Off() const { return budget_ == 0; }

        // A device change invalidates every pooled object; so does turning pooling
        // off. `drop` receives what the caller has to destroy, oldest first.
        void Sync(uint64_t generation, std::vector<Slot>& drop);

        // Removes and returns the slot a request may reuse, 0 when none matches.
        // A miss is counted, so `Hits()`/`Misses()` describe the same events the
        // pool reports to GpuContext.
        uint64_t Take(const Key& want, Slot* taken = nullptr);

        // Adds an idle object and evicts until each book's budget holds again.
        // Returns true when the slot was kept; false means it is in `drop` instead
        // (pooling off, or the staging book is capped at 0 so a buffer is never
        // worth keeping). Callers may ignore the result and just empty `drop`.
        bool Put(const Key& key, uint64_t bytes, uint64_t id, std::vector<Slot>& drop);

        // Bytes the idle set occupies, per book and in total, which is what each
        // budget bounds.
        uint64_t IdleBytes() const;
        uint64_t IdleDeviceBytes() const;
        uint64_t IdleStagingBytes() const;
        size_t IdleSlots() const { return slots_.size(); }
        uint64_t Hits() const { return hits_; }
        uint64_t Misses() const { return misses_; }
        // Slots handed back to the caller to destroy (off, generation change or
        // eviction), for tests and diagnostics.
        uint64_t Dropped() const { return dropped_; }

    private:
        static bool Matches(const Slot& slot, const Key& want);
        // True when the slot belongs to the staging book (transfer buffers) rather
        // than the device book (decode working set).
        static bool IsStaging(const Slot& slot)
        {
            return slot.key.kind == Kind::Buffer;
        }
        // Evicts oldest-first until each book fits: the staging book drops its
        // buffers in release order, the device book drops decoder pairs, then
        // surfaces, then command pairs. Only the ledger's own containers are
        // counted — the global resident total also carries resources the pool
        // cannot evict (the GPU convert target), and comparing against that once
        // evicted a 4K working set every block (design §7.2.6).
        void Trim(std::vector<Slot>& drop);
        void TrimStaging(std::vector<Slot>& drop);
        void TrimDevice(std::vector<Slot>& drop);

        std::vector<Slot> slots_;
        uint64_t budget_ = 0;
        uint64_t staging_budget_ = 0;
        uint64_t generation_ = 0;
        uint64_t hits_ = 0;
        uint64_t misses_ = 0;
        uint64_t dropped_ = 0;
    };
}
}

#endif // IMAGELOADER_POOL_LEDGER_H
