#pragma once

#include <QObject>
#include <QQmlEngine>
#include <QVariantMap>
#include <QVariantList>

class StreamingPreferences : public QObject
{
    Q_OBJECT

public:
    static StreamingPreferences* get(QQmlEngine *qmlEngine = nullptr);

    Q_INVOKABLE static int
    getDefaultBitrate(int width, int height, int fps, bool yuv444);

    Q_INVOKABLE static int
    getMaxBitrate(bool unlockBitrate);
    // Same as above, scaled for the compression efficiency of the given VIDEO_FORMAT_* codec
    static int
    getDefaultBitrate(int width, int height, int fps, bool yuv444, int videoFormat);

    Q_INVOKABLE void save();

    // Share of the configured bitrate that proved sustainable on a given host and
    // network (1.0 when nothing was learned yet). See StreamHealthMonitor.
    static double getLearnedBitrateFactor(const QString& key);
    static bool hasLearnedBitrateFactor(const QString& key);
    // KaneMode: lowest share learned for this PC on this network (1.0 when nothing was learned).
    // An empty network looks at the shares learned before networks were told apart.
    static double getNetworkBitrateShare(const QString& hostUuid, const QString& networkId);
    static void setLearnedBitrateFactor(const QString& key, double factor);

    // Forget the bitrates learned for each host
    Q_INVOKABLE static void resetLearnedBitrates();

    // Summary of the last stream from a host (empty if none):
    // endTime (QDateTime), durationSecs, lossPercent, learnedPercent
    Q_INVOKABLE static QVariantMap getLastSession(const QString& hostUuid);
    static void setLastSession(const QString& hostUuid, const QVariantMap& summary);

    void reload();

    enum AudioConfig
    {
        AC_STEREO,
        AC_51_SURROUND,
        AC_71_SURROUND
    };
    Q_ENUM(AudioConfig)

    enum VideoCodecConfig
    {
        VCC_AUTO,
        VCC_FORCE_H264,
        VCC_FORCE_HEVC,
        VCC_FORCE_HEVC_HDR_DEPRECATED, // Kept for backwards compatibility
        VCC_FORCE_AV1
    };
    Q_ENUM(VideoCodecConfig)

    enum VideoDecoderSelection
    {
        VDS_AUTO,
        VDS_FORCE_HARDWARE,
        VDS_FORCE_SOFTWARE
    };
    Q_ENUM(VideoDecoderSelection)

    // Mac only (for now)
    enum RendererSelection
    {
        RS_PROBE_ONLY = -1, // Only valid for probing decoder properties
        RS_AUTO,
        RS_VULKAN,
        RS_METAL,
        RS_AVSBDL
    };
    Q_ENUM(RendererSelection)

    enum WindowMode
    {
        WM_FULLSCREEN,
        WM_FULLSCREEN_DESKTOP,
        WM_WINDOWED
    };
    Q_ENUM(WindowMode)

    enum UIDisplayMode
    {
        UI_WINDOWED,
        UI_MAXIMIZED,
        UI_FULLSCREEN
    };
    Q_ENUM(UIDisplayMode)

    // New entries must go at the end of the enum
    // to avoid renumbering existing entries (which
    // would affect existing user preferences).
    enum Language
    {
        LANG_AUTO = 0,
        LANG_EN = 1,
        LANG_FR = 2,
    };
    Q_ENUM(Language);

    enum CaptureSysKeysMode
    {
        CSK_OFF,
        CSK_FULLSCREEN,
        CSK_ALWAYS,
    };
    Q_ENUM(CaptureSysKeysMode);

    enum FrameInterpolationEngine
    {
        FIE_VFG = 0,
        FIE_XESS = 1,
    };
    Q_ENUM(FrameInterpolationEngine);

    Q_PROPERTY(int width MEMBER width NOTIFY displayModeChanged)
    Q_PROPERTY(int height MEMBER height NOTIFY displayModeChanged)
    Q_PROPERTY(int fps MEMBER fps NOTIFY displayModeChanged)
    Q_PROPERTY(bool autoResolution MEMBER autoResolution NOTIFY displayModeChanged)
    Q_PROPERTY(bool autoFps MEMBER autoFps NOTIFY displayModeChanged)
    Q_PROPERTY(int bitrateKbps MEMBER bitrateKbps NOTIFY bitrateChanged)
    Q_PROPERTY(int wifiBitrateKbps MEMBER wifiBitrateKbps NOTIFY wifiBitrateChanged)
    Q_PROPERTY(bool useWifiBitrate MEMBER useWifiBitrate NOTIFY useWifiBitrateChanged)
    Q_PROPERTY(bool unlockBitrate MEMBER unlockBitrate NOTIFY unlockBitrateChanged)
    Q_PROPERTY(bool autoAdjustBitrate MEMBER autoAdjustBitrate NOTIFY autoAdjustBitrateChanged)
    Q_PROPERTY(bool learnBitrate MEMBER learnBitrate NOTIFY learnBitrateChanged)
    Q_PROPERTY(bool autoReconnect MEMBER autoReconnect NOTIFY autoReconnectChanged)
    // Turn Lossless Scaling on for the stream window (see LosslessScaling)
    Q_PROPERTY(bool losslessScaling MEMBER losslessScaling NOTIFY losslessScalingChanged)
    Q_PROPERTY(bool batterySaver MEMBER batterySaver NOTIFY batterySaverChanged)
    Q_PROPERTY(bool uiSounds MEMBER uiSounds NOTIFY uiSoundsChanged)
    Q_PROPERTY(int uiSoundVolume MEMBER uiSoundVolume NOTIFY uiSoundsChanged)
    // The intro video when KanePlay opens
    Q_PROPERTY(bool startupIntro MEMBER startupIntro NOTIFY startupIntroChanged)
    Q_PROPERTY(QString lastPcUuid MEMBER lastPcUuid NOTIFY lastPcUuidChanged)
    Q_PROPERTY(QString customProfiles MEMBER customProfiles NOTIFY customProfilesChanged)
    Q_PROPERTY(bool onboardingDone MEMBER onboardingDone NOTIFY onboardingDoneChanged)
    Q_PROPERTY(bool frameInterpolation MEMBER frameInterpolation NOTIFY frameInterpolationChanged)
    Q_PROPERTY(FrameInterpolationEngine frameInterpolationEngine MEMBER frameInterpolationEngine NOTIFY frameInterpolationEngineChanged)
    Q_PROPERTY(bool amdFrameInterpolation MEMBER amdFrameInterpolation NOTIFY amdFrameInterpolationChanged)
    Q_PROPERTY(int vfgFlowResolution MEMBER vfgFlowResolution NOTIFY vfgFlowResolutionChanged)
    Q_PROPERTY(bool autoFramePacing MEMBER autoFramePacing NOTIFY framePacingChanged)
    Q_PROPERTY(bool logStreamStats MEMBER logStreamStats NOTIFY logStreamStatsChanged)
    Q_PROPERTY(bool enableVsync MEMBER enableVsync NOTIFY enableVsyncChanged)
    Q_PROPERTY(bool enableVrr MEMBER enableVrr NOTIFY enableVrrChanged)
    Q_PROPERTY(bool gameOptimizations MEMBER gameOptimizations NOTIFY gameOptimizationsChanged)
    Q_PROPERTY(bool playAudioOnHost MEMBER playAudioOnHost NOTIFY playAudioOnHostChanged)
    // KaneMode: host display scaling while streaming (0 = unchanged), see backend/kanemodescale.h
    Q_PROPERTY(int hostScale MEMBER hostScale NOTIFY hostScaleChanged)
    Q_PROPERTY(bool multiController MEMBER multiController NOTIFY multiControllerChanged)
    Q_PROPERTY(bool enableMdns MEMBER enableMdns NOTIFY enableMdnsChanged)
    Q_PROPERTY(bool quitAppAfter MEMBER quitAppAfter NOTIFY quitAppAfterChanged)
    Q_PROPERTY(bool absoluteMouseMode MEMBER absoluteMouseMode NOTIFY absoluteMouseModeChanged)
    Q_PROPERTY(bool absoluteTouchMode MEMBER absoluteTouchMode NOTIFY absoluteTouchModeChanged)
    Q_PROPERTY(bool framePacing MEMBER framePacing NOTIFY framePacingChanged)
    Q_PROPERTY(bool connectionWarnings MEMBER connectionWarnings NOTIFY connectionWarningsChanged)
    Q_PROPERTY(bool configurationWarnings MEMBER configurationWarnings NOTIFY configurationWarningsChanged)
    Q_PROPERTY(bool richPresence MEMBER richPresence NOTIFY richPresenceChanged)
    Q_PROPERTY(bool gamepadMouse MEMBER gamepadMouse NOTIFY gamepadMouseChanged)
    Q_PROPERTY(bool detectNetworkBlocking MEMBER detectNetworkBlocking NOTIFY detectNetworkBlockingChanged)
    Q_PROPERTY(bool showPerformanceOverlay MEMBER showPerformanceOverlay NOTIFY showPerformanceOverlayChanged)
    Q_PROPERTY(AudioConfig audioConfig MEMBER audioConfig NOTIFY audioConfigChanged)
    Q_PROPERTY(VideoCodecConfig videoCodecConfig MEMBER videoCodecConfig NOTIFY videoCodecConfigChanged)
    Q_PROPERTY(bool enableHdr MEMBER enableHdr NOTIFY enableHdrChanged)
    Q_PROPERTY(bool enableYUV444 MEMBER enableYUV444 NOTIFY enableYUV444Changed)
    Q_PROPERTY(VideoDecoderSelection videoDecoderSelection MEMBER videoDecoderSelection NOTIFY videoDecoderSelectionChanged)
    Q_PROPERTY(RendererSelection rendererSelection MEMBER rendererSelection NOTIFY rendererSelectionChanged)
    Q_PROPERTY(WindowMode windowMode MEMBER windowMode NOTIFY windowModeChanged)
    Q_PROPERTY(WindowMode recommendedFullScreenMode MEMBER recommendedFullScreenMode CONSTANT)
    Q_PROPERTY(UIDisplayMode uiDisplayMode MEMBER uiDisplayMode NOTIFY uiDisplayModeChanged)
    Q_PROPERTY(bool swapMouseButtons MEMBER swapMouseButtons NOTIFY mouseButtonsChanged)
    Q_PROPERTY(bool muteOnFocusLoss MEMBER muteOnFocusLoss NOTIFY muteOnFocusLossChanged)
    Q_PROPERTY(bool backgroundGamepad MEMBER backgroundGamepad NOTIFY backgroundGamepadChanged)
    Q_PROPERTY(bool reverseScrollDirection MEMBER reverseScrollDirection NOTIFY reverseScrollDirectionChanged)
    Q_PROPERTY(bool swapFaceButtons MEMBER swapFaceButtons NOTIFY swapFaceButtonsChanged)
    Q_PROPERTY(bool keepAwake MEMBER keepAwake NOTIFY keepAwakeChanged)
    Q_PROPERTY(CaptureSysKeysMode captureSysKeysMode MEMBER captureSysKeysMode NOTIFY captureSysKeysModeChanged)
    Q_PROPERTY(Language language MEMBER language NOTIFY languageChanged);

    Q_INVOKABLE bool retranslate();

    // Rate choices are advisory; toggling VRR never rewrites the saved FPS
    // preference.
    Q_INVOKABLE QVariantList getFpsChoices(const QVariantList& refreshRates) const;

    // Directly accessible members for preferences
    int width;
    int height;
    int fps;
    // When set, width/height and/or fps are overridden at stream start with the
    // native mode of the display that the stream will be shown on. The saved
    // width/height/fps values are used as a fallback if detection fails.
    bool autoResolution;
    bool autoFps;
    int bitrateKbps;
    int wifiBitrateKbps;
    bool useWifiBitrate;
    bool unlockBitrate;
    bool autoAdjustBitrate;
    bool learnBitrate;
    bool autoReconnect;
    bool losslessScaling;
    bool batterySaver;
    bool uiSounds;
    int uiSoundVolume;
    bool startupIntro;
    QString lastPcUuid;
    // Streaming profiles made by the user: a JSON array of { name, color, values }
    QString customProfiles;
    bool onboardingDone;
    bool frameInterpolation;
    FrameInterpolationEngine frameInterpolationEngine;
    bool amdFrameInterpolation;
    int vfgFlowResolution;
    bool autoFramePacing;
    bool logStreamStats;
    bool enableVsync;
    bool enableVrr;
    bool gameOptimizations;
    bool playAudioOnHost;
    int hostScale;
    bool multiController;
    bool enableMdns;
    bool quitAppAfter;
    bool absoluteMouseMode;
    bool absoluteTouchMode;
    bool framePacing;
    bool connectionWarnings;
    bool configurationWarnings;
    bool richPresence;
    bool gamepadMouse;
    bool detectNetworkBlocking;
    bool showPerformanceOverlay;
    bool swapMouseButtons;
    bool muteOnFocusLoss;
    bool backgroundGamepad;
    bool reverseScrollDirection;
    bool swapFaceButtons;
    bool keepAwake;
    int packetSize;
    AudioConfig audioConfig;
    VideoCodecConfig videoCodecConfig;
    bool enableHdr;
    bool enableYUV444;
    VideoDecoderSelection videoDecoderSelection;
    WindowMode windowMode;
    WindowMode recommendedFullScreenMode;
    UIDisplayMode uiDisplayMode;
    Language language;
    CaptureSysKeysMode captureSysKeysMode;
    RendererSelection rendererSelection;

signals:
    void displayModeChanged();
    void bitrateChanged();
    void wifiBitrateChanged();
    void useWifiBitrateChanged();
    void unlockBitrateChanged();
    void autoAdjustBitrateChanged();
    void learnBitrateChanged();
    void autoReconnectChanged();
    void losslessScalingChanged();
    void batterySaverChanged();
    void uiSoundsChanged();
    void startupIntroChanged();
    void lastPcUuidChanged();
    void customProfilesChanged();
    void onboardingDoneChanged();
    void frameInterpolationChanged();
    void frameInterpolationEngineChanged();
    void amdFrameInterpolationChanged();
    void vfgFlowResolutionChanged();
    void logStreamStatsChanged();
    void enableVsyncChanged();
    void enableVrrChanged();
    void gameOptimizationsChanged();
    void playAudioOnHostChanged();
    void hostScaleChanged();
    void multiControllerChanged();
    void unsupportedFpsChanged();
    void enableMdnsChanged();
    void quitAppAfterChanged();
    void absoluteMouseModeChanged();
    void absoluteTouchModeChanged();
    void audioConfigChanged();
    void videoCodecConfigChanged();
    void enableHdrChanged();
    void enableYUV444Changed();
    void videoDecoderSelectionChanged();
    void uiDisplayModeChanged();
    void windowModeChanged();
    void framePacingChanged();
    void connectionWarningsChanged();
    void configurationWarningsChanged();
    void richPresenceChanged();
    void gamepadMouseChanged();
    void detectNetworkBlockingChanged();
    void showPerformanceOverlayChanged();
    void mouseButtonsChanged();
    void muteOnFocusLossChanged();
    void backgroundGamepadChanged();
    void reverseScrollDirectionChanged();
    void swapFaceButtonsChanged();
    void captureSysKeysModeChanged();
    void keepAwakeChanged();
    void languageChanged();
    void rendererSelectionChanged();

private:
    explicit StreamingPreferences(QQmlEngine *qmlEngine);

    QString getSuffixFromLanguage(Language lang);

    QQmlEngine* m_QmlEngine;
};
