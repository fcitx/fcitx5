/*
 * SPDX-FileCopyrightText: 2026 John Xu <JohnXu22786@users.noreply.github.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#ifndef _FCITX_UI_CLASSIC_CANDIDATEMENU_H_
#define _FCITX_UI_CLASSIC_CANDIDATEMENU_H_

#include <cstddef>
#include <memory>
#include <optional>
#include <vector>
#include <cairo.h>
#include <pango/pango-context.h>
#include <pango/pango-fontmap.h>
#include <pango/pango-layout.h>
#include <pango/pango-types.h>
#include "fcitx-utils/trackableobject.h"
#include "fcitx/candidateaction.h"
#include "candidatemenulayout.h"
#include "common.h"
#include "fixedcandidate.h"

namespace fcitx {
class CandidateList;
class InputContext;
} // namespace fcitx

namespace fcitx::classicui {

class ClassicUI;

// The candidate actions, Yoga layout, hit testing and painting are shared by
// the XCB and Wayland popup windows. The windows only own native resources.
class CandidateMenu {
public:
    struct Selection {
        TrackableObjectReference<InputContext> inputContext;
        std::weak_ptr<CandidateList> candidateList;
        CandidatePosition position;
        int id;

        void activate() const;
    };

    explicit CandidateMenu(ClassicUI *parent);
    void setFontDPI(int dpi);
    PangoContext *fontContext() const { return context_.get(); }
    bool show(InputContext *inputContext, CandidatePosition position);
    void clear();
    bool hover(int x, int y);
    std::optional<Selection> selectionAt(int x, int y) const;
    void paint(cairo_t *cr, double width, double height);

    bool visible() const { return visible_; }
    int width() const { return layoutGeometry_.width(); }
    int height() const { return layoutGeometry_.height(); }

private:
    ClassicUI *parent_;
    GObjectUniquePtr<PangoFontMap> fontMap_;
    double fontMapDefaultDPI_ = 96.0;
    GObjectUniquePtr<PangoContext> context_;
    GObjectUniquePtr<PangoLayout> layout_;
    CandidateMenuLayout layoutGeometry_;
    TrackableObjectReference<InputContext> inputContext_;
    std::weak_ptr<CandidateList> candidateList_;
    CandidatePosition position_;
    std::vector<CandidateAction> actions_;
    int hoveredIndex_ = -1;
    bool visible_ = false;
};

} // namespace fcitx::classicui

#endif // _FCITX_UI_CLASSIC_CANDIDATEMENU_H_
