#include "sidechannel444.h"
#include "SDL_compat.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QSettings>
#include <QStandardPaths>

namespace
{
    // Also set by the standalone launcher, which then runs its own receiver
    constexpr const char* k_FrameVariable = "MOONLIGHT_LIVE444_FILE";

    QString setting(const char* key)
    {
        QSettings settings;
        settings.beginGroup("CuNNy");
        return settings.value(key).toString().trimmed();
    }

    QString toolPath()
    {
        const QString dir = qEnvironmentVariable("MOONLIGHT_LIVE444_DIR",
                                                 QDir::homePath() + QStringLiteral("/.local/lib/moonlight-cunny"));
        return dir + QStringLiteral("/stream444.py");
    }
}

bool SideChannel444::isSelected(const QString& computerName)
{
#ifdef __linux__
    return qEnvironmentVariableIsEmpty(k_FrameVariable) &&
           setting("sideChannel444") == QLatin1String("true") &&
           setting("sideChannel444Computer").compare(computerName, Qt::CaseInsensitive) == 0;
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
    if (setting("sideChannel444Host").isEmpty()) {
        return QCoreApplication::translate("SideChannel444", "no SSH host is set");
    }
    if (!QFile::exists(toolPath())) {
        return QCoreApplication::translate("SideChannel444", "its receiver is not installed");
    }
    return QString();
}

void SideChannel444::start()
{
    // The runtime directory is private to the user and held in memory
    m_Frame.setFileTemplate(QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation)
                            + QStringLiteral("/moonlight444-XXXXXX"));
    if (!m_Frame.open()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Live444: cannot create the frame file: %s",
                     qPrintable(m_Frame.errorString()));
        return;
    }

    // The receiver also exits when its input closes, in case this process crashes
    m_Receiver.setProcessChannelMode(QProcess::ForwardedChannels);
    m_Receiver.start(QStringLiteral("python3"),
                     { toolPath(), QStringLiteral("--attach"), m_Frame.fileName(), setting("sideChannel444Host") });
    if (!m_Receiver.waitForStarted()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Live444: cannot start the receiver: %s",
                     qPrintable(m_Receiver.errorString()));
        return;
    }
    qputenv(k_FrameVariable, m_Frame.fileName().toLocal8Bit());
}

SideChannel444::~SideChannel444()
{
    if (!m_Frame.isOpen()) {
        // Never started. The variable may belong to the standalone launcher.
        return;
    }
    qunsetenv(k_FrameVariable);
    if (m_Receiver.state() == QProcess::NotRunning) {
        return;
    }
    m_Receiver.terminate();
    if (!m_Receiver.waitForFinished(5000)) {
        m_Receiver.kill();
        m_Receiver.waitForFinished(1000);
    }
}
