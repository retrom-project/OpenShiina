// Emscripten WebAssembly entry point for Retrom's openshiina-host-v1 core.
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <miniz.h>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <emscripten/emscripten.h>
#if defined(__wasm_simd128__)
#include <wasm_simd128.h>
#endif

#include "WebFonts.h"
#include "game/GameData.h"
#include "io/Binary.h"
#include "openshiina.h"
#include "platform/Files.h"
#include "scripting/ScnVm.h"
#include "text/Text.h"
#include "text/TextHook.h"

namespace openshiina::web {

struct EmbeddedDataRecord
{
    const char* Path;
    size_t Offset;
    size_t CompressedSize;
    size_t RawSize;
};

extern const uint8_t kEmbeddedDataBlob[];
extern const EmbeddedDataRecord kEmbeddedDataRecords[];
extern const size_t kEmbeddedDataCount;

} // namespace openshiina::web

// Synchronous JS host callbacks inside worker.mjs (all bounded <= 256 KiB for reads).
EM_JS(uint32_t, js_read_game_range, (int32_t fileId, double offset, uint8_t* dst, uint32_t count), {
    const host = globalThis.__openshiinaHost;
    if (!host || typeof host.readRange !== "function") return 0;
    return host.readRange(fileId, offset, dst, count) >>> 0;
});

EM_JS(void, js_on_title, (const char* titlePtr), {
    const host = globalThis.__openshiinaHost;
    if (host && typeof host.onTitle === "function") {
        host.onTitle(UTF8ToString(titlePtr));
    }
});

EM_JS(void, js_on_show_pointer, (int32_t shown), {
    const host = globalThis.__openshiinaHost;
    if (host && typeof host.onShowPointer === "function") {
        host.onShowPointer(shown !== 0);
    }
});

EM_JS(int32_t, js_on_message_box, (const char* textPtr, const char* captionPtr, int32_t type), {
    const host = globalThis.__openshiinaHost;
    if (host && typeof host.messageBox === "function") {
        return host.messageBox(UTF8ToString(textPtr), UTF8ToString(captionPtr), type) | 0;
    }
    return ((type & 0xF) === 4 || (type & 0xF) === 3) ? 6 : 1;
});

EM_JS(int32_t, js_on_edit_box, (const char* initialPtr, int32_t x, int32_t y, int32_t w, int32_t h, char* outPtr, int32_t outSize), {
    const host = globalThis.__openshiinaHost;
    if (!host || typeof host.editBox !== "function") return 0;
    const res = host.editBox(UTF8ToString(initialPtr), x, y, w, h);
    if (typeof res !== "string") return 0;
    stringToUTF8(res, outPtr, outSize);
    return 1;
});

EM_JS(void, js_on_save_event, (const char* namePtr, int32_t kind, int32_t byteSize), {
    const host = globalThis.__openshiinaHost;
    if (host && typeof host.onSaveEvent === "function") {
        host.onSaveEvent(UTF8ToString(namePtr), kind | 0, byteSize | 0);
    }
});

namespace {

using namespace openshiina;
using namespace openshiina::web;

std::string NormalizePath(const std::string& p)
{
    std::string r = p;
    for (char& c : r)
        if (c == '\\')
            c = '/';
    while (r.size() > 1 && r.back() == '/')
        r.pop_back();
    return r;
}

std::string LowerAscii(std::string s)
{
    for (char& c : s)
        if (c >= 'A' && c <= 'Z')
            c = char(c + 32);
    return s;
}

/// Extracts flat lowercase save key (e.g. "/saves/GameTitle/foo.sav" -> "foo.sav").
std::string SaveLeafKey(const std::string& normPath)
{
    // Expected "/saves/<scheme>/<leaf>" or "/saves/<leaf>"
    if (normPath.rfind("/saves/", 0) != 0)
        return {};
    std::string rest = normPath.substr(7);
    size_t slash = rest.rfind('/');
    std::string leaf = (slash == std::string::npos) ? rest : rest.substr(slash + 1);
    if (leaf.empty() || leaf == "." || leaf == ".." || leaf.find(':') != std::string::npos)
        return {};
    for (unsigned char ch : leaf)
        if (ch < 0x20)
            return {};
    return LowerAscii(leaf);
}

class WasmVirtualFs final : public Files::VirtualFs
{
public:
    struct GameEntry
    {
        int32_t FileId = -1;
        int64_t Size = 0;
    };

    struct SaveEntry
    {
        Bytes Data;
        uint32_t Version = 0;
    };

    WasmVirtualFs() { Reset(); }

    void Reset()
    {
        m_gameFiles.clear();
        m_gameDirs.clear();
        m_gameDirs.insert("/game");
        m_overlayRoots.clear();
        m_overlayPrefixesLower.clear();
        m_saveFiles.clear();
        m_saveOrder.clear();
        m_nextFileId = 0;
        m_nextSaveVersion = 1;
    }

    bool AddOverlayRoot(const std::string& rawRoot)
    {
        try
        {
            auto normalized = game::GameData::NormalizeOverlayRoots({rawRoot});
            if (normalized.empty())
                return false;
            std::string root = normalized.front();
            std::string prefixLower = "/game/" + LowerAscii(root);
            if (std::find(m_overlayPrefixesLower.begin(), m_overlayPrefixesLower.end(), prefixLower) == m_overlayPrefixesLower.end())
            {
                m_overlayRoots.push_back(std::move(root));
                m_overlayPrefixesLower.push_back(std::move(prefixLower));
            }
            return true;
        }
        catch (const std::exception&)
        {
            return false;
        }
    }

    const std::vector<std::string>& OverlayRoots() const { return m_overlayRoots; }

    int32_t AddGameFile(const std::string& relPath, int64_t sizeBytes)
    {
        int32_t id = m_nextFileId++;
        std::string rel = NormalizePath(relPath);
        while (!rel.empty() && rel.front() == '/')
            rel.erase(rel.begin());
        if (rel.empty())
            return -1;
        std::string full = "/game/" + rel;
        m_gameFiles[full] = GameEntry{id, sizeBytes};
        size_t slash = full.find('/', 1);
        while ((slash = full.find('/', slash + 1)) != std::string::npos)
            m_gameDirs.insert(full.substr(0, slash));
        return id;
    }

    void SetSaveFile(const std::string& relPath, const uint8_t* data, size_t size)
    {
        std::string key = LowerAscii(NormalizePath(relPath));
        size_t slash = key.rfind('/');
        if (slash != std::string::npos)
            key = key.substr(slash + 1);
        if (key.empty() || key == "." || key == ".." || key.find(':') != std::string::npos)
            return;
        auto& entry = m_saveFiles[key];
        entry.Data.assign(data, data + size);
        entry.Version = m_nextSaveVersion++;
        RebuildSaveOrder();
    }

    const std::vector<std::string>& SaveOrder() const { return m_saveOrder; }

    const SaveEntry* GetSaveEntry(const std::string& key) const
    {
        auto it = m_saveFiles.find(key);
        return it == m_saveFiles.end() ? nullptr : &it->second;
    }

    bool IsDirectory(const std::string& path) override
    {
        std::string n = NormalizePath(path);
        if (n == "/data" || n == "/data/ScnOps")
            return true;
        if (n == "/saves")
            return true;
        if (n.rfind("/saves/", 0) == 0)
        {
            // "/saves/<scheme>" has 1 slash after "/saves" -> directory.
            // "/saves/<scheme>/<file>" -> not directory.
            std::string rest = n.substr(7);
            if (rest.find('/') == std::string::npos)
                return m_saveFiles.find(LowerAscii(rest)) == m_saveFiles.end();
            return false;
        }
        if (!IsVisibleGamePath(n))
            return false;
        return FindGameDir(n) != nullptr;
    }

    bool IsFile(const std::string& path) override
    {
        std::string n = NormalizePath(path);
        if (n.rfind("/data/", 0) == 0)
            return FindEmbedded(n) != nullptr;
        if (n.rfind("/saves/", 0) == 0)
        {
            std::string key = SaveLeafKey(n);
            return !key.empty() && m_saveFiles.find(key) != m_saveFiles.end();
        }
        if (!IsVisibleGamePath(n))
            return false;
        return FindGameFile(n) != nullptr;
    }

    std::optional<int64_t> FileSize(const std::string& path) override
    {
        std::string n = NormalizePath(path);
        if (n.rfind("/data/", 0) == 0)
        {
            if (const auto* rec = FindEmbedded(n))
                return static_cast<int64_t>(rec->RawSize);
            return std::nullopt;
        }
        if (n.rfind("/saves/", 0) == 0)
        {
            std::string key = SaveLeafKey(n);
            auto it = m_saveFiles.find(key);
            return it == m_saveFiles.end() ? std::nullopt : std::optional<int64_t>(int64_t(it->second.Data.size()));
        }
        if (!IsVisibleGamePath(n))
            return std::nullopt;
        const GameEntry* entry = FindGameFile(n);
        return entry ? std::optional<int64_t>(entry->Size) : std::nullopt;
    }

    std::vector<std::string> FileNames(const std::string& folder) override
    {
        std::string n = NormalizePath(folder);
        std::vector<std::string> out;
        if (n == "/data")
        {
            out.push_back("Formats.Json");
            return out;
        }
        if (n == "/data/ScnOps")
        {
            const std::string pre = "/data/ScnOps/";
            for (size_t i = 0; i < kEmbeddedDataCount; ++i)
            {
                std::string p = kEmbeddedDataRecords[i].Path;
                if (p.rfind(pre, 0) == 0)
                    out.push_back(p.substr(pre.size()));
            }
            return out;
        }
        if (n == "/saves" || n.rfind("/saves/", 0) == 0)
        {
            for (const auto& [k, _] : m_saveFiles)
                out.push_back(k);
            return out;
        }
        if (!IsVisibleGamePath(n))
            return out;
        const std::string* canon = FindGameDir(n);
        if (!canon)
            return out;
        std::string prefix = *canon + "/";
        for (const auto& [k, _] : m_gameFiles)
            if (k.rfind(prefix, 0) == 0 && k.find('/', prefix.size()) == std::string::npos && IsVisibleGamePath(k))
                out.push_back(k.substr(prefix.size()));
        return out;
    }

    std::vector<std::string> FolderNames(const std::string& folder) override
    {
        std::string n = NormalizePath(folder);
        std::vector<std::string> out;
        if (n == "/data")
        {
            out.push_back("ScnOps");
            return out;
        }
        if (!IsVisibleGamePath(n))
            return out;
        const std::string* canon = FindGameDir(n);
        if (!canon)
            return out;
        std::string prefix = *canon + "/";
        for (const auto& d : m_gameDirs)
        {
            if (d.rfind(prefix, 0) == 0 && d.find('/', prefix.size()) == std::string::npos)
            {
                std::string name = d.substr(prefix.size());
                // Base "/game" discovery must NEVER expose ".retrom".
                if (*canon == "/game" && LowerAscii(name) == ".retrom")
                    continue;
                if (!IsVisibleGamePath(d))
                    continue;
                out.push_back(std::move(name));
            }
        }
        return out;
    }

    uint32_t ReadAt(const std::string& path, int64_t offset, uint8_t* dst, uint32_t count) override
    {
        if (count == 0 || offset < 0)
            return 0;
        std::string n = NormalizePath(path);
        if (n.rfind("/data/", 0) == 0)
        {
            const Bytes* data = LoadEmbedded(n);
            if (!data || offset >= int64_t(data->size()))
                return 0;
            uint32_t avail = static_cast<uint32_t>(std::min<int64_t>(count, int64_t(data->size()) - offset));
            std::memcpy(dst, data->data() + offset, avail);
            return avail;
        }
        if (n.rfind("/saves/", 0) == 0)
        {
            std::string key = SaveLeafKey(n);
            auto it = m_saveFiles.find(key);
            if (it == m_saveFiles.end() || offset >= int64_t(it->second.Data.size()))
                return 0;
            uint32_t avail = static_cast<uint32_t>(std::min<int64_t>(count, int64_t(it->second.Data.size()) - offset));
            std::memcpy(dst, it->second.Data.data() + offset, avail);
            return avail;
        }
        if (!IsVisibleGamePath(n))
            return 0;
        const GameEntry* entry = FindGameFile(n);
        if (!entry || offset >= entry->Size)
            return 0;
        uint32_t avail = static_cast<uint32_t>(std::min<int64_t>(count, entry->Size - offset));
        uint32_t done = 0;
        while (done < avail)
        {
            uint32_t chunk = std::min<uint32_t>(avail - done, 4194304u);
            uint32_t got = js_read_game_range(entry->FileId, static_cast<double>(offset + done), dst + done, chunk);
            done += got;
            if (got < chunk)
                break;
        }
        return done;
    }

    bool WriteAll(const std::string& path, const uint8_t* data, size_t size) override
    {
        std::string n = NormalizePath(path);
        if (n.rfind("/saves/", 0) != 0)
            return false;
        std::string key = SaveLeafKey(n);
        if (key.empty())
            return false;
        auto& entry = m_saveFiles[key];
        entry.Data.assign(data, data + size);
        entry.Version = m_nextSaveVersion++;
        RebuildSaveOrder();
        return true;
    }

    bool Remove(const std::string& path) override
    {
        std::string n = NormalizePath(path);
        if (n.rfind("/saves/", 0) != 0)
            return false;
        std::string key = SaveLeafKey(n);
        bool erased = m_saveFiles.erase(key) > 0;
        if (erased)
            RebuildSaveOrder();
        return erased;
    }

    bool Rename(const std::string& from, const std::string& to) override
    {
        std::string nf = NormalizePath(from), nt = NormalizePath(to);
        if (nf.rfind("/saves/", 0) != 0 || nt.rfind("/saves/", 0) != 0)
            return false;
        std::string kf = SaveLeafKey(nf), kt = SaveLeafKey(nt);
        auto it = m_saveFiles.find(kf);
        if (it == m_saveFiles.end() || kt.empty())
            return false;
        m_saveFiles[kt] = std::move(it->second);
        m_saveFiles[kt].Version = m_nextSaveVersion++;
        m_saveFiles.erase(it);
        RebuildSaveOrder();
        return true;
    }

    bool CreateDirectories(const std::string&) override { return true; }

private:
    bool IsRetromGamePath(const std::string& normPath) const
    {
        if (normPath.rfind("/game/", 0) != 0)
            return false;
        std::string lower = LowerAscii(normPath);
        return lower == "/game/.retrom" || lower.rfind("/game/.retrom/", 0) == 0;
    }

    bool IsInActiveOverlay(const std::string& normPath) const
    {
        if (m_overlayPrefixesLower.empty())
            return false;
        std::string lower = LowerAscii(normPath);
        for (const auto& prefix : m_overlayPrefixesLower)
        {
            if (lower == prefix || (lower.size() > prefix.size() && lower.rfind(prefix, 0) == 0 && lower[prefix.size()] == '/'))
                return true;
        }
        return false;
    }

    bool IsVisibleGamePath(const std::string& normPath) const
    {
        return !IsRetromGamePath(normPath) || IsInActiveOverlay(normPath);
    }

    const std::string* FindGameDir(const std::string& normPath) const
    {
        if (auto it = m_gameDirs.find(normPath); it != m_gameDirs.end())
            return &*it;
        std::string lower = LowerAscii(normPath);
        for (const auto& d : m_gameDirs)
            if (LowerAscii(d) == lower)
                return &d;
        return nullptr;
    }

    const GameEntry* FindGameFile(const std::string& normPath) const
    {
        if (auto it = m_gameFiles.find(normPath); it != m_gameFiles.end())
            return &it->second;
        std::string lower = LowerAscii(normPath);
        for (const auto& [k, v] : m_gameFiles)
            if (LowerAscii(k) == lower)
                return &v;
        return nullptr;
    }

    const EmbeddedDataRecord* FindEmbedded(const std::string& normPath) const
    {
        for (size_t i = 0; i < kEmbeddedDataCount; ++i)
            if (Text::EqualsIgnoreCase(kEmbeddedDataRecords[i].Path, normPath))
                return &kEmbeddedDataRecords[i];
        return nullptr;
    }

    const Bytes* LoadEmbedded(const std::string& normPath)
    {
        std::string key = Text::FoldCase(normPath);
        auto it = m_dataCache.find(key);
        if (it != m_dataCache.end())
            return &it->second;
        const auto* rec = FindEmbedded(normPath);
        if (!rec)
            return nullptr;
        Bytes raw(rec->RawSize);
        mz_ulong dstLen = static_cast<mz_ulong>(raw.size());
        int rc = mz_uncompress(raw.data(), &dstLen, kEmbeddedDataBlob + rec->Offset, static_cast<mz_ulong>(rec->CompressedSize));
        if (rc != MZ_OK)
            return nullptr;
        raw.resize(dstLen);
        return &m_dataCache.emplace(std::move(key), std::move(raw)).first->second;
    }

    void RebuildSaveOrder()
    {
        m_saveOrder.clear();
        m_saveOrder.reserve(m_saveFiles.size());
        for (const auto& [k, _] : m_saveFiles)
            m_saveOrder.push_back(k);
    }

    std::map<std::string, GameEntry> m_gameFiles;
    std::set<std::string> m_gameDirs;
    std::vector<std::string> m_overlayRoots;
    std::vector<std::string> m_overlayPrefixesLower;
    std::map<std::string, SaveEntry> m_saveFiles;
    std::vector<std::string> m_saveOrder;
    std::map<std::string, Bytes> m_dataCache;
    int32_t m_nextFileId = 0;
    uint32_t m_nextSaveVersion = 1;
};

WasmVirtualFs g_vfs;
std::unique_ptr<WebFonts> g_fonts;
os_engine* g_engine = nullptr;
Bytes g_textHookBytes;
bool g_textHookFontPriority = false;
std::string g_lastError;
std::string g_reportScratch;
Bytes g_rgbaFrame;
int32_t g_width = 0;
int32_t g_height = 0;
bool g_firstFrame = true;

} // namespace

extern "C" {

EMSCRIPTEN_KEEPALIVE void osi_vfs_reset()
{
    if (g_engine)
    {
        os_destroy(g_engine);
        g_engine = nullptr;
    }
    g_fonts.reset();
    g_textHookBytes.clear();
    g_textHookFontPriority = false;
    g_vfs.Reset();
    Files::SetVirtualFs(&g_vfs);
    g_firstFrame = true;
}

EMSCRIPTEN_KEEPALIVE int32_t osi_text_hook_abi() { return 1; }

EMSCRIPTEN_KEEPALIVE void osi_text_hook_clear()
{
    g_textHookBytes.clear();
    g_textHookFontPriority = false;
    if (g_fonts)
        g_fonts->SetFontPriority(false);
    if (g_engine)
        os_set_text_hook(g_engine, nullptr, 0, nullptr, 0);
}

EMSCRIPTEN_KEEPALIVE int32_t osi_text_hook_load(const uint8_t* data, int32_t size)
{
    if (!data || size == 0)
    {
        osi_text_hook_clear();
        return 1;
    }
    if (size < 0)
    {
        g_lastError = "RTXTTHK1 payload size is negative.";
        return 0;
    }
    std::string parseError;
    auto parsed = Text::TextHook::Parse(data, static_cast<size_t>(size), &parseError);
    if (!parsed)
    {
        g_lastError = parseError.empty() ? "RTXTTHK1 payload invalid." : parseError;
        return 0;
    }
    g_textHookBytes.assign(data, data + size);
    g_textHookFontPriority = parsed->FontPriority();
    if (!g_fonts)
        g_fonts = std::make_unique<WebFonts>();
    g_fonts->SetFontPriority(g_textHookFontPriority);
    if (g_engine)
    {
        char err[512] = {};
        if (!os_set_text_hook(g_engine, g_textHookBytes.data(), int32_t(g_textHookBytes.size()), err, sizeof(err)))
        {
            g_lastError = err[0] ? err : "RTXTTHK1 install failed.";
            return 0;
        }
    }
    g_lastError.clear();
    return 1;
}

EMSCRIPTEN_KEEPALIVE int32_t osi_text_hook_font_priority()
{
    return g_textHookFontPriority ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE int32_t osi_vfs_add_overlay_root(const char* relPrefix)
{
    if (!relPrefix)
        return 0;
    return g_vfs.AddOverlayRoot(relPrefix) ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE int32_t osi_vfs_is_file(const char* path)
{
    return (path && g_vfs.IsFile(path)) ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE int32_t osi_vfs_is_dir(const char* path)
{
    return (path && g_vfs.IsDirectory(path)) ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE int32_t osi_vfs_add_game_file(const char* relPath, double sizeBytes)
{
    if (!relPath)
        return -1;
    return g_vfs.AddGameFile(relPath, static_cast<int64_t>(sizeBytes));
}

EMSCRIPTEN_KEEPALIVE void osi_vfs_set_save_file(const char* relPath, const uint8_t* data, int32_t size)
{
    if (!relPath || !data || size < 0)
        return;
    g_vfs.SetSaveFile(relPath, data, static_cast<size_t>(size));
}

EMSCRIPTEN_KEEPALIVE int32_t osi_font_load(const uint8_t* data, int32_t size)
{
    if (!g_fonts)
        g_fonts = std::make_unique<WebFonts>();
    g_fonts->SetFontPriority(g_textHookFontPriority);
    return g_fonts->LoadSystemFont(data, static_cast<size_t>(std::max(0, size))) ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE int32_t osi_font_load_overlay(const uint8_t* data, int32_t size)
{
    if (!g_fonts)
        g_fonts = std::make_unique<WebFonts>();
    g_fonts->SetFontPriority(g_textHookFontPriority);
    return g_fonts->LoadOverlayFont(data, static_cast<size_t>(std::max(0, size))) ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE int32_t osi_font_add_memory(const uint8_t* data, int32_t size)
{
    if (!g_fonts)
        g_fonts = std::make_unique<WebFonts>();
    g_fonts->SetFontPriority(g_textHookFontPriority);
    return g_fonts->AddMemoryFonts(data, std::max(0, size));
}

EMSCRIPTEN_KEEPALIVE void osi_font_set_priority(int32_t enabled)
{
    g_textHookFontPriority = enabled != 0;
    if (!g_fonts)
        g_fonts = std::make_unique<WebFonts>();
    g_fonts->SetFontPriority(g_textHookFontPriority);
}

EMSCRIPTEN_KEEPALIVE int32_t osi_font_probe_char(uint32_t codepoint, int32_t sizePx)
{
    if (!g_fonts)
        return 0;
    return static_cast<int32_t>(g_fonts->ProbeChar(codepoint, sizePx));
}

EMSCRIPTEN_KEEPALIVE int32_t osi_font_probe_char_for_family(const char* family, uint32_t codepoint, int32_t sizePx)
{
    if (!g_fonts)
        return 0;
    return static_cast<int32_t>(g_fonts->ProbeChar(codepoint, sizePx, family));
}

EMSCRIPTEN_KEEPALIVE int32_t osi_font_probe_advance_for_family(const char* family, uint32_t codepoint, int32_t sizePx)
{
    if (!g_fonts)
        return 0;
    return g_fonts->ProbeCharAdvance(codepoint, sizePx, family);
}

EMSCRIPTEN_KEEPALIVE int32_t osi_font_family_covers_sc(const char* family)
{
    if (!g_fonts)
        return 0;
    return g_fonts->FamilyCoversSc(family) ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE double osi_font_system_weight()
{
    if (!g_fonts)
        return 0.0;
    return static_cast<double>(g_fonts->SystemFontWeight());
}

EMSCRIPTEN_KEEPALIVE int32_t osi_create(const char* textEncoding)
{
    if (g_engine)
    {
        os_destroy(g_engine);
        g_engine = nullptr;
    }
    Files::SetVirtualFs(&g_vfs);
    if (!g_fonts)
        g_fonts = std::make_unique<WebFonts>();

    os_callbacks cb{};
    cb.size = sizeof(cb);
    cb.user = g_fonts.get();
    cb.set_title = [](void*, const char* title) { js_on_title(title ? title : ""); };
    cb.show_pointer = [](void*, int32_t shown) { js_on_show_pointer(shown); };
    cb.message_box = [](void*, const char* text, const char* caption, int32_t type) -> int32_t {
        return js_on_message_box(text ? text : "", caption ? caption : "", type);
    };
    cb.edit_box = [](void*, const char* init, int32_t x, int32_t y, int32_t w, int32_t h, char* out, int32_t outSize) -> int32_t {
        return js_on_edit_box(init ? init : "", x, y, w, h, out, outSize);
    };
    cb.on_save_write = [](void*, const char* name, int32_t kind, int32_t byteSize) {
        js_on_save_event(name ? name : "", kind, byteSize);
    };
    cb.font_create = [](void* u, const os_font_request* r) -> int32_t {
        return r ? static_cast<WebFonts*>(u)->CreateFont(*r) : 0;
    };
    cb.font_delete = [](void* u, int32_t f) { static_cast<WebFonts*>(u)->DeleteFont(f); };
    cb.font_extent = [](void* u, int32_t f, const uint8_t* t, int32_t l, int32_t* w, int32_t* h) {
        int32_t ww = 0, hh = 0;
        static_cast<WebFonts*>(u)->TextExtent(f, t, l, ww, hh);
        if (w) *w = ww;
        if (h) *h = hh;
    };
    cb.font_ascent = [](void* u, int32_t f) -> int32_t { return static_cast<WebFonts*>(u)->Ascent(f); };
    cb.font_glyph = [](void* u, int32_t f, int32_t code, os_glyph* g, uint8_t* bits, int32_t bitsSize) -> int32_t {
        return g ? static_cast<WebFonts*>(u)->Glyph(f, code, *g, bits, bitsSize) : 0;
    };
    cb.font_add_memory = [](void* u, const uint8_t* data, int32_t size) -> int32_t {
        return static_cast<WebFonts*>(u)->AddMemoryFonts(data, size);
    };
    cb.font_gaiji = [](void* u, int32_t count, const int32_t* codes, const char* const* texts) {
        static_cast<WebFonts*>(u)->SetGaiji(count, codes, texts);
    };
    cb.font_faces = [](void* u, uint8_t* buf, int32_t maxCount) -> int32_t {
        return static_cast<WebFonts*>(u)->FixedPitchFaces(buf, maxCount);
    };

    char err[1024] = {};
    const auto& overlayRoots = g_vfs.OverlayRoots();
    std::vector<const char*> overlayPtrs;
    overlayPtrs.reserve(overlayRoots.size());
    for (const auto& root : overlayRoots)
        overlayPtrs.push_back(root.c_str());
    g_engine = os_create_ex(OS_VERSION, &cb, "/data", "/game", "/saves",
                            overlayPtrs.empty() ? nullptr : overlayPtrs.data(), int32_t(overlayPtrs.size()),
                            err, sizeof(err));
    if (!g_engine)
    {
        g_lastError = err[0] ? err : "Failed to initialize OpenShiina engine.";
        return 0;
    }
    if (textEncoding && textEncoding[0] && std::strcmp(textEncoding, "auto") != 0)
    {
        os_set(g_engine, "text_encoding", textEncoding);
        g_fonts->ClearGlyphCache();
    }
    if (!g_textHookBytes.empty())
    {
        char hookErr[512] = {};
        if (!os_set_text_hook(g_engine, g_textHookBytes.data(), int32_t(g_textHookBytes.size()), hookErr, sizeof(hookErr)))
        {
            os_destroy(g_engine);
            g_engine = nullptr;
            g_lastError = hookErr[0] ? hookErr : "Failed to install RTXTTHK1 text hook.";
            return 0;
        }
        g_fonts->SetFontPriority(g_textHookFontPriority);
    }

    int32_t stride = 0;
    os_picture(g_engine, &g_width, &g_height, &stride, nullptr);
    g_rgbaFrame.assign(size_t(std::max(0, g_width)) * size_t(std::max(0, g_height)) * 4u, 0);
    g_firstFrame = true;
    g_lastError.clear();
    return 1;
}

EMSCRIPTEN_KEEPALIVE void osi_destroy()
{
    if (g_engine)
    {
        os_destroy(g_engine);
        g_engine = nullptr;
    }
    g_rgbaFrame.clear();
    g_width = 0;
    g_height = 0;
}

EMSCRIPTEN_KEEPALIVE int32_t osi_width() { return g_width; }
EMSCRIPTEN_KEEPALIVE int32_t osi_height() { return g_height; }

EMSCRIPTEN_KEEPALIVE int32_t osi_frame(uint32_t milliseconds)
{
    if (!g_engine)
        return OS_ERROR;
    int32_t r = os_frame(g_engine, milliseconds);
    if (r == OS_ERROR)
    {
        char err[1024] = {};
        os_report(g_engine, "error", err, sizeof(err));
        g_lastError = err;
    }
    return r;
}

EMSCRIPTEN_KEEPALIVE int32_t osi_message(uint32_t message, int32_t wparam, int32_t lparam)
{
    if (!g_engine)
        return 1;
    return os_message(g_engine, message, static_cast<intptr_t>(wparam), static_cast<intptr_t>(lparam));
}

/// Updates internal RGBA buffer from engine BGR picture. Writes [L, T, R, B] to rectOut (4 int32s).
/// Returns 1 if changed, 0 if unchanged.
EMSCRIPTEN_KEEPALIVE int32_t osi_picture_rgba(int32_t* rectOut, int32_t forceFull)
{
    if (!g_engine)
        return 0;
    int32_t w = 0, h = 0, stride = 0;
    os_area changed{};
    const uint8_t* bgr = os_picture(g_engine, &w, &h, &stride, &changed);
    if (!bgr || w <= 0 || h <= 0)
        return 0;

    if (w != g_width || h != g_height || g_rgbaFrame.size() != size_t(w) * size_t(h) * 4u)
    {
        g_width = w;
        g_height = h;
        g_rgbaFrame.assign(size_t(w) * size_t(h) * 4u, 0);
        g_firstFrame = true;
    }

    int32_t l = (g_firstFrame || forceFull) ? 0 : std::clamp(changed.left, 0, w);
    int32_t t = (g_firstFrame || forceFull) ? 0 : std::clamp(changed.top, 0, h);
    int32_t r = (g_firstFrame || forceFull) ? w : std::clamp(changed.right, 0, w);
    int32_t b = (g_firstFrame || forceFull) ? h : std::clamp(changed.bottom, 0, h);
    g_firstFrame = false;

    if (r <= l || b <= t)
    {
        if (rectOut) { rectOut[0] = rectOut[1] = rectOut[2] = rectOut[3] = 0; }
        return 0;
    }

    for (int32_t y = t; y < b; ++y)
    {
        const uint8_t* src = bgr + size_t(y) * size_t(stride) + size_t(l) * 3u;
        uint8_t* dst = g_rgbaFrame.data() + (size_t(y) * size_t(w) + size_t(l)) * 4u;
        int32_t x = l;
#if defined(__wasm_simd128__)
        const v128_t kOpaque = wasm_u8x16_const_splat(255);
        for (; x + 6 <= r; x += 4, src += 12, dst += 16)
        {
            v128_t v = wasm_v128_load(src);
            v128_t rgba = wasm_i8x16_shuffle(v, kOpaque, 2, 1, 0, 16, 5, 4, 3, 16, 8, 7, 6, 16, 11, 10, 9, 16);
            wasm_v128_store(dst, rgba);
        }
#endif
        for (; x < r; ++x, src += 3, dst += 4)
        {
            dst[0] = src[2]; // R
            dst[1] = src[1]; // G
            dst[2] = src[0]; // B
            dst[3] = 255;    // A
        }
    }

    if (rectOut)
    {
        rectOut[0] = l;
        rectOut[1] = t;
        rectOut[2] = r;
        rectOut[3] = b;
    }
    return 1;
}

EMSCRIPTEN_KEEPALIVE const uint8_t* osi_rgba_ptr()
{
    return g_rgbaFrame.empty() ? nullptr : g_rgbaFrame.data();
}

EMSCRIPTEN_KEEPALIVE int32_t osi_gameplay_epoch()
{
    return g_engine ? os_gameplay_epoch(g_engine) : 0;
}

EMSCRIPTEN_KEEPALIVE int32_t osi_save_thumb_epoch()
{
    int32_t w = 0, h = 0, epoch = 0;
    if (!g_engine || !os_save_thumbnail(g_engine, &w, &h, &epoch))
        return 0;
    return epoch;
}

EMSCRIPTEN_KEEPALIVE int32_t osi_save_thumb_width()
{
    int32_t w = 0, h = 0, epoch = 0;
    if (!g_engine || !os_save_thumbnail(g_engine, &w, &h, &epoch))
        return 0;
    return w;
}

EMSCRIPTEN_KEEPALIVE int32_t osi_save_thumb_height()
{
    int32_t w = 0, h = 0, epoch = 0;
    if (!g_engine || !os_save_thumbnail(g_engine, &w, &h, &epoch))
        return 0;
    return h;
}

EMSCRIPTEN_KEEPALIVE const uint8_t* osi_save_thumb_rgba_ptr()
{
    int32_t w = 0, h = 0, epoch = 0;
    return g_engine ? os_save_thumbnail(g_engine, &w, &h, &epoch) : nullptr;
}

EMSCRIPTEN_KEEPALIVE void osi_mix(float* samples, int32_t frames)
{
    os_mix(g_engine, samples, frames);
}

EMSCRIPTEN_KEEPALIVE const char* osi_last_error() { return g_lastError.c_str(); }

EMSCRIPTEN_KEEPALIVE const char* osi_report(const char* what)
{
    if (!g_engine || !what)
        return "";
    int32_t need = os_report(g_engine, what, nullptr, 0);
    if (need < 0)
        return "";
    g_reportScratch.assign(size_t(need), '\0');
    if (need > 0)
        os_report(g_engine, what, g_reportScratch.data(), need + 1);
    return g_reportScratch.c_str();
}

EMSCRIPTEN_KEEPALIVE int32_t osi_save_count()
{
    return int32_t(g_vfs.SaveOrder().size());
}

EMSCRIPTEN_KEEPALIVE const char* osi_save_path(int32_t idx)
{
    const auto& order = g_vfs.SaveOrder();
    if (idx < 0 || size_t(idx) >= order.size())
        return "";
    return order[size_t(idx)].c_str();
}

EMSCRIPTEN_KEEPALIVE int32_t osi_save_size(int32_t idx)
{
    const auto& order = g_vfs.SaveOrder();
    if (idx < 0 || size_t(idx) >= order.size())
        return 0;
    const auto* e = g_vfs.GetSaveEntry(order[size_t(idx)]);
    return e ? int32_t(e->Data.size()) : 0;
}

EMSCRIPTEN_KEEPALIVE const uint8_t* osi_save_data(int32_t idx)
{
    const auto& order = g_vfs.SaveOrder();
    if (idx < 0 || size_t(idx) >= order.size())
        return nullptr;
    const auto* e = g_vfs.GetSaveEntry(order[size_t(idx)]);
    return (e && !e->Data.empty()) ? e->Data.data() : nullptr;
}

EMSCRIPTEN_KEEPALIVE uint32_t osi_save_version(int32_t idx)
{
    const auto& order = g_vfs.SaveOrder();
    if (idx < 0 || size_t(idx) >= order.size())
        return 0;
    const auto* e = g_vfs.GetSaveEntry(order[size_t(idx)]);
    return e ? e->Version : 0;
}

EMSCRIPTEN_KEEPALIVE const char* osi_check_vector_lanes()
{
    g_reportScratch = openshiina::scripting::ScnVm::CheckVectorLanes();
    return g_reportScratch.c_str();
}

} // extern "C"
