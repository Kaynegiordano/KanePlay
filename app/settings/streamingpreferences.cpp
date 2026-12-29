#include "streamingpreferences.h"
#include "utils.h"
#include "streaming/vrrratepolicy.h"

#include <Limelight.h>

#include <QSettings>
#include <QTranslator>
#include <QRegularExpression>
#include <QCoreApplication>
#include <QLocale>
#include <QReadWriteLock>
#include <QVariantMap>
#include <QtMath>

#include <QtDebug>

#include <algorithm>
#include <map>
#include <vector>

#define SER_STREAMSETTINGS "streamsettings"
#define SER_WIDTH "width"
#define SER_HEIGHT "height"
#define SER_FPS "fps"
#define SER_AUTORESOLUTION "autoresolution"
#define SER_AUTOFPS "autofps"
#define SER_BITRATE "bitrate"
#define SER_WIFI_BITRATE "wifibitrate"
#define SER_USE_WIFI_BITRATE "usewifibitrate"
#define SER_UNLOCK_BITRATE "unlockbitrate"
#define SER_AUTOADJUSTBITRATE "autoadjustbitrate"
#define SER_LEARNBITRATE "learnbitrate"
#define SER_AUTOFRAMEPACING "autoframepacing"
#define SER_LEARNEDBITRATES "learnedbitrates"
#define SER_LASTSESSIONS "lastsessions"
#define SER_AUTORECONNECT "autoreconnect"
#define SER_LOSSLESSSCALING "losslessscaling"
#define SER_BATTERYSAVER "batterysaver"
#define SER_UISOUNDS "uisounds"
#define SER_UISOUNDVOLUME "uisoundvolume"
#define SER_STARTUPINTRO "startupintro"
#define SER_LASTPCUUID "lastpcuuid"
#define SER_CUSTOMPROFILES "customprofiles"
#define SER_ONBOARDINGDONE "onboardingdone"
#define SER_FRAMEINTERPOLATION "frameinterpolation"
#define SER_FRAMEINTERPOLATIONENGINE "frameinterpolationengine"
#define SER_AMDFRAMEINTERPOLATION "amdframeinterpolation"
#define SER_VFGFLOWRESOLUTION "vfgflowresolution"
#define SER_LOGSTREAMSTATS "logstreamstats"
#define SER_FULLSCREEN "fullscreen"
#define SER_VSYNC "vsync"
#define SER_ENABLEVRR "enablevrr"
#define SER_GAMEOPTS "gameopts"
#define SER_HOSTAUDIO "hostaudio"
#define SER_HOSTSCALE "kanemodehostscale"
#define SER_MULTICONT "multicontroller"
#define SER_AUDIOCFG "audiocfg"
#define SER_VIDEOCFG "videocfg"
#define SER_HDR "hdr"
#define SER_YUV444 "yuv444"
#define SER_VIDEODEC "videodec"
#define SER_WINDOWMODE "windowmode"
#define SER_MDNS "mdns"
#define SER_QUITAPPAFTER "quitAppAfter"
#define SER_ABSMOUSEMODE "mouseacceleration"
#define SER_ABSTOUCHMODE "abstouchmode"
#define SER_STARTWINDOWED "startwindowed"
#define SER_FRAMEPACING "framepacing"
#define SER_CONNWARNINGS "connwarnings"
#define SER_CONFWARNINGS "confwarnings"
#define SER_UIDISPLAYMODE "uidisplaymode"
#define SER_RICHPRESENCE "richpresence"
#define SER_GAMEPADMOUSE "gamepadmouse"
#define SER_DEFAULTVER "defaultver"
#define SER_PACKETSIZE "packetsize"
#define SER_DETECTNETBLOCKING "detectnetblocking"
#define SER_SHOWPERFOVERLAY "showperfoverlay"
#define SER_SWAPMOUSEBUTTONS "swapmousebuttons"
#define SER_MUTEONFOCUSLOSS "muteonfocusloss"
#define SER_BACKGROUNDGAMEPAD "backgroundgamepad"
#define SER_REVERSESCROLL "reversescroll"
#define SER_SWAPFACEBUTTONS "swapfacebuttons"
#define SER_CAPTURESYSKEYS "capturesyskeys"
#define SER_KEEPAWAKE "keepawake"
#define SER_LANGUAGE "language"
#define SER_RENDERER "renderer"

#define CURRENT_DEFAULT_VER 2

static StreamingPreferences* s_GlobalPrefs;

Q_GLOBAL_STATIC(QReadWriteLock, s_GlobalPrefsLock)

StreamingPreferences::StreamingPreferences(QQmlEngine *qmlEngine)
    : m_QmlEngine(qmlEngine)
{
    reload();
}

StreamingPreferences* StreamingPreferences::get(QQmlEngine *qmlEngine)
{
    {
        QReadLocker readGuard(s_GlobalPrefsLock);

        // If we have a preference object and it's associated with a QML engine or
        // if the caller didn't specify a QML engine, return the existing object.
        if (s_GlobalPrefs && (s_GlobalPrefs->m_QmlEngine || !qmlEngine)) {
            // The lifetime logic here relies on the QML engine also being a singleton.
            Q_ASSERT(!qmlEngine || s_GlobalPrefs->m_QmlEngine == qmlEngine);
            return s_GlobalPrefs;
        }
    }

    {
        QWriteLocker writeGuard(s_GlobalPrefsLock);

        // If we already have an preference object but the QML engine is now available,
        // associate the QML engine with the preferences.
        if (s_GlobalPrefs) {
            if (!s_GlobalPrefs->m_QmlEngine) {
                s_GlobalPrefs->m_QmlEngine = qmlEngine;
            }
            else {
                // We could reach this codepath if another thread raced with us
                // and created the object while we were outside the pref lock.
                Q_ASSERT(!qmlEngine || s_GlobalPrefs->m_QmlEngine == qmlEngine);
            }
        }
        else {
            s_GlobalPrefs = new StreamingPreferences(qmlEngine);
        }

        return s_GlobalPrefs;
    }
}

void StreamingPreferences::reload()
{
    QSettings settings;

    int defaultVer = settings.value(SER_DEFAULTVER, 0).toInt();

#ifdef Q_OS_DARWIN
    recommendedFullScreenMode = WindowMode::WM_FULLSCREEN_DESKTOP;
#else
    // Wayland doesn't support modesetting, so use fullscreen desktop mode
    // unless we have a slow GPU (which can take advantage of wp_viewporter
    // to reduce GPU load with lower resolution video streams).
    if (WMUtils::isRunningWayland() && !WMUtils::isGpuSlow()) {
        recommendedFullScreenMode = WindowMode::WM_FULLSCREEN_DESKTOP;
    }
#ifdef Q_OS_WIN32
    else if (qEnvironmentVariableIsSet("KANEPLAY_EMBEDDED")) {
        // Embedded in KaneMode on Windows handhelds: Borderless Flip Model unlocks D3D11 VRR
        // and instant flicker-free transitions to KaneMode overlays and menus.
        recommendedFullScreenMode = WindowMode::WM_FULLSCREEN_DESKTOP;
    }
#endif
    else {
        recommendedFullScreenMode = WindowMode::WM_FULLSCREEN;
    }
#endif

    width = settings.value(SER_WIDTH, 1920).toInt();
    height = settings.value(SER_HEIGHT, 1080).toInt();
    fps = settings.value(SER_FPS, 60).toInt();
    autoResolution = settings.value(SER_AUTORESOLUTION, false).toBool();
    autoFps = settings.value(SER_AUTOFPS, false).toBool();
    enableYUV444 = settings.value(SER_YUV444, false).toBool();
    bitrateKbps = settings.value(SER_BITRATE, getDefaultBitrate(width, height, fps, enableYUV444)).toInt();
    wifiBitrateKbps = settings.value(SER_WIFI_BITRATE, qMin(bitrateKbps, 20000)).toInt();
    useWifiBitrate = settings.value(SER_USE_WIFI_BITRATE, false).toBool();
    unlockBitrate = settings.value(SER_UNLOCK_BITRATE, false).toBool();
    autoAdjustBitrate = settings.value(SER_AUTOADJUSTBITRATE, true).toBool();
    learnBitrate = settings.value(SER_LEARNBITRATE, true).toBool();
    autoFramePacing = settings.value(SER_AUTOFRAMEPACING, true).toBool();
    autoReconnect = settings.value(SER_AUTORECONNECT, true).toBool();
    losslessScaling = settings.value(SER_LOSSLESSSCALING, false).toBool();
    batterySaver = settings.value(SER_BATTERYSAVER, true).toBool();
    uiSounds = settings.value(SER_UISOUNDS, true).toBool();
    startupIntro = settings.value(SER_STARTUPINTRO, true).toBool();
    uiSoundVolume = qBound(0, settings.value(SER_UISOUNDVOLUME, 60).toInt(), 100);
    lastPcUuid = settings.value(SER_LASTPCUUID).toString();
    customProfiles = settings.value(SER_CUSTOMPROFILES, "[]").toString();
    onboardingDone = settings.value(SER_ONBOARDINGDONE, false).toBool();
    // Built-in frame generation: Veyra VFG (DirectML + HLSL SM 6.6) or Intel XeSS-FG 2x (D3D12 + XeLL)
    frameInterpolation = settings.value(SER_FRAMEINTERPOLATION, false).toBool();
    frameInterpolationEngine = static_cast<FrameInterpolationEngine>(
        qBound(static_cast<int>(FIE_VFG),
               settings.value(SER_FRAMEINTERPOLATIONENGINE, static_cast<int>(FIE_VFG)).toInt(),
               static_cast<int>(FIE_XESS)));
    amdFrameInterpolation = settings.value(SER_AMDFRAMEINTERPOLATION, true).toBool();
    vfgFlowResolution = settings.value(SER_VFGFLOWRESOLUTION, 0).toInt();
    logStreamStats = settings.value(SER_LOGSTREAMSTATS, false).toBool();
    enableVsync = settings.value(SER_VSYNC, true).toBool();
    enableVrr = settings.value(SER_ENABLEVRR, false).toBool();
    gameOptimizations = settings.value(SER_GAMEOPTS, true).toBool();
    playAudioOnHost = settings.value(SER_HOSTAUDIO, false).toBool();
    hostScale = settings.value(SER_HOSTSCALE, 0).toInt();
    multiController = settings.value(SER_MULTICONT, true).toBool();
    // Embedded in KaneMode (a handheld): every local gamepad plays as player 1, so the host gets
    // exactly one virtual controller. With one per local gamepad, the host sometimes ended up with
    // several (the handheld's gamepad seen more than once, Steam's virtual gamepads...). Applied
    // once; the setting is the user's again afterwards.
    if (qEnvironmentVariableIsSet("KANEPLAY_EMBEDDED") && !settings.value("kanemodesinglecontroller", false).toBool()) {
        multiController = false;
        settings.setValue(SER_MULTICONT, false);
        settings.setValue("kanemodesinglecontroller", true);
    }
    enableMdns = settings.value(SER_MDNS, true).toBool();
    quitAppAfter = settings.value(SER_QUITAPPAFTER, false).toBool();
    absoluteMouseMode = settings.value(SER_ABSMOUSEMODE, false).toBool();
    absoluteTouchMode = settings.value(SER_ABSTOUCHMODE, true).toBool();
    // Frame pacing only kicks in when frames arrive irregularly (see autoFramePacing),
    // so it is cheap enough to leave on by default.
    framePacing = settings.value(SER_FRAMEPACING, true).toBool();
    connectionWarnings = settings.value(SER_CONNWARNINGS, true).toBool();
    configurationWarnings = settings.value(SER_CONFWARNINGS, true).toBool();
    richPresence = settings.value(SER_RICHPRESENCE, true).toBool();
    gamepadMouse = settings.value(SER_GAMEPADMOUSE, true).toBool();
    detectNetworkBlocking = settings.value(SER_DETECTNETBLOCKING, true).toBool();
    showPerformanceOverlay = settings.value(SER_SHOWPERFOVERLAY, false).toBool();
    packetSize = settings.value(SER_PACKETSIZE, 0).toInt();
    swapMouseButtons = settings.value(SER_SWAPMOUSEBUTTONS, false).toBool();
    muteOnFocusLoss = settings.value(SER_MUTEONFOCUSLOSS, false).toBool();
    backgroundGamepad = settings.value(SER_BACKGROUNDGAMEPAD, false).toBool();
    reverseScrollDirection = settings.value(SER_REVERSESCROLL, false).toBool();
    swapFaceButtons = settings.value(SER_SWAPFACEBUTTONS, false).toBool();
    keepAwake = settings.value(SER_KEEPAWAKE, true).toBool();
    enableHdr = settings.value(SER_HDR, false).toBool();
    captureSysKeysMode = static_cast<CaptureSysKeysMode>(settings.value(SER_CAPTURESYSKEYS,
                                                         static_cast<int>(CaptureSysKeysMode::CSK_OFF)).toInt());
    audioConfig = static_cast<AudioConfig>(settings.value(SER_AUDIOCFG,
                                                  static_cast<int>(AudioConfig::AC_STEREO)).toInt());
    videoCodecConfig = static_cast<VideoCodecConfig>(settings.value(SER_VIDEOCFG,
                                                  static_cast<int>(VideoCodecConfig::VCC_AUTO)).toInt());
    videoDecoderSelection = static_cast<VideoDecoderSelection>(settings.value(SER_VIDEODEC,
                                                  static_cast<int>(VideoDecoderSelection::VDS_AUTO)).toInt());
    rendererSelection = static_cast<RendererSelection>(settings.value(SER_RENDERER,
                                                  static_cast<int>(RendererSelection::RS_AUTO)).toInt());
    windowMode = static_cast<WindowMode>(settings.value(SER_WINDOWMODE,
                                                        // Try to load from the old preference value too
                                                        static_cast<int>(settings.value(SER_FULLSCREEN, true).toBool() ?
                                                                             recommendedFullScreenMode : WindowMode::WM_WINDOWED)).toInt());
    uiDisplayMode = static_cast<UIDisplayMode>(settings.value(SER_UIDISPLAYMODE,
                                               static_cast<int>(settings.value(SER_STARTWINDOWED, true).toBool() ? UIDisplayMode::UI_WINDOWED
                                                                                                                 : UIDisplayMode::UI_MAXIMIZED)).toInt());
    language = static_cast<Language>(settings.value(SER_LANGUAGE,
                                                    static_cast<int>(Language::LANG_AUTO)).toInt());
    if (language != LANG_AUTO && language != LANG_EN && language != LANG_FR) {
        language = LANG_AUTO;
    }


    // Perform default settings updates as required based on last default version
    if (defaultVer < 1) {
#ifdef Q_OS_DARWIN
        // Update window mode setting on macOS from full-screen (old default) to borderless windowed (new default)
        if (windowMode == WindowMode::WM_FULLSCREEN) {
            windowMode = WindowMode::WM_FULLSCREEN_DESKTOP;
        }
#endif
    }
    if (defaultVer < 2) {
        if (windowMode == WindowMode::WM_FULLSCREEN && WMUtils::isRunningWayland()) {
            windowMode = WindowMode::WM_FULLSCREEN_DESKTOP;
        }
    }

    // Fixup VCC value to the new settings format with codec and HDR separate
    if (videoCodecConfig == VCC_FORCE_HEVC_HDR_DEPRECATED) {
        videoCodecConfig = VCC_AUTO;
        enableHdr = true;
    }

    // Embedded in KaneMode: apply optimal Borderless Flip Model + VRR high-refresh handheld
    // defaults once without overriding any subsequent manual user customization.
    if (qEnvironmentVariableIsSet("KANEPLAY_EMBEDDED")) {
        if (!settings.value("kanemodeflipmodel_v1", false).toBool()) {
            if (windowMode == WindowMode::WM_FULLSCREEN) {
                windowMode = WindowMode::WM_FULLSCREEN_DESKTOP;
                settings.setValue(SER_WINDOWMODE, static_cast<int>(windowMode));
            }
            settings.setValue("kanemodeflipmodel_v1", true);
        }
        if (qEnvironmentVariableIntValue("KANEMODE_VRR") == 1 &&
                !settings.value("kanemodevrr_v1", false).toBool()) {
            enableVrr = true;
            windowMode = WindowMode::WM_FULLSCREEN_DESKTOP;
            settings.setValue(SER_ENABLEVRR, true);
            settings.setValue(SER_WINDOWMODE, static_cast<int>(windowMode));
            if (!settings.contains(SER_AUTORESOLUTION) && width == 1920 && height == 1080) {
                autoResolution = true;
                settings.setValue(SER_AUTORESOLUTION, true);
            }
            if (!settings.contains(SER_AUTOFPS) && fps == 60) {
                autoFps = true;
                settings.setValue(SER_AUTOFPS, true);
            }
            // KaneMode manages the APU TDP envelope directly during streaming (10-13 W Silent)
            // without needing to halve a 120 Hz VRR stream down to 60 FPS on battery.
            if (!settings.contains(SER_BATTERYSAVER)) {
                batterySaver = false;
                settings.setValue(SER_BATTERYSAVER, false);
            }
            settings.setValue("kanemodevrr_v1", true);
        }
    }
}

bool StreamingPreferences::retranslate()
{
    static QTranslator* translator = nullptr;

#if QT_VERSION < QT_VERSION_CHECK(5, 10, 0)
    if (m_QmlEngine != nullptr) {
        // Dynamic retranslation is not supported until Qt 5.10
        return false;
    }
#endif

    QTranslator* newTranslator = new QTranslator();
    QString languageSuffix = getSuffixFromLanguage(language);
    // Mode intégré : seulement le français et l’anglais choisis dans KaneMode.
    QString kaneModeLanguage = qEnvironmentVariable("KANEMODE_LANG");
    if (qEnvironmentVariableIsSet("KANEPLAY_EMBEDDED") && (kaneModeLanguage == "fr" || kaneModeLanguage == "en")) {
        languageSuffix = kaneModeLanguage;
    }

    // Remove the old translator, even if we can't load a new one.
    // Otherwise we'll be stuck with the old translated values instead
    // of defaulting to English.
    if (translator != nullptr) {
        QCoreApplication::removeTranslator(translator);
        delete translator;
        translator = nullptr;
    }

    if (newTranslator->load(QString(":/languages/qml_") + languageSuffix)) {
        qInfo() << "Successfully loaded translation for" << languageSuffix;

        translator = newTranslator;
        QCoreApplication::installTranslator(translator);
    }
    else {
        qInfo() << "No translation available for" << languageSuffix;
        delete newTranslator;
    }

    if (m_QmlEngine != nullptr) {
#if QT_VERSION >= QT_VERSION_CHECK(5, 10, 0)
        // This is a dynamic retranslation from the settings page.
        // We have to kick the QML engine into reloading our text.
        m_QmlEngine->retranslate();
#else
        // Unreachable below Qt 5.10 due to the check above
        Q_ASSERT(false);
#endif
    }
    else {
        // This is a translation from a non-QML context, which means
        // it is probably app startup. There's nothing to refresh.
    }

    return true;
}

QString StreamingPreferences::getSuffixFromLanguage(StreamingPreferences::Language lang)
{
    switch (lang)
    {
    case LANG_EN:
        return "en";
    case LANG_FR:
        return "fr";
    case LANG_AUTO:
    default:
        return QLocale::system().language() == QLocale::French ? "fr" : "en";
    }
}

void StreamingPreferences::save()
{
    QSettings settings;

    settings.setValue(SER_WIDTH, width);
    settings.setValue(SER_HEIGHT, height);
    settings.setValue(SER_FPS, fps);
    settings.setValue(SER_AUTORESOLUTION, autoResolution);
    settings.setValue(SER_AUTOFPS, autoFps);
    settings.setValue(SER_BITRATE, bitrateKbps);
    settings.setValue(SER_WIFI_BITRATE, wifiBitrateKbps);
    settings.setValue(SER_USE_WIFI_BITRATE, useWifiBitrate);
    settings.setValue(SER_UNLOCK_BITRATE, unlockBitrate);
    settings.setValue(SER_AUTOADJUSTBITRATE, autoAdjustBitrate);
    settings.setValue(SER_LEARNBITRATE, learnBitrate);
    settings.setValue(SER_AUTOFRAMEPACING, autoFramePacing);
    settings.setValue(SER_AUTORECONNECT, autoReconnect);
    settings.setValue(SER_LOSSLESSSCALING, losslessScaling);
    settings.setValue(SER_BATTERYSAVER, batterySaver);
    settings.setValue(SER_UISOUNDS, uiSounds);
    settings.setValue(SER_STARTUPINTRO, startupIntro);
    settings.setValue(SER_UISOUNDVOLUME, uiSoundVolume);
    settings.setValue(SER_LASTPCUUID, lastPcUuid);
    settings.setValue(SER_CUSTOMPROFILES, customProfiles);
    settings.setValue(SER_ONBOARDINGDONE, onboardingDone);
    settings.setValue(SER_FRAMEINTERPOLATION, frameInterpolation);
    settings.setValue(SER_FRAMEINTERPOLATIONENGINE, static_cast<int>(frameInterpolationEngine));
    settings.setValue(SER_AMDFRAMEINTERPOLATION, amdFrameInterpolation);
    settings.setValue(SER_VFGFLOWRESOLUTION, vfgFlowResolution);
    settings.setValue(SER_LOGSTREAMSTATS, logStreamStats);
    settings.setValue(SER_VSYNC, enableVsync);
    settings.setValue(SER_ENABLEVRR, enableVrr);
    settings.setValue(SER_GAMEOPTS, gameOptimizations);
    settings.setValue(SER_HOSTAUDIO, playAudioOnHost);
    settings.setValue(SER_HOSTSCALE, hostScale);
    settings.setValue(SER_MULTICONT, multiController);
    settings.setValue(SER_MDNS, enableMdns);
    settings.setValue(SER_QUITAPPAFTER, quitAppAfter);
    settings.setValue(SER_ABSMOUSEMODE, absoluteMouseMode);
    settings.setValue(SER_ABSTOUCHMODE, absoluteTouchMode);
    settings.setValue(SER_FRAMEPACING, framePacing);
    settings.setValue(SER_CONNWARNINGS, connectionWarnings);
    settings.setValue(SER_CONFWARNINGS, configurationWarnings);
    settings.setValue(SER_RICHPRESENCE, richPresence);
    settings.setValue(SER_GAMEPADMOUSE, gamepadMouse);
    settings.setValue(SER_PACKETSIZE, packetSize);
    settings.setValue(SER_DETECTNETBLOCKING, detectNetworkBlocking);
    settings.setValue(SER_SHOWPERFOVERLAY, showPerformanceOverlay);
    settings.setValue(SER_AUDIOCFG, static_cast<int>(audioConfig));
    settings.setValue(SER_HDR, enableHdr);
    settings.setValue(SER_YUV444, enableYUV444);
    settings.setValue(SER_VIDEOCFG, static_cast<int>(videoCodecConfig));
    settings.setValue(SER_VIDEODEC, static_cast<int>(videoDecoderSelection));
    settings.setValue(SER_RENDERER, static_cast<int>(rendererSelection));
    settings.setValue(SER_WINDOWMODE, static_cast<int>(windowMode));
    settings.setValue(SER_UIDISPLAYMODE, static_cast<int>(uiDisplayMode));
    settings.setValue(SER_LANGUAGE, static_cast<int>(language));
    settings.setValue(SER_DEFAULTVER, CURRENT_DEFAULT_VER);
    settings.setValue(SER_SWAPMOUSEBUTTONS, swapMouseButtons);
    settings.setValue(SER_MUTEONFOCUSLOSS, muteOnFocusLoss);
    settings.setValue(SER_BACKGROUNDGAMEPAD, backgroundGamepad);
    settings.setValue(SER_REVERSESCROLL, reverseScrollDirection);
    settings.setValue(SER_SWAPFACEBUTTONS, swapFaceButtons);
    settings.setValue(SER_CAPTURESYSKEYS, captureSysKeysMode);
    settings.setValue(SER_KEEPAWAKE, keepAwake);
}

// Ceiling of the bitrate slider on the settings page
int StreamingPreferences::getMaxBitrate(bool unlockBitrate)
{
    return unlockBitrate ? 500000 : 150000;
}

QVariantList StreamingPreferences::getFpsChoices(const QVariantList& refreshRates) const
{
    const bool vrrEnabled = enableVsync && enableVrr;

    std::vector<int> rates;
    rates.reserve(refreshRates.size());
    for (const QVariant& value : refreshRates) {
        bool ok = false;
        const int refreshHz = value.toInt(&ok);
        if (ok && refreshHz > 1) {
            rates.push_back(refreshHz);
        }
    }

    // Sorted by rate, and the first semantic role for a duplicate rate wins so
    // a baseline choice is never relabeled by a coincident calculated rate.
    std::map<int, QString> choices;
    auto addChoice = [&choices](int rate, const char* kind) {
        if (rate > 0) {
            choices.emplace(rate, QLatin1String(kind));
        }
    };

    // Always useful streaming rates, including on a 60 Hz display.
    addChoice(30, "fixed");
    addChoice(60, "fixed");

    for (const int refreshHz : rates) {
        if (vrrEnabled) {
            // Exact native rates are deliberately omitted while VRR is on:
            // they leave no adaptive-refresh headroom.
            addChoice(VrrRatePolicy::vrrRateForRefresh(refreshHz), "vrr");
            addChoice(VrrRatePolicy::lowLatencyRateForRefresh(refreshHz), "low-latency-vrr");
        }
        else {
            addChoice(refreshHz, "fixed");
        }
    }

    // A manually saved value must remain selectable, but a native rate is not
    // reintroduced that way while VRR is enabled.
    if (fps > 0 && (!vrrEnabled ||
                    std::find(rates.cbegin(), rates.cend(), fps) == rates.cend())) {
        addChoice(fps, "custom");
    }

    QVariantList result;
    for (const auto& choice : choices) {
        QVariantMap item;
        item.insert("video_fps", QString::number(choice.first));
        item.insert("is_custom", choice.second == QLatin1String("custom"));
        item.insert("kind", choice.second);
        result.append(item);
    }

    return result;
}

int StreamingPreferences::getDefaultBitrate(int width, int height, int fps, bool yuv444)
{
    // Don't scale bitrate linearly beyond 60 FPS. It's definitely not a linear
    // bitrate increase for frame rate once we get to values that high.
    float frameRateFactor = (fps <= 60 ? fps : (qSqrt(fps / 60.f) * 60.f)) / 30.f;

    // TODO: Collect some empirical data to see if these defaults make sense.
    // We're just using the values that the Shield used, as we have for years.
    static const struct resTable {
        int pixels;
        int factor;
    } resTable[] {
        { 640 * 360, 1 },
        { 854 * 480, 2 },
        { 1280 * 720, 5 },
        { 1920 * 1080, 10 },
        { 2560 * 1440, 20 },
        { 3840 * 2160, 40 },
        { -1, -1 },
    };

    // Calculate the resolution factor by linear interpolation of the resolution table
    float resolutionFactor;
    int pixels = width * height;
    for (int i = 0;; i++) {
        if (pixels == resTable[i].pixels) {
            // We can bail immediately for exact matches
            resolutionFactor = resTable[i].factor;
            break;
        }
        else if (pixels < resTable[i].pixels) {
            if (i == 0) {
                // Never go below the lowest resolution entry
                resolutionFactor = resTable[i].factor;
            }
            else {
                // Interpolate between the entry greater than the chosen resolution (i) and the entry less than the chosen resolution (i-1)
                resolutionFactor = ((float)(pixels - resTable[i-1].pixels) / (resTable[i].pixels - resTable[i-1].pixels)) * (resTable[i].factor - resTable[i-1].factor) + resTable[i-1].factor;
            }
            break;
        }
        else if (resTable[i].pixels == -1) {
            // Never go above the highest resolution entry
            resolutionFactor = resTable[i-1].factor;
            break;
        }
    }

    if (yuv444) {
        // This is rough estimation based on the fact that 4:4:4 doubles the amount of raw YUV data compared to 4:2:0
        resolutionFactor *= 2;
    }

    return qRound(resolutionFactor * frameRateFactor) * 1000;
}

double StreamingPreferences::getLearnedBitrateFactor(const QString& key)
{
    QSettings settings;
    settings.beginGroup(SER_LEARNEDBITRATES);
    return qBound(0.1, settings.value(key, 1.0).toDouble(), 1.0);
}

bool StreamingPreferences::hasLearnedBitrateFactor(const QString& key)
{
    QSettings settings;
    settings.beginGroup(SER_LEARNEDBITRATES);
    return settings.contains(key);
}

double StreamingPreferences::getNetworkBitrateShare(const QString& hostUuid, const QString& networkId)
{
    QSettings settings;
    settings.beginGroup(SER_LEARNEDBITRATES);
    settings.beginGroup(hostUuid);

    double share = 1.0;
    const QStringList keys = settings.childKeys();
    for (const QString& key : keys) {
        bool match = networkId.isEmpty() ? !key.contains('@') : key.endsWith("@" + networkId);
        if (match) {
            share = qMin(share, qBound(0.1, settings.value(key, 1.0).toDouble(), 1.0));
        }
    }
    return share;
}

void StreamingPreferences::setLearnedBitrateFactor(const QString& key, double factor)
{
    QSettings settings;
    settings.beginGroup(SER_LEARNEDBITRATES);
    if (key.contains('@')) {
        // KaneMode: a network that carries the whole bitrate is remembered too, so it
        // isn't taken for an unknown one next time
        settings.setValue(key, qMin(factor, 1.0));
    }
    else if (factor >= 1.0) {
        settings.remove(key);
    }
    else {
        settings.setValue(key, factor);
    }
}

QVariantMap StreamingPreferences::getLastSession(const QString& hostUuid)
{
    QSettings settings;
    settings.beginGroup(SER_LASTSESSIONS);
    return settings.value(hostUuid).toMap();
}

void StreamingPreferences::setLastSession(const QString& hostUuid, const QVariantMap& summary)
{
    QSettings settings;
    settings.beginGroup(SER_LASTSESSIONS);
    settings.setValue(hostUuid, summary);
}

void StreamingPreferences::resetLearnedBitrates()
{
    QSettings settings;
    settings.remove(SER_LEARNEDBITRATES);
}

int StreamingPreferences::getDefaultBitrate(int width, int height, int fps, bool yuv444, int videoFormat)
{
    // The table above was tuned for H.264. Newer codecs reach the same quality with
    // less data, so we don't need to spend as much bandwidth on them. These factors
    // are conservative for low-latency hardware encoders (P1-P4 class presets).
    float codecFactor = 1.0f;
    if (videoFormat & VIDEO_FORMAT_MASK_AV1) {
        codecFactor = 0.65f;
    }
    else if (videoFormat & VIDEO_FORMAT_MASK_H265) {
        codecFactor = 0.75f;
    }

    // Round to 0.5 Mbps steps, like the bitrate slider
    int bitrateKbps = qRound(getDefaultBitrate(width, height, fps, yuv444) * codecFactor / 500.f) * 500;
    return qMax(bitrateKbps, 500);
}
