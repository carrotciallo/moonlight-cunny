#include "sidechannel444.h"
#include "SDL_compat.h"

#include <QCoreApplication>
#include <QSettings>

#include <chrono>
#include <mutex>

#ifdef __linux__
#include <fcntl.h>
#include <unistd.h>
#endif

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
}

namespace
{
    using Clock = std::chrono::steady_clock;

    // Set by the standalone launcher, which selects the computer itself
    constexpr const char* k_HostVariable = "MOONLIGHT_LIVE444_HOST";

    // The host repeats a static picture every 50 ms
    constexpr auto k_StaleAfter = std::chrono::milliseconds(150);

    std::mutex s_Lock;
    AVFrame* s_Latest;
    Clock::time_point s_Received;

    QString setting(const char* key)
    {
        QSettings settings;
        settings.beginGroup("CuNNy");
        return settings.value(key).toString().trimmed();
    }

    QString sshHost()
    {
        return qEnvironmentVariable(k_HostVariable, setting("sideChannel444Host"));
    }

#ifdef __linux__
    AVPixelFormat selectVaapi(AVCodecContext*, const AVPixelFormat* formats)
    {
        while (*formats != AV_PIX_FMT_NONE && *formats != AV_PIX_FMT_VAAPI) {
            formats++;
        }
        return *formats;
    }

    struct Receiver {
        AVFormatContext* input = nullptr;
        AVCodecContext* decoder = nullptr;
        AVPacket* packet = av_packet_alloc();
        AVFrame* frame = av_frame_alloc();
        AVFrame* mapping = av_frame_alloc();
        int frames = 0;

        ~Receiver()
        {
            av_frame_free(&mapping);
            av_frame_free(&frame);
            av_packet_free(&packet);
            avcodec_free_context(&decoder);
            avformat_close_input(&input);
        }

        int open(int fd)
        {
            if (!packet || !frame || !mapping) {
                return AVERROR(ENOMEM);
            }
            const QByteArray url = "pipe:" + QByteArray::number(fd);
            int err = avformat_open_input(&input, url.constData(), av_find_input_format("nut"), nullptr);
            if (err < 0) {
                return err;
            }
            if (input->nb_streams != 1) {
                return AVERROR_INVALIDDATA;
            }
            const AVCodecParameters* params = input->streams[0]->codecpar;
            if (params->codec_id != AV_CODEC_ID_AV1 || params->width != 1920 || params->height != 2160) {
                return AVERROR_INVALIDDATA;
            }

            // FFmpeg's own AV1 decoder is the one with VAAPI support
            const AVCodec* codec = avcodec_find_decoder_by_name("av1");
            decoder = codec ? avcodec_alloc_context3(codec) : nullptr;
            if (!decoder) {
                return AVERROR_DECODER_NOT_FOUND;
            }
            err = avcodec_parameters_to_context(decoder, params);
            if (err < 0) {
                return err;
            }
            err = av_hwdevice_ctx_create(&decoder->hw_device_ctx, AV_HWDEVICE_TYPE_VAAPI, nullptr, nullptr, 0);
            if (err < 0) {
                return err;
            }
            decoder->get_format = selectVaapi;
            decoder->flags |= AV_CODEC_FLAG_LOW_DELAY;
            decoder->thread_count = 1;
            // The latest frame, plus the current and previous ones in the renderer
            decoder->extra_hw_frames = 4;
            return avcodec_open2(decoder, codec, nullptr);
        }

        // The sender emits one temporal unit per packet and no reordered frames
        int receiveFrame()
        {
            int err = av_read_frame(input, packet);
            if (err < 0) {
                return err;
            }
            err = avcodec_send_packet(decoder, packet);
            av_packet_unref(packet);
            if (err < 0) {
                return err;
            }
            err = avcodec_receive_frame(decoder, frame);
            if (err < 0) {
                return err == AVERROR(EAGAIN) ? 0 : err;
            }

            // Mapping waits for the decoder, so the renderer does not have to
            mapping->format = AV_PIX_FMT_DRM_PRIME;
            err = av_hwframe_map(mapping, frame, AV_HWFRAME_MAP_READ);
            av_frame_unref(mapping);
            if (err < 0) {
                return err;
            }

            frames++;
            std::lock_guard<std::mutex> lock(s_Lock);
            std::swap(s_Latest, frame);
            s_Received = Clock::now();
            if (!frame) {
                frame = av_frame_alloc();
            }
            return frame ? 0 : AVERROR(ENOMEM);
        }
    };

    void receive(int fd)
    {
        Receiver receiver;
        int err = receiver.open(fd);
        const auto start = Clock::now();
        while (err >= 0) {
            err = receiver.receiveFrame();
        }

        const std::chrono::duration<double> elapsed = Clock::now() - start;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Live444: %d frames, %.1f fps",
                    receiver.frames, receiver.frames / elapsed.count());
        if (err != AVERROR_EOF) {
            char reason[AV_ERROR_MAX_STRING_SIZE] = {};
            av_strerror(err, reason, sizeof(reason));
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Live444: receiver failed: %s", reason);
        }
        close(fd);
    }
#endif
}

bool SideChannel444::isSelected(const QString& computerName)
{
#ifdef __linux__
    return !qEnvironmentVariableIsEmpty(k_HostVariable) ||
           (setting("sideChannel444") == QLatin1String("true") &&
            setting("sideChannel444Computer").compare(computerName, Qt::CaseInsensitive) == 0);
#else
    Q_UNUSED(computerName)
    return false;
#endif
}

QString SideChannel444::unavailableReason(int width, int height, bool hdr)
{
    if (hdr) {
        return QCoreApplication::translate("SideChannel444", "it only supports SDR");
    }
    if (width != 1920 || height != 1080) {
        return QCoreApplication::translate("SideChannel444", "it only supports 1920x1080 streams");
    }
    if (sshHost().isEmpty()) {
        return QCoreApplication::translate("SideChannel444", "no SSH host is set");
    }
    return QString();
}

AVFrame* SideChannel444::latestFrame()
{
    std::lock_guard<std::mutex> lock(s_Lock);
    if (!s_Latest || Clock::now() - s_Received > k_StaleAfter) {
        return nullptr;
    }
    return av_frame_clone(s_Latest);
}

void SideChannel444::start()
{
#ifdef __linux__
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Live444: cannot create a pipe: %s", strerror(errno));
        return;
    }

    // ssh writes straight into the decoder's pipe. It exits with SIGPIPE if this process crashes.
    m_Ssh.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    m_Ssh.setStandardInputFile(QProcess::nullDevice());
    m_Ssh.setStandardOutputFile(QStringLiteral("/proc/self/fd/%1").arg(fds[1]));
    m_Ssh.start(QStringLiteral("ssh"),
                { QStringLiteral("-T"), QStringLiteral("-o"), QStringLiteral("BatchMode=yes"),
                  QStringLiteral("-o"), QStringLiteral("ConnectTimeout=5"), QStringLiteral("--"), sshHost(),
                  QStringLiteral("~/.local/lib/moonlight-cunny/capture444") });
    const bool started = m_Ssh.waitForStarted();
    close(fds[1]);
    if (!started) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Live444: cannot start ssh: %s", qPrintable(m_Ssh.errorString()));
        close(fds[0]);
        return;
    }
    m_Decoder = std::thread(receive, fds[0]);
#endif
}

SideChannel444::~SideChannel444()
{
    if (!m_Decoder.joinable()) {
        return;
    }
    m_Ssh.terminate();
    if (!m_Ssh.waitForFinished(3000)) {
        m_Ssh.kill();
        m_Ssh.waitForFinished(1000);
    }
    // The pipe is closed now, which ends the decoder
    m_Decoder.join();
    av_frame_free(&s_Latest);
}
