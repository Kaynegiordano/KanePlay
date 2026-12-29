#pragma once

#include <QObject>
#include <QPoint>
#include <QProcess>
#include <QRect>
#include <QThread>

#include "SDL_compat.h"

class SystemProperties : public QObject
{
    Q_OBJECT

    friend class SystemPropertyQueryThread;

public:
    SystemProperties();
    ~SystemProperties();

    // Static properties queried synchronously during the constructor
    Q_PROPERTY(bool isRunningWayland MEMBER isRunningWayland CONSTANT)
    Q_PROPERTY(bool isRunningXWayland MEMBER isRunningXWayland CONSTANT)
    Q_PROPERTY(bool isWow64 MEMBER isWow64 CONSTANT)
    // The OS asks apps to keep animations to a minimum
    Q_PROPERTY(bool reducedMotion MEMBER reducedMotion CONSTANT)
    // Embedded in KaneMode (KANEPLAY_EMBEDDED): KaneMode's colors, and its accent color
    Q_PROPERTY(bool embedded MEMBER embedded CONSTANT)
    Q_PROPERTY(QString kaneModeAccent MEMBER kaneModeAccent CONSTANT)
    Q_PROPERTY(QString kaneModeCorners MEMBER kaneModeCorners CONSTANT)
    Q_PROPERTY(bool isDarwin MEMBER isDarwin CONSTANT)
    Q_PROPERTY(QString friendlyNativeArchName MEMBER friendlyNativeArchName CONSTANT)
    Q_PROPERTY(bool hasDesktopEnvironment MEMBER hasDesktopEnvironment CONSTANT)
    Q_PROPERTY(bool hasBrowser MEMBER hasBrowser CONSTANT)
    Q_PROPERTY(bool hasDiscordIntegration MEMBER hasDiscordIntegration CONSTANT)
    Q_PROPERTY(bool usesMaterial3Theme MEMBER usesMaterial3Theme CONSTANT)
    Q_PROPERTY(QString versionString MEMBER versionString CONSTANT)

    // Properties queried asynchronously (startAsyncLoad() must be called!)
    Q_PROPERTY(bool hasHardwareAcceleration MEMBER hasHardwareAcceleration NOTIFY hasHardwareAccelerationChanged)
    Q_PROPERTY(bool rendererAlwaysFullScreen MEMBER rendererAlwaysFullScreen NOTIFY rendererAlwaysFullScreenChanged)
    Q_PROPERTY(QString unmappedGamepads MEMBER unmappedGamepads NOTIFY unmappedGamepadsChanged)
    Q_PROPERTY(QSize maximumResolution MEMBER maximumResolution NOTIFY maximumResolutionChanged)
    Q_PROPERTY(bool supportsHdr MEMBER supportsHdr NOTIFY supportsHdrChanged)

    // Either startAsyncLoad()+waitForAsyncLoad() or refreshDisplays() must be invoked first
    Q_INVOKABLE QRect getNativeResolution(int displayIndex);
    Q_INVOKABLE QRect getSafeAreaResolution(int displayIndex);
    Q_INVOKABLE int getRefreshRate(int displayIndex);
    Q_INVOKABLE bool isOnBattery();
    Q_INVOKABLE int getDisplayIndexForOrigin(int virtualX, int virtualY);

    Q_INVOKABLE void startAsyncLoad();
    Q_INVOKABLE void waitForAsyncLoad();
    Q_INVOKABLE void refreshDisplays();

    // Built-in Veyra VFG (FGX_Medium DirectML + HLSL SM 6.6) & Intel XeSS-FG 2x availability
    Q_PROPERTY(bool xessFgAvailable READ isXessFgAvailable CONSTANT)
    Q_PROPERTY(bool vfgDirectMlAvailable READ isVfgDirectMlAvailable CONSTANT)
    Q_PROPERTY(bool vfgWeightsInstalled READ isVfgWeightsInstalled NOTIFY vfgStateChanged)
    Q_PROPERTY(bool vfgInstalling MEMBER m_VfgInstalling NOTIFY vfgStateChanged)
    Q_PROPERTY(int vfgInstallProgress MEMBER m_VfgInstallProgress NOTIFY vfgStateChanged)
    Q_PROPERTY(QString vfgInstallError MEMBER m_VfgInstallError NOTIFY vfgStateChanged)

    Q_INVOKABLE bool isXessFgAvailable();
    Q_INVOKABLE bool isVfgDirectMlAvailable();
    Q_INVOKABLE bool isVfgWeightsInstalled();
    Q_INVOKABLE bool isVfgAvailable();
    Q_INVOKABLE bool installVfgWeights();

    // Frame generation is left to Lossless Scaling, which KanePlay starts.
    // They return false if it can't be found or started.
    Q_INVOKABLE bool isLosslessScalingInstalled();
    // Starts it unless it's running already
    Q_INVOKABLE bool startLosslessScaling();
    // Its Steam store page, through Steam when it's installed
    Q_INVOKABLE bool openLosslessScalingStore();

signals:
    void unmappedGamepadsChanged();
    void hasHardwareAccelerationChanged();
    void rendererAlwaysFullScreenChanged();
    void maximumResolutionChanged();
    void supportsHdrChanged();
    void vfgStateChanged();

private slots:
    void updateDecoderProperties(bool hasHardwareAcceleration, bool rendererAlwaysFullScreen, QSize maximumResolution, bool supportsHdr);

private:
    QThread* systemPropertyQueryThread = nullptr;
    SDL_Window* testWindow = nullptr;

    // Properties set by the constructor
    bool isRunningWayland;
    bool isRunningXWayland;
    bool isWow64;
    bool reducedMotion;
    bool embedded;
    QString kaneModeAccent;
    QString kaneModeCorners;
    QString friendlyNativeArchName;
    bool hasDesktopEnvironment;
    bool hasBrowser;
    bool hasDiscordIntegration;
    QString versionString;
    bool usesMaterial3Theme;
    bool isDarwin;

    // Properties only set if startAsyncLoad() is called
    bool hasHardwareAcceleration;
    bool rendererAlwaysFullScreen;
    QSize maximumResolution;
    bool supportsHdr;
    QString unmappedGamepads;

    // Properties set by refreshDisplays()
    QList<QRect> monitorNativeResolutions;
    QList<QRect> monitorSafeAreaResolutions;
    QList<int> monitorRefreshRates;
    QList<QPoint> monitorOrigins;

    QProcess* m_VfgInstallProcess = nullptr;
    QString m_VfgTempScriptPath;
    bool m_VfgInstalling = false;
    int m_VfgInstallProgress = 0;
    QString m_VfgInstallError;
};

