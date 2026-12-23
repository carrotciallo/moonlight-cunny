#pragma once

#include <QProcess>

#include <thread>

struct AVFrame;

// Receives the packed 4:4:4 side channel for one streaming session. The layout
// of its frames is described in cunny/capture444.c.
class SideChannel444
{
public:
    ~SideChannel444();

    // The side channel captures one configured host, so it must not replace the
    // video of any other computer.
    static bool isSelected(const QString& computerName);

    // Why a selected side channel cannot run, or empty if it can
    static QString unavailableReason(int width, int height, bool hdr);

    // The newest decoded frame, or null if none arrived recently. The caller
    // frees it. The renderer then shows Sunshine's video.
    static AVFrame* latestFrame();

    void start();

private:
    QProcess m_Ssh;
    std::thread m_Decoder;
};
