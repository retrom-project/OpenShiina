// Generic PK02 + Zstandard overlay archive reader (read-only, bounded ArcView I/O).
// Format (all integers little-endian):
//   Header (offset 0):  "PK02" (4 bytes) + u64 footer_offset
//   Footer (footer_offset): u64 reserved0 + u64 entry_count + u64 reserved1 + u64 table_offset
//   Table (table_offset .. footer_offset): entry_count records of:
//     u64 unpacked_size + u64 data_offset + u8 kind + NUL-terminated UTF-8 name
//   kind == 3: Zstandard compressed frame; kind == 0: raw uncompressed bytes.
#pragma once

#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "io/ArcView.h"
#include "io/Binary.h"

namespace openshiina::archives {

struct Pk02Entry
{
    std::string Name;
    int64_t Offset = 0;
    uint64_t CompressedSize = 0;
    uint64_t UnpackedSize = 0;
    uint8_t Kind = 0;
};

class Pk02Archive
{
public:
    Pk02Archive(std::unique_ptr<ArcView> file, std::vector<Pk02Entry> entries)
        : File(std::move(file)), Entries(std::move(entries))
    {
    }

    /// True if the file begins with the 4-byte "PK02" magic signature.
    static bool IsPk02(const std::string& path);

    /// Opens a PK02 archive using bounded reads; returns nullptr if invalid.
    static std::unique_ptr<Pk02Archive> TryOpen(std::unique_ptr<ArcView> file);

    /// Reads and decompresses an entry from the archive.
    Bytes OpenEntry(const Pk02Entry& entry);

    std::unique_ptr<ArcView> File;
    std::vector<Pk02Entry> Entries;

private:
    static constexpr size_t kMaxCacheBytes = 16u * 1024u * 1024u;
    static constexpr size_t kMaxCachedEntryBytes = 4u * 1024u * 1024u;

    std::mutex m_lock;
    std::list<std::pair<int64_t, Bytes>> m_cacheLru;
    std::unordered_map<int64_t, std::list<std::pair<int64_t, Bytes>>::iterator> m_cacheIndex;
    size_t m_cacheBytes = 0;
};

} // namespace openshiina::archives
