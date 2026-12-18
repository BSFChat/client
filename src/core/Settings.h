#pragma once

#include <QHash>
#include <QObject>
#include <QSet>
#include <QSettings>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include "core/ServerSecrets.h"

class QMediaDevices;

class Settings : public QObject {
    Q_OBJECT
    Q_PROPERTY(int fontSize READ fontSize WRITE setFontSize NOTIFY fontSizeChanged)
    Q_PROPERTY(QString theme READ theme WRITE setTheme NOTIFY themeChanged)
    // Accent color as a "#rrggbb" string. Used for highlights, active
    // channel chips, focused controls, and (in accessibility mode) panel
    // borders. Theme.qml consumes this via the AppSettings QML singleton.
    Q_PROPERTY(QString accent READ accent WRITE setAccent NOTIFY accentChanged)
    // Hue int driving the Designer-kit accent palette — one of 180 (cyan),
    // 260 (violet), 320 (magenta), 30 (amber). Theme.qml binds to this
    // directly; the legacy `accent` hex is kept for accessibility-border
    // tinting but the swatches write the hue.
    Q_PROPERTY(int accentHue READ accentHue WRITE setAccentHue NOTIFY accentHueChanged)
    // Accessibility mode draws strong, high-contrast borders between the
    // server sidebar / channel list / message view / member list so panel
    // boundaries are obvious to low-vision users.
    Q_PROPERTY(bool accessibilityMode READ accessibilityMode WRITE setAccessibilityMode NOTIFY accessibilityModeChanged)
    Q_PROPERTY(bool verboseVoiceLogging READ verboseVoiceLogging WRITE setVerboseVoiceLogging NOTIFY verboseVoiceLoggingChanged)
    Q_PROPERTY(bool showVideoDiagnostics READ showVideoDiagnostics WRITE setShowVideoDiagnostics NOTIFY showVideoDiagnosticsChanged)
    // Layout density — one of "standard" / "compact" / "focus". Matches the
    // three branches in Theme.layout (see qml/theme/Theme.qml). Compact
    // narrows sidebars & shrinks participant tiles; focus hides chat +
    // member list. Stored as a string so Theme.variant can bind directly.
    Q_PROPERTY(QString layoutVariant READ layoutVariant WRITE setLayoutVariant NOTIFY layoutVariantChanged)
    // Audio: preferred input/output device description strings (human-readable
    // names from QMediaDevices). Empty == system default.
    //
    // Volumes are percentages, 0..200, 100 = unchanged; square-law taper,
    // so 200 = +12 dB. They are APPLIED (they were not before 2026-09-21)
    // through AudioGainSettings — see core/AudioVolume.h for the taper and
    // the one-time reset of values stored while the sliders did nothing.
    // autoGainControl switches the capture AGC (voice/VoiceGain.h); it has
    // no effect on Android, where the OS's own voice processing is used.
    Q_PROPERTY(QString audioInputDevice READ audioInputDevice WRITE setAudioInputDevice NOTIFY audioInputDeviceChanged)
    Q_PROPERTY(QString audioOutputDevice READ audioOutputDevice WRITE setAudioOutputDevice NOTIFY audioOutputDeviceChanged)
    Q_PROPERTY(int inputVolume READ inputVolume WRITE setInputVolume NOTIFY inputVolumeChanged)
    Q_PROPERTY(int outputVolume READ outputVolume WRITE setOutputVolume NOTIFY outputVolumeChanged)
    Q_PROPERTY(bool autoGainControl READ autoGainControl WRITE setAutoGainControl NOTIFY autoGainControlChanged)
    // Echo cancellation, noise suppression and gain control applied by
    // the OS instead of by us — macOS and iOS only, where it means the
    // voice pipeline opens a kAudioUnitSubType_VoiceProcessingIO audio
    // unit rather than QAudioSource/QAudioSink. On for new installs,
    // because speakerphone echo is the worst audible defect this client
    // has; off is for someone on a good microphone who would rather have
    // their own signal untouched, and for getting back to the path that
    // shipped before if the new one misbehaves. Read at voice join, so a
    // change takes effect on the next one — same rule as the device
    // selection above.
    Q_PROPERTY(bool voiceProcessing READ voiceProcessing WRITE setVoiceProcessing NOTIFY voiceProcessingChanged)
    // True on the platforms where the switch above does anything.
    Q_PROPERTY(bool voiceProcessingAvailable READ voiceProcessingAvailable CONSTANT)
    // Whether joining voice may turn other apps' audio down. Only the
    // macOS VoiceProcessingIO path ducks, and it does by default; off
    // (the default here) asks it for the minimum. Read at voice join.
    Q_PROPERTY(bool duckOtherAudio READ duckOtherAudio WRITE setDuckOtherAudio NOTIFY duckOtherAudioChanged)
    // True where the switch above does anything: macOS with VPIO built in.
    Q_PROPERTY(bool duckOtherAudioAvailable READ duckOtherAudioAvailable CONSTANT)
    // Notifications (placeholder — not yet routed through the OS; setting
    // persists so the UI keeps the user's choice across restarts.)
    Q_PROPERTY(bool notificationsEnabled READ notificationsEnabled WRITE setNotificationsEnabled NOTIFY notificationsEnabledChanged)
    Q_PROPERTY(bool notificationSound READ notificationSound WRITE setNotificationSound NOTIFY notificationSoundChanged)
    // Mobile push (docs/push-notifications.md). pushAvailable: this build
    // carries FCM (Android) or APNs (iOS). pushShowNames: ask servers for the
    // "names" payload tier — sender and room names then travel through
    // Google/Apple; off (the default) they only learn that something arrived.
    // pushGatewayUrl: the Matrix push gateway pushers point at.
    // backgroundConnection (Android): keep the persistent dataSync foreground
    // service instead of push. Defaults to on only when push is not built in.
    Q_PROPERTY(bool pushAvailable READ pushAvailable CONSTANT)
    Q_PROPERTY(bool pushShowNames READ pushShowNames WRITE setPushShowNames NOTIFY pushShowNamesChanged)
    Q_PROPERTY(QString pushGatewayUrl READ pushGatewayUrl WRITE setPushGatewayUrl NOTIFY pushGatewayUrlChanged)
    Q_PROPERTY(QString defaultPushGatewayUrl READ defaultPushGatewayUrl CONSTANT)
    Q_PROPERTY(bool backgroundConnection READ backgroundConnection WRITE setBackgroundConnection NOTIFY backgroundConnectionChanged)
    // Whether the right-hand member list is expanded. Also toggleable via
    // the chat-header users button and the Ctrl+M shortcut.
    Q_PROPERTY(bool showMemberList READ showMemberList WRITE setShowMemberList NOTIFY showMemberListChanged)
    // "Show link previews". Previews are fetched by the homeserver
    // (preview_url), never by this app; off means no preview request is made
    // at all — see net/LinkPreviewCache.h.
    Q_PROPERTY(bool showLinkPreviews READ showLinkPreviews WRITE setShowLinkPreviews NOTIFY showLinkPreviewsChanged)
    // Persisted window geometry. Negative values == "use default" (first
    // run, or the saved position was off-screen / on a detached monitor).
    // We save each field independently so a partial restore still works if
    // QSettings was hand-edited.
    Q_PROPERTY(int windowX READ windowX WRITE setWindowX NOTIFY windowXChanged)
    Q_PROPERTY(int windowY READ windowY WRITE setWindowY NOTIFY windowYChanged)
    Q_PROPERTY(int windowWidth READ windowWidth WRITE setWindowWidth NOTIFY windowWidthChanged)
    Q_PROPERTY(int windowHeight READ windowHeight WRITE setWindowHeight NOTIFY windowHeightChanged)
    Q_PROPERTY(int windowVisibility READ windowVisibility WRITE setWindowVisibility NOTIFY windowVisibilityChanged)
    // List of {description, id} maps for audio devices; populated live from
    // QMediaDevices. The id isn't persistent across reboots on every OS, so
    // selection is stored by description and resolved on startup.
    // NOTIFY, not CONSTANT: the lists are enumerated fresh on every read, so
    // a headset plugged in after startup does show up — but with CONSTANT no
    // binding ever re-read them, so the combo boxes were frozen at the set of
    // devices present when the dialog first loaded.
    //
    // audioDevicesChanged is now driven by a live QMediaDevices hot-plug
    // subscription owned by the constructor, not only by the dialog's
    // onAboutToShow. Re-enumerating on open was still one open too late for
    // the case that prompted this: a Bluetooth headset that connects WHILE
    // the dialog is open — which is exactly what a user who cannot find
    // their AirPods in the list does next.
    //
    // The first entry of each list is the "follow the system default"
    // choice: stored as an empty string, flagged with systemDefault:true,
    // and labelled with the device it currently resolves to ("System
    // default (Josh's AirPods Pro)"), so the list says which device that
    // actually is instead of leaving the user to guess.
    Q_PROPERTY(QVariantList audioInputDevices READ audioInputDevices NOTIFY audioDevicesChanged)
    Q_PROPERTY(QVariantList audioOutputDevices READ audioOutputDevices NOTIFY audioDevicesChanged)
    // The device the voice pipeline is ACTUALLY on right now, empty when
    // not in a call. Distinct from the preference above, which can be
    // "system default" or can name a device that has since gone away.
    // See core/AudioDeviceStatus.h.
    Q_PROPERTY(QString audioInputInUse READ audioInputInUse NOTIFY audioInUseChanged)
    Q_PROPERTY(QString audioOutputInUse READ audioOutputInUse NOTIFY audioInUseChanged)
    // The voice pipeline's devices are down for a reason outside the
    // user's control — a phone call, Siri, headphones unplugged, a media
    // services reset. The call is still up; only the audio is gone.
    // See core/AudioDeviceStatus.h and voice/DarwinVoiceLifecycle.h.
    Q_PROPERTY(bool voiceAudioSuspended READ voiceAudioSuspended NOTIFY voiceAudioStateChanged)
    Q_PROPERTY(bool voiceAudioNeedsResume READ voiceAudioNeedsResume NOTIFY voiceAudioStateChanged)
    Q_PROPERTY(QString voiceAudioReason READ voiceAudioReason NOTIFY voiceAudioStateChanged)

public:
    // Re-publish the device lists. Cheap (a QMediaDevices enumeration).
    //
    // Must stay under an access specifier that makes it public. It was
    // declared in the leading block above with the Q_PROPERTYs, which reads
    // as if it belongs with them but is `private` in a class, and moc only
    // exposes public invokables to QML — so ClientSettings.qml's
    // onAboutToShow died on "Property 'refreshAudioDevices' of object
    // Settings is not a function" and took the rest of the handler
    // (the combo-box resync) with it. tests/test_qml_hygiene.cpp now fails
    // the build if any Q_INVOKABLE drifts back under a non-public specifier.
    Q_INVOKABLE void refreshAudioDevices();

    // Persist a device choice from the combo boxes. The description is
    // the key, exactly as before — ids are not stable across reboots on
    // every platform. The id rides along as a hint so that when several
    // devices share one description the pipeline can prefer whichever
    // one the user actually picked. Empty description == follow the
    // system default.
    Q_INVOKABLE void selectAudioInputDevice(const QString& description,
                                            const QString& id);
    Q_INVOKABLE void selectAudioOutputDevice(const QString& description,
                                             const QString& id);

    explicit Settings(QObject* parent = nullptr);

    struct ServerEntry {
        QString url;
        QString userId;
        QString accessToken;
        QString deviceId;
        QString displayName;
        QString identityProviderUrl;
    };

    // Server persistence. accessToken is NOT in the settings file: it is
    // kept in the OS keychain per (url, userId) through ServerSecrets, or in
    // memory only where there is no keychain. The first call moves any
    // plaintext token a previous build left in the file (C-5).
    QList<ServerEntry> savedServers() const;
    // Whether saved sign-ins survive a restart on this system (false = no
    // secure store: every server needs signing in again next launch).
    bool credentialsPersist() const { return m_secrets.persistent(); }
    void addServer(const ServerEntry& entry);
    // At `index` (clamped); later rows move down one.
    void insertServer(int index, const ServerEntry& entry);
    void removeServer(int index);
    void updateServer(int index, const ServerEntry& entry);

    // Active server
    int activeServerIndex() const;
    void setActiveServerIndex(int index);

    // The BSFChat ID this device is signed in to: which provider, and who.
    // Not secret, so it lives here; the refresh token that proves it lives
    // only in SecretStore (the OS keychain). Empty provider = signed out.
    struct IdentityRecord {
        QString providerUrl;
        QString accountName;
        QString accountId;
    };
    IdentityRecord identityRecord() const;
    void setIdentityRecord(const IdentityRecord& record);
    void clearIdentityRecord();

    // UI preferences
    int fontSize() const;
    void setFontSize(int size);

    QString theme() const;
    void setTheme(const QString& theme);

    QString accent() const;
    void setAccent(const QString& accent);

    int accentHue() const;
    void setAccentHue(int hue);

    bool accessibilityMode() const;
    void setAccessibilityMode(bool v);

    // Advanced: runtime toggle for the bsfchat.* debug/info logging
    // categories (applies immediately, persists across launches).
    bool verboseVoiceLogging() const;
    void setVerboseVoiceLogging(bool v);
    // Advanced: per-stream receive stats overlay on video tiles.
    bool showVideoDiagnostics() const;
    void setShowVideoDiagnostics(bool v);
    // Folder the rotating file log writes into (FileLogger).
    Q_INVOKABLE QString logDirectory() const;

    QString layoutVariant() const;
    void setLayoutVariant(const QString& variant);

    QString audioInputDevice() const;
    void setAudioInputDevice(const QString& desc);
    QString audioOutputDevice() const;
    void setAudioOutputDevice(const QString& desc);
    int inputVolume() const;
    void setInputVolume(int v);
    int outputVolume() const;
    void setOutputVolume(int v);
    bool autoGainControl() const;
    void setAutoGainControl(bool on);
    bool voiceProcessing() const;
    void setVoiceProcessing(bool on);
    bool voiceProcessingAvailable() const;
    bool duckOtherAudio() const;
    void setDuckOtherAudio(bool on);
    bool duckOtherAudioAvailable() const;
    bool voiceAudioSuspended() const;
    bool voiceAudioNeedsResume() const;
    QString voiceAudioReason() const;
    // The UI's tap-to-resume after an interruption the OS did not grant
    // resumption for. Does nothing when there is no voice session.
    Q_INVOKABLE void resumeVoiceAudio();
    // Per-user playback volume, same 0..200 scale, keyed by user id.
    // Local to this device and never sent anywhere — it is how loud YOU
    // hear someone, not how loud they are.
    Q_INVOKABLE int peerVolume(const QString& userId) const;
    Q_INVOKABLE void setPeerVolume(const QString& userId, int percent);
    bool notificationsEnabled() const;
    void setNotificationsEnabled(bool v);
    bool notificationSound() const;
    void setNotificationSound(bool v);
    bool pushAvailable() const;
    bool pushShowNames() const;
    void setPushShowNames(bool v);
    QString pushGatewayUrl() const;
    void setPushGatewayUrl(const QString& url);
    QString defaultPushGatewayUrl() const;
    bool backgroundConnection() const;
    void setBackgroundConnection(bool v);
    // account key -> pushkey last registered there (PushRegistrar).
    QVariantMap registeredPushers() const;
    void setRegisteredPusher(const QString& account, const QString& pushkey);

    bool showMemberList() const;
    void setShowMemberList(bool v);

    bool showLinkPreviews() const;
    void setShowLinkPreviews(bool v);

    int windowX() const;
    void setWindowX(int v);
    int windowY() const;
    void setWindowY(int v);
    int windowWidth() const;
    void setWindowWidth(int v);
    int windowHeight() const;
    void setWindowHeight(int v);
    int windowVisibility() const;
    void setWindowVisibility(int v);

    // Video pop-out window geometry, remembered PER KIND ("screen" /
    // "camera") rather than per feed: a feed key carries a user id, so
    // per-feed memory would grow an entry for every person ever watched,
    // and a screen share and a webcam want very different windows anyway.
    //
    // A map rather than eight Q_PROPERTYs because QML reads it once, on
    // window creation, and writes it back debounced on move/resize —
    // there is nothing to bind to. Returns { x, y, width, height } with
    // -1 for anything never stored; qml/js/VideoWindows.js turns that
    // into concrete geometry (restoreGeometry) and is where the clamping
    // and the is-that-monitor-still-here check live.
    //
    // PUBLIC on purpose: moc records a private Q_INVOKABLE but the
    // metaobject does not offer it to QML, so it fails at runtime with
    // "not a function". test_qml_hygiene.cpp fails if one moves up into
    // the Q_PROPERTY block at the top of the class.
    Q_INVOKABLE QVariantMap popoutGeometry(const QString& kind) const;
    Q_INVOKABLE void setPopoutGeometry(const QString& kind,
                                       int x, int y, int width, int height);

    QVariantList audioInputDevices() const;
    QVariantList audioOutputDevices() const;
    QString audioInputInUse() const;
    QString audioOutputInUse() const;

    // Category collapse state
    QStringList collapsedCategories() const;
    void setCollapsedCategories(const QStringList& categories);

    // Per-room "last read" timestamp (ms since epoch) for the unread-
    // messages divider. Returns 0 if never seen (caller treats as "no
    // boundary — don't show a divider"). Stored under unread/<roomId>.
    Q_INVOKABLE qint64 lastReadTs(const QString& roomId) const;
    // Emits lastReadTsChanged(roomId) when the stored value actually moves,
    // so the channel list can drop its 800 ms unread poll (U-M4).
    Q_INVOKABLE void setLastReadTs(const QString& roomId, qint64 tsMs);
    // First-sight seeding of the marker (see core/ReadState.h). Writes only
    // when the room has no marker at all, so it can never move a real one.
    // Returns true if it wrote.
    bool seedLastReadTs(const QString& roomId, qint64 seedTs);
    // The channel-list unread dot. lastMessageTs is the room's newest
    // origin_server_ts; both sides of the comparison are server clock.
    Q_INVOKABLE bool isRoomUnread(const QString& roomId, qint64 lastMessageTs) const;

    // Muted rooms — the channel list dims them and suppresses their
    // unread dot. Stored as a QStringList under mutedRooms.
    Q_INVOKABLE bool isRoomMuted(const QString& roomId) const;
    Q_INVOKABLE void setRoomMuted(const QString& roomId, bool muted);
    // Every muted room, for the unread totals that leave them out.
    QSet<QString> mutedRooms() const { loadMutedRooms(); return m_mutedRooms; }

    // Per-room notification mode.
    //   "all"      — notify for every inbound message (default)
    //   "mentions" — only when the user is @-mentioned
    //   "none"     — never (equivalent to muted for notification
    //                purposes; the channel row still shows unread)
    // Stored under notifMode/<roomId>. Missing ⇒ the server's default:
    // "all" in a DM, "mentions" in a channel (core/NotifyLevel.h).
    Q_INVOKABLE QString roomNotificationMode(const QString& roomId,
                                             bool isDirect = false) const;
    // The explicit choice only, "" when the room follows the default.
    Q_INVOKABLE QString roomNotificationChoice(const QString& roomId) const;
    // Any valid level is stored as a choice ("all" too — it is no longer
    // the default); anything else, including "", clears the choice.
    Q_INVOKABLE void setRoomNotificationMode(const QString& roomId,
                                             const QString& mode);

    // Last-active text channel per server. Used on startup to drop
    // the user back into the channel they were reading, rather than
    // always jumping to the first text room. Keyed on the server URL
    // (stable across sessions). Voice rooms deliberately never get
    // persisted — auto-rejoining voice would transmit the user's mic
    // the moment the app opens, which is a very bad default.
    Q_INVOKABLE QString lastTextRoomFor(const QString& serverUrl) const;
    Q_INVOKABLE void setLastTextRoomFor(const QString& serverUrl,
                                        const QString& roomId);

    // Push everything written so far out to the backing store.
    //
    // QSettings buffers: on the conf-file backend (Linux, Windows, and the
    // INI file an Android build gets) a setValue() only reaches disk on
    // sync() or in the destructor. A desktop app quits through
    // QCoreApplication::exec() returning, so the destructor runs and the
    // buffer lands. A PHONE app does not: iOS and Android terminate a
    // suspended process outright, exec() never returns, and no destructor
    // anywhere in this program is called. Anything written since the last
    // flush — a read marker above all, which is written and then immediately
    // followed by the user leaving the app — is simply gone.
    //
    // Called when the application leaves the foreground (main.cpp), which is
    // the last moment on a phone at which we are still running.
    void flush();

    // Legacy screen-share quality preset (0=Low..3=Ultra). Retained
    // for migration only — readers should use the explicit fps /
    // maxWidth / jpegQuality fields below. We translate the preset
    // to those values on first launch and never write the preset
    // again. Removing it entirely would break upgrades from <0.0.24
    // by losing the user's existing preference.
    Q_INVOKABLE int screenShareQuality() const;
    Q_INVOKABLE void setScreenShareQuality(int level);

    // Direct screen-share quality knobs — what users actually want
    // to control. Allowed ranges are wide enough to cover "1 fps
    // metered cellular" through "60 fps 4K Q100"; the
    // ScreenShareController clamps the effective value to
    // min(user, server-policy).
    Q_PROPERTY(int screenShareFps READ screenShareFps WRITE setScreenShareFps NOTIFY screenShareFpsChanged)
    Q_PROPERTY(int screenShareMaxWidth READ screenShareMaxWidth WRITE setScreenShareMaxWidth NOTIFY screenShareMaxWidthChanged)
    Q_PROPERTY(int screenShareJpegQuality READ screenShareJpegQuality WRITE setScreenShareJpegQuality NOTIFY screenShareJpegQualityChanged)
    int screenShareFps() const;
    void setScreenShareFps(int fps);
    int screenShareMaxWidth() const;
    void setScreenShareMaxWidth(int px);
    int screenShareJpegQuality() const;
    void setScreenShareJpegQuality(int q);

    // RTP-video quality knobs. Target bitrate is the steady-state
    // budget the adaptive controller converges toward on a clean
    // link; the controller may exceed it briefly (probe) or ride far
    // below it under loss. jpegQuality above only governs the legacy
    // fallback path now. Lossless flips the AV1 mathematically-
    // lossless tier (LAN-class bandwidth; server policy can veto it).
    Q_PROPERTY(int screenShareTargetKbps READ screenShareTargetKbps WRITE setScreenShareTargetKbps NOTIFY screenShareTargetKbpsChanged)
    Q_PROPERTY(int screenShareKeyframeSec READ screenShareKeyframeSec WRITE setScreenShareKeyframeSec NOTIFY screenShareKeyframeSecChanged)
    Q_PROPERTY(bool screenShareLossless READ screenShareLossless WRITE setScreenShareLossless NOTIFY screenShareLosslessChanged)
    // Which RTP video codec shares and camera feeds are encoded in:
    //   "auto"       — H.265 whenever it is available to EVERYONE in
    //                  the call, H.264 otherwise (default)
    //   "preferHevc" — same rule; reserved for when "auto" learns to
    //                  weigh CPU/battery as well as capability
    //   "h264Only"   — never negotiate H.265
    // Anything else read back from disk normalises to "auto". This is
    // a PREFERENCE, not a guarantee: a mesh encodes once per stream, so
    // one viewer that cannot decode H.265 puts the stream back on
    // H.264 whatever this says. See video/VideoCodecSelect.h.
    Q_PROPERTY(QString videoCodecPreference READ videoCodecPreference WRITE setVideoCodecPreference NOTIFY videoCodecPreferenceChanged)
    int screenShareTargetKbps() const;
    void setScreenShareTargetKbps(int kbps);
    int screenShareKeyframeSec() const;
    void setScreenShareKeyframeSec(int sec);
    bool screenShareLossless() const;
    void setScreenShareLossless(bool on);
    QString videoCodecPreference() const;
    void setVideoCodecPreference(const QString& pref);

    // Camera knobs (previously hardcoded 640 px / 5 fps JPEG).
    Q_PROPERTY(int cameraFps READ cameraFps WRITE setCameraFps NOTIFY cameraFpsChanged)
    Q_PROPERTY(int cameraMaxWidth READ cameraMaxWidth WRITE setCameraMaxWidth NOTIFY cameraMaxWidthChanged)
    Q_PROPERTY(int cameraTargetKbps READ cameraTargetKbps WRITE setCameraTargetKbps NOTIFY cameraTargetKbpsChanged)
    int cameraFps() const;
    void setCameraFps(int fps);
    int cameraMaxWidth() const;
    void setCameraMaxWidth(int px);
    int cameraTargetKbps() const;
    void setCameraTargetKbps(int kbps);

    // Received-video smoothing: the most delay (ms) the playout buffer
    // may add to other people's video to show it at an even pace.
    // 0 = off, frames shown the moment they decode (lowest latency).
    // Envelope 0..400, default 150 — the reasoning is at
    // Settings::videoSmoothingMs() in Settings.cpp.
    Q_PROPERTY(int videoSmoothingMs READ videoSmoothingMs WRITE setVideoSmoothingMs NOTIFY videoSmoothingMsChanged)
    int videoSmoothingMs() const;
    void setVideoSmoothingMs(int ms);

    // Voice mode: "open" ⇒ open mic (current behaviour), "ptt" ⇒
    // push-to-talk. In PTT the mic only transmits while the user is
    // holding down `pttKeySequence`.
    Q_PROPERTY(QString voiceMode READ voiceMode WRITE setVoiceMode NOTIFY voiceModeChanged)
    Q_PROPERTY(QString pttKeySequence READ pttKeySequence WRITE setPttKeySequence NOTIFY pttKeySequenceChanged)
    QString voiceMode() const;
    void setVoiceMode(const QString& v);
    QString pttKeySequence() const;
    void setPttKeySequence(const QString& seq);

    // "Hide my IP address". "auto" ⇒ follow the server (peer-to-peer when it
    // allows it, which is the faster route); "relayOnly" ⇒ always route this
    // client's calls through the server's relay, so peers — and the room — see
    // the relay's address instead of this machine's.
    //
    // Stored as a string rather than a bool so a future third option (relay
    // only outside the LAN, say) does not have to migrate anybody's settings,
    // and so an unrecognised value reads as "auto" — the safe direction for a
    // setting whose other value can refuse a join.
    //
    // Normalised on the way in AND on the way out: voice::relayModeFromString
    // treats anything it does not recognise as Auto, so a hand-edited or
    // downgraded settings file cannot leave the client in a state that is
    // neither.
    Q_PROPERTY(QString voiceRelayMode READ voiceRelayMode WRITE setVoiceRelayMode NOTIFY voiceRelayModeChanged)
    QString voiceRelayMode() const;
    void setVoiceRelayMode(const QString& mode);

    // Auto-update check on launch + periodic re-poll. Defaults to
    // ON for desktop builds — Windows users in particular have
    // been complaining about the manual-MSI-download cadence, and
    // the Updater class hits GitHub Releases at a polite 6h
    // interval so the network impact is minimal.
    Q_PROPERTY(bool autoUpdateCheck READ autoUpdateCheck WRITE setAutoUpdateCheck NOTIFY autoUpdateCheckChanged)
    bool autoUpdateCheck() const;
    void setAutoUpdateCheck(bool v);

    // Which release channel the Updater offers builds from:
    //   "stable" — published releases only (default)
    //   "beta"   — stable releases AND prereleases (RCs), newest wins
    // Anything else read back from disk normalises to "stable". Opting
    // out never downgrades a running prerelease build; see
    // core/ReleaseSelection.h (Outcome::AheadOfChannel).
    Q_PROPERTY(QString updateChannel READ updateChannel WRITE setUpdateChannel NOTIFY updateChannelChanged)
    // The update the user dismissed with "Skip this version" / Later. Kept
    // across launches: the in-memory copy re-offered it after every restart.
    Q_PROPERTY(QString skippedUpdateVersion READ skippedUpdateVersion
               WRITE setSkippedUpdateVersion NOTIFY skippedUpdateVersionChanged)
    QString skippedUpdateVersion() const;
    void setSkippedUpdateVersion(const QString& version);
    QString updateChannel() const;
    void setUpdateChannel(const QString& channel);
signals:
    void updateChannelChanged();
    void mutedRoomsChanged();
    void screenShareQualityChanged();
    void screenShareFpsChanged();
    void screenShareMaxWidthChanged();
    void screenShareJpegQualityChanged();
    void screenShareTargetKbpsChanged();
    void screenShareKeyframeSecChanged();
    void screenShareLosslessChanged();
    void videoCodecPreferenceChanged();
    void cameraFpsChanged();
    void cameraMaxWidthChanged();
    void cameraTargetKbpsChanged();
    void videoSmoothingMsChanged();
    void voiceModeChanged();
    void pttKeySequenceChanged();
    void voiceRelayModeChanged();
    void autoUpdateCheckChanged();
    void skippedUpdateVersionChanged();
public:

signals:
    // Per-room read marker moved. Carries the room so a listener can decide
    // whether it cares; the channel list simply bumps its generation counter.
    void lastReadTsChanged(const QString& roomId);
    // The available audio input/output device sets may have changed.
    void audioDevicesChanged();
    // The device the voice pipeline is on has changed.
    void audioInUseChanged();
    void voiceProcessingChanged();
    void duckOtherAudioChanged();
    // The pipeline was interrupted, or came back.
    void voiceAudioStateChanged();

    void fontSizeChanged();
    void themeChanged();
    void accentChanged();
    void accentHueChanged();
    void accessibilityModeChanged();
    void verboseVoiceLoggingChanged();
    void showVideoDiagnosticsChanged();
    void layoutVariantChanged();
    void audioInputDeviceChanged();
    void audioOutputDeviceChanged();
    void inputVolumeChanged();
    void outputVolumeChanged();
    void autoGainControlChanged();
    void notificationsEnabledChanged();
    void notificationSoundChanged();
    void pushShowNamesChanged();
    void pushGatewayUrlChanged();
    void backgroundConnectionChanged();
    void showMemberListChanged();
    void showLinkPreviewsChanged();
    void windowXChanged();
    void windowYChanged();
    void windowWidthChanged();
    void windowHeightChanged();
    void windowVisibilityChanged();

private:
    void writeServers(const QList<ServerEntry>& servers);
    void ensureSecretsMigrated() const;
    mutable QSettings m_settings;
    mutable ServerSecrets m_secrets;
    mutable bool m_secretsMigrated = false;
    // In-memory mirrors of the two per-room values the sidebar asks about
    // for EVERY channel row on every unread/mute generation bump. QSettings
    // reads are a lock plus a lookup (and the muted list was a QStringList
    // decoded and searched linearly per call). Settings is the only writer
    // of both keys, so the mirrors are filled on first read and kept in step
    // by setLastReadTs / setRoomMuted.
    mutable QHash<QString, qint64> m_lastReadCache;
    mutable QSet<QString> m_mutedRooms;
    mutable bool m_mutedRoomsLoaded = false;
    void loadMutedRooms() const;
    // One instance for the whole process, owned here because Settings is
    // a QML singleton on the GUI thread and QMediaDevices wants a thread
    // with an event loop. Its only job is to keep audioDevicesChanged
    // firing while a dialog is open.
    // Mutable + created on demand: on Android and iOS bringing Qt's
    // multimedia backend up is itself enough to trigger a runtime
    // permission prompt, so it must not happen until a media feature is
    // actually in use. See ensureMediaDevices().
    mutable QMediaDevices* m_mediaDevices = nullptr;
    void ensureMediaDevices() const;
};
