// The host-tile recycle (design §7.2.6): slots, the per-buffer cap, the resident
// ceiling and its environment override, and the counters the decoder reports as
// "host tile pool:". The pool is header-only and D3D-free, so all of this is
// assertable where no device exists. Its device-side counterpart, ResidentPool,
// keeps its objects in the D3D12 backend but delegates the same kind of accounting
// to src/decode/pool_ledger.*, which imageloader_pool_ledger_test covers.
//
// The ceiling is latched once per process from IMAGELOADER_TILE_POOL_MB, so the
// override cases re-run this executable with the variable set and assert inside
// the child. That keeps the "read once, before any thread" design intact.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include <windows.h>

#include "tile_buffer_pool.h"

namespace
{
    int g_failures = 0;

    void Check(bool condition, const std::string& what)
    {
        if (condition)
            return;
        std::printf("FAIL %s\n", what.c_str());
        std::fflush(stdout);
        ++g_failures;
    }

    using imageloader::TileBufferPool;

    // A buffer with the given capacity, the way a decoder hands one back: filled
    // and then cleared, never resized by the pool itself.
    std::vector<uint8_t> Buffer(size_t bytes)
    {
        std::vector<uint8_t> buffer(bytes, 0x5a);
        return buffer;
    }

    std::string Number(uint64_t value)
    {
        return std::to_string(static_cast<unsigned long long>(value));
    }

    // Runs this executable again with IMAGELOADER_TILE_POOL_MB set to `value`
    // (empty means unset) and mode argv as the first argument; returns the exit
    // code, -1 when the child could not be started.
    int RunChild(const std::string& mode, const char* value)
    {
        char self[MAX_PATH] = {};
        if (GetModuleFileNameA(nullptr, self, MAX_PATH) == 0)
            return -1;

        // The child inherits the environment by block, so the variable is set
        // here, once, and the parent's own copy is restored afterwards.
        const char* previous = std::getenv("IMAGELOADER_TILE_POOL_MB");
        const std::string kept = previous != nullptr ? previous : "";
        const bool had = previous != nullptr;
        if (value == nullptr)
            _putenv_s("IMAGELOADER_TILE_POOL_MB", "");
        else
            _putenv_s("IMAGELOADER_TILE_POOL_MB", value);

        std::string command = "\"" + std::string(self) + "\" " + mode;
        STARTUPINFOA startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION info{};
        int code = -1;
        std::vector<char> mutable_command(command.begin(), command.end());
        mutable_command.push_back('\0');
        if (CreateProcessA(nullptr, mutable_command.data(), nullptr, nullptr, TRUE,
                0, nullptr, nullptr, &startup, &info))
        {
            WaitForSingleObject(info.hProcess, 120000);
            DWORD exit_code = 1;
            GetExitCodeProcess(info.hProcess, &exit_code);
            code = static_cast<int>(exit_code);
            CloseHandle(info.hProcess);
            CloseHandle(info.hThread);
        }

        if (had)
            _putenv_s("IMAGELOADER_TILE_POOL_MB", kept.c_str());
        else
            _putenv_s("IMAGELOADER_TILE_POOL_MB", "");
        return code;
    }

    // Child modes: assert the latched ceiling and the behaviour that follows from
    // it, then exit 0 so the parent reports one line per case.
    int ChildDefault()
    {
        TileBufferPool& pool = TileBufferPool::Instance();
        pool.Clear();
        Check(pool.LimitBytes() == TileBufferPool::kMaxTotalBytes,
            "no override means the 2 x 64 MiB ceiling");
        Check(pool.LimitBytes() == 2ull * 64ull * 1024ull * 1024ull,
            "the default ceiling is 134217728 bytes");

        const size_t tile = 3840ull * 2160ull * 4ull;  // one 4K RGBA tile
        const uint64_t given_before = pool.Given();
        const uint64_t taken_before = pool.Taken();
        const uint64_t dropped_before = pool.Dropped();

        Check(pool.Slots() == 0, "an empty pool starts with no slots");
        pool.Give(Buffer(tile));
        Check(pool.Slots() == 1, "a handed-in tile takes a slot");
        Check(pool.Bytes() == tile, "the resident bytes follow the buffer");
        Check(pool.Given() == given_before + 1, "a kept buffer counts as given");

        std::vector<uint8_t> warm = pool.Take();
        Check(warm.capacity() == tile, "the warm buffer keeps its capacity");
        Check(warm.empty(), "a recycled buffer is handed back empty");
        Check(pool.Slots() == 0, "taking frees the slot");
        Check(pool.Bytes() == 0, "taking frees the bytes");
        Check(pool.Taken() == taken_before + 1, "a reuse counts as taken");

        // Full: two slots of the default ceiling, so a third buffer is dropped.
        pool.Give(Buffer(tile));
        pool.Give(Buffer(tile));
        Check(pool.Slots() == 2, "two tiles fill both slots");
        Check(pool.Bytes() == 2 * tile, "both tiles are resident");
        pool.Give(Buffer(tile));
        Check(pool.Dropped() == dropped_before + 1, "a third tile is dropped");
        Check(pool.Slots() == 2, "a dropped tile changes no slot");

        // Oversized: nothing above the per-buffer cap is ever pinned, even into an
        // empty pool, because one 256 MiB block would hold that memory forever.
        pool.Clear();
        pool.Give(Buffer(TileBufferPool::kMaxBufferBytes + 1));
        Check(pool.Slots() == 0, "an oversized tile is not pinned");
        Check(pool.Dropped() == dropped_before + 2, "an oversized tile is counted");
        pool.Give(Buffer(TileBufferPool::kMaxBufferBytes));
        Check(pool.Slots() == 1, "a tile exactly at the cap is pinned");

        // An empty buffer is not a tile: it must not consume a slot or a counter.
        const uint64_t dropped_before_empty = pool.Dropped();
        const uint64_t given_before_empty = pool.Given();
        pool.Give(std::vector<uint8_t>{});
        Check(pool.Dropped() == dropped_before_empty,
            "an empty buffer is not a drop");
        Check(pool.Given() == given_before_empty, "an empty buffer is not a keep");

        // Clearing drops the memory but is not a policy decision, so the counters
        // of what was handed in and taken stay as they were.
        pool.Clear();
        Check(pool.Bytes() == 0, "clear releases the bytes");
        Check(pool.Slots() == 0, "clear releases the slots");
        Check(pool.Given() == given_before_empty, "clear is not a drop");
        Check(pool.Take().capacity() == 0, "an emptied pool hands out nothing");
        return g_failures == 0 ? 0 : 1;
    }

    int ChildDisabled()
    {
        TileBufferPool& pool = TileBufferPool::Instance();
        Check(pool.LimitBytes() == 0, "IMAGELOADER_TILE_POOL_MB=0 disables it");
        const uint64_t dropped_before = pool.Dropped();
        pool.Give(Buffer(1024 * 1024));
        Check(pool.Slots() == 0, "a disabled pool pins nothing");
        Check(pool.Dropped() == dropped_before + 1, "a disabled pool drops");
        Check(pool.Take().capacity() == 0, "a disabled pool hands out nothing");
        return g_failures == 0 ? 0 : 1;
    }

    int ChildSmallCeiling()
    {
        TileBufferPool& pool = TileBufferPool::Instance();
        const size_t limit = 16ull * 1024ull * 1024ull;
        Check(pool.LimitBytes() == limit,
            "IMAGELOADER_TILE_POOL_MB=16 means 16 MiB, got " +
                Number(pool.LimitBytes()));
        const uint64_t dropped_before = pool.Dropped();

        // Over the ceiling but under the per-buffer cap: still dropped, because
        // the ceiling is what protects the host's memory.
        pool.Give(Buffer(limit + 1));
        Check(pool.Slots() == 0, "a buffer over the ceiling is not pinned");

        pool.Give(Buffer(limit / 2));
        pool.Give(Buffer(limit / 2));
        Check(pool.Slots() == 2, "two halves fit the ceiling");
        Check(pool.Bytes() == limit, "the halves fill the ceiling exactly");
        pool.Give(Buffer(limit / 2));
        Check(pool.Slots() == 2, "a third half does not fit");
        Check(pool.Dropped() == dropped_before + 2,
            "the ceiling drops the oversized buffer and the third half");
        return g_failures == 0 ? 0 : 1;
    }

    int ChildClamped()
    {
        TileBufferPool& pool = TileBufferPool::Instance();
        Check(pool.LimitBytes() == TileBufferPool::kMaxTotalBytes,
            "a ceiling above the default is clamped back to it, got " +
                Number(pool.LimitBytes()));
        return g_failures == 0 ? 0 : 1;
    }
}

int main(int argc, char** argv)
{
    if (argc >= 2)
    {
        const std::string mode(argv[1]);
        if (mode == "default")
            return ChildDefault();
        if (mode == "disabled")
            return ChildDisabled();
        if (mode == "small")
            return ChildSmallCeiling();
        if (mode == "clamped")
            return ChildClamped();
        std::printf("FAIL unknown mode %s\n", mode.c_str());
        return 1;
    }

    // The in-process cases need the default ceiling, which is latched at the first
    // use of the singleton; an operator-set variable is the child's job.
    const char* preset = std::getenv("IMAGELOADER_TILE_POOL_MB");
    if (preset != nullptr && preset[0] != '\0')
    {
        std::printf("note: IMAGELOADER_TILE_POOL_MB=%s is set, skipping the "
            "default-ceiling cases in this process\n", preset);
    }
    else
    {
        const int code = RunChild("default", nullptr);
        Check(code == 0, "default ceiling case (exit " + std::to_string(code) + ")");
    }

    const int disabled = RunChild("disabled", "0");
    Check(disabled == 0, "IMAGELOADER_TILE_POOL_MB=0 case (exit " +
        std::to_string(disabled) + ")");

    const int small = RunChild("small", "16");
    Check(small == 0, "IMAGELOADER_TILE_POOL_MB=16 case (exit " +
        std::to_string(small) + ")");

    const int clamped = RunChild("clamped", "99999");
    Check(clamped == 0, "IMAGELOADER_TILE_POOL_MB above the default case (exit " +
        std::to_string(clamped) + ")");

    // The four counters are printed by imageloader_decode_test as "host tile
    // pool:"; here they only have to be self-consistent for this process.
    TileBufferPool& pool = TileBufferPool::Instance();
    Check(pool.Bytes() == 0 || pool.Slots() > 0,
        "resident bytes only exist while a slot holds them");

    if (g_failures != 0)
    {
        std::printf("tile buffer pool: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("tile buffer pool: all cases pass\n");
    return 0;
}
