/**
 * @file src/platform/windows/virtual_display.h
 * @brief One SudoVDA virtual display that Sunshine keeps alive while it runs.
 *
 * Modelled on Apollo's virtual display support, reduced to what a stream needs:
 * one display at the client's resolution, on a chosen GPU, kept alive by the
 * driver's watchdog ping and re-created if it disappears. If Sunshine dies,
 * the watchdog stops being pinged and the driver removes the display itself.
 */
#pragma once

#include <string>

namespace platf::vdd {
  /**
   * @brief Make sure the virtual display exists with this mode, creating or re-creating it as needed.
   * @param width Width in pixels.
   * @param height Height in pixels.
   * @param fps Refresh rate in frames per second.
   * @param adapter_name GPU description (as in DXGI) to render the display on; empty for the driver's choice.
   * @return The display's GDI name (for example `\\.\DISPLAY7`), or empty if the driver is missing or failed.
   */
  std::string ensure(unsigned width, unsigned height, unsigned fps, const std::string &adapter_name);

  /**
   * @brief Remove the virtual display, if there is one.
   */
  void remove();
}  // namespace platf::vdd
