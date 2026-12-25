// Unified zero-latency RTXTTHK1 external translation text hook for OpenShiina (ShiinaRio).
//
// Binary layout (RTXTTHK1):
// - Header (16 bytes):
//   - magic:   "RTXTTHK1" (8 bytes)
//   - version: uint32_t LE (== 1)
//   - flags:   uint32_t LE (bit 0 = font_priority)
// - 3 sections in order: speakers, by_id, by_text.
//   Each section starts with count: uint32_t LE (<= 2_000_000), followed by `count` pairs of
//   (key_len: uint32_t LE, key_utf8, val_len: uint32_t LE, val_utf8), each string <= 1_048_576 bytes.
//   Total payload: 28 <= size <= 64 MiB, valid UTF-8, zero trailing bytes.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "io/Binary.h"

namespace openshiina::Text {

class TextHook
{
public:
    static constexpr const char* kMagic = "RTXTTHK1";
    static constexpr uint32_t kVersion = 1;
    static constexpr uint32_t kFlagFontPriority = 1u << 0;
    static constexpr size_t kMinBytes = 28;
    static constexpr size_t kMaxBytes = 64u * 1024u * 1024u;
    static constexpr uint32_t kMaxSectionEntries = 2'000'000u;
    static constexpr uint32_t kMaxStringBytes = 1'048'576u;

    TextHook() = default;

    /// Strictly parses and validates an RTXTTHK1 binary dictionary payload.
    static std::optional<TextHook> Parse(const uint8_t* data, size_t size, std::string* errorOut = nullptr);

    /// Encodes a valid RTXTTHK1 binary payload (used by unit tests and tooling).
    static Bytes Encode(bool fontPriority,
                        const std::vector<std::pair<std::string, std::string>>& speakers,
                        const std::vector<std::pair<std::string, std::string>>& byId,
                        const std::vector<std::pair<std::string, std::string>>& byText);

    /// True if at least one speaker, by_id, or by_text mapping is present.
    bool IsActive() const { return m_active; }

    /// True if RTXTTHK1 flag bit 0 (font_priority) is set.
    bool FontPriority() const { return m_fontPriority; }

    size_t SpeakerCount() const { return m_speakers.size(); }
    size_t ByIdCount() const { return m_byId.size(); }
    size_t ByTextCount() const { return m_byText.size(); }

    /// Lookup by exact ID (or case-folded scenario ID / suffix after NUL separator).
    std::optional<std::string> ResolveById(std::string_view id) const;

    /// Resolves dialogue / choice / UI / speaker text (UTF-8) while preserving whitespace,
    /// ShiinaRio inline control codes (_H, _c, _w, _W, _r, _t!250, etc.), ruby, and speaker brackets.
    std::optional<std::string> ResolveText(std::string_view utf8, std::string_view id = {}) const;

    /// Resolves a speaker name (prioritizing `speakers` over `by_text`).
    std::optional<std::string> ResolveSpeaker(std::string_view utf8) const;

    /// Resolves a window title or dialog string (UTF-8).
    std::optional<std::string> ResolveTitle(std::string_view utf8) const;

    /// True if `utf8` was already produced by this hook (static target or runtime output).
    bool IsAlreadyTranslated(std::string_view utf8) const;

    /// Strips ShiinaRio inline ruby annotations (`$base{ruby}` -> `base`, `_t!250,a,b,ruby/` -> ``).
    /// Returns std::nullopt if no ruby annotation was present.
    static std::optional<std::string> StripShiinaRuby(std::string_view utf8);

    /// Peels leading and trailing ShiinaRio control codes and adjacent whitespace.
    struct PeeledControls
    {
        std::string_view Lead;
        std::string_view Core;
        std::string_view Trail;
    };
    static PeeledControls PeelShiinaControls(std::string_view utf8);

    /// Validates strict RFC 3629 UTF-8 (no surrogates, no overlongs, no > U+10FFFF).
    static bool IsValidUtf8(const uint8_t* data, size_t size);

private:
    std::optional<std::string> LookupDirect(std::string_view key, bool speakerFirst) const;
    std::optional<std::string> LookupWithCrlf(std::string_view key, bool speakerFirst) const;
    std::optional<std::string> LookupSpeakerBrackets(std::string_view candidate) const;
    std::optional<std::string> ResolveWhole(std::string_view text, bool speakerFirst) const;
    std::optional<std::string> ResolveCore(std::string_view core, bool speakerFirst, bool checkDirect) const;
    std::optional<std::string> ResolveWithSoftBreaks(std::string_view text, bool speakerFirst) const;
    std::optional<std::string> ResolveInlineControls(std::string_view text, bool speakerFirst) const;
    std::optional<std::string> ResolveMultiline(std::string_view text) const;
    void RecordRuntimeOutput(std::string_view text) const;

    bool m_active = false;
    bool m_fontPriority = false;
    std::unordered_map<std::string, std::string> m_speakers;
    std::unordered_map<std::string, std::string> m_byId;
    std::unordered_map<std::string, std::string> m_byIdFolded;
    std::unordered_map<std::string, std::string> m_byText;
    std::unordered_set<std::string> m_staticTranslated;
    mutable std::unordered_set<std::string> m_runtimeTranslated;
};

} // namespace openshiina::Text
