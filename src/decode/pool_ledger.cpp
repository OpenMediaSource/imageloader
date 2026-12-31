#include "pool_ledger.h"

#include <algorithm>
#include <cstdlib>

namespace imageloader
{
namespace pool
{
    uint64_t Ledger::BudgetFromEnv(const char* text, uint64_t fallback)
    {
        if (text == nullptr || *text == '\0')
            return fallback;
        char* end = nullptr;
        const unsigned long long megabytes = std::strtoull(text, &end, 10);
        if (end == text)
            return fallback;
        // A value the environment cannot mean (a negative, a suffix) keeps the
        // default, so a typo never silently turns pooling off.
        while (end != nullptr && (*end == ' ' || *end == '\t'))
            ++end;
        if (end != nullptr && *end != '\0')
            return fallback;
        return static_cast<uint64_t>(megabytes) * 1024ull * 1024ull;
    }

    Ledger::Ledger(uint64_t budget_bytes, uint64_t staging_bytes)
        : budget_(budget_bytes), staging_budget_(staging_bytes)
    {
    }

    bool Ledger::Matches(const Slot& slot, const Key& want)
    {
        if (slot.key.kind != want.kind)
            return false;
        // An object is bound to the device that created it, so a shared key never
        // crosses cards even when both enumerate the same profile.
        if (slot.key.device != want.device)
            return false;
        switch (want.kind)
        {
        case Kind::Decoder:
            return slot.key.width == want.width && slot.key.height == want.height &&
                slot.key.has_profile == want.has_profile &&
                profile::Equal(slot.key.profile, want.profile);
        case Kind::Surface:
            return slot.key.width == want.width && slot.key.height == want.height;
        case Kind::Buffer:
            // "Big enough" and "not wastefully big": the second half is a plain
            // division so a huge slot cannot overflow the comparison.
            return slot.key.heap == want.heap && slot.bytes >= want.bytes &&
                slot.bytes / kStagingWasteFactor <= want.bytes;
        case Kind::Command:
            // Any idle pair will do; the first one is the oldest.
            return true;
        }
        return false;
    }

    uint64_t Ledger::Take(const Key& want, Slot* taken)
    {
        if (Off())
        {
            ++misses_;
            return 0;
        }
        for (size_t i = 0; i < slots_.size(); ++i)
        {
            if (!Matches(slots_[i], want))
                continue;
            const Slot slot = slots_[i];
            slots_.erase(slots_.begin() + static_cast<std::ptrdiff_t>(i));
            ++hits_;
            if (taken != nullptr)
                *taken = slot;
            return slot.id;
        }
        ++misses_;
        return 0;
    }

    bool Ledger::Put(const Key& key, uint64_t bytes, uint64_t id, std::vector<Slot>& drop)
    {
        Slot slot;
        slot.id = id;
        slot.key = key;
        slot.bytes = bytes;
        if (Off())
        {
            // Nothing is kept, so the caller destroys the object instead of the
            // pool holding it.
            drop.push_back(slot);
            ++dropped_;
            return false;
        }
        slots_.push_back(slot);
        Trim(drop);
        // The trim can take the newest slot straight back (a zero staging budget,
        // or a slot larger than the whole book), so the answer is read off what is
        // still idle instead of off `Off()`.
        for (const Slot& kept : slots_)
        {
            if (kept.id == id)
                return true;
        }
        return false;
    }

    void Ledger::Sync(uint64_t generation, std::vector<Slot>& drop)
    {
        if (generation == generation_ && !Off())
            return;
        for (const Slot& slot : slots_)
        {
            drop.push_back(slot);
            ++dropped_;
        }
        slots_.clear();
        generation_ = generation;
    }

    uint64_t Ledger::IdleBytes() const
    {
        uint64_t idle = 0;
        for (const Slot& slot : slots_)
            idle += slot.bytes;
        return idle;
    }

    uint64_t Ledger::IdleDeviceBytes() const
    {
        uint64_t idle = 0;
        for (const Slot& slot : slots_)
        {
            if (!IsStaging(slot))
                idle += slot.bytes;
        }
        return idle;
    }

    uint64_t Ledger::IdleStagingBytes() const
    {
        uint64_t idle = 0;
        for (const Slot& slot : slots_)
        {
            if (IsStaging(slot))
                idle += slot.bytes;
        }
        return idle;
    }

    void Ledger::Trim(std::vector<Slot>& drop)
    {
        TrimStaging(drop);
        TrimDevice(drop);
    }

    // The staging book: transfer buffers only, oldest first. Bytes are meant to be
    // reused (a warm read-back is worth 5~20 ms a block), so nothing here competes
    // with the decode's working set.
    void Ledger::TrimStaging(std::vector<Slot>& drop)
    {
        uint64_t idle = IdleStagingBytes();
        while (idle > staging_budget_)
        {
            const auto it = std::find_if(slots_.begin(), slots_.end(),
                [](const Slot& slot) { return IsStaging(slot); });
            if (it == slots_.end())
                break;
            drop.push_back(*it);
            ++dropped_;
            idle -= it->bytes;
            slots_.erase(it);
        }
    }

    // The device book: decoder pairs first (they are the cheapest to rebuild
    // inside one geometry and the largest single object), then surfaces, then
    // command pairs, which carry no pixels at all.
    void Ledger::TrimDevice(std::vector<Slot>& drop)
    {
        const Kind order[] = {Kind::Decoder, Kind::Surface, Kind::Command};
        uint64_t idle = IdleDeviceBytes();
        while (idle > budget_)
        {
            bool evicted = false;
            for (const Kind kind : order)
            {
                const auto it = std::find_if(slots_.begin(), slots_.end(),
                    [kind](const Slot& slot) { return slot.key.kind == kind; });
                if (it == slots_.end())
                    continue;
                drop.push_back(*it);
                ++dropped_;
                idle -= it->bytes;
                slots_.erase(it);
                evicted = true;
                break;
            }
            if (!evicted)
                break;
        }
    }
}
}
