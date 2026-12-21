#pragma once

#include <QSettings>

// Selects an external Vulkan frame generation layer for this process.
namespace FrameGen
{
    // Must run before the first Vulkan instance is created. Expects the CuNNy
    // settings group to be open.
    void configureLayer(QSettings& settings);

    // Matches MAKO's output rate to the display. It queues frames without pacing
    // them, so too low a multiplier shows real and generated frames unevenly.
    void configureStream(int streamFps, double displayHz);
}
