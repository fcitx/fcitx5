/*
 * SPDX-FileCopyrightText: 2016-2016 CSSlayer <wengxt@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 */

#include <array>
#include <cstddef>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include "fcitx-utils/capabilityflags.h"
#include "fcitx-utils/eventdispatcher.h"
#include "fcitx-utils/log.h"
#include "fcitx-utils/macros.h"
#include "fcitx-utils/testing.h"
#include "fcitx/addonmanager.h"
#include "fcitx/candidatelist.h"
#include "fcitx/event.h"
#include "fcitx/focusgroup.h"
#include "fcitx/inputcontext.h"
#include "fcitx/inputcontextmanager.h"
#include "fcitx/inputcontextproperty.h"
#include "fcitx/inputpanel.h"
#include "fcitx/instance.h"
#include "fcitx/text.h"
#include "fcitx/userinterface.h"
#include "testdir.h"
#include "testfrontend_public.h"

#define TEST_FOCUS(ARGS...)                                                    \
    do {                                                                       \
        bool focus_result[] = {ARGS};                                          \
        for (size_t i = 0; i < FCITX_ARRAY_SIZE(focus_result); i++) {          \
            FCITX_ASSERT(ic[i]->hasFocus() == focus_result[i]);                \
        }                                                                      \
    } while (0)

using namespace fcitx;

class TestInputContext : public InputContext {
public:
    TestInputContext(InputContextManager &manager,
                     const std::string &program = {})
        : InputContext(manager, program) {}

    ~TestInputContext() {
        if (!destroyed_) {
            destroy();
        }
    }

    void manualDestroy() {
        destroy();
        destroyed_ = true;
    }

    const char *frontend() const override { return "test"; }

    void commitStringImpl(const std::string & /*text*/) override {}
    void deleteSurroundingTextImpl(int /*offset*/,
                                   unsigned int /*size*/) override {}
    void forwardKeyImpl(const ForwardKeyEvent & /*key*/) override {}
    void updatePreeditImpl() override {}

private:
    bool destroyed_ = false;
};

class TestInputContextV2 : public InputContextV2 {
public:
    TestInputContextV2(InputContextManager &manager,
                       const std::string &program = {})
        : InputContextV2(manager, program) {}

    ~TestInputContextV2() { destroy(); }

    const char *frontend() const override { return "test2"; }

    void commitStringImpl(const std::string & /*text*/) override {}
    void deleteSurroundingTextImpl(int /*offset*/,
                                   unsigned int /*size*/) override {}
    void forwardKeyImpl(const ForwardKeyEvent & /*key*/) override {}
    void updatePreeditImpl() override {}
    void commitStringWithCursorImpl(const std::string &text,
                                    size_t cursor) override {
        text_ = text;
        cursor_ = cursor;
    }

    std::string text_;
    size_t cursor_;
};

class TestProperty : public InputContextProperty {
public:
    int num() const { return num_; }
    void setNum(int n) { num_ = n; }

protected:
    int num_ = 0;
};

class TestSharedProperty : public TestProperty {
public:
    bool needCopy() const override { return true; }
    void copyTo(InputContextProperty *other_) override {
        auto *other = static_cast<TestSharedProperty *>(other_);
        other->num_ = num_;
    }
};

void test_simple() {
    InputContextManager manager;

    {
        std::vector<std::unique_ptr<InputContext>> ic;
        ic.reserve(8);
        for (int i = 0; i < 8; i++) {
            ic.emplace_back(std::make_unique<TestInputContext>(manager));
        }

        ic.pop_back();
        ic.emplace_back(new TestInputContext(manager));

        FocusGroup group("", manager);
        FocusGroup group2("", manager);
        ic[2]->setFocusGroup(&group);
        ic[3]->setFocusGroup(&group);
        ic[4]->setFocusGroup(&group2);
        ic[5]->setFocusGroup(&group2);

        TEST_FOCUS(false, false, false, false, false, false, false, false);
        ic[0]->focusIn();
        TEST_FOCUS(true, false, false, false, false, false, false, false);
        ic[0]->focusOut();
        TEST_FOCUS(false, false, false, false, false, false, false, false);
        ic[2]->focusIn();
        TEST_FOCUS(false, false, true, false, false, false, false, false);
        ic[3]->focusIn();
        TEST_FOCUS(false, false, false, true, false, false, false, false);
        ic[4]->focusIn();
        TEST_FOCUS(false, false, false, true, true, false, false, false);
        ic[6]->focusIn();
        TEST_FOCUS(false, false, false, true, true, false, true, false);
        ic[7]->focusIn();
        TEST_FOCUS(false, false, false, true, true, false, true, true);
        ic[1]->focusIn();
        TEST_FOCUS(false, true, false, true, true, false, true, true);
        ic[5]->focusIn();
        TEST_FOCUS(false, true, false, true, false, true, true, true);

        ic[1]->setCapabilityFlags(CapabilityFlag::Digit);
        FCITX_ASSERT(ic[1]->capabilityFlags() == CapabilityFlag::Digit);
    }

    {
        FocusGroup group("", manager);
        auto ic1 = std::make_unique<TestInputContext>(manager);
        ic1->setFocusGroup(&group);
        ic1->focusIn();
        FCITX_ASSERT(manager.mostRecentInputContext() == ic1.get());
        ic1->manualDestroy();
        FCITX_ASSERT(manager.mostRecentInputContext() == nullptr);

        auto ic2 = std::make_unique<TestInputContext>(manager);
        ic2->setFocusGroup(&group);
        ic2->focusIn();
        ic2->focusOut();
        FCITX_ASSERT(manager.mostRecentInputContext() == ic2.get());
        ic2->manualDestroy();
        FCITX_ASSERT(manager.mostRecentInputContext() == nullptr);
    }

    {
        std::vector<std::unique_ptr<InputContext>> ic;
        ic.emplace_back(new TestInputContext(manager, "Firefox"));
        ic.emplace_back(new TestInputContext(manager, "Firefox"));
        ic.emplace_back(new TestInputContext(manager, "Chrome"));

        SimpleInputContextPropertyFactory<TestSharedProperty> testsharedFactory;
        FactoryFor<TestProperty> testFactory(
            [](InputContext &) { return new TestProperty; });
        FCITX_ASSERT(manager.registerProperty("shared", &testsharedFactory));
        FCITX_ASSERT(manager.registerProperty("property", &testFactory));

        ic.emplace_back(new TestInputContext(manager, "Chrome"));

        std::array<const char *, 2> slot{{"shared", "property"}};
        auto check = [&ic, &slot](auto expect) {
            int idx = 0;
            for (const auto *s : slot) {
                int idx2 = 0;
                for (auto &context : ic) {
                    FCITX_ASSERT(context->propertyAs<TestProperty>(s)->num() ==
                                 expect[idx][idx2]);
                    idx2++;
                }
                idx++;
            }
        };

        {
            int expect[][4] = {
                {0, 0, 0, 0},
                {0, 0, 0, 0},
            };
            check(expect);
        }

        ic[0]->propertyAs<TestProperty>(slot[0])->setNum(1);
        ic[0]->propertyAs<TestProperty>(slot[1])->setNum(2);
        ic[0]->updateProperty(slot[0]);
        ic[0]->updateProperty(slot[1]);
        {
            int expect[][4] = {
                {1, 0, 0, 0},
                {2, 0, 0, 0},
            };
            check(expect);
        }
        manager.setPropertyPropagatePolicy(PropertyPropagatePolicy::Program);
        ic[0]->updateProperty(slot[0]);
        ic[0]->updateProperty(slot[1]);
        {
            int expect[][4] = {
                {1, 1, 0, 0},
                {2, 0, 0, 0},
            };
            check(expect);
        }
        manager.setPropertyPropagatePolicy(PropertyPropagatePolicy::All);
        ic[0]->updateProperty(slot[0]);
        ic[0]->updateProperty(slot[1]);
        {
            int expect[][4] = {
                {1, 1, 1, 1},
                {2, 0, 0, 0},
            };
            check(expect);
        }
        ic.emplace_back(new TestInputContext(manager, "Firefox"));
        FCITX_ASSERT(ic.back()->propertyAs<TestProperty>(slot[0])->num() == 1);
        FCITX_ASSERT(ic.back()->propertyAs<TestProperty>(slot[1])->num() == 0);
        manager.setPropertyPropagatePolicy(PropertyPropagatePolicy::Program);
        {
            ic[3]->propertyAs<TestProperty>(slot[0])->setNum(3);
            ic[3]->updateProperty(slot[0]);
            int expect[][5] = {
                {1, 1, 3, 3, 1},
                {2, 0, 0, 0, 0},
            };
            check(expect);
        }
    }
}

void test_property() {
    InputContextManager manager;
    FactoryFor<TestProperty> testFactory(
        [](InputContext &) { return new TestProperty; });
    manager.registerProperty("test", &testFactory);
    std::vector<std::unique_ptr<InputContext>> ic;
    ic.emplace_back(new TestInputContext(manager, "Firefox"));
    auto *testProperty = ic[0]->propertyFor(&testFactory);
    FCITX_ASSERT(testProperty->num() == 0);
    FCITX_ASSERT(testFactory.registered());
    testFactory.unregister();
    FCITX_ASSERT(!testFactory.registered());

    manager.registerProperty("test", &testFactory);
    auto *testProperty2 = ic[0]->propertyFor(&testFactory);
    FCITX_ASSERT(testProperty2->num() == 0);
}

void test_preedit_override() {
    InputContextManager manager;
    auto ic = std::make_unique<TestInputContext>(manager, "Firefox");
    ic->setCapabilityFlags(CapabilityFlag::Preedit);
    FCITX_ASSERT(ic->capabilityFlags().test(CapabilityFlag::Preedit));
    ic->setEnablePreedit(false);
    FCITX_ASSERT(!ic->capabilityFlags().test(CapabilityFlag::Preedit));
    manager.setPreeditEnabledByDefault(false);
    ic = std::make_unique<TestInputContext>(manager, "Firefox");
    FCITX_ASSERT(!ic->capabilityFlags().test(CapabilityFlag::Preedit));
    ic->setCapabilityFlags(CapabilityFlag::Preedit);
    FCITX_ASSERT(!ic->capabilityFlags().test(CapabilityFlag::Preedit));
    ic->setEnablePreedit(true);
    FCITX_ASSERT(ic->capabilityFlags().test(CapabilityFlag::Preedit));
}

void test_event_blocking() {
    InputContextManager manager;
    auto ic = std::make_unique<TestInputContext>(manager, "Firefox");
    ic->setCapabilityFlags(CapabilityFlag::Preedit);
    ic->commitString("ABC");

    FCITX_ASSERT(!ic->hasPendingEvents());
    FCITX_ASSERT(!ic->hasPendingEventsStrictOrder());

    ic->setBlockEventToClient(true);
    ic->commitString("ABC");
    FCITX_ASSERT(ic->hasPendingEvents());
    FCITX_ASSERT(ic->hasPendingEventsStrictOrder());

    ic->setBlockEventToClient(false);
    FCITX_ASSERT(!ic->hasPendingEvents());
    FCITX_ASSERT(!ic->hasPendingEventsStrictOrder());

    ic->setBlockEventToClient(true);
    ic->commitString("ABC");
    ic->updatePreedit();
    FCITX_ASSERT(ic->hasPendingEvents());
    FCITX_ASSERT(ic->hasPendingEventsStrictOrder());

    ic->setBlockEventToClient(false);
    FCITX_ASSERT(!ic->hasPendingEvents());
    FCITX_ASSERT(!ic->hasPendingEventsStrictOrder());

    ic->setBlockEventToClient(true);
    ic->inputPanel().setClientPreedit(Text("abc"));
    ic->updatePreedit();
    FCITX_ASSERT(ic->hasPendingEvents());
    FCITX_ASSERT(ic->hasPendingEventsStrictOrder());

    ic->setBlockEventToClient(false);
    FCITX_ASSERT(!ic->hasPendingEvents());
    FCITX_ASSERT(!ic->hasPendingEventsStrictOrder());

    ic->setBlockEventToClient(true);
    ic->inputPanel().reset();
    ic->updatePreedit();
    FCITX_ASSERT(ic->hasPendingEvents());
    FCITX_ASSERT(!ic->hasPendingEventsStrictOrder());
}

void test_overlay_panel() {
    InputContextManager manager;
    auto ic = std::make_unique<TestInputContext>(manager, "Firefox");
    auto &panel = ic->inputPanel();

    FCITX_ASSERT(panel.empty());
    FCITX_ASSERT(panel.overlayMessage().empty());
    FCITX_ASSERT(!panel.overlay());
    FCITX_ASSERT(!panel.candidateListForDisplay());

    auto candidates = std::make_unique<DisplayOnlyCandidateList>();
    candidates->setContent(std::vector<std::string>{"Group 1", "Group 2"});
    candidates->setCursorIndex(1);
    candidates->setLayoutHint(CandidateLayoutHint::Vertical);
    auto overlay = std::make_unique<InputPanelOverlay>();
    overlay->setMessage(Text("Switch group"))
        .setCandidateList(std::move(candidates));
    FCITX_ASSERT(!overlay->empty());
    panel.setOverlay(std::move(overlay));

    FCITX_ASSERT(panel.empty());
    FCITX_ASSERT(panel.overlayMessage().toString() == "Switch group");
    auto currentOverlay = panel.overlay();
    FCITX_ASSERT(currentOverlay);
    FCITX_ASSERT(currentOverlay->message().toString() == "Switch group");
    FCITX_ASSERT(currentOverlay->candidateList());
    FCITX_ASSERT(panel.candidateListForDisplay() ==
                 currentOverlay->candidateList());
    FCITX_ASSERT(currentOverlay->candidateList()->size() == 2);
    FCITX_ASSERT(currentOverlay->candidateList()->cursorIndex() == 1);
    FCITX_ASSERT(currentOverlay->candidateList()->layoutHint() ==
                 CandidateLayoutHint::Vertical);
    FCITX_ASSERT(
        currentOverlay->candidateList()->candidate(0).text().toString() ==
        "Group 1");
    FCITX_ASSERT(
        currentOverlay->candidateList()->candidate(1).text().toString() ==
        "Group 2");

    // Regular content hides the overlay from candidateListForDisplay(), while
    // preserving overlay() until reset.
    panel.setAuxUp(Text("Regular aux"));
    FCITX_ASSERT(!panel.empty());
    FCITX_ASSERT(panel.overlay());
    FCITX_ASSERT(!panel.candidateListForDisplay());

    auto regularCandidates = std::make_unique<DisplayOnlyCandidateList>();
    regularCandidates->setContent(std::vector<std::string>{"Cand 1"});
    panel.setCandidateList(std::move(regularCandidates));
    FCITX_ASSERT(panel.candidateListForDisplay() == panel.candidateList());

    panel.reset();
    FCITX_ASSERT(panel.empty());
    FCITX_ASSERT(panel.overlayMessage().empty());
    FCITX_ASSERT(!panel.overlay());
    FCITX_ASSERT(!panel.candidateListForDisplay());

    // Legacy setOverlayMessage replaces overlay atomically and clears when
    // empty.
    panel.setOverlayMessage(Text("Legacy message"));
    FCITX_ASSERT(panel.overlayMessage().toString() == "Legacy message");
    FCITX_ASSERT(panel.overlay());
    FCITX_ASSERT(panel.overlay()->message().toString() == "Legacy message");
    FCITX_ASSERT(!panel.overlay()->candidateList());
    panel.setOverlayMessage(Text());
    FCITX_ASSERT(!panel.overlay());

    // Passing nullptr or an empty overlay clears any existing overlay.
    panel.setOverlayMessage(Text("Temp"));
    FCITX_ASSERT(panel.overlay());
    panel.setOverlay(nullptr);
    FCITX_ASSERT(!panel.overlay());

    panel.setOverlayMessage(Text("Temp 2"));
    FCITX_ASSERT(panel.overlay());
    panel.setOverlay(std::make_unique<InputPanelOverlay>());
    FCITX_ASSERT(!panel.overlay());
}

void scheduleEvent(EventDispatcher *dispatcher, Instance *instance) {
    dispatcher->schedule([dispatcher, instance]() {
        auto *testfrontend = instance->addonManager().addon("testfrontend");
        auto uuid =
            testfrontend->call<ITestFrontend::createInputContext>("testapp");
        auto *ic = instance->inputContextManager().findByUUID(uuid);
        FCITX_ASSERT(ic);
        {
            bool customUICallbackCalled = false;
            ic->inputPanel().setCustomInputPanelCallback(
                [&customUICallbackCalled](InputContext *) {
                    customUICallbackCalled = true;
                });
            ic->updateUserInterface(UserInterfaceComponent::InputPanel, true);
            FCITX_ASSERT(customUICallbackCalled);

            customUICallbackCalled = false;
            ic->inputPanel().reset();
            ic->updateUserInterface(UserInterfaceComponent::InputPanel, true);
            FCITX_ASSERT(!customUICallbackCalled);
        }
        {
            ic->setCapabilityFlags(CapabilityFlag::ClientSideInputPanel);
            bool customUICallbackCalled = false;
            ic->inputPanel().setCustomInputPanelCallback(
                [&customUICallbackCalled](InputContext *) {
                    customUICallbackCalled = true;
                });
            ic->updateUserInterface(UserInterfaceComponent::InputPanel, true);
            FCITX_ASSERT(customUICallbackCalled);
        }
        {
            FocusGroup group("test", instance->inputContextManager());
            ic->setFocusGroup(&group);
            ic->focusIn();
            FCITX_ASSERT(instance->mostRecentInputContext() == ic);
            bool destroyedCalled = false;
            auto watcher = instance->watchEvent(
                EventType::InputContextDestroyed, EventWatcherPhase::Default,
                [instance, ic, uuid, &destroyedCalled](Event &event) {
                    auto &icEvent = static_cast<InputContextEvent &>(event);
                    FCITX_ASSERT(icEvent.inputContext() == ic);
                    FCITX_ASSERT(instance->mostRecentInputContext() != ic);
                    FCITX_ASSERT(
                        instance->inputContextManager().findByUUID(uuid) == ic);
                    destroyedCalled = true;
                });
            testfrontend->call<ITestFrontend::destroyInputContext>(uuid);
            FCITX_ASSERT(destroyedCalled);
        }

        dispatcher->schedule([dispatcher, instance]() {
            dispatcher->detach();
            instance->exit();
        });
    });
}

void test_custom_panel() {
    char arg0[] = "testcompose";
    char arg1[] = "--disable=all";
    char arg2[] = "--enable=testfrontend,testim,testui";
    char *argv[] = {arg0, arg1, arg2};
    try {
        Instance instance(FCITX_ARRAY_SIZE(argv), argv);
        instance.addonManager().registerDefaultLoader(nullptr);
        EventDispatcher dispatcher;
        dispatcher.attach(&instance.eventLoop());
        scheduleEvent(&dispatcher, &instance);

        instance.exec();
    } catch (const InstanceQuietQuit &) {
    } catch (const std::exception &e) {
        FCITX_FATAL() << "Received exception: " << e.what();
    }
}

void test_ic_v2() {
    InputContextManager manager;
    auto ic = std::make_unique<TestInputContextV2>(manager, "Firefox");
    ic->setCapabilityFlags(CapabilityFlag::Preedit);
    ic->commitStringWithCursor("ABC", 1);

    FCITX_ASSERT(ic->text_ == "ABC");
    FCITX_ASSERT(ic->cursor_ == 1);

    ic->setBlockEventToClient(true);
    ic->commitStringWithCursor("DEF", 2);

    FCITX_ASSERT(ic->text_ == "ABC");
    FCITX_ASSERT(ic->cursor_ == 1);

    ic->setBlockEventToClient(false);

    FCITX_ASSERT(ic->text_ == "DEF");
    FCITX_ASSERT(ic->cursor_ == 2);

    bool exception = false;
    try {
        ic->commitStringWithCursor("ABC", 4);
    } catch (const std::invalid_argument &) {
        exception = true;
    }
    FCITX_ASSERT(exception);

    FCITX_ASSERT(ic->text_ == "DEF");
    FCITX_ASSERT(ic->cursor_ == 2);
}

int main() {
    setupTestingEnvironmentPath(FCITX5_BINARY_DIR, {"bin"}, {"test"});

    test_simple();
    test_property();
    test_preedit_override();
    test_event_blocking();
    test_overlay_panel();
    test_custom_panel();
    test_ic_v2();

    return 0;
}
