/*
 * SPDX-FileCopyrightText: 2026-2026 CSSlayer <wengxt@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 */
#ifndef _FCITX_MODULES_SPELL_SPELL_CUSTOM_DICT_FORMAT_H_
#define _FCITX_MODULES_SPELL_SPELL_CUSTOM_DICT_FORMAT_H_

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <exception>
#include <limits>
#include <string>
#include <string_view>
#include <vector>
#include "fcitx-utils/charutils.h"
#include "fcitx-utils/flags.h"
#include "fcitx-utils/utf8.h"

namespace fcitx {

inline constexpr std::string_view kSpellDictBinMagic = "FSCD0001";
inline constexpr float kSpellDictFreqCostScale = 1024.0F;
inline constexpr float kSpellNormalizedExactBonus = 6.5F;

// Non-delimiter characters stripped in Normalized keys that may still appear
// in Unfolded keys when typed explicitly by the user.
inline constexpr std::string_view kSpellFoldableChars = "'";

inline constexpr bool hasSpellFoldableChar(std::string_view text) noexcept {
    return text.find_first_of(kSpellFoldableChars) != std::string_view::npos;
}

enum class SpellWordFlag : uint8_t {
    None = 0,
    // Entry key retains foldable characters (kSpellFoldableChars); skipped
    // when user input contains none of them.
    Unfolded = 1U << 0U,
    // Entry key was produced by stripping normalized characters (e.g. spaces
    // or kSpellFoldableChars); skipped when user input explicitly contains
    // foldable characters, and receives kSpellNormalizedExactBonus on an
    // exact full-key match.
    Normalized = 1U << 1U,
    // Surface word is an inflected (non-lemma) form, e.g. plural or verb tense.
    Inflected = 1U << 2U,
};
using SpellWordFlags = Flags<SpellWordFlag>;

inline constexpr uint32_t kSpellWordOffsetBits = 20U;
inline constexpr uint32_t kSpellWordLenBits = 7U;
inline constexpr uint32_t kSpellWordFlagBits =
    32U - kSpellWordOffsetBits - kSpellWordLenBits;
static_assert(kSpellWordFlagBits == 5U);
inline constexpr uint32_t kSpellWordMaxOffset =
    (1U << kSpellWordOffsetBits) - 1U;
inline constexpr uint32_t kSpellWordMaxLen = (1U << kSpellWordLenBits) - 1U;
inline constexpr uint32_t kSpellWordMaxFlags = (1U << kSpellWordFlagBits) - 1U;

struct SpellDictHeader {
    std::array<char, 8> magic;
    uint32_t trieBytes;
    uint32_t stringPoolBytes;
    uint32_t maxKeyChars;
};
static_assert(sizeof(SpellDictHeader) == 20);

struct SpellWordRef {
    uint32_t offset;
    uint16_t len; // 0 means display word matches the RadixTrie key verbatim.
    SpellWordFlags flags;
};

inline uint32_t packSpellWordRef(uint32_t offset, uint16_t len,
                                 SpellWordFlags flags) {
    return (offset & kSpellWordMaxOffset) |
           ((static_cast<uint32_t>(len) & kSpellWordMaxLen)
            << kSpellWordOffsetBits) |
           ((static_cast<uint32_t>(flags.toInteger()) & kSpellWordMaxFlags)
            << (kSpellWordOffsetBits + kSpellWordLenBits));
}

inline SpellWordRef unpackSpellWordRef(uint32_t packed) noexcept {
    return SpellWordRef{
        .offset = packed & kSpellWordMaxOffset,
        .len = static_cast<uint16_t>((packed >> kSpellWordOffsetBits) &
                                     kSpellWordMaxLen),
        .flags = SpellWordFlags(static_cast<uint8_t>(
            (packed >> (kSpellWordOffsetBits + kSpellWordLenBits)) &
            kSpellWordMaxFlags)),
    };
}

// Invert the dict's logistic-like frequency compression ceff ~= 65535*f/(f+K)
// via logit: log2((65535 - ceff) / ceff) = -log2(f) + const.
// Adding 16 shifts the highest frequency (ceff = 65534) to 0.0 bits, with rare
// words around ~24 bits.
inline float ceffToFreqCost(uint16_t ceff) {
    constexpr uint16_t kMaxCeff = 65535;
    const uint16_t clamped = std::clamp<uint16_t>(ceff, 1, kMaxCeff - 1);
    return std::log2(static_cast<float>(kMaxCeff - clamped) /
                     static_cast<float>(clamped)) +
           16.0F;
}

inline uint16_t encodeFreqCost(float freqCost) {
    const float scaled =
        std::clamp(freqCost * kSpellDictFreqCostScale, 0.0F,
                   static_cast<float>(std::numeric_limits<uint16_t>::max()));
    return static_cast<uint16_t>(std::lround(scaled));
}

inline float decodeFreqCost(uint16_t encoded) noexcept {
    return static_cast<float>(encoded) / kSpellDictFreqCostScale;
}

inline std::string foldLowerUtf8(std::string_view text,
                                 std::vector<uint32_t> *codepoints = nullptr) {
    if (codepoints != nullptr) {
        codepoints->clear();
    }
    if (text.empty()) {
        return {};
    }
    std::string folded;
    folded.reserve(text.size());
    try {
        const auto range = utf8::MakeUTF8CharRange(text);
        for (auto iter = range.begin(); iter != range.end(); ++iter) {
            const uint32_t c = *iter;
            if (c == 0) {
                break;
            }
            if (c < 0x80U) {
                const char lower = charutils::tolower(static_cast<char>(c));
                if (codepoints != nullptr) {
                    codepoints->push_back(static_cast<uint8_t>(lower));
                }
                folded.push_back(lower);
            } else {
                if (codepoints != nullptr) {
                    codepoints->push_back(c);
                }
                folded.append(iter.view());
            }
        }
    } catch (const std::exception &) {
        if (codepoints != nullptr) {
            codepoints->clear();
        }
        return {};
    }
    return folded;
}

} // namespace fcitx

#endif // _FCITX_MODULES_SPELL_SPELL_CUSTOM_DICT_FORMAT_H_
