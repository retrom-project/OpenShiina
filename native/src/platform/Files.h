// Files and folders by UTF-8 paths on the Switch and on the PC (Windows takes them as UTF-16),
// and the case-insensitive look-ups the games need: their files are named as on Windows.
#pragma once

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace openshiina::Files {

/// Optional virtual filesystem hook (used by browser Content I/O & host test harnesses).
class VirtualFs
{
public:
    virtual ~VirtualFs() = default;
    virtual bool IsFile(const std::string& path) = 0;
    virtual bool IsDirectory(const std::string& path) = 0;
    virtual std::optional<int64_t> FileSize(const std::string& path) = 0;
    virtual std::vector<std::string> FileNames(const std::string& folder) = 0;
    virtual std::vector<std::string> FolderNames(const std::string& folder) = 0;
    /// Reads up to count bytes from offset (chunked <= 64 KiB by callers for bounded Content I/O).
    virtual uint32_t ReadAt(const std::string& path, int64_t offset, uint8_t* dst, uint32_t count) = 0;
    virtual bool WriteAll(const std::string& path, const uint8_t* data, size_t size) = 0;
    virtual bool Remove(const std::string& path) = 0;
    virtual bool Rename(const std::string& from, const std::string& to) = 0;
    virtual bool CreateDirectories(const std::string& path) = 0;
};

void SetVirtualFs(VirtualFs* fs);
VirtualFs* GetVirtualFs();

std::filesystem::path ToPath(const std::string& utf8);
std::string ToUtf8(const std::filesystem::path& path);

/// fopen of a UTF-8 path; null when it cannot be opened.
std::FILE* Open(const std::string& path, const char* mode);

bool IsFile(const std::string& path);
bool IsDirectory(const std::string& path);
std::optional<int64_t> FileSize(const std::string& path);
/// The folder and those above it made as needed; false when it is not there afterwards.
bool CreateDirectories(const std::string& path);
std::string Combine(const std::string& folder, const std::string& name);
std::string FileName(const std::string& path);
std::string DirectoryName(const std::string& path);
/// The name without its last extension (".war" of "a.b.war" goes, "a.b" stays).
std::string FileNameWithoutExtension(const std::string& path);
std::string Extension(const std::string& path);

/// The names (not paths) of a folder's files, or of its folders; none when it cannot be read
/// (and why in error, when given).
std::vector<std::string> FileNames(const std::string& folder, std::string* error = nullptr);
std::vector<std::string> FolderNames(const std::string& folder, std::string* error = nullptr);

/// The whole file, or false when it cannot be read.
bool ReadAll(const std::string& path, std::vector<uint8_t>& data);
/// Bounded read from offset; returns bytes read.
uint32_t ReadAt(const std::string& path, int64_t offset, uint8_t* dst, uint32_t count);
bool WriteAll(const std::string& path, const uint8_t* data, size_t size);
bool Remove(const std::string& path);
bool Rename(const std::string& from, const std::string& to);

} // namespace openshiina::Files
