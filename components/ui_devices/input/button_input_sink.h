// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file button_input_sink.h
 * @brief What a button press can do to the screen, seen from the button router
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

namespace PMDisplayUI
{

class IButtonInputSink
{
  public:
    virtual ~IButtonInputSink() = default;

    /// false while the layout is not running (never started, or its display failed)
    virtual bool acceptsInput() const = 0;

    virtual void requestNextScreen() = 0;
    virtual void requestPreviousScreen() = 0;
};

} // namespace PMDisplayUI
