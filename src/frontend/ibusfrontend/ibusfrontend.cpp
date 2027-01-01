/*
 * SPDX-FileCopyrightText: 2016-2016 CSSlayer <wengxt@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 */

#include "ibusfrontend.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>
#include <format>
#include "fcitx-config/iniparser.h"
#include "fcitx-config/rawconfig.h"
#include "fcitx-utils/capabilityflags.h"
#include "fcitx-utils/dbus/bus.h"
#include "fcitx-utils/dbus/message.h"
#include "fcitx-utils/dbus/objectvtable.h"
#include "fcitx-utils/dbus/servicewatcher.h"
#include "fcitx-utils/dbus/variant.h"
#include "fcitx-utils/environ.h"
#include "fcitx-utils/event.h"
#include "fcitx-utils/eventloopinterface.h"
#include "fcitx-utils/flags.h"
#include "fcitx-utils/handlertable.h"
#include "fcitx-utils/key.h"
#include "fcitx-utils/log.h"
#include "fcitx-utils/macros.h"
#include "fcitx-utils/misc.h"
#include "fcitx-utils/rect.h"
#include "fcitx-utils/signals.h"
#include "fcitx-utils/standardpaths.h"
#include "fcitx-utils/stringutils.h"
#include "fcitx-utils/textformatflags.h"
#include "fcitx-utils/trackableobject.h"
#include "fcitx-utils/unixfd.h"
#include "fcitx-utils/utf8.h"
#include "fcitx-utils/uuid_p.h"
#include "fcitx/addonfactory.h"
#include "fcitx/addoninstance.h"
#include "fcitx/event.h"
#include "fcitx/inputcontext.h"
#include "fcitx/inputpanel.h"
#include "fcitx/instance.h"
#include "fcitx/misc_p.h"
#include "common.h"
#include "dbus_public.h"
#include "gnomeappmonitor.h"
#include "virtualinputcontext.h"

#define IBUS_INPUTMETHOD_DBUS_INTERFACE "org.freedesktop.IBus"
#define IBUS_INPUTCONTEXT_DBUS_INTERFACE "org.freedesktop.IBus.InputContext"
#define IBUS_SERVICE_DBUS_INTERFACE "org.freedesktop.IBus.Service"
#define IBUS_PANEL_SERVICE "org.freedesktop.IBus.Panel"
#define IBUS_SERVICE "org.freedesktop.IBus"
#define IBUS_PORTAL_DBUS_SERVICE "org.freedesktop.portal.IBus"
#define IBUS_PORTAL_DBUS_INTERFACE "org.freedesktop.IBus.Portal"

namespace fcitx {

namespace {

std::string getSocketPath(bool isWayland) {
    auto path = getEnvironment("IBUS_ADDRESS_FILE");
    if (path) {
        return *path;
    }
    std::string hostname = "unix";
    std::string displaynumber = "0";
    if (isWayland) {
        displaynumber = "wayland-0";
        if (auto display = getEnvironment("WAYLAND_DISPLAY")) {
            std::filesystem::path displayPath(*display);
            displaynumber = displayPath.filename().c_str();
        }
    } else if (auto displayEnv = getEnvironment("DISPLAY")) {
        std::string_view display = *displayEnv;
        auto colon = display.find(':');

        if (colon != std::string_view::npos) {
            hostname = display.substr(0, colon);
            auto displaynumberStart = display.substr(colon + 1);

            auto period = displaynumberStart.find('.');
            displaynumber = displaynumberStart.substr(0, period);
        } else {
            hostname = display;
        }
    }

    if (hostname[0] == '\0') {
        hostname = "unix";
    }

    return std::filesystem::path("ibus/bus") /
           stringutils::concat(getLocalMachineId(/*fallback=*/"machine-id"),
                               "-", hostname, "-", displaynumber);
}

std::filesystem::path getFullSocketPath(const StandardPaths &standardPath,
                                        bool isWayland) {
    return standardPath.userDirectory(StandardPathsType::Config) /
           getSocketPath(isWayland);
}

std::pair<std::string, pid_t>
getAddress(const std::filesystem::path &socketPath) {
    pid_t pid = -1;

    /* get address from env variable */
    auto address = getEnvironment("IBUS_ADDRESS");
    if (address) {
        return {*address, -1};
    }

    /* read address from ~/.config/ibus/bus/soketfile */
    UnixFD file = StandardPaths::openPath(socketPath);
    if (!file.isValid()) {
        return {};
    }
    RawConfig config;
    readFromIni(config, file.fd());
    const auto *value = config.valueByPath("IBUS_ADDRESS");
    const auto *pidValue = config.valueByPath("IBUS_DAEMON_PID");

    if (value && pidValue) {
        if (std::from_chars(pidValue->c_str(),
                            pidValue->c_str() + pidValue->size(), pid)
                .ec == std::errc()) {
            // Check if we are in flatpak, or pid is same with ourselves, or
            // another running process.
            if (isInFlatpak() || pid == getpid() || kill(pid, 0) == 0) {
                return {*value, pid};
            }
        }
    }

    return {};
}

pid_t runIBusExit() {
    pid_t child_pid = fork();
    if (child_pid == -1) {
        perror("fork");
        return -1;
    }

    /* child process */
    if (child_pid == 0) {
        char arg0[] = "ibus";
        char arg1[] = "exit";
        char *args[] = {arg0, arg1, nullptr};
        setpgid(
            child_pid,
            child_pid); // Needed so negative PIDs can kill children of /bin/sh
        execvp(args[0], args);
        perror("execl");
        _exit(1);
    }

    return child_pid;
}

std::optional<std::pair<std::string, pid_t>>
readIBusInfo(const std::filesystem::path &socketPath) {
    std::pair<std::string, pid_t> address = getAddress(socketPath);

    FCITX_IBUS_DEBUG() << "Found ibus address from file " << socketPath << ": "
                       << address;

    if (isInFlatpak()) {
        // Check the in flatpak special pid value.
        if (address.second == 0) {
            return std::nullopt;
        }
    } else {
        // It's not meaningful to compare pid from different pid namespace.
        if (address.second == getpid()) {
            return std::nullopt;
        }
    }
    if (address.first.empty() ||
        address.first.find("fcitx_random_string") != std::string::npos) {
        return std::nullopt;
    }
    return address;
}

std::optional<std::pair<std::string, pid_t>>
readIBusInfo(const std::set<std::filesystem::path> &socketPaths) {
    for (const auto &path : socketPaths) {
        auto address = readIBusInfo(path);
        if (address) {
            return address;
        }
    }
    return std::nullopt;
}

std::set<std::filesystem::path>
allSocketPaths(const StandardPaths &standardPath) {
    std::set<std::filesystem::path> paths;
    if (isInFlatpak()) {
        // Flatpak always use DISPLAY=:99, which means we will need to guess
        // what files are available.
        auto map = standardPath.locate(
            StandardPathsType::Config, "ibus/bus",
            [](const std::filesystem::path &path) {
                return path.filename().string().starts_with(
                    getLocalMachineId());
            },
            StandardPathsMode::User);

        for (const auto &item : map) {
            paths.insert(item.second);
        }

        // Make the guess that display is 0, it is the most common value that
        // people would have.
        if (paths.empty()) {
            const auto &configHome =
                standardPath.userDirectory(StandardPathsType::Config);
            if (!configHome.empty()) {
                paths.insert(
                    configHome / "ibus/bus" /
                    stringutils::concat(getLocalMachineId(), "-unix-", 0));
            }
        }
    } else {
        if (auto path = getFullSocketPath(standardPath, false); !path.empty()) {
            paths.insert(std::move(path));
        }
    }

    // Also add wayland.
    if (auto path = getFullSocketPath(standardPath, true); !path.empty()) {
        paths.insert(std::move(path));
    }
    return paths;
}

constexpr uint32_t releaseMask = (1 << 30);

using AttachmentsType = FCITX_STRING_TO_DBUS_TYPE("a{sv}");
using IBusText = FCITX_STRING_TO_DBUS_TYPE("(sa{sv}sv)");
using IBusAttrList = FCITX_STRING_TO_DBUS_TYPE("(sa{sv}av)");
using IBusAttribute = FCITX_STRING_TO_DBUS_TYPE("(sa{sv}uuuu)");
using IBusLookupTable = FCITX_STRING_TO_DBUS_TYPE("(sa{sv}uubbiavav)");

IBusAttribute makeIBusAttr(uint32_t type, uint32_t value, uint32_t start,
                           uint32_t end) {
    IBusAttribute attr;
    std::get<0>(attr) = "IBusAttribute";
    std::get<2>(attr) = type;
    std::get<3>(attr) = value;
    std::get<4>(attr) = start;
    std::get<5>(attr) = end;
    return attr;
}

IBusAttrList makeIBusAttrList() {
    IBusAttrList attrList;
    std::get<0>(attrList) = "IBusAttrList";
    return attrList;
}

IBusText makeSimpleIBusText(const std::string &str) {
    IBusText text;
    std::get<0>(text) = "IBusText";
    std::get<2>(text) = str;
    std::get<3>(text).setData(makeIBusAttrList());
    return text;
}

IBusLookupTable makeIBusLookupTable(uint32_t pageSize, uint32_t cursorPos,
                                    bool cursorVisible, bool round,
                                    CandidateLayoutHint layoutHint,
                                    const std::vector<std::string> &candidates,
                                    const std::vector<std::string> &labels) {
    IBusLookupTable table;
    std::get<0>(table) = "IBusLookupTable";
    std::get<2>(table) = pageSize;
    std::get<3>(table) = cursorPos;
    std::get<4>(table) = cursorVisible;
    std::get<5>(table) = round;

    enum IBusOrientation {
        IBUS_ORIENTATION_HORIZONTAL = 0,
        IBUS_ORIENTATION_VERTICAL = 1,
        IBUS_ORIENTATION_SYSTEM = 2,
    };
    switch (layoutHint) {
    case CandidateLayoutHint::Horizontal:
        std::get<6>(table) = IBUS_ORIENTATION_HORIZONTAL;
        break;
    case CandidateLayoutHint::NotSet:
        std::get<6>(table) = IBUS_ORIENTATION_SYSTEM;
        break;
    case CandidateLayoutHint::Vertical:
        std::get<6>(table) = IBUS_ORIENTATION_VERTICAL;
        break;
    }

    std::vector<dbus::Variant> ibus_candidates(candidates.size());
    for (const auto &candidate : candidates) {
        std::get<7>(table).emplace_back(
            dbus::Variant(makeSimpleIBusText(candidate)));
    }
    for (const auto &label : labels) {
        std::get<8>(table).emplace_back(
            dbus::Variant(makeSimpleIBusText(label)));
    }
    return table;
}

} // namespace

class IBusFrontend : public dbus::ObjectVTable<IBusFrontend> {
public:
    IBusFrontend(IBusFrontendModule *module, dbus::Bus *bus,
                 const std::string &interface)
        : module_(module), instance_(module->instance()), bus_(bus),
          watcher_(std::make_unique<dbus::ServiceWatcher>(*bus_)) {
        if (watcher_) {
            bus_->addObjectVTable("/org/freedesktop/IBus", interface, *this);
        }

        if (getDesktopType() == DesktopType::GNOME &&
            getEnvironment("XDG_SESSION_TYPE") == "wayland" && !isInFlatpak()) {
            gnomeAppMonitor_ = std::make_unique<GnomeAppMonitor>(bus_);
        }
    }

    dbus::ObjectPath createInputContext(const std::string &name);

    dbus::ServiceWatcher &serviceWatcher() { return *watcher_; }
    dbus::Bus *bus() { return bus_; }
    Instance *instance() { return module_->instance(); }

    GnomeAppMonitor *appMonitor() { return gnomeAppMonitor_.get(); }

private:
    FCITX_OBJECT_VTABLE_METHOD(createInputContext, "CreateInputContext", "s",
                               "o");

    dbus::ObjectPath createInputContextImpl(std::string sender,
                                            const std::string &program,
                                            std::optional<uint32_t> pid);

    IBusFrontendModule *module_;
    Instance *instance_;
    int icIdx_ = 0;
    dbus::Bus *bus_;
    std::unique_ptr<dbus::ServiceWatcher> watcher_;
    std::unique_ptr<GnomeAppMonitor> gnomeAppMonitor_;
};

class IBusInputContext;
class IBusService : public dbus::ObjectVTable<IBusService> {
public:
    IBusService(IBusInputContext *ic) : ic_(ic) {}

private:
    void destroyDBus();

    FCITX_OBJECT_VTABLE_METHOD(destroyDBus, "Destroy", "", "");
    IBusInputContext *ic_;
};

class IBusInputContext : public VirtualInputContextGlue,
                         public dbus::ObjectVTable<IBusInputContext> {
public:
    IBusInputContext(int id, InputContextManager &icManager, IBusFrontend *im,
                     std::string sender, const std::string &program,
                     std::optional<uint32_t> pid)
        : VirtualInputContextGlue(icManager, program),
          path_("/org/freedesktop/IBus/InputContext_" + std::to_string(id)),
          im_(im), handler_(im_->serviceWatcher().watchService(
                       sender,
                       [this](const std::string &, const std::string &,
                              const std::string &newName) {
                           if (newName.empty()) {
                               delete this;
                           }
                       })),
          name_(std::move(sender)), pid_(pid) {
        im->bus()->addObjectVTable(path().path(),
                                   IBUS_INPUTCONTEXT_DBUS_INTERFACE, *this);
        im->bus()->addObjectVTable(path().path(), IBUS_SERVICE_DBUS_INTERFACE,
                                   service_);
        created();

        if (auto *appMonitor = im_->appMonitor()) {
            connection_ = appMonitor->shellNameChanged.connect(
                [this]() { refreshVirtualInputContext(); });
        }
        refreshVirtualInputContext();

        if (!pid_.has_value()) {
            auto msg = im_->bus()->createMethodCall(
                "org.freedesktop.DBus", "/org/freedesktop/DBus",
                "org.freedesktop.DBus", "GetConnectionUnixProcessID");
            msg << name_;
            pidSlot_ = msg.callAsync(0, [this](dbus::Message &message) {
                if (message.isError()) {
                    return true;
                }
                uint32_t pid;
                message >> pid;
                pid_ = pid;
                FCITX_IBUS_DEBUG()
                    << "Pid of sender " << name_ << " is " << pid_;
                refreshVirtualInputContext();
                pidSlot_.reset();
                return true;
            });
        }
    }

    ~IBusInputContext() override { VirtualInputContextGlue::destroy(); }

    const char *frontend() const override { return "ibus"; }

    const std::string &name() const { return name_; }

    dbus::ObjectPath path() const { return path_; }

    void refreshVirtualInputContext() {
        auto *appMonitor = im_->appMonitor();
        // GNOME Shell uses a different dbus connection for ibus, so we can only
        // match it against PID, this is not reliable with in sandbox, so app
        // monitor is disabled in flatpak.
        if (appMonitor && !appMonitor->shellName().empty() &&
            pid_.has_value() && appMonitor->shellPid() == pid_) {

            if (!virtualInputContextManager_) {
                bool focus = hasFocus();
                virtualInputContextManager_ =
                    std::make_unique<VirtualInputContextManager>(
                        &im_->instance()->inputContextManager(), this,
                        appMonitor);
                virtualInputContextManager_->setRealFocus(focus);
                FCITX_IBUS_DEBUG() << "Virtual input context manager created";
            }
            appMonitor->updateState();
        } else {
            virtualInputContextManager_.reset();
        }
    }

    void commitStringDelegate(const InputContext * /*ic*/,
                              const std::string &str) override {
        IBusText text = makeSimpleIBusText(str);
        commitTextTo(name_, dbus::Variant(std::move(text)));
    }

    void updatePreeditDelegate(InputContext *ic) override {
        auto preedit =
            im_->instance()->outputFilter(ic, ic->inputPanel().clientPreedit());
        // variant : -> s, a{sv} sv
        // v -> s a? av
        dbus::Variant v;
        const auto preeditString = preedit.toString();
        IBusText text = makeSimpleIBusText(preedit.toString());

        IBusAttrList attrList = makeIBusAttrList();

        size_t offset = 0;
        bool dontCommit = true;
        for (int i = 0, e = preedit.size(); i < e; i++) {
            auto len = utf8::length(preedit.stringAt(i));
            if (preedit.formatAt(i) & TextFormatFlag::Underline) {
                std::get<2>(attrList).emplace_back(
                    makeIBusAttr(1, 1, offset, offset + len));
            }
            if (preedit.formatAt(i) & TextFormatFlag::HighLight) {
                std::get<2>(attrList).emplace_back(
                    makeIBusAttr(2, 16777215, offset, offset + len));
                std::get<2>(attrList).emplace_back(
                    makeIBusAttr(3, 0, offset, offset + len));
            }
            if (!preedit.formatAt(i).test(TextFormatFlag::DontCommit)) {
                dontCommit = false;
            }

            offset += len;
        }

        std::get<3>(text).setData(std::move(attrList));

        v.setData(std::move(text));
        uint32_t cursor = preedit.cursor() >= 0
                              ? utf8::length(preeditString, 0, preedit.cursor())
                              : 0;
        if (clientCommitPreedit_) {
            // IBUS_ENGINE_PREEDIT_CLEAR = 0
            // IBUS_ENGINE_PREEDIT_COMMIT = 1
            // as it can't do "don't" commit like fcitx, use
            // IBUS_ENGINE_PREEDIT_COMMIT unless all preedit segments are marked
            // as DontCommit.
            int mode = dontCommit ? 0 : 1;
            updatePreeditTextWithModeTo(name_, v, cursor, offset != 0, mode);
        } else {
            updatePreeditTextTo(name_, v, cursor, offset != 0);
        }
    }

    void deleteSurroundingTextDelegate(InputContext * /*ic*/, int offset,
                                       unsigned int size) override {
        if (!realFocus()) {
            return;
        }
        deleteSurroundingTextDBusTo(name_, offset, size);
    }

    void forwardKeyDelegate(InputContext * /*ic*/,
                            const ForwardKeyEvent &key) override {
        uint32_t state = static_cast<uint32_t>(key.rawKey().states());
        if (key.isRelease()) {
            state |= releaseMask;
        }

        auto code = key.rawKey().code();
        if (code) {
            code -= 8;
        }

        forwardKeyEventTo(name_, static_cast<uint32_t>(key.rawKey().sym()),
                          static_cast<uint32_t>(code), state);
        bus()->flush();
    }

    void updateClientSideUIImpl() override {
        auto *instance = im_->instance();
        auto candidateList = inputPanel().candidateList();

        std::vector<std::string> candidates, labels;
        int cursorIndex = 0;
        int pageSize = 0;
        CandidateLayoutHint layoutHint;
        if (!candidateList) {
            if (showingLookupTable_) {
            hideLookupTableTo(name_);
                showingLookupTable_ = false;
            }
            return;
        }

        pageSize = candidateList->size();
        cursorIndex = candidateList->cursorIndex();
        layoutHint = candidateList->layoutHint();

        auto processCandidate = [&](const CandidateWord& candidate, bool appendLabel, Text fallbackLabel) {
            if (candidate.isPlaceHolder()) {
                return;
            }
            Text candidateText =
            instance->outputFilter(this, candidate.textWithComment());
            candidates.emplace_back(candidateText.toString());
            if (appendLabel) {
                Text labelText = candidate.hasCustomLabel()
                                     ? candidate.customLabel()
                                     : fallbackLabel;
                labelText = instance->outputFilter(this, labelText);
                labels.emplace_back(labelText.toString());
            }
        };

        // All previous candidates should be sent to ibus.
        auto cursorList = candidateList->toBulkCursor();
        auto bulkList = candidateList->toBulk();
        auto pageList = candidateList->toPageable();
        if (cursorList && bulkList && pageList) {
            cursorIndex = cursorList->globalCursorIndex();
            int firstCandidateGlobalIndex =
                cursorIndex - candidateList->cursorIndex();
            for (int i = 0; i < firstCandidateGlobalIndex; i++) {
                processCandidate(bulkList->candidateFromAll(i), false, Text());
            }
        }
        for (int i = 0, e = candidateList->size(); i < e; i++) {
            processCandidate(candidateList->candidate(i), true,
            candidateList->label(i));
        }
        
        IBusLookupTable table = makeIBusLookupTable(
            pageSize, cursorIndex, true, false, layoutHint, candidates, labels);
        if (!showingLookupTable_) {
            showLookupTableTo(name_);
            showingLookupTable_ = true;
        }
        updateLookupTableTo(name_, table, true);
    }
#define CHECK_SENDER_OR_RETURN                                                 \
    if (currentMessage()->sender() != name_)                                   \
    return

    void focusInDBus() {
        CHECK_SENDER_OR_RETURN;
        focusInWrapper();
    }

    void focusOutDBus() {
        CHECK_SENDER_OR_RETURN;
        focusOutWrapper();
    }

    void resetDBus() {
        CHECK_SENDER_OR_RETURN;
        resetWrapper();
    }

    void setCursorLocation(int x, int y, int w, int h) {
        CHECK_SENDER_OR_RETURN;
        auto flags = capabilityFlags().unset(CapabilityFlag::RelativeRect);
        setCapabilityFlagsWrapper(flags);
        setCursorRectWrapper(Rect{x, y, x + w, y + h});
    }

    void setCursorLocationRelative(int x, int y, int w, int h) {
        CHECK_SENDER_OR_RETURN;
        auto flags = capabilityFlags();
        flags |= CapabilityFlag::RelativeRect;
        setCapabilityFlagsWrapper(flags);
        setCursorRectWrapper(Rect{x, y, x + w, y + h});
    }

    void setCapability(uint32_t cap) {
        CHECK_SENDER_OR_RETURN;

        enum Capabilities {
            IBUS_CAP_PREEDIT_TEXT = 1 << 0,
            IBUS_CAP_AUXILIARY_TEXT = 1 << 1,
            IBUS_CAP_LOOKUP_TABLE = 1 << 2,
            IBUS_CAP_FOCUS = 1 << 3,
            IBUS_CAP_PROPERTY = 1 << 4,
            IBUS_CAP_SURROUNDING_TEXT = 1 << 5
        };
        auto flags = capabilityFlags()
                         .unset(CapabilityFlag::Preedit)
                         .unset(CapabilityFlag::FormattedPreedit)
                         .unset(CapabilityFlag::SurroundingText)
                         .unset(CapabilityFlag::ClientSideInputPanel);
        // No IBUS_CAP_FOCUS means to handle all and always focus in
        if ((cap & IBUS_CAP_FOCUS) == 0) {
            cap |= (IBUS_CAP_PREEDIT_TEXT | IBUS_CAP_AUXILIARY_TEXT |
                    IBUS_CAP_LOOKUP_TABLE | IBUS_CAP_PROPERTY);
            this->focusIn();
            this->setFocusGroup(nullptr);
        }
        if (cap & IBUS_CAP_PREEDIT_TEXT) {
            flags |= CapabilityFlag::Preedit;
            flags |= CapabilityFlag::FormattedPreedit;
        }
        if (cap & IBUS_CAP_SURROUNDING_TEXT) {
            flags |= CapabilityFlag::SurroundingText;
            if (!capabilityFlags().test(CapabilityFlag::SurroundingText)) {
                requireSurroundingTextTo(name_);
            }
        }
        if (cap & IBUS_CAP_LOOKUP_TABLE) {
            flags |= CapabilityFlag::ClientSideInputPanel;
        }

        setCapabilityFlagsWrapper(flags);
    }

    bool processKeyEvent(uint32_t keyval, uint32_t keycode, uint32_t state) {
        CHECK_SENDER_OR_RETURN false;
        auto *ic = delegatedInputContext();
        KeyEvent event(ic,
                       Key(static_cast<KeySym>(keyval),
                           KeyStates(state & (~releaseMask)), keycode + 8),
                       state & releaseMask, 0);
        // Force focus if there's keyevent.
        focusInWrapper();

        return ic->keyEvent(event);
    }

    void enable() {}
    void disable() {}
    static bool isEnabled() { return true; }
    void propertyActivate(const std::string &name, int32_t state) {
        FCITX_UNUSED(name);
        FCITX_UNUSED(state);
    }
    void setEngine(const std::string &engine) { FCITX_UNUSED(engine); }
    static dbus::Variant getEngine() { return dbus::Variant(0); }
    void setSurroundingText(const dbus::Variant &text, uint32_t cursor,
                            uint32_t anchor) {
        if (text.signature() != "(sa{sv}sv)") {
            return;
        }
        const auto &s = text.dataAs<IBusText>();
        surroundingText().setText(std::get<2>(s), cursor, anchor);
        updateSurroundingTextWrapper();
    }
    IBusService &service() { return service_; }

private:
    FCITX_OBJECT_VTABLE_METHOD(processKeyEvent, "ProcessKeyEvent", "uuu", "b");
    FCITX_OBJECT_VTABLE_METHOD(setCursorLocation, "SetCursorLocation", "iiii",
                               "");
    FCITX_OBJECT_VTABLE_METHOD(setCursorLocationRelative,
                               "SetCursorLocationRelative", "iiii", "");
    FCITX_OBJECT_VTABLE_METHOD(focusInDBus, "FocusIn", "", "");
    FCITX_OBJECT_VTABLE_METHOD(focusOutDBus, "FocusOut", "", "");
    FCITX_OBJECT_VTABLE_METHOD(resetDBus, "Reset", "", "");
    FCITX_OBJECT_VTABLE_METHOD(enable, "Enable", "", "");
    FCITX_OBJECT_VTABLE_METHOD(disable, "Disable", "", "");
    FCITX_OBJECT_VTABLE_METHOD(isEnabled, "IsEnabled", "", "b");
    FCITX_OBJECT_VTABLE_METHOD(setCapability, "SetCapabilities", "u", "");
    FCITX_OBJECT_VTABLE_METHOD(propertyActivate, "PropertyActivate", "si", "");
    FCITX_OBJECT_VTABLE_METHOD(setEngine, "SetEngine", "s", "");
    FCITX_OBJECT_VTABLE_METHOD(getEngine, "GetEngine", "", "v");
    FCITX_OBJECT_VTABLE_METHOD(setSurroundingText, "SetSurroundingText", "vuu",
                               "");

    FCITX_OBJECT_VTABLE_SIGNAL(commitText, "CommitText", "v");
    FCITX_OBJECT_VTABLE_SIGNAL(enabled, "Enabled", "");
    FCITX_OBJECT_VTABLE_SIGNAL(disabled, "Disabled", "");
    FCITX_OBJECT_VTABLE_SIGNAL(forwardKeyEvent, "ForwardKeyEvent", "uuu");
    FCITX_OBJECT_VTABLE_SIGNAL(updatePreeditText, "UpdatePreeditText", "vub");
    FCITX_OBJECT_VTABLE_SIGNAL(updatePreeditTextWithMode,
                               "UpdatePreeditTextWithMode", "vubu");
    FCITX_OBJECT_VTABLE_SIGNAL(deleteSurroundingTextDBus,
                               "DeleteSurroundingText", "iu");
    FCITX_OBJECT_VTABLE_SIGNAL(requireSurroundingText, "RequireSurroundingText",
                               "");
    FCITX_OBJECT_VTABLE_SIGNAL(updateLookupTable, "UpdateLookupTable", "vb");
    FCITX_OBJECT_VTABLE_SIGNAL(hideLookupTable, "HideLookupTable", "");

    // We don't use following
    FCITX_OBJECT_VTABLE_SIGNAL(showPreeditText, "ShowPreeditText", "");
    FCITX_OBJECT_VTABLE_SIGNAL(hidePreeditText, "HidePreeditText", "");
    FCITX_OBJECT_VTABLE_SIGNAL(updateAuxiliaryText, "UpdateAuxiliaryText",
                               "vb");
    FCITX_OBJECT_VTABLE_SIGNAL(showAuxiliaryText, "ShowAuxiliaryText", "");
    FCITX_OBJECT_VTABLE_SIGNAL(hideAuxiliaryText, "hideAuxiliaryText", "");
    FCITX_OBJECT_VTABLE_SIGNAL(showLookupTable, "ShowLookupTable", "");
    FCITX_OBJECT_VTABLE_SIGNAL(pageUpLookupTable, "PageUpLookupTable", "");
    FCITX_OBJECT_VTABLE_SIGNAL(pageDownLookupTable, "PageDownLookupTable", "");
    FCITX_OBJECT_VTABLE_SIGNAL(cursorUpLookupTable, "CursorUpLookupTable", "");
    FCITX_OBJECT_VTABLE_SIGNAL(cursorDownLookupTable, "CursorDownLookupTable",
                               "");
    FCITX_OBJECT_VTABLE_SIGNAL(registerProperties, "RegisterProperties", "v");
    FCITX_OBJECT_VTABLE_SIGNAL(updateProperty, "UpdateProperty", "v");

    // We dont tell others anything.
    static std::tuple<uint32_t, uint32_t> contentType() { return {0, 0}; }
    void setContentType(uint32_t purpose, uint32_t hints) {

        static const CapabilityFlags purpose_related_capability = {
            CapabilityFlag::Alpha,    CapabilityFlag::Digit,
            CapabilityFlag::Number,   CapabilityFlag::Dialable,
            CapabilityFlag::Url,      CapabilityFlag::Email,
            CapabilityFlag::Name,     CapabilityFlag::Password,
            CapabilityFlag::Terminal, CapabilityFlag::Date,
            CapabilityFlag::Time};

        static const CapabilityFlags hints_related_capability = {
            CapabilityFlag::SpellCheck,
            CapabilityFlag::NoSpellCheck,
            CapabilityFlag::WordCompletion,
            CapabilityFlag::Lowercase,
            CapabilityFlag::Uppercase,
            CapabilityFlag::UppercaseWords,
            CapabilityFlag::UppwercaseSentences,
            CapabilityFlag::NoOnScreenKeyboard,
            CapabilityFlag::Sensitive,
            CapabilityFlag::Multiline};

        enum {
            IBUS_INPUT_PURPOSE_FREE_FORM,
            IBUS_INPUT_PURPOSE_ALPHA,
            IBUS_INPUT_PURPOSE_DIGITS,
            IBUS_INPUT_PURPOSE_NUMBER,
            IBUS_INPUT_PURPOSE_PHONE,
            IBUS_INPUT_PURPOSE_URL,
            IBUS_INPUT_PURPOSE_EMAIL,
            IBUS_INPUT_PURPOSE_NAME,
            IBUS_INPUT_PURPOSE_PASSWORD,
            IBUS_INPUT_PURPOSE_PIN,
            IBUS_INPUT_PURPOSE_TERMINAL,
            IBUS_INPUT_PURPOSE_DATE,
            IBUS_INPUT_PURPOSE_TIME,
            IBUS_INPUT_PURPOSE_DATETIME
        };

        auto flag = capabilityFlags()
                        .unset(purpose_related_capability)
                        .unset(hints_related_capability);

#define CASE_PURPOSE(_PURPOSE, _CAPABILITY)                                    \
    case _PURPOSE:                                                             \
        flag |= (_CAPABILITY);                                                 \
        break;

        switch (purpose) {
            CASE_PURPOSE(IBUS_INPUT_PURPOSE_ALPHA, CapabilityFlag::Alpha)
            CASE_PURPOSE(IBUS_INPUT_PURPOSE_DIGITS, CapabilityFlag::Digit);
            CASE_PURPOSE(IBUS_INPUT_PURPOSE_NUMBER, CapabilityFlag::Number)
            CASE_PURPOSE(IBUS_INPUT_PURPOSE_PHONE, CapabilityFlag::Dialable)
            CASE_PURPOSE(IBUS_INPUT_PURPOSE_URL, CapabilityFlag::Url)
            CASE_PURPOSE(IBUS_INPUT_PURPOSE_EMAIL, CapabilityFlag::Email)
            CASE_PURPOSE(IBUS_INPUT_PURPOSE_NAME, CapabilityFlag::Name)
            CASE_PURPOSE(IBUS_INPUT_PURPOSE_PASSWORD, CapabilityFlag::Password)
            CASE_PURPOSE(IBUS_INPUT_PURPOSE_PIN,
                         (CapabilityFlags{CapabilityFlag::Password,
                                          CapabilityFlag::Digit}))
            CASE_PURPOSE(IBUS_INPUT_PURPOSE_TERMINAL, CapabilityFlag::Terminal)
            CASE_PURPOSE(IBUS_INPUT_PURPOSE_DATE, CapabilityFlag::Date)
            CASE_PURPOSE(IBUS_INPUT_PURPOSE_TIME, CapabilityFlag::Time)
            CASE_PURPOSE(
                IBUS_INPUT_PURPOSE_DATETIME,
                (CapabilityFlags{CapabilityFlag::Date, CapabilityFlag::Time}))
        case IBUS_INPUT_PURPOSE_FREE_FORM:
        default:
            break;
        }

        enum {
            IBUS_INPUT_HINT_NONE = 0,
            IBUS_INPUT_HINT_SPELLCHECK = 1 << 0,
            IBUS_INPUT_HINT_NO_SPELLCHECK = 1 << 1,
            IBUS_INPUT_HINT_WORD_COMPLETION = 1 << 2,
            IBUS_INPUT_HINT_LOWERCASE = 1 << 3,
            IBUS_INPUT_HINT_UPPERCASE_CHARS = 1 << 4,
            IBUS_INPUT_HINT_UPPERCASE_WORDS = 1 << 5,
            IBUS_INPUT_HINT_UPPERCASE_SENTENCES = 1 << 6,
            IBUS_INPUT_HINT_INHIBIT_OSK = 1 << 7,
            IBUS_INPUT_HINT_VERTICAL_WRITING = 1 << 8,
            IBUS_INPUT_HINT_EMOJI = 1 << 9,
            IBUS_INPUT_HINT_NO_EMOJI = 1 << 10,
            IBUS_INPUT_HINT_PRIVATE = 1 << 11,
            IBUS_INPUT_HINT_HIDDEN_TEXT = 1 << 12,
            IBUS_INPUT_HINT_LATIN = 1 << 13,
            IBUS_INPUT_HINT_MULTILINE = 1 << 14
        };

#define CHECK_HINTS(_HINTS, _CAPABILITY)                                       \
    if (hints & (_HINTS)) {                                                    \
        flag |= (_CAPABILITY);                                                 \
    }

        CHECK_HINTS(IBUS_INPUT_HINT_SPELLCHECK,
                    fcitx::CapabilityFlag::SpellCheck)
        CHECK_HINTS(IBUS_INPUT_HINT_NO_SPELLCHECK,
                    fcitx::CapabilityFlag::NoSpellCheck);
        CHECK_HINTS(IBUS_INPUT_HINT_WORD_COMPLETION,
                    fcitx::CapabilityFlag::WordCompletion)
        CHECK_HINTS(IBUS_INPUT_HINT_LOWERCASE, fcitx::CapabilityFlag::Lowercase)
        CHECK_HINTS(IBUS_INPUT_HINT_UPPERCASE_CHARS,
                    fcitx::CapabilityFlag::Uppercase)
        CHECK_HINTS(IBUS_INPUT_HINT_UPPERCASE_WORDS,
                    fcitx::CapabilityFlag::UppercaseWords)
        CHECK_HINTS(IBUS_INPUT_HINT_UPPERCASE_SENTENCES,
                    fcitx::CapabilityFlag::UppwercaseSentences)
        CHECK_HINTS(IBUS_INPUT_HINT_INHIBIT_OSK,
                    fcitx::CapabilityFlag::NoOnScreenKeyboard)
        CHECK_HINTS(IBUS_INPUT_HINT_PRIVATE, fcitx::CapabilityFlag::Sensitive)
        CHECK_HINTS(IBUS_INPUT_HINT_HIDDEN_TEXT,
                    fcitx::CapabilityFlag::Password)
        CHECK_HINTS(IBUS_INPUT_HINT_LATIN, fcitx::CapabilityFlag::Alpha)
        CHECK_HINTS(IBUS_INPUT_HINT_MULTILINE, fcitx::CapabilityFlag::Multiline)
        setCapabilityFlagsWrapper(flag);
    }
    FCITX_OBJECT_VTABLE_WRITABLE_PROPERTY(
        contentType, "ContentType", "(uu)",
        ([]() -> dbus::DBusStruct<uint32_t, uint32_t> { return {0, 0}; }),
        ([this](dbus::DBusStruct<uint32_t, uint32_t> type) {
            setContentType(std::get<0>(type), std::get<1>(type));
        }),
        dbus::PropertyOption::Hidden);
    FCITX_OBJECT_VTABLE_WRITABLE_PROPERTY(
        clientCommitPreedit, "ClientCommitPreedit", "(b)",
        ([this]() -> dbus::DBusStruct<bool> { return {clientCommitPreedit_}; }),
        ([this](dbus::DBusStruct<bool> value) {
            clientCommitPreedit_ = std::get<0>(value);
        }),
        dbus::PropertyOption::Hidden);
    FCITX_OBJECT_VTABLE_WRITABLE_PROPERTY(
        effectivePostProcessKeyEvent, "EffectivePostProcessKeyEvent", "(b)",
        ([this]() -> dbus::DBusStruct<bool> {
            return {effectivePostProcessKeyEvent_};
        }),
        ([this](dbus::DBusStruct<bool> value) {
            effectivePostProcessKeyEvent_ = std::get<0>(value);
        }),
        dbus::PropertyOption::Hidden);
    FCITX_OBJECT_VTABLE_PROPERTY(
        postProcessKeyEvent, "PostProcessKeyEvent", "(a(yv))",
        ([]() -> dbus::DBusStruct<
                  std::vector<dbus::DBusStruct<uint8_t, dbus::Variant>>> {
            return {};
        }),
        dbus::PropertyOption::Hidden);

    dbus::ObjectPath path_;
    IBusFrontend *im_;
    std::unique_ptr<HandlerTableEntry<dbus::ServiceWatcherCallback>> handler_;
    std::string name_;
    std::unique_ptr<dbus::Slot> pidSlot_;
    std::optional<uint32_t> pid_;
    bool clientCommitPreedit_ = false;
    bool effectivePostProcessKeyEvent_ = false;
    bool showingLookupTable_ = false;

    IBusService service_{this};

    std::unique_ptr<VirtualInputContextManager> virtualInputContextManager_;
    ScopedConnection connection_;
};

void IBusService::destroyDBus() {
    if (currentMessage()->sender() != ic_->name()) {
        return;
    }
    delete ic_;
}

dbus::ObjectPath
IBusFrontend::createInputContextImpl(std::string sender,
                                     const std::string &program,
                                     std::optional<uint32_t> pid) {
    auto *ic = new IBusInputContext(icIdx_++, instance_->inputContextManager(),
                                    this, std::move(sender), program, pid);
    ic->setFocusGroup(instance_->defaultFocusGroup());
    return ic->path();
}

dbus::ObjectPath IBusFrontend::createInputContext(const std::string &name) {
    auto sender = currentMessage()->sender();

    std::optional<std::string> maybeProgram;
    if (!name.empty() && name != "QIBusInputContext" && name != "gtk-im") {
        maybeProgram = name;
    }
    if (!maybeProgram && isInFlatpak()) {
        maybeProgram = sender;
    }

    // If we have a good program name, use it directly, otherwise we will need
    // to query the pid.
    if (maybeProgram) {
        return createInputContextImpl(std::move(sender), *maybeProgram,
                                      std::nullopt);
    }

    auto pendingReply =
        std::make_shared<dbus::Message>(currentMessage()->createReply());
    auto slotHolder = std::make_shared<std::unique_ptr<dbus::Slot>>();

    auto msg = bus()->createMethodCall(
        "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
        "GetConnectionUnixProcessID");

    msg << sender;
    *slotHolder = msg.callAsync(1000000, [this, watcher = this->watch(), sender,
                                          pendingReply,
                                          slotHolder](dbus::Message &pidReply) {
        if (!*slotHolder) {
            return true;
        }

        // Check if ibus frontend is still alive.
        if (watcher.isValid()) {
            std::optional<uint32_t> pid;
            if (pidReply.type() == dbus::MessageType::Reply &&
                pidReply.signature() == "u") {
                uint32_t pidValue = 0;
                pidReply >> pidValue;
                pid = pidValue;
            }
            FCITX_IBUS_DEBUG() << "Pid of sender " << sender << " is " << pid;

            auto program = pid ? getProcessName(pid.value()) : "";
            if (program == "xdg-dbus-proxy") {
                program = sender;
            }

            *pendingReply << createInputContextImpl(sender, program, pid);
            pendingReply->send();
        }
        // Make sure the slot is free'd after return.
        slotHolder->reset();
        return true;
    });

    throw dbus::MethodCallNoReply{};
}

IBusFrontendModule::IBusFrontendModule(Instance *instance)
    : instance_(instance), socketPaths_(allSocketPaths(standardPath_)) {
    dbus::VariantTypeRegistry::defaultRegistry().registerType<IBusText>();
    dbus::VariantTypeRegistry::defaultRegistry().registerType<IBusAttribute>();
    dbus::VariantTypeRegistry::defaultRegistry().registerType<IBusAttrList>();
    dbus::VariantTypeRegistry::defaultRegistry().registerType<IBusLookupTable>();

    // Do the resource initialization first.
    inputMethod1_ = std::make_unique<IBusFrontend>(
        this, bus(), IBUS_INPUTMETHOD_DBUS_INTERFACE);
    portalBus_ = std::make_unique<dbus::Bus>(bus()->address());
    portalIBusFrontend_ = std::make_unique<IBusFrontend>(
        this, portalBus_.get(), IBUS_PORTAL_DBUS_INTERFACE);
    portalBus_->attachEventLoop(&instance_->eventLoop());

    FCITX_IBUS_DEBUG() << "Requesting IBus service name.";
    if (!bus()->requestName(
            IBUS_SERVICE,
            Flags<dbus::RequestNameFlag>{dbus::RequestNameFlag::ReplaceExisting,
                                         dbus::RequestNameFlag::Queue})) {
        FCITX_IBUS_WARN() << "Failed to request IBus service name.";
        return;
    }

    bus()->requestName(
        IBUS_PANEL_SERVICE,
        Flags<dbus::RequestNameFlag>{dbus::RequestNameFlag::ReplaceExisting,
                                     dbus::RequestNameFlag::Queue});

    if (!portalBus_->requestName(
            IBUS_PORTAL_DBUS_SERVICE,
            Flags<dbus::RequestNameFlag>{dbus::RequestNameFlag::ReplaceExisting,
                                         dbus::RequestNameFlag::Queue})) {
        FCITX_IBUS_WARN() << "Can not get portal ibus name right now.";
    }

    // Add some delay for the initial check, since xcb may trigger a ibus
    // restart on GNOME.
    timeEvent_ = instance->eventLoop().addTimeEvent(
        CLOCK_MONOTONIC, now(CLOCK_MONOTONIC) + 1000000, 0,
        [this](EventSourceTime *, uint64_t) {
            replaceIBus(/*recheck=*/true);
            return true;
        });
    ;
}

IBusFrontendModule::~IBusFrontendModule() {
    if (portalBus_) {
        portalBus_->releaseName(IBUS_PORTAL_DBUS_SERVICE);
    }

    if (addressWrote_.empty() || socketPaths_.empty()) {
        return;
    }
    // Writeback an empty invalid address file.
    RawConfig config;
    config.setValueByPath("IBUS_ADDRESS", "");
    config.setValueByPath("IBUS_DAEMON_PID", "");
    for (const auto &path : socketPaths_) {
        auto address = getAddress(path);
        if (address.first == addressWrote_ && address.second == pidWrote_) {
            standardPath_.safeSave(
                StandardPathsType::Config, path,
                [&config](int fd) { return writeAsIni(config, fd); });
        }
    }
}

dbus::Bus *IBusFrontendModule::bus() {
    return dbus()->call<IDBusModule::bus>();
}

void IBusFrontendModule::replaceIBus(bool recheck) {
    if (retry_ <= 0) {
        return;
    }
    // Ensure we don't dead loop here.
    retry_ -= 1;
    FCITX_IBUS_DEBUG() << "Found ibus socket files: " << socketPaths_;

    if (isInFlatpak()) {
        // Send exit request to all possible addresses.
        bool deferCheck = false;
        for (const auto &socketPath : socketPaths_) {
            auto address = readIBusInfo(socketPath);
            if (!address) {
                continue;
            }
            const auto &oldAddress = address->first;
            FCITX_IBUS_DEBUG() << "Old ibus address is: " << oldAddress;
            FCITX_IBUS_DEBUG() << "Connecting to ibus address: " << oldAddress;
            try {
                dbus::Bus bus(oldAddress);
                if (bus.isOpen()) {
                    auto call = bus.createMethodCall(
                        IBUS_SERVICE, "/org/freedesktop/IBus",
                        IBUS_INPUTMETHOD_DBUS_INTERFACE, "Exit");
                    call << false;
                    call.call(1000000);
                    deferCheck = true;
                }
            } catch (...) {
            }
        }
        if (deferCheck) {
            // Wait 1 second to become ibus.
            timeEvent_ = instance()->eventLoop().addTimeEvent(
                CLOCK_MONOTONIC, now(CLOCK_MONOTONIC) + 1000000, 0,
                [this, recheck](EventSourceTime *, uint64_t) {
                    becomeIBus(recheck);
                    return true;
                });
            return;
        }
    } else if (auto optionalAddress = readIBusInfo(socketPaths_)) {
        auto pid = runIBusExit();
        if (pid > 0) {
            FCITX_IBUS_DEBUG() << "Running ibus exit.";
            timeEvent_ = instance()->eventLoop().addTimeEvent(
                CLOCK_MONOTONIC, now(CLOCK_MONOTONIC) + 1000000, 0,
                [this, pid, address = std::move(*optionalAddress),
                 recheck](EventSourceTime *, uint64_t) {
                    int stat = -1;
                    pid_t ret;
                    while ((ret = waitpid(pid, &stat, WNOHANG)) <= 0) {
                        if (ret == 0) {
                            FCITX_IBUS_DEBUG()
                                << "ibus exit haven't ended yet, kill it.";
                            kill(pid, SIGKILL);
                            waitpid(pid, &stat, WNOHANG);
                            break;
                        }

                        if (errno != EINTR) {
                            stat = -1;
                            break;
                        }
                    }

                    FCITX_IBUS_DEBUG() << "ibus exit returns with " << stat;
                    if (stat != 0) {
                        // Re-read to ensure we have the latest information.
                        auto newAddress = readIBusInfo(socketPaths_);
                        if (address != newAddress) {
                            // We should try ibus exit again.
                            // This is not recursive because it's in time
                            // event callback.
                            replaceIBus(recheck);
                            return true;
                        }
                        auto cmd = readFileContent(
                            std::filesystem::path("/proc") /
                            std::to_string(address.second) / "cmdline");
                        if (cmd.find("ibus-daemon") != std::string::npos) {
                            FCITX_IBUS_DEBUG() << "try to kill ibus-daemon.";
                            // Well we can't kill it so better not to
                            // replace it.
                            if (kill(address.second, SIGKILL) != 0) {
                                return true;
                            }
                        }
                    }
                    becomeIBus(recheck);
                    return true;
                });
            return;
        }
    }

    becomeIBus(recheck);
}

void IBusFrontendModule::becomeIBus(bool recheck) {
    // ibusBus_.reset();
    RawConfig config;
    auto address = bus()->address();
    if (isInFlatpak()) {
        FCITX_IBUS_DEBUG() << "Running in flatpak, DBus Address is " << address;
        if (address.find("/run/flatpak/bus") != std::string::npos) {
            auto userBus =
                standardPath_.userDirectory(StandardPathsType::Runtime) / "bus";
            FCITX_IBUS_DEBUG() << "Detect flatpak masked address, try to guess "
                                  "host address as "
                               << userBus;

            struct stat statbuf;

            if (::stat(userBus.string().c_str(), &statbuf) == 0 &&
                (statbuf.st_mode & S_IFMT) == S_IFSOCK &&
                statbuf.st_uid == getuid()) {
                address = std::format("unix:path={}", userBus.string());
            }
        }
    }
    FCITX_IBUS_DEBUG() << "Write IBus bus address as: " << address;
    // This is a small hack to make ibus think that address is changed.
    // Otherwise it won't retry connection since we always use session bus
    // instead of start our own one.
    // https://dbus.freedesktop.org/doc/dbus-specification.html#addresses
    // We just try to append a custom argument. And dbus will simply ignore
    // unrecognized such field.
    while (address.ends_with(";")) {
        address.pop_back();
    }
    address.append(",fcitx_random_string=");
    ICUUID uuid;
    generateUUID(uuid.data());
    for (auto v : uuid) {
        address.append(std::format("{:02x}", static_cast<int>(v)));
    }
    FCITX_IBUS_DEBUG() << "IBus address is written with: " << address;
    config.setValueByPath("IBUS_ADDRESS", address);
    // im module use kill(pid, 0) to check, since we're using different pid
    // namespace, write with a pid make this call return 0.
    pid_t pidToWrite = isInFlatpak() ? 0 : getpid();
    config.setValueByPath("IBUS_DAEMON_PID", std::to_string(pidToWrite));

    FCITX_IBUS_DEBUG() << "Writing ibus daemon info.";
    for (const auto &path : socketPaths_) {
        if (!standardPath_.safeSave(
                StandardPathsType::Config, path,
                [&config](int fd) { return writeAsIni(config, fd); })) {
            return;
        }
    }

    addressWrote_ = std::move(address);
    pidWrote_ = pidToWrite;

    if (!recheck) {
        return;
    }

    auto timeEvent = instance()->eventLoop().addTimeEvent(
        CLOCK_MONOTONIC, now(CLOCK_MONOTONIC) + 1500000, 0,
        [this](EventSourceTime *, uint64_t) {
            ensureIsIBus();
            return true;
        });

    auto *that = this;
    that->timeEvent_ = std::move(timeEvent);
}

void IBusFrontendModule::ensureIsIBus() {
    if (!isInFlatpak()) {
        auto myname = bus()->uniqueName();
        if (!myname.empty() &&
            myname != bus()->serviceOwner(IBUS_SERVICE, 1000000)) {
            auto msg = bus()->createMethodCall(
                "org.freedesktop.DBus", "/org/freedesktop/DBus",
                "org.freedesktop.DBus", "GetConnectionUnixProcessID");
            msg << IBUS_SERVICE;
            auto reply = msg.call(1000000);

            uint32_t pid = 0;
            if (reply.type() == dbus::MessageType::Reply) {
                reply >> pid;
            }
            if (pid > 0 && static_cast<pid_t>(pid) != getpid()) {
                if (kill(pid, SIGKILL) != 0) {
                    return;
                }
            }
        }
    }

    // Some one overwrite our address file.
    for (const auto &path : socketPaths_) {
        auto address = getAddress(path);
        if (address.first != addressWrote_ || address.second != pidWrote_) {
            replaceIBus(false);
            return;
        }
    }
}

class IBusFrontendModuleFactory : public AddonFactory {
public:
    AddonInstance *create(AddonManager *manager) override {
        return new IBusFrontendModule(manager->instance());
    }
};
} // namespace fcitx

FCITX_ADDON_FACTORY_V2(ibusfrontend, fcitx::IBusFrontendModuleFactory);
