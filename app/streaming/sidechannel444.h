#pragma once

#include <QProcess>
#include <QTemporaryFile>

// Runs the receiver of the 4:4:4 side channel for one streaming session. The
// renderer shows Sunshine's video until the side channel delivers frames, and
// again if it stops.
class SideChannel444
{
public:
    ~SideChannel444();

    // The side channel captures one configured host, so it must not replace the
    // video of any other computer.
    static bool isSelected(const QString& computerName);

    // Why a selected side channel cannot run, or empty if it can
    static QString unavailableReason(int width, int height, bool hdr);

    // Must precede creation of the renderer
    void start();

private:
    QTemporaryFile m_Frame;
    QProcess m_Receiver;
};
