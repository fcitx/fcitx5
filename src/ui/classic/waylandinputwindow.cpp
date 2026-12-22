/*
 * SPDX-FileCopyrightText: 2017-2017 CSSlayer <wengxt@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 */
#include "waylandinputwindow.h"
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <cairo.h>
#include "fcitx-utils/rect.h"
#include "fcitx/inputcontext.h"
#include "common.h"
#include "ext_background_effect_manager_v1.h"
#include "inputwindow.h"
#include "theme.h"
#include "waylandcandidatemenu.h"
#include "waylandim_public.h"
#include "waylandui.h"
#include "waylandwindow.h"
#include "wl_compositor.h"
#include "wl_region.h"
#include "zwp_input_method_v2.h"
#include "zwp_input_panel_v1.h"

#ifdef __linux__
#include <linux/input-event-codes.h>
#elif __FreeBSD__
#include <dev/evdev/input-event-codes.h>
#else
#define BTN_LEFT 0x110
#define BTN_RIGHT 0x111
#endif

namespace fcitx::classicui {

WaylandInputWindow::WaylandInputWindow(WaylandUI *ui)
    : InputWindow(ui->parent()), ui_(ui), window_(ui->newWindow()) {
    window_->createWindow();
    candidateMenu_ = std::make_unique<WaylandCandidateMenu>(ui_, window_.get());
    candidateMenu_->hidden().connect([this]() { clearCandidateMenu(); });
    window_->repaint().connect([this]() {
        if (auto *ic = repaintIC_.get()) {
            if (ic->hasFocus()) {
                repaint();
            }
        }
    });
    window_->click().connect(
        [this](int x, int y, uint32_t button, uint32_t state) {
            if (state != WL_POINTER_BUTTON_STATE_PRESSED) {
                return;
            }
            if (button == BTN_RIGHT) {
                if (candidateMenu_->visible()) {
                    clearCandidateMenu();
                } else if (int idx = candidateIndexAt(x, y); idx >= 0) {
                    showCandidateMenu(idx, candidateRegions_[idx]);
                }
            } else if (button == BTN_LEFT) {
                clearCandidateMenu();
                click(x, y);
            }
        });
    window_->hover().connect([this](int x, int y) {
        if (hover(x, y)) {
            repaint();
        }
    });
    window_->leave().connect([this]() {
        if (hover(-1, -1)) {
            repaint();
        }
    });
    window_->touchDown().connect([this](int x, int y) {
        clearCandidateMenu();
        click(x, y);
    });
    window_->touchUp().connect([](int, int) {
        // do nothing
    });
    window_->axis().connect([this](int, int, uint32_t axis, wl_fixed_t value) {
        if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL) {
            return;
        }
        scroll_ += value;
        bool triggered = false;
        while (scroll_ >= 2560) {
            scroll_ -= 2560;
            wheel(/*up=*/false);
            triggered = true;
        }
        while (scroll_ <= -2560) {
            scroll_ += 2560;
            wheel(/*up=*/true);
            triggered = true;
        }
        if (triggered) {
            repaint();
        }
    });

    initPanel();
}

WaylandInputWindow::~WaylandInputWindow() = default;

void WaylandInputWindow::initPanel() {
    if (!window_->surface()) {
        window_->createWindow();
        updateBlur();
    }

    setFontDPI(*parent_->config().forceWaylandDPI);
    candidateMenu_->setFontDPI(*parent_->config().forceWaylandDPI);
}

void WaylandInputWindow::setBlurManager(
    std::shared_ptr<wayland::ExtBackgroundEffectManagerV1> blur) {
    blurManager_ = std::move(blur);
    updateBlur();
    candidateMenu_->setBlurManager(blurManager_);
}

void WaylandInputWindow::updateBlur() {
    if (!window_->surface()) {
        return;
    }
    blur_.reset();
    if (!blurManager_) {
        return;
    }

    auto compositor = ui_->display()->getGlobal<wayland::WlCompositor>();
    if (!compositor) {
        return;
    }
    auto width = window_->width();
    auto height = window_->height();
    Rect rect(0, 0, width, height);
    shrink(rect, *ui_->parent()->theme().inputPanel->blurMargin);
    if (!*ui_->parent()->theme().inputPanel->enableBlur || rect.isEmpty()) {
        return;
    }
    std::vector<uint32_t> data;
    std::unique_ptr<wayland::WlRegion> region(compositor->createRegion());
    if (ui_->parent()->theme().inputPanel->blurMask->empty()) {
        region->add(rect.left(), rect.top(), rect.width(), rect.height());
    } else {
        auto regions =
            parent_->theme().mask(parent_->theme().maskConfig(), width, height);
        for (const auto &rect : regions) {
            region->add(rect.left(), rect.top(), rect.width(), rect.height());
        }
    }
    blur_.reset(blurManager_->getBackgroundEffect(window_->surface()));
    blur_->setBlurRegion(region.get());
}

void WaylandInputWindow::updateScale() {
    window_->updateScale();
    candidateMenu_->updateScale();
}

bool WaylandInputWindow::setMenuCandidateIndex(int index) {
    if (InputWindow::setMenuCandidateIndex(index)) {
        repaint();
        return true;
    }
    return false;
}

void WaylandInputWindow::clearCandidateMenu() {
    candidateMenu_->clear();
    setMenuCandidateIndex(-1);
}

bool WaylandInputWindow::showCandidateMenu(size_t candidateIndex,
                                           const Rect &anchor) {
    auto position = menuPosition(candidateIndex);
    if (!position ||
        !candidateMenu_->show(inputContext_.get(), *position, anchor)) {
        return false;
    }
    setMenuCandidateIndex(static_cast<int>(candidateIndex));
    return true;
}

void WaylandInputWindow::resetPanel() {
    clearCandidateMenu();
    panelSurface_.reset();
}

void WaylandInputWindow::update(fcitx::InputContext *ic) {
    const auto oldVisible = visible();
    auto [width, height] = InputWindow::update(ic);
    clearCandidateMenu();
    CLASSICUI_DEBUG() << "Wayland Input Window visible:" << visible()
                      << " for IC program:"
                      << (ic ? ic->program() : std::string("-"))
                      << " frontend:" << (ic ? ic->frontendName() : "-");
    if (!oldVisible && !visible()) {
        CLASSICUI_DEBUG() << "Wayland Input Window has been hidden.";
        return;
    }

    if (!visible()) {
        CLASSICUI_DEBUG() << "Hide Wayland Input Window.";
        hoverIndex_ = -1;
        window_->hide();
        repaintIC_.unwatch();
        panelSurface_.reset();
        panelSurfaceV2_.reset();
        blur_.reset();
        candidateMenu_->destroyWindow();
        window_->destroyWindow();
        return;
    }

    assert(!visible() || ic != nullptr);

    CLASSICUI_DEBUG()
        << "Wayland Input Window is visible, ensure surface is created.";
    initPanel();
    candidateMenu_->createWindow();
    if (ic->frontendName() == "wayland_v2") {
        if (!panelSurfaceV2_ || ic != v2IC_.get()) {
            candidateMenu_->resetSubsurface();
            auto *waylandim = ui_->parent()->waylandim();
            if (!waylandim) {
                CLASSICUI_ERROR()
                    << "Failed to request waylandim addon, this should not "
                       "happen since we have wayland_v2 input context.";
                return;
            }
            auto *im = waylandim->call<IWaylandIMModule::getInputMethodV2>(ic);
            if (!im) {
                CLASSICUI_ERROR()
                    << "Failed to request get zwp_input_method_v2 object, this "
                       "should not happen since we have wayland_v2 input "
                       "context.";
                return;
            }
            v2IC_ = ic->watch();
            panelSurfaceV2_.reset();
            panelSurfaceV2_.reset(im->getInputPopupSurface(window_->surface()));
        }
    } else if (ic->frontendName() == "wayland") {
        auto panel = ui_->display()->getGlobal<wayland::ZwpInputPanelV1>();
        if (!panel) {
            return;
        }
        if (!panelSurface_) {
            panelSurface_.reset(
                panel->getInputPanelSurface(window_->surface()));
            panelSurface_->setOverlayPanel();
        }
    }
    if (!panelSurface_ && !panelSurfaceV2_) {
        CLASSICUI_DEBUG() << "No Panel surface available, return.";
        return;
    }

    drawFrame(ic, width, height);
    repaintIC_ = ic->watch();
}

void WaylandInputWindow::drawFrame(InputContext *, int width, int height) {
    if (!panelSurface_ && !panelSurfaceV2_) {
        return;
    }
    if (width != window_->width() || height != window_->height()) {
        window_->resize(width, height);
        updateBlur();
    }
    repaint();
}

void WaylandInputWindow::repaint() {
    if (!visible()) {
        return;
    }

    if (auto *surface = window_->prerender()) {
        cairo_t *c = cairo_create(surface);
        auto surfaceWidth = cairo_image_surface_get_width(surface);
        auto surfaceHeight = cairo_image_surface_get_height(surface);
        cairo_surface_set_device_scale(
            cairo_get_target(c),
            window_->bufferScale() / WaylandWindow::ScaleDominatorF,
            window_->bufferScale() / WaylandWindow::ScaleDominatorF);
        paint(c,
              surfaceWidth * WaylandWindow::ScaleDominatorF /
                  window_->bufferScale(),
              surfaceHeight * WaylandWindow::ScaleDominatorF /
                  window_->bufferScale());
        cairo_destroy(c);
        window_->render();
    }
}

} // namespace fcitx::classicui
