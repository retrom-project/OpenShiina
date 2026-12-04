// Generic ShiinaRio encryption scheme recovery from an unpacked or .riox-packed PE executable.
// Recovers CryptKey, ShiinaImage, Region, HelperKey, DecodeBin, and embedded YPK1 ExtraCrypt
// plugins purely from standard PE sections and engine code/data structures (no per-game tables).
#pragma once

#include <memory>
#include <string>

#include "archives/EncryptionScheme.h"

namespace openshiina::archives {

class PeSchemeRecovery
{
public:
    /// Validates that a scheme can open at least one WARC archive in `folder` and decrypt
    /// sampled entries (preferring entries with known magic headers: S25, OggS, RIFF, or valid SCN/TXT).
    static bool ValidateScheme(const std::string& folder, const std::shared_ptr<const EncryptionScheme>& scheme);

    /// Scans PE executables in `folder` and recovers a validated EncryptionScheme, or nullptr if none matches.
    static std::shared_ptr<EncryptionScheme> FromFolder(const std::string& folder);

    /// Attempts to recover an EncryptionScheme from a single PE executable path (unvalidated).
    static std::shared_ptr<EncryptionScheme> FromExecutable(const std::string& exePath, int iniVersion = 0);
};

} // namespace openshiina::archives
