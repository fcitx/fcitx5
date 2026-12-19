/*
 * SPDX-FileCopyrightText: 2020~2020 CSSlayer <wengxt@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 */
#include <algorithm>
#include <cstddef>
#include <stdexcept>
#include <vector>
#include <span>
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
#include "testdir.h"
#include "testfrontend_public.h"

using namespace fcitx;

FCITX_DEFINE_STATIC_ADDON_REGISTRY(staticAddon);
FCITX_IMPORT_ADDON_FACTORY(staticAddon, keyboard);

namespace {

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
