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

    constexpr int k_MaxMultiplier = 5;

    // The engine whose multiplier follows the display, or Off if it is fixed
    Engine s_AutoEngine = Engine::Off;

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

    void setDefault(const char* variable, const QByteArray& value)
    {
        if (qEnvironmentVariableIsEmpty(variable)) {
            qputenv(variable, value);
        }
    }

    // Stored as a percentage, passed on as a factor
    QByteArray flowScale(QSettings& settings, const char* key, int fallback)
    {
        return QByteArray::number(qBound(25, settings.value(key, fallback).toInt(), 100) / 100.0);
    }

    QByteArray lsfgPerformanceMode(QSettings& settings)
    {
        return settings.value("lsfgPerformanceMode", true).toBool() ? "1" : "0";
    }

    // Returns false if lsfg-vk cannot run
    bool configureLsfg(QSettings& settings)
    {
        // Environment mode ignores the configuration file, so look up a custom DLL path there
        QFile config(QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation)
                     + QStringLiteral("/lsfg-vk/conf.toml"));
        if (config.open(QIODevice::ReadOnly)) {
            const QRegularExpression setting(QStringLiteral("^\\s*dll\\s*=\\s*\"([^\"]+)\""),
                                             QRegularExpression::MultilineOption);
            const QString dll = setting.match(QString::fromUtf8(config.readAll())).captured(1);
            if (!dll.isEmpty()) {
                setDefault("LSFGVK_DLL_PATH", dll.toLocal8Bit());
            }
        }

        // Without its DLL, lsfg-vk fails swapchain creation and ends the stream
        const QString dll = qEnvironmentVariable("LSFGVK_DLL_PATH");
        if (!dll.isEmpty() && !QFile::exists(dll)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Frame generation disabled, lsfg-vk DLL not found: %s", qPrintable(dll));
            return false;
        }

        // A profile would take precedence over LSFGVK_MULTIPLIER
        qputenv("LSFGVK_ENV", "1");
        setDefault("LSFGVK_FLOW_SCALE", flowScale(settings, "lsfgFlowScale", 50));
        setDefault("LSFGVK_PERFORMANCE_MODE", lsfgPerformanceMode(settings));
        return true;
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

    void configureMako(const QString& layerDir, QSettings& settings)
    {
        // Like mako-launch, expose only MAKO's layers. Another frame generation
        // layer in the same process would interpolate the output again.
        qputenv("VK_IMPLICIT_LAYER_PATH", layerDir.toLocal8Bit());
        qunsetenv("VK_ADD_IMPLICIT_LAYER_PATH");
        qputenv("ENABLE_MAKO", "1");
        qputenv("MAKO_ENV", "1");

        // MAKO can also run the LSFG model of an installed Lossless Scaling, and
        // uses its own model if that fails to load
        const bool lsfgModel = settings.value("makoModel", 0).toInt() == 1;
        setDefault("MAKO_FRAME_GENERATION_MODEL", lsfgModel ? "lossless-scaling" : "mako-fg");
        setDefault("MAKO_LSFG_MODEL", "lsfg-3.1");
        setDefault("MAKO_PERFORMANCE_MODE", lsfgPerformanceMode(settings));

        static const char* const modes[] = { "quality", "balanced", "performance", "extra-performance" };
        setDefault("MAKO_FG_MODE", modes[qBound(0, settings.value("makoMode", 1).toInt(), 3)]);
        setDefault("MAKO_FLOW_SCALE", flowScale(settings, "makoFlowScale", 80));
    }

    void configureMultiplier(Engine engine, const char* variable, QSettings& settings)
    {
        if (!qEnvironmentVariableIsEmpty(variable)) {
            return;
        }
        const int multiplier = settings.value("frameMultiplier", 0).toInt();
        if (multiplier >= 2 && multiplier <= k_MaxMultiplier) {
            qputenv(variable, QByteArray::number(multiplier));
        }
        else {
            // Replaced once the stream's frame rate is known
            qputenv(variable, "2");
            s_AutoEngine = engine;
        }
    }
}

void FrameGen::configureLayer(QSettings& settings)
{
    switch (selectedEngine(settings)) {
    case Engine::Off:
        break;

    case Engine::Lsfg:
        if (!qEnvironmentVariableIsSet("DISABLE_LSFGVK") && configureLsfg(settings)) {
            configureMultiplier(Engine::Lsfg, "LSFGVK_MULTIPLIER", settings);
            return;
        }
        break;

    case Engine::Mako:
        if (const QString dir = makoLayerDir(); !dir.isEmpty()) {
            configureMako(dir, settings);
            configureMultiplier(Engine::Mako, "MAKO_MULTIPLIER", settings);
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Frame generation disabled, MAKO Renderer is not installed");
        }
        break;
    }

    qputenv("DISABLE_LSFGVK", "1");
}

void FrameGen::configureStream(int streamFps, int displayHz)
{
    if (s_AutoEngine == Engine::Off) {
        return;
    }

    // Allow for truncated rates such as 119.88 Hz
    const int multiplier = qBound(1, (displayHz + 1) / streamFps, k_MaxMultiplier);
    const QByteArray value = QByteArray::number(qMax(2, multiplier));
    if (s_AutoEngine == Engine::Mako) {
        qputenv("MAKO_MULTIPLIER", value);
        qputenv("MAKO_FRAME_GENERATION_ENABLED", multiplier > 1 ? "1" : "0");
    }
    else {
        qputenv("LSFGVK_MULTIPLIER", value);
        if (multiplier > 1) {
            qunsetenv("DISABLE_LSFGVK");
        }
        else {
            qputenv("DISABLE_LSFGVK", "1");
        }
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "%s frame generation: %d FPS x%d on a %d Hz display",
                s_AutoEngine == Engine::Mako ? "MAKO" : "lsfg-vk", streamFps, multiplier, displayHz);
}
