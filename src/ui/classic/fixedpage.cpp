// SPDX-License-Identifier: LGPL-2.1-or-later
#include <algorithm>
#include <stdexcept>
#include "fcitx/inputmethodentry.h"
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
    FixedPage(std::shared_ptr<CandidateList> source, int offset, int cursor,
              bool keyboardHints)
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
            if (!keyboardHints) {
                labels_.emplace_back(std::to_string(indices.size()) + " ");
            } else if (word->hasCustomLabel()) {
                labels_.push_back(word->customLabel());
            } else {
                // Keep the engine's selection modifiers and original numbering.
                labels_.push_back(
                    index < source_->size() ? source_->label(index) : Text());
            }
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
    hintCursor_ = seekIndex_ = -1;
    keyboardHints_ = false;
    nativeTurn_ = NativeTurn::None;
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
    if ((nativeTurn_ == NativeTurn::None && text != composition_) ||
        previousWidth != fixedWidth_ || !list)
        resetPage();
    // prev() may replace the list. Only the new native page knows its size.
    if (nativeTurn_ == NativeTurn::Previous && list && !list->toBulk()) {
        seekIndex_ = list->size() - 1;
    }
    nativeTurn_ = NativeTurn::None;
    composition_ = text;
    if (!list)
        return;
    const auto *entry = parent_->instance()->inputMethodEntry(ic);
    keyboardHints_ = entry && entry->isKeyboard() && list->toCursorMovable();
    if (keyboardHints_) {
        const auto *bulk = list->toBulkCursor();
        int cursor = bulk ? bulk->globalCursorIndex() : list->cursorIndex();
        if (cursor != hintCursor_) {
            // Tab, Shift+Tab and user-defined bindings are handled by the
            // engine. Locate its cursor in the same pages we actually paint.
            hintCursor_ = seekIndex_ = cursor;
            if (cursor < offset_) {
                previousPages_.clear();
                offset_ = 0;
            }
        }
    }
    auto view =
        std::make_shared<FixedPage>(list, offset_, selected_, keyboardHints_);
    if (!view->size()) {
        offset_ = selected_ = 0;
        previousPages_.clear();
        seekIndex_ = -1;
        view = std::make_shared<FixedPage>(list, 0, 0, keyboardHints_);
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

void InputWindow::advanceOffset() {
    previousPages_.push_back(offset_);
    offset_ = indices_.at(nCandidates_ - 1) + 1;
}

// A native page can contain several visual pages. Measure them with the
// normal layout pass so proportional fonts, labels and placeholders count.
// Each step advances within the current list, never the engine's page.
bool InputWindow::advanceToTarget() {
    if (seekIndex_ < 0) {
        return false;
    }
    if (fixedWidth_ && visible_ && nCandidates_ && moreInList_ &&
        indices_[nCandidates_ - 1] < seekIndex_) {
        advanceOffset();
        return true;
    }
    seekIndex_ = -1;
    return false;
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
        advanceOffset();
    } else if (native) {
        nativeTurn_ = back ? NativeTurn::Previous : NativeTurn::Next;
        previousPages_.clear();
        offset_ = 0;
        if (back) {
            native->prev();
        } else {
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
    if (keyboardHints_ || !fixedWidth_ || !visible_ || !nCandidates_ || !ic ||
        ic != e.inputContext() || !ic->hasFocus() || e.isRelease() ||
        *parent_->config().widthMode != CandidateWidthMode::Fixed ||
        !ic->inputPanel().candidateList())
        return;
    auto key = e.key();
    if (key.isModifier() || key.states() || parent_->suspended())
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
    if (keyboardHints_) {
        auto end = indices_.begin() + count;
        auto it = std::find(indices_.begin(), end, hintCursor_);
        candidateIndex_ = it == end ? -1 : int(it - indices_.begin());
    } else if (seekIndex_ < 0 || !moreInList_) {
        // Up targets the last item. Intermediate pages may be shorter.
        candidateIndex_ = selected_ = std::min(selected_, count - 1);
    }
}
} // namespace fcitx::classicui
