// SPDX-License-Identifier: LGPL-2.1-or-later
#include <algorithm>
#include <stdexcept>
#include "fcitx/inputpanel.h"
#include "fcitx/instance.h"
#include "classicui.h"
#include "fixedcandidate.h"
#include "inputwindow.h"
#include "theme.h"
namespace fcitx::classicui {
namespace {
// A view only. The engine retains ownership of its original candidate list.
class FixedPage final : public CandidateList {
public:
    FixedPage(std::shared_ptr<CandidateList> source, int offset, int cursor)
        : source_(std::move(source)), cursor_(cursor) {
        for (int index = offset; indices.size() < 10; ++index) {
            auto *word = fixedCandidate(*source_, index);
            if (!word)
                break;
            if (word->isPlaceHolder())
                continue;
            indices.push_back(index);
            if (indices.size() == 10) {
                more = true;
                indices.pop_back();
                break;
            }
            labels_.emplace_back(std::to_string(indices.size()) + " ");
        }
    }
    std::vector<int> indices;
    bool more = false;
    const Text &label(int i) const override { return labels_.at(i); }
    const CandidateWord &candidate(int i) const override {
        return *fixedCandidate(*source_, indices.at(i));
    }
    int size() const override { return labels_.size(); }
    int cursorIndex() const override { return cursor_; }
    CandidateLayoutHint layoutHint() const override {
        return CandidateLayoutHint::Horizontal;
    }

private:
    std::shared_ptr<CandidateList> source_;
    int cursor_;
    std::vector<Text> labels_;
};
} // namespace
void InputWindow::resetPage() {
    previousPages_.clear();
    nativeHistory_.clear();
    nativeTransition_ = false;
    offset_ = selected_ = 0;
}
void InputWindow::preparePage(InputContext *ic,
                              std::shared_ptr<CandidateList> &list) {
    const auto &config = parent_->config();
    auto &panel = ic->inputPanel();

    const auto hint = list ? list->layoutHint() : CandidateLayoutHint::NotSet;
    if (*config.widthMode != CandidateWidthMode::Fixed ||
        dynamic_cast<DisplayOnlyCandidateList *>(list.get()) ||
        hint == CandidateLayoutHint::Vertical ||
        (hint != CandidateLayoutHint::Horizontal &&
         *config.verticalCandidateList) ||
        (!list && panel.preedit().empty() && panel.clientPreedit().empty())) {
        fixedWidth_ = 0;
        resetPage();
        return;
    }
    resetSize();
    auto text =
        panel.preedit().toString() + "\n" + panel.clientPreedit().toString();
    int previousWidth = fixedWidth_;
    fixedWidth_ = *config.fixedCandidateWidth;
    fixedWidth_ = minimumWidth(ic);
    if ((!nativeTransition_ && text != composition_) ||
        previousWidth != fixedWidth_ || !list)
        resetPage();
    nativeTransition_ = false;
    composition_ = text;
    if (!list)
        return;
    auto view = std::make_shared<FixedPage>(list, offset_, selected_);
    if (!view->size()) {
        resetPage();
        view = std::make_shared<FixedPage>(list, 0, 0);
        if (!view->size()) {
            fixedWidth_ = 0;
            return;
        }
    }
    indices_ = view->indices;
    auto *native = list->toBulk() ? nullptr : list->toPageable();
    hasPrev_ = offset_ > 0 || (native && native->hasPrev());
    moreInList_ = view->more;
    hasNext_ = moreInList_ || (native && native->hasNext());
    list = std::move(view);
}
void InputWindow::turnPage(bool back, bool last) {
    auto *ic = inputContext_.get();
    if (!ic || !nCandidates_ || (back ? !hasPrev_ : !hasNext_))
        return;
    auto source = ic->inputPanel().candidateList();
    if (!source)
        return;
    auto *native = source->toBulk() ? nullptr : source->toPageable();
    selected_ = last ? 8 : 0;
    if (back && !previousPages_.empty()) {
        offset_ = previousPages_.back();
        previousPages_.pop_back();
    } else if (!back && moreInList_) {
        previousPages_.push_back(offset_);
        offset_ = indices_.at(nCandidates_ - 1) + 1;
    } else if (native) {
        nativeTransition_ = true;
        if (back) {
            offset_ = 0;
            previousPages_.clear();
            if (!nativeHistory_.empty()) {
                previousPages_ = std::move(nativeHistory_.back());
                nativeHistory_.pop_back();
                offset_ = previousPages_.back();
                previousPages_.pop_back();
            }
            native->prev();
        } else {
            previousPages_.push_back(offset_);
            nativeHistory_.push_back(std::move(previousPages_));
            previousPages_.clear();
            offset_ = 0;
            native->next();
        }
    }
    ic->updateUserInterface(UserInterfaceComponent::InputPanel);
}
void InputWindow::choose(int index) {
    auto *ic = inputContext_.get();
    if (!ic || index < 0 || index >= int(nCandidates_))
        return;
    auto source = ic->inputPanel().candidateList();
    if (!source || index >= int(indices_.size()))
        return;
    if (auto *word = fixedCandidate(*source, indices_[index])) {
        resetPage();
        word->select(ic);
    }
}
void InputWindow::fixedKey(KeyEvent &e) {
    auto *ic = inputContext_.get();
    if (!fixedWidth_ || !visible_ || !nCandidates_ || !ic ||
        ic != e.inputContext() || !ic->hasFocus() || e.isRelease() ||
        *parent_->config().widthMode != CandidateWidthMode::Fixed ||
        !ic->inputPanel().candidateList())
        return;
    auto key = e.key();
    if (key.states() || parent_->suspended())
        return;
    auto sym = key.sym();
    if (sym >= FcitxKey_KP_1 && sym <= FcitxKey_KP_9)
        sym = static_cast<KeySym>(FcitxKey_1 + (sym - FcitxKey_KP_1));
    if (sym == FcitxKey_Page_Up || sym == FcitxKey_minus)
        turnPage(true);
    else if (sym == FcitxKey_Page_Down || sym == FcitxKey_equal)
        turnPage(false);
    else if (sym == FcitxKey_Up || sym == FcitxKey_Down) {
        int next = selected_ + (sym == FcitxKey_Up ? -1 : 1);
        if (next < 0)
            turnPage(true, true);
        else if (next >= int(nCandidates_))
            turnPage(false);
        else {
            selected_ = next;
            ic->updateUserInterface(UserInterfaceComponent::InputPanel);
        }
    } else if (sym >= FcitxKey_1 && sym <= FcitxKey_9)
        choose(sym - FcitxKey_1);
    else if (sym == FcitxKey_space)
        choose(selected_);
    else {
        resetPage();
        return;
    }
    e.filterAndAccept();
}
void InputWindow::fitPage() {
    auto &theme = parent_->theme();
    auto &panel = *theme.inputPanel;
    auto &m = *panel.contentMargin;
    auto &t = *panel.textMargin;
    auto &prev = theme.loadAction(*panel.prev);
    auto &next = theme.loadAction(*panel.next);
    auto pad = *t.marginLeft + *t.marginRight;
    int available = fixedWidth_ - *m.marginLeft - *m.marginRight;
    if (prev.valid() && next.valid())
        available -= prev.width() + next.width();
    int count = 0;
    for (auto &row : candidateLayouts_) {
        if (count == int(nCandidates_))
            break;
        auto w =
            pad + row.label.width() + row.text.width() + row.comment.width();
        if (w > available) {
            if (!count) {
                // Ellipsize only the layout. The engine retains the full
                // string.
                row.comment.lines_.clear();
                for (auto &line : row.text.lines_) {
                    pango_layout_set_width(
                        line.get(),
                        std::max(1, available - pad - row.label.width()) *
                            PANGO_SCALE);
                    pango_layout_set_ellipsize(line.get(), PANGO_ELLIPSIZE_END);
                }
                ++count;
            }
            break;
        }
        available -= w;
        ++count;
    }
    moreInList_ |= count < int(nCandidates_);
    hasNext_ |= moreInList_;
    nCandidates_ = count;
    candidateIndex_ = selected_ = std::min(selected_, count - 1);
}
} // namespace fcitx::classicui
