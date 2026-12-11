#pragma once

#include <QMap>
#include <QSemaphore>
#include <atomic>
#include <QQuickWindow>

#include <Limelight.h>
#include <opus_multistream.h>
#include "settings/streamingpreferences.h"
#include "streaming/networkinfo.h"
#include "input/input.h"
#include "video/decoder.h"
#include "audio/renderers/renderer.h"
#include "video/overlaymanager.h"
#include "ingamemenu.h"
#include "streamhealth.h"

class SupportedVideoFormatList : public QList<int>
{
public:
    operator int() const
    {
        int value = 0;

        for (const int v : *this) {
            value |= v;
        }

        return value;
    }

    void
    removeByMask(int mask)
    {
        int i = 0;
        while (i < this->length()) {
            if (this->value(i) & mask) {
                this->removeAt(i);
            }
            else {
                i++;
            }
        }
    }

    void
    deprioritizeByMask(int mask)
    {
        QList<int> deprioritizedList;

        int i = 0;
        while (i < this->length()) {
            if (this->value(i) & mask) {
                deprioritizedList.append(this->takeAt(i));
            }
            else {
                i++;
            }
        }

        this->append(std::move(deprioritizedList));
    }

    int maskByServerCodecModes(int serverCodecModes)
    {
        int mask = 0;

        const QMap<int, int> mapping = {
            {SCM_H264, VIDEO_FORMAT_H264},
            {SCM_H264_HIGH8_444, VIDEO_FORMAT_H264_HIGH8_444},
            {SCM_HEVC, VIDEO_FORMAT_H265},
            {SCM_HEVC_MAIN10, VIDEO_FORMAT_H265_MAIN10},
            {SCM_HEVC_REXT8_444, VIDEO_FORMAT_H265_REXT8_444},
            {SCM_HEVC_REXT10_444, VIDEO_FORMAT_H265_REXT10_444},
            {SCM_AV1_MAIN8, VIDEO_FORMAT_AV1_MAIN8},
            {SCM_AV1_MAIN10, VIDEO_FORMAT_AV1_MAIN10},
            {SCM_AV1_HIGH8_444, VIDEO_FORMAT_AV1_HIGH8_444},
            {SCM_AV1_HIGH10_444, VIDEO_FORMAT_AV1_HIGH10_444},
        };

        for (QMap<int, int>::const_iterator it = mapping.cbegin(); it != mapping.cend(); ++it) {
            if (serverCodecModes & it.key()) {
                mask |= it.value();
                serverCodecModes &= ~it.key();
            }
        }

        // Make sure nobody forgets to update this for new SCM values
        SDL_assert(serverCodecModes == 0);

        int val = *this;
        return val & mask;
    }
};

class Session : public QObject
{
    Q_OBJECT

    friend class SdlInputHandler;
    friend class DeferredSessionCleanupTask;
    friend class AsyncConnectionStartThread;

public:
    explicit Session(NvComputer* computer, NvApp& app, StreamingPreferences *preferences = nullptr);
    virtual ~Session();

    Q_INVOKABLE bool initialize(QQuickWindow* qtWindow);
    Q_INVOKABLE void start();
    Q_INVOKABLE void interrupt();

    // True when the stream was running and ended because of the network,
    // so starting it again is likely to work
    Q_INVOKABLE bool isReconnectable() const { return m_Reconnectable; }

    bool isBatterySaverActive() const { return m_BatterySaverActive; }

    // For the in-game menu
    InGameMenu& getInGameMenu() { return m_InGameMenu; }
    QString getAppName() const { return m_App.name; }
    QString getComputerName() const { return m_Computer->name; }
    int getWindowPixelHeight();
    bool hasFrameInterpolation() const { return m_Preferences->frameInterpolation; }
    bool canToggleGamepadMouse() const { return m_Preferences->gamepadMouse; }
    bool isGamepadMouseActive() const { return m_MouseEmulationRefCount > 0; }
    void toggleGamepadMouse();

    // The frame doubler can be paused from the in-game menu, the renderer checks it each frame
    bool isFrameInterpolationPaused() const { return m_FrameInterpolationPaused; }
    void setFrameInterpolationPaused(bool paused) { m_FrameInterpolationPaused = paused; }
    bool isFrameInterpolationDuplicateTest() const { return m_FrameInterpolationDuplicateTest; }
    void setFrameInterpolationDuplicateTest(bool duplicate) { m_FrameInterpolationDuplicateTest = duplicate; }

    // Asks the renderer to save a few decoded frames, to study frame interpolation
    void requestFrameCapture() { m_FrameCaptureRequested = true; }
    bool takeFrameCaptureRequest() { return m_FrameCaptureRequested.exchange(false); }
    Q_PROPERTY(QStringList launchWarnings MEMBER m_LaunchWarnings NOTIFY launchWarningsChanged);

    static
    void getDecoderInfo(SDL_Window* window,
                        bool& isHardwareAccelerated, bool& isFullScreenOnly,
                        bool& isHdrSupported, QSize& maxResolution);

    static Session* get()
    {
        return s_ActiveSession;
    }

    Overlay::OverlayManager& getOverlayManager()
    {
        return m_OverlayManager;
    }

    StreamHealthMonitor* getStreamHealthMonitor()
    {
        return m_StreamHealthMonitor;
    }

    void flushWindowEvents();

    void setShouldExit(bool quitHostApp = false);

    // KaneMode: quit the app on the host when this session ends (Ctrl+Alt+Shift+Q)
    void setQuitHostApp();

signals:
    void stageStarting(QString stage);

    void stageFailed(QString stage, int errorCode, QString failingPorts);

    void connectionStarted();

    void displayLaunchError(QString text);

    void quitStarting();

    void sessionFinished(int portTestResult);

    // Emitted after sessionFinished() when the session is ready to be destroyed
    void readyForDeletion();

    void launchWarningsChanged();

private:
    void exec();

    bool startConnectionAsync();

    int predictNegotiatedVideoFormat();

    bool validateLaunch(SDL_Window* testWindow);

    void emitLaunchWarning(QString text);

    bool populateDecoderProperties(SDL_Window* window);

    void snapshotPresentationSettings(SDL_Window* window);

    IAudioRenderer* createAudioRenderer(const POPUS_MULTISTREAM_CONFIGURATION opusConfig);

    bool initializeAudioRenderer();

    bool testAudio(int audioConfiguration);

    int getAudioRendererCapabilities(int audioConfiguration);

    int getStreamDisplayIndex();

    void overrideStreamConfigForClientDisplay(SDL_Window* testWindow);

    void getWindowDimensions(int desiredWidth, int desiredHeight, bool onlyPixelPerfect,
                             int& x, int& y,
                             int& width, int& height);

    void toggleFullscreen();

    void notifyMouseEmulationMode(bool enabled);

    // The quit combo of the gamepad is being held (or was let go)
    void notifyQuitHold(bool held);

    void updateOptimalWindowDisplayMode();

    enum class DecoderAvailability {
        None,
        Software,
        Hardware
    };

    static
    DecoderAvailability getDecoderAvailability(SDL_Window* window,
                                               StreamingPreferences::VideoDecoderSelection vds,
                                               int videoFormat, int width, int height, int frameRate);

    static
    bool chooseDecoder(StreamingPreferences::VideoDecoderSelection vds,
                       StreamingPreferences::RendererSelection renderer,
                       SDL_Window* window, int videoFormat, int width, int height,
                       int frameRate, bool enableVsync, bool enableFramePacing,
                       bool testOnly, IVideoDecoder*& chosenDecoder,
                       bool enableVrr = false, int vrrDisplayRefreshHz = 0,
                       bool* effectiveVrr = nullptr,
                       bool autoFramePacing = false);

    static
    void clStageStarting(int stage);

    static
    void clStageFailed(int stage, int errorCode);

    static
    void clConnectionTerminated(int errorCode);

    static
    void clRumble(unsigned short controllerNumber, unsigned short lowFreqMotor, unsigned short highFreqMotor);

    static
    void clConnectionStatusUpdate(int connectionStatus);

    static
    void clSetHdrMode(bool enabled);

    static
    void clRumbleTriggers(uint16_t controllerNumber, uint16_t leftTrigger, uint16_t rightTrigger);

    static
    void clSetMotionEventState(uint16_t controllerNumber, uint8_t motionType, uint16_t reportRateHz);

    static
    void clSetControllerLED(uint16_t controllerNumber, uint8_t r, uint8_t g, uint8_t b);

    static
    void clSetAdaptiveTriggers(uint16_t controllerNumber, uint8_t eventFlags, uint8_t typeLeft, uint8_t typeRight, uint8_t *left, uint8_t *right);

    static
    int arInit(int audioConfiguration,
               const POPUS_MULTISTREAM_CONFIGURATION opusConfig,
               void* arContext, int arFlags);

    static
    void arCleanup();

    static
    void arDecodeAndPlaySample(char* sampleData, int sampleLength);

    static
    int drSetup(int videoFormat, int width, int height, int frameRate, void*, int);

    static
    void drCleanup();

    static
    int drSubmitDecodeUnit(PDECODE_UNIT du);

    // VRR qualification is decided once at session start. The refresh rate is
    // baked into the renderer's immutable presentation mode, so it must not be
    // re-derived from a mutable settings object mid-stream.
    struct PresentationSettings {
        bool enableVrr = false;
        int refreshRate = 0;
    };

    StreamingPreferences* m_Preferences;
    PresentationSettings m_PresentationSettings;
    bool m_IsFullScreen;
    SupportedVideoFormatList m_SupportedVideoFormats; // Sorted in order of descending priority
    STREAM_CONFIGURATION m_StreamConfig;
    DECODER_RENDERER_CALLBACKS m_VideoCallbacks;
    AUDIO_RENDERER_CALLBACKS m_AudioCallbacks;
    NvComputer* m_Computer;
    NvApp m_App;
    SDL_Window* m_Window;
    IVideoDecoder* m_VideoDecoder;
    SDL_mutex* m_DecoderLock;
    bool m_AudioMuted;
    Uint32 m_FullScreenFlag;
    QQuickWindow* m_QtWindow;
    bool m_UnexpectedTermination;
    SdlInputHandler* m_InputHandler;
    int m_MouseEmulationRefCount;
    int m_FlushingWindowEventsRef;
    QStringList m_LaunchWarnings;
    bool m_ShouldExit;
    bool m_QuitHostApp;

    bool m_AsyncConnectionSuccess;
    int m_PortTestResults;

    int m_ActiveVideoFormat;
    int m_ActiveVideoWidth;
    int m_ActiveVideoHeight;
    int m_ActiveVideoFrameRate;

    OpusMSDecoder* m_OpusDecoder;
    IAudioRenderer* m_AudioRenderer;
    OPUS_MULTISTREAM_CONFIGURATION m_ActiveAudioConfig;
    OPUS_MULTISTREAM_CONFIGURATION m_OriginalAudioConfig;
    int m_AudioSampleCount;
    Uint32 m_DropAudioEndTime;

    // Lossless Scaling is turned on a few seconds into the stream, once its
    // window is in front (see startLosslessScaling())
    bool m_UseLosslessScaling = false;
    SDL_TimerID m_LosslessScalingTimer = 0;
    int m_LosslessScalingAttempts = 0;
    // Its hotkey is pressed on the stream window: the keys aren't sent to the host
    Uint32 m_IgnoreKeysUntil = 0;
    void scheduleLosslessScaling(Uint32 delayMs);
    void startLosslessScaling();

    Overlay::OverlayManager m_OverlayManager;

    StreamHealthMonitor* m_StreamHealthMonitor;
    bool m_StreamStarted;
    bool m_Reconnectable;
    bool m_BatterySaverActive;
    // KaneMode: network this device is on, what it is expected to carry (0: no estimate)
    // and the picture chosen for it ("" when the picture was left alone)
    NetworkInfo m_Network;
    int m_NetworkBudgetKbps;
    QString m_LoweredMode;
    std::atomic<bool> m_FrameCaptureRequested { false };
    std::atomic<bool> m_FrameInterpolationPaused { false };
    std::atomic<bool> m_FrameInterpolationDuplicateTest { false };
    InGameMenu m_InGameMenu;

    static CONNECTION_LISTENER_CALLBACKS k_ConnCallbacks;
    static Session* s_ActiveSession;
    static QSemaphore s_ActiveSessionSemaphore;

    // Decoder resolution limit recorded by getDecoderInfo(). Empty if the
    // decoder reported no limit. The probed flag distinguishes that from
    // getDecoderInfo() never having run, which is the case when streaming
    // from the command line.
    static QSize s_DecoderMaxResolution;
    static bool s_DecoderMaxResolutionProbed;
};
