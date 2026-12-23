#include "live444.h"

#include "SDL_compat.h"
#include "streaming/sidechannel444.h"

// Implementation in plvk_c.c
#define PL_LIBAV_IMPLEMENTATION 0
#include <libplacebo/utils/libav.h>
#include <libplacebo/shaders/custom.h>

bool Live444::map(pl_log log, pl_gpu gpu, const AVFrame* original, pl_frame* mapped)
{
    AVFrame* packed = nullptr;
    if (!m_Failed && original->width == 1920 && original->height == 1080 &&
            original->color_trc != AVCOL_TRC_SMPTE2084 && original->color_trc != AVCOL_TRC_ARIB_STD_B67) {
        packed = SideChannel444::latestFrame();
    }

    if ((packed != nullptr) != m_Active) {
        m_Active = packed != nullptr;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Live444: %s",
                    m_Active ? "using reconstructed 10-bit 4:4:4" : "stale, reverting to Sunshine");
    }
    if (!packed) {
        return false;
    }

    // The stream may render the same side channel frame more than once
    if (!m_Packed || packed->pts != m_Packed->pts) {
        if (!unpack(log, gpu, packed)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Live444: cannot unpack a frame on the GPU");
            m_Failed = true;
            av_frame_free(&packed);
            return false;
        }
        std::swap(m_Packed, packed);
    }
    av_frame_free(&packed);
    *mapped = m_Picture;
    return true;
}

bool Live444::unpack(pl_log log, pl_gpu gpu, const AVFrame* packed)
{
    if (!m_Dispatch) {
        m_Dispatch = pl_dispatch_create(log, gpu);
    }
    if (!m_Picture.planes[0].texture) {
        pl_tex_params params = {};
        params.w = 1920;
        params.h = 1080;
        params.format = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16,
                                    (pl_fmt_caps)(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_LINEAR));
        params.renderable = true;
        params.sampleable = true;
        m_Picture.planes[0].texture = params.format ? pl_tex_create(gpu, &params) : nullptr;
        if (!m_Picture.planes[0].texture) {
            return false;
        }
        m_Picture.num_planes = 1;
        m_Picture.planes[0].components = 3;
        for (int i = 0; i < 3; i++) {
            m_Picture.planes[0].component_mapping[i] = i;
        }
        m_Picture.crop = { 0, 0, 1920, 1080 };
    }

    pl_frame source;
    pl_avframe_params mapParams = {};
    mapParams.frame = packed;
    if (!pl_map_avframe_ex(gpu, &source, &mapParams)) {
        return false;
    }
    m_Picture.repr = source.repr;
    m_Picture.color = source.color;

    pl_shader_desc planes[2] = {};
    for (int i = 0; i < 2; i++) {
        planes[i].desc.name = i == 0 ? "luma" : "chroma";
        planes[i].desc.type = PL_DESC_SAMPLED_TEX;
        planes[i].binding.object = source.planes[i].texture;
    }
    // The packed layout is described in cunny/capture444.c
    pl_custom_shader shader = {};
    shader.description = "4:4:4 side channel";
    shader.body =
        "ivec2 p = ivec2(gl_FragCoord.xy);\n"
        "ivec2 half_p = p / 2;\n"
        "color = vec4(texelFetch(luma, p, 0).r, 0.0, 0.0, 1.0);\n"
        "if (p.y % 2 == 0) {\n"
        "    color.gb = texelFetch(chroma, ivec2(half_p.x, half_p.y + p.x % 2 * 540), 0).rg;\n"
        "} else {\n"
        "    color.g = texelFetch(luma, ivec2(p.x, 1080 + half_p.y), 0).r;\n"
        "    color.b = texelFetch(luma, ivec2(p.x, 1620 + half_p.y), 0).r;\n"
        "}\n";
    shader.input = PL_SHADER_SIG_NONE;
    shader.output = PL_SHADER_SIG_COLOR;
    shader.descriptors = planes;
    shader.num_descriptors = 2;
    shader.output_w = 1920;
    shader.output_h = 1080;

    pl_shader pass = pl_dispatch_begin(m_Dispatch);
    pl_dispatch_params dispatch = {};
    dispatch.shader = &pass;
    dispatch.target = m_Picture.planes[0].texture;
    const bool ok = pl_shader_custom(pass, &shader) && pl_dispatch_finish(m_Dispatch, &dispatch);
    pl_dispatch_abort(m_Dispatch, &pass);  // Does nothing after a successful dispatch
    pl_unmap_avframe(gpu, &source);
    return ok;
}

void Live444::destroy(pl_gpu gpu)
{
    pl_tex_destroy(gpu, &m_Picture.planes[0].texture);
    pl_dispatch_destroy(&m_Dispatch);
    av_frame_free(&m_Packed);
}
