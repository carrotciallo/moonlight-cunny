// Capture the scanout buffer, pack full chroma into one double-height 4:2:0
// surface on the GPU and write it to standard output as AV1 in NUT.
//
// Packed layout, W x 2H, 4:2:0:
//   luma   rows 0..H-1        Y
//          rows H..3H/2-1     U of the odd source rows
//          rows 3H/2..2H-1    V of the odd source rows
//   chroma rows 0..H/2-1      U and V of the even rows, even columns
//          rows H/2..H-1      U and V of the even rows, odd columns
//
// Needs CAP_SYS_ADMIN to export the framebuffer and CAP_SYS_NICE for priority.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#include <drm_fourcc.h>
#include <gbm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/opt.h>

enum { W = 1920, H = 1080, MAX_SURFACES = 16, KEEPALIVE_US = 50000 };

static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_to_texture;
static EGLDisplay display;

static void die(const char *format, ...) {
    va_list args;
    va_start(args, format);
    fputs("Capture444: ", stderr);
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
    exit(1);
}

static void check(int ret, const char *what) {
    if (ret < 0) die("%s: %s", what, av_err2str(ret));
}

static int64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * INT64_C(1000000) + t.tv_nsec / 1000;
}

static void prioritize(pid_t pid) {
    if (sched_setscheduler(pid, SCHED_OTHER, &(struct sched_param){0}) ||
        setpriority(PRIO_PROCESS, pid, -10))
        fprintf(stderr, "Capture444: cannot raise the priority of %d: %s\n", pid, strerror(errno));
}

// Distributions with automatic nice rules, such as CachyOS, run SSH sessions in
// the idle class. A busy game then starves both this process and its connection.
static void raise_priority(void) {
    prioritize(0);
    char path[64], comm[32], state;
    for (int pid = getppid(), parent; pid > 1; pid = parent) {
        snprintf(path, sizeof(path), "/proc/%d/stat", pid);
        FILE *stat = fopen(path, "r");
        int fields = stat ? fscanf(stat, "%*d (%31[^)]) %c %d", comm, &state, &parent) : 0;
        if (stat) fclose(stat);
        if (fields != 3) return;
        if (!strncmp(comm, "sshd", 4)) {
            prioritize(pid);
            return;
        }
    }
}

struct screen {
    int fd;
    uint32_t plane, crtc;
    unsigned pipe;
};

// Gamescope composites into one plane while a stream is active. Take the first
// visible plane that is not a cursor.
static int find_plane(struct screen *s) {
    drmModePlaneRes *planes = drmModeGetPlaneResources(s->fd);
    drmModeRes *resources = drmModeGetResources(s->fd);
    s->plane = 0;
    for (uint32_t i = 0; planes && resources && i < planes->count_planes && !s->plane; i++) {
        drmModePlane *plane = drmModeGetPlane(s->fd, planes->planes[i]);
        if (!plane) continue;
        uint64_t type = DRM_PLANE_TYPE_CURSOR;
        drmModeObjectProperties *props =
            drmModeObjectGetProperties(s->fd, plane->plane_id, DRM_MODE_OBJECT_PLANE);
        for (uint32_t j = 0; props && j < props->count_props; j++) {
            drmModePropertyRes *prop = drmModeGetProperty(s->fd, props->props[j]);
            if (prop && !strcmp(prop->name, "type")) type = props->prop_values[j];
            drmModeFreeProperty(prop);
        }
        drmModeFreeObjectProperties(props);
        if (plane->fb_id && plane->crtc_id && type != DRM_PLANE_TYPE_CURSOR) {
            s->plane = plane->plane_id;
            s->crtc = plane->crtc_id;
            for (int j = 0; j < resources->count_crtcs; j++)
                if (resources->crtcs[j] == s->crtc) s->pipe = j;
        }
        drmModeFreePlane(plane);
    }
    drmModeFreeResources(resources);
    drmModeFreePlaneResources(planes);
    return s->plane != 0;
}

static struct screen open_screen(void) {
    for (int i = 0; i < 16; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/dri/card%d", i);
        struct screen s = {.fd = open(path, O_RDWR | O_CLOEXEC)};
        if (s.fd < 0) continue;
        drmSetClientCap(s.fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
        if (find_plane(&s)) return s;
        close(s.fd);
    }
    die("no active display");
    __builtin_unreachable();
}

static uint32_t current_fb(struct screen *s) {
    drmModePlane *plane = drmModeGetPlane(s->fd, s->plane);
    uint32_t fb = plane ? plane->fb_id : 0;
    drmModeFreePlane(plane);
    return fb;
}

static void wait_vblank(const struct screen *s) {
    drmVBlank wait = {.request = {
        .type = DRM_VBLANK_RELATIVE | (s->pipe << DRM_VBLANK_HIGH_CRTC_SHIFT), .sequence = 1}};
    if (drmWaitVBlank(s->fd, &wait)) usleep(8000);
}

static GLuint import(uint32_t fourcc, int width, int height, uint64_t modifier, int planes,
                     const int *fds, const uint32_t *offsets, const uint32_t *pitches) {
    EGLAttrib attributes[6 + 4*10 + 1];
    int n = 0;
#define ADD(name, value) (attributes[n++] = (name), attributes[n++] = (EGLAttrib)(value))
    ADD(EGL_WIDTH, width);
    ADD(EGL_HEIGHT, height);
    ADD(EGL_LINUX_DRM_FOURCC_EXT, fourcc);
    for (int i = 0; i < planes; i++) {
        // The fourth plane's tokens are not contiguous with the others.
        ADD(i < 3 ? EGL_DMA_BUF_PLANE0_FD_EXT + 3*i : EGL_DMA_BUF_PLANE3_FD_EXT, fds[i]);
        ADD(i < 3 ? EGL_DMA_BUF_PLANE0_OFFSET_EXT + 3*i : EGL_DMA_BUF_PLANE3_OFFSET_EXT, offsets[i]);
        ADD(i < 3 ? EGL_DMA_BUF_PLANE0_PITCH_EXT + 3*i : EGL_DMA_BUF_PLANE3_PITCH_EXT, pitches[i]);
        if (modifier != DRM_FORMAT_MOD_INVALID) {
            ADD(EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT + 2*i, modifier & 0xffffffff);
            ADD(EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT + 2*i, modifier >> 32);
        }
    }
#undef ADD
    attributes[n] = EGL_NONE;
    EGLImage image = eglCreateImage(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attributes);
    if (!image) die("cannot import a %.4s buffer: EGL error 0x%x", (const char *)&fourcc, eglGetError());
    GLuint texture;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    image_to_texture(GL_TEXTURE_2D, image);
    eglDestroyImage(display, image);
    return texture;
}

// Returns zero when the framebuffer went away between the query and the export.
static GLuint import_screen(const struct screen *s, uint32_t id) {
    drmModeFB2 *fb = drmModeGetFB2(s->fd, id);
    if (!fb) return 0;
    if (!fb->handles[0]) die("cannot export the framebuffer; CAP_SYS_ADMIN is missing");
    int fds[4], planes = 0;
    for (; planes < 4 && fb->handles[planes]; planes++)
        if (drmPrimeHandleToFD(s->fd, fb->handles[planes], O_CLOEXEC, &fds[planes]))
            die("cannot export the framebuffer: %s", strerror(errno));
    GLuint texture = import(fb->pixel_format, fb->width, fb->height,
                            fb->flags & DRM_MODE_FB_MODIFIERS ? fb->modifier : DRM_FORMAT_MOD_INVALID,
                            planes, fds, fb->offsets, fb->pitches);
    for (int i = 0; i < planes; i++) {
        close(fds[i]);
        int seen = 0;
        for (int j = 0; j < i; j++) seen |= fb->handles[j] == fb->handles[i];
        if (!seen) drmCloseBufferHandle(s->fd, fb->handles[i]);
    }
    drmModeFreeFB2(fb);
    return texture;
}

static void start_gl(const char *node) {
    int fd = open(node, O_RDWR | O_CLOEXEC);
    struct gbm_device *gbm = fd < 0 ? NULL : gbm_create_device(fd);
    if (!gbm) die("cannot open %s", node);
    display = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm, NULL);
    if (!eglInitialize(display, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API)) die("cannot start EGL");
    const EGLint attributes[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2,
                                 EGL_CONTEXT_PRIORITY_LEVEL_IMG, EGL_CONTEXT_PRIORITY_HIGH_IMG, EGL_NONE};
    EGLContext context = eglCreateContext(display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attributes);
    if (!context || !eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context))
        die("cannot create a GLES context: EGL error 0x%x", eglGetError());
    image_to_texture = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    GLuint vao;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
}

static GLuint compile(GLenum type, const char *source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    GLint ok;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(shader, sizeof(log), NULL, log);
        die("shader: %s", log);
    }
    return shader;
}

#define HEAD "#version 320 es\nprecision highp float;\nprecision highp int;\n" \
    "uniform sampler2D screen;\nconst ivec2 size = ivec2(1920, 1080);\n" \
    "vec3 rgb(ivec2 p) { return texture(screen, (vec2(p) + 0.5) / vec2(size)).rgb; }\n" \
    /* Limited-range BT.709 codes, stored in the upper ten bits of P010. */ \
    "float luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }\n" \
    "vec2 chroma(vec3 c) { return (c.br - luma(c)) / vec2(1.8556, 1.5748); }\n" \
    "vec2 pack(vec2 code) { return floor(code + 0.5) * 64.0 / 65535.0; }\n"

static GLuint link_program(const char *fragment) {
    GLuint program = glCreateProgram();
    glAttachShader(program, compile(GL_VERTEX_SHADER,
        "#version 320 es\nvoid main() {\n"
        "  gl_Position = vec4(gl_VertexID == 1 ? 3 : -1, gl_VertexID == 2 ? 3 : -1, 0, 1);\n}\n"));
    glAttachShader(program, compile(GL_FRAGMENT_SHADER, fragment));
    glLinkProgram(program);
    GLint ok;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) die("cannot link a shader program");
    return program;
}

struct target {
    void *surface;
    GLuint fbo[2];
};

static struct target *target_for(AVFrame *frame) {
    static struct target targets[MAX_SURFACES];
    int i = 0;
    while (i < MAX_SURFACES && targets[i].fbo[0] && targets[i].surface != frame->data[3]) i++;
    if (i == MAX_SURFACES) die("the encoder uses too many surfaces");
    struct target *t = &targets[i];
    if (t->fbo[0]) return t;
    t->surface = frame->data[3];
    AVFrame *map = av_frame_alloc();
    if (!map) die("out of memory");
    map->format = AV_PIX_FMT_DRM_PRIME;
    check(av_hwframe_map(map, frame, AV_HWFRAME_MAP_WRITE | AV_HWFRAME_MAP_OVERWRITE), "export surface");
    const AVDRMFrameDescriptor *desc = (const AVDRMFrameDescriptor *)map->data[0];
    if (desc->nb_layers != 2) die("unexpected encoder surface layout");
    glGenFramebuffers(2, t->fbo);
    for (int layer = 0; layer < 2; layer++) {
        const AVDRMLayerDescriptor *l = &desc->layers[layer];
        int fds[AV_DRM_MAX_PLANES];
        uint32_t offsets[AV_DRM_MAX_PLANES], pitches[AV_DRM_MAX_PLANES];
        for (int p = 0; p < l->nb_planes; p++) {
            fds[p] = desc->objects[l->planes[p].object_index].fd;
            offsets[p] = l->planes[p].offset;
            pitches[p] = l->planes[p].pitch;
        }
        GLuint texture = import(l->format, W >> layer, 2*H >> layer,
                                desc->objects[l->planes[0].object_index].format_modifier,
                                l->nb_planes, fds, offsets, pitches);
        glBindFramebuffer(GL_FRAMEBUFFER, t->fbo[layer]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            die("cannot render to the encoder surface");
    }
    // The textures keep the buffers alive. The map would keep the surface out of the pool.
    av_frame_free(&map);
    return t;
}

static AVCodecContext *open_encoder(const char *node, int fps) {
    AVBufferRef *device = NULL;
    check(av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_VAAPI, node, NULL, 0), "open VAAPI");
    AVBufferRef *frames = av_hwframe_ctx_alloc(device);
    const AVCodec *codec = avcodec_find_encoder_by_name("av1_vaapi");
    AVCodecContext *enc = codec ? avcodec_alloc_context3(codec) : NULL;
    if (!frames || !enc) die("av1_vaapi is not available");
    AVHWFramesContext *ctx = (AVHWFramesContext *)frames->data;
    ctx->format = AV_PIX_FMT_VAAPI;
    ctx->sw_format = AV_PIX_FMT_P010;
    ctx->width = enc->width = W;
    ctx->height = enc->height = 2*H;
    check(av_hwframe_ctx_init(frames), "allocate encoder surfaces");
    enc->pix_fmt = AV_PIX_FMT_VAAPI;
    enc->hw_frames_ctx = frames;
    enc->time_base = (AVRational){1, 1000000};
    enc->framerate = (AVRational){fps, 1};
    enc->colorspace = AVCOL_SPC_BT709;
    enc->color_primaries = AVCOL_PRI_BT709;
    enc->color_trc = AVCOL_TRC_BT709;
    enc->color_range = AVCOL_RANGE_MPEG;
    enc->max_b_frames = 0;
    // The transport is reliable, so periodic key frames would only add bitrate spikes.
    enc->gop_size = 1000000;
    enc->global_quality = 12;
    // The default depth of two holds every frame back until the next one arrives.
    av_opt_set_int(enc->priv_data, "async_depth", 1, 0);
    av_opt_set(enc->priv_data, "rc_mode", "CQP", 0);
    enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    check(avcodec_open2(enc, codec, NULL), "open the AV1 encoder");
    av_buffer_unref(&device);
    return enc;
}

static AVFormatContext *open_output(const AVCodecContext *enc) {
    AVFormatContext *out = NULL;
    check(avformat_alloc_output_context2(&out, NULL, "nut", "pipe:1"), "open the output");
    AVStream *stream = avformat_new_stream(out, NULL);
    if (!stream) die("out of memory");
    check(avcodec_parameters_from_context(stream->codecpar, enc), "describe the stream");
    stream->time_base = enc->time_base;
    out->flags |= AVFMT_FLAG_FLUSH_PACKETS;
    check(avio_open(&out->pb, "pipe:1", AVIO_FLAG_WRITE), "open the output");
    check(avformat_write_header(out, NULL), "write the header");
    return out;
}

int main(int argc, char **argv) {
    const int fps = argc == 2 ? atoi(argv[1]) : 60;
    if (argc > 2 || fps < 1 || fps > 240) {
        fprintf(stderr, "Usage: capture444 [FPS]\n");
        return 2;
    }
    raise_priority();
    struct screen screen = open_screen();
    char *node = drmGetRenderDeviceNameFromFd(screen.fd);
    if (!node) die("no render node");
    start_gl(node);
    const GLuint programs[2] = {
        link_program(HEAD "out float color;\nvoid main() {\n"
            "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
            "  if (p.y < size.y) { color = pack(vec2(64.0 + 876.0 * luma(rgb(p)))).x; return; }\n"
            "  int row = p.y - size.y, plane = row / (size.y / 2);\n"
            "  row -= plane * size.y / 2;\n"
            "  color = pack(512.0 + 896.0 * chroma(rgb(ivec2(p.x, 2 * row + 1))))[plane];\n}\n"),
        link_program(HEAD "out vec2 color;\nvoid main() {\n"
            "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
            "  int right = p.y / (size.y / 2);\n"
            "  p.y -= right * size.y / 2;\n"
            "  color = pack(512.0 + 896.0 * chroma(rgb(2 * p + ivec2(right, 0))));\n}\n"),
    };
    AVCodecContext *enc = open_encoder(node, fps);
    AVFormatContext *out = open_output(enc);
    AVStream *stream = out->streams[0];
    AVFrame *frame = av_frame_alloc();
    AVPacket *packet = av_packet_alloc();
    if (!frame || !packet) die("out of memory");

    // The display may refresh faster than the stream. Leave room for vblank jitter.
    const int64_t interval = 1000000 / fps * 3 / 4;
    int64_t first = now_us(), last = 0, gpu_us = 0, encode_us = 0, write_us = 0;
    uint32_t last_fb = 0;
    for (unsigned count = 1;;) {
        wait_vblank(&screen);
        const int64_t start = now_us();
        const uint32_t fb = current_fb(&screen);
        if (!fb) {
            // Nothing is written while the display is off, so look for a closed connection
            struct pollfd output = {.fd = STDOUT_FILENO};
            if (poll(&output, 1, 0) > 0) die("the connection was closed");
            find_plane(&screen);
            continue;
        }
        // Repeat a static picture slowly so the receiver does not consider it stale.
        if (start - last < (fb == last_fb ? KEEPALIVE_US : interval)) continue;
        GLuint source = import_screen(&screen, fb);
        if (!source) continue;
        check(av_hwframe_get_buffer(enc->hw_frames_ctx, frame, 0), "get an encoder surface");
        const struct target *target = target_for(frame);
        glBindTexture(GL_TEXTURE_2D, source);
        for (int i = 0; i < 2; i++) {
            glBindFramebuffer(GL_FRAMEBUFFER, target->fbo[i]);
            glViewport(0, 0, W >> i, 2*H >> i);
            glUseProgram(programs[i]);
            glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        glFinish();
        glDeleteTextures(1, &source);
        const int64_t converted = now_us();

        frame->pts = start - first;
        check(avcodec_send_frame(enc, frame), "encode");
        av_frame_unref(frame);
        check(avcodec_receive_packet(enc, packet), "encode");
        const int64_t encoded = now_us();
        av_packet_rescale_ts(packet, enc->time_base, stream->time_base);
        packet->stream_index = 0;
        check(av_write_frame(out, packet), "write");
        av_packet_unref(packet);
        last = start;
        last_fb = fb;

        gpu_us += converted - start;
        encode_us += encoded - converted;
        write_us += now_us() - encoded;
        if (count++ % 600 == 0) {
            fprintf(stderr, "Capture444: average convert %.1f ms, encode %.1f ms, send %.1f ms\n",
                    gpu_us / 6e5, encode_us / 6e5, write_us / 6e5);
            gpu_us = encode_us = write_us = 0;
        }
    }
}
