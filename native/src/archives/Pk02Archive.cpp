#include "archives/Pk02Archive.h"

#include <algorithm>
#include <cstring>
#include <zstd.h>

#include "platform/Files.h"

namespace openshiina::archives {

namespace {

constexpr uint64_t kMaxTableBytes = 32ull * 1024 * 1024;
constexpr uint64_t kMaxEntryBytes = 256ull * 1024 * 1024;
constexpr uint64_t kMaxEntries = 200000;
constexpr uint32_t kZstdMagic = 0xFD2FB528u;

} // namespace

bool Pk02Archive::IsPk02(const std::string& path)
{
    uint8_t head[4];
    return Files::ReadAt(path, 0, head, 4) == 4 && std::memcmp(head, "PK02", 4) == 0;
}

std::unique_ptr<Pk02Archive> Pk02Archive::TryOpen(std::unique_ptr<ArcView> file)
{
    if (!file || file->MaxOffset() < 44)
        return nullptr;

    uint8_t header[12];
    if (file->Read(0, header, 12) != 12 || std::memcmp(header, "PK02", 4) != 0)
        return nullptr;

    uint64_t footerOff = LittleEndian::ToUInt64(header + 4);
    uint64_t fileSize = static_cast<uint64_t>(file->MaxOffset());
    if (footerOff < 12 || footerOff + 32 > fileSize)
        return nullptr;

    uint8_t footer[32];
    if (file->Read(static_cast<int64_t>(footerOff), footer, 32) != 32)
        return nullptr;

    uint64_t count = LittleEndian::ToUInt64(footer + 8);
    uint64_t tableOff = LittleEndian::ToUInt64(footer + 24);
    if (count == 0 || count > kMaxEntries)
        return nullptr;
    if (tableOff < 12 || tableOff >= footerOff)
        return nullptr;
    uint64_t tableLen = footerOff - tableOff;
    if (tableLen > kMaxTableBytes)
        return nullptr;

    Bytes table = file->ReadBytes(static_cast<int64_t>(tableOff), static_cast<uint32_t>(tableLen));
    if (table.size() != tableLen)
        return nullptr;

    std::vector<Pk02Entry> entries;
    entries.reserve(static_cast<size_t>(count));
    size_t pos = 0;
    for (uint64_t i = 0; i < count; ++i)
    {
        if (pos + 18 > table.size())
            return nullptr;
        Pk02Entry e;
        e.UnpackedSize = LittleEndian::ToUInt64(table.data() + pos);
        uint64_t off = LittleEndian::ToUInt64(table.data() + pos + 8);
        e.Kind = table[pos + 16];
        pos += 17;
        size_t nul = pos;
        while (nul < table.size() && table[nul] != 0)
            ++nul;
        if (nul >= table.size())
            return nullptr;
        e.Name.assign(reinterpret_cast<const char*>(table.data() + pos), nul - pos);
        pos = nul + 1;
        if (off < 12 || off >= tableOff || e.UnpackedSize > kMaxEntryBytes)
            return nullptr;
        e.Offset = static_cast<int64_t>(off);
        entries.push_back(std::move(e));
    }

    // Compute compressed spans from sorted data offsets up to tableOff.
    std::vector<size_t> order(entries.size());
    for (size_t i = 0; i < order.size(); ++i)
        order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return entries[a].Offset < entries[b].Offset;
    });
    for (size_t i = 0; i < order.size(); ++i)
    {
        size_t idx = order[i];
        uint64_t start = static_cast<uint64_t>(entries[idx].Offset);
        uint64_t end = (i + 1 < order.size()) ? static_cast<uint64_t>(entries[order[i + 1]].Offset) : tableOff;
        if (end < start || end - start > kMaxEntryBytes)
            return nullptr;
        entries[idx].CompressedSize = end - start;
    }

    return std::make_unique<Pk02Archive>(std::move(file), std::move(entries));
}

Bytes Pk02Archive::OpenEntry(const Pk02Entry& entry)
{
    Bytes raw;
    {
        std::lock_guard<std::mutex> lock(m_lock);
        auto it = m_cacheIndex.find(entry.Offset);
        if (it != m_cacheIndex.end())
        {
            m_cacheLru.splice(m_cacheLru.begin(), m_cacheLru, it->second);
            return it->second->second;
        }
        raw = File->ReadBytes(entry.Offset, static_cast<uint32_t>(entry.CompressedSize));
    }

    Bytes out;
    if (entry.Kind == 0 || raw.size() < 4 || LittleEndian::ToUInt32(raw.data()) != kZstdMagic)
    {
        out = std::move(raw);
    }
    else
    {
        out.resize(static_cast<size_t>(entry.UnpackedSize));
        size_t got = ZSTD_decompress(out.data(), out.size(), raw.data(), raw.size());
        if (ZSTD_isError(got))
            throw InvalidDataError(std::string("PK02 Zstd decompression failed: ") + ZSTD_getErrorName(got));
        out.resize(got);
    }

    if (out.size() > 0 && out.size() <= kMaxCachedEntryBytes)
    {
        std::lock_guard<std::mutex> lock(m_lock);
        if (m_cacheIndex.find(entry.Offset) == m_cacheIndex.end())
        {
            while (m_cacheBytes + out.size() > kMaxCacheBytes && !m_cacheLru.empty())
            {
                m_cacheBytes -= m_cacheLru.back().second.size();
                m_cacheIndex.erase(m_cacheLru.back().first);
                m_cacheLru.pop_back();
            }
            m_cacheLru.emplace_front(entry.Offset, out);
            m_cacheIndex[entry.Offset] = m_cacheLru.begin();
            m_cacheBytes += out.size();
        }
    }
    return out;
}

} // namespace openshiina::archives
