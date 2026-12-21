#pragma once

#include <QSettings>

// Selects an external Vulkan frame generation layer for this process.
namespace FrameGen
{
    // Must run before the first Vulkan instance is created. Expects the CuNNy
    // settings group to be open.
    void configureLayer(QSettings& settings);

    // Applies the automatic multiplier, which matches the output to the display.
    // MAKO does not pace its frames, so too low a multiplier shows them unevenly.
    void configureStream(int streamFps, int displayHz);
}
