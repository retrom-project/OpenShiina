// C# Game/GameData.cs with Retrom .retrom/ patch overlay & multi-encoding archive support
#include "game/GameData.h"

#include <algorithm>
#include <cctype>
#include <regex>

#include "archives/FormatManager.h"
#include "platform/Files.h"
#include "text/Text.h"

namespace openshiina::game {

using archives::EncryptionScheme;
using archives::Pk02Archive;
using archives::WarcArchive;
using archives::WarcOpener;

namespace {

constexpr int kMaxOverlayWalkDepth = 16;
constexpr size_t kMaxOverlayLooseFiles = 10000;

std::string Fold(const std::string& text) { return Text::FoldCase(text); }

std::string Trim(const std::string& text)
{
    size_t a = text.find_first_not_of(" \t\r\n\v\f"), b = text.find_last_not_of(" \t\r\n\v\f");
    return a == std::string::npos ? std::string() : text.substr(a, b - a + 1);
}

/// Path.GetFileName: after the last '\' or '/'.
std::string FileName(const std::string& path)
{
    size_t at = path.find_last_of("\\/");
    return at == std::string::npos ? path : path.substr(at + 1);
}

/// Path.GetExtension: from the last '.' of the file name ("" when none, or when it ends the name).
std::string Extension(const std::string& path)
{
    std::string name = FileName(path);
    size_t dot = name.rfind('.');
    return dot == std::string::npos || dot == name.size() - 1 ? std::string() : name.substr(dot);
}

/// Path.GetFileNameWithoutExtension of the trimmed path, '\' taken as '/'.
std::string Stem(const std::string& path)
{
    std::string name = FileName(Trim(path));
    size_t dot = name.rfind('.');
    return dot == std::string::npos ? name : name.substr(0, dot);
}

std::vector<std::string> Parts(const std::string& path)
{
    std::vector<std::string> parts;
    size_t start = 0;
    while (start <= path.size())
    {
        size_t end = path.find_first_of("\\/", start);
        std::string part = path.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!part.empty())
            parts.push_back(part);
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    return parts;
}

std::string NormalizeRelLookup(const std::string& path)
{
    std::string trimmed = Trim(path);
    auto parts = Parts(trimmed);
    std::string out;
    for (const auto& part : parts)
    {
        if (part == ".")
            continue;
        if (part == ".." || part.find(':') != std::string::npos)
            return {};
        if (!out.empty())
            out += '/';
        out += part;
    }
    return out;
}

/// Extracts the leaf filename from a raw DBCS/UTF-8 script path without splitting on 0x5C trail bytes.
std::string RawLeaf(const std::string& raw, Text::Encoding enc)
{
    std::string trimmed = Trim(raw);
    size_t lastSep = std::string::npos;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(trimmed.data());
    for (size_t i = 0; i < trimmed.size();)
    {
        size_t step = Text::CharByteLength(p + i, trimmed.size() - i, enc);
        if (step == 0)
            break;
        if (step == 1 && (trimmed[i] == '\\' || trimmed[i] == '/'))
            lastSep = i;
        i += step;
    }
    return lastSep == std::string::npos ? trimmed : trimmed.substr(lastSep + 1);
}

/// Raw extension from the last ASCII '.' (0x2E is never a DBCS/UTF-8 continuation byte).
std::string RawExtension(const std::string& rawLeaf)
{
    size_t dot = rawLeaf.rfind('.');
    return dot == std::string::npos || dot == rawLeaf.size() - 1 ? std::string() : rawLeaf.substr(dot);
}

/// Raw stem (everything before the last '.') with ASCII-only folding outside DBCS lead+trail pairs.
std::string RawStemKey(const std::string& rawLeaf)
{
    size_t dot = rawLeaf.rfind('.');
    std::string_view stem = dot == std::string::npos ? std::string_view(rawLeaf) : std::string_view(rawLeaf).substr(0, dot);
    std::string out;
    out.reserve(stem.size());
    for (size_t i = 0; i < stem.size(); ++i)
    {
        uint8_t b = static_cast<uint8_t>(stem[i]);
        if (b >= 0x81 && b <= 0xFE && i + 1 < stem.size() && static_cast<uint8_t>(stem[i + 1]) >= 0x40)
        {
            out += char(b);
            out += stem[++i];
        }
        else if (b >= 'a' && b <= 'z')
        {
            out += char(b - 0x20);
        }
        else
        {
            out += char(b);
        }
    }
    return out;
}

std::vector<std::string> Sorted(std::vector<std::string> names)
{
    std::stable_sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) { return Text::LessIgnoreCase(a, b); });
    return names;
}

bool IsOverlayMetadataLooseFile(const std::string& relPath)
{
    auto parts = Parts(relPath);
    if (parts.empty())
        return true;
    // translation/* is resolved with top priority by ScnVm.Files.cpp via ReadLooseFile("translation\\...")
    if (Text::EqualsIgnoreCase(parts.front(), "translation") || Text::EqualsIgnoreCase(parts.front(), ".retrom"))
        return true;
    std::string ext = Extension(relPath);
    for (const char* metaExt : {".ini", ".ttf", ".otf", ".ttc", ".exe", ".dll", ".json", ".config", ".reg"})
        if (Text::EqualsIgnoreCase(ext, metaExt))
            return true;
    return false;
}

bool IsEngineIni(const std::string& path)
{
    Bytes bytes;
    if (!Files::ReadAll(path, bytes))
        return false;
    for (Text::Encoding enc : {Text::Encoding::Cp932, Text::Encoding::Big5, Text::Encoding::Gbk, Text::Encoding::Utf8})
    {
        std::string text = Text::ToUtf8(bytes.data(), bytes.size(), enc);
        if (text.size() >= 3 && static_cast<uint8_t>(text[0]) == 0xEF && static_cast<uint8_t>(text[1]) == 0xBB && static_cast<uint8_t>(text[2]) == 0xBF)
            text.erase(0, 3);
        size_t start = 0;
        while (start < text.size())
        {
            size_t end = text.find('\n', start);
            std::string line = Trim(text.substr(start, end == std::string::npos ? std::string::npos : end - start));
            if (!line.empty() && line[0] != ';')
            {
                std::string lower = line.substr(0, 11);
                for (char& ch : lower)
                    ch = char(std::tolower(static_cast<unsigned char>(ch)));
                if (line.rfind("[椎名里緒", 0) == 0 || line.rfind("[椎名里绪", 0) == 0 || lower == "[rio shiina")
                    return true;
                break;
            }
            if (end == std::string::npos)
                break;
            start = end + 1;
        }
    }
    return false;
}

std::optional<std::string> ResolveOverlayDir(const std::string& baseFolder, const std::string& normalizedRoot)
{
    std::string exact = Files::Combine(baseFolder, normalizedRoot);
    if (Files::IsDirectory(exact))
        return exact;
    // Fallback for case-insensitive segment matching on native POSIX filesystems
    std::string current = baseFolder;
    for (const auto& part : Parts(normalizedRoot))
    {
        std::string direct = Files::Combine(current, part);
        if (Files::IsDirectory(direct))
        {
            current = direct;
            continue;
        }
        if (!Files::IsDirectory(current))
            return std::nullopt;
        std::optional<std::string> match;
        for (const auto& name : Files::FolderNames(current))
            if (Text::EqualsIgnoreCase(name, part))
            {
                match = Files::Combine(current, name);
                break;
            }
        if (!match)
            return std::nullopt;
        current = *match;
    }
    return Files::IsDirectory(current) ? std::optional<std::string>(current) : std::nullopt;
}

std::optional<std::string> EngineIniInFolder(const std::string& folder)
{
    if (auto rio = GameData::ResolvePath(folder, "RIO.INI"))
        return rio;
    if (!Files::IsDirectory(folder))
        return std::nullopt;
    std::vector<std::string> exes, inis;
    for (const auto& name : Files::FileNames(folder))
    {
        if (Text::EqualsIgnoreCase(Extension(name), ".exe"))
            exes.push_back(Fold(Stem(name)));
        else if (Text::EqualsIgnoreCase(Extension(name), ".ini") && IsEngineIni(Files::Combine(folder, name)))
            inis.push_back(name);
    }
    inis = Sorted(inis);
    std::stable_sort(inis.begin(), inis.end(), [&](const std::string& a, const std::string& b) {
        auto rank = [&](const std::string& n) { return std::find(exes.begin(), exes.end(), Fold(Stem(n))) != exes.end() ? 0 : 1; };
        return rank(a) < rank(b);
    });
    if (inis.empty())
        return std::nullopt;
    return Files::Combine(folder, inis.front());
}

void WalkOverlayLooseDir(const std::string& rootDir, const std::string& currentDir, const std::string& relPrefix, int depth,
                         const std::set<std::string>& mountedContainers,
                         std::vector<std::pair<std::string, std::string>>& out)
{
    if (depth > kMaxOverlayWalkDepth || out.size() >= kMaxOverlayLooseFiles || !Files::IsDirectory(currentDir))
        return;
    for (const auto& name : Sorted(Files::FileNames(currentDir)))
    {
        if (out.size() >= kMaxOverlayLooseFiles)
            return;
        std::string full = Files::Combine(currentDir, name);
        if (mountedContainers.count(Fold(full)) != 0)
            continue;
        std::string rel = relPrefix.empty() ? name : (relPrefix + "/" + name);
        out.emplace_back(std::move(rel), std::move(full));
    }
    for (const auto& sub : Sorted(Files::FolderNames(currentDir)))
    {
        if (out.size() >= kMaxOverlayLooseFiles)
            return;
        if (Text::EqualsIgnoreCase(sub, ".retrom"))
            continue;
        std::string nextDir = Files::Combine(currentDir, sub);
        std::string nextRel = relPrefix.empty() ? sub : (relPrefix + "/" + sub);
        WalkOverlayLooseDir(rootDir, nextDir, nextRel, depth + 1, mountedContainers, out);
    }
}

} // namespace

bool GameData::IsRuntimeMetadataPath(const std::string& path)
{
    std::string norm = path;
    for (char& c : norm)
        if (c == '\\')
            c = '/';
    size_t start = 0;
    while (start <= norm.size())
    {
        size_t end = norm.find('/', start);
        std::string part = norm.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!part.empty() && part != ".")
            return Text::EqualsIgnoreCase(part, ".retrom");
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    return false;
}

std::vector<std::string> GameData::NormalizeOverlayRoots(const std::vector<std::string>& overlayRoots)
{
    std::vector<std::string> out;
    out.reserve(overlayRoots.size());
    std::set<std::string> seen;
    for (const auto& raw : overlayRoots)
    {
        if (raw.find('\0') != std::string::npos)
            throw InvalidDataError("Invalid overlay root path.");
        std::string trimmed = Trim(raw);
        for (char& c : trimmed)
            if (c == '\\')
                c = '/';
        if (trimmed.empty() || trimmed.front() == '/' || trimmed.back() == '/' || trimmed.find(':') != std::string::npos)
            throw InvalidDataError("Invalid overlay root path: " + raw);
        std::string joined;
        size_t start = 0;
        while (start <= trimmed.size())
        {
            size_t end = trimmed.find('/', start);
            std::string part = trimmed.substr(start, end == std::string::npos ? std::string::npos : end - start);
            if (part.empty() || part == "." || part == "..")
                throw InvalidDataError("Invalid overlay root segment: " + raw);
            if (!joined.empty())
                joined += '/';
            joined += part;
            if (end == std::string::npos)
                break;
            start = end + 1;
        }
        if (seen.insert(Fold(joined)).second)
            out.push_back(std::move(joined));
    }
    return out;
}

std::unique_ptr<GameData> GameData::Open(const std::string& folder, std::shared_ptr<const EncryptionScheme> scheme)
{
    return Open(folder, std::move(scheme), {});
}

std::unique_ptr<GameData> GameData::Open(const std::string& folder, std::shared_ptr<const EncryptionScheme> scheme,
                                         const std::vector<std::string>& overlayRoots)
{
    std::vector<std::string> normalizedRoots = NormalizeOverlayRoots(overlayRoots);
    std::unique_ptr<GameData> data(new GameData(folder, scheme->Name));

    auto mountArchivesIn = [&](const std::string& dir, int tier, std::set<std::string>* mountedContainers) {
        std::vector<std::string> wars;
        for (const auto& name : Files::FileNames(dir))
            if (Text::EqualsIgnoreCase(Extension(name), ".war"))
                wars.push_back(name);
        for (const auto& war : Sorted(wars))
        {
            std::string full = Files::Combine(dir, war);
            std::unique_ptr<WarcArchive> warc;
            try
            {
                warc = WarcOpener::TryOpen(std::make_unique<ArcView>(full), scheme);
            }
            catch (const std::exception&)
            {
                warc = nullptr;
            }
            if (!warc)
                continue;
            if (mountedContainers)
                mountedContainers->insert(Fold(full));
            for (const auto& entry : warc->Entries)
            {
                std::string stem = Fold(Stem(entry.Name));
                auto& list = data->m_byStem[stem];
                if (list.empty())
                    data->m_stems.push_back(stem);
                list.push_back({tier, warc.get(), &entry});

                if (!entry.RawName.empty())
                {
                    std::string rawStem = RawStemKey(entry.RawName);
                    if (!rawStem.empty())
                        data->m_byRawStem[rawStem].push_back({tier, warc.get(), &entry});
                }
            }
            data->m_archives.push_back(std::move(warc));
        }

        // Mount any generic PK02 overlay archives found in this directory (by 4-byte "PK02" header).
        for (const auto& name : Sorted(Files::FileNames(dir)))
        {
            std::string full = Files::Combine(dir, name);
            if (mountedContainers && mountedContainers->count(Fold(full)) != 0)
                continue;
            if (!Pk02Archive::IsPk02(full))
                continue;
            std::unique_ptr<Pk02Archive> pk;
            try
            {
                pk = Pk02Archive::TryOpen(std::make_unique<ArcView>(full));
            }
            catch (const std::exception&)
            {
                pk = nullptr;
            }
            if (!pk)
                continue;
            if (mountedContainers)
                mountedContainers->insert(Fold(full));
            for (const auto& entry : pk->Entries)
            {
                std::string stem = Fold(Stem(entry.Name));
                data->m_overlayByStem[stem].push_back({tier, pk.get(), &entry});
                data->m_overlayByName.emplace(Fold(FileName(entry.Name)), OverlayCandidate{tier, pk.get(), &entry});
            }
            data->m_overlays.push_back({tier, std::move(pk)});
        }
    };

    // 1. Mount active overlay roots strictly AHEAD of base archives (earlier overlayRoots have higher priority).
    for (const auto& root : normalizedRoots)
    {
        auto ovDir = ResolveOverlayDir(folder, root);
        if (!ovDir)
            continue;
        int tier = int(data->m_overlayFolders.size());
        data->m_overlayFolders.push_back(*ovDir);

        std::set<std::string> mountedContainers;
        mountArchivesIn(*ovDir, tier, &mountedContainers);

        // Index active overlay loose files (skipping mounted .WAR / .pk2 containers and nested .retrom/).
        std::vector<std::pair<std::string, std::string>> looseFiles;
        WalkOverlayLooseDir(*ovDir, *ovDir, "", 0, mountedContainers, looseFiles);
        for (auto& [rel, full] : looseFiles)
        {
            bool stemMatchable = !IsOverlayMetadataLooseFile(rel);
            size_t idx = data->m_overlayLooseAll.size();
            std::string relKey = Fold(NormalizeRelLookup(rel));
            std::string stemKey = Fold(Stem(rel));
            data->m_overlayLooseAll.push_back({tier, std::move(rel), std::move(full), stemMatchable});
            if (!relKey.empty())
                data->m_overlayLooseByRel[relKey].push_back(idx);
            if (stemMatchable && !stemKey.empty())
                data->m_overlayLooseByStem[stemKey].push_back(idx);
        }
    }

    // 2. Mount base folder archives (Tier = kBaseTier).
    mountArchivesIn(folder, kBaseTier, nullptr);

    for (const auto& [stem, list] : data->m_byStem)
        if (list.size() > 1)
            for (const auto& candidate : list)
                data->m_shared.insert(candidate.Archive);
    if (data->m_archives.empty())
        throw InvalidDataError("No archive in " + folder + " could be opened with the " + scheme->Name + " scheme.");

    // The engine mounts the archive RIO.INI names (Arc=) before the first script runs, so its
    // files come first within its tier.
    if (auto ini = EngineIni(folder, normalizedRoots))
    {
        Bytes bytes;
        if (Files::ReadAll(*ini, bytes))
        {
            std::string text = Text::Cp932ToUtf8(bytes.data(), bytes.size());
            static const std::regex arc(R"((?:^|\n)Arc=([^\n]+))", std::regex::icase);
            std::smatch match;
            if (std::regex_search(text, match, arc))
                data->Mount(Trim(match[1].str()), true);
        }
    }
    return data;
}

std::optional<std::string> GameData::FindArchive(const std::string& folder)
{
    if (!Files::IsDirectory(folder))
        return std::nullopt;
    std::vector<std::string> wars;
    for (const auto& name : Files::FileNames(folder))
        if (Text::EqualsIgnoreCase(Extension(name), ".war"))
            wars.push_back(name);
    if (wars.empty())
        return std::nullopt;
    auto sorted = Sorted(wars);
    // Prefer a genuine WARC archive over MPEG-1 movies disguised with a .WAR extension.
    for (const auto& name : sorted)
    {
        std::string full = Files::Combine(folder, name);
        if (WarcOpener::ArchiveVersion(full).has_value())
            return full;
    }
    return Files::Combine(folder, sorted.front());
}

std::optional<std::string> GameData::ResolvePath(const std::string& folder, const std::string& path)
{
    std::string current = folder;
    auto parts = Parts(path);
    if (parts.empty() || Text::EqualsIgnoreCase(parts.front(), ".retrom"))
        return std::nullopt;
    for (size_t i = 0; i < parts.size(); i++)
    {
        const std::string& part = parts[i];
        if (part == "." || part == ".." || part.find(':') != std::string::npos)
            return std::nullopt;
        std::string exact = Files::Combine(current, part);
        bool last = i == parts.size() - 1;
        if (last ? Files::IsFile(exact) : Files::IsDirectory(exact))
        {
            current = exact;
            continue;
        }
        if (!Files::IsDirectory(current))
            return std::nullopt;
        std::optional<std::string> match;
        for (const auto& name : last ? Files::FileNames(current) : Files::FolderNames(current))
            if (Text::EqualsIgnoreCase(name, part))
            {
                match = Files::Combine(current, name);
                break;
            }
        if (!match)
            return std::nullopt;
        current = *match;
    }
    return std::optional<std::string>(current);
}

std::optional<std::string> GameData::EngineIni(const std::string& folder)
{
    return EngineIni(folder, {});
}

std::optional<std::string> GameData::EngineIni(const std::string& folder, const std::vector<std::string>& overlayRoots)
{
    for (const auto& root : NormalizeOverlayRoots(overlayRoots))
    {
        if (auto ovDir = ResolveOverlayDir(folder, root))
            if (auto ini = EngineIniInFolder(*ovDir))
                return ini;
    }
    return EngineIniInFolder(folder);
}

bool GameData::Mount(const std::string& archive, bool mounted)
{
    std::string name = FileName(Trim(archive));
    std::vector<WarcArchive*> matches;
    for (const auto& a : m_archives)
        if (Text::EqualsIgnoreCase(FileName(a->File->Name()), name))
            matches.push_back(a.get());
    if (matches.empty())
        return false;
    std::lock_guard lock(m_mountedLock);
    bool changedShared = false;
    for (WarcArchive* warc : matches)
    {
        auto it = std::find(m_mounted.begin(), m_mounted.end(), warc);
        bool there = it != m_mounted.end();
        if (there == mounted)
            continue;
        if (mounted)
            m_mounted.push_back(warc);
        else
            m_mounted.erase(it);
        if (m_shared.count(warc) != 0)
            changedShared = true;
    }
    return changedShared;
}

std::optional<const GameData::LooseOverlayEntry*> GameData::FindOverlayLooseAtTier(int tier, const std::string& path,
                                                                                   std::initializer_list<const char*> extensions) const
{
    if (Trim(path).empty() || m_overlayLooseAll.empty())
        return std::nullopt;
    std::string relKey = Fold(NormalizeRelLookup(path));
    if (!relKey.empty())
    {
        if (auto it = m_overlayLooseByRel.find(relKey); it != m_overlayLooseByRel.end())
        {
            for (size_t idx : it->second)
                if (m_overlayLooseAll[idx].Tier == tier)
                    return &m_overlayLooseAll[idx];
        }
    }
    auto found = m_overlayLooseByStem.find(Fold(Stem(path)));
    if (found == m_overlayLooseByStem.end())
        return std::nullopt;
    std::string ext = Extension(Trim(path));
    if (!ext.empty())
    {
        for (size_t idx : found->second)
            if (m_overlayLooseAll[idx].Tier == tier && Text::EqualsIgnoreCase(Extension(m_overlayLooseAll[idx].RelativePath), ext))
                return &m_overlayLooseAll[idx];
    }
    for (size_t idx : found->second)
    {
        if (m_overlayLooseAll[idx].Tier != tier)
            continue;
        for (const char* e : extensions)
            if (Text::EqualsIgnoreCase(Extension(m_overlayLooseAll[idx].RelativePath), e))
                return &m_overlayLooseAll[idx];
    }
    if (ext.empty())
    {
        const LooseOverlayEntry* unique = nullptr;
        size_t count = 0;
        for (size_t idx : found->second)
            if (m_overlayLooseAll[idx].Tier == tier)
            {
                unique = &m_overlayLooseAll[idx];
                ++count;
            }
        if (count == 1)
            return unique;
    }
    return std::nullopt;
}

std::optional<GameData::OverlayCandidate> GameData::FindPk02AtTier(int tier, const std::string& path,
                                                                   std::initializer_list<const char*> extensions) const
{
    if (m_overlays.empty() || Trim(path).empty())
        return std::nullopt;
    auto found = m_overlayByStem.find(Fold(Stem(path)));
    if (found == m_overlayByStem.end())
        return std::nullopt;
    const auto& list = found->second;
    std::string ext = Extension(Trim(path));
    if (!ext.empty())
    {
        for (const auto& c : list)
            if (c.Tier == tier && Text::EqualsIgnoreCase(Extension(c.Entry->Name), ext))
                return c;
    }
    for (const auto& c : list)
    {
        if (c.Tier != tier)
            continue;
        for (const char* e : extensions)
            if (Text::EqualsIgnoreCase(Extension(c.Entry->Name), e))
                return c;
    }
    if (ext.empty())
    {
        std::optional<OverlayCandidate> unique;
        size_t count = 0;
        for (const auto& c : list)
            if (c.Tier == tier)
            {
                unique = c;
                ++count;
            }
        if (count == 1)
            return unique;
    }
    return std::nullopt;
}

template <typename F> std::optional<GameData::Candidate> GameData::PickAtTier(const std::vector<Candidate>& list, int tier, F match)
{
    std::lock_guard lock(m_mountedLock);
    std::optional<Candidate> best;
    size_t bestOrder = SIZE_MAX;
    for (const auto& candidate : list)
        if (candidate.Tier == tier && match(candidate))
        {
            auto at = std::find(m_mounted.begin(), m_mounted.end(), candidate.Archive);
            size_t order = at == m_mounted.end() ? SIZE_MAX - 1 : size_t(at - m_mounted.begin());
            if (order < bestOrder)
            {
                best = candidate;
                bestOrder = order;
            }
        }
    return best;
}

std::optional<GameData::Candidate> GameData::FindWarcAtTier(int tier, const std::string& path, std::initializer_list<const char*> extensions)
{
    if (Trim(path).empty())
        return std::nullopt;
    auto found = m_byStem.find(Fold(Stem(path)));
    if (found == m_byStem.end())
        return std::nullopt;
    const auto& list = found->second;
    std::string ext = Extension(Trim(path));
    if (auto c = PickAtTier(list, tier, [&](const Candidate& c) { return Text::EqualsIgnoreCase(Extension(c.Entry->Name), ext); }))
        return c;
    if (auto c = PickAtTier(list, tier, [&](const Candidate& c) {
            for (const char* e : extensions)
                if (Text::EqualsIgnoreCase(Extension(c.Entry->Name), e))
                    return true;
            return false;
        }))
        return c;
    return PickAtTier(list, tier, [](const Candidate&) { return true; });
}

std::optional<GameData::Candidate> GameData::FindWarcByRawAtTier(int tier, const std::string& rawPath, std::initializer_list<const char*> extensions)
{
    if (rawPath.empty() || m_byRawStem.empty())
        return std::nullopt;
    Text::Encoding activeEnc = Text::GetActiveEncoding();
    auto tryWithEnc = [&](Text::Encoding enc) -> std::optional<Candidate> {
        std::string leaf = RawLeaf(rawPath, enc);
        if (leaf.empty())
            return std::nullopt;
        std::string key = RawStemKey(leaf);
        auto found = m_byRawStem.find(key);
        if (found == m_byRawStem.end())
            return std::nullopt;
        const auto& list = found->second;
        std::string ext = RawExtension(leaf);
        if (auto c = PickAtTier(list, tier, [&](const Candidate& c) { return Text::EqualsIgnoreCase(RawExtension(c.Entry->RawName), ext); }))
            return c;
        if (auto c = PickAtTier(list, tier, [&](const Candidate& c) {
                for (const char* e : extensions)
                    if (Text::EqualsIgnoreCase(RawExtension(c.Entry->RawName), e))
                        return true;
                return false;
            }))
            return c;
        return PickAtTier(list, tier, [](const Candidate&) { return true; });
    };
    if (auto c = tryWithEnc(activeEnc))
        return c;
    if (activeEnc != Text::Encoding::Cp932)
        return tryWithEnc(Text::Encoding::Cp932);
    return std::nullopt;
}

GameData::ResolvedEntry GameData::ResolveEntry(const std::string& activePath, const std::string& cp932Path, const std::string& rawPath,
                                               std::initializer_list<const char*> extensions)
{
    const bool hasCp932Alt = !cp932Path.empty() && cp932Path != activePath;

    auto resolveTier = [&](int tier) -> ResolvedEntry {
        // 1. Active overlay loose files (strictly highest priority within an active overlay tier)
        if (tier != kBaseTier)
        {
            if (auto loose = FindOverlayLooseAtTier(tier, activePath, extensions))
                return {ResolvedEntry::Kind::Loose, *loose, {}, {}};
            if (hasCp932Alt)
            {
                if (auto loose = FindOverlayLooseAtTier(tier, cp932Path, extensions))
                    return {ResolvedEntry::Kind::Loose, *loose, {}, {}};
            }
        }
        // 2. PK02 overlay archives at this tier
        if (auto pk = FindPk02AtTier(tier, activePath, extensions))
            return {ResolvedEntry::Kind::Pk02, nullptr, *pk, {}};
        if (hasCp932Alt)
        {
            if (auto pk = FindPk02AtTier(tier, cp932Path, extensions))
                return {ResolvedEntry::Kind::Pk02, nullptr, *pk, {}};
        }
        // 3. WARC archives at this tier (active UTF-8 -> preserved CP932 -> raw index bytes)
        if (auto warc = FindWarcAtTier(tier, activePath, extensions))
            return {ResolvedEntry::Kind::Warc, nullptr, {}, *warc};
        if (hasCp932Alt)
        {
            if (auto warc = FindWarcAtTier(tier, cp932Path, extensions))
                return {ResolvedEntry::Kind::Warc, nullptr, {}, *warc};
        }
        if (!rawPath.empty())
        {
            if (auto warc = FindWarcByRawAtTier(tier, rawPath, extensions))
                return {ResolvedEntry::Kind::Warc, nullptr, {}, *warc};
        }
        return {};
    };

    // Active overlay roots in exact priority order (0 .. N-1), then base (kBaseTier).
    for (int tier = 0; tier < int(m_overlayFolders.size()); ++tier)
    {
        auto resolved = resolveTier(tier);
        if (resolved.Type != ResolvedEntry::Kind::None)
            return resolved;
    }
    return resolveTier(kBaseTier);
}

bool GameData::Read(const std::string& path, Bytes& data, std::initializer_list<const char*> extensions)
{
    return ReadWithEncodingFallback(path, {}, {}, data, extensions);
}

bool GameData::ReadWithEncodingFallback(const std::string& activePath, const std::string& cp932Path, const std::string& rawPath, Bytes& data,
                                        std::initializer_list<const char*> extensions)
{
    auto resolved = ResolveEntry(activePath, cp932Path, rawPath, extensions);
    switch (resolved.Type)
    {
    case ResolvedEntry::Kind::Loose:
        return Files::ReadAll(resolved.Loose->FullPath, data);
    case ResolvedEntry::Kind::Pk02:
        data = resolved.Pk02.Archive->OpenEntry(*resolved.Pk02.Entry);
        return true;
    case ResolvedEntry::Kind::Warc:
        try
        {
            data = WarcOpener::OpenEntry(*resolved.Warc.Archive, *resolved.Warc.Entry);
        }
        catch (const InvalidDataError& e)
        {
            throw InvalidDataError(activePath + " (" + resolved.Warc.Entry->Name + "): " + e.what());
        }
        return true;
    case ResolvedEntry::Kind::None:
    default:
        return false;
    }
}

std::optional<int64_t> GameData::Size(const std::string& path, std::initializer_list<const char*> extensions)
{
    return SizeWithEncodingFallback(path, {}, {}, extensions);
}

std::optional<int64_t> GameData::SizeWithEncodingFallback(const std::string& activePath, const std::string& cp932Path, const std::string& rawPath,
                                                          std::initializer_list<const char*> extensions)
{
    auto resolved = ResolveEntry(activePath, cp932Path, rawPath, extensions);
    switch (resolved.Type)
    {
    case ResolvedEntry::Kind::Loose:
        return Files::FileSize(resolved.Loose->FullPath);
    case ResolvedEntry::Kind::Pk02:
        return int64_t(resolved.Pk02.Entry->UnpackedSize);
    case ResolvedEntry::Kind::Warc:
        return int64_t(resolved.Warc.Entry->UnpackedSize);
    case ResolvedEntry::Kind::None:
    default:
        return std::nullopt;
    }
}

std::vector<std::string> GameData::Names(const std::string& extension) const
{
    std::vector<std::string> names;
    std::set<std::string> seen;
    auto push = [&](const std::string& name) {
        if (Text::EqualsIgnoreCase(Extension(name), extension) && seen.insert(Fold(name)).second)
            names.push_back(name);
    };
    for (int tier = 0; tier < int(m_overlayFolders.size()); ++tier)
    {
        for (const auto& loose : m_overlayLooseAll)
            if (loose.Tier == tier && loose.StemMatchable)
                push(loose.RelativePath);
        for (const auto& pk : m_overlays)
            if (pk.Tier == tier)
                for (const auto& e : pk.Archive->Entries)
                    push(e.Name);
        for (const auto& stem : m_stems)
            if (auto found = m_byStem.find(stem); found != m_byStem.end())
                for (const auto& c : found->second)
                    if (c.Tier == tier)
                        push(c.Entry->Name);
    }
    for (const auto& pk : m_overlays)
        if (pk.Tier == kBaseTier)
            for (const auto& e : pk.Archive->Entries)
                push(e.Name);
    for (const auto& stem : m_stems)
        if (auto found = m_byStem.find(stem); found != m_byStem.end())
            for (const auto& c : found->second)
                if (c.Tier == kBaseTier)
                    push(c.Entry->Name);
    return names;
}

std::vector<std::string> GameData::OverlayFiles(const std::string& extension) const
{
    std::vector<std::string> out;
    std::set<std::string> seen;
    auto push = [&](const std::string& name) {
        if ((extension.empty() || Text::EqualsIgnoreCase(Extension(name), extension)) && seen.insert(Fold(name)).second)
            out.push_back(name);
    };
    for (int tier = 0; tier < int(m_overlayFolders.size()); ++tier)
    {
        for (const auto& loose : m_overlayLooseAll)
            if (loose.Tier == tier && loose.StemMatchable)
                push(loose.RelativePath);
        for (const auto& pk : m_overlays)
            if (pk.Tier == tier)
                for (const auto& e : pk.Archive->Entries)
                    push(e.Name);
        for (const auto& stem : m_stems)
            if (auto found = m_byStem.find(stem); found != m_byStem.end())
                for (const auto& c : found->second)
                    if (c.Tier == tier)
                        push(c.Entry->Name);
    }
    for (const auto& pk : m_overlays)
        if (pk.Tier == kBaseTier)
            for (const auto& e : pk.Archive->Entries)
                push(e.Name);
    return out;
}

bool GameData::ReadOverlayFile(const std::string& name, Bytes& data)
{
    for (int tier = 0; tier < int(m_overlayFolders.size()); ++tier)
    {
        if (auto loose = FindOverlayLooseAtTier(tier, name, {}))
            return Files::ReadAll((*loose)->FullPath, data);
        if (auto pk = FindPk02AtTier(tier, name, {}))
        {
            data = pk->Archive->OpenEntry(*pk->Entry);
            return true;
        }
        if (auto warc = FindWarcAtTier(tier, name, {}))
        {
            data = WarcOpener::OpenEntry(*warc->Archive, *warc->Entry);
            return true;
        }
    }
    auto it = m_overlayByName.find(Fold(FileName(name)));
    if (it == m_overlayByName.end())
        return false;
    data = it->second.Archive->OpenEntry(*it->second.Entry);
    return true;
}

std::optional<int64_t> GameData::Size(const std::string& archive, const std::string& path)
{
    return SizeWithEncodingFallback(archive, path, {}, {});
}

std::optional<int64_t> GameData::SizeWithEncodingFallback(const std::string& archive, const std::string& activePath,
                                                          const std::string& cp932Path, const std::string& rawPath)
{
    auto searchByUtf8 = [&](const std::string& p) -> std::optional<int64_t> {
        if (Trim(p).empty())
            return std::nullopt;
        auto found = m_byStem.find(Fold(Stem(p)));
        if (found == m_byStem.end())
            return std::nullopt;
        std::string ext = Extension(Trim(p));
        // Candidates are inserted in overlay-tier-first order, so overlay replacement .WAR beats base .WAR.
        for (const auto& c : found->second)
            if (Text::EqualsIgnoreCase(FileName(c.Archive->File->Name()), Trim(archive))
                && (ext.empty() || Text::EqualsIgnoreCase(Extension(c.Entry->Name), ext)))
                return int64_t(c.Entry->UnpackedSize);
        return std::nullopt;
    };
    if (auto sz = searchByUtf8(activePath))
        return sz;
    if (!cp932Path.empty() && cp932Path != activePath)
        if (auto sz = searchByUtf8(cp932Path))
            return sz;
    if (!rawPath.empty() && !m_byRawStem.empty())
    {
        for (Text::Encoding enc : {Text::GetActiveEncoding(), Text::Encoding::Cp932})
        {
            std::string leaf = RawLeaf(rawPath, enc);
            if (leaf.empty())
                continue;
            auto found = m_byRawStem.find(RawStemKey(leaf));
            if (found == m_byRawStem.end())
                continue;
            std::string ext = RawExtension(leaf);
            for (const auto& c : found->second)
                if (Text::EqualsIgnoreCase(FileName(c.Archive->File->Name()), Trim(archive))
                    && (ext.empty() || Text::EqualsIgnoreCase(RawExtension(c.Entry->RawName), ext)))
                    return int64_t(c.Entry->UnpackedSize);
        }
    }
    return std::nullopt;
}

bool GameData::ExecutableCopy(std::optional<int64_t> exeSize, Bytes& data)
{
    if (m_executableSearched)
    {
        if (m_executableFound)
            data = m_executableCopy;
        return m_executableFound;
    }
    m_executableSearched = true;
    std::vector<Candidate> candidates;
    for (const auto& stem : m_stems)
        for (const auto& c : m_byStem[stem])
        {
            int64_t size = c.Entry->UnpackedSize;
            if (size >= 0x10000 && size <= 0x1000000 && (!exeSize || (size >= *exeSize / 2 && size <= *exeSize * 2)))
                candidates.push_back(c);
        }
    std::stable_sort(candidates.begin(), candidates.end(), [&](const Candidate& a, const Candidate& b) {
        auto key = [&](const Candidate& c) {
            return exeSize ? std::abs(int64_t(c.Entry->UnpackedSize) - *exeSize) : int64_t(c.Archive->Entries.size());
        };
        return key(a) < key(b);
    });
    if (candidates.size() > 64)
        candidates.resize(64);
    for (const auto& c : candidates)
    {
        Bytes bytes;
        try
        {
            bytes = WarcOpener::OpenEntry(*c.Archive, *c.Entry);
        }
        catch (const std::exception&)
        {
            continue;
        }
        if (bytes.size() > 0x40 && bytes[0] == 'M' && bytes[1] == 'Z')
        {
            int pe = int(LittleEndian::ToUInt32(&bytes[0x3C]));
            if (pe > 0 && pe <= int(bytes.size()) - 4 && std::memcmp(&bytes[size_t(pe)], "PE\0\0", 4) == 0)
            {
                m_executableCopy = bytes;
                m_executableFound = true;
                data = bytes;
                return true;
            }
        }
    }
    return false;
}

std::optional<std::string> GameData::LooseFileSingle(const std::string& path)
{
    if (Text::EqualsIgnoreCase(Trim(path), "RIO.INI"))
    {
        for (const auto& ov : m_overlayFolders)
        {
            if (auto listed = ResolveListedIn(ov, "RIO.INI", true))
                return listed;
            if (auto ini = EngineIniInFolder(ov))
                return ini;
        }
        if (auto listed = ResolveListedIn(m_folder, "RIO.INI", true))
            return listed;
        return EngineIniInFolder(m_folder);
    }
    for (const auto& ov : m_overlayFolders)
        if (auto listed = ResolveListedIn(ov, path, true))
            return listed;
    return ResolveListedIn(m_folder, path, true);
}

std::optional<std::string> GameData::LooseFile(const std::string& path)
{
    return LooseFileSingle(path);
}

std::optional<std::string> GameData::LooseFileWithFallback(const std::string& activePath, const std::string& cp932Path)
{
    if (auto found = LooseFileSingle(activePath))
        return found;
    if (!cp932Path.empty() && cp932Path != activePath)
        return LooseFileSingle(cp932Path);
    return std::nullopt;
}

std::optional<std::string> GameData::ResolveListedIn(const std::string& root, const std::string& path, bool hideRetrom)
{
    std::lock_guard lock(m_listingsLock);
    std::string current = root;
    auto parts = Parts(path);
    if (parts.empty())
        return std::nullopt;
    if (hideRetrom && Text::EqualsIgnoreCase(parts.front(), ".retrom"))
        return std::nullopt;
    for (size_t i = 0; i < parts.size(); i++)
    {
        const std::string& part = parts[i];
        if (part == "." || part == ".." || part.find(':') != std::string::npos)
            return std::nullopt;
        // A folder is listed once a session (none when it is not there)
        auto known = m_listings.find(current);
        if (known == m_listings.end())
        {
            std::optional<Listing> listing;
            if (Files::IsDirectory(current))
            {
                listing.emplace();
                for (const auto& name : Files::FileNames(current))
                    listing->Files.emplace(Fold(name), Files::Combine(current, name));
                for (const auto& name : Files::FolderNames(current))
                {
                    if (hideRetrom && current == root && Text::EqualsIgnoreCase(name, ".retrom"))
                        continue;
                    listing->Folders.emplace(Fold(name), Files::Combine(current, name));
                }
            }
            known = m_listings.emplace(current, std::move(listing)).first;
        }
        if (!known->second)
            return std::nullopt;
        const auto& listing = *known->second;
        const auto& names = i == parts.size() - 1 ? listing.Files : listing.Folders;
        auto next = names.find(Fold(part));
        if (next == names.end())
            return std::nullopt;
        current = next->second;
    }
    return std::optional<std::string>(current);
}

} // namespace openshiina::game
