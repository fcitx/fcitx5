/*
 * SPDX-FileCopyrightText: 2012-2012 Yichao Yu <yyc1992@gmail.com>
 * SPDX-FileCopyrightText: 2017-2017 CSSlayer <wengxt@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 */
#ifndef _FCITX_MODULES_SPELL_SPELL_CUSTOM_DICT_H_
#define _FCITX_MODULES_SPELL_SPELL_CUSTOM_DICT_H_

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "fcitx-utils/mappedbuffer.h"
#include "radixtrie.h"
#include "spell_public.h"

namespace fcitx {

class SpellCustomDict {
public:
    explicit SpellCustomDict(const std::string &lang);
    SpellCustomDict(const SpellCustomDict &) = delete;
    SpellCustomDict &operator=(const SpellCustomDict &) = delete;
    SpellCustomDict(SpellCustomDict &&) = delete;
    SpellCustomDict &operator=(SpellCustomDict &&) = delete;

    static std::unique_ptr<SpellCustomDict>
    requestDict(const std::string &language);
    static bool checkDict(const std::string &language);

    std::vector<std::pair<std::string, std::string>>
    hint(const std::string &str, size_t limit,
         SpellHintOptions options = SpellHintOption::None) const;

private:
    void loadDict(const std::string &lang);

    MappedBuffer data_;
    RadixTrieView trie_;
    std::string_view stringPool_;
    size_t maxKeyChars_ = 0;
    std::string delim_ = " _-,./?!%";
};
} // namespace fcitx

#endif // _FCITX_MODULES_SPELL_SPELL_CUSTOM_DICT_H_
