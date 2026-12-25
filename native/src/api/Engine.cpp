// The C API of include/openshiina.h over the core: a game started as the players start it
// (GameSetup), with a host of the library's own behind the interpreter (EngineHost: the game's
// files, its saves in a folder, the input the player's window messages gave, the clock of each
// frame, the core's sound mixer, GDI's text and shapes on Windows), and the player's callbacks for
// what only it can do (the window's title, message boxes, the mouse pointer).
#define OPENSHIINA_BUILDING
#include "openshiina.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <string>

#include "archives/FormatManager.h"
#include "archives/PeSchemeRecovery.h"
#include "audio/ScnMixer.h"
#include "audio/ScnMusic.h"
#include "audio/ScnSound.h"
#include "game/GameData.h"
#include "game/GameSetup.h"
#include "game/SchemeDetector.h"
#include "platform/Files.h"
#include "scripting/ParallelRows.h"
#include "scripting/ScnVm.h"
#include "text/Text.h"
#include "text/TextHook.h"

#ifdef _WIN32
#include "platform/GdiFonts.h"
#include "platform/GdiShapes.h"
#else
#include "platform/DibShapes.h"
#endif

using namespace openshiina;
using namespace openshiina::scripting;

namespace {

std::string Utf8(const std::string& raw) { return Text::ToUtf8(raw); }

std::string Cp932Utf8(const std::string& raw)
{
    return Text::GetActiveEncoding() == Text::Encoding::Cp932 ? std::string() : Text::Cp932ToUtf8(raw);
}

Text::Encoding DetectGameEncoding(game::GameData& data)
{
    Text::Encoding hint = Text::Encoding::Auto;
    std::vector<std::string> scanFolders = data.OverlayFolders();
    scanFolders.push_back(data.Folder());
    for (const std::string& folder : scanFolders)
    {
        if (hint != Text::Encoding::Auto)
            break;
        for (const auto& name : Files::FileNames(folder))
        {
            std::string folded = Text::FoldCase(name);
            if (folded.size() > 10 && folded.compare(folded.size() - 10, 10, ".LE.CONFIG") == 0)
            {
                Bytes b;
                if (Files::ReadAll(Files::Combine(folder, name), b))
                {
                    std::string s(reinterpret_cast<const char*>(b.data()), b.size());
                    if (s.find("950") != std::string::npos || s.find("zh-TW") != std::string::npos || s.find("zh-HK") != std::string::npos)
                        hint = Text::Encoding::Big5;
                    else if (s.find("936") != std::string::npos || s.find("zh-CN") != std::string::npos)
                        hint = Text::Encoding::Gbk;
                    else if (s.find("932") != std::string::npos || s.find("ja-JP") != std::string::npos)
                        hint = Text::Encoding::Cp932;
                }
            }
            else if (folded == "SYS.INI")
            {
                Bytes b;
                if (Files::ReadAll(Files::Combine(folder, name), b))
                {
                    std::string s(reinterpret_cast<const char*>(b.data()), b.size());
                    if (s.find("-GB5") != std::string::npos || s.find("Big5") != std::string::npos || s.find("BIG5") != std::string::npos)
                        hint = Text::Encoding::Big5;
                }
            }
        }
    }

    // Check RIO.INI header bytes ([椎名里緒 / [椎名里绪 in Shift-JIS, Big5, GBK)
    if (hint == Text::Encoding::Auto)
    {
        if (auto ini = data.LooseFile("RIO.INI"))
        {
            Bytes b;
            if (Files::ReadAll(*ini, b))
            {
                std::string_view sv(reinterpret_cast<const char*>(b.data()), std::min<size_t>(b.size(), 256));
                if (sv.find("\x92\xC5\x96\xBC\x97\xA2\x8F\x8F") != std::string_view::npos)
                    hint = Text::Encoding::Cp932;
                else if (sv.find("\xB4\xD5\xA6\x57") != std::string_view::npos)
                    hint = Text::Encoding::Big5;
                else if (sv.find("\xD7\xB5\xC3\xFB") != std::string_view::npos)
                    hint = Text::Encoding::Gbk;
            }
        }
    }

    // Sample up to 24 KiB of scenario .TXT files (preferring PK02 overlay .TXT files when present).
    std::vector<Bytes> buffers;
    std::vector<std::string_view> samples;
    size_t sampledBytes = 0;
    auto sampleFile = [&](const std::string& name, bool fromOverlay) {
        if (sampledBytes >= 24576 || buffers.size() >= 8)
            return;
        Bytes b;
        bool ok = fromOverlay ? data.ReadOverlayFile(name, b) : data.Read(name, b);
        if (!ok || b.empty())
            return;
        size_t take = std::min<size_t>(b.size(), std::min<size_t>(4096, 24576 - sampledBytes));
        b.resize(take);
        buffers.push_back(std::move(b));
        samples.emplace_back(reinterpret_cast<const char*>(buffers.back().data()), buffers.back().size());
        sampledBytes += take;
    };

    auto ovTxts = data.OverlayFiles(".TXT");
    if (!ovTxts.empty())
    {
        for (const auto& name : ovTxts)
            sampleFile(name, true);
    }
    else
    {
        for (const auto& name : data.Names(".TXT"))
            sampleFile(name, false);
    }

    return Text::DetectEncodingFromSamples(samples, hint);
}

std::string Slashes(std::string name)
{
    for (char& c : name)
        if (c == '/')
            c = '\\';
    return name;
}

/// Music in test mode, as scnrun's: nothing decoded, every stream playing until it is closed.
class TestMusic final : public IScnMusic
{
public:
    int Open(const Bytes&) override { return m_next++; }
    void Close(int) override {}
    void Play(int, bool) override {}
    void Stop(int) override {}
    void Pause(int) override {}
    void Resume(int) override {}
    void SetVolume(int, int) override {}
    bool IsPlaying(int) override { return true; }

private:
    int m_next = 1;
};

/// The player's fonts behind the font callbacks (os_callbacks.font_*): the scripts' GDI calls passed
/// on as they come, the gaiji of a translation sent again whenever there are more of them.
class CallbackFonts final : public IScnFonts
{
public:
    explicit CallbackFonts(const os_callbacks& callbacks) : m_callbacks(callbacks) {}

    /// The callbacks give every font call this needs.
    static bool Complete(const os_callbacks& c)
    {
        return c.font_create && c.font_delete && c.font_extent && c.font_ascent && c.font_glyph;
    }

    int CreateFont(const ScnFontRequest& r) override
    {
        std::string face = Utf8(r.Face);
        os_font_request request{r.Height, r.Width, r.Escapement, r.Orientation, r.Weight, r.Italic, r.Underline, r.StrikeOut, r.CharSet,
                                r.Quality, r.PitchAndFamily, face.c_str()};
        return m_callbacks.font_create(m_callbacks.user, &request);
    }

    void DeleteFont(int font) override { m_callbacks.font_delete(m_callbacks.user, font); }

    std::pair<int, int> TextExtent(int font, const uint8_t* text, size_t length) override
    {
        SendGaiji();
        int32_t width = 0, height = 0;
        m_callbacks.font_extent(m_callbacks.user, font, text, int32_t(length), &width, &height);
        return {width, height};
    }

    int Ascent(int font) override { return m_callbacks.font_ascent(m_callbacks.user, font); }

    ScnGlyph Glyph(int font, int code) override
    {
        SendGaiji();
        os_glyph metrics{};
        ScnGlyph glyph;
        int32_t size = m_callbacks.font_glyph(m_callbacks.user, font, code, &metrics, glyph.Bits.data(), int32_t(glyph.Bits.size()));
        if (size > int32_t(glyph.Bits.size()))
        {
            glyph.Bits.assign(size_t(size), 0);
            size = m_callbacks.font_glyph(m_callbacks.user, font, code, &metrics, glyph.Bits.data(), size);
        }
        glyph.Bits.resize(size_t(std::max(size, 0)));
        glyph.BlackBoxX = metrics.black_box_x;
        glyph.BlackBoxY = metrics.black_box_y;
        glyph.OriginX = metrics.origin_x;
        glyph.OriginY = metrics.origin_y;
        glyph.CellIncX = int16_t(metrics.cell_inc_x);
        glyph.CellIncY = int16_t(metrics.cell_inc_y);
        glyph.Pitch = metrics.pitch;
        return glyph;
    }

    int AddMemoryFonts(const uint8_t* data, size_t length) override
    {
        return m_callbacks.font_add_memory ? m_callbacks.font_add_memory(m_callbacks.user, data, int32_t(length)) : 0;
    }

    std::vector<std::string> FixedPitchJapaneseFaces() override
    {
        if (!m_callbacks.font_faces)
            return {Text::Utf8ToCp932("ＭＳ ゴシック")};
        int32_t count = m_callbacks.font_faces(m_callbacks.user, nullptr, 0);
        if (count <= 0)
            return {};
        std::vector<uint8_t> buffer(size_t(count) * 32, 0);
        int32_t got = std::min(count, m_callbacks.font_faces(m_callbacks.user, buffer.data(), count));
        std::vector<std::string> faces;
        faces.reserve(size_t(std::max(got, 0)));
        for (int32_t k = 0; k < got; k++)
        {
            const char* name = reinterpret_cast<const char*>(buffer.data() + size_t(k) * 32);
            size_t len = 0;
            while (len < 31 && name[len] != '\0')
                len++;
            if (len > 0)
                faces.emplace_back(name, len);
        }
        return faces;
    }

private:
    // (the map only grows as a translation's scenarios are read)
    void SendGaiji()
    {
        if (!m_callbacks.font_gaiji || Gaiji == nullptr || Gaiji->size() == m_gaijiSent)
            return;
        std::vector<int32_t> codes;
        std::vector<const char*> texts;
        for (const auto& [code, text] : *Gaiji)
        {
            codes.push_back(code);
            texts.push_back(text.c_str());
        }
        m_callbacks.font_gaiji(m_callbacks.user, int32_t(codes.size()), codes.data(), texts.data());
        m_gaijiSent = Gaiji->size();
    }

    os_callbacks m_callbacks;
    size_t m_gaijiSent = 0;
};

class EngineHost final : public IScnHost
{
public:
    EngineHost(game::GameData& data, std::string saves, const os_callbacks& callbacks)
        : m_data(data), m_saves(std::move(saves)), m_callbacks(callbacks), m_sound(m_mixer), m_music(m_mixer)
    {
        if (CallbackFonts::Complete(callbacks))
            m_playerFonts = std::make_unique<CallbackFonts>(callbacks);
    }

    /// The clock of the frame being run (os_frame's).
    uint32_t Clock = 0;
    /// Test mode (os_set "test"): no sound buffers, music never decoded.
    bool Test = false;

    // The input as the player's window messages gave it
    bool Keys[256] = {};
    int Buttons = 0;
    int MouseX = 0, MouseY = 0;
    bool InFront = true;

    audio::ScnMixer& Mixer() { return m_mixer; }

    void Log(const std::string& line)
    {
        if (m_callbacks.log)
            m_callbacks.log(m_callbacks.user, line.c_str());
    }

    bool ReadFile(const std::string& name, Bytes& data) override
    {
        std::string active = Slashes(Utf8(name));
        std::string cp932 = Cp932Utf8(name);
        if (!cp932.empty())
            cp932 = Slashes(std::move(cp932));
        return m_data.ReadWithEncodingFallback(active, cp932, name, data);
    }
    std::optional<int64_t> ArchiveFileSize(const std::string& name) override
    {
        std::string active = Slashes(Utf8(name));
        std::string cp932 = Cp932Utf8(name);
        if (!cp932.empty())
            cp932 = Slashes(std::move(cp932));
        return m_data.SizeWithEncodingFallback(active, cp932, name);
    }
    std::optional<int64_t> ArchiveFileSize(const std::string& archive, const std::string& name) override
    {
        std::string active = Slashes(Utf8(name));
        std::string cp932 = Cp932Utf8(name);
        if (!cp932.empty())
            cp932 = Slashes(std::move(cp932));
        if (auto sz = m_data.SizeWithEncodingFallback(Utf8(archive), active, cp932, name))
            return sz;
        std::string arcCp932 = Cp932Utf8(archive);
        if (!arcCp932.empty())
            return m_data.SizeWithEncodingFallback(arcCp932, active, cp932, name);
        return std::nullopt;
    }
    std::vector<std::string> ArchiveFileNames(const std::string& extension) override
    {
        std::vector<std::string> names;
        for (const auto& name : m_data.Names(extension))
            names.push_back(Text::Utf8ToCp932(name));
        return names;
    }
    bool MountArchive(const std::string& archive, bool mounted) override
    {
        if (m_data.Mount(Utf8(archive), mounted))
            return true;
        std::string arcCp932 = Cp932Utf8(archive);
        return !arcCp932.empty() && m_data.Mount(arcCp932, mounted);
    }
    bool ExecutableCopy(const std::string& name, Bytes& data) override { return m_data.ExecutableCopy(LooseFileSize(name), data); }

    bool ReadLooseFile(const std::string& name, Bytes& data) override
    {
        if (auto other = Translated(name))
            return !other->empty() && Files::ReadAll(*other, data);
        auto path = m_data.LooseFileWithFallback(Utf8(name), Cp932Utf8(name));
        return path && Files::ReadAll(*path, data);
    }

    std::unique_ptr<ArcView> OpenLooseView(const std::string& name) override
    {
        if (auto other = Translated(name))
        {
            if (other->empty() || !Files::IsFile(*other))
                return nullptr;
            try { return std::make_unique<ArcView>(*other); } catch (...) { return nullptr; }
        }
        auto path = m_data.LooseFileWithFallback(Utf8(name), Cp932Utf8(name));
        if (!path || !Files::IsFile(*path))
            return nullptr;
        try { return std::make_unique<ArcView>(*path); } catch (...) { return nullptr; }
    }

    // The size from the file system: the install checks ask for the archives' (gigabytes)
    std::optional<int64_t> LooseFileSize(const std::string& name) override
    {
        if (auto other = Translated(name))
        {
            if (other->empty())
                return std::nullopt;
            return Files::FileSize(*other);
        }
        Bytes bytes;
        if (Text::EqualsIgnoreCase(Utf8(name), "RIO.INI"))
            return ReadLooseFile(name, bytes) ? std::optional<int64_t>(int64_t(bytes.size())) : std::nullopt;
        auto path = m_data.LooseFileWithFallback(Utf8(name), Cp932Utf8(name));
        if (!path)
            return std::nullopt;
        return Files::FileSize(*path);
    }

    uint32_t Milliseconds() override { return Clock; }

    void SetTitle(const std::string& title) override
    {
        if (!m_callbacks.set_title)
            return;
        std::string utf8;
        if (Text::GetActiveEncoding() != Text::Encoding::Cp932
            && Text::DetectEncodingFromSamples({title}, Text::Encoding::Auto) == Text::Encoding::Cp932)
            utf8 = Text::Cp932ToUtf8(title);
        else
            utf8 = Utf8(title);
        if (TextHook && TextHook->IsActive())
            if (auto translated = TextHook->ResolveTitle(utf8))
                utf8 = std::move(*translated);
        m_callbacks.set_title(m_callbacks.user, utf8.c_str());
    }

    void SetFullScreen(bool fullScreen) override
    {
        if (m_callbacks.set_full_screen)
            m_callbacks.set_full_screen(m_callbacks.user, fullScreen ? 1 : 0);
    }

    std::string SaveFolder() override { return m_saves; }
    bool ReadSaveFile(const std::string& name, Bytes& data) override
    {
        std::string p = SavePath(name);
        return !p.empty() && Files::ReadAll(p, data);
    }

    void WriteSaveFile(const std::string& name, const Bytes& bytes) override
    {
        std::string p = SavePath(name);
        if (p.empty())
            return;
        Files::WriteAll(p, bytes.data(), bytes.size());
        if (m_callbacks.on_save_write)
            m_callbacks.on_save_write(m_callbacks.user, Files::FileName(Utf8(name)).c_str(), 1, int32_t(bytes.size()));
    }

    void DeleteSaveFile(const std::string& name) override
    {
        std::string p = SavePath(name);
        if (p.empty())
            return;
        Files::Remove(p);
        if (m_callbacks.on_save_write)
            m_callbacks.on_save_write(m_callbacks.user, Files::FileName(Utf8(name)).c_str(), 2, 0);
    }

    bool MoveSaveFile(const std::string& from, const std::string& to) override
    {
        std::string source = SavePath(from), target = SavePath(to);
        if (source.empty() || target.empty() || !Files::IsFile(source) || Files::IsFile(target))
            return false;
        bool ok = Files::Rename(source, target);
        if (ok && m_callbacks.on_save_write)
            m_callbacks.on_save_write(m_callbacks.user, Files::FileName(Utf8(to)).c_str(), 3, 0);
        return ok;
    }

    int MessageBox(const std::string& text, const std::string& caption, int type) override
    {
        std::string utf8Text = Utf8(text);
        std::string utf8Caption = Utf8(caption);
        if (TextHook && TextHook->IsActive())
        {
            if (auto translated = TextHook->ResolveText(utf8Text))
                utf8Text = std::move(*translated);
            if (auto translated = TextHook->ResolveTitle(utf8Caption))
                utf8Caption = std::move(*translated);
        }
        Log(std::format("[message box {}] {}", type, utf8Text));
        if (m_callbacks.message_box)
            return m_callbacks.message_box(m_callbacks.user, utf8Text.c_str(), utf8Caption.c_str(), type);
        return (type & 0xF) == 4 || (type & 0xF) == 3 ? 6 : 1;    // yes / OK
    }

    std::optional<std::string> EditBox(const std::string& initialText, int x, int y, int w, int h) override
    {
        if (!m_callbacks.edit_box)
            return std::nullopt;
        char buf[1024] = {};
        if (m_callbacks.edit_box(m_callbacks.user, Utf8(initialText).c_str(), x, y, w, h, buf, int32_t(sizeof(buf))) != 0)
            return Text::FromUtf8(buf);
        return std::nullopt;
    }

    // The player's fonts when it gives them; else GDI's on Windows, none elsewhere
#ifdef _WIN32
    IScnFonts* Fonts() override { return m_playerFonts ? static_cast<IScnFonts*>(m_playerFonts.get()) : &m_fonts; }
#else
    IScnFonts* Fonts() override { return m_playerFonts.get(); }
#endif
    IScnShapes* Shapes() override { return &m_shapes; }
    IScnSound* Sound() override { return Test ? nullptr : &m_sound; }
    IScnMusic* Music() override { return Test ? static_cast<IScnMusic*>(&m_testMusic) : &m_music; }
    void PauseSound(bool paused) override { m_mixer.Paused = paused; }

    bool KeyDown(int key) override { return key >= 0 && key < 256 && Keys[key]; }
    int MouseButtons() override { return Buttons; }
    bool Active() override { return InFront; }
    std::pair<int, int> MousePosition() override { return {MouseX, MouseY}; }

    void SetMousePosition(int x, int y) override
    {
        MouseX = x;
        MouseY = y;
        if (m_callbacks.set_mouse)
            m_callbacks.set_mouse(m_callbacks.user, x, y);
    }

    void ShowPointer(bool shown) override
    {
        if (m_callbacks.show_pointer)
            m_callbacks.show_pointer(m_callbacks.user, shown ? 1 : 0);
    }

    /// os_set "translation": empty for the game folder's own translation folder, "none" for the game as
    /// it shipped, or a folder to read the translation from (a shared one the player downloaded).
    std::string Translation;

    /// Optional external RTXTTHK1 text translation hook.
    std::shared_ptr<const Text::TextHook> TextHook;

private:
    std::string SavePath(const std::string& name)
    {
        std::string leaf = Files::FileName(Utf8(name));
        if (leaf.empty() || leaf == "." || leaf == ".." || leaf.find(':') != std::string::npos)
            return {};
        for (unsigned char ch : leaf)
            if (ch < 0x20)
                return {};
        return Files::Combine(m_saves, leaf);
    }

    /// A file of the game folder's translation folder as Translation has it: none when it is not one of
    /// those or Translation is empty, an empty path when there is none to read.
    std::optional<std::string> Translated(const std::string& name) const
    {
        if (Translation.empty())
            return std::nullopt;
        std::string utf8 = Utf8(name);
        constexpr std::string_view prefix = "translation";
        if (utf8.size() <= prefix.size() + 1 || !Text::EqualsIgnoreCase(utf8.substr(0, prefix.size()), prefix)
            || (utf8[prefix.size()] != '\\' && utf8[prefix.size()] != '/'))
            return std::nullopt;
        if (Translation == "none")
            return std::string();
        std::string rest = utf8.substr(prefix.size() + 1);
        for (char& c : rest)
            if (c == '\\')
                c = '/';
        return Files::Combine(Translation, rest);
    }

    game::GameData& m_data;
    std::string m_saves;
    os_callbacks m_callbacks;
    std::unique_ptr<CallbackFonts> m_playerFonts;
#ifdef _WIN32
    platform::GdiFonts m_fonts;
    platform::GdiShapes m_shapes;
#else
    platform::DibShapes m_shapes;
#endif
    audio::ScnMixer m_mixer;
    audio::ScnSound m_sound;
    audio::ScnMusic m_music;
    TestMusic m_testMusic;
};

// The engines alive: the routines' thread pool goes with the last one. The formats' tables
// (Formats.Json) are the process's: read again only when no engine uses them
std::mutex s_engines;
int s_engineCount = 0;
std::string s_formatsFolder;

void CopyText(const std::string& text, char* buffer, int32_t size)
{
    if (!buffer || size <= 0)
        return;
    size_t n = std::min(text.size(), size_t(size - 1));
    std::memcpy(buffer, text.data(), n);
    buffer[n] = 0;
}

} // namespace

struct os_engine
{
    // (destroyed in the reverse order: the interpreter before its host, the host before the files)
    std::unique_ptr<game::GameData> Data;
    game::GameSetup Setup;
    std::unique_ptr<EngineHost> Host;
    std::unique_ptr<ScnVm> Vm;
    std::string Error;
    Text::Encoding ResolvedEncoding = Text::Encoding::Cp932;
    bool Failed = false;
    bool Started = false;
};

extern "C" {

int32_t os_version(void) { return OS_VERSION; }

os_engine* os_create(int32_t version, const os_callbacks* callbacks, const char* data_folder, const char* game_folder,
                     const char* saves_root, char* error, int32_t error_size)
{
    return os_create_ex(version, callbacks, data_folder, game_folder, saves_root, nullptr, 0, error, error_size);
}

os_engine* os_create_ex(int32_t version, const os_callbacks* callbacks, const char* data_folder, const char* game_folder,
                        const char* saves_root, const char* const* overlay_roots, int32_t overlay_count,
                        char* error, int32_t error_size)
{
    try
    {
        if (version != OS_VERSION)
            throw std::runtime_error(std::format("This engine library is version {}, the player was built for {}.", OS_VERSION, version));
        if (!data_folder || !game_folder || !saves_root)
            throw std::runtime_error("The data, game and saves folders are needed.");
        if (overlay_count < 0 || (overlay_count > 0 && !overlay_roots))
            throw std::runtime_error("Invalid overlay roots argument.");
        std::vector<std::string> rawOverlayRoots;
        rawOverlayRoots.reserve(size_t(overlay_count));
        for (int32_t i = 0; i < overlay_count; ++i)
        {
            if (!overlay_roots[i])
                throw std::runtime_error("Null overlay root entry.");
            rawOverlayRoots.emplace_back(overlay_roots[i]);
        }
        std::vector<std::string> normalizedOverlays = game::GameData::NormalizeOverlayRoots(rawOverlayRoots);

        os_callbacks copied{};
        if (callbacks)
            std::memcpy(&copied, callbacks, std::min(sizeof copied, size_t(std::max(0, callbacks->size))));
        copied.size = sizeof copied;

        {
            std::lock_guard lock(s_engines);
            if (!archives::FormatManager::Instance() || (s_engineCount == 0 && s_formatsFolder != data_folder))
            {
                archives::FormatManager::SetInstance(std::make_unique<archives::FormatManager>(Files::Combine(data_folder, "Formats.Json")));
                s_formatsFolder = data_folder;
            }
        }
        auto archive = game::GameData::FindArchive(game_folder);
        auto scheme = archive ? archives::FormatManager::Instance()->SchemeForArchive(*archive) : nullptr;
        // Validate any FormatManager match against actual archive decryption: localized/recompiled builds
        // can reuse an upstream executable name with a different key, HelperKey, or ExtraCrypt.
        if (scheme && !archives::PeSchemeRecovery::ValidateScheme(game_folder, scheme))
            scheme = nullptr;
        // Generic PE scheme recovery (.riox + key/image/HelperKey/YPK1 ExtraCrypt extraction).
        if (!scheme)
            scheme = archives::PeSchemeRecovery::FromFolder(game_folder);
        // Fallback: try every known scheme in Formats.Json against sampled archive entries.
        if (!scheme)
            for (const auto& candidate : game::SchemeDetector::Detect(game_folder))
            {
                scheme = archives::FormatManager::Instance()->GetScheme(candidate.Name);
                if (scheme)
                    break;
            }
        if (!scheme)
            throw std::runtime_error("The game was not recognised.");

        auto engine = std::make_unique<os_engine>();
        engine->Data = game::GameData::Open(game_folder, scheme, normalizedOverlays);
        engine->ResolvedEncoding = DetectGameEncoding(*engine->Data);
        Text::SetActiveEncoding(engine->ResolvedEncoding);
        engine->Setup = game::GameSetup::Read(*engine->Data, saves_root);
        engine->Host = std::make_unique<EngineHost>(*engine->Data, engine->Setup.SaveFolder, copied);
        engine->Vm = engine->Setup.CreateVm(*engine->Host, data_folder);
#ifdef __EMSCRIPTEN__
        engine->Vm->LoadInBackground = false;
        engine->Vm->ReadAhead = false;
#endif
        EngineHost* host = engine->Host.get();
        engine->Vm->ScriptErrorPassed = [host](const std::string& message) { host->Log("[script error passed] " + message); };
        std::lock_guard lock(s_engines);
        s_engineCount++;
        return engine.release();
    }
    catch (const std::exception& e)
    {
        CopyText(e.what(), error, error_size);
    }
    catch (...)
    {
        CopyText("The game could not start.", error, error_size);
    }
    return nullptr;
}

void os_destroy(os_engine* engine)
{
    if (!engine)
        return;
    try
    {
        delete engine;
    }
    catch (...)
    {
    }
    std::lock_guard lock(s_engines);
    if (--s_engineCount == 0)
        scripting::ParallelRows::Shutdown();
}

int32_t os_frame(os_engine* engine, uint32_t milliseconds)
{
    if (!engine || engine->Failed)
        return OS_ERROR;
    ScnVm& vm = *engine->Vm;
    try
    {
        engine->Host->Clock = milliseconds;
        engine->Started = true;
        return vm.RunFrame() ? OS_RUNNING : OS_ENDED;
    }
    catch (const ScnException& e)
    {
        engine->Error = std::format("{}\n  at {}, opcode {:04X}", e.what(), vm.DescribeAddress(e.Address), e.Op);
    }
    catch (const std::exception& e)
    {
        engine->Error = e.what();
    }
    catch (...)
    {
        engine->Error = "Unknown error.";
    }
    engine->Failed = true;
    return OS_ERROR;
}

int32_t os_message(os_engine* engine, uint32_t message, intptr_t wparam, intptr_t lparam)
{
    if (!engine || engine->Failed)
        return 1;
    EngineHost& host = *engine->Host;
    ScnVm& vm = *engine->Vm;
    int w = int(wparam), l = int(lparam);
    try
    {
        switch (message)
        {
        case ScnMessage::Close:
            return vm.CloseWindow() ? 1 : 0;
        case ScnMessage::ActivateApp:
            host.InFront = w != 0;
            vm.Notify(w != 0 ? ScnEvent::Activate : ScnEvent::Deactivate);
            return 1;
        case ScnMessage::SysKeyDown:
            // Alt+Enter: the scripts' full screen switch, as the C# players send it (ScnEvent)
            if ((w & 0xFF) == 0x0D && (l & (1 << 29)) != 0)
            {
                vm.Notify(ScnEvent::ToggleFullScreen);
                return 1;
            }
            [[fallthrough]];
        case ScnMessage::KeyDown:
        case ScnMessage::KeyUp:
        case 0x0105:    // WM_SYSKEYUP
            host.Keys[w & 0xFF] = message == ScnMessage::KeyDown || message == ScnMessage::SysKeyDown;
            break;
        case 0x0200:    // WM_MOUSEMOVE
        case ScnMessage::LButtonDown:
        case ScnMessage::LButtonUp:
        case ScnMessage::LButtonDoubleClick:
        case ScnMessage::RButtonDown:
        case ScnMessage::RButtonUp:
        case ScnMessage::MButtonDown:
        case ScnMessage::MButtonUp:
            host.MouseX = int16_t(l & 0xFFFF);
            host.MouseY = int16_t(l >> 16);
            if (message == ScnMessage::LButtonDown || message == ScnMessage::LButtonDoubleClick)
                host.Buttons |= 1;
            else if (message == ScnMessage::RButtonDown)
                host.Buttons |= 2;
            else if (message == ScnMessage::MButtonDown)
                host.Buttons |= 4;
            else if (message == ScnMessage::LButtonUp)
                host.Buttons &= ~1;
            else if (message == ScnMessage::RButtonUp)
                host.Buttons &= ~2;
            else if (message == ScnMessage::MButtonUp)
                host.Buttons &= ~4;
            break;
        default:
            break;
        }
        // (the mouse's moves only move it: the C# players pass the scripts its buttons and wheel)
        if (message != 0x0200)
            vm.WindowMessage(int(message), w, l);
    }
    catch (const ScnException& e)
    {
        engine->Error = std::format("{}\n  at {}, opcode {:04X}", e.what(), vm.DescribeAddress(e.Address), e.Op);
        engine->Failed = true;
    }
    catch (const std::exception& e)
    {
        engine->Error = e.what();
        engine->Failed = true;
    }
    return 1;
}

const uint8_t* os_picture(os_engine* engine, int32_t* width, int32_t* height, int32_t* stride, os_area* changed)
{
    if (!engine)
        return nullptr;
    try
    {
        ScnVm& vm = *engine->Vm;
        const Bytes& window = vm.Window();
        if (width)
            *width = vm.ScreenWidth;
        if (height)
            *height = vm.ScreenHeight;
        if (stride)
            *stride = vm.ScreenWidth * 3;
        if (changed)
        {
            ScreenArea area = vm.TakeChangedArea();
            *changed = {area.L, area.T, area.R, area.B};
        }
        return window.data();
    }
    catch (...)
    {
        return nullptr;
    }
}

void os_mix(os_engine* engine, float* samples, int32_t frames)
{
    if (!samples || frames <= 0)
        return;
    if (!engine)
    {
        std::fill(samples, samples + size_t(frames) * 2, 0.0f);
        return;
    }
    engine->Host->Mixer().Read(samples, frames);
}

int32_t os_set(os_engine* engine, const char* setting, const char* value)
{
    if (!engine || !setting || !value)
        return 0;
    std::string name = setting;
    bool on = std::strcmp(value, "1") == 0;
    if (name == "test" && !engine->Started)
    {
        engine->Host->Test = on;
        if (on)
            engine->Vm->LoadInBackground = false;
        return 1;
    }
    if (name == "background_load" && !engine->Started)
    {
        engine->Vm->LoadInBackground = on;
        return 1;
    }
    if (name == "translation" && !engine->Started)
    {
        engine->Host->Translation = value;
        return 1;
    }
    if (name == "read_ahead" && !engine->Started)
    {
        engine->Vm->ReadAhead = on;
        return 1;
    }
    if (name == "text_encoding")
    {
        Text::Encoding enc = Text::ParseEncoding(value);
        if (enc == Text::Encoding::Auto)
            enc = DetectGameEncoding(*engine->Data);
        engine->ResolvedEncoding = enc;
        Text::SetActiveEncoding(enc);
        return 1;
    }
    return 0;
}

int32_t os_report(os_engine* engine, const char* what, char* buffer, int32_t size)
{
    if (!engine || !what)
        return -1;
    std::string name = what, text;
    if (name == "error")
        text = engine->Error;
    else if (name == "game")
        text = engine->Setup.Game;
    else if (name == "engine")
        text = engine->Setup.Version;
    else if (name == "text_encoding")
        text = Text::EncodingName(engine->ResolvedEncoding);
    else
        return -1;
    CopyText(text, buffer, size);
    return int32_t(text.size());
}

int32_t os_gameplay_epoch(os_engine* engine)
{
    if (!engine || !engine->Vm)
        return 0;
    return engine->Vm->GameplayTextEpoch;
}

const uint8_t* os_save_thumbnail(os_engine* engine, int32_t* width, int32_t* height, int32_t* epoch)
{
    if (!engine || !engine->Vm || engine->Vm->SaveThumbRgba.empty())
    {
        if (width) *width = 0;
        if (height) *height = 0;
        if (epoch) *epoch = 0;
        return nullptr;
    }
    if (width) *width = engine->Vm->SaveThumbWidth;
    if (height) *height = engine->Vm->SaveThumbHeight;
    if (epoch) *epoch = engine->Vm->SaveThumbEpoch;
    return engine->Vm->SaveThumbRgba.data();
}

int32_t os_set_text_hook(os_engine* engine, const uint8_t* data, int32_t size, char* error, int32_t error_size)
{
    if (!engine || !engine->Vm || !engine->Host)
    {
        CopyText("Invalid engine handle.", error, error_size);
        return 0;
    }
    if (!data || size == 0)
    {
        engine->Host->TextHook.reset();
        engine->Vm->SetTextHook(nullptr);
        return 1;
    }
    if (size < 0)
    {
        CopyText("RTXTTHK1 payload size is negative.", error, error_size);
        return 0;
    }
    std::string parseError;
    auto parsed = Text::TextHook::Parse(data, static_cast<size_t>(size), &parseError);
    if (!parsed)
    {
        CopyText(parseError.empty() ? "Invalid RTXTTHK1 payload." : parseError, error, error_size);
        return 0;
    }
    auto shared = std::make_shared<Text::TextHook>(std::move(*parsed));
    engine->Host->TextHook = shared;
    engine->Vm->SetTextHook(std::move(shared));
    return 1;
}

} // extern "C"
