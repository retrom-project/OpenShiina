// An installed game (C# Game/GameData.cs): every .WAR archive of the game folder, with files looked
// up the way the scripts name them ("e\ev01_00.S25", "v\KIR0001.ogv", ...). The directory prefix
// only tells the engine which archive to search, and the extension may differ from the stored one
// (scripts say "bgm16.ogg" for BGM16.OGV), so files are found by their stem. Loose files of the
// game folder (RIO.INI, movies) are found by their path. Names are matched without regard to case
// and with either slash, as on Windows. Paths and names here are UTF-8.
//
// Optional ordered overlay roots (Retrom's unified .retrom/patches/<id> contract) enforce:
//   - Zero-leak .retrom/** isolation when overlayRoots is empty (and for any inactive .retrom/**).
//   - Strict precedence per overlay tier (earlier overlayRoots override later ones):
//       active overlay loose files / search paths > active overlay archives (*.pk2, *.WAR) > base archives.
#pragma once

#include <climits>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "archives/Pk02Archive.h"
#include "archives/WarcOpener.h"
#include "io/Binary.h"

namespace openshiina::game {

class GameData
{
public:
    /// True if `path` resides under Retrom's reserved top-level `.retrom/` directory.
    static bool IsRuntimeMetadataPath(const std::string& path);

    /// Validates and normalizes ordered safe POSIX relative overlay roots (no leading/trailing '/',
    /// no '.', '..', ':', or NUL; deduplicated case-insensitively preserving order).
    /// Throws InvalidDataError on invalid entries.
    static std::vector<std::string> NormalizeOverlayRoots(const std::vector<std::string>& overlayRoots);

    /// Opens every archive of the game folder with the scheme; throws InvalidDataError when none opens.
    static std::unique_ptr<GameData> Open(const std::string& folder, std::shared_ptr<const archives::EncryptionScheme> scheme);

    /// Opens base archives plus optional ordered overlay roots mounted strictly ahead of base archives.
    static std::unique_ptr<GameData> Open(const std::string& folder, std::shared_ptr<const archives::EncryptionScheme> scheme,
                                          const std::vector<std::string>& overlayRoots);

    /// The first .WAR archive of a game folder (by name, any case), or none.
    static std::optional<std::string> FindArchive(const std::string& folder);

    /// The file a Windows-style relative path names under the folder, matching each part without
    /// regard to case; none when there is none, the path leaves the folder, or enters `.retrom/`.
    static std::optional<std::string> ResolvePath(const std::string& folder, const std::string& path);

    /// The engine's settings in the folder: RIO.INI, or for older builds the .INI whose first
    /// section is the engine's ("[椎名里緒 v2.34]"), one named as an .exe first.
    static std::optional<std::string> EngineIni(const std::string& folder);

    /// Overlay-aware EngineIni: checks active overlay roots in order before the base folder.
    static std::optional<std::string> EngineIni(const std::string& folder, const std::vector<std::string>& overlayRoots);

    const std::string& Folder() const { return m_folder; }
    const std::vector<std::string>& OverlayFolders() const { return m_overlayFolders; }
    const std::string& SchemeName() const { return m_schemeName; }

    /// The scripts mount (00DD) or unmount (00DF) an archive, named by its file. True when a file
    /// that is in more than one archive may now come from another.
    bool Mount(const std::string& archive, bool mounted);

    /// A file of the overlays or archives by a UTF-8 script path; false when there is none.
    bool Read(const std::string& path, Bytes& data, std::initializer_list<const char*> extensions = {});

    /// Encoding-preserving lookup: searches each tier (active overlays -> base) trying active-encoding
    /// UTF-8, CP932-decoded UTF-8, and raw WARC index bytes so base JP archives still resolve under
    /// GBK/Big5/UTF-8 display modes.
    bool ReadWithEncodingFallback(const std::string& activePath, const std::string& cp932Path, const std::string& rawPath, Bytes& data,
                                  std::initializer_list<const char*> extensions = {});

    /// The size Read gives for a script path, from the overlay/archive index, or none.
    std::optional<int64_t> Size(const std::string& path, std::initializer_list<const char*> extensions = {});

    /// Encoding-preserving Size matching ReadWithEncodingFallback.
    std::optional<int64_t> SizeWithEncodingFallback(const std::string& activePath, const std::string& cp932Path, const std::string& rawPath,
                                                    std::initializer_list<const char*> extensions = {});

    /// The names (UTF-8) of the overlays/archives' files with the extension (".TXT"), each once,
    /// in precedence order.
    std::vector<std::string> Names(const std::string& extension) const;

    /// The size of a file of one archive, named by its file ("BITCHES3_PA.WAR"), or none.
    std::optional<int64_t> Size(const std::string& archive, const std::string& path);

    /// Encoding-preserving single-archive Size lookup.
    std::optional<int64_t> SizeWithEncodingFallback(const std::string& archive, const std::string& activePath, const std::string& cp932Path,
                                                    const std::string& rawPath);

    /// The copy of the game's executable a game keeps in its archives under another name, found by
    /// what it is (MZ, then PE); false when there is none. Looked for once.
    bool ExecutableCopy(std::optional<int64_t> exeSize, Bytes& data);

    /// Full path of a loose file (searching active overlay roots in order before the base folder), or none.
    std::optional<std::string> LooseFile(const std::string& path);

    /// Encoding-preserving loose file lookup (tries activePath then cp932Path across overlays -> base).
    std::optional<std::string> LooseFileWithFallback(const std::string& activePath, const std::string& cp932Path);

    /// Names of files inside active overlays (loose, PK02, overlay WAR) and base PK02 matching an extension.
    std::vector<std::string> OverlayFiles(const std::string& extension) const;

    /// Reads an exact file name (case-insensitive) from active overlays or base PK02 overlays.
    bool ReadOverlayFile(const std::string& name, Bytes& data);

private:
    static constexpr int kBaseTier = INT_MAX;

    struct LooseOverlayEntry
    {
        int Tier = 0;
        std::string RelativePath;
        std::string FullPath;
        bool StemMatchable = true;
    };

    struct Candidate
    {
        int Tier = kBaseTier;
        archives::WarcArchive* Archive = nullptr;
        const archives::Entry* Entry = nullptr;
    };

    struct OverlayCandidate
    {
        int Tier = kBaseTier;
        archives::Pk02Archive* Archive = nullptr;
        const archives::Pk02Entry* Entry = nullptr;
    };

    struct ResolvedEntry
    {
        enum class Kind { None, Loose, Pk02, Warc } Type = Kind::None;
        const LooseOverlayEntry* Loose = nullptr;
        OverlayCandidate Pk02{};
        Candidate Warc{};
    };

    GameData(std::string folder, std::string schemeName) : m_folder(std::move(folder)), m_schemeName(std::move(schemeName)) {}

    std::optional<const LooseOverlayEntry*> FindOverlayLooseAtTier(int tier, const std::string& path,
                                                                   std::initializer_list<const char*> extensions) const;
    std::optional<OverlayCandidate> FindPk02AtTier(int tier, const std::string& path,
                                                   std::initializer_list<const char*> extensions) const;
    template <typename F> std::optional<Candidate> PickAtTier(const std::vector<Candidate>& list, int tier, F match);
    std::optional<Candidate> FindWarcAtTier(int tier, const std::string& path, std::initializer_list<const char*> extensions);
    std::optional<Candidate> FindWarcByRawAtTier(int tier, const std::string& rawPath, std::initializer_list<const char*> extensions);
    ResolvedEntry ResolveEntry(const std::string& activePath, const std::string& cp932Path, const std::string& rawPath,
                               std::initializer_list<const char*> extensions);
    std::optional<std::string> ResolveListedIn(const std::string& root, const std::string& path, bool hideRetrom);
    std::optional<std::string> LooseFileSingle(const std::string& path);

    struct MountedPk02
    {
        int Tier = kBaseTier;
        std::unique_ptr<archives::Pk02Archive> Archive;
    };

    std::string m_folder, m_schemeName;
    std::vector<std::string> m_overlayFolders;
    std::vector<std::unique_ptr<archives::WarcArchive>> m_archives;
    std::vector<MountedPk02> m_overlays;
    std::vector<LooseOverlayEntry> m_overlayLooseAll;
    std::unordered_map<std::string, std::vector<size_t>> m_overlayLooseByRel;
    std::unordered_map<std::string, std::vector<size_t>> m_overlayLooseByStem;
    std::unordered_map<std::string, std::vector<OverlayCandidate>> m_overlayByStem;
    std::unordered_map<std::string, OverlayCandidate> m_overlayByName;
    // Entries by their stem (folded UTF-8 CP932), the stems in the order first met
    std::unordered_map<std::string, std::vector<Candidate>> m_byStem;
    // Entries by ASCII-folded raw stem bytes (for non-CP932 overlay WARC archives)
    std::unordered_map<std::string, std::vector<Candidate>> m_byRawStem;
    std::vector<std::string> m_stems;
    std::vector<archives::WarcArchive*> m_mounted;
    // (00DD / 00DF change it on the scripts' thread while a read ahead may look in it)
    std::mutex m_mountedLock;
    std::set<archives::WarcArchive*> m_shared;
    bool m_executableSearched = false, m_executableFound = false;
    Bytes m_executableCopy;
    // The folders as first listed: their files and folders by folded name
    struct Listing
    {
        std::map<std::string, std::string> Files, Folders;
    };
    std::map<std::string, std::optional<Listing>> m_listings;
    // (the scripts' thread and the reads ahead look in them)
    std::mutex m_listingsLock;
};

} // namespace openshiina::game
