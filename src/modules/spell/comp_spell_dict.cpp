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
#include "fcitx-utils/unixfd.h"
#include "fcitx-utils/utf8.h"
#include "radixtrie.h"
#include "spell-custom-dict-format.h"

namespace {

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
            const std::string_view line(lineBuf);
            const size_t spacePos = line.find(' ');
            if (spacePos == std::string_view::npos) {
                return 1;
            }
            const auto numView = line.substr(0, spacePos);
            long int ceff = 0;
            const auto [ptr, ec] = std::from_chars(
                numView.data(), numView.data() + numView.size(), ceff);
            if (ec != std::errc{} || ptr != numView.data() + numView.size()) {
                return 1;
            }
            const auto ceffVal = static_cast<uint16_t>(std::clamp<long int>(
                ceff, 0, std::numeric_limits<uint16_t>::max()));
            const std::string_view word = line.substr(spacePos + 1);
            if (word.empty() || word.size() > kSpellWordMaxLen ||
                word.find('\0') != std::string_view::npos ||
                !utf8::validate(word)) {
                std::cerr << "Invalid dictionary word\n";
                return 1;
            }

            const std::string key = foldLowerUtf8(word, &keyChars);
            if (key.empty()) {
                return 1;
            }
            maxKeyChars = std::max(maxKeyChars, keyChars.size());
            const float freqCost = ceffToFreqCost(ceffVal);
            const uint16_t encodedFreq = encodeFreqCost(freqCost);
            const bool hasApostrophe =
                (word.find('\'') != std::string_view::npos);
            const auto addWordEntry = [&](std::string_view targetKey,
                                          uint8_t flags) {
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

            addWordEntry(key, hasApostrophe ? kSpellWordFlagHasApostrophe : 0);

            if (hasApostrophe) {
                std::string strippedKey;
                strippedKey.reserve(key.size());
                std::ranges::copy(
                    key | std::views::filter([](char c) { return c != '\''; }),
                    std::back_inserter(strippedKey));
                if (!strippedKey.empty()) {
                    addWordEntry(strippedKey, kSpellWordFlagApostropheOmitted);
                }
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
