/*
 * SPDX-FileCopyrightText: 2012-2012 Yichao Yu <yyc1992@gmail.com>
 * SPDX-FileCopyrightText: 2017-2017 CSSlayer <wengxt@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 */

#include "spell-custom-dict.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <format>
#include <ranges>
#include "fcitx-utils/charutils.h"
#include "fcitx-utils/cutf8.h"
#include "fcitx-utils/endian_p.h"
#include "fcitx-utils/fs.h"
#include "fcitx-utils/standardpaths.h"
#include "fcitx-utils/stringutils.h"

#define DICT_BIN_MAGIC "FSCD0000"

namespace fcitx {

namespace {

std::string resolveDictLang(const std::string &lang) {
    if (lang.empty()) {
        return {};
    }
    auto exists = [](const std::string &candidate) {
        return !StandardPaths::global()
                    .locate(StandardPathsType::PkgData,
                            std::format("spell/{}_dict.fscd", candidate),
                            StandardPathsMode::System)
                    .empty();
    };
    if (exists(lang)) {
        return lang;
    }
    if (auto pos = lang.find('_'); pos != std::string::npos && pos > 0) {
        auto base = lang.substr(0, pos);
        if (exists(base)) {
            return base;
        }
    }
    return {};
}

inline uint32_t load_le32(const void *p) { return le32toh(*(uint32_t *)p); }

inline bool wordCompare(unsigned int c1, unsigned int c2) {
    auto lowerAscii = [](unsigned int c) {
        return (c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c;
    };
    return lowerAscii(c1) == lowerAscii(c2);
}

enum class WordCase {
    Default,
    FirstCapital,
    AllCapital,
};

bool isFirstCapital(std::string_view str) {
    return !str.empty() && charutils::isupper(str[0]) &&
           std::ranges::none_of(str | std::views::drop(1), charutils::isupper);
}

bool isAllCapital(std::string_view str) {
    return !str.empty() && std::ranges::none_of(str, charutils::islower);
}

WordCase detectWordCase(std::string_view str) {
    if (isFirstCapital(str)) {
        return WordCase::FirstCapital;
    }
    if (isAllCapital(str)) {
        return WordCase::AllCapital;
    }
    return WordCase::Default;
}

void applyWordCase(std::vector<std::string> &hints, WordCase wordCase) {
    switch (wordCase) {
    case WordCase::AllCapital:
        for (auto &hint : hints) {
            for (char &c : hint) {
                c = charutils::toupper(c);
            }
        }
        break;
    case WordCase::FirstCapital:
        for (auto &hint : hints) {
            if (!hint.empty()) {
                hint[0] = charutils::toupper(hint[0]);
            }
        }
        break;
    case WordCase::Default:
        break;
    }
}

} // namespace

SpellCustomDict::SpellCustomDict(const std::string &lang) { loadDict(lang); }

void SpellCustomDict::loadDict(const std::string &lang) {
    auto fd = StandardPaths::global().open(
        StandardPathsType::PkgData, std::format("spell/{}_dict.fscd", lang),
        StandardPathsMode::System);

    if (!fd.isValid()) {
        throw std::runtime_error("failed to open dict file");
    }

    do {
        struct stat stat_buf;
        size_t total_len;
        char magic_buff[sizeof(DICT_BIN_MAGIC) - 1];
        if (fstat(fd.fd(), &stat_buf) == -1 ||
            static_cast<size_t>(stat_buf.st_size) <=
                sizeof(uint32_t) + sizeof(magic_buff)) {
            break;
        }
        if (fs::safeRead(fd.fd(), magic_buff, sizeof(magic_buff)) !=
            sizeof(magic_buff)) {
            break;
        }
        if (memcmp(DICT_BIN_MAGIC, magic_buff, sizeof(magic_buff)) != 0) {
            break;
        }
        total_len = stat_buf.st_size - sizeof(magic_buff);
        data_.resize(total_len + 1);
        if (fs::safeRead(fd.fd(), data_.data(), total_len) !=
            static_cast<ssize_t>(total_len)) {
            break;
        }
        data_[total_len] = '\0';

        auto lcount = load_le32(data_.data());
        words_.resize(lcount);

        /* save words offset's. */
        size_t i, j;
        for (i = sizeof(uint32_t), j = 0; i < total_len && j < lcount; i += 1) {
            i += sizeof(uint16_t);
            int l = strlen(data_.data() + i);
            if (!l) {
                continue;
            }
            words_[j++] = i;
            i += l;
        }
        if (j < lcount || i < total_len) {
            break;
        }
        return;
    } while (0);

    throw std::runtime_error("failed to read dict file");
}

std::unique_ptr<SpellCustomDict>
SpellCustomDict::requestDict(const std::string &lang) {
    auto resolved = resolveDictLang(lang);
    if (resolved.empty()) {
        return nullptr;
    }
    try {
        return std::make_unique<SpellCustomDict>(resolved);
    } catch (const std::exception &) {
        return nullptr;
    }
}

bool SpellCustomDict::checkDict(const std::string &lang) {
    return !resolveDictLang(lang).empty();
}

int SpellCustomDict::getDistance(const char *word, int utf8Len,
                                 const char *dict) {
#define REPLACE_WEIGHT 3
#define INSERT_WEIGHT 3
#define REMOVE_WEIGHT 3
#define END_WEIGHT 1
    int replace = 0;
    int insert = 0;
    int remove = 0;
    int diff = 0;
    int maxdiff;
    int maxremove;
    unsigned int cur_word_c;
    unsigned int cur_dict_c;
    unsigned int next_word_c;
    unsigned int next_dict_c;
    maxdiff = utf8Len / 3;
    maxremove = (utf8Len - 2) / 3;
    word = fcitx_utf8_get_char(word, &cur_word_c);
    dict = fcitx_utf8_get_char(dict, &cur_dict_c);
    while ((diff = replace + insert + remove) <= maxdiff &&
           remove <= maxremove) {
        if (!cur_word_c) {
            return ((replace * REPLACE_WEIGHT + insert * INSERT_WEIGHT +
                     remove * REMOVE_WEIGHT) +
                    (cur_dict_c
                         ? (static_cast<int>(fcitx_utf8_strlen(dict)) + 1) *
                               END_WEIGHT
                         : 0));
        }
        word = fcitx_utf8_get_char(word, &next_word_c);

        /* check remove error */
        if (!cur_dict_c) {
            if (next_word_c) {
                return -1;
            }
            remove++;
            if (diff <= maxdiff && remove <= maxremove) {
                return (replace * REPLACE_WEIGHT + insert * INSERT_WEIGHT +
                        remove * REMOVE_WEIGHT);
            }
            return -1;
        }
        dict = fcitx_utf8_get_char(dict, &next_dict_c);
        if (cur_word_c == cur_dict_c || wordCompare(cur_word_c, cur_dict_c)) {
            cur_word_c = next_word_c;
            cur_dict_c = next_dict_c;
            continue;
        }
        if (next_word_c == cur_dict_c ||
            (next_word_c && wordCompare(next_word_c, cur_dict_c))) {
            word = fcitx_utf8_get_char(word, &cur_word_c);
            cur_dict_c = next_dict_c;
            remove++;
            continue;
        }

        /* check insert error */
        if (cur_word_c == next_dict_c ||
            (next_dict_c && wordCompare(cur_word_c, next_dict_c))) {
            cur_word_c = next_word_c;
            dict = fcitx_utf8_get_char(dict, &cur_dict_c);
            insert++;
            continue;
        }

        /* check replace error */
        if (next_word_c == next_dict_c ||
            (next_word_c && next_dict_c &&
             wordCompare(next_word_c, next_dict_c))) {
            if (next_word_c) {
                dict = fcitx_utf8_get_char(dict, &cur_dict_c);
                word = fcitx_utf8_get_char(word, &cur_word_c);
            } else {
                cur_word_c = 0;
                cur_dict_c = 0;
            }
            replace++;
            continue;
        }
        break;
    }
    return -1;
}

std::vector<std::pair<std::string, std::string>>
SpellCustomDict::hint(const std::string &str, size_t limit) const {
    const char *word = str.c_str();
    const char *real_word = word;
    std::vector<std::string> result;
    std::vector<std::pair<const char *, int>> tops;
    if (!delim_.empty()) {
        size_t delta;
        while (real_word[delta = strcspn(real_word, delim_.c_str())]) {
            real_word += delta + 1;
        }
    }
    if (!real_word[0]) {
        return {};
    }

    std::string_view prefix(word);
    prefix = prefix.substr(0, real_word - word);
    const auto wordCase = detectWordCase(real_word);
    int word_len = fcitx_utf8_strlen(real_word);
    auto compare = [](const std::pair<const char *, int> &lhs,
                      const std::pair<const char *, int> &rhs) {
        return lhs.second < rhs.second;
    };
    for (const auto &wordOffset : words_) {
        const char *dictWord = data_.data() + wordOffset;
        if (int dist = getDistance(real_word, word_len, dictWord); dist >= 0) {
            tops.emplace_back(dictWord, dist);
            std::ranges::push_heap(tops, compare);
            if (tops.size() > limit) {
                std::ranges::pop_heap(tops, compare);
                tops.pop_back();
            }
        }
    }

    std::ranges::sort(tops, compare);

    result.reserve(tops.size());
    for (auto &top : tops) {
        result.emplace_back(top.first);
    }
    applyWordCase(result, wordCase);

    std::vector<std::pair<std::string, std::string>> finalResult;
    finalResult.reserve(result.size());
    for (const auto &item : result) {
        finalResult.emplace_back(item, stringutils::concat(prefix, item));
    }
    return finalResult;
}
} // namespace fcitx
