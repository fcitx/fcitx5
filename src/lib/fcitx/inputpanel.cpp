/*
 * SPDX-FileCopyrightText: 2017-2017 CSSlayer <wengxt@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 */

#include "inputpanel.h"
#include <memory>
#include <utility>
#include "fcitx-utils/macros.h"
#include "candidatelist.h"
#include "text.h"

namespace fcitx {

class InputPanelOverlayPrivate {
public:
    InputPanelOverlayPrivate() = default;
    FCITX_INLINE_DEFINE_DEFAULT_DTOR_AND_COPY(InputPanelOverlayPrivate)

    Text message_;
    std::shared_ptr<CandidateList> candidate_;
};

InputPanelOverlay::InputPanelOverlay()
    : d_ptr(std::make_unique<InputPanelOverlayPrivate>()) {}

FCITX_DEFINE_DPTR_COPY_AND_DEFAULT_DTOR_AND_MOVE(InputPanelOverlay)

const Text &InputPanelOverlay::message() const {
    FCITX_D();
    return d->message_;
}

InputPanelOverlay &InputPanelOverlay::setMessage(Text message) {
    FCITX_D();
    d->message_ = std::move(message);
    return *this;
}

std::shared_ptr<CandidateList> InputPanelOverlay::candidateList() const {
    FCITX_D();
    return d->candidate_;
}

InputPanelOverlay &
InputPanelOverlay::setCandidateList(std::unique_ptr<CandidateList> candidate) {
    FCITX_D();
    d->candidate_ = std::move(candidate);
    return *this;
}

bool InputPanelOverlay::empty() const {
    FCITX_D();
    return d->message_.empty() &&
           (!d->candidate_ || d->candidate_->size() == 0);
}

class InputPanelPrivate {
public:
    Text auxDown_;
    Text auxUp_;
    Text preedit_;
    Text clientPreedit_;
    std::shared_ptr<const InputPanelOverlay> overlay_;
    std::shared_ptr<CandidateList> candidate_;
    InputContext *ic_;
    CustomInputPanelCallback customCallback_ = nullptr;
    CustomInputPanelCallback customVirtualKeyboardCallback_ = nullptr;
};

InputPanel::InputPanel(InputContext *ic)
    : d_ptr(std::make_unique<InputPanelPrivate>()) {
    FCITX_D();
    d->ic_ = ic;
}

InputPanel::~InputPanel() {}

void InputPanel::setAuxDown(const Text &text) {
    FCITX_D();
    d->auxDown_ = text;
}

void InputPanel::setAuxUp(const Text &text) {
    FCITX_D();
    d->auxUp_ = text;
}

void InputPanel::setCandidateList(std::unique_ptr<CandidateList> candidate) {
    FCITX_D();
    d->candidate_ = std::move(candidate);
}

void InputPanel::setClientPreedit(const Text &clientPreedit) {
    FCITX_D();
    d->clientPreedit_ = clientPreedit.normalize();
    // If it is empty preedit, always set cursor to 0.
    // An empty preedit with hidden cursor would only cause issues.
    if (d->clientPreedit_.empty()) {
        d->clientPreedit_.setCursor(0);
    }
}

void InputPanel::setPreedit(const Text &text) {
    FCITX_D();
    d->preedit_ = text;
}

const Text &InputPanel::auxDown() const {
    FCITX_D();
    return d->auxDown_;
}

const Text &InputPanel::auxUp() const {
    FCITX_D();
    return d->auxUp_;
}

const Text &InputPanel::clientPreedit() const {
    FCITX_D();
    return d->clientPreedit_;
}

const Text &InputPanel::preedit() const {
    FCITX_D();
    return d->preedit_;
}

const Text &InputPanel::overlayMessage() const {
    FCITX_D();
    static const Text emptyText;
    return d->overlay_ ? d->overlay_->message() : emptyText;
}

void InputPanel::setOverlayMessage(Text text) {
    if (text.empty()) {
        setOverlay(nullptr);
    } else {
        auto overlay = std::make_unique<InputPanelOverlay>();
        overlay->setMessage(std::move(text));
        setOverlay(std::move(overlay));
    }
}

std::shared_ptr<const InputPanelOverlay> InputPanel::overlay() const {
    FCITX_D();
    return d->overlay_;
}

void InputPanel::setOverlay(std::unique_ptr<InputPanelOverlay> overlay) {
    FCITX_D();
    if (!overlay || overlay->empty()) {
        d->overlay_.reset();
    } else {
        d->overlay_ = std::move(overlay);
    }
}

std::shared_ptr<CandidateList> InputPanel::candidateListForDisplay() const {
    FCITX_D();
    if (!empty()) {
        return d->candidate_;
    }
    return d->overlay_ ? d->overlay_->candidateList() : nullptr;
}

const CustomInputPanelCallback &InputPanel::customInputPanelCallback() const {
    FCITX_D();
    return d->customCallback_;
}

void InputPanel::setCustomInputPanelCallback(
    CustomInputPanelCallback callback) {
    FCITX_D();
    d->customCallback_ = std::move(callback);
}

const CustomInputPanelCallback &
InputPanel::customVirtualKeyboardCallback() const {
    FCITX_D();
    return d->customVirtualKeyboardCallback_;
}

void InputPanel::setCustomVirtualKeyboardCallback(
    CustomInputPanelCallback callback) {
    FCITX_D();
    d->customVirtualKeyboardCallback_ = std::move(callback);
}

void InputPanel::reset() {
    FCITX_D();
    d->preedit_.clear();
    d->clientPreedit_.clear();
    d->clientPreedit_.setCursor(0);
    d->candidate_.reset();
    d->auxUp_.clear();
    d->auxDown_.clear();
    d->overlay_.reset();
    d->customCallback_ = nullptr;
    d->customVirtualKeyboardCallback_ = nullptr;
}

bool InputPanel::empty() const {
    FCITX_D();
    return d->preedit_.empty() && d->clientPreedit_.empty() &&
           (!d->candidate_ || d->candidate_->size() == 0) &&
           d->auxUp_.empty() && d->auxDown_.empty();
}

std::shared_ptr<CandidateList> InputPanel::candidateList() const {
    FCITX_D();
    return d->candidate_;
}
} // namespace fcitx
