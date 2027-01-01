/*
 * SPDX-FileCopyrightText: 2017-2017 CSSlayer <wengxt@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 */
#ifndef _FCITX_UI_CLASSIC_WAYLANDINPUTWINDOW_H_
#define _FCITX_UI_CLASSIC_WAYLANDINPUTWINDOW_H_

#include <cstddef>
#include <memory>
#include <wayland-util.h>
#include "fcitx-utils/rect.h"
#include "fcitx-utils/trackableobject.h"
#include "fcitx/inputcontext.h"
#include "ext_background_effect_manager_v1.h"
#include "ext_background_effect_surface_v1.h"
#include "inputwindow.h"
#include "zwp_input_panel_surface_v1.h"
#include "zwp_input_popup_surface_v2.h"

namespace fcitx::classicui {

class WaylandUI;
class WaylandWindow;
class WaylandCandidateMenu;

class WaylandInputWindow : public InputWindow {
public:
    WaylandInputWindow(WaylandUI *ui);
    ~WaylandInputWindow();

    void initPanel();
    void resetPanel();
    void update(InputContext *ic);
    void repaint();
    void
    setBlurManager(std::shared_ptr<wayland::ExtBackgroundEffectManagerV1> blur);
    void updateScale();

protected:
    bool setMenuCandidateIndex(int index) override;

private:
    void drawFrame(InputContext *ic, int width, int height) override;
    bool showCandidateMenu(size_t candidateIndex, const Rect &anchor);
    void clearCandidateMenu();
    void updateBlur();

    WaylandUI *ui_;
    wl_fixed_t scroll_ = 0;
    std::unique_ptr<wayland::ZwpInputPanelSurfaceV1> panelSurface_;
    TrackableObjectReference<InputContext> v2IC_;
    std::unique_ptr<wayland::ZwpInputPopupSurfaceV2> panelSurfaceV2_;
    std::unique_ptr<WaylandWindow> window_;
    std::unique_ptr<WaylandCandidateMenu> candidateMenu_;
    TrackableObjectReference<InputContext> repaintIC_;
    std::shared_ptr<wayland::ExtBackgroundEffectManagerV1> blurManager_;
    std::unique_ptr<wayland::ExtBackgroundEffectSurfaceV1> blur_;
};

} // namespace fcitx::classicui

#endif // _FCITX_UI_CLASSIC_WAYLANDINPUTWINDOW_H_
