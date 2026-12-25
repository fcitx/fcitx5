/*
 * SPDX-FileCopyrightText: 2012-2012 Yichao Yu <yyc1992@gmail.com>
 * SPDX-FileCopyrightText: 2017-2017 CSSlayer <wengxt@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 */

#include "spell-custom.h"
#include <cstddef>
#include <string>
#include <utility>
#include <vector>
#include "spell-custom-dict.h"
#include "spell.h"

namespace fcitx {

SpellCustom::SpellCustom(Spell *spell) : SpellBackend(spell) {}

SpellCustom::~SpellCustom() {}

void SpellCustom::addWord(const std::string &, const std::string &) {
    // TODO
}

bool SpellCustom::checkDict(const std::string &language) {
    return SpellCustomDict::checkDict(language);
}

bool SpellCustom::loadDict(const std::string &language) {
    if (language_ == language) {
        return true;
    }

    if (auto dict = SpellCustomDict::requestDict(language)) {
        language_ = language;
        dict_ = std::move(dict);
        return true;
    }

    return false;
}

std::vector<std::pair<std::string, std::string>>
SpellCustom::hint(const std::string &language, const std::string &str,
                  size_t limit, SpellHintOptions options) {
    if (!loadDict(language)) {
        return {};
    }
    return dict_->hint(str, limit, options);
}

} // namespace fcitx
