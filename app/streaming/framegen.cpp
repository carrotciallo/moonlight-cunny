#include "framegen.h"
#include "SDL_compat.h"

#include <QDir>
#include <QFile>
#include <QRegularExpression>
#include <QStandardPaths>

namespace
{
    // Values are stored in the settings and indexed by the settings page.
    enum class Engine { Off = 0, Lsfg = 1, Mako = 2 };

    constexpr int k_MakoMaxMultiplier = 5;
    bool s_AutoMakoMultiplier = false;

    Engine selectedEngine(QSettings& settings)
    {
        const QByteArray name = qgetenv("MOONLIGHT_FRAMEGEN");
        if (name == "off") {
            return Engine::Off;
        }
        else if (name == "lsfg") {
            return Engine::Lsfg;
        }
        else if (name == "mako") {
            return Engine::Mako;
        }
        else if (!name.isEmpty()) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Ignoring MOONLIGHT_FRAMEGEN=%s, expected off, lsfg or mako", name.constData());
        }

        if (qEnvironmentVariableIsSet("MOONLIGHT_LSFG")) {
            return qgetenv("MOONLIGHT_LSFG") != "0" ? Engine::Lsfg : Engine::Off;
        }

        // Carry over the checkbox that predates the engine selection
        if (!settings.contains("frameGenerator")) {
            settings.setValue("frameGenerator", settings.value("frameGeneration", true).toBool() ? 1 : 0);
            settings.remove("frameGeneration");
        }
        switch (settings.value("frameGenerator").toInt()) {
        case 1:
            return Engine::Lsfg;
        case 2:
            return Engine::Mako;
        default:
            return Engine::Off;
        }
    }

    // The configured lsfg-vk DLL, if it is set and missing. Without it, lsfg-vk
    // fails swapchain creation and ends the stream.
    QString missingLsfgDll()
    {
        QFile config(QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation)
                     + QStringLiteral("/lsfg-vk/conf.toml"));
        if (!config.open(QIODevice::ReadOnly)) {
            return QString();
        }
        const QRegularExpression setting(QStringLiteral("^\\s*dll\\s*=\\s*\"([^\"]+)\""),
                                         QRegularExpression::MultilineOption);
        const QString dll = setting.match(QString::fromUtf8(config.readAll())).captured(1);
        return QFile::exists(dll) ? QString() : dll;
    }

    QString makoLayerDir()
    {
        QStringList roots;
        const QString custom = qEnvironmentVariable("MOONLIGHT_MAKO_DIR");
        if (!custom.isEmpty()) {
            roots << custom + QStringLiteral("/share");
        }
        else {
            roots << QDir::homePath() + QStringLiteral("/.local/opt/mako/share")
                  << QStandardPaths::standardLocations(QStandardPaths::GenericDataLocation);
        }
        for (const QString& root : roots) {
            // The second path is where MAKO keeps its layers private
            for (const char* subdir : { "/vulkan/implicit_layer.d", "/mako-render/vulkan/implicit_layer.d" }) {
                const QString dir = root + QLatin1String(subdir);
                if (QFile::exists(dir + QStringLiteral("/VkLayer_MAKO_render.json"))) {
                    return dir;
                }
            }
        }
        return QString();
    }

    void configureMako(const QString& layerDir, int multiplier)
    {
        // Like mako-launch, expose only MAKO's layers. Another frame generation
        // layer in the same process would interpolate the output again.
        qputenv("VK_IMPLICIT_LAYER_PATH", layerDir.toLocal8Bit());
        qunsetenv("VK_ADD_IMPLICIT_LAYER_PATH");
        qputenv("ENABLE_MAKO", "1");
        qputenv("MAKO_ENV", "1");
        if (qEnvironmentVariableIsEmpty("MAKO_FRAME_GENERATION_MODEL")) {
            qputenv("MAKO_FRAME_GENERATION_MODEL", "mako-fg");
        }
        if (qEnvironmentVariableIsEmpty("MAKO_MULTIPLIER")) {
            s_AutoMakoMultiplier = multiplier < 2 || multiplier > k_MakoMaxMultiplier;
            qputenv("MAKO_MULTIPLIER", QByteArray::number(s_AutoMakoMultiplier ? 2 : multiplier));
        }
    }
}

void FrameGen::configureLayer(QSettings& settings)
{
    switch (selectedEngine(settings)) {
    case Engine::Off:
        break;

    case Engine::Lsfg:
        if (const QString dll = missingLsfgDll(); !dll.isEmpty()) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Frame generation disabled, lsfg-vk DLL not found: %s", qPrintable(dll));
            break;
        }
        if (qEnvironmentVariableIsEmpty("LSFGVK_PROFILE")) {
            qputenv("LSFGVK_PROFILE", "moonlight-gal");
        }
        return;

    case Engine::Mako:
        if (const QString dir = makoLayerDir(); !dir.isEmpty()) {
            configureMako(dir, settings.value("makoMultiplier", 0).toInt());
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Frame generation disabled, MAKO Renderer is not installed");
        }
        break;
    }

    qputenv("DISABLE_LSFGVK", "1");
}

void FrameGen::configureStream(int streamFps, double displayHz)
{
    if (!s_AutoMakoMultiplier) {
        return;
    }

    // Allow for fractional rates such as 119.88 Hz
    const int multiplier = qBound(1, int((displayHz + 1) / streamFps), k_MakoMaxMultiplier);
    qputenv("MAKO_MULTIPLIER", QByteArray::number(qMax(2, multiplier)));
    qputenv("MAKO_FRAME_GENERATION_ENABLED", multiplier > 1 ? "1" : "0");
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "MAKO frame generation: %d FPS x%d on a %.2f Hz display",
                streamFps, multiplier, displayHz);
}
