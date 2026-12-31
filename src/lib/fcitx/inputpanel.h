/*
 * SPDX-FileCopyrightText: 2017-2017 CSSlayer <wengxt@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 */
#ifndef _FCITX_INPUTPANEL_H_
#define _FCITX_INPUTPANEL_H_

#include <functional>
#include <memory>
#include <fcitx-utils/macros.h>
#include <fcitx/candidatelist.h>
#include <fcitx/fcitxcore_export.h>
#include <fcitx/text.h>

/// \addtogroup FcitxCore
/// \{
/// \file
/// \brief Class for input panel in UI.

namespace fcitx {

class InputPanelOverlayPrivate;
class InputPanelPrivate;
class InputContext;

using CustomInputPanelCallback = std::function<void(InputContext *)>;

/**
 * Overlay content to display on the input panel when regular input panel
 * content is empty.
 *
 * @see InputPanel::setOverlay
 * @see InputPanel::overlay
 * @see Instance::showInputPanelOverlay
 * @since 5.1.26
 */
class FCITXCORE_EXPORT InputPanelOverlay {
public:
    InputPanelOverlay();
    FCITX_DECLARE_VIRTUAL_DTOR_COPY_AND_MOVE(InputPanelOverlay);

    const Text &message() const;
    InputPanelOverlay &setMessage(Text message);

    std::shared_ptr<CandidateList> candidateList() const;
    InputPanelOverlay &
    setCandidateList(std::unique_ptr<CandidateList> candidate);

    bool empty() const;

private:
    std::unique_ptr<InputPanelOverlayPrivate> d_ptr;
    FCITX_DECLARE_PRIVATE(InputPanelOverlay);
};

/**
 * Input Panel is usually a floating window that is display at the cursor of
 * input.
 *
 * But it can also be a embedded fixed window. The actual representation is
 * implementation-defined. In certain cases, all the information input panel is
 * forwarded to client and will be drawn by client.
 *
 * A common input panel is shown as
 *
 * | Aux Up   | Preedit          |
 * |----------|------------------|
 * | Aux down | Candidate 1, 2.. |
 * Or
 * | Aux Up | Preedit            |
 * |--------|--------------------|
 * | Aux down                    ||
 * | Candidate 1                 ||
 * | Candidate 2                 ||
 * | ...                         ||
 * | Candidate n                 ||
 */
class FCITXCORE_EXPORT InputPanel {
public:
    /// Construct a Input Panel associated with given input context.
    InputPanel(InputContext *ic);
    virtual ~InputPanel();

    const Text &preedit() const;
    void setPreedit(const Text &text);

    const Text &auxUp() const;
    void setAuxUp(const Text &text);

    const Text &auxDown() const;
    void setAuxDown(const Text &text);

    /// The preedit text embedded in client window.
    const Text &clientPreedit() const;
    void setClientPreedit(const Text &clientPreedit);

    std::shared_ptr<CandidateList> candidateList() const;
    void setCandidateList(std::unique_ptr<CandidateList> candidate);

    /**
     * An text message that allows the input method to display a message on top
     * of the input panel.
     *
     * When not empty, it should behave as if it is displayed in aux up.
     *
     * If you just need a naive implementation with timeout, consider using
     * Instance::showCustomInputMethodInformation.
     *
     * This is intended to be used by a third party to display some message when
     * engine/temp mode is controlling the input panel.
     *
     * This message should still be considered as temporary and
     * InputPanel::reset will still clear it when the input panel current owner
     * want to reset.
     *
     * @see Instance::showInputMethodInformation
     * @see Instance::showCustomInputMethodInformation
     *
     * @since 5.1.22
     */
    const Text &overlayMessage() const;

    /**
     * Set an overlay message on the input panel.
     *
     * It will not be shown if input panel has content, otherwise it will be
     * shown as if it is in aux up.
     *
     * @param text the message to display.
     *
     * @since 5.1.22
     */
    void setOverlayMessage(Text text);

    /**
     * Return the overlay content set on the input panel, if any.
     *
     * When non-null and input panel has no regular content, UI should display
     * its message() (as aux up) and candidateList(), and forward candidate
     * interaction (such as selection and paging) to its candidateList().
     *
     * The overlay should still be considered temporary and InputPanel::reset
     * will clear it when the input panel current owner wants to reset.
     *
     * @return overlay content, or nullptr if no overlay is set.
     *
     * @see setOverlay
     * @see Instance::showInputPanelOverlay
     *
     * @since 5.1.26
     */
    std::shared_ptr<const InputPanelOverlay> overlay() const;

    /**
     * Set overlay content on the input panel.
     *
     * Passing nullptr or an empty InputPanelOverlay clears the current overlay.
     * The overlay will not be shown if input panel has regular content.
     *
     * @param overlay the overlay content to display.
     *
     * @see overlay
     *
     * @since 5.1.26
     */
    void setOverlay(std::unique_ptr<InputPanelOverlay> overlay);

    /**
     * Return the candidate list that should be displayed by the UI.
     *
     * Returns overlay()->candidateList() when the regular input panel is empty
     * and an overlay is set, otherwise returns candidateList(). This is
     * intended for UI implementations (rendering and forwarding candidate
     * interaction), not for input method engines inspecting their own candidate
     * list.
     *
     * @return candidate list to display, or nullptr.
     *
     * @see candidateList
     * @see overlay
     * @see empty
     *
     * @since 5.1.26
     */
    std::shared_ptr<CandidateList> candidateListForDisplay() const;

    /**
     * Return the current input panel display callback.
     *
     * @see setCustomInputPanelCallback
     * @return current custom ui callback
     * @since 5.0.24
     */
    const CustomInputPanelCallback &customInputPanelCallback() const;

    /**
     * Set a custom callback to display the input panel.
     *
     * When this is set,
     * Instance::updateUserInterface(UserInterfaceComponent::InputPanel) will
     * trigger a call to the callback function instead. The capability flag
     * ClientSideInputPanel will not be respected, but the clientPreedit will
     * still be sent if InputContext::updatePreedit is called.
     *
     * All the UI display batching logic still applies. The actual update that
     * triggers this callback will be called as a deferred event after current
     * event. If you need UI update right away (rare), you can still true as
     * immediate to Instance::updateUserInterface.
     *
     * @param callback callback to display input panel.
     *
     * @since 5.0.24
     */
    void setCustomInputPanelCallback(CustomInputPanelCallback callback);

    const CustomInputPanelCallback &customVirtualKeyboardCallback() const;

    void setCustomVirtualKeyboardCallback(CustomInputPanelCallback callback);

    void reset();

    /// Whether input panel is totally empty.
    bool empty() const;

private:
    std::unique_ptr<InputPanelPrivate> d_ptr;
    FCITX_DECLARE_PRIVATE(InputPanel);
};
} // namespace fcitx

#endif // _FCITX_INPUTPANEL_H_
