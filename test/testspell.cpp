/*
 * SPDX-FileCopyrightText: 2020~2020 CSSlayer <wengxt@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 */
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <span>
#include "fcitx-utils/charutils.h"
#include "fcitx-utils/eventdispatcher.h"
#include "fcitx-utils/key.h"
#include "fcitx-utils/keysym.h"
#include "fcitx-utils/log.h"
#include "fcitx-utils/macros.h"
#include "fcitx-utils/testing.h"
#include "fcitx-utils/utf8.h"
#include "fcitx/addoninstance.h"
#include "fcitx/addonloader.h"
#include "fcitx/addonmanager.h"
#include "fcitx/inputmethodgroup.h"
#include "fcitx/inputmethodmanager.h"
#include "fcitx/instance.h"
#include "radixtrie.h"
#include "spell-custom-dict-format.h"
#include "spell_public.h"
#include "testdir.h"
#include "testfrontend_public.h"

using namespace fcitx;

FCITX_DEFINE_STATIC_ADDON_REGISTRY(staticAddon);
FCITX_IMPORT_ADDON_FACTORY(staticAddon, keyboard);

namespace {

void testSpellHintOptions() {
    const SpellHintOptions exactOrPrefix = SpellHintOption::ExactOrPrefix;
    FCITX_ASSERT(exactOrPrefix.test(SpellHintOption::NoFuzzy));
    FCITX_ASSERT(!exactOrPrefix.test(SpellHintOption::NoPrefix));
    FCITX_ASSERT(!exactOrPrefix.test(SpellHintOption::ExactOnly));
    FCITX_ASSERT(!exactOrPrefix.test(SpellHintOption::NoInflection));

    const SpellHintOptions exactOnly = SpellHintOption::ExactOnly;
    FCITX_ASSERT(exactOnly.test(SpellHintOption::NoFuzzy));
    FCITX_ASSERT(exactOnly.test(SpellHintOption::NoPrefix));
    FCITX_ASSERT(exactOnly.test(SpellHintOption::ExactOrPrefix));
    FCITX_ASSERT(exactOnly.test(SpellHintOption::ExactOnly));
    FCITX_ASSERT(!exactOnly.test(SpellHintOption::NoInflection));

    const SpellHintOptions combined{SpellHintOption::ExactOnly,
                                    SpellHintOption::ExactOrPrefix};
    FCITX_ASSERT(combined == SpellHintOption::ExactOnly);
}

void testSpellWordRef() {
    const SpellWordFlags expectedFlags{SpellWordFlag::Unfolded,
                                       SpellWordFlag::Normalized,
                                       SpellWordFlag::Inflected};
    const uint32_t packed =
        packSpellWordRef(kSpellWordMaxOffset, kSpellWordMaxLen, expectedFlags);
    const auto unpacked = unpackSpellWordRef(packed);
    FCITX_ASSERT(unpacked.offset == kSpellWordMaxOffset);
    FCITX_ASSERT(unpacked.len == kSpellWordMaxLen);
    FCITX_ASSERT(unpacked.flags == expectedFlags);

    const auto allFlags = unpackSpellWordRef(packSpellWordRef(
        42, 9, SpellWordFlags(static_cast<uint8_t>(kSpellWordMaxFlags))));
    FCITX_ASSERT(allFlags.offset == 42);
    FCITX_ASSERT(allFlags.len == 9);
    FCITX_ASSERT(allFlags.flags.toInteger() == kSpellWordMaxFlags);
}

void testRadixTrie() {
    RadixTrieBuilder builder;
    builder.add("apple", 1, 20);
    builder.add("application", 2, 10);
    builder.add("app", 3, 5);
    builder.add("app", 4, 15);
    builder.add("caf\xc3\xa9", 5, 30);
    builder.add("caf\xc3\xa8", 6, 40);

    const auto bytes = builder.serialize();
    RadixTrieView view;
    FCITX_ASSERT(view.load(bytes));
    FCITX_ASSERT(!view.empty());
    FCITX_ASSERT(view.entryCount() == 6);
    FCITX_ASSERT(view.nodeCount() == 4);
    FCITX_ASSERT(view.edgeCount() == 7);

    // Verify compressed single-chain edge labels from root ("app" and "caf").
    const auto root = view.node(RadixTrieView::kRoot);
    auto rootEdges = view.edges(root);
    FCITX_ASSERT(rootEdges.size() == 2);
    FCITX_ASSERT(rootEdges[0].label == "app");
    FCITX_ASSERT(rootEdges[1].label == "caf");

    const auto appMatch = view.walkPrefix("app");
    FCITX_ASSERT(appMatch.has_value() && appMatch->remainingLabel.empty());
    const auto appNode = view.node(appMatch->node);
    auto appEntries = view.entries(appNode);
    FCITX_ASSERT(appEntries.size() == 2);
    FCITX_ASSERT(appEntries[0].value == 3);
    FCITX_ASSERT(appEntries[0].weight == 5);
    FCITX_ASSERT(appEntries[1].value == 4);
    FCITX_ASSERT(appEntries[1].weight == 15);
    FCITX_ASSERT(appNode.minWeight() == 5);

    const auto mid = view.walkPrefix("appl");
    FCITX_ASSERT(mid.has_value() && mid->remainingLabel.empty());

    const auto midEdge = view.walkPrefix("applic");
    FCITX_ASSERT(midEdge.has_value() && midEdge->remainingLabel == "ation");
    auto midEntries = view.entries(view.node(midEdge->node));
    FCITX_ASSERT(midEntries.size() == 1);
    FCITX_ASSERT(midEntries[0].value == 2);

    // Multi-byte UTF-8 keys sharing the leading 0xC3 byte must not split.
    const auto cafe1 = view.walkPrefix("caf\xc3\xa9");
    const auto cafe2 = view.walkPrefix("caf\xc3\xa8");
    FCITX_ASSERT(cafe1.has_value() && cafe1->remainingLabel.empty());
    FCITX_ASSERT(cafe2.has_value() && cafe2->remainingLabel.empty());
    FCITX_ASSERT(view.entries(view.node(cafe1->node))[0].value == 5);
    FCITX_ASSERT(view.entries(view.node(cafe2->node))[0].value == 6);

    // Reject truncated, trailing, or unaligned buffers cleanly.
    FCITX_ASSERT(!view.load(std::span{bytes}.first(bytes.size() - 1)));
    FCITX_ASSERT(view.empty());

    std::vector<std::byte> trailing(bytes.size() + 1);
    std::ranges::copy(bytes, trailing.begin());
    FCITX_ASSERT(!view.load(trailing));
    FCITX_ASSERT(view.empty());

    std::ranges::copy(bytes, trailing.begin() + 1);
    FCITX_ASSERT(!view.load(std::span{trailing}.subspan(1)));
    FCITX_ASSERT(view.empty());

    // Reject overstated minWeight and cyclic internal edges.
    auto badWeight = bytes;
    const size_t rootMinWeightOff = sizeof(detail::RadixTrieHeader) + 8;
    badWeight[rootMinWeightOff] = std::byte{0xFF};
    badWeight[rootMinWeightOff + 1] = std::byte{0xFF};
    FCITX_ASSERT(!view.load(badWeight));
    FCITX_ASSERT(view.empty());

    FCITX_ASSERT(view.load(bytes));
    const size_t rootEdgeChildOff =
        sizeof(detail::RadixTrieHeader) +
        (view.nodeCount() * sizeof(detail::RadixTrieNodeData)) + 4;
    auto cyclic = bytes;
    cyclic[rootEdgeChildOff] = std::byte{0};
    cyclic[rootEdgeChildOff + 1] = std::byte{0};
    cyclic[rootEdgeChildOff + 2] = std::byte{0};
    cyclic[rootEdgeChildOff + 3] = std::byte{0};
    FCITX_ASSERT(!view.load(cyclic));
    FCITX_ASSERT(view.empty());

    // Builder rejects further mutations or re-serialization once serialized.
    bool threwOnAdd = false;
    try {
        builder.add("apricot", 7, 1);
    } catch (const std::logic_error &) {
        threwOnAdd = true;
    }
    FCITX_ASSERT(threwOnAdd);

    bool threwOnSerialize = false;
    try {
        (void)builder.serialize();
    } catch (const std::logic_error &) {
        threwOnSerialize = true;
    }
    FCITX_ASSERT(threwOnSerialize);

    // Reject invalid UTF-8 or embedded NUL keys at build time, and support
    // nodes with > 255 outgoing edges via CSR edgeStart offsets.
    RadixTrieBuilder wideBuilder;
    for (const auto badKey :
         {std::string_view("\xff"), std::string_view("a\0b", 3)}) {
        bool threwInvalidUtf8 = false;
        try {
            wideBuilder.add(badKey, 1, 1);
        } catch (const std::invalid_argument &) {
            threwInvalidUtf8 = true;
        }
        FCITX_ASSERT(threwInvalidUtf8);
    }

    constexpr uint32_t kWideFanout = 300;
    for (uint32_t i = 0; i < kWideFanout; ++i) {
        wideBuilder.add(utf8::UCS4ToUTF8(0x4E00U + (kWideFanout - 1U - i)), i,
                        static_cast<uint16_t>(i + 1));
    }
    const auto wideBytes = wideBuilder.serialize();
    RadixTrieView wideView;
    FCITX_ASSERT(wideView.load(wideBytes));
    FCITX_ASSERT(wideView.edges(wideView.node(RadixTrieView::kRoot)).size() ==
                 kWideFanout);
    for (uint32_t i = 0; i < kWideFanout; ++i) {
        const auto key = utf8::UCS4ToUTF8(0x4E00U + (kWideFanout - 1U - i));
        const auto match = wideView.walkPrefix(key);
        FCITX_ASSERT(match.has_value() && match->remainingLabel.empty());
        const auto entries = wideView.entries(wideView.node(match->node));
        FCITX_ASSERT(entries.size() == 1 && entries[0].value == i);
    }
}

} // namespace

void scheduleEvent(EventDispatcher *dispatcher, Instance *instance) {
    dispatcher->schedule([instance]() {
        auto *spell = instance->addonManager().addon("spell", true);
        FCITX_ASSERT(spell);

        auto hintCustom = [spell](const std::string &word, size_t limit = 8) {
            return spell->call<ISpell::hintWithProvider>(
                "en", SpellProvider::Custom, word, limit);
        };

        // Empty limit, empty input, and over-long input.
        FCITX_ASSERT(hintCustom("the", 0).empty());
        FCITX_ASSERT(hintCustom("").empty());
        FCITX_ASSERT(hintCustom(std::string(200, 'a')).empty());

        // Exact match ranks first and prefix completion uses word frequency.
        auto resThe = hintCustom("the");
        FCITX_ASSERT(!resThe.empty() && resThe[0] == "the");

        auto resTh = hintCustom("th");
        FCITX_ASSERT(!resTh.empty() && resTh[0] == "the");
        FCITX_ASSERT(std::ranges::find(resTh, "that") != resTh.end());

        auto resAp = hintCustom("ap");
        FCITX_ASSERT(!resAp.empty());
        for (const auto &item : resAp) {
            FCITX_ASSERT(item.size() >= 2 &&
                         charutils::tolower(item[0]) == 'a' &&
                         charutils::tolower(item[1]) == 'p');
        }

        auto resProg = hintCustom("prog");
        FCITX_ASSERT(!resProg.empty() && resProg[0] == "program");
        FCITX_ASSERT(std::ranges::find(resProg, "programming") !=
                     resProg.end());

        // Transposition and typo corrections.
        auto resTeh = hintCustom("teh");
        FCITX_ASSERT(!resTeh.empty() && resTeh[0] == "the");

        auto resWrold = hintCustom("wrold");
        FCITX_ASSERT(!resWrold.empty() && resWrold[0] == "world");

        auto resRecieve = hintCustom("recieve");
        FCITX_ASSERT(!resRecieve.empty() && resRecieve[0] == "receive");

        auto resAplle = hintCustom("aplle");
        FCITX_ASSERT(!resAplle.empty() && resAplle[0] == "apple");

        auto resAple = hintCustom("aple");
        FCITX_ASSERT(std::ranges::find(resAple, "apple") != resAple.end());

        auto resDefinately = hintCustom("definately");
        FCITX_ASSERT(!resDefinately.empty() &&
                     resDefinately[0] == "definitely");

        auto resAlgoritm = hintCustom("algoritm");
        FCITX_ASSERT(!resAlgoritm.empty() && resAlgoritm[0] == "algorithm");

        // Apostrophe-free contraction matching and intrinsic capitalization.
        auto resIm = hintCustom("im");
        FCITX_ASSERT(!resIm.empty() && resIm[0] == "I'm");

        auto resImCap = hintCustom("Im");
        FCITX_ASSERT(!resImCap.empty() && resImCap[0] == "I'm");

        auto resImUpper = hintCustom("IM");
        FCITX_ASSERT(!resImUpper.empty() && resImUpper[0] == "I'M");

        auto resIApos = hintCustom("i'");
        FCITX_ASSERT(!resIApos.empty() && resIApos[0] == "I'm");

        auto resIve = hintCustom("ive");
        FCITX_ASSERT(!resIve.empty() && resIve[0] == "I've");

        auto resOhare = hintCustom("ohare");
        FCITX_ASSERT(!resOhare.empty() && resOhare[0] == "O'Hare");

        // Dual-case month entries and deduplication on capitalized input.
        auto resMay = hintCustom("may");
        FCITX_ASSERT(resMay.size() >= 2 && resMay[0] == "may" &&
                     resMay[1] == "May");

        auto resMayCap = hintCustom("May");
        FCITX_ASSERT(!resMayCap.empty() && resMayCap[0] == "May");
        FCITX_ASSERT(std::ranges::count(resMayCap, "May") == 1);

        auto resMayCapLimit = hintCustom("May", 2);
        FCITX_ASSERT(resMayCapLimit.size() == 2 && resMayCapLimit[0] == "May" &&
                     resMayCapLimit[1] != "May");

        auto resEnglish = hintCustom("english");
        FCITX_ASSERT(!resEnglish.empty() && resEnglish[0] == "English");

        auto resGoog = hintCustom("goog");
        FCITX_ASSERT(!resGoog.empty() && resGoog[0] == "Google");

        auto resGoogle = hintCustom("google");
        FCITX_ASSERT(!resGoogle.empty() && resGoogle[0] == "Google");

        auto resIph = hintCustom("iph");
        FCITX_ASSERT(!resIph.empty() && resIph[0] == "iPhone");

        auto resIphone = hintCustom("iphone");
        FCITX_ASSERT(!resIphone.empty() && resIphone[0] == "iPhone");

        auto resIphoneCap = hintCustom("Iphone");
        FCITX_ASSERT(!resIphoneCap.empty() && resIphoneCap[0] == "iPhone");

        auto resYoutu = hintCustom("youtu");
        FCITX_ASSERT(!resYoutu.empty() && resYoutu[0] == "YouTube");

        auto resGithub = hintCustom("github");
        FCITX_ASSERT(!resGithub.empty() && resGithub[0] == "GitHub");

        auto resGith = hintCustom("gith");
        FCITX_ASSERT(!resGith.empty() && resGith[0] == "GitHub");

        auto resGit = hintCustom("git");
        FCITX_ASSERT(!resGit.empty() && resGit[0] == "git");

        auto resApp = hintCustom("app");
        FCITX_ASSERT(!resApp.empty() && resApp[0] == "app");

        auto resCpu = hintCustom("cpu");
        FCITX_ASSERT(!resCpu.empty() && resCpu[0] == "CPU");

        auto resPc = hintCustom("pc");
        FCITX_ASSERT(!resPc.empty() && resPc[0] == "PC");

        auto resTv = hintCustom("tv");
        FCITX_ASSERT(!resTv.empty() && resTv[0] == "TV");

        auto resEma = hintCustom("ema");
        FCITX_ASSERT(!resEma.empty() && resEma[0] == "email");

        auto resNa = hintCustom("na");
        FCITX_ASSERT(!resNa.empty() && resNa[0] == "name");

        auto resLos = hintCustom("los");
        FCITX_ASSERT(!resLos.empty() && resLos[0] == "lost");

        auto resJan = hintCustom("jan");
        FCITX_ASSERT(!resJan.empty() && resJan[0] == "January");

        auto resOk = hintCustom("ok");
        FCITX_ASSERT(!resOk.empty() && resOk[0] == "ok");

        auto resDont = hintCustom("dont");
        FCITX_ASSERT(!resDont.empty() && resDont[0] == "don't");

        auto resCant = hintCustom("cant");
        FCITX_ASSERT(!resCant.empty() && resCant[0] == "can't");

        auto resDoesnt = hintCustom("doesnt");
        FCITX_ASSERT(!resDoesnt.empty() && resDoesnt[0] == "doesn't");

        auto resYoure = hintCustom("youre");
        FCITX_ASSERT(!resYoure.empty() && resYoure[0] == "you're");

        auto resThats = hintCustom("thats");
        FCITX_ASSERT(!resThats.empty() && resThats[0] == "that's");

        auto resTheyre = hintCustom("theyre");
        FCITX_ASSERT(!resTheyre.empty() && resTheyre[0] == "they're");

        auto resWhats = hintCustom("whats");
        FCITX_ASSERT(!resWhats.empty() && resWhats[0] == "what's");

        auto resWasnt = hintCustom("wasnt");
        FCITX_ASSERT(!resWasnt.empty() && resWasnt[0] == "wasn't");

        auto resWheres = hintCustom("wheres");
        FCITX_ASSERT(!resWheres.empty() && resWheres[0] == "where's");

        auto resIts = hintCustom("its");
        FCITX_ASSERT(resIts.size() >= 2 && resIts[0] == "its" &&
                     resIts[1] == "it's");

        // Capitalization and delimiter prefix preservation.
        auto resCap = hintCustom("Teh");
        FCITX_ASSERT(!resCap.empty() && resCap[0] == "The");

        auto resUpper = hintCustom("PROG");
        FCITX_ASSERT(!resUpper.empty() && resUpper[0] == "PROGRAM");

        auto resDelim = hintCustom("apple-th");
        FCITX_ASSERT(!resDelim.empty() && resDelim[0] == "apple-the");

        // Space-omitted multi-word phrases and NoInflection in en_dict.
        auto resEnThereAre = hintCustom("thereare");
        FCITX_ASSERT(!resEnThereAre.empty() && resEnThereAre[0] == "there are");

        auto resEnAlot = hintCustom("alot");
        FCITX_ASSERT(!resEnAlot.empty() && resEnAlot[0] == "a lot");

        auto resEnOfThe = hintCustom("ofthe");
        FCITX_ASSERT(!resEnOfThe.empty() && resEnOfThe[0] == "of the");

        auto resEnCusDefault = hintCustom("cus");
        FCITX_ASSERT(!resEnCusDefault.empty() &&
                     resEnCusDefault[0] == "customers");

        auto resEnCusNoInflect = spell->call<ISpell::hintWithOptions>(
            "en", SpellProvider::Custom, "cus", 3,
            SpellHintOption::NoInflection);
        FCITX_ASSERT(!resEnCusNoInflect.empty() &&
                     resEnCusNoInflect[0].second != "customers");
        FCITX_ASSERT(
            std::ranges::any_of(resEnCusNoInflect, [](const auto &item) {
                return item.second == "customer";
            }));

        auto resEnStudenNoInflect = spell->call<ISpell::hintWithOptions>(
            "en", SpellProvider::Custom, "studen", 2,
            SpellHintOption::NoInflection);
        FCITX_ASSERT(!resEnStudenNoInflect.empty() &&
                     resEnStudenNoInflect[0].second == "student");

        // Irregular plurals (e.g. "children") are not marked inflected.
        auto resEnChildrNoInflect = spell->call<ISpell::hintWithOptions>(
            "en", SpellProvider::Custom, "childr", 2,
            SpellHintOption::NoInflection);
        FCITX_ASSERT(!resEnChildrNoInflect.empty() &&
                     resEnChildrNoInflect[0].second == "children");

        // Custom fixture dictionary ("xx"): quoted multi-word phrases and
        // flags.
        FCITX_ASSERT(spell->call<ISpell::checkDict>("xx"));
        auto hintXx = [spell](const std::string &word, size_t limit = 5) {
            return spell->call<ISpell::hintWithProvider>(
                "xx", SpellProvider::Custom, word, limit);
        };
        auto resThereAre = hintXx("thereare");
        FCITX_ASSERT(!resThereAre.empty() && resThereAre[0] == "there are");

        auto resThereAreCap = hintXx("Thereare");
        FCITX_ASSERT(!resThereAreCap.empty() &&
                     resThereAreCap[0] == "There are");

        auto resThereAreUpper = hintXx("THEREARE");
        FCITX_ASSERT(!resThereAreUpper.empty() &&
                     resThereAreUpper[0] == "THERE ARE");

        auto resAlot = hintXx("alot");
        FCITX_ASSERT(!resAlot.empty() && resAlot[0] == "a lot");

        auto resAlo = hintXx("alo");
        FCITX_ASSERT(!resAlo.empty() && resAlo[0] == "along");

        auto resDontKnow = hintXx("dontknow");
        FCITX_ASSERT(!resDontKnow.empty() && resDontKnow[0] == "don't know");

        auto resDontKnowApos = hintXx("don'tknow");
        FCITX_ASSERT(!resDontKnowApos.empty() &&
                     resDontKnowApos[0] == "don't know");

        auto resDelimPhrase = spell->call<ISpell::hintForDisplay>(
            "xx", SpellProvider::Custom, "hello-thereare", 5);
        FCITX_ASSERT(!resDelimPhrase.empty() &&
                     resDelimPhrase[0].first == "there are" &&
                     resDelimPhrase[0].second == "hello-there are");

        auto resCus = hintXx("cus");
        FCITX_ASSERT(resCus.size() >= 3 && resCus[0] == "customers" &&
                     resCus[1] == "customer" && resCus[2] == "custom");

        auto resCusNoInflect = spell->call<ISpell::hintWithOptions>(
            "xx", SpellProvider::Custom, "cus", 2,
            SpellHintOption::NoInflection);
        FCITX_ASSERT(resCusNoInflect.size() == 2 &&
                     resCusNoInflect[0].first == "customer" &&
                     resCusNoInflect[0].second == "customer" &&
                     resCusNoInflect[1].first == "custom" &&
                     resCusNoInflect[1].second == "custom");

        // Exact match on an inflected form must still rank it first.
        auto resExactInflected = spell->call<ISpell::hintWithOptions>(
            "xx", SpellProvider::Custom, "customers", 3,
            SpellHintOption::NoInflection);
        FCITX_ASSERT(!resExactInflected.empty() &&
                     resExactInflected[0].second == "customers");

        // 1-edit plural typo should still correct to the plural form.
        auto resTypoInflected = spell->call<ISpell::hintWithOptions>(
            "xx", SpellProvider::Custom, "custmers", 3,
            SpellHintOption::NoInflection);
        FCITX_ASSERT(!resTypoInflected.empty() &&
                     resTypoInflected[0].second == "customers");

        auto resDisplayNoInflect = spell->call<ISpell::hintWithOptions>(
            "xx", SpellProvider::Custom, "hello-cus", 2,
            SpellHintOption::NoInflection);
        FCITX_ASSERT(!resDisplayNoInflect.empty() &&
                     resDisplayNoInflect[0].first == "customer" &&
                     resDisplayNoInflect[0].second == "hello-customer");

        // Matching mode options (ExactOnly, ExactOrPrefix, NoPrefix) on "en".
        auto hintEnOpts = [spell](const std::string &word,
                                  SpellHintOptions options, size_t limit = 8) {
            return spell->call<ISpell::hintWithOptions>(
                "en", SpellProvider::Custom, word, limit, options);
        };
        auto hasWord = [](const auto &items, std::string_view word) {
            return std::ranges::any_of(items, [word](const auto &item) {
                return item.second == word;
            });
        };

        auto resEnTheExact = hintEnOpts("the", SpellHintOption::ExactOnly);
        FCITX_ASSERT(resEnTheExact.size() == 1 &&
                     resEnTheExact[0].second == "the");

        auto resEnTheCapExact = hintEnOpts("The", SpellHintOption::ExactOnly);
        FCITX_ASSERT(resEnTheCapExact.size() == 1 &&
                     resEnTheCapExact[0].second == "The");

        auto resEnTheUpperExact = hintEnOpts("THE", SpellHintOption::ExactOnly);
        FCITX_ASSERT(resEnTheUpperExact.size() == 1 &&
                     resEnTheUpperExact[0].second == "THE");

        FCITX_ASSERT(hintEnOpts("th", SpellHintOption::ExactOnly).empty());
        FCITX_ASSERT(hintEnOpts("progr", SpellHintOption::ExactOnly).empty());
        FCITX_ASSERT(hintEnOpts("teh", SpellHintOption::ExactOnly).empty());
        FCITX_ASSERT(hintEnOpts("wrold", SpellHintOption::ExactOnly).empty());
        FCITX_ASSERT(hintEnOpts("i'", SpellHintOption::ExactOnly).empty());

        auto resEnMayExact = hintEnOpts("may", SpellHintOption::ExactOnly);
        FCITX_ASSERT(resEnMayExact.size() == 2 &&
                     resEnMayExact[0].second == "may" &&
                     resEnMayExact[1].second == "May");

        auto resEnMayCapExact = hintEnOpts("May", SpellHintOption::ExactOnly);
        FCITX_ASSERT(resEnMayCapExact.size() == 1 &&
                     resEnMayCapExact[0].second == "May");

        auto resEnItsExact = hintEnOpts("its", SpellHintOption::ExactOnly);
        FCITX_ASSERT(resEnItsExact.size() == 2 &&
                     resEnItsExact[0].second == "its" &&
                     resEnItsExact[1].second == "it's");

        auto resEnDontExact = hintEnOpts("dont", SpellHintOption::ExactOnly);
        FCITX_ASSERT(resEnDontExact.size() == 1 &&
                     resEnDontExact[0].second == "don't");

        auto resEnDontAposExact =
            hintEnOpts("don't", SpellHintOption::ExactOnly);
        FCITX_ASSERT(resEnDontAposExact.size() == 1 &&
                     resEnDontAposExact[0].second == "don't");

        auto resEnDelimExact =
            hintEnOpts("apple-the", SpellHintOption::ExactOnly);
        FCITX_ASSERT(resEnDelimExact.size() == 1 &&
                     resEnDelimExact[0].first == "the" &&
                     resEnDelimExact[0].second == "apple-the");
        FCITX_ASSERT(
            hintEnOpts("apple-th", SpellHintOption::ExactOnly).empty());

        auto resEnThePrefix = hintEnOpts("the", SpellHintOption::ExactOrPrefix);
        FCITX_ASSERT(resEnThePrefix.size() > 1 &&
                     resEnThePrefix[0].second == "the");

        auto resEnTehPrefix = hintEnOpts("teh", SpellHintOption::ExactOrPrefix);
        FCITX_ASSERT(!resEnTehPrefix.empty() &&
                     resEnTehPrefix[0].second == "Tehran" &&
                     !hasWord(resEnTehPrefix, "the"));

        FCITX_ASSERT(
            hintEnOpts("wrold", SpellHintOption::ExactOrPrefix).empty());
        FCITX_ASSERT(
            hintEnOpts("aplle", SpellHintOption::ExactOrPrefix).empty());
        FCITX_ASSERT(
            hintEnOpts("definately", SpellHintOption::ExactOrPrefix).empty());

        auto resEnStudenPrefixNoInflect =
            hintEnOpts("studen",
                       SpellHintOptions{SpellHintOption::ExactOrPrefix,
                                        SpellHintOption::NoInflection},
                       2);
        FCITX_ASSERT(!resEnStudenPrefixNoInflect.empty() &&
                     resEnStudenPrefixNoInflect[0].second == "student");

        auto resEnTehNoPrefix = hintEnOpts("teh", SpellHintOption::NoPrefix);
        FCITX_ASSERT(!resEnTehNoPrefix.empty() &&
                     resEnTehNoPrefix[0].second == "the" &&
                     !hasWord(resEnTehNoPrefix, "Tehran"));

        auto resEnWroldNoPrefix =
            hintEnOpts("wrold", SpellHintOption::NoPrefix);
        FCITX_ASSERT(!resEnWroldNoPrefix.empty() &&
                     resEnWroldNoPrefix[0].second == "world" &&
                     !hasWord(resEnWroldNoPrefix, "worldwide"));

        auto resEnProgNoPrefix = hintEnOpts("prog", SpellHintOption::NoPrefix);
        FCITX_ASSERT(!hasWord(resEnProgNoPrefix, "program") &&
                     !hasWord(resEnProgNoPrefix, "programming"));
        FCITX_ASSERT(hintEnOpts("th", SpellHintOption::NoPrefix).empty());

        // Matching mode options on deterministic fixture dictionary ("xx").
        auto hintXxOpts = [spell](const std::string &word,
                                  SpellHintOptions options, size_t limit = 5) {
            return spell->call<ISpell::hintWithOptions>(
                "xx", SpellProvider::Custom, word, limit, options);
        };

        // Mid-edge prefix ("cus") and entryless internal node ("custo").
        FCITX_ASSERT(hintXxOpts("cus", SpellHintOption::ExactOnly).empty());
        FCITX_ASSERT(hintXxOpts("custo", SpellHintOption::ExactOnly).empty());
        FCITX_ASSERT(hintXxOpts("cus", SpellHintOption::NoPrefix).empty());

        auto resXxCusPrefix = hintXxOpts("cus", SpellHintOption::ExactOrPrefix);
        FCITX_ASSERT(resXxCusPrefix.size() == 3 &&
                     resXxCusPrefix[0].second == "customers" &&
                     resXxCusPrefix[1].second == "customer" &&
                     resXxCusPrefix[2].second == "custom");

        auto resXxCusPrefixNoInflect =
            hintXxOpts("cus",
                       SpellHintOptions{SpellHintOption::ExactOrPrefix,
                                        SpellHintOption::NoInflection},
                       2);
        FCITX_ASSERT(resXxCusPrefixNoInflect.size() == 2 &&
                     resXxCusPrefixNoInflect[0].second == "customer" &&
                     resXxCusPrefixNoInflect[1].second == "custom");

        // Exact node that also has descendant entries ("customer" ->
        // "customers").
        auto resXxCustomerExact =
            hintXxOpts("customer", SpellHintOption::ExactOnly);
        FCITX_ASSERT(resXxCustomerExact.size() == 1 &&
                     resXxCustomerExact[0].second == "customer");

        auto resXxCustomerPrefix =
            hintXxOpts("customer", SpellHintOption::ExactOrPrefix);
        FCITX_ASSERT(resXxCustomerPrefix.size() == 2 &&
                     resXxCustomerPrefix[0].second == "customer" &&
                     resXxCustomerPrefix[1].second == "customers");

        auto resXxCustomersExactNoInflect =
            hintXxOpts("customers", SpellHintOptions{
                                        SpellHintOption::ExactOnly,
                                        SpellHintOption::NoInflection,
                                    });
        FCITX_ASSERT(resXxCustomersExactNoInflect.size() == 1 &&
                     resXxCustomersExactNoInflect[0].second == "customers");

        // 1-edit typo ("custmers" -> "customers" 1 edit, "customer" 2 edits).
        FCITX_ASSERT(
            hintXxOpts("custmers", SpellHintOption::ExactOnly).empty());
        FCITX_ASSERT(
            hintXxOpts("custmers", SpellHintOption::ExactOrPrefix).empty());
        auto resXxTypoNoPrefix =
            hintXxOpts("custmers", SpellHintOption::NoPrefix);
        FCITX_ASSERT(resXxTypoNoPrefix.size() == 2 &&
                     resXxTypoNoPrefix[0].second == "customers" &&
                     resXxTypoNoPrefix[1].second == "customer");
        auto resXxTypoNoPrefixNoInflect =
            hintXxOpts("custmers", SpellHintOptions{
                                       SpellHintOption::NoPrefix,
                                       SpellHintOption::NoInflection,
                                   });
        FCITX_ASSERT(resXxTypoNoPrefixNoInflect.size() == 2 &&
                     resXxTypoNoPrefixNoInflect[0].second == "customers" &&
                     resXxTypoNoPrefixNoInflect[1].second == "customer");

        // Folded & unfolded exact nodes with descendants ("don't" -> "don't
        // know").
        auto resXxDontExact = hintXxOpts("dont", SpellHintOption::ExactOnly);
        FCITX_ASSERT(resXxDontExact.size() == 1 &&
                     resXxDontExact[0].second == "don't");

        auto resXxDontPrefix =
            hintXxOpts("dont", SpellHintOption::ExactOrPrefix);
        FCITX_ASSERT(resXxDontPrefix.size() == 2 &&
                     resXxDontPrefix[0].second == "don't" &&
                     resXxDontPrefix[1].second == "don't know");

        auto resXxDontAposExact =
            hintXxOpts("don't", SpellHintOption::ExactOnly);
        FCITX_ASSERT(resXxDontAposExact.size() == 1 &&
                     resXxDontAposExact[0].second == "don't");

        auto resXxDontAposPrefix =
            hintXxOpts("don't", SpellHintOption::ExactOrPrefix);
        FCITX_ASSERT(resXxDontAposPrefix.size() == 2 &&
                     resXxDontAposPrefix[0].second == "don't" &&
                     resXxDontAposPrefix[1].second == "don't know");

        FCITX_ASSERT(hintXxOpts("don'", SpellHintOption::ExactOnly).empty());
        auto resXxDonAposPrefix =
            hintXxOpts("don'", SpellHintOption::ExactOrPrefix);
        FCITX_ASSERT(resXxDonAposPrefix.size() == 2 &&
                     resXxDonAposPrefix[0].second == "don't" &&
                     resXxDonAposPrefix[1].second == "don't know");

        auto resXxDelimExact =
            hintXxOpts("hello-customer", SpellHintOption::ExactOnly);
        FCITX_ASSERT(resXxDelimExact.size() == 1 &&
                     resXxDelimExact[0].first == "customer" &&
                     resXxDelimExact[0].second == "hello-customer");
        FCITX_ASSERT(
            hintXxOpts("hello-cus", SpellHintOption::ExactOnly).empty());

        if (auto resEnchant = spell->call<ISpell::hintWithOptions>(
                "en", SpellProvider::Enchant, "hello", 5,
                SpellHintOption::ExactOnly);
            !resEnchant.empty()) {
            FCITX_ASSERT(resEnchant.size() == 1 &&
                         resEnchant[0].second == "hello");
            FCITX_ASSERT(spell
                             ->call<ISpell::hintWithOptions>(
                                 "en", SpellProvider::Enchant, "wrold", 5,
                                 SpellHintOption::ExactOnly)
                             .empty());
            FCITX_ASSERT(spell
                             ->call<ISpell::hintWithOptions>(
                                 "en", SpellProvider::Enchant, "wrold", 5,
                                 SpellHintOption::ExactOrPrefix)
                             .empty());
        }

        InputMethodGroup group("Test");
        // Make sure custom xkb does not kick in.
        group.setDefaultLayout("us");
        group.inputMethodList().push_back(InputMethodGroupItem("keyboard-us"));
        instance->inputMethodManager().addEmptyGroup("Test");
        instance->inputMethodManager().setGroup(group);
        instance->inputMethodManager().setCurrentGroup("Test");
    });
    dispatcher->schedule([dispatcher, instance]() {
        auto *testfrontend = instance->addonManager().addon("testfrontend");
        testfrontend->call<ITestFrontend::pushCommitExpectation>("apple-green");
        auto uuid =
            testfrontend->call<ITestFrontend::createInputContext>("testapp");
        testfrontend->call<ITestFrontend::keyEvent>(uuid, Key("Control+Alt+h"),
                                                    false);
        testfrontend->call<ITestFrontend::keyEvent>(uuid, Key("a"), false);
        testfrontend->call<ITestFrontend::keyEvent>(uuid, Key("p"), false);
        testfrontend->call<ITestFrontend::keyEvent>(
            uuid, Key(FcitxKey_BackSpace), false);
        testfrontend->call<ITestFrontend::keyEvent>(uuid, Key("p"), false);
        testfrontend->call<ITestFrontend::keyEvent>(uuid, Key("p"), false);
        testfrontend->call<ITestFrontend::keyEvent>(uuid, Key("l"), false);
        testfrontend->call<ITestFrontend::keyEvent>(uuid, Key("e"), false);
        testfrontend->call<ITestFrontend::keyEvent>(uuid, Key("-"), false);
        testfrontend->call<ITestFrontend::keyEvent>(uuid, Key("g"), false);
        testfrontend->call<ITestFrontend::keyEvent>(uuid, Key("r"), false);
        testfrontend->call<ITestFrontend::keyEvent>(uuid, Key("e"), false);
        testfrontend->call<ITestFrontend::keyEvent>(uuid, Key("e"), false);
        testfrontend->call<ITestFrontend::keyEvent>(uuid, Key("n"), false);
        testfrontend->call<ITestFrontend::keyEvent>(uuid, Key("Alt+1"), false);

        dispatcher->schedule([dispatcher, instance]() {
            dispatcher->detach();
            instance->exit();
        });
    });
}

int main() {
    testSpellHintOptions();
    testSpellWordRef();
    testRadixTrie();
    setupTestingEnvironmentPath(
        FCITX5_BINARY_DIR, {"bin"},
        {"test", "src/modules", FCITX5_SOURCE_DIR "/src/modules"});

    char arg0[] = "testspell";
    char arg1[] = "--disable=all";
    char arg2[] = "--enable=keyboard,testfrontend,spell,testui";
    char *argv[] = {arg0, arg1, arg2};
    Instance instance(FCITX_ARRAY_SIZE(argv), argv);
    instance.addonManager().registerDefaultLoader(&staticAddon());
    EventDispatcher dispatcher;
    dispatcher.attach(&instance.eventLoop());
    scheduleEvent(&dispatcher, &instance);
    instance.exec();
    return 0;
}
