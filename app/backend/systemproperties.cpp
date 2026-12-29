#include "systemproperties.h"
#include "utils.h"

#include <QGuiApplication>
#include <QLibraryInfo>
#include <QDesktopServices>
#include <QFileInfo>
#include <QProcess>
#include <QSettings>
#include <QSysInfo>
#include <QThread>
#include <QUrl>

#include <climits>

#include "streaming/session.h"
#include "streaming/streamutils.h"
#include "streaming/losslessscaling.h"
#ifdef Q_OS_WIN32
#include "streaming/video/ffmpeg-renderers/d3d11vfg.h"
#include "streaming/video/ffmpeg-renderers/d3d11xessfg.h"
#include "path.h"
#include <QDir>
#include <QFile>
#include <QStandardPaths>
#endif

#ifdef Q_OS_WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#endif

class SystemPropertyQueryThread : public QThread
{
public:
    SystemPropertyQueryThread(SystemProperties* properties)
        : QThread(properties), m_Properties(properties)
    {
        setObjectName("System Properties Async Query Thread");
    }

private:
    void run() override
    {
        bool hasHardwareAcceleration;
        bool rendererAlwaysFullScreen;
        bool supportsHdr;
        QSize maximumResolution;

        Session::getDecoderInfo(m_Properties->testWindow, hasHardwareAcceleration, rendererAlwaysFullScreen, supportsHdr, maximumResolution);

        // Propagate the decoder properties to the SystemProperties singleton and emit any change signals on the main thread
        QMetaObject::invokeMethod(m_Properties, "updateDecoderProperties",
                                  Qt::QueuedConnection,
                                  Q_ARG(bool, hasHardwareAcceleration),
                                  Q_ARG(bool, rendererAlwaysFullScreen),
                                  Q_ARG(QSize, maximumResolution),
                                  Q_ARG(bool, supportsHdr));
    }

private:
    SystemProperties* m_Properties;
};

SystemProperties::SystemProperties()
{
    versionString = QString(VERSION_STR);
    hasDesktopEnvironment = WMUtils::isRunningDesktopEnvironment();
    isRunningWayland = WMUtils::isRunningWayland();
    isRunningXWayland = isRunningWayland && QGuiApplication::platformName() == "xcb";
    usesMaterial3Theme = QLibraryInfo::version() >= QVersionNumber(6, 5, 0);
    reducedMotion = false;
    embedded = qEnvironmentVariableIsSet("KANEPLAY_EMBEDDED");
    kaneModeAccent = qEnvironmentVariable("KANEMODE_ACCENT");
    kaneModeCorners = qEnvironmentVariable("KANEMODE_CORNERS");

#ifdef Q_OS_WIN32
    // "Animation effects" in the accessibility settings of Windows
    BOOL clientAreaAnimation = TRUE;
    if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &clientAreaAnimation, 0)) {
        reducedMotion = !clientAreaAnimation;
    }
#endif

#ifdef Q_OS_DARWIN
    isDarwin = true;
#else
    isDarwin = false;
#endif

    QString nativeArch = QSysInfo::currentCpuArchitecture();

#ifdef Q_OS_WIN32
    {
        USHORT processArch, machineArch;

        // Use IsWow64Process2() because it doesn't lie on ARM64
        if (IsWow64Process2(GetCurrentProcess(), &processArch, &machineArch)) {
            switch (machineArch) {
            case IMAGE_FILE_MACHINE_I386:
                nativeArch = "i386";
                break;
            case IMAGE_FILE_MACHINE_AMD64:
                nativeArch = "x86_64";
                break;
            case IMAGE_FILE_MACHINE_ARM64:
                nativeArch = "arm64";
                break;
            }
        }

        isWow64 = nativeArch != QSysInfo::buildCpuArchitecture();
    }
#else
    isWow64 = false;
#endif

    if (nativeArch == "i386") {
        friendlyNativeArchName = "x86";
    }
    else if (nativeArch == "x86_64") {
        friendlyNativeArchName = "x64";
    }
    else {
        friendlyNativeArchName = nativeArch.toUpper();
    }

    // Assume we can probably launch a browser if we're in a GUI environment
    hasBrowser = hasDesktopEnvironment;

    // Off until KanePlay has a Discord application, see RichPresenceManager
    hasDiscordIntegration = false;


    // These will be queried asynchronously to avoid blocking the UI
    hasHardwareAcceleration = true;
    rendererAlwaysFullScreen = false;
    supportsHdr = true;
    maximumResolution = QSize(0, 0);
}

SystemProperties::~SystemProperties()
{
    if (m_VfgInstallProcess) {
        m_VfgInstallProcess->kill();
        m_VfgInstallProcess->waitForFinished(1000);
        m_VfgInstallProcess->deleteLater();
        m_VfgInstallProcess = nullptr;
    }
    if (!m_VfgTempScriptPath.isEmpty()) {
        QFile::remove(m_VfgTempScriptPath);
        m_VfgTempScriptPath.clear();
    }
    waitForAsyncLoad();
}

bool SystemProperties::isXessFgAvailable()
{
#ifdef Q_OS_WIN32
    return D3D11XessFg::isRuntimePresent();
#else
    return false;
#endif
}

bool SystemProperties::isVfgDirectMlAvailable()
{
#ifdef Q_OS_WIN32
    return D3D11Vfg::isDirectMlPresent();
#else
    return false;
#endif
}

bool SystemProperties::isVfgWeightsInstalled()
{
#ifdef Q_OS_WIN32
    return D3D11Vfg::isRuntimePresent();
#else
    return false;
#endif
}

bool SystemProperties::isVfgAvailable()
{
    return isVfgWeightsInstalled();
}

bool SystemProperties::installVfgWeights()
{
#ifdef Q_OS_WIN32
    if (m_VfgInstalling) {
        return true;
    }
    if (D3D11Vfg::isRuntimePresent()) {
        emit vfgStateChanged();
        return true;
    }
    QByteArray scriptBytes = Path::readDataFile("install-vfg-weights.ps1");
    if (scriptBytes.isEmpty()) {
        m_VfgInstallError = QStringLiteral("Installer script missing");
        emit vfgStateChanged();
        return false;
    }

    QString tempDir = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
    QDir().mkpath(tempDir);
    m_VfgTempScriptPath = QDir(tempDir).filePath(QStringLiteral("kaneplay-install-vfg.ps1"));
    QFile f(m_VfgTempScriptPath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        m_VfgInstallError = QStringLiteral("Cannot write temporary installer script");
        emit vfgStateChanged();
        return false;
    }
    f.write(scriptBytes);
    f.close();

    m_VfgInstalling = true;
    m_VfgInstallProgress = 1;
    m_VfgInstallError.clear();
    emit vfgStateChanged();

    m_VfgInstallProcess = new QProcess(this);
    m_VfgInstallProcess->setProcessChannelMode(QProcess::MergedChannels);

    connect(m_VfgInstallProcess, &QProcess::readyReadStandardOutput, this, [this]() {
        if (!m_VfgInstallProcess) return;
        const QString out = QString::fromUtf8(m_VfgInstallProcess->readAllStandardOutput());
        const QStringList lines = out.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        for (const QString& raw : lines) {
            const QString line = raw.trimmed();
            if (line.startsWith(QLatin1String("PROGRESS "))) {
                bool ok = false;
                int pct = line.mid(9).toInt(&ok);
                if (ok && pct >= 0 && pct <= 100 && pct != m_VfgInstallProgress) {
                    m_VfgInstallProgress = pct;
                    emit vfgStateChanged();
                }
            }
        }
    });

    connect(m_VfgInstallProcess, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, [this](int exitCode, QProcess::ExitStatus exitStatus) {
        if (m_VfgInstallProcess) {
            const QString tail = QString::fromUtf8(m_VfgInstallProcess->readAllStandardOutput()).trimmed();
            if (exitStatus != QProcess::NormalExit || exitCode != 0) {
                m_VfgInstallError = tail.isEmpty() ? QStringLiteral("Download failed") : tail.section(QLatin1Char('\n'), -1);
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "VFG weights installer failed (%d): %s",
                             exitCode, m_VfgInstallError.toUtf8().constData());
            } else {
                m_VfgInstallProgress = 100;
                m_VfgInstallError.clear();
            }
            m_VfgInstallProcess->deleteLater();
            m_VfgInstallProcess = nullptr;
        }
        if (!m_VfgTempScriptPath.isEmpty()) {
            QFile::remove(m_VfgTempScriptPath);
            m_VfgTempScriptPath.clear();
        }
        m_VfgInstalling = false;
        emit vfgStateChanged();
    });

    QStringList args;
    args << QStringLiteral("-NoProfile")
         << QStringLiteral("-NonInteractive")
         << QStringLiteral("-ExecutionPolicy") << QStringLiteral("Bypass")
         << QStringLiteral("-WindowStyle") << QStringLiteral("Hidden")
         << QStringLiteral("-File") << m_VfgTempScriptPath;
    m_VfgInstallProcess->start(QStringLiteral("powershell.exe"), args);
    return true;
#else
    return false;
#endif
}

bool SystemProperties::isLosslessScalingInstalled()
{
    return !LosslessScaling::installedExe().isEmpty();
}

bool SystemProperties::startLosslessScaling()
{
    return LosslessScaling::isRunning() || LosslessScaling::launch();
}

bool SystemProperties::openLosslessScalingStore()
{
#ifdef Q_OS_WIN32
    QSettings steam("HKEY_CURRENT_USER\\Software\\Valve\\Steam", QSettings::NativeFormat);
    if (!steam.value("SteamExe").toString().isEmpty()) {
        return QDesktopServices::openUrl(QUrl(QString("steam://store/") + LosslessScaling::k_SteamAppId));
    }
#endif
    return QDesktopServices::openUrl(QUrl(QString("https://store.steampowered.com/app/") + LosslessScaling::k_SteamAppId + "/"));
}

void SystemProperties::updateDecoderProperties(bool hasHardwareAcceleration, bool rendererAlwaysFullScreen, QSize maximumResolution, bool supportsHdr)
{
    SDL_assert(testWindow);

    if (hasHardwareAcceleration != this->hasHardwareAcceleration) {
        this->hasHardwareAcceleration = hasHardwareAcceleration;
        emit hasHardwareAccelerationChanged();
    }

    if (rendererAlwaysFullScreen != this->rendererAlwaysFullScreen) {
        this->rendererAlwaysFullScreen = rendererAlwaysFullScreen;
        emit rendererAlwaysFullScreenChanged();
    }

    if (maximumResolution != this->maximumResolution) {
        this->maximumResolution = maximumResolution;
        emit maximumResolutionChanged();
    }

    if (supportsHdr != this->supportsHdr) {
        this->supportsHdr = supportsHdr;
        emit supportsHdrChanged();
    }

    SDL_DestroyWindow(testWindow);
    testWindow = nullptr;
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
}

QRect SystemProperties::getNativeResolution(int displayIndex)
{
    // Returns default constructed QRect if out of bounds
    return monitorNativeResolutions.value(displayIndex);
}

QRect SystemProperties::getSafeAreaResolution(int displayIndex)
{
    // Returns default constructed QRect if out of bounds
    return monitorSafeAreaResolutions.value(displayIndex);
}

int SystemProperties::getRefreshRate(int displayIndex)
{
    // Returns 0 if out of bounds
    return monitorRefreshRates.value(displayIndex);
}

bool SystemProperties::isOnBattery()
{
    int secondsLeft, percentLeft;
    return SDL_GetPowerInfo(&secondsLeft, &percentLeft) == SDL_POWERSTATE_ON_BATTERY;
}

int SystemProperties::getDisplayIndexForOrigin(int virtualX, int virtualY)
{
    // Returns -1 if no display starts at these virtual desktop coordinates
    return monitorOrigins.indexOf(QPoint(virtualX, virtualY));
}

void SystemProperties::startAsyncLoad()
{
    if (systemPropertyQueryThread) {
        // Already started/completed
        return;
    }

    // This isn't actually asynchronous (due to the need to synchronize with
    // SdlGamepadKeyNavigation), but we don't query it in the constructor
    // because it's expensive.
    unmappedGamepads = SdlInputHandler::getUnmappedGamepads();
    if (!unmappedGamepads.isEmpty()) {
        emit unmappedGamepadsChanged();
    }

    // We initialize the video subsystem and test window on the main thread
    // because some platforms (macOS) do not support window creation on
    // non-main threads.
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_InitSubSystem(SDL_INIT_VIDEO) failed: %s",
                     SDL_GetError());
        return;
    }

    testWindow = StreamUtils::createTestWindow();
    if (!testWindow) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Failed to create window for hardware decode test: %s",
                     SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return;
    }

    // Update display related attributes (max FPS, native resolution, etc).
    //
    // NB: SDL3 will forcefully refresh displays when a window is created,
    // so we place this after the window creation to ensure we don't pay
    // the penalty for mode enumeration twice.
    refreshDisplays();

    systemPropertyQueryThread = new SystemPropertyQueryThread(this);
    systemPropertyQueryThread->start();
}

void SystemProperties::waitForAsyncLoad()
{
    if (systemPropertyQueryThread) {
        systemPropertyQueryThread->wait();
    }
}

void SystemProperties::refreshDisplays()
{
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_InitSubSystem(SDL_INIT_VIDEO) failed: %s",
                     SDL_GetError());
        return;
    }

    monitorNativeResolutions.clear();
    monitorSafeAreaResolutions.clear();
    monitorRefreshRates.clear();
    monitorOrigins.clear();

    SDL_DisplayMode bestMode;
    for (int displayIndex = 0; displayIndex < SDL_GetNumVideoDisplays(); displayIndex++) {
        SDL_DisplayMode desktopMode;
        SDL_Rect safeArea;

        if (StreamUtils::getNativeDesktopMode(displayIndex, &desktopMode, &safeArea)) {
            if (desktopMode.w > 8192 || desktopMode.h > 8192) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Skipping resolution over 8K: %dx%d",
                            desktopMode.w, desktopMode.h);
                continue;
            }

            // getNativeDesktopMode() can succeed with a zeroed mode on macOS if no
            // display mode is flagged as native. The QML consumers treat an empty
            // entry as the end of the list, so skip it.
            if (safeArea.w == 0 || safeArea.h == 0) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Skipping display %d with no native mode",
                            displayIndex);
                continue;
            }

            // Keep these lists compact and appended to in lockstep, because their QML
            // consumers iterate until the first empty entry and index all of them with
            // the same value. Inserting by SDL display index is invalid if an earlier
            // display was skipped (for example, a >8K virtual display).
            monitorNativeResolutions.append(QRect(0, 0, desktopMode.w, desktopMode.h));
            monitorSafeAreaResolutions.append(QRect(0, 0, safeArea.w, safeArea.h));

            // Start at desktop mode and work our way up
            bestMode = desktopMode;
            int numDisplayModes = SDL_GetNumDisplayModes(displayIndex);
            for (int i = 0; i < numDisplayModes; i++) {
                SDL_DisplayMode mode;
                if (SDL_GetDisplayMode(displayIndex, i, &mode) == 0) {
                    if (mode.w == desktopMode.w && mode.h == desktopMode.h) {
                        if (mode.refresh_rate > bestMode.refresh_rate) {
                            bestMode = mode;
                        }
                    }
                }
            }

            monitorRefreshRates.append(StreamUtils::normalizeRefreshRate(bestMode.refresh_rate));

            // Remember where this display lives on the virtual desktop, so we can
            // match it against the display that the Qt UI is currently on.
            SDL_Rect displayBounds;
            if (SDL_GetDisplayBounds(displayIndex, &displayBounds) == 0) {
                monitorOrigins.append(QPoint(displayBounds.x, displayBounds.y));
            }
            else {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "SDL_GetDisplayBounds(%d) failed: %s",
                            displayIndex, SDL_GetError());
                monitorOrigins.append(QPoint(INT_MIN, INT_MIN));
            }
        }
    }

    SDL_QuitSubSystem(SDL_INIT_VIDEO);
}
