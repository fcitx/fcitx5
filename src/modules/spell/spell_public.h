/*
 * SPDX-FileCopyrightText: 2016-2016 CSSlayer <wengxt@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 */
#ifndef _FCITX_MODULES_SPELL_SPELL_PUBLIC_H_
#define _FCITX_MODULES_SPELL_SPELL_PUBLIC_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>
#include <fcitx-utils/flags.h>
#include <fcitx/addoninstance.h>

namespace fcitx {
enum class SpellProvider { Presage, Custom, Enchant, Default = -1 };

/**
 * Options controlling spell hint candidate matching and ranking.
 *
 * Note: Individual options require support from the active spell backend (and,
 * where applicable, dictionary metadata); backends without support ignore
 * unsupported options.
 *
 * @since 5.1.26
 */
enum class SpellHintOption : uint32_t {
    None = 0,
    /// Deprioritize inflected surface forms (e.g. plurals) on non-exact
    /// matches.
    NoInflection = 1U << 0U,
    /// Disable fuzzy (edit-distance) matching.
    NoFuzzy = 1U << 1U,
    /// Disable prefix completion.
    NoPrefix = 1U << 2U,
    /// Restrict results to exact and prefix matches (disable fuzzy matching).
    ExactOrPrefix = NoFuzzy,
    /// Restrict results to exact matches only (disable prefix completion and
    /// fuzzy matching).
    ExactOnly = NoFuzzy | NoPrefix,
};
using SpellHintOptions = Flags<SpellHintOption>;
} // namespace fcitx

FCITX_ADDON_DECLARE_FUNCTION(Spell, checkDict,
                             bool(const std::string &language));
FCITX_ADDON_DECLARE_FUNCTION(Spell, addWord,
                             void(const std::string &language,
                                  const std::string &word));
FCITX_ADDON_DECLARE_FUNCTION(
    Spell, hint,
    std::vector<std::string>(const std::string &language,
                             const std::string &word, size_t limit));
FCITX_ADDON_DECLARE_FUNCTION(
    Spell, hintWithProvider,
    std::vector<std::string>(const std::string &language,
                             fcitx::SpellProvider provider,
                             const std::string &word, size_t limit));
FCITX_ADDON_DECLARE_FUNCTION(Spell, hintForDisplay,
                             std::vector<std::pair<std::string, std::string>>(
                                 const std::string &language,
                                 fcitx::SpellProvider provider,
                                 const std::string &word, size_t limit));
FCITX_ADDON_DECLARE_FUNCTION(Spell, hintWithOptions,
                             std::vector<std::pair<std::string, std::string>>(
                                 const std::string &language,
                                 fcitx::SpellProvider provider,
                                 const std::string &word, size_t limit,
                                 fcitx::SpellHintOptions options));

#endif // _FCITX_MODULES_SPELL_SPELL_PUBLIC_H_
