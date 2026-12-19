// Decode paired 1080p AV1 packets directly into the renderer's mailbox.
#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>

enum { W = 1920, H = 1080, N = W*H, BYTES = 6*N };
static uint16_t pixels[3*N];

static enum AVPixelFormat va_format(AVCodecContext *ctx, const enum AVPixelFormat *formats) {
    (void)ctx;
    for (; *formats != AV_PIX_FMT_NONE; formats++)
        if (*formats == AV_PIX_FMT_VAAPI) return *formats;
    return AV_PIX_FMT_NONE;
}

static const uint16_t *row(const AVFrame *f, int plane, int y) {
    return (const uint16_t *)(f->data[plane] + y*f->linesize[plane]);
}

static int reconstruct(const AVFrame *base, const AVFrame *aux) {
    const int packed = base->format == AV_PIX_FMT_P010LE;
    if ((!packed && base->format != AV_PIX_FMT_YUV420P10LE) || aux->format != base->format ||
        base->width != W || aux->width != W || base->height < H || aux->height < H)
        return AVERROR_INVALIDDATA;
    const int shift = packed ? 6 : 0;
    for (int y = 0; y < H; y++) {
        const uint16_t *src = row(base, 0, y);
        for (int x = 0; x < W; x++) pixels[y*W+x] = src[x] >> shift;
    }
    for (int p = 0; p < 2; p++) {
        for (int y = 0; y < H/2; y++) {
            uint16_t *dst = pixels + (p+1)*N + 2*y*W;
            const uint16_t *bottom = row(aux, 0, y+p*H/2);
            const uint16_t *a = row(base, packed ? 1 : 1+p, y);
            const uint16_t *b = row(aux, packed ? 1 : 1+p, y);
            for (int x = 0; x < W/2; x++) {
                int j = packed ? 2*x+p : x;
                dst[2*x] = a[j] >> shift;
                dst[2*x+1] = b[j] >> shift;
            }
            for (int x = 0; x < W; x++) dst[W+x] = bottom[x] >> shift;
        }
    }
    return 0;
}

static int publish(int fd) {
    if (fd < 0) return fwrite(pixels, 1, BYTES, stdout) == BYTES && !fflush(stdout) ? 0 : AVERROR(EIO);
    // A single producer writes only the unpublished slot. Acquiring LOCK_EX
    // at the flip also waits for readers of the previous slot to finish.
    static unsigned slot;
    const off_t offset = sizeof(uint64_t) + (off_t)slot * BYTES;
    if (pwrite(fd, pixels, BYTES, offset) != BYTES) return AVERROR(EIO);
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) return AVERROR(errno);
    uint64_t now = (uint64_t)ts.tv_sec*1000 + ts.tv_nsec/1000000;
    // Slot zero retains the original timestamp-only wire layout.
    uint64_t header = now | ((uint64_t)slot << 63);
    if (flock(fd, LOCK_EX)) return AVERROR(errno);
    int ok = pwrite(fd, &header, sizeof(header), 0) == sizeof(header);
    if (flock(fd, LOCK_UN) || !ok) return AVERROR(EIO);
    slot ^= 1;
    static unsigned count;
    static uint64_t start;
    if (++count == 1) {
        start = now;
        fprintf(stderr, "Live444: first frame\n");
    } else if (!(count % 120) && now > start) {
        fprintf(stderr, "Live444: %u frames, %.1f fps\n", count, (count-1)*1000.0/(now-start));
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2 || (strcmp(argv[1], "cpu") && strcmp(argv[1], "vaapi"))) return 2;
    const int hw = !strcmp(argv[1], "vaapi");
    const char *path = getenv("MOONLIGHT_LIVE444_FILE");
    int fd = path && *path ? open(path, O_WRONLY | O_NOFOLLOW) : -1;
    if (path && *path && fd < 0) { perror("Live444"); return 1; }
    AVFormatContext *input = NULL;
    AVCodecContext *dec[2] = {0};
    AVFrame *pair[2] = {0};
    AVFrame *download[2] = {NULL, NULL};
    AVPacket *pkt = av_packet_alloc();
    AVBufferRef *device = NULL;
    int ret = AVERROR(ENOMEM);
    if (!pkt) goto done;
    if (hw && (ret = av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_VAAPI, NULL, NULL, 0)) < 0) goto done;
    ret = avformat_open_input(&input, "pipe:0", av_find_input_format("nut"), NULL);
    if (ret < 0) goto done;
    if (input->nb_streams != 2) { ret = AVERROR_INVALIDDATA; goto done; }
    for (int i = 0; i < 2; i++) {
        AVCodecParameters *par = input->streams[i]->codecpar;
        if (par->codec_id != AV_CODEC_ID_AV1 || par->width != W || par->height != 1088) {
            ret = AVERROR_INVALIDDATA;
            goto done;
        }
        const AVCodec *codec = avcodec_find_decoder_by_name(hw ? "av1" : "libdav1d");
        if (!codec) { ret = AVERROR_DECODER_NOT_FOUND; goto done; }
        dec[i] = avcodec_alloc_context3(codec);
        pair[i] = av_frame_alloc();
        if (hw) download[i] = av_frame_alloc();
        if (!dec[i] || !pair[i] || (hw && !download[i])) { ret = AVERROR(ENOMEM); goto done; }
        ret = avcodec_parameters_to_context(dec[i], par);
        if (ret < 0) goto done;
        dec[i]->thread_count = hw ? 1 : 4;
        dec[i]->flags |= AV_CODEC_FLAG_LOW_DELAY;
        dec[i]->pkt_timebase = input->streams[i]->time_base;
        if (hw) {
            dec[i]->get_format = va_format;
            dec[i]->hw_device_ctx = av_buffer_ref(device);
            if (!dec[i]->hw_device_ctx) { ret = AVERROR(ENOMEM); goto done; }
        }
        ret = avcodec_open2(dec[i], codec, NULL);
        if (ret < 0) goto done;
    }
    fprintf(stderr, "Live444: native dual AV1 %s\n", argv[1]);
    // This sender disables B-frames and emits one temporal unit per packet.
    while ((ret = av_read_frame(input, pkt)) >= 0) {
        int i = pkt->stream_index;
        if (i < 0 || i > 1 || pkt->pts == AV_NOPTS_VALUE) { ret = AVERROR_INVALIDDATA; break; }
        ret = avcodec_send_packet(dec[i], pkt);
        av_packet_unref(pkt);
        if (ret < 0) break;
        av_frame_unref(pair[i]);
        ret = avcodec_receive_frame(dec[i], pair[i]);
        if (ret == AVERROR(EAGAIN)) continue;
        if (ret < 0) break;
        // VAAPI stores the surface ID in data[3], not a CPU plane in data[0].
        if (!pair[1-i]->buf[0]) continue;
        int cmp = av_compare_ts(pair[0]->pts, input->streams[0]->time_base,
                                pair[1]->pts, input->streams[1]->time_base);
        if (cmp) {
            av_frame_unref(pair[cmp < 0 ? 0 : 1]);
            continue;
        }
        // Submit both VAAPI surfaces before waiting on either decoder.
        // Keep the CPU buffers across frames; only matched pairs need a copy.
        if (hw) {
            for (int j = 0; j < 2; ++j) {
                ret = av_hwframe_transfer_data(download[j], pair[j], 0);
                if (ret < 0) break;
            }
            if (ret < 0) break;
        }
        AVFrame **planes = hw ? download : pair;
        ret = reconstruct(planes[0], planes[1]);
        if (ret >= 0) ret = publish(fd);
        if (ret < 0) break;
        av_frame_unref(pair[0]);
        av_frame_unref(pair[1]);
    }
    if (ret == AVERROR_EOF) ret = 0;
done:
    if (ret < 0) fprintf(stderr, "Live444: %s\n", av_err2str(ret));
    if (fd >= 0) close(fd);
    for (int i = 0; i < 2; i++) {
        av_frame_free(&download[i]);
        av_frame_free(&pair[i]);
        avcodec_free_context(&dec[i]);
    }
    av_packet_free(&pkt);
    av_buffer_unref(&device);
    avformat_close_input(&input);
    return ret < 0;
}
