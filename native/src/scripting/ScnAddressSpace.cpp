// C# Scripting/ScnAddressSpace.cs
#include "scripting/ScnAddressSpace.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#if defined(__wasm_simd128__)
#include <wasm_simd128.h>
#endif

#ifndef OPENSHIINA_PORTABLE_MEMORY
#ifdef __SWITCH__
#include <switch.h>
#elif !defined(_WIN32)
#include <sys/mman.h>
#else
#define WIN32_LEAN_AND_MEAN
// (MinGW's C++ library defines it already)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#endif

namespace openshiina::scripting {

#ifdef OPENSHIINA_PORTABLE_MEMORY

// Sparse 64 KiB page-directory backing for 32-bit Wasm / portable hosts without a 4 GiB mmap window.
// Uncommitted pages read as zero without allocating, zero-fills discard whole pages without allocating,
// multi-page Block() spans merge cleanly with deferred retirement so active read pointers stay valid
// within an instruction, and Discard() frees whole spans immediately.

void ScnAddressSpace::Prepare() {}

ScnAddressSpace::ScnAddressSpace() : m_pages(std::make_unique<PageEntry[]>(kParts)) {}

ScnAddressSpace::~ScnAddressSpace()
{
    for (int p = 0; p < kParts; p++)
    {
        if (m_pages[p].Owner)
        {
            std::free(m_pages[p].Owner);
            m_pages[p].Owner = nullptr;
        }
    }
    for (uint8_t* ptr : m_retiredSpans)
        std::free(ptr);
    m_retiredSpans.clear();
}

const uint8_t* ScnAddressSpace::ReadAtSlow(uint32_t address) const
{
    static constexpr uint8_t kZero16[16] = {};
    int first = int(address >> kPartBits);
    uint64_t endAddr = uint64_t(address) + 16;
    int last = int((std::min<uint64_t>(endAddr, uint64_t(Size)) - 1) >> kPartBits);
    if (!m_pages[first].Ptr && (last == first || !m_pages[last].Ptr))
        return kZero16;
    thread_local uint8_t scratch[16];
    for (uint32_t i = 0; i < 16; i++)
    {
        uint64_t a = uint64_t(address) + i;
        if (a >= uint64_t(Size))
        {
            scratch[i] = 0;
            continue;
        }
        const auto& page = m_pages[a >> kPartBits];
        scratch[i] = page.Ptr ? page.Ptr[a & uint64_t(kPartSize - 1)] : 0;
    }
    return scratch;
}

void ScnAddressSpace::ReclaimRetiredSlow()
{
    std::lock_guard lock(m_commitLock);
    for (uint8_t* ptr : m_retiredSpans)
        std::free(ptr);
    m_retiredSpans.clear();
    m_hasRetired.store(false, std::memory_order_relaxed);
}

void ScnAddressSpace::ReadBytes(uint32_t address, uint8_t* dst, int64_t length) const
{
    while (length > 0)
    {
        uint32_t off = address & uint32_t(kPartSize - 1);
        int64_t n = std::min<int64_t>(length, kPartSize - off);
        const auto& page = m_pages[address >> kPartBits];
        if (page.Ptr)
            std::memcpy(dst, page.Ptr + off, size_t(n));
        else
            std::memset(dst, 0, size_t(n));
        dst += n;
        length -= n;
        address = uint32_t(address + uint32_t(n));
    }
}

namespace {

bool IsAllZero(const uint8_t* data, size_t n)
{
    size_t i = 0;
#if defined(__wasm_simd128__)
    for (; i + 64 <= n; i += 64)
    {
        v128_t a = wasm_v128_or(wasm_v128_load(data + i), wasm_v128_load(data + i + 16));
        v128_t b = wasm_v128_or(wasm_v128_load(data + i + 32), wasm_v128_load(data + i + 48));
        if (wasm_v128_any_true(wasm_v128_or(a, b)))
            return false;
    }
    for (; i + 16 <= n; i += 16)
        if (wasm_v128_any_true(wasm_v128_load(data + i)))
            return false;
#endif
    for (; i + 8 <= n; i += 8)
    {
        uint64_t w;
        std::memcpy(&w, data + i, 8);
        if (w != 0)
            return false;
    }
    for (; i < n; i++)
        if (data[i] != 0)
            return false;
    return true;
}

} // namespace

void ScnAddressSpace::RecomputeWatchBounds()
{
    uint64_t lo = UINT64_MAX, hi = 0;
    for (int i = 0; i < kMaxWatches; i++)
    {
        if ((m_activeWatchMask & (1u << i)) != 0 && m_watches[i].Valid)
        {
            if (m_watches[i].Start < lo)
                lo = m_watches[i].Start;
            if (m_watches[i].End > hi)
                hi = m_watches[i].End;
        }
    }
    m_watchMinStart = lo;
    m_watchMaxEnd = hi;
}

void ScnAddressSpace::NotifyWriteSlow(uint64_t start, uint64_t end)
{
    bool changed = false;
    for (int i = 0; i < kMaxWatches; i++)
    {
        if ((m_activeWatchMask & (1u << i)) != 0 && start < m_watches[i].End && end > m_watches[i].Start)
        {
            m_watches[i].Valid = false;
            m_activeWatchMask &= ~(1u << i);
            changed = true;
        }
    }
    if (changed)
        RecomputeWatchBounds();
}

void ScnAddressSpace::WriteBytes(uint32_t address, const uint8_t* src, int64_t length)
{
    NotifyWriteWrapped(address, length);
    while (length > 0)
    {
        uint32_t off = address & uint32_t(kPartSize - 1);
        int64_t n = std::min<int64_t>(length, kPartSize - off);
        int p = int(address >> kPartBits);
        if (!m_pages[p].Ptr)
        {
            if (IsAllZero(src, size_t(n)))
            {
                src += n;
                length -= n;
                address = uint32_t(address + uint32_t(n));
                continue;
            }
            EnsureSpan(uint32_t(p) << kPartBits, kPartSize);
        }
        std::memcpy(m_pages[p].Ptr + off, src, size_t(n));
        src += n;
        length -= n;
        address = uint32_t(address + uint32_t(n));
    }
}

void ScnAddressSpace::FillBytes(uint32_t address, int64_t length, uint8_t value)
{
    if (length <= 0)
        return;
    NotifyWriteWrapped(address, length);
    if (value == 0)
    {
        // Zero already-committed pages in place without freeing/re-allocating reusable frame
        // buffers via Discard(); uncommitted pages already read as zero and stay uncommitted.
        // Whole-span release happens on ScnVm::Free() via ClearRange() -> Discard().
        while (length > 0)
        {
            uint32_t off = address & uint32_t(kPartSize - 1);
            int64_t n = std::min<int64_t>(length, kPartSize - off);
            int p = int(address >> kPartBits);
            if (m_pages[p].Ptr)
                std::memset(m_pages[p].Ptr + off, 0, size_t(n));
            length -= n;
            address = uint32_t(address + uint32_t(n));
        }
        return;
    }
    while (length > 0)
    {
        uint32_t off = address & uint32_t(kPartSize - 1);
        int64_t n = std::min<int64_t>(length, kPartSize - off);
        int p = int(address >> kPartBits);
        if (!m_pages[p].Ptr)
            EnsureSpan(uint32_t(p) << kPartBits, kPartSize);
        std::memset(m_pages[p].Ptr + off, value, size_t(n));
        length -= n;
        address = uint32_t(address + uint32_t(n));
    }
}

uint8_t* ScnAddressSpace::EnsureSpan(uint32_t address, int64_t length)
{
    std::lock_guard lock(m_commitLock);
    int64_t need = length > 0 ? length : 1;
    int first = int(address >> kPartBits);
    uint64_t endAddr = uint64_t(address) + uint64_t(need);
    if (m_pages[first].Ptr && endAddr <= m_pages[first].End)
        return m_pages[first].Ptr + (address & (kPartSize - 1));

    uint64_t clampedEnd = std::min<uint64_t>(endAddr, uint64_t(Size));
    int last = int((clampedEnd > 0 ? clampedEnd - 1 : 0) >> kPartBits);
    if (last < first)
        last = first;

    int spanStart = first;
    int spanEnd = last + 1;
    int existingSpanPages = 0;
    int existingMinStart = kParts;
    int existingMaxEnd = 0;
    // Expand to enclose any overlapping already-allocated spans so we preserve contiguous ownership.
    for (;;)
    {
        int nextStart = spanStart;
        int nextEnd = spanEnd;
        for (int p = spanStart; p < spanEnd; p++)
        {
            if (m_pages[p].Ptr)
            {
                int op = m_pages[p].OwnerPage;
                int oe = op + m_pages[op].SpanPages;
                if (op < nextStart)
                    nextStart = op;
                if (oe > nextEnd)
                    nextEnd = oe;
                if (op < existingMinStart)
                    existingMinStart = op;
                if (oe > existingMaxEnd)
                    existingMaxEnd = oe;
                if (m_pages[op].SpanPages > existingSpanPages)
                    existingSpanPages = m_pages[op].SpanPages;
            }
        }
        if (nextStart == spanStart && nextEnd == spanEnd)
            break;
        spanStart = nextStart;
        spanEnd = nextEnd;
    }

    // Geometric growth when extending an already-committed span into adjacent uncommitted pages:
    // turns sequential row-by-row page boundary crossings from O(N^2) into O(N) amortized, while
    // never swallowing unrelated committed spans ahead and leaving fresh spans exact-sized.
    if (existingSpanPages > 0)
    {
        constexpr int kMaxGrowthStepPages = 256; // <= 16 MiB step
        int growStep = std::min(existingSpanPages, kMaxGrowthStepPages);
        if (spanEnd > existingMaxEnd)
        {
            int targetEnd = std::min(kParts, existingMaxEnd + std::max(spanEnd - existingMaxEnd, growStep));
            int p = spanEnd;
            while (p < targetEnd && !m_pages[p].Ptr)
                p++;
            spanEnd = p;
        }
        else if (spanStart < existingMinStart)
        {
            int targetStart = std::max(0, existingMinStart - std::max(existingMinStart - spanStart, growStep));
            int p = spanStart;
            while (p > targetStart && !m_pages[p - 1].Ptr)
                p--;
            spanStart = p;
        }
    }

    int pages = spanEnd - spanStart;
    bool hasGuard = spanEnd == kParts;
    size_t allocBytes = size_t(pages) * size_t(kPartSize) + (hasGuard ? size_t(kGuard) : 0);
    uint8_t* buf = static_cast<uint8_t*>(std::calloc(1, allocBytes));
    if (!buf)
    {
        // Reclaim any retired spans and retry once before throwing std::bad_alloc.
        for (uint8_t* ptr : m_retiredSpans)
            std::free(ptr);
        m_retiredSpans.clear();
        m_hasRetired.store(false, std::memory_order_relaxed);
        buf = static_cast<uint8_t*>(std::calloc(1, allocBytes));
        if (!buf)
            throw std::bad_alloc();
    }

    int newlyCommitted = 0;
    for (int p = spanStart; p < spanEnd;)
    {
        if (m_pages[p].Ptr)
        {
            int op = m_pages[p].OwnerPage;
            int sp = m_pages[op].SpanPages;
            std::memcpy(buf + size_t(op - spanStart) * size_t(kPartSize), m_pages[op].Owner, size_t(sp) * size_t(kPartSize));
            m_retiredSpans.push_back(m_pages[op].Owner);
            m_hasRetired.store(true, std::memory_order_relaxed);
            p = op + sp;
        }
        else
        {
            newlyCommitted++;
            p++;
        }
    }

    uint64_t spanEndAddr = hasGuard ? uint64_t(Size) + uint64_t(kGuard) : (uint64_t(spanEnd) << kPartBits);
    for (int p = spanStart; p < spanEnd; p++)
    {
        m_pages[p].Ptr = buf + size_t(p - spanStart) * size_t(kPartSize);
        m_pages[p].End = spanEndAddr;
        m_pages[p].Owner = (p == spanStart) ? buf : nullptr;
        m_pages[p].OwnerPage = spanStart;
        m_pages[p].SpanPages = (p == spanStart) ? pages : 0;
    }
    m_committedParts += newlyCommitted;
    return m_pages[first].Ptr + (address & (kPartSize - 1));
}

void ScnAddressSpace::Discard(uint32_t address, int64_t length)
{
    int64_t start = address, end = std::min(start + length, Size);
    if (end <= start)
        return;
    NotifyWrite(uint64_t(start), uint64_t(end));
    std::lock_guard lock(m_commitLock);
    for (int64_t pos = start; pos < end;)
    {
        int p = int(pos >> kPartBits);
        if (!m_pages[p].Ptr)
        {
            pos = int64_t(p + 1) << kPartBits;
            continue;
        }
        int op = m_pages[p].OwnerPage;
        int sp = m_pages[op].SpanPages;
        int64_t spanStartAddr = int64_t(op) << kPartBits;
        int64_t spanEndAddr = int64_t(op + sp) << kPartBits;
        if (spanStartAddr >= start && spanEndAddr <= end)
        {
            if (BeforeRelease)
                BeforeRelease(m_pages[op].Owner, spanEndAddr - spanStartAddr);
            std::free(m_pages[op].Owner);
            for (int k = op; k < op + sp; k++)
                m_pages[k] = PageEntry{};
            m_committedParts -= sp;
            pos = spanEndAddr;
        }
        else
        {
            int64_t segEnd = std::min(end, spanEndAddr);
            uint8_t* owner = m_pages[op].Owner;
            std::memset(owner + (pos - spanStartAddr), 0, size_t(segEnd - pos));
            // If the remaining prefix/suffix of this span is entirely zero (e.g. untouched geometric
            // slack pages), release the whole span back to the allocator so uncommitted pages stay free.
            if (IsAllZero(owner, size_t(pos - spanStartAddr))
                && IsAllZero(owner + (segEnd - spanStartAddr), size_t(spanEndAddr - segEnd)))
            {
                if (BeforeRelease)
                    BeforeRelease(owner, spanEndAddr - spanStartAddr);
                std::free(owner);
                for (int k = op; k < op + sp; k++)
                    m_pages[k] = PageEntry{};
                m_committedParts -= sp;
            }
            pos = segEnd;
        }
    }
}

#else

#ifdef __SWITCH__

namespace {

// What could not be had of the system, and its result code (the player logs what())
class MapFailure : public std::bad_alloc
{
public:
    MapFailure(const char* step, Result rc) { std::snprintf(m_text, sizeof m_text, "the scripts' memory: %s failed (0x%X)", step, unsigned(rc)); }
    const char* what() const noexcept override { return m_text; }

private:
    char m_text[256];
};

Handle s_received = INVALID_HANDLE;

// This process's sessions, threads and memory against its limits, for a failure's message
std::string Limits()
{
    u64 limitHandle = 0;
    if (R_FAILED(svcGetInfo(&limitHandle, InfoType_ResourceLimit, INVALID_HANDLE, 0)) || limitHandle == 0)
        return "no resource limit";
    auto value = [&](LimitableResource which) {
        s64 current = -1, limit = -1;
        svcGetResourceLimitCurrentValue(&current, Handle(limitHandle), which);
        svcGetResourceLimitLimitValue(&limit, Handle(limitHandle), which);
        return std::to_string(current) + " of " + std::to_string(limit);
    };
    std::string text = "sessions " + value(LimitableResource_Sessions) + ", threads " + value(LimitableResource_Threads)
                       + ", memory " + value(LimitableResource_Memory);
    svcCloseHandle(Handle(limitHandle));
    return text;
}

// The other end of the session OwnProcess sends its handle over: takes the request's copied
// handle and closes the session, which ends the sender's request (as hbloader's
// procHandleReceiveThread)
void ReceiveProcessHandle(void* session)
{
    Handle s = Handle(uintptr_t(session));
    void* base = armGetTls();
    hipcMakeRequest(base, HipcMetadata{});
    s32 index = 0;
    if (R_SUCCEEDED(svcReplyAndReceive(&index, &s, 1, INVALID_HANDLE, UINT64_MAX)))
    {
        HipcParsedRequest r = hipcParseRequest(base);
        if (r.meta.num_copy_handles == 1)
            s_received = r.data.copy_handles[0];
    }
    svcCloseHandle(s);
}

// A real handle of this process (svcMapProcessCodeMemory takes no pseudo handle): the one a loader
// (hbloader) gave, else, installed as a title of its own, asked of the kernel as hbloader does: the
// current process's pseudo handle sent over a session of our own comes out a real one
Handle OwnProcess()
{
    static const Handle handle = [] {
        Handle given = envGetOwnProcessHandle();
        if (given != INVALID_HANDLE)
            return given;
        Handle server = INVALID_HANDLE, client = INVALID_HANDLE;
        Result rc = svcCreateSession(&server, &client, 0, 0);
        // An application may own one session it made itself, and libnx's sm: (kept open) is that
        // one: closed meanwhile, as hbloader has closed it by the time it does this
        struct SmClosed
        {
            bool closed = false;
            ~SmClosed()
            {
                if (closed)
                    smInitialize();
            }
        } sm;
        if (R_FAILED(rc))
        {
            smExit();
            sm.closed = true;
            rc = svcCreateSession(&server, &client, 0, 0);
        }
        if (R_FAILED(rc))
            throw MapFailure(("svcCreateSession, sm: closed, " + Limits()).c_str(), rc);
        Thread receiver;
        rc = threadCreate(&receiver, ReceiveProcessHandle, reinterpret_cast<void*>(uintptr_t(server)), nullptr, 0x1000, 0x20, -2);
        if (R_FAILED(rc))
        {
            svcCloseHandle(server);
            svcCloseHandle(client);
            throw MapFailure("threadCreate", rc);
        }
        rc = threadStart(&receiver);
        if (R_SUCCEEDED(rc))
        {
            HipcMetadata meta{};
            meta.num_copy_handles = 1;
            hipcMakeRequest(armGetTls(), meta).copy_handles[0] = CUR_PROCESS_HANDLE;
            svcSendSyncRequest(client);
            threadWaitForExit(&receiver);
        }
        else
            svcCloseHandle(server);
        threadClose(&receiver);
        svcCloseHandle(client);
        if (s_received == INVALID_HANDLE)
            throw MapFailure("getting the process handle", rc);
        return s_received;
    }();
    return handle;
}

// Heap memory at `place` of this process, writable there; the heap's own pages cannot be used
// until it is unmapped
// The blocks mapped now (each part, the guard), for a failure's message
int s_mapped = 0;

void MapAt(uint8_t* place, void* source, uint64_t size)
{
    Handle self = OwnProcess();
    Result rc = svcMapProcessCodeMemory(self, uint64_t(place), uint64_t(source), size);
    if (R_FAILED(rc))
        throw MapFailure(("svcMapProcessCodeMemory with " + std::to_string(s_mapped) + " blocks mapped").c_str(), rc);
    rc = svcSetProcessMemoryPermission(self, uint64_t(place), size, Perm_Rw);
    if (R_FAILED(rc))
    {
        svcUnmapProcessCodeMemory(self, uint64_t(place), uint64_t(source), size);
        throw MapFailure(("svcSetProcessMemoryPermission with " + std::to_string(s_mapped) + " blocks mapped").c_str(), rc);
    }
    s_mapped++;
}

void UnmapAt(uint8_t* place, void* source, uint64_t size)
{
    if (R_SUCCEEDED(svcUnmapProcessCodeMemory(OwnProcess(), uint64_t(place), uint64_t(source), size)))
        s_mapped--;
}

} // namespace

void ScnAddressSpace::Prepare()
{
    OwnProcess();
}

ScnAddressSpace::ScnAddressSpace()
{
    virtmemLock();
    m_base = static_cast<uint8_t*>(virtmemFindCodeMemory(uint64_t(Size + kGuard), 0));
    m_reservation = m_base ? virtmemAddReservation(m_base, uint64_t(Size + kGuard)) : nullptr;
    virtmemUnlock();
    if (!m_reservation)
        throw MapFailure("virtmemFindCodeMemory (4 GB)", 0);
    m_source[kParts] = std::aligned_alloc(0x1000, kGuard);
    if (!m_source[kParts])
        throw std::bad_alloc();
    std::memset(m_source[kParts], 0, kGuard);
    try
    {
        MapAt(m_base + Size, m_source[kParts], kGuard);
    }
    catch (...)
    {
        std::free(m_source[kParts]);
        m_source[kParts] = nullptr;
        virtmemLock();
        virtmemRemoveReservation(static_cast<VirtmemReservation*>(m_reservation));
        virtmemUnlock();
        throw;
    }
    m_committed[kParts] = 1;
}

ScnAddressSpace::~ScnAddressSpace()
{
    for (int part = 0; part <= kParts; part++)
        if (m_source[part])
        {
            UnmapAt(m_base + (int64_t(part) << kPartBits), m_source[part], part == kParts ? kGuard : kPartSize);
            std::free(m_source[part]);
        }
    virtmemLock();
    virtmemRemoveReservation(static_cast<VirtmemReservation*>(m_reservation));
    virtmemUnlock();
}

void ScnAddressSpace::CommitPart(int part)
{
    // Zeroed while it is still the heap's: mapped, it is only reached through the window
    void* source = std::aligned_alloc(0x1000, kPartSize);
    if (!source)
        throw MapFailure(("the heap, for a part, with " + std::to_string(s_mapped) + " blocks mapped").c_str(), 0);
    std::memset(source, 0, kPartSize);
    try
    {
        MapAt(m_base + (int64_t(part) << kPartBits), source, kPartSize);
    }
    catch (...)
    {
        std::free(source);
        throw;
    }
    m_source[part] = source;
}

void ScnAddressSpace::ReleasePart(int part)
{
    UnmapAt(m_base + (int64_t(part) << kPartBits), m_source[part], kPartSize);
    std::free(m_source[part]);
    m_source[part] = nullptr;
}

#elif !defined(_WIN32)

// Linux and Android: the 4 GB reserved with no access, parts made readable and writable as the
// scripts reach them; a part let go is given back to the system (its pages read 0 when it is
// committed again, as Windows' decommitted pages do)

void ScnAddressSpace::Prepare() {}

ScnAddressSpace::ScnAddressSpace()
{
    void* base = mmap(nullptr, size_t(Size + kGuard), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (base == MAP_FAILED)
        throw std::bad_alloc();
    m_base = static_cast<uint8_t*>(base);
    if (mprotect(m_base + Size, size_t(kGuard), PROT_READ | PROT_WRITE) != 0)
    {
        munmap(m_base, size_t(Size + kGuard));
        throw std::bad_alloc();
    }
    m_committed[kParts] = 1;
}

ScnAddressSpace::~ScnAddressSpace()
{
    munmap(m_base, size_t(Size + kGuard));
}

void ScnAddressSpace::CommitPart(int part)
{
    if (mprotect(m_base + (int64_t(part) << kPartBits), size_t(kPartSize), PROT_READ | PROT_WRITE) != 0)
        throw std::bad_alloc();
}

void ScnAddressSpace::ReleasePart(int part)
{
    uint8_t* at = m_base + (int64_t(part) << kPartBits);
    madvise(at, size_t(kPartSize), MADV_DONTNEED);
    mprotect(at, size_t(kPartSize), PROT_NONE);
}

#else

void ScnAddressSpace::Prepare() {}

ScnAddressSpace::ScnAddressSpace()
{
    m_base = static_cast<uint8_t*>(VirtualAlloc(nullptr, SIZE_T(Size + kGuard), MEM_RESERVE, PAGE_NOACCESS));
    if (!m_base)
        throw std::bad_alloc();
    if (!VirtualAlloc(m_base + Size, SIZE_T(kGuard), MEM_COMMIT, PAGE_READWRITE))
    {
        VirtualFree(m_base, 0, MEM_RELEASE);
        throw std::bad_alloc();
    }
    m_committed[kParts] = 1;
}

ScnAddressSpace::~ScnAddressSpace()
{
    VirtualFree(m_base, 0, MEM_RELEASE);
}

void ScnAddressSpace::CommitPart(int part)
{
    if (!VirtualAlloc(m_base + (int64_t(part) << kPartBits), SIZE_T(kPartSize), MEM_COMMIT, PAGE_READWRITE))
        throw std::bad_alloc();
}

void ScnAddressSpace::ReleasePart(int part)
{
    VirtualFree(m_base + (int64_t(part) << kPartBits), SIZE_T(kPartSize), MEM_DECOMMIT);
}

#endif

void ScnAddressSpace::CommitParts(uint32_t address, int64_t length)
{
    int64_t end = std::min<int64_t>(int64_t(address) + length, Size);
    for (int64_t part = address >> kPartBits; part << kPartBits < end; part++)
    {
        if (m_committed[part].load(std::memory_order_acquire))
            continue;
        std::lock_guard lock(m_commitLock);
        if (m_committed[part].load(std::memory_order_relaxed))
            continue;
        CommitPart(int(part));
        m_committedParts++;
        m_committed[part].store(1, std::memory_order_release);
    }
}

void ScnAddressSpace::Discard(uint32_t address, int64_t length)
{
    int64_t start = address, end = std::min(start + length, Size);
    if (end <= start)
        return;
    int64_t first = (start + kPartSize - 1) & ~(kPartSize - 1), last = end & ~(kPartSize - 1);
    if (last <= first)
    {
        Clear(start, end - start);
        return;
    }
    Clear(start, first - start);
    Clear(last, end - last);
    std::lock_guard lock(m_commitLock);
    if (BeforeRelease)
        BeforeRelease(m_base + first, last - first);
    for (int64_t part = first >> kPartBits; part < last >> kPartBits; part++)
        if (m_committed[part].load(std::memory_order_relaxed))
        {
            m_committed[part].store(0, std::memory_order_release);
            ReleasePart(int(part));
            m_committedParts--;
        }
}

void ScnAddressSpace::Clear(int64_t start, int64_t length)
{
    // Only where memory is there: a part not given any reads as zero
    for (int64_t end = start + length; start < end;)
    {
        int64_t part = start >> kPartBits;
        int64_t n = std::min(end, (part + 1) << kPartBits) - start;
        if (m_committed[part].load(std::memory_order_acquire))
            std::memset(m_base + start, 0, size_t(n));
        start += n;
    }
}

#endif // !OPENSHIINA_PORTABLE_MEMORY

} // namespace openshiina::scripting
