#pragma once

#include <QObject>
#include <QQmlEngine>
#include <QStringList>
#include <QVariantMap>
#include <QJsonObject>

#include "vrrtimingoptions.h"

class QSettings;

class StreamingPreferences : public QObject
{
    Q_OBJECT

public:
    static StreamingPreferences* get(QQmlEngine *qmlEngine = nullptr);

    Q_INVOKABLE static int
    getDefaultBitrate(int width, int height, int fps, bool yuv444,
                      int videoCodecConfig, bool hdr);

    Q_INVOKABLE void save();
    Q_INVOKABLE static bool isPyroWaveAvailable();

    Q_PROPERTY(QString activeProfileId READ activeProfileId NOTIFY activeProfileChanged)
    Q_PROPERTY(QString activeProfileName READ activeProfileName NOTIFY activeProfileChanged)
    Q_PROPERTY(QStringList profileIds READ profileIds NOTIFY profilesChanged)
    Q_PROPERTY(QStringList profileNames READ profileNames NOTIFY profilesChanged)
    Q_PROPERTY(QString lastProfileError READ lastProfileError NOTIFY lastProfileErrorChanged)
    Q_PROPERTY(bool applyingProfile READ applyingProfile NOTIFY applyingProfileChanged)

    QString activeProfileId() const { return m_ActiveProfileId; }
    QString activeProfileName() const { return m_ActiveProfileName; }
    QStringList profileIds() const { return m_ProfileIds; }
    QStringList profileNames() const { return m_ProfileNames; }
    QString lastProfileError() const { return m_LastProfileError; }
    bool applyingProfile() const { return m_ApplyingProfile; }

    Q_INVOKABLE bool createProfile(const QString& name);
    Q_INVOKABLE bool duplicateProfile(const QString& sourceProfileId, const QString& name);
    Q_INVOKABLE bool renameProfile(const QString& profileId, const QString& name);
    Q_INVOKABLE bool deleteProfile(const QString& profileId);
    Q_INVOKABLE bool activateProfile(const QString& profileId);

    void reload();
    // Versioned local integration contract; all writes use the same profile model as QML.
    QJsonObject integrationSnapshot() const;
    QJsonObject integrationRequest(const QJsonObject& request);

    enum AudioConfig
    {
        AC_STEREO,
        AC_51_SURROUND,
        AC_71_SURROUND
    };
    Q_ENUM(AudioConfig)

    // Values match moonlight-common-c's AUDIO_QUALITY_*. Pyroshine hosts raise
    // the Opus bitrate; High and Maximum also request high-quality surround.
    enum AudioQuality
    {
        AQ_HOST_DEFAULT,
        AQ_STANDARD,
        AQ_HIGH,
        AQ_MAXIMUM
    };
    Q_ENUM(AudioQuality)

    // Echo cancellation for the microphone sent to the host. Automatic uses
    // the system's echo canceller where one is available.
    enum MicEchoCancel
    {
        MEC_AUTO,
        MEC_ON,
        MEC_OFF
    };
    Q_ENUM(MicEchoCancel)

    enum VideoCodecConfig
    {
        VCC_AUTO,
        VCC_FORCE_H264,
        VCC_FORCE_HEVC,
        VCC_FORCE_HEVC_HDR_DEPRECATED, // Kept for backwards compatibility
        VCC_FORCE_AV1,
        VCC_FORCE_PYROWAVE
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
        LANG_AUTO,
        LANG_EN,
        LANG_FR,
        LANG_ZH_CN,
        LANG_DE,
        LANG_NB_NO,
        LANG_RU,
        LANG_ES,
        LANG_JA,
        LANG_VI,
        LANG_TH,
        LANG_KO,
        LANG_HU,
        LANG_NL,
        LANG_SV,
        LANG_TR,
        LANG_UK,
        LANG_ZH_TW,
        LANG_PT,
        LANG_PT_BR,
        LANG_EL,
        LANG_IT,
        LANG_HI,
        LANG_PL,
        LANG_CS,
        LANG_HE,
        LANG_CKB,
        LANG_LT,
        LANG_ET,
        LANG_BG,
        LANG_EO,
        LANG_TA,
    };
    Q_ENUM(Language);

    enum CaptureSysKeysMode
    {
        CSK_OFF,
        CSK_FULLSCREEN,
        CSK_ALWAYS,
    };
    Q_ENUM(CaptureSysKeysMode);

    Q_PROPERTY(int width MEMBER width NOTIFY displayModeChanged)
    Q_PROPERTY(int height MEMBER height NOTIFY displayModeChanged)
    Q_PROPERTY(int fps MEMBER fps NOTIFY displayModeChanged)
    Q_PROPERTY(int bitrateKbps MEMBER bitrateKbps NOTIFY bitrateChanged)
    Q_PROPERTY(int packetSize MEMBER packetSize NOTIFY packetSizeChanged)
    Q_PROPERTY(bool unlockBitrate MEMBER unlockBitrate NOTIFY unlockBitrateChanged)
    Q_PROPERTY(bool autoAdjustBitrate MEMBER autoAdjustBitrate NOTIFY autoAdjustBitrateChanged)
    Q_PROPERTY(bool enableVsync MEMBER enableVsync NOTIFY enableVsyncChanged)
    Q_PROPERTY(bool gameOptimizations MEMBER gameOptimizations NOTIFY gameOptimizationsChanged)
    Q_PROPERTY(bool playAudioOnHost MEMBER playAudioOnHost NOTIFY playAudioOnHostChanged)
    Q_PROPERTY(bool multiController MEMBER multiController NOTIFY multiControllerChanged)
    Q_PROPERTY(bool enableMdns MEMBER enableMdns NOTIFY enableMdnsChanged)
    Q_PROPERTY(bool quitAppAfter MEMBER quitAppAfter NOTIFY quitAppAfterChanged)
    Q_PROPERTY(bool absoluteMouseMode MEMBER absoluteMouseMode NOTIFY absoluteMouseModeChanged)
    Q_PROPERTY(bool absoluteTouchMode MEMBER absoluteTouchMode NOTIFY absoluteTouchModeChanged)
    Q_PROPERTY(bool framePacing MEMBER framePacing NOTIFY framePacingChanged)
    // Frame generation through an optional plugin in the Windows Vulkan
    // renderer; a multiplier of 1 disables it
    Q_PROPERTY(int frameGenMultiplier MEMBER frameGenMultiplier NOTIFY frameGenerationChanged)
    Q_PROPERTY(int frameGenFlowScale MEMBER frameGenFlowScale NOTIFY frameGenerationChanged)
    Q_PROPERTY(bool frameGenPerformance MEMBER frameGenPerformance NOTIFY frameGenerationChanged)
    Q_PROPERTY(bool connectionWarnings MEMBER connectionWarnings NOTIFY connectionWarningsChanged)
    Q_PROPERTY(bool configurationWarnings MEMBER configurationWarnings NOTIFY configurationWarningsChanged)
    Q_PROPERTY(bool richPresence MEMBER richPresence NOTIFY richPresenceChanged)
    Q_PROPERTY(bool gamepadMouse MEMBER gamepadMouse NOTIFY gamepadMouseChanged)
    Q_PROPERTY(bool detectNetworkBlocking MEMBER detectNetworkBlocking NOTIFY detectNetworkBlockingChanged)
    Q_PROPERTY(bool showPerformanceOverlay MEMBER showPerformanceOverlay NOTIFY showPerformanceOverlayChanged)
    Q_PROPERTY(AudioConfig audioConfig MEMBER audioConfig NOTIFY audioConfigChanged)
    Q_PROPERTY(AudioQuality audioQuality MEMBER audioQuality NOTIFY audioQualityChanged)
    Q_PROPERTY(bool enableMicrophone MEMBER enableMicrophone NOTIFY enableMicrophoneChanged)
    Q_PROPERTY(MicEchoCancel micEchoCancel MEMBER micEchoCancel NOTIFY micEchoCancelChanged)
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
    Q_PROPERTY(bool benqGr10VrrRestart MEMBER benqGr10VrrRestart NOTIFY benqGr10VrrRestartChanged)
    Q_PROPERTY(CaptureSysKeysMode captureSysKeysMode MEMBER captureSysKeysMode NOTIFY captureSysKeysModeChanged)
    Q_PROPERTY(Language language MEMBER language NOTIFY languageChanged);
    Q_PROPERTY(bool enableVrr MEMBER enableVrr NOTIFY enableVrrChanged)
    Q_PROPERTY(int vrrLatencyMode MEMBER vrrLatencyMode NOTIFY vrrLatencyModeChanged)
    Q_PROPERTY(int vrrBufferPerMille READ vrrBufferPerMille WRITE setVrrBufferPerMille NOTIFY vrrTimingChanged)
    Q_PROPERTY(int vrrTargetHundredths READ vrrTargetHundredths WRITE setVrrTargetHundredths NOTIFY vrrTimingChanged)
    Q_PROPERTY(int vrrHistorySeconds READ vrrHistorySeconds WRITE setVrrHistorySeconds NOTIFY vrrTimingChanged)
    Q_PROPERTY(int vrrToleranceUs READ vrrToleranceUs WRITE setVrrToleranceUs NOTIFY vrrTimingChanged)
    Q_PROPERTY(bool vrrTimingCustomized READ vrrTimingCustomized NOTIFY vrrTimingChanged)
    Q_PROPERTY(bool smoothVrrFrameTiming MEMBER smoothVrrFrameTiming NOTIFY smoothVrrFrameTimingChanged)
    Q_PROPERTY(bool fixedRefreshPacing MEMBER fixedRefreshPacing NOTIFY fixedRefreshPacingChanged)

    Q_INVOKABLE bool retranslate();

    // VRR timing modes; the IDs are persisted.
    enum VrrLatencyMode
    {
        VLM_SMOOTHEST = 0,
        VLM_BALANCED = 1,
        VLM_LOWEST_LATENCY = 2,
    };
    Q_ENUM(VrrLatencyMode)

    // Select a timing mode and its preset values.
    Q_INVOKABLE void applyVrrPreset(int mode);
    // Calculated VRR stream rates for a refresh rate (see VrrRatePolicy).
    Q_INVOKABLE static int vrrRateForRefresh(int refreshHz);
    Q_INVOKABLE static int lowLatencyVrrRateForRefresh(int refreshHz);

    int vrrBufferPerMille() const { return m_VrrTimingOptions.bufferPerMille; }
    int vrrTargetHundredths() const { return m_VrrTimingOptions.targetHundredths; }
    int vrrHistorySeconds() const { return m_VrrTimingOptions.historySeconds; }
    int vrrToleranceUs() const { return m_VrrTimingOptions.toleranceUs; }
    bool vrrTimingCustomized() const;
    void setVrrBufferPerMille(int value);
    void setVrrTargetHundredths(int value);
    void setVrrHistorySeconds(int value);
    void setVrrToleranceUs(int value);
    VrrTimingOptions vrrTimingOptions() const { return m_VrrTimingOptions; }

    // Directly accessible members for preferences
    int width;
    int height;
    int fps;
    int bitrateKbps;
    bool unlockBitrate;
    bool autoAdjustBitrate;
    bool enableVsync;
    bool gameOptimizations;
    bool playAudioOnHost;
    bool multiController;
    bool enableMdns;
    bool quitAppAfter;
    bool absoluteMouseMode;
    bool absoluteTouchMode;
    bool framePacing;
    int frameGenMultiplier;
    int frameGenFlowScale;
    bool frameGenPerformance;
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
    bool benqGr10VrrRestart;
    int packetSize;
    AudioConfig audioConfig;
    AudioQuality audioQuality;
    bool enableMicrophone;
    MicEchoCancel micEchoCancel;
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
    // Present on a variable-refresh display with adaptive frame pacing.
    // Toggling VRR never rewrites the saved FPS.
    bool enableVrr;
    int vrrLatencyMode;
    // "Reduce judder": regularize uneven host frame timing.
    bool smoothVrrFrameTiming;
    // Pace V-Sync frames onto the display refresh grid learned from display
    // feedback when VRR is not in use (Linux Vulkan renderer).
    bool fixedRefreshPacing;

signals:
    void displayModeChanged();
    void bitrateChanged();
    void packetSizeChanged();
    void unlockBitrateChanged();
    void autoAdjustBitrateChanged();
    void enableVsyncChanged();
    void gameOptimizationsChanged();
    void playAudioOnHostChanged();
    void multiControllerChanged();
    void unsupportedFpsChanged();
    void enableMdnsChanged();
    void quitAppAfterChanged();
    void absoluteMouseModeChanged();
    void absoluteTouchModeChanged();
    void audioConfigChanged();
    void audioQualityChanged();
    void enableMicrophoneChanged();
    void micEchoCancelChanged();
    void videoCodecConfigChanged();
    void enableHdrChanged();
    void enableYUV444Changed();
    void videoDecoderSelectionChanged();
    void uiDisplayModeChanged();
    void windowModeChanged();
    void framePacingChanged();
    void frameGenerationChanged();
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
    void benqGr10VrrRestartChanged();
    void languageChanged();
    void rendererSelectionChanged();
    void enableVrrChanged();
    void vrrLatencyModeChanged();
    void vrrTimingChanged();
    void smoothVrrFrameTimingChanged();
    void fixedRefreshPacingChanged();
    void profilesChanged();
    void activeProfileChanged();
    void profileLoaded();
    void lastProfileErrorChanged();
    void applyingProfileChanged();

private:
    explicit StreamingPreferences(QQmlEngine *qmlEngine);

    QString getSuffixFromLanguage(Language lang);
    void initializeRecommendedFullScreenMode();
    void loadLegacySettings(QSettings& settings);
    void saveGlobalSettings(QSettings& settings) const;
    QVariantMap profileSettings() const;
    QVariantMap defaultProfileSettings() const;
    QVariantMap readProfileSettings(QSettings& settings, const QString& profileId) const;
    void applyProfileSettings(const QVariantMap& values);
    void writeProfileSettings(QSettings& settings, const QString& profileId,
                              const QVariantMap& values) const;
    void saveActiveProfile(QSettings& settings) const;
    bool loadProfile(QSettings& settings, const QString& profileId, bool notify);
    void initializeProfiles(QSettings& settings);
    void refreshProfiles(QSettings& settings);
    void emitProfileSettingChanges(const QVariantMap& oldValues,
                                   const QVariantMap& newValues);
    bool validateProfileName(const QString& name, const QString& excludingId = QString());
    bool profileExists(QSettings& settings, const QString& profileId) const;
    void setProfileError(const QString& error);

    QQmlEngine* m_QmlEngine;
    VrrTimingOptions m_VrrTimingOptions = VrrTimingOptions::preset(VLM_BALANCED);
    QString m_ActiveProfileId;
    QString m_ActiveProfileName;
    QStringList m_ProfileIds;
    QStringList m_ProfileNames;
    QString m_LastProfileError;
    bool m_ApplyingProfile = false;
};
