// SPDX-License-Identifier: LGPL-2.1-or-later
#include <algorithm>
#include <deque>
#include <memory>
#include <string>
#include <vector>
#include "fcitx/inputmethodentry.h"
#include "fcitx/inputpanel.h"
#include "fcitx/instance.h"
#include "classicui.h"
#include "fixedcandidate.h"
#include "inputwindow.h"
#include "theme.h"
namespace fcitx::classicui {
namespace {
std::string compositionText(const InputPanel &panel) {
    return panel.preedit().toString() + "\n" + panel.clientPreedit().toString();
}

// A lazy provider may discard a word on the next lookup. Keep only the
// presentation data for layout and resolve selections against the live list.
class PageWord final : public DisplayOnlyCandidateWord {
public:
    explicit PageWord(const CandidateWord &word)
        : DisplayOnlyCandidateWord(word.text(), word.comment()) {
        setSpaceBetweenComment(word.spaceBetweenComment());
    }
};

class FixedPage final : public CandidateList {
public:
    FixedPage(const CandidateList &source, int offset, int cursor,
              bool engineKeys)
        : cursor_(cursor) {
        for (int index = offset; indices.size() < 10; ++index) {
            auto *word = fixedCandidate(source, index, engineKeys);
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
            words_.emplace_back(*word);
            if (!engineKeys) {
                labels_.emplace_back(std::to_string(indices.size()) + " ");
            } else if (word->hasCustomLabel()) {
                labels_.push_back(word->customLabel());
            } else {
                // Keep the engine's selection modifiers and original numbering.
                labels_.push_back(source.label(index));
            }
        }
    }
    std::vector<int> indices;
    bool more = false;
    const Text &label(int i) const override { return labels_.at(i); }
    const CandidateWord &candidate(int i) const override {
        return words_.at(i);
    }
    int size() const override { return labels_.size(); }
    int cursorIndex() const override { return cursor_; }
    CandidateLayoutHint layoutHint() const override {
        return CandidateLayoutHint::Horizontal;
    }

private:
    int cursor_;
    std::deque<PageWord> words_;
    std::vector<Text> labels_;
};
} // namespace

void InputWindow::resetPage() {
    pageSource_.reset();
    pageWords_.clear();
    composition_.clear();
    previousPages_.clear();
    hintCursor_ = seekIndex_ = -1;
    engineKeys_ = false;
    nativePage_ = -1;
    nativeTurn_ = NativeTurn::None;
    offset_ = selected_ = 0;
}

void InputWindow::preparePage(InputContext *ic,
                              std::shared_ptr<CandidateList> &list) {
    const auto &config = parent_->config();
    auto &panel = ic->inputPanel();

    if (*config.widthMode != CandidateWidthMode::Fixed) {
        if (fixedWidth_) {
            fixedWidth_ = 0;
            resetPage();
        }
        return;
    }
    const auto hint = list ? list->layoutHint() : CandidateLayoutHint::NotSet;
    if (dynamic_cast<DisplayOnlyCandidateList *>(list.get()) ||
        hint == CandidateLayoutHint::Vertical ||
        (hint != CandidateLayoutHint::Horizontal &&
         *config.verticalCandidateList) ||
        (!list && panel.preedit().empty() && panel.clientPreedit().empty())) {
        fixedWidth_ = 0;
        resetPage();
        return;
    }
    resetSize();
    auto text = compositionText(panel);
    int previousWidth = fixedWidth_;
    fixedWidth_ = *config.fixedCandidateWidth;
    fixedWidth_ = minimumWidth(ic);
    if ((nativeTurn_ == NativeTurn::None &&
         (text != composition_ || pageSource_.lock() != list)) ||
        previousWidth != fixedWidth_ || !list)
        resetPage();
    const bool previous = nativeTurn_ == NativeTurn::Previous;
    nativeTurn_ = NativeTurn::None;
    if (!list)
        return;
    const auto *entry = parent_->instance()->inputMethodEntry(ic);
    // QuickPhrase can run over any input method. Its prompt is in auxUp
    // and its selection keys address only the current native page.
    auto *common = dynamic_cast<CommonCandidateList *>(list.get());
    const bool temporary = common && !panel.auxUp().empty();
    bool engineKeys =
        temporary || (entry && entry->isKeyboard() && list->toCursorMovable());
    auto *native = engineKeys || !list->toBulk() ? list->toPageable() : nullptr;
    int page = engineKeys && native ? native->currentPage() : -1;
    if (page != nativePage_ || engineKeys != engineKeys_) {
        resetPage();
        nativePage_ = page;
        engineKeys_ = engineKeys;
    }
    pageSource_ = list;
    composition_ = std::move(text);
    if (engineKeys_) {
        int cursor = list->cursorIndex();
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
    // prev() can replace the list or reset its cursor to the first item.
    // Seek after both the page reset and cursor tracking, using the new size.
    if (previous && (temporary || !list->toBulk())) {
        seekIndex_ = list->size() - 1;
    }
    auto view =
        std::make_shared<FixedPage>(*list, offset_, selected_, engineKeys_);
    if (!view->size()) {
        offset_ = selected_ = 0;
        previousPages_.clear();
        seekIndex_ = -1;
        view = std::make_shared<FixedPage>(*list, 0, 0, engineKeys_);
        if (!view->size()) {
            fixedWidth_ = 0;
            resetPage();
            return;
        }
    }
    indices_ = view->indices;
    pageWords_.clear();
    pageWords_.reserve(view->size());
    for (int i = 0; i < view->size(); ++i) {
        const auto &word = view->candidate(i);
        pageWords_.emplace_back(word.text().toString(),
                                word.comment().toString());
    }
    hasPrev_ = offset_ > 0 || (native && native->hasPrev());
    moreInList_ = view->more;
    hasNext_ = moreInList_ || (native && native->hasNext());
    list = std::move(view);
}

std::shared_ptr<CandidateList> InputWindow::currentPageSource() const {
    auto *ic = inputContext_.get();
    if (!ic || !visible_ || !fixedWidth_ || !nCandidates_)
        return {};
    const auto &panel = ic->inputPanel();
    auto source = panel.candidateList();
    if (!source || source == pageSource_.lock())
        return source;

    // Rime can rebuild its bulk list on a key release without requesting a
    // repaint. Keep using the displayed indices only if they still match.
    if (engineKeys_ || !source->toBulk() || !panel.auxUp().empty() ||
        source->layoutHint() == CandidateLayoutHint::Vertical ||
        compositionText(panel) != composition_ ||
        nCandidates_ > pageWords_.size() || nCandidates_ > indices_.size())
        return {};
    for (size_t i = 0; i < nCandidates_; ++i) {
        const auto *word = fixedCandidate(*source, indices_[i]);
        if (!word || word->isPlaceHolder() ||
            word->text().toString() != pageWords_[i].first ||
            word->comment().toString() != pageWords_[i].second)
            return {};
    }
    return source;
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
    auto source = currentPageSource();
    if (!source)
        return;
    pageSource_ = source;
    auto *native =
        engineKeys_ || !source->toBulk() ? source->toPageable() : nullptr;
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

std::optional<CandidatePosition> InputWindow::menuPosition(size_t index) const {
    if (!fixedWidth_)
        return CandidatePosition{index, CandidatePosition::Visible};
    if (index >= nCandidates_ || index >= indices_.size() ||
        !currentPageSource())
        return std::nullopt;
    return CandidatePosition{static_cast<size_t>(indices_[index]),
                             engineKeys_ ? CandidatePosition::Page
                                         : CandidatePosition::Bulk};
}

void InputWindow::choose(int index) {
    auto *ic = inputContext_.get();
    if (!ic || index < 0 || index >= int(nCandidates_))
        return;
    auto source = currentPageSource();
    if (!source || index >= int(indices_.size()))
        return;
    if (auto *word = fixedCandidate(*source, indices_[index], engineKeys_);
        word && !word->isPlaceHolder()) {
        resetPage();
        word->select(ic);
    }
}

void InputWindow::fixedKey(KeyEvent &e) {
    auto *ic = inputContext_.get();
    if (engineKeys_ || !fixedWidth_ || !visible_ || !nCandidates_ || !ic ||
        ic != e.inputContext() || !ic->hasFocus() || e.isRelease() ||
        *parent_->config().widthMode != CandidateWidthMode::Fixed)
        return;
    auto key = e.key();
    if (key.isModifier() || key.states() || parent_->suspended())
        return;
    auto sym = key.sym();
    if (sym >= FcitxKey_KP_1 && sym <= FcitxKey_KP_9)
        sym = static_cast<KeySym>(FcitxKey_1 + (sym - FcitxKey_KP_1));
    if (sym != FcitxKey_Page_Up && sym != FcitxKey_minus &&
        sym != FcitxKey_Page_Down && sym != FcitxKey_equal &&
        sym != FcitxKey_Up && sym != FcitxKey_Down &&
        (sym < FcitxKey_1 || sym > FcitxKey_9) && sym != FcitxKey_space)
        return;
    auto source = currentPageSource();
    if (!source)
        return;
    pageSource_ = source;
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
    if (engineKeys_) {
        auto end = indices_.begin() + count;
        auto it = std::find(indices_.begin(), end, hintCursor_);
        candidateIndex_ = it == end ? -1 : int(it - indices_.begin());
        // QuickPhrase handles Space itself. When paging hides its cursor,
        // select the first visible word, but never during a layout-only seek
        // or for keyboard hints (which also support an unselected cursor).
        if (candidateIndex_ < 0 && hintCursor_ >= 0 && count &&
            (seekIndex_ < 0 || !moreInList_)) {
            auto source = pageSource_.lock();
            auto *common = dynamic_cast<CommonCandidateList *>(source.get());
            auto *ic = inputContext_.get();
            if (common && ic && !ic->inputPanel().auxUp().empty()) {
                common->setCursorIndex(indices_.front());
                hintCursor_ = indices_.front();
                candidateIndex_ = 0;
            }
        }
    } else if (seekIndex_ < 0 || !moreInList_) {
        // Up targets the last item. Intermediate pages may be shorter.
        candidateIndex_ = selected_ = std::min(selected_, count - 1);
    }
}
} // namespace fcitx::classicui
