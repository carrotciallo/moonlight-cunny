#pragma once

#ifdef __linux__
#include <QFile>
#include <QElapsedTimer>
#include <sys/file.h>
#include <time.h>
#include <SDL.h>
extern "C" {
#include <libavutil/frame.h>
}
#include <unistd.h>

// A private local file contains a single complete frame, never a queue.
// The writer holds LOCK_EX across updates and the renderer never waits.
class Live444Source {
public:
    ~Live444Source() { av_frame_free(&m_Frame); }

    AVFrame* latest(AVFrame* original) {
        if (m_Path.isEmpty() || !original || original->width != 1920 || original->height != 1080 ||
            original->color_trc == AVCOL_TRC_SMPTE2084 || original->color_trc == AVCOL_TRC_ARIB_STD_B67)
            return original;
        if (!m_File.isOpen()) {
            if (m_Retry.isValid() && m_Retry.elapsed() < 500) return original;
            m_Retry.start();
            m_File.setFileName(m_Path);
            if (!m_File.open(QIODevice::ReadOnly | QIODevice::Unbuffered)) return original;
        }
        const int fd = m_File.handle();
        if (flock(fd, LOCK_SH | LOCK_NB) == 0) {
            quint64 stamp = 0;
            if (pread(fd, &stamp, sizeof(stamp), 0) == sizeof(stamp) && stamp && stamp != m_Stamp) {
                if (readFrame(fd, stamp >> 63)) m_Stamp = stamp;
                else m_Stamp = 0;
            }
            flock(fd, LOCK_UN);
        }
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const quint64 ms = quint64(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
        const quint64 published = m_Stamp & ~(quint64(1) << 63);
        const bool active = published && ms >= published && ms - published < 150;
        if (active != m_Active) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Live444: %s", active ? "using reconstructed 10-bit 4:4:4" : "stale, reverting to Sunshine");
            m_Active = active;
        }
        if (!active) return original;
        m_Frame->pts = original->pts;
        return m_Frame;
    }

private:
    bool readFrame(int fd, unsigned slot) {
        if (!m_Frame) {
            m_Frame = av_frame_alloc();
            if (!m_Frame) return false;
            m_Frame->width = 1920;
            m_Frame->height = 1080;
            m_Frame->format = AV_PIX_FMT_YUV444P10LE;
            m_Frame->colorspace = AVCOL_SPC_BT709;
            m_Frame->color_primaries = AVCOL_PRI_BT709;
            m_Frame->color_trc = AVCOL_TRC_BT709;
            m_Frame->color_range = AVCOL_RANGE_MPEG;
            if (av_frame_get_buffer(m_Frame, 32) < 0) {
                av_frame_free(&m_Frame);
                return false;
            }
        }
        if (av_frame_make_writable(m_Frame) < 0) return false;
        constexpr int bytes = 1920 * 1080 * 2;
        for (int i = 0; i < 3; ++i) {
            if (m_Frame->linesize[i] != 3840 ||
                pread(fd, m_Frame->data[i], bytes, sizeof(quint64) + (3 * slot + i) * bytes) != bytes) return false;
        }
        return true;
    }

    const QString m_Path = qEnvironmentVariable("MOONLIGHT_LIVE444_FILE");
    QFile m_File;
    QElapsedTimer m_Retry;
    AVFrame* m_Frame = nullptr;
    quint64 m_Stamp = 0;
    bool m_Active = false;
};
#endif
