/*
 * SPDX-FileCopyrightText: 2021~2021 CSSlayer <wengxt@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 */
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>
#include "fcitx-config/rawconfig.h"
#include "fcitx-utils/eventdispatcher.h"
#include "fcitx-utils/key.h"
#include "fcitx-utils/keysym.h"
#include "fcitx-utils/log.h"
#include "fcitx-utils/macros.h"
#include "fcitx-utils/misc.h"
#include "fcitx-utils/testing.h"
#include "fcitx/addonfactory.h"
#include "fcitx/addonloader.h"
#include "fcitx/addonmanager.h"
#include "fcitx/candidatelist.h"
#include "fcitx/event.h"
#include "fcitx/inputcontextmanager.h"
#include "fcitx/inputmethodengine.h"
#include "fcitx/inputmethodgroup.h"
#include "fcitx/inputmethodmanager.h"
#include "fcitx/inputpanel.h"
#include "fcitx/instance.h"
#include "fcitx/text.h"
#include "fcitx/userinterface.h"
#include "config.h"
#include "testdir.h"
#include "testfrontend_public.h"
#include "testim_public.h"

using namespace fcitx;

namespace {

class LazyIMEngine : public InputMethodEngineV2 {
public:
    void keyEvent(const InputMethodEntry &, KeyEvent &) override {}

    std::string subMode(const InputMethodEntry &, InputContext &) override {
        return "Sub";
    }

    std::string subModeLabelImpl(const InputMethodEntry &,
                                 InputContext &) override {
        return "LZSub";
    }
};

class LazyIMFactory : public AddonFactory {
public:
    explicit LazyIMFactory(bool &loaded) : loaded_(loaded) {}

    AddonInstance *create(AddonManager *) override {
        loaded_ = true;
        return new LazyIMEngine();
    }

private:
    bool &loaded_;
};

std::filesystem::path setupLazyTestIMDataDir() {
    auto dataDir =
        std::filesystem::path(FCITX5_BINARY_DIR) / "test" / "testinstance_data";
    std::filesystem::create_directories(dataDir / "addon");
    std::filesystem::create_directories(dataDir / "inputmethod");
    auto writeFile = [](const std::filesystem::path &path,
                        const char *content) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        FCITX_ASSERT(out.is_open());
        out << content;
        FCITX_ASSERT(out.good());
    };
    writeFile(dataDir / "addon" / "lazyim.conf", "[Addon]\n"
                                                 "Name=lazyim\n"
                                                 "Type=StaticLibrary\n"
                                                 "Library=lazyim\n"
                                                 "Category=InputMethod\n"
                                                 "OnDemand=True\n");
    writeFile(dataDir / "inputmethod" / "lazyim.conf", "[InputMethod]\n"
                                                       "Name=Lazy IM\n"
                                                       "Label=LZ\n"
                                                       "Addon=lazyim\n");
    writeFile(dataDir / "addon" / "brokenim.conf", "[Addon]\n"
                                                   "Name=brokenim\n"
                                                   "Type=StaticLibrary\n"
                                                   "Library=brokenim\n"
                                                   "Category=InputMethod\n"
                                                   "OnDemand=True\n");
    writeFile(dataDir / "inputmethod" / "brokenim.conf", "[InputMethod]\n"
                                                         "Name=Broken IM\n"
                                                         "Label=BK\n"
                                                         "Addon=brokenim\n");
    return dataDir;
}

void testCheckUpdate(Instance &instance) {
    instance.eventDispatcher().schedule([&instance]() {
        FCITX_ASSERT(!instance.checkUpdate());
        auto hasUpdateTrue =
            instance.watchEvent(EventType::CheckUpdate,
                                EventWatcherPhase::Default, [](Event &event) {
                                    auto &checkUpdate =
                                        static_cast<CheckUpdateEvent &>(event);
                                    checkUpdate.setHasUpdate();
                                });
        FCITX_ASSERT(instance.checkUpdate());
        hasUpdateTrue.reset();
        FCITX_ASSERT(!instance.checkUpdate());
    });
}

void testReloadGlobalConfig(Instance &instance) {
    instance.eventDispatcher().schedule([&instance]() {
        bool globalConfigReloadedEventFired = false;
        auto reloadConfigEventWatcher =
            instance.watchEvent(EventType::GlobalConfigReloaded,
                                EventWatcherPhase::Default, [&](Event &) {
                                    globalConfigReloadedEventFired = true;
                                    FCITX_INFO() << "Global config reloaded";
                                });
        instance.reloadConfig();
        FCITX_ASSERT(globalConfigReloadedEventFired);
    });
}

void testSetGroupDefaultInputMethod(Instance &instance) {
    instance.eventDispatcher().schedule([&instance]() {
        auto &imManager = instance.inputMethodManager();
        auto group = imManager.currentGroup();
        group.inputMethodList().clear();
        group.inputMethodList().emplace_back("keyboard-us");
        group.inputMethodList().emplace_back("testim");
        group.setDefaultInputMethod("testim");
        imManager.setGroup(group);
        FCITX_ASSERT(imManager.currentGroup().defaultInputMethod() == "testim");

        InputMethodGroup replacement(group.name());
        replacement.inputMethodList().emplace_back("keyboard-us");
        replacement.inputMethodList().emplace_back("testim");
        imManager.setGroup(std::move(replacement));
        FCITX_ASSERT(imManager.currentGroup().defaultInputMethod() == "testim");

        InputMethodGroup invalidDefault(group.name());
        invalidDefault.inputMethodList().emplace_back("keyboard-us");
        invalidDefault.inputMethodList().emplace_back("testim2");
        imManager.setGroup(std::move(invalidDefault));
        FCITX_ASSERT(imManager.currentGroup().defaultInputMethod() ==
                     "testim2");

        InputMethodGroup fallback(group.name());
        fallback.inputMethodList().emplace_back("keyboard-us");
        imManager.setGroup(std::move(fallback));
        FCITX_ASSERT(imManager.currentGroup().defaultInputMethod() ==
                     "keyboard-us");
    });
}

void testModifierOnlyHotkey(Instance &instance) {
    instance.eventDispatcher().schedule([&instance]() {
        auto defaultGroup = instance.inputMethodManager().currentGroup();
        defaultGroup.inputMethodList().clear();
        defaultGroup.inputMethodList().push_back(
            InputMethodGroupItem("keyboard-us"));
        defaultGroup.inputMethodList().push_back(
            InputMethodGroupItem("testim"));
        instance.inputMethodManager().setGroup(std::move(defaultGroup));

        auto *testfrontend = instance.addonManager().addon("testfrontend");
        auto uuid =
            testfrontend->call<ITestFrontend::createInputContext>("testapp");
        auto *ic = instance.inputContextManager().findByUUID(uuid);
        FCITX_ASSERT(ic);

        FCITX_ASSERT(instance.inputMethod(ic) == "keyboard-us");
        // Alt trigger doesn't work since we are at first im.
        FCITX_ASSERT(!testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Shift_L"), false));
        FCITX_ASSERT(!testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Shift+Shift_L"), true));
        FCITX_ASSERT(instance.inputMethod(ic) == "keyboard-us");

        FCITX_ASSERT(instance.inputMethod(ic) == "keyboard-us");
        if (isApple()) {
            // macOS includes Shift in the modifier state on key press and
            // removes it on key release.
            FCITX_ASSERT(!testfrontend->call<ITestFrontend::sendKeyEvent>(
                uuid, Key("Control+Shift+Shift_L"), false));
            FCITX_ASSERT(!testfrontend->call<ITestFrontend::sendKeyEvent>(
                uuid, Key("Control+Shift_L"), true));
        } else {
            FCITX_ASSERT(testfrontend->call<ITestFrontend::sendKeyEvent>(
                uuid, Key("Control+space"), false));
        }
        FCITX_ASSERT(instance.inputMethod(ic) == "testim");

        FCITX_ASSERT(!testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Shift_L"), false));
        FCITX_ASSERT(!testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Shift+Shift_L"), true));
        FCITX_ASSERT(instance.inputMethod(ic) == "keyboard-us");

        FCITX_ASSERT(!testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Shift_L"), false));
        FCITX_ASSERT(!testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Shift+Shift_L"), true));
        FCITX_ASSERT(instance.inputMethod(ic) == "testim");

        // Sleep 1 sec between press and release, should not trigger based on
        // default 250ms.
        FCITX_ASSERT(!testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Shift_L"), false));
        std::this_thread::sleep_until(std::chrono::steady_clock::now() +
                                      std::chrono::seconds(1));
        FCITX_ASSERT(!testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Shift+Shift_L"), true));
        FCITX_ASSERT(instance.inputMethod(ic) == "testim");

        // Some other key pressed between shift, should not trigger.
        FCITX_ASSERT(!testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Shift_L"), false));
        FCITX_ASSERT(!testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Shift+A"), false));
        FCITX_ASSERT(!testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Shift+Shift_L"), true));
        FCITX_ASSERT(instance.inputMethod(ic) == "testim");

        // Some other modifier key pressed between shift, should not trigger.
        FCITX_ASSERT(!testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Shift_R"), false));
        FCITX_ASSERT(!testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Shift_L"), false));
        FCITX_ASSERT(!testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Shift+Shift_R"), true));
        FCITX_ASSERT(!testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Shift+Shift_L"), true));
        FCITX_ASSERT(instance.inputMethod(ic) == "testim");
    });
}

void testXkbStateMask(Instance &instance) {
    instance.eventDispatcher().schedule([&instance]() {
        bool xkbStateMaskChanged = false;
        std::optional<std::tuple<uint32_t, uint32_t, uint32_t>> savedOldMask;
        std::optional<std::tuple<uint32_t, uint32_t, uint32_t>> savedNewMask;
        auto connection = instance.connect<Instance::XkbStateMaskChanged>(
            [&](const std::string &event,
                std::optional<std::tuple<uint32_t, uint32_t, uint32_t>> oldMask,
                std::optional<std::tuple<uint32_t, uint32_t, uint32_t>>
                    newMask) {
                FCITX_ASSERT(event == "testdisplay");
                savedOldMask = oldMask;
                savedNewMask = newMask;
                xkbStateMaskChanged = true;
            });

        instance.updateXkbStateMask("testdisplay", 1, 2, 3);
        FCITX_ASSERT(xkbStateMaskChanged);
        FCITX_ASSERT(savedOldMask == std::nullopt);
        FCITX_ASSERT(savedNewMask == std::make_tuple(1, 2, 3));
        FCITX_ASSERT(instance.xkbStateMask("testdisplay") ==
                     std::make_tuple(1, 2, 3));
        FCITX_ASSERT(instance.xkbStateMask("baddisplay") == std::nullopt);

        xkbStateMaskChanged = false;
        instance.updateXkbStateMask("testdisplay", 1, 2, 3);
        FCITX_ASSERT(!xkbStateMaskChanged);

        instance.clearXkbStateMask("testdisplay");
        FCITX_ASSERT(xkbStateMaskChanged);
        FCITX_ASSERT(savedOldMask == std::make_tuple(1, 2, 3));
        FCITX_ASSERT(savedNewMask == std::nullopt);
    });
}

#ifdef ENABLE_KEYBOARD
// A frontend without a global xkb state (e.g. ibus frontend under GNOME
// Wayland) only reports modifiers through the key states. The modifier used by
// the switching hotkey must not stay depressed in the custom xkb state.
void testCustomXkbModifierReleaseWithoutGlobalState(Instance &instance) {
    instance.eventDispatcher().schedule([&instance]() {
        // The default trigger key is platform dependent (Control+Shift_L on
        // macOS); the regression needs a non-modifier key pressed with Control.
        RawConfig savedConfig;
        instance.globalConfig().save(savedConfig);
        RawConfig triggerConfig;
        triggerConfig.setValueByPath("Hotkey/TriggerKeys/0", "Control+space");
        instance.globalConfig().load(triggerConfig, /*partial=*/true);

        auto group = instance.inputMethodManager().currentGroup();
        group.inputMethodList().clear();
        group.inputMethodList().push_back(InputMethodGroupItem("keyboard-us"));
        group.inputMethodList().push_back(
            InputMethodGroupItem("testim").setLayout("fr"));
        group.setDefaultLayout("us");
        instance.inputMethodManager().setGroup(std::move(group));

        std::vector<Key> imKeys;
        auto *testim = instance.addonManager().addon("testim");
        testim->call<ITestIM::setHandler>(
            [&imKeys](const InputMethodEntry &, KeyEvent &keyEvent) {
                if (!keyEvent.isRelease()) {
                    imKeys.push_back(keyEvent.key());
                }
            });

        auto *testfrontend = instance.addonManager().addon("testfrontend");
        auto uuid =
            testfrontend->call<ITestFrontend::createInputContext>("testapp");
        auto *ic = instance.inputContextManager().findByUUID(uuid);
        FCITX_ASSERT(ic);
        FCITX_ASSERT(instance.inputMethod(ic) == "keyboard-us");

        // evdev keycodes + 8, symbols as translated by the "us" system layout.
        constexpr int controlL = 37;
        constexpr int space = 65;
        constexpr int q = 24;
        const KeyStates ctrl{KeyState::Ctrl};
        auto send = [&](KeySym sym, KeyStates states, int code,
                        bool isRelease) {
            return testfrontend->call<ITestFrontend::sendKeyEvent>(
                uuid, Key(sym, states, code), isRelease);
        };

        send(FcitxKey_Control_L, KeyStates(), controlL, false);
        FCITX_ASSERT(send(FcitxKey_space, ctrl, space, false));
        FCITX_ASSERT(instance.inputMethod(ic) == "testim");
        send(FcitxKey_space, ctrl, space, true);
        send(FcitxKey_Control_L, ctrl, controlL, true);

        // Q position on fr is "a", with no modifier left over.
        imKeys.clear();
        send(FcitxKey_q, KeyStates(), q, false);
        send(FcitxKey_q, KeyStates(), q, true);
        FCITX_ASSERT(imKeys.size() == 1) << imKeys.size();
        FCITX_ASSERT(imKeys[0].check(Key(FcitxKey_a))) << imKeys[0].toString();

        testim->call<ITestIM::setHandler>(nullptr);
        testfrontend->call<ITestFrontend::destroyInputContext>(uuid);
        instance.globalConfig().load(savedConfig);
    });
}
#endif

void testInputMethodListOverlay(Instance &instance, const bool &lazyLoaded) {
    instance.eventDispatcher().schedule([&instance, &lazyLoaded]() {
        RawConfig savedConfig;
        instance.globalConfig().save(savedConfig);

        FCITX_ASSERT(instance.globalConfig().showInputMethodList() ==
                     !(isAndroid() || isIOS()));

        auto loadConfig = [&](bool compact, bool skipFirst, bool showInfo,
                              bool showList = true, bool showFirst = true) {
            RawConfig config;
            config.setValueByPath("Hotkey/TriggerKeys/0", "Control+space");
            config.setValueByPath("Hotkey/AltTriggerKeys/0", "Shift_L");
            config.setValueByPath("Hotkey/EnumerateForwardKeys/0",
                                  "Control+Shift+space");
            config.setValueByPath("Hotkey/EnumerateSkipFirst",
                                  skipFirst ? "True" : "False");
            config.setValueByPath("Behavior/ShowInputMethodInformation",
                                  showInfo ? "True" : "False");
            config.setValueByPath("Behavior/ShowInputMethodList",
                                  showList ? "True" : "False");
            config.setValueByPath("Behavior/CompactInputMethodInformation",
                                  compact ? "True" : "False");
            config.setValueByPath("Behavior/ShowFirstInputMethodInformation",
                                  showFirst ? "True" : "False");
            instance.globalConfig().load(config, /*partial=*/true);
        };

        auto &imManager = instance.inputMethodManager();
        auto *testfrontend = instance.addonManager().addon("testfrontend");
        auto uuid =
            testfrontend->call<ITestFrontend::createInputContext>("testapp");
        auto *ic = instance.inputContextManager().findByUUID(uuid);
        FCITX_ASSERT(ic);
        ic->focusIn();

        // 1. Compact mode with ShowInputMethodList = true -> Toggle,
        // AltTrigger, and Enumerate all display Horizontal label list.
        loadConfig(/*compact=*/true, /*skipFirst=*/false, /*showInfo=*/true,
                   /*showList=*/true);
        {
            auto group = imManager.currentGroup();
            group.inputMethodList().clear();
            group.inputMethodList().emplace_back("testim-label1");
            group.inputMethodList().emplace_back("testim-label2");
            group.setDefaultInputMethod("testim-label2");
            imManager.setGroup(std::move(group));
        }
        instance.setCurrentInputMethod(ic, "testim-label1", false);

        FCITX_ASSERT(testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Control+space"), false));
        testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Control+Control_L"), true);
        FCITX_ASSERT(instance.inputMethod(ic) == "testim-label2");
        auto overlayCandidates = [&]() -> std::shared_ptr<CandidateList> {
            auto overlay = ic->inputPanel().overlay();
            return overlay ? overlay->candidateList() : nullptr;
        };
        FCITX_ASSERT(ic->inputPanel().overlayMessage().empty());
        auto list = overlayCandidates();
        FCITX_ASSERT(list);
        FCITX_ASSERT(list->layoutHint() == CandidateLayoutHint::Horizontal);
        FCITX_ASSERT(list->size() == 2);
        FCITX_ASSERT(list->cursorIndex() == 1);
        FCITX_ASSERT(list->label(0).empty());
        FCITX_ASSERT(list->candidate(0).text().toString() == "L1");
        FCITX_ASSERT(list->candidate(1).text().toString() == "L2");

        // AltTrigger also shows list overlay.
        testfrontend->call<ITestFrontend::sendKeyEvent>(uuid, Key("Shift_L"),
                                                        false);
        testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Shift+Shift_L"), true);
        FCITX_ASSERT(instance.inputMethod(ic) == "testim-label1");
        list = overlayCandidates();
        FCITX_ASSERT(list);
        FCITX_ASSERT(list->cursorIndex() == 0);

        // Typing a non-modifier key actively hides our overlay.
        testfrontend->call<ITestFrontend::sendKeyEvent>(uuid, Key("a"), false);
        FCITX_ASSERT(!ic->inputPanel().overlay());
        FCITX_ASSERT(ic->inputPanel().overlayMessage().empty());

        // Clicking a candidate in overlay switches IM.
        FCITX_ASSERT(testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Control+Shift+space"), false));
        FCITX_ASSERT(instance.inputMethod(ic) == "testim-label2");
        list = overlayCandidates();
        FCITX_ASSERT(list);
        FCITX_ASSERT(list->cursorIndex() == 1);
        list->candidate(0).select(ic);
        FCITX_ASSERT(instance.inputMethod(ic) == "testim-label1");
        testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Control+Shift+Shift_L"), true);
        testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Control+Control_L"), true);

        // 2. ShowInputMethodList = false falls back to old single-line overlay
        // for both Toggle and Enumerate.
        loadConfig(/*compact=*/true, /*skipFirst=*/false, /*showInfo=*/true,
                   /*showList=*/false);
        FCITX_ASSERT(testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Control+space"), false));
        testfrontend->call<ITestFrontend::sendKeyEvent>(
            uuid, Key("Control+Control_L"), true);
        FCITX_ASSERT(instance.inputMethod(ic) == "testim-label2");
        FCITX_ASSERT(ic->inputPanel().overlayMessage().toString() == "L2");
        FCITX_ASSERT(!overlayCandidates());

        instance.enumerate(true);
        FCITX_ASSERT(instance.inputMethod(ic) == "testim-label1");
        FCITX_ASSERT(ic->inputPanel().overlayMessage().toString() == "L1");
        FCITX_ASSERT(!overlayCandidates());

        // 3. Non-compact mode (full names) -> Vertical list with full names.
        loadConfig(/*compact=*/false, /*skipFirst=*/false, /*showInfo=*/true,
                   /*showList=*/true);
        {
            auto group = imManager.currentGroup();
            group.inputMethodList().clear();
            group.inputMethodList().emplace_back("keyboard-us");
            group.inputMethodList().emplace_back("testim-label1");
            group.inputMethodList().emplace_back("testim-label2");
            group.setDefaultInputMethod("testim-label1");
            imManager.setGroup(std::move(group));
        }
        instance.setCurrentInputMethod(ic, "keyboard-us", false);
        instance.enumerate(true);
        FCITX_ASSERT(instance.inputMethod(ic) == "testim-label1");
        FCITX_ASSERT(ic->inputPanel().overlayMessage().empty());
        list = overlayCandidates();
        FCITX_ASSERT(list);
        FCITX_ASSERT(list->layoutHint() == CandidateLayoutHint::Vertical);
        FCITX_ASSERT(list->size() == 3);
        FCITX_ASSERT(list->cursorIndex() == 1);
        FCITX_ASSERT(list->candidate(0).text().toString() ==
                     "Test IM keyboard");
        FCITX_ASSERT(list->candidate(1).text().toString() == "Test IM Label 1");
        FCITX_ASSERT(list->candidate(2).text().toString() == "Test IM Label 2");

        // 4. Compact mode stays Horizontal; entries without a label fall back
        // to their name individually.
        loadConfig(/*compact=*/true, /*skipFirst=*/false, /*showInfo=*/true,
                   /*showList=*/true);
        instance.enumerate(true);
        FCITX_ASSERT(instance.inputMethod(ic) == "testim-label2");
        list = overlayCandidates();
        FCITX_ASSERT(list);
        FCITX_ASSERT(list->layoutHint() == CandidateLayoutHint::Horizontal);
        FCITX_ASSERT(list->size() == 3);
        FCITX_ASSERT(list->cursorIndex() == 2);
        FCITX_ASSERT(list->candidate(0).text().toString() ==
                     "Test IM keyboard");
        FCITX_ASSERT(list->candidate(1).text().toString() == "L1");
        FCITX_ASSERT(list->candidate(2).text().toString() == "L2");

        // 5. EnumerateSkipFirst omits the first IM on Enumerate, but keeps it
        // on Toggle.
        loadConfig(/*compact=*/true, /*skipFirst=*/true, /*showInfo=*/true,
                   /*showList=*/true);
        instance.enumerate(true);
        FCITX_ASSERT(instance.inputMethod(ic) == "testim-label1");
        FCITX_ASSERT(ic->inputPanel().overlayMessage().empty());
        list = overlayCandidates();
        FCITX_ASSERT(list);
        FCITX_ASSERT(list->layoutHint() == CandidateLayoutHint::Horizontal);
        FCITX_ASSERT(list->size() == 2);
        FCITX_ASSERT(list->cursorIndex() == 0);
        FCITX_ASSERT(list->candidate(0).text().toString() == "L1");
        FCITX_ASSERT(list->candidate(1).text().toString() == "L2");

        instance.toggle();
        FCITX_ASSERT(instance.inputMethod(ic) == "keyboard-us");
        list = overlayCandidates();
        FCITX_ASSERT(list);
        FCITX_ASSERT(list->size() == 3);
        FCITX_ASSERT(list->cursorIndex() == 0);

        // 6. ShowFirstInputMethodInformation = false suppresses list on Toggle
        // back to first IM.
        loadConfig(/*compact=*/true, /*skipFirst=*/false, /*showInfo=*/true,
                   /*showList=*/true, /*showFirst=*/false);
        instance.toggle();
        FCITX_ASSERT(instance.inputMethod(ic) == "testim-label1");
        FCITX_ASSERT(overlayCandidates());
        ic->inputPanel().reset();
        instance.toggle();
        FCITX_ASSERT(instance.inputMethod(ic) == "keyboard-us");
        FCITX_ASSERT(!ic->inputPanel().overlay());

        // 7. Third-party overlay must not be clobbered when user types a key.
        auto customList = std::make_unique<DisplayOnlyCandidateList>();
        customList->setContent(std::vector<std::string>{"Custom"});
        auto thirdPartyOverlay = std::make_unique<InputPanelOverlay>();
        thirdPartyOverlay->setMessage(Text("CustomTitle"))
            .setCandidateList(std::move(customList));
        ic->inputPanel().setOverlay(std::move(thirdPartyOverlay));
        testfrontend->call<ITestFrontend::sendKeyEvent>(uuid, Key("a"), false);
        FCITX_ASSERT(ic->inputPanel().overlayMessage().toString() ==
                     "CustomTitle");
        FCITX_ASSERT(overlayCandidates());
        ic->inputPanel().reset();

        // 8. ShowInputMethodInformation = false suppresses switching overlay,
        // while showInputPanelOverlay still displays message + candidate list.
        loadConfig(/*compact=*/true, /*skipFirst=*/false, /*showInfo=*/false,
                   /*showList=*/true);
        instance.enumerate(true);
        FCITX_ASSERT(instance.inputMethod(ic) == "testim-label1");
        FCITX_ASSERT(!ic->inputPanel().overlay());
        FCITX_ASSERT(ic->inputPanel().overlayMessage().empty());

        auto customCandidates = std::make_unique<DisplayOnlyCandidateList>();
        customCandidates->setContent(
            std::vector<std::string>{"Item 1", "Item 2"});
        customCandidates->setCursorIndex(1);
        auto customOverlay = std::make_unique<InputPanelOverlay>();
        customOverlay->setMessage(Text("Custom Header"))
            .setCandidateList(std::move(customCandidates));
        instance.showInputPanelOverlay(ic, std::move(customOverlay));
        FCITX_ASSERT(ic->inputPanel().overlayMessage().toString() ==
                     "Custom Header");
        list = overlayCandidates();
        FCITX_ASSERT(list);
        FCITX_ASSERT(list->size() == 2);
        FCITX_ASSERT(list->cursorIndex() == 1);
        FCITX_ASSERT(list->candidate(0).text().toString() == "Item 1");
        FCITX_ASSERT(list->candidate(1).text().toString() == "Item 2");

        testfrontend->call<ITestFrontend::sendKeyEvent>(uuid, Key("a"), false);
        FCITX_ASSERT(ic->inputPanel().overlayMessage().empty());
        FCITX_ASSERT(!ic->inputPanel().overlay());

        // 9. Synchronous InputContextUpdateUI watchers:
        // (a) Replacing overlay directly during showInputPanelOverlay must not
        //     be treated as timer-owned on cleanup.
        // (b) Installing a new timed overlay via showInputPanelOverlay during
        //     cleanup must preserve ownership so it can still be dismissed.
        {
            std::shared_ptr<const InputPanelOverlay> replacementPtr;
            auto watcher = instance.watchEvent(
                EventType::InputContextUpdateUI, EventWatcherPhase::Default,
                [ic, &replacementPtr](Event &event) {
                    auto &uiEvent =
                        static_cast<InputContextUpdateUIEvent &>(event);
                    if (uiEvent.inputContext() == ic &&
                        uiEvent.component() ==
                            UserInterfaceComponent::InputPanel &&
                        !replacementPtr) {
                        auto replacement =
                            std::make_unique<DisplayOnlyCandidateList>();
                        replacement->setContent(
                            std::vector<std::string>{"Replaced"});
                        auto replacementOverlay =
                            std::make_unique<InputPanelOverlay>();
                        replacementOverlay->setCandidateList(
                            std::move(replacement));
                        ic->inputPanel().setOverlay(
                            std::move(replacementOverlay));
                        replacementPtr = ic->inputPanel().overlay();
                    }
                });
            auto initialCandidates =
                std::make_unique<DisplayOnlyCandidateList>();
            initialCandidates->setContent(std::vector<std::string>{"Initial"});
            auto initialOverlay = std::make_unique<InputPanelOverlay>();
            initialOverlay->setCandidateList(std::move(initialCandidates));
            instance.showInputPanelOverlay(ic, std::move(initialOverlay));
            FCITX_ASSERT(replacementPtr);
            FCITX_ASSERT(ic->inputPanel().overlay() == replacementPtr);
            testfrontend->call<ITestFrontend::sendKeyEvent>(uuid, Key("a"),
                                                            false);
            FCITX_ASSERT(ic->inputPanel().overlay() == replacementPtr);
            ic->inputPanel().reset();
        }
        {
            auto initialOverlay = std::make_unique<InputPanelOverlay>();
            initialOverlay->setMessage(Text("First"));
            instance.showInputPanelOverlay(ic, std::move(initialOverlay));
            FCITX_ASSERT(ic->inputPanel().overlayMessage().toString() ==
                         "First");

            bool reinstalled = false;
            auto watcher = instance.watchEvent(
                EventType::InputContextUpdateUI, EventWatcherPhase::Default,
                [&instance, ic, &reinstalled](Event &event) {
                    auto &uiEvent =
                        static_cast<InputContextUpdateUIEvent &>(event);
                    if (uiEvent.inputContext() == ic &&
                        uiEvent.component() ==
                            UserInterfaceComponent::InputPanel &&
                        !reinstalled && !ic->inputPanel().overlay()) {
                        reinstalled = true;
                        auto nextOverlay =
                            std::make_unique<InputPanelOverlay>();
                        nextOverlay->setMessage(Text("Second"));
                        instance.showInputPanelOverlay(ic,
                                                       std::move(nextOverlay));
                    }
                });

            testfrontend->call<ITestFrontend::sendKeyEvent>(uuid, Key("a"),
                                                            false);
            FCITX_ASSERT(reinstalled);
            FCITX_ASSERT(ic->inputPanel().overlayMessage().toString() ==
                         "Second");

            testfrontend->call<ITestFrontend::sendKeyEvent>(uuid, Key("b"),
                                                            false);
            FCITX_ASSERT(!ic->inputPanel().overlay());
        }

        // 10. Inactive on-demand engines stay unloaded and format from entry
        // metadata; already-loaded inactive engines still format subMode;
        // unavailable current engine reports "(Not available)".
        {
            FCITX_ASSERT(!lazyLoaded);
            FCITX_ASSERT(!instance.addonManager().lookupAddon("lazyim"));
            FCITX_ASSERT(!instance.addonManager().lookupAddon("brokenim"));

            auto group = imManager.currentGroup();
            group.inputMethodList().clear();
            group.inputMethodList().emplace_back("testim-label1");
            group.inputMethodList().emplace_back("testim-label2");
            group.inputMethodList().emplace_back("lazyim");
            group.inputMethodList().emplace_back("brokenim");
            group.setDefaultInputMethod("testim-label2");
            imManager.setGroup(std::move(group));

            loadConfig(/*compact=*/true, /*skipFirst=*/false, /*showInfo=*/true,
                       /*showList=*/true);
            instance.setCurrentInputMethod(ic, "testim-label1", false);
            instance.setCurrentInputMethod(ic, "testim-label2", false);
            FCITX_ASSERT(!lazyLoaded);
            FCITX_ASSERT(!instance.addonManager().lookupAddon("lazyim"));
            FCITX_ASSERT(!instance.addonManager().lookupAddon("brokenim"));
            list = overlayCandidates();
            FCITX_ASSERT(list);
            FCITX_ASSERT(list->size() == 4);
            FCITX_ASSERT(list->cursorIndex() == 1);
            FCITX_ASSERT(list->candidate(0).text().toString() == "L1");
            FCITX_ASSERT(list->candidate(1).text().toString() == "L2");
            FCITX_ASSERT(list->candidate(2).text().toString() == "LZ");
            FCITX_ASSERT(list->candidate(3).text().toString() == "BK");

            loadConfig(/*compact=*/false, /*skipFirst=*/false,
                       /*showInfo=*/true, /*showList=*/true);
            instance.setCurrentInputMethod(ic, "testim-label1", false);
            FCITX_ASSERT(!lazyLoaded);
            FCITX_ASSERT(!instance.addonManager().lookupAddon("lazyim"));
            list = overlayCandidates();
            FCITX_ASSERT(list);
            FCITX_ASSERT(list->size() == 4);
            FCITX_ASSERT(list->cursorIndex() == 0);
            FCITX_ASSERT(list->candidate(2).text().toString() == "Lazy IM");
            FCITX_ASSERT(list->candidate(3).text().toString() == "Broken IM");

            // Activating lazyim loads it and exposes subMode/subModeLabel even
            // when later inactive.
            instance.setCurrentInputMethod(ic, "lazyim", false);
            FCITX_ASSERT(lazyLoaded);
            FCITX_ASSERT(instance.addonManager().lookupAddon("lazyim"));
            list = overlayCandidates();
            FCITX_ASSERT(list);
            FCITX_ASSERT(list->cursorIndex() == 2);
            FCITX_ASSERT(list->candidate(2).text().toString() ==
                         "Lazy IM (Sub)");
            FCITX_ASSERT(list->candidate(3).text().toString() == "Broken IM");

            loadConfig(/*compact=*/true, /*skipFirst=*/false, /*showInfo=*/true,
                       /*showList=*/true);
            instance.setCurrentInputMethod(ic, "testim-label2", false);
            list = overlayCandidates();
            FCITX_ASSERT(list);
            FCITX_ASSERT(list->cursorIndex() == 1);
            FCITX_ASSERT(list->candidate(2).text().toString() == "LZSub");
            FCITX_ASSERT(list->candidate(3).text().toString() == "BK");

            // Switching to an unavailable current engine keeps the warning.
            instance.setCurrentInputMethod(ic, "brokenim", false);
            FCITX_ASSERT(!instance.addonManager().lookupAddon("brokenim"));
            list = overlayCandidates();
            FCITX_ASSERT(list);
            FCITX_ASSERT(list->cursorIndex() == 3);
            FCITX_ASSERT(list->candidate(2).text().toString() == "LZSub");
            FCITX_ASSERT(list->candidate(3).text().toString() ==
                         "Broken IM (Not available)");
        }

        testfrontend->call<ITestFrontend::destroyInputContext>(uuid);
        instance.globalConfig().load(savedConfig);
    });
}

} // namespace

int main() {
    auto lazyDataDir = setupLazyTestIMDataDir();
    setupTestingEnvironmentPath(FCITX5_BINARY_DIR, {"bin"},
                                {"test", lazyDataDir});

    bool lazyLoaded = false;
    LazyIMFactory lazyFactory(lazyLoaded);
    StaticAddonRegistry staticRegistry = {{"lazyim", &lazyFactory}};

    char arg0[] = "testinstance";
    char arg1[] = "--disable=all";
    char arg2[] = "--enable=testim,testfrontend,lazyim,brokenim";
    char arg3[] = "--option=name1=opt1a:opt1b,name2=opt2a:opt2b";
    char *argv[] = {arg0, arg1, arg2, arg3};
    Instance instance(FCITX_ARRAY_SIZE(argv), argv);
    instance.addonManager().registerDefaultLoader(&staticRegistry);
    FCITX_ASSERT(instance.addonManager().addonOptions("name1") ==
                 std::vector<std::string>{"opt1a", "opt1b"});
    FCITX_ASSERT(instance.addonManager().addonOptions("name2") ==
                 std::vector<std::string>{"opt2a", "opt2b"});
    FCITX_ASSERT(instance.addonManager().addonOptions("name3") ==
                 std::vector<std::string>{});
    testCheckUpdate(instance);
    testReloadGlobalConfig(instance);
    testSetGroupDefaultInputMethod(instance);
    testModifierOnlyHotkey(instance);
    testXkbStateMask(instance);
#ifdef ENABLE_KEYBOARD
    testCustomXkbModifierReleaseWithoutGlobalState(instance);
#endif
    testInputMethodListOverlay(instance, lazyLoaded);
    instance.eventDispatcher().schedule([&instance]() { instance.exit(); });
    instance.exec();
    return 0;
}
