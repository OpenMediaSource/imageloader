// The resident pool's rules, without the pool (design §7.2.6).
//
// The pool hands out decoder/surface/buffer/command objects and therefore needs a
// device; the decisions that matter — which idle object a request may reuse, what
// the byte budget still holds, what a device change invalidates — are arithmetic
// over (kind, key, bytes) and now live in src/decode/pool_ledger.*. This asserts
// them, so a change to the reuse or eviction rule fails here instead of only
// showing up as a stall on a machine that can decode.
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "pool_ledger.h"

namespace
{
    int g_failures = 0;

    void Check(bool condition, const char* what)
    {
        if (condition)
            return;
        std::printf("FAIL %s\n", what);
        std::fflush(stdout);
        ++g_failures;
    }

    constexpr uint64_t kMiB = 1024ull * 1024ull;

    imageloader::profile::ProfileId Profile(uint32_t data1)
    {
        imageloader::profile::ProfileId id{};
        id.data1 = data1;
        return id;
    }

    imageloader::pool::Key SurfaceKey(uint32_t width, uint32_t height)
    {
        imageloader::pool::Key key;
        key.kind = imageloader::pool::Kind::Surface;
        key.width = width;
        key.height = height;
        return key;
    }

    imageloader::pool::Key DecoderKey(uint32_t width, uint32_t height,
        uint32_t profile_id)
    {
        imageloader::pool::Key key;
        key.kind = imageloader::pool::Kind::Decoder;
        key.width = width;
        key.height = height;
        key.profile = Profile(profile_id);
        key.has_profile = true;
        return key;
    }

    imageloader::pool::Key BufferKey(uint64_t bytes, uint32_t heap)
    {
        imageloader::pool::Key key;
        key.kind = imageloader::pool::Kind::Buffer;
        key.bytes = bytes;
        key.heap = heap;
        return key;
    }

    imageloader::pool::Key CommandKey()
    {
        imageloader::pool::Key key;
        key.kind = imageloader::pool::Kind::Command;
        return key;
    }

    void CheckBudgetFromEnv()
    {
        using imageloader::pool::Ledger;
        Check(Ledger::BudgetFromEnv(nullptr) == Ledger::kDefaultBudgetBytes,
            "an absent IMAGELOADER_D3D12_POOL_MB keeps the 64 MiB default");
        Check(Ledger::BudgetFromEnv("") == Ledger::kDefaultBudgetBytes,
            "an empty value keeps the default");
        Check(Ledger::BudgetFromEnv("0") == 0,
            "zero turns pooling off");
        Check(Ledger::BudgetFromEnv("16") == 16 * kMiB,
            "a plain number is megabytes");
        Check(Ledger::BudgetFromEnv(" 32") == 32 * kMiB,
            "leading spaces are tolerated");
        Check(Ledger::BudgetFromEnv("abc") == Ledger::kDefaultBudgetBytes,
            "unparsable text keeps the default rather than disabling the pool");
        Check(Ledger::BudgetFromEnv("16MB") == Ledger::kDefaultBudgetBytes,
            "a suffix keeps the default instead of half-parsing the number");

        // The staging book rides on the same parser with its own fallback, so a
        // typo in IMAGELOADER_D3D12_STAGING_MB cannot silently stop keeping
        // read-back buffers either.
        Check(Ledger::kDefaultStagingBudgetBytes == 64 * kMiB,
            "the staging book defaults to 64 MiB, one 4K read-back plus a 1080p one");
        Check(Ledger::BudgetFromEnv(nullptr, Ledger::kDefaultStagingBudgetBytes) ==
                64 * kMiB,
            "an absent staging value keeps its own default");
        Check(Ledger::BudgetFromEnv("0", Ledger::kDefaultStagingBudgetBytes) == 0,
            "zero is a meaningful staging value (never keep a buffer)");
    }

    void CheckEmptyAndSurfaceReuse()
    {
        imageloader::pool::Ledger ledger(64 * kMiB);
        Check(ledger.IdleBytes() == 0 && ledger.IdleSlots() == 0,
            "a fresh ledger holds nothing");
        imageloader::pool::Slot taken;
        Check(ledger.Take(SurfaceKey(3840, 2160), &taken) == 0,
            "a request against an empty ledger is a miss");
        Check(ledger.Misses() == 1 && ledger.Hits() == 0,
            "the miss is counted");

        std::vector<imageloader::pool::Slot> drop;
        Check(ledger.Put(SurfaceKey(3840, 2160), 33 * kMiB, 7, drop),
            "a 4K surface fits the default budget");
        Check(drop.empty() && ledger.IdleSlots() == 1,
            "the surface is idle and nothing was evicted");
        Check(ledger.IdleBytes() == 33 * kMiB,
            "the idle byte total follows the slot");

        imageloader::pool::Slot surface;
        Check(ledger.Take(SurfaceKey(1920, 1080), &surface) == 0,
            "a different geometry does not reuse a surface");
        Check(ledger.Take(SurfaceKey(3840, 2160), &surface) == 7,
            "the same geometry reuses the surface and returns its id");
        Check(surface.bytes == 33 * kMiB && ledger.IdleBytes() == 0,
            "the reuse empties the slot and keeps its size with it");
        Check(ledger.Hits() == 1 && ledger.Misses() == 2,
            "one hit and two misses are counted");
    }

    void CheckDecoderNeedsTheSameProfile()
    {
        imageloader::pool::Ledger ledger(64 * kMiB);
        std::vector<imageloader::pool::Slot> drop;
        ledger.Put(DecoderKey(1920, 1080, 0x1111), 2 * kMiB, 1, drop);

        imageloader::pool::Slot taken;
        Check(ledger.Take(DecoderKey(1920, 1080, 0x2222), &taken) == 0,
            "a decoder for one profile does not serve another");
        Check(ledger.Take(DecoderKey(1920, 1080, 0x1111), &taken) == 1,
            "the same profile and geometry reuse the decoder pair");

        // A key without a profile never matches a key that carries one, even when
        // the ids would compare equal as bytes.
        imageloader::pool::Key no_profile = DecoderKey(128, 72, 0);
        no_profile.has_profile = false;
        ledger.Put(DecoderKey(128, 72, 0), 1 * kMiB, 2, drop);
        Check(ledger.Take(no_profile, &taken) == 0,
            "a key without a profile does not match one with a profile");
    }

    void CheckBufferTakesAtLeastTheRequestedSize()
    {
        imageloader::pool::Ledger ledger(64 * kMiB);
        std::vector<imageloader::pool::Slot> drop;
        constexpr uint32_t kReadback = 1;
        constexpr uint32_t kUpload = 2;
        ledger.Put(BufferKey(8 * kMiB, kReadback), 8 * kMiB, 5, drop);

        imageloader::pool::Slot taken;
        Check(ledger.Take(BufferKey(16 * kMiB, kReadback), &taken) == 0,
            "a buffer smaller than the request is not reused");
        Check(ledger.Take(BufferKey(4 * kMiB, kUpload), &taken) == 0,
            "a buffer in another heap is not reused");
        Check(ledger.Take(BufferKey(4 * kMiB, kReadback), &taken) == 5,
            "a larger buffer serves a smaller request");
        Check(taken.bytes == 8 * kMiB,
            "the reused buffer keeps its own size, not the request's");
    }

    void CheckCommandPairsComeInReleaseOrder()
    {
        imageloader::pool::Ledger ledger(64 * kMiB);
        std::vector<imageloader::pool::Slot> drop;
        ledger.Put(CommandKey(), kMiB, 10, drop);
        ledger.Put(CommandKey(), kMiB, 11, drop);

        imageloader::pool::Slot taken;
        Check(ledger.Take(CommandKey(), &taken) == 10,
            "the oldest idle pair is taken first");
        Check(ledger.Take(CommandKey(), &taken) == 11,
            "the next one follows");
        Check(ledger.Take(CommandKey(), &taken) == 0,
            "a third request has nothing left to reuse");
    }

    void CheckEvictionOrder()
    {
        // 10 MiB device book, 64 MiB staging book. The device book trims decoder
        // pairs first, then surfaces, then command pairs; transfer buffers are not
        // in it at all (they live in the staging book, asserted separately).
        imageloader::pool::Ledger ledger(10 * kMiB, 64 * kMiB);
        std::vector<imageloader::pool::Slot> drop;

        ledger.Put(DecoderKey(1920, 1080, 1), 4 * kMiB, 1, drop);
        ledger.Put(SurfaceKey(1920, 1080), 4 * kMiB, 2, drop);
        Check(drop.empty() && ledger.IdleDeviceBytes() == 8 * kMiB,
            "eight of ten megabytes fit without eviction");
        Check(ledger.IdleStagingBytes() == 0,
            "the device book does not see the staging book");

        // 4 MiB of read-back: kept, and it costs the device book nothing — the
        // split is exactly what stops a read-back from evicting the surface it
        // belongs to (design §7.2.4).
        ledger.Put(BufferKey(4 * kMiB, 1), 4 * kMiB, 3, drop);
        Check(drop.empty() && ledger.IdleDeviceBytes() == 8 * kMiB &&
                ledger.IdleStagingBytes() == 4 * kMiB,
            "a transfer buffer neither counts towards nor is trimmed by the device book");

        drop.clear();
        ledger.Put(CommandKey(), 4 * kMiB, 4, drop);
        Check(drop.size() == 1 && drop[0].id == 1,
            "over the device budget, the decoder pair goes first");
        Check(ledger.IdleDeviceBytes() == 8 * kMiB && ledger.IdleStagingBytes() == 4 * kMiB,
            "the eviction brings the device book back and leaves staging alone");

        // No decoder left to give: the oldest surface goes.
        drop.clear();
        ledger.Put(SurfaceKey(3840, 2160), 6 * kMiB, 5, drop);
        Check(drop.size() == 1 && drop[0].id == 2,
            "with no decoder left, the oldest surface goes next");
        Check(ledger.IdleDeviceBytes() == 10 * kMiB,
            "the device book fits again");

        // The preference is not a requirement: the oldest decoder goes even when a
        // surface and a buffer sit before it, and staging still keeps its bytes.
        imageloader::pool::Ledger prefer_decoder(10 * kMiB, 64 * kMiB);
        std::vector<imageloader::pool::Slot> second;
        prefer_decoder.Put(SurfaceKey(1920, 1080), 5 * kMiB, 1, second);
        prefer_decoder.Put(DecoderKey(128, 72, 9), 4 * kMiB, 2, second);
        Check(second.empty() && prefer_decoder.IdleDeviceBytes() == 9 * kMiB,
            "nine of ten megabytes fit without eviction");
        prefer_decoder.Put(BufferKey(kMiB, 1), 3 * kMiB, 3, second);
        Check(second.empty() && prefer_decoder.IdleDeviceBytes() == 9 * kMiB,
            "a staging buffer does not push the device book over budget");
        prefer_decoder.Put(DecoderKey(256, 144, 9), 3 * kMiB, 4, second);
        Check(second.size() == 1 && second[0].id == 2,
            "a decoder pair is evicted before an older surface");
        Check(prefer_decoder.IdleDeviceBytes() == 8 * kMiB,
            "the device book fits after evicting the decoder pair");
        Check(prefer_decoder.IdleStagingBytes() == 3 * kMiB,
            "the staging buffer survives the device book's trim");
        Check(prefer_decoder.Dropped() == 1, "the drop is counted on this ledger");

        // Trimming does not stop at one slot: dropping the newest decoder alone can
        // still leave the idle set over budget, so the next oldest goes too.
        imageloader::pool::Ledger tight(8 * kMiB, 64 * kMiB);
        std::vector<imageloader::pool::Slot> third;
        tight.Put(DecoderKey(1920, 1080, 1), 1 * kMiB, 1, third);
        tight.Put(SurfaceKey(3840, 2160), 7 * kMiB, 2, third);
        third.clear();
        tight.Put(DecoderKey(256, 144, 1), 3 * kMiB, 3, third);
        Check(third.size() == 2 && third[0].id == 1 && third[1].id == 3,
            "one pass drops both decoder pairs until the idle set fits");
        Check(tight.IdleDeviceBytes() == 7 * kMiB,
            "what remains is the surface that fits");
    }

    // P1-4b: the two books are bounded independently. This is the 4K shape that
    // motivated the split — under one 64 MiB cap the read-back (33 MB) plus the
    // surface (33 MB) already exceeded it, so every block evicted the objects the
    // next block needed (design §7.2.4, measured `pool+record` 2.9~3.9 ms → 0.04).
    void CheckStagingBookIsSeparate()
    {
        imageloader::pool::Ledger ledger(48 * kMiB, 48 * kMiB);
        std::vector<imageloader::pool::Slot> drop;
        constexpr uint32_t kReadback = 1;

        ledger.Put(DecoderKey(3840, 2160, 0x1111), 13 * kMiB, 1, drop);
        ledger.Put(SurfaceKey(3840, 2160), 33 * kMiB, 2, drop);
        ledger.Put(BufferKey(33 * kMiB, kReadback), 33 * kMiB, 3, drop);
        Check(drop.empty(),
            "a 4K working set plus its read-back fits when read-back has its own book");
        Check(ledger.IdleDeviceBytes() == 46 * kMiB && ledger.IdleStagingBytes() == 33 * kMiB,
            "each book holds its own half of the 4K set");

        // A second, smaller transfer buffer still fits; a third one does not, and
        // the oldest buffer goes, never the surface.
        ledger.Put(BufferKey(8 * kMiB, kReadback), 8 * kMiB, 4, drop);
        Check(drop.empty() && ledger.IdleStagingBytes() == 41 * kMiB,
            "a 1080p read-back joins the 4K one inside the staging budget");
        drop.clear();
        ledger.Put(BufferKey(16 * kMiB, kReadback), 16 * kMiB, 5, drop);
        Check(drop.size() == 1 && drop[0].id == 3,
            "over the staging budget, the oldest transfer buffer goes first");
        Check(ledger.IdleStagingBytes() == 24 * kMiB,
            "the staging book fits again");
        Check(ledger.IdleDeviceBytes() == 46 * kMiB,
            "the device book is untouched by staging eviction");

        // And the other direction: a device-side eviction never touches staging.
        drop.clear();
        ledger.Put(SurfaceKey(1920, 1080), 4 * kMiB, 6, drop);
        Check(!drop.empty() && ledger.IdleStagingBytes() == 24 * kMiB,
            "a device-book eviction leaves the transfer buffers alone");

        // A zero staging budget keeps no buffer at all, and says so.
        imageloader::pool::Ledger no_staging(64 * kMiB, 0);
        std::vector<imageloader::pool::Slot> dropped;
        Check(!no_staging.Put(BufferKey(33 * kMiB, kReadback), 33 * kMiB, 7, dropped),
            "a zero staging budget does not keep a read-back");
        Check(dropped.size() == 1 && dropped[0].id == 7 && no_staging.IdleSlots() == 0,
            "the buffer comes back to the caller instead of sitting idle");
        Check(no_staging.Put(SurfaceKey(1920, 1080), 4 * kMiB, 8, dropped) &&
                no_staging.IdleDeviceBytes() == 4 * kMiB,
            "the device book still pools with staging switched off");
    }

    // P1-4b: "at least this size" alone let a 1080p request pin the 33 MB 4K
    // read-back and force the next 4K block to rebuild it. The waste cap keeps the
    // two sizes side by side instead.
    void CheckStagingWasteCap()
    {
        imageloader::pool::Ledger ledger(64 * kMiB, 64 * kMiB);
        std::vector<imageloader::pool::Slot> drop;
        constexpr uint32_t kReadback = 1;
        ledger.Put(BufferKey(33 * kMiB, kReadback), 33 * kMiB, 1, drop);

        imageloader::pool::Slot taken;
        Check(ledger.Take(BufferKey(8 * kMiB, kReadback), &taken) == 0,
            "a 33 MB 4K read-back is too wasteful for a 1080p request");
        Check(ledger.Take(BufferKey(20 * kMiB, kReadback), &taken) == 1,
            "within the 2x cap it is reused (33/2 = 16.5 MB <= 20 MB)");
        Check(taken.bytes == 33 * kMiB,
            "the reused buffer keeps its own size");

        // Exactly at the cap still matches; one megabyte over does not.
        ledger.Put(BufferKey(8 * kMiB, kReadback), 8 * kMiB, 2, drop);
        Check(ledger.Take(BufferKey(4 * kMiB, kReadback), &taken) == 2,
            "a buffer exactly twice the request is reused");
        ledger.Put(BufferKey(8 * kMiB, kReadback), 8 * kMiB, 3, drop);
        Check(ledger.Take(BufferKey(3 * kMiB, kReadback), &taken) == 0,
            "just over twice the request is not reused");
    }

    void CheckOffKeepsNothing()
    {
        imageloader::pool::Ledger ledger(0);
        Check(ledger.Off(), "a zero budget is off");
        std::vector<imageloader::pool::Slot> drop;
        Check(!ledger.Put(SurfaceKey(128, 72), kMiB, 1, drop),
            "with pooling off nothing is kept");
        Check(drop.size() == 1 && drop[0].id == 1 && ledger.IdleSlots() == 0,
            "the object comes back to the caller instead");
        Check(ledger.Dropped() == 1, "the drop is counted");
        imageloader::pool::Slot taken;
        Check(ledger.Take(SurfaceKey(128, 72), &taken) == 0,
            "a request against an off pool is a miss");
    }

    void CheckGenerationChangeDropsEverything()
    {
        imageloader::pool::Ledger ledger(64 * kMiB);
        std::vector<imageloader::pool::Slot> drop;
        ledger.Sync(4, drop);
        Check(drop.empty(), "the first sync latches the generation");
        ledger.Put(SurfaceKey(128, 72), kMiB, 1, drop);
        ledger.Put(CommandKey(), kMiB, 2, drop);

        drop.clear();
        ledger.Sync(4, drop);
        Check(drop.empty() && ledger.IdleSlots() == 2,
            "the same generation keeps what is idle");

        ledger.Sync(5, drop);
        Check(drop.size() == 2 && drop[0].id == 1 && drop[1].id == 2,
            "a new device generation invalidates every slot, oldest first");
        Check(ledger.IdleSlots() == 0 && ledger.IdleBytes() == 0,
            "nothing survives the device change");

        drop.clear();
        ledger.Sync(5, drop);
        Check(drop.empty(), "the new generation is latched in turn");
    }
    // N-17c: with codecs spread over two cards the same profile and geometry exist
    // on both, and an object from one must never be handed to a decode on the other
    // — a surface belongs to the device that created it.
    void CheckSlotsNeverCrossDevices()
    {
        imageloader::pool::Ledger ledger(64 * kMiB);
        std::vector<imageloader::pool::Slot> drop;
        imageloader::pool::Key on_zero = DecoderKey(3840, 2160, 0x1111);
        imageloader::pool::Key on_one = on_zero;
        on_one.device = 1;
        ledger.Put(on_zero, 33 * kMiB, 1, drop);

        imageloader::pool::Slot taken;
        Check(ledger.Take(on_one, &taken) == 0,
            "a decoder from device 0 does not serve device 1");
        Check(ledger.Take(on_zero, &taken) == 1,
            "the owning device still gets it");

        imageloader::pool::Key surface_zero = SurfaceKey(1920, 1080);
        imageloader::pool::Key surface_one = surface_zero;
        surface_one.device = 1;
        ledger.Put(surface_zero, 3 * kMiB, 2, drop);
        Check(ledger.Take(surface_one, &taken) == 0,
            "a surface from device 0 does not serve device 1");

        imageloader::pool::Key buffer_zero = BufferKey(8 * kMiB, 1);
        imageloader::pool::Key buffer_one = buffer_zero;
        buffer_one.device = 1;
        ledger.Put(buffer_zero, 8 * kMiB, 3, drop);
        Check(ledger.Take(buffer_one, &taken) == 0,
            "a buffer from device 0 does not serve device 1, however large");

        ledger.Put(CommandKey(), 1 * kMiB, 4, drop);
        imageloader::pool::Key command_one = CommandKey();
        command_one.device = 1;
        Check(ledger.Take(command_one, &taken) == 0,
            "an allocator/list pair is device-bound even though it carries no size");
    }
} // namespace

int main()
{
    CheckBudgetFromEnv();
    CheckEmptyAndSurfaceReuse();
    CheckDecoderNeedsTheSameProfile();
    CheckBufferTakesAtLeastTheRequestedSize();
    CheckCommandPairsComeInReleaseOrder();
    CheckEvictionOrder();
    CheckStagingBookIsSeparate();
    CheckStagingWasteCap();
    CheckOffKeepsNothing();
    CheckGenerationChangeDropsEverything();
    CheckSlotsNeverCrossDevices();
    if (g_failures == 0)
    {
        std::printf("pool ledger: all checks passed\n");
        return 0;
    }
    std::printf("pool ledger: %d check(s) failed\n", g_failures);
    return 1;
}
