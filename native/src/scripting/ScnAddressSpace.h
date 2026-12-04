// The scripts' memory (C# Scripting/ScnAddressSpace.cs; docs/engine-notes.md, "Flat memory"): the
// whole 32-bit address space as one block of virtual memory, a script address being base + address,
// memory given to each 1 MB part on its first use, which every access checks - a table of 4096
// flags, as the C# player does on Windows.
//
// On the Switch the 4 GB are a window of the code-memory region (virtmemFindCodeMemory), and a part
// is heap memory mapped there with svcMapProcessCodeMemory on this process and made writable:
// svcMapMemory maps only into the stack region (2 GB), code memory objects are too few (about ten),
// and svcMapPhysicalMemory needs a system resource the homebrew loader's process has not. A part
// does not take the first page of the next one with it (one place is mapped only once), so an
// access checks the parts of its first and its last byte. On the PC (to compare with the C#
// player): Windows' reserved and committed memory.
//
// Given back memory reads as zero again; whole parts go back to the heap (on the PC, decommitted).
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#if defined(__EMSCRIPTEN__) && !defined(OPENSHIINA_PORTABLE_MEMORY)
#define OPENSHIINA_PORTABLE_MEMORY 1
#endif

namespace openshiina::scripting {

class ScnAddressSpace
{
public:
    /// The 4 GB of the 32-bit addresses.
    static constexpr int64_t Size = int64_t(1) << 32;

    /// Reserves the 4 GB (or sets up sparse page directory on Wasm32); throws std::bad_alloc on failure.
    ScnAddressSpace();
    ~ScnAddressSpace();
    /// On the Switch, gets what the mapping needs of the system (this process's own handle,
    /// installed as a title of its own) while the process is new; throws as the constructor does.
    /// Nothing elsewhere.
    static void Prepare();

    ScnAddressSpace(const ScnAddressSpace&) = delete;
    ScnAddressSpace& operator=(const ScnAddressSpace&) = delete;

#ifdef OPENSHIINA_PORTABLE_MEMORY
    /// The memory of script address `address`, for a write access of up to 16 bytes.
    uint8_t* At(uint32_t address)
    {
        const auto& page = m_pages[address >> kPartBits];
        if (page.Ptr && uint64_t(address) + 16 <= page.End)
            return page.Ptr + (address & (kPartSize - 1));
        return EnsureSpan(address, 16);
    }

    /// Read-only access of up to 16 bytes without committing untouched zero pages.
    const uint8_t* ReadAt(uint32_t address) const
    {
        const auto& page = m_pages[address >> kPartBits];
        if (page.Ptr && uint64_t(address) + 16 <= page.End)
            return page.Ptr + (address & (kPartSize - 1));
        return ReadAtSlow(address);
    }

    /// Returns true if [address, address + size) is already an uncommitted zero page (no write needed).
    bool IsUncommittedZero(uint32_t address, uint32_t size) const
    {
        return (address & uint32_t(kPartSize - 1)) <= uint32_t(kPartSize) - size
               && m_pages[address >> kPartBits].Ptr == nullptr;
    }

    void ReadBytes(uint32_t address, uint8_t* dst, int64_t length) const;
    void WriteBytes(uint32_t address, const uint8_t* src, int64_t length);
    void FillBytes(uint32_t address, int64_t length, uint8_t value);

    void ReclaimRetired()
    {
        if (m_hasRetired.load(std::memory_order_relaxed))
            ReclaimRetiredSlow();
    }

    /// How many of the `length` bytes from `address` are one piece of memory: up to the top of the
    /// 4 GB (at least 1).
    static int64_t Contiguous(uint32_t address, int64_t length) { return length < Size - address ? length : Size - address; }

    /// The memory of [address, address + length), which must not run past the top of the 4 GB
    /// (Contiguous).
    uint8_t* Block(uint32_t address, int64_t length)
    {
        int64_t need = length > 0 ? length : 1;
        const auto& page = m_pages[address >> kPartBits];
        if (page.Ptr && uint64_t(address) + uint64_t(need) <= page.End)
            return page.Ptr + (address & (kPartSize - 1));
        return EnsureSpan(address, need);
    }

    std::pair<uint8_t*, int64_t> Parts(uint32_t address, int64_t length)
    {
        int64_t need = length > 0 ? length : 1;
        uint8_t* ptr = EnsureSpan(address, need);
        return {ptr, need};
    }

    uint8_t* Base() const { return nullptr; }
#else
    /// The memory of script address `address`, for an access of up to 16 bytes.
    uint8_t* At(uint32_t address)
    {
        if (!m_committed[address >> kPartBits].load(std::memory_order_acquire)
            || !m_committed[(uint64_t(address) + 15) >> kPartBits].load(std::memory_order_acquire))
            CommitParts(address, 16);
        return m_base + address;
    }

    const uint8_t* ReadAt(uint32_t address) { return At(address); }
    void ReclaimRetired() {}

    /// How many of the `length` bytes from `address` are one piece of memory: up to the top of the
    /// 4 GB (at least 1).
    static int64_t Contiguous(uint32_t address, int64_t length) { return length < Size - address ? length : Size - address; }

    /// The memory of [address, address + length), which must not run past the top of the 4 GB
    /// (Contiguous).
    uint8_t* Block(uint32_t address, int64_t length)
    {
        CommitParts(address, length > 0 ? length : 1);
        return m_base + address;
    }

    /// The whole parts around [address, address + length) (which must not run past the top of the
    /// 4 GB), given memory: their start and their size, for a device to map them (the GPU mode).
    std::pair<uint8_t*, int64_t> Parts(uint32_t address, int64_t length)
    {
        CommitParts(address, length > 0 ? length : 1);
        int64_t first = int64_t(address) & ~(kPartSize - 1), end = (int64_t(address) + (length > 0 ? length : 1) + kPartSize - 1) & ~(kPartSize - 1);
        return {m_base + first, end - first};
    }

    /// The memory of address 0 (and the 4 GB from it).
    uint8_t* Base() const { return m_base; }
#endif

    /// Called before whole parts go back ([from, from + bytes), still there): a device that mapped
    /// them lets them go first.
    std::function<void(uint8_t*, int64_t)> BeforeRelease;

    /// [address, address + length) reads as zero again: whole parts go back, the bytes of the parts
    /// at either end are cleared.
    void Discard(uint32_t address, int64_t length);

    /// The memory given to the parts, in bytes.
    int64_t CommittedBytes() const { return int64_t(m_committedParts.load()) << kPartBits; }

private:
#ifdef OPENSHIINA_PORTABLE_MEMORY
    static constexpr int kPartBits = 16;
#else
    static constexpr int kPartBits = 20;
#endif
    static constexpr int64_t kPartSize = int64_t(1) << kPartBits;
    static constexpr int kParts = 1 << (32 - kPartBits);
    /// Past the 4 GB, for an access of a few bytes at the top: part kParts, there from the start.
    static constexpr int64_t kGuard = 1 << 16;

#ifdef OPENSHIINA_PORTABLE_MEMORY
    struct PageEntry
    {
        uint8_t* Ptr = nullptr;
        uint64_t End = 0;
        uint8_t* Owner = nullptr;
        int OwnerPage = -1;
        int SpanPages = 0;
    };

    uint8_t* EnsureSpan(uint32_t address, int64_t length);
    const uint8_t* ReadAtSlow(uint32_t address) const;
    void ReclaimRetiredSlow();

    std::unique_ptr<PageEntry[]> m_pages;
    std::atomic<int> m_committedParts{0};
    std::atomic<bool> m_hasRetired{false};
    std::vector<uint8_t*> m_retiredSpans;
    std::mutex m_commitLock;
#else
    void CommitParts(uint32_t address, int64_t length);
    void CommitPart(int part);
    void ReleasePart(int part);
    void Clear(int64_t start, int64_t length);

    uint8_t* m_base = nullptr;
    std::atomic<uint8_t> m_committed[kParts + 1] = {};
    std::atomic<int> m_committedParts{0};
    std::mutex m_commitLock;
#ifdef __SWITCH__
    void* m_reservation = nullptr;
    // The heap memory mapped at each part, and at the guard
    void* m_source[kParts + 1] = {};
#endif
#endif
};

} // namespace openshiina::scripting
