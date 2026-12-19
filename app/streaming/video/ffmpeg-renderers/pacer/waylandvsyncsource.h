#pragma once

#include "pacer.h"

#include <wayland-client-core.h>
#include <wayland-client-protocol.h>

#include <atomic>
#include <cstdint>

class WaylandVsyncSource : public IVsyncSource
{
public:
    WaylandVsyncSource(Pacer* pacer);

    virtual ~WaylandVsyncSource();

    virtual bool initialize(SDL_Window* window, int displayFps) override;

    virtual bool isAsync() override;

    virtual bool waitForVsync() override;

private:
    static void frameDone(void* data, struct wl_callback* oldCb, uint32_t time);

    static const struct wl_callback_listener s_FrameListener;

    Pacer* m_Pacer;
    wl_display* m_Display;
    wl_surface* m_Surface;
    wl_callback* m_Callback;
    int m_DisplayFps;

    // Local CLOCK_MONOTONIC arrival time (us) of the most recent frame
    // callback. Callbacks are armed without committing (see the .cpp file),
    // so they only arrive when the renderer presents; waitForVsync() uses
    // them as phase samples for a free-running vblank timer.
    std::atomic<int64_t> m_LastCallbackUs;
};

