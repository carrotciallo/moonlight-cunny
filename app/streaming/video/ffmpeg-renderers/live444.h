#pragma once

#include <libplacebo/dispatch.h>
#include <libplacebo/renderer.h>

struct AVFrame;

// Unpacks frames of the 4:4:4 side channel on the GPU
class Live444 {
public:
    // Maps the side channel's newest picture in place of the original frame.
    // Returns false if the original should be shown instead.
    bool map(pl_log log, pl_gpu gpu, const AVFrame* original, pl_frame* mapped);

    void destroy(pl_gpu gpu);

private:
    bool unpack(pl_log log, pl_gpu gpu, const AVFrame* packed);

    pl_dispatch m_Dispatch = nullptr;
    pl_frame m_Picture = {};
    // Held until its successor is unpacked, so the decoder cannot reuse a surface the GPU still reads
    AVFrame* m_Packed = nullptr;
    bool m_Active = false;
    bool m_Failed = false;
};
