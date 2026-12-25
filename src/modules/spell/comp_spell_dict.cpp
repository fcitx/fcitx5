/*
 * SPDX-FileCopyrightText: 2012-2012 Yichao Yu <yyc1992@gmail.com>
 * SPDX-FileCopyrightText: 2017-2017 CSSlayer <wengxt@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 */

#include <sys/stat.h>
#include <sys/types.h>
#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <istream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>
#include <ranges>
#include "fcitx-utils/endian_p.h"
#include "fcitx-utils/fdstreambuf.h"
#include "fcitx-utils/fs.h"
#include "fcitx-utils/standardpaths.h"
#include "fcitx-utils/stringutils.h"
#include "fcitx-utils/unixfd.h"
#include "fcitx-utils/utf8.h"
#include "radixtrie.h"
#include "spell-custom-dict-format.h"

namespace {

bool consumeDictToken(std::string_view &rest, std::string &token) {
    constexpr std::string_view kWhitespace = " \t";
    const auto consumed =
        fcitx::stringutils::consumeMaybeEscapedValue(rest, kWhitespace, &token);
    if (consumed.empty()) {
        return false;
    }
    // Reject unclosed quotes (consumeMaybeEscapedValue falls back to raw text
    // when no closing quote is found, leaving token.size() == consumed.size()).
    if (consumed.front() == '"' &&
        (consumed.size() < 2 || token.size() > consumed.size() - 2)) {
        return false;
    }
    return rest.empty() ||
           kWhitespace.find(rest.front()) != std::string_view::npos;
}

int compile_dict(const std::filesystem::path &inputPath,
                 const std::filesystem::path &outputPath) {
    using namespace fcitx;
    try {
        UnixFD ifd = StandardPaths::openPath(inputPath);
        if (!ifd.isValid()) {
            return 1;
        }
        IFDStreamBuf ifdbuf(std::move(ifd));
        std::istream in(&ifdbuf);
        RadixTrieBuilder trieBuilder;
        std::string stringPool;
        std::unordered_map<std::string, uint32_t> stringIntern;

        const auto internWord = [&](std::string_view word) -> uint32_t {
            std::string key(word);
            if (const auto it = stringIntern.find(key);
                it != stringIntern.end()) {
                return it->second;
            }
            if (stringPool.size() > kSpellWordMaxOffset) {
                throw std::length_error("String pool size overflow");
            }
            const auto offset = static_cast<uint32_t>(stringPool.size());
            stringPool.append(word);
            stringIntern.emplace(std::move(key), offset);
            return offset;
        };

        size_t maxKeyChars = 0;
        std::vector<uint32_t> keyChars;
        std::string lineBuf;
        while (std::getline(in, lineBuf)) {
            if (!lineBuf.empty() && lineBuf.back() == '\r') {
                lineBuf.pop_back();
            }
            if (lineBuf.empty()) {
                continue;
            }
            std::string_view rest(lineBuf);
            const size_t sepPos = rest.find_first_of(" \t");
            if (sepPos == 0 || sepPos == std::string_view::npos) {
                return 1;
            }
            const auto numView = rest.substr(0, sepPos);
            long int ceff = 0;
            const auto [ptr, ec] = std::from_chars(
                numView.data(), numView.data() + numView.size(), ceff);
            if (ec != std::errc{} || ptr != numView.data() + numView.size()) {
                return 1;
            }
            const auto ceffVal = static_cast<uint16_t>(std::clamp<long int>(
                ceff, 0, std::numeric_limits<uint16_t>::max()));
            rest.remove_prefix(sepPos);

            std::string word;
            if (!consumeDictToken(rest, word) || word.empty() ||
                word.size() > kSpellWordMaxLen ||
                std::ranges::any_of(
                    word, [](unsigned char c) { return c < 0x20U; }) ||
                !utf8::validate(word)) {
                std::cerr << "Invalid dictionary word\n";
                return 1;
            }

            SpellWordFlags extraFlags;
            while (rest.find_first_not_of(" \t") != std::string_view::npos) {
                std::string attr;
                if (!consumeDictToken(rest, attr)) {
                    std::cerr << "Invalid dictionary attribute\n";
                    return 1;
                }
                std::string_view attrView(attr);
                if (!stringutils::consumePrefix(attrView, "flags=") ||
                    attrView.empty()) {
                    std::cerr << "Unknown dictionary attribute: " << attr
                              << '\n';
                    return 1;
                }
                for (const auto part : attrView | std::views::split(',')) {
                    const std::string_view flag(part.begin(), part.end());
                    if (flag == "inflected") {
                        extraFlags |= SpellWordFlag::Inflected;
                    } else {
                        std::cerr << "Unknown dictionary flag: " << flag
                                  << '\n';
                        return 1;
                    }
                }
            }

            const std::string rawKey = foldLowerUtf8(word, &keyChars);
            if (rawKey.empty()) {
                return 1;
            }
            const auto spaceCount =
                static_cast<size_t>(std::ranges::count(rawKey, ' '));
            std::string baseKey;
            if (spaceCount == 0) {
                baseKey = rawKey;
            } else {
                baseKey.reserve(rawKey.size() - spaceCount);
                std::ranges::copy(rawKey | std::views::filter(
                                               [](char c) { return c != ' '; }),
                                  std::back_inserter(baseKey));
                if (baseKey.empty()) {
                    std::cerr << "Invalid whitespace-only dictionary word\n";
                    return 1;
                }
            }
            maxKeyChars = std::max(maxKeyChars, keyChars.size() - spaceCount);
            const float freqCost = ceffToFreqCost(ceffVal);
            const uint16_t encodedFreq = encodeFreqCost(freqCost);
            const bool hasFoldableChar = hasSpellFoldableChar(baseKey);
            const auto addWordEntry = [&](std::string_view targetKey,
                                          SpellWordFlags flags) {
                if (word == targetKey) {
                    trieBuilder.add(targetKey, packSpellWordRef(0, 0, flags),
                                    encodedFreq);
                    return;
                }
                const uint32_t textOffset = internWord(word);
                const auto textLen = static_cast<uint16_t>(word.size());
                trieBuilder.add(targetKey,
                                packSpellWordRef(textOffset, textLen, flags),
                                encodedFreq);
            };

            if (hasFoldableChar) {
                addWordEntry(baseKey, extraFlags | SpellWordFlag::Unfolded);
                std::string strippedKey;
                strippedKey.reserve(baseKey.size());
                std::ranges::copy(baseKey | std::views::filter([](char c) {
                                      return kSpellFoldableChars.find(c) ==
                                             std::string_view::npos;
                                  }),
                                  std::back_inserter(strippedKey));
                if (!strippedKey.empty()) {
                    addWordEntry(strippedKey,
                                 extraFlags | SpellWordFlag::Normalized);
                }
            } else {
                const SpellWordFlags normFlag = (spaceCount > 0)
                                                    ? SpellWordFlag::Normalized
                                                    : SpellWordFlag::None;
                addWordEntry(baseKey, extraFlags | normFlag);
            }
        }

        if (in.bad()) {
            return 1;
        }

        const auto trieBytes = trieBuilder.serialize();
        SpellDictHeader header{};
        std::ranges::copy(kSpellDictBinMagic, header.magic.begin());
        header.trieBytes = htole32(static_cast<uint32_t>(trieBytes.size()));
        header.stringPoolBytes =
            htole32(static_cast<uint32_t>(stringPool.size()));
        header.maxKeyChars = htole32(static_cast<uint32_t>(maxKeyChars));

        const mode_t mask = ::umask(022);
        ::umask(mask);
        if (!StandardPaths::safeSavePath(
                outputPath,
                [&](int ofd) {
                    return fs::safeWrite(ofd, &header, sizeof(header)) ==
                               static_cast<ssize_t>(sizeof(header)) &&
                           fs::safeWrite(ofd, trieBytes.data(),
                                         trieBytes.size()) ==
                               static_cast<ssize_t>(trieBytes.size()) &&
                           fs::safeWrite(ofd, stringPool.data(),
                                         stringPool.size()) ==
                               static_cast<ssize_t>(stringPool.size());
                },
                0666 & ~mask)) {
            return 1;
        }
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

} // namespace

int main(int argc, char *argv[]) {
    try {
        if (argc == 4 && std::string_view(argv[1]) == "--comp-dict") {
            return compile_dict(argv[2], argv[3]);
        }
        std::cerr << "Usage: " << argv[0]
                  << " --comp-dict <input file> <output file>\n";
        return 1;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
