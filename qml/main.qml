import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window
import BSFChat
import "js/WindowGeometry.js" as WindowGeometry

ApplicationWindow {
    id: root
    // Set by ServerSettings while it is open: its inline banner reports
    // stateWriteFailed then, so the global toast below does not repeat it.
    property bool serverSettingsShowsWriteErrors: false
    // Set by ChannelSettings while it is open; it covers that banner.
    property bool channelSettingsOpen: false
    // Window geometry is restored from settings in Component.onCompleted.
    // These values are the first-run defaults only — negative persisted
    // coords fall back to here.
    width: 1280
    height: 720
    minimumWidth: 800
    minimumHeight: 500
    visible: true
    title: {
        var s = serverManager.activeServer;
        if (s && s.activeRoomId !== ""
            && s.isDirectRoom && s.isDirectRoom(s.activeRoomId)) {
            return "BSFChat — @" + s.directRoomPeer(s.activeRoomId);
        }
        if (serverManager.viewingDms) {
            return "BSFChat — Direct Messages";
        }
        if (s && s.activeRoomName !== "")
            return "BSFChat — #" + s.activeRoomName;
        return "BSFChat";
    }

    // Restore persisted geometry on first paint. Clamping: if a saved x/y
    // puts the window off-screen (e.g. a monitor got unplugged since last
    // run), fall back to Qt's default positioning so the app isn't stuck
    // in the void. We only check against the primary screen's available
    // geometry — a more thorough "is any screen covering this rect"
    // sweep would be nicer but this handles the common case.
    Component.onCompleted: {
        configurePtt()
        // Clamped to the screen we are actually on. An unclamped restore
        // opens taller than the display when the size came from a bigger
        // one, and everything below the fold — the bottom of both side
        // panels, the composer — is then unreachable, because the controls
        // that would resize the window are themselves off-screen. Hit for
        // real on a Steam Deck (1280x800). See qml/js/WindowGeometry.js.
        var g = WindowGeometry.clampToScreen(
                    appSettings.windowWidth, appSettings.windowHeight,
                    Screen ? Screen.desktopAvailableWidth : 0,
                    Screen ? Screen.desktopAvailableHeight : 0,
                    root.minimumWidth, root.minimumHeight);
        if (g) { width = g.width; height = g.height; }

        var x_ = appSettings.windowX;
        var y_ = appSettings.windowY;
        if (x_ >= 0 && y_ >= 0 && Screen) {
            var sw = Screen.desktopAvailableWidth;
            var sh = Screen.desktopAvailableHeight;
            // Require at least a 40px strip of the window to remain on
            // the primary screen — otherwise ignore the stored position.
            if (x_ + 40 < sw && y_ + 40 < sh) {
                x = x_;
                y = y_;
            }
        }

        // Visibility: 2 = Windowed, 4 = Maximized, 5 = FullScreen.
        var vis = appSettings.windowVisibility;
        if (vis === 4) visibility = ApplicationWindow.Maximized;
        else if (vis === 5) visibility = ApplicationWindow.FullScreen;

        _restoredGeometry = true;

        // Restore the last text channel so the app opens into the
        // room the user was last reading, not the server's first
        // text channel. Voice rooms deliberately never auto-restore
        // (see MobileMain.qml for the same rationale).
        _maybeRestoreLastRoom();
    }

    // Auto-restore persisted channel. The selection rule (remembered →
    // first text channel → wait for sync) and the per-server persistence
    // both live in ServerConnection now: this used to be duplicated here
    // and in MobileMain, and neither copy could see the server-SWITCH path,
    // so every server but the one syncing at launch opened on the empty
    // state. ServerManager::setActiveServer drives it now; this stays as
    // the cold-launch kick, since onCompleted can beat the connection.
    function _maybeRestoreLastRoom() {
        var s = serverManager ? serverManager.activeServer : null;
        if (s) s.restoreLastTextRoom();
    }
    Connections {
        target: serverManager ? serverManager.activeServer : null
        ignoreUnknownSignals: true
        function onConnectedChanged() { root._maybeRestoreLastRoom(); }
    }
    // Surface server-side send errors (429 rate-limit, M_FORBIDDEN,
    // generic failures) as toasts. ServerConnection pre-formats the
    // message + kind so QML just has to route.
    Connections {
        target: serverManager ? serverManager.activeServer : null
        ignoreUnknownSignals: true
        function onSendFeedback(text, kind) {
            // `toastHostGlobal.show` has never existed — the guard meant
            // every rate-limit and permission error was silently dropped
            // instead of toasted (U-C2). The API is toast()/toastInfo()/… .
            root.toast(text, kind || "error");
        }
    }
    // (The "remember this channel" write used to live here. It moved into
    // ServerConnection::setActiveRoom so it covers every path that opens a
    // channel — including ones this window never sees — and so it cannot
    // drift from the restore rule that reads it back.)

    // Guard so geometry-save handlers ignore the restore-driven property
    // changes during the first paint.
    property bool _restoredGeometry: false

    // Debounced save — dragging/resizing fires x/y/width/height hundreds
    // of times; a 400ms settle avoids thrashing QSettings writes.
    Timer {
        id: geometrySaveTimer
        interval: 400
        onTriggered: {
            if (!root._restoredGeometry) return;
            if (root.visibility === ApplicationWindow.Windowed) {
                // Only store the window's geometry while it's in windowed
                // mode — maximised/fullscreen expose the screen size, not
                // the restored rect, which would cause the next launch to
                // open "maximised" as a plain window at full-screen size.
                appSettings.windowX = root.x;
                appSettings.windowY = root.y;
                appSettings.windowWidth = root.width;
                appSettings.windowHeight = root.height;
            }
            appSettings.windowVisibility = root.visibility;
        }
    }
    onXChanged:          geometrySaveTimer.restart()
    onYChanged:          geometrySaveTimer.restart()
    onWidthChanged:      geometrySaveTimer.restart()
    onHeightChanged:     geometrySaveTimer.restart()
    onVisibilityChanged: geometrySaveTimer.restart()
    // bg0 is the window bg per the Designer kit — sidebars lift to bg1,
    // popups to bg1/bg2. Using bg2 here made the "window" brighter than
    // the sidebars, inverting the hierarchy and robbing the accent tints
    // of contrast.
    color: Theme.bg0

    // Load Geist + Geist Mono from qrc. Variable-weight TTFs; Qt picks the
    // closest axis value off each Text item's `font.weight`. Without these
    // loaded, every `font.family: Theme.fontSans` would fall back to the
    // platform sans (SF Pro on macOS, Segoe UI on Win, whatever on Linux).
    FontLoader {
        id: geist
        source: "qrc:/qt/qml/BSFChat/qml/fonts/Geist-Variable.ttf"
    }
    FontLoader {
        id: geistMono
        source: "qrc:/qt/qml/BSFChat/qml/fonts/GeistMono-Variable.ttf"
    }

    // Bound two-way to AppSettings so toggling survives restart. The
    // chat-header users button and ⌃M shortcut both write through here.
    property bool showMemberList: appSettings.showMemberList
    onShowMemberListChanged: appSettings.showMemberList = showMemberList

    RowLayout {
        anchors.fill: parent
        spacing: 0

        // Server rail (SPEC §3.1) — width driven from Theme.layout so the
        // 'compact' variant can narrow it to 60.
        ServerSidebar {
            Layout.fillHeight: true
            Layout.preferredWidth: Theme.layout.serverRailW
        }

        // Channel separator
        Rectangle {
            Layout.fillHeight: true
            Layout.preferredWidth: Theme.panelBorderWidth
            color: Theme.panelBorder
            Accessible.ignored: true
        }

        // Channel sidebar (SPEC §3.2) — width from Theme.layout, switches
        // with 'compact' / 'focus' variants.
        ChannelList {
            Layout.fillHeight: true
            Layout.preferredWidth: Theme.layout.channelSidebarW
        }

        // Channel separator
        Rectangle {
            Layout.fillHeight: true
            Layout.preferredWidth: Theme.panelBorderWidth
            color: Theme.panelBorder
            Accessible.ignored: true
        }

        // Main column (SPEC §1): main content stacks above the sticky
        // VoiceDock. Main content flips between VoiceRoom (when connected
        // to a voice channel) and MessageView (text channel reading). The
        // `activeServer.inVoiceChannel` toggle is what SPEC §1 means by
        // "main content can be VoiceRoom / ScreenShare / …".
        ColumnLayout {
            Layout.fillHeight: true
            Layout.fillWidth: true
            spacing: 0

            // Connection / sync / re-auth strip, ABOVE the page swap.
            //
            // A ROW of this column, not an item anchored over it. It used to
            // be the first row inside MessageView, which is page 0 of the
            // StackLayout below — so flipping to the voice room hid it along
            // with the timeline, and a user in a call got no word that their
            // session had expired or the connection had dropped. The desktop
            // shell had the same gap as the phone; the server rail's
            // Reconnect item was the only other surface that says anything,
            // and it cannot fix an expired token.
            //
            // It must stay a row: an item anchored over the column paints
            // over live video (see qml/js/MainSurface.js).
            ConnectionBanner {
                Layout.fillWidth: true
            }

            // View swap: MessageView vs. VoiceRoom. The voice CONNECTION
            // (inVoiceChannel) is orthogonal to the displayed VIEW
            // (viewingVoiceRoom) — you can be in voice and reading a text
            // channel. Clicking a text channel drops viewingVoiceRoom;
            // clicking the voice channel, VoiceDock, or VoiceStatusCard
            // raises it again.
            StackLayout {
                Layout.fillHeight: true
                Layout.fillWidth: true
                currentIndex: (serverManager.activeServer
                               && serverManager.activeServer.viewingVoiceRoom) ? 1 : 0

                MessageView { id: messageViewInstance }
                VoiceRoom  { }
            }

            VoiceDock {
                Layout.fillWidth: true
            }
        }

        // Member list separator
        Rectangle {
            Layout.fillHeight: true
            Layout.preferredWidth: Theme.panelBorderWidth
            color: Theme.panelBorder
            Accessible.ignored: true
            visible: root.showMemberList && serverManager.activeServer !== null
                     && Theme.layout.memberListW > 0
        }

        // Member list
        MemberList {
            Layout.fillHeight: true
            Layout.preferredWidth: Theme.layout.memberListW
            visible: root.showMemberList && serverManager.activeServer !== null
                     && Theme.layout.memberListW > 0
        }
    }

    // Login dialog
    LoginDialog {
        id: loginDialog
    }

    // Re-authentication for a server already in the sidebar. Opens only for
    // a password-flow server; an OIDC server signs in through the browser.
    ReauthDialog {
        id: reauthDialog
    }

    // (The duplicate loginError / loginSuccess handlers that lived here
    // were removed with D-H5: LoginDialog subscribes to the same two
    // signals itself, so this block was a second writer of the same
    // dialog state and, together with the toast below, made one failed
    // login produce three separate surfaces.)

    // The one way to flip the member list. MessageView's header button
    // used to assign to `showMemberList` directly, which is fine here but
    // destroys the binding the mobile shell gives that property (U-M12) —
    // so both shells expose this function and nothing writes the property
    // from outside.
    function toggleMemberList() { root.showMemberList = !root.showMemberList; }

    // Keyboard shortcut to toggle member list
    Shortcut {
        sequence: "Ctrl+M"
        onActivated: root.toggleMemberList()
    }

    // Cmd+1..9 (Ctrl+1..9 on Win/Linux) selects servers 0..8.
    // Qt maps "Ctrl+N" to the platform's primary modifier automatically,
    // so a single sequence works cross-platform.
    // Both leave the @ view: picking a server is what leaves it with the
    // mouse, and the keyboard used to switch the server underneath an @ view
    // that stayed up (audit 3).
    function activateServer(index) {
        if (!serverManager.servers) return;
        if (index < 0 || index >= serverManager.servers.rowCount()) return;
        serverManager.setViewingDms(false);
        serverManager.setActiveServer(index);
    }
    // Ctrl+Tab / Ctrl+Shift+Tab — cycle servers forward/backward.
    // On macOS, Qt maps "Ctrl" to Cmd (which is the app-switcher and
    // intercepted by the OS). Physical Ctrl is "Meta" in Qt's macOS
    // mapping. We bind both so the same physical key works cross-platform.
    function cycleServer(dir) {
        if (!serverManager.servers) return;
        var count = serverManager.servers.rowCount();
        if (serverManager.viewingDms) {
            // From the @ view the first step lands on the server underneath.
            serverManager.setViewingDms(false);
            return;
        }
        if (count < 2) return;
        var next = (serverManager.activeServerIndex + dir + count) % count;
        serverManager.setActiveServer(next);
    }
    Shortcut { sequence: "Ctrl+Tab";       onActivated: root.cycleServer(1) }
    Shortcut { sequence: "Meta+Tab";       onActivated: root.cycleServer(1) }
    Shortcut { sequence: "Ctrl+Shift+Tab"; onActivated: root.cycleServer(-1) }
    Shortcut { sequence: "Meta+Shift+Tab"; onActivated: root.cycleServer(-1) }

    Shortcut { sequence: "Ctrl+1"; onActivated: root.activateServer(0) }
    Shortcut { sequence: "Ctrl+2"; onActivated: root.activateServer(1) }
    Shortcut { sequence: "Ctrl+3"; onActivated: root.activateServer(2) }
    Shortcut { sequence: "Ctrl+4"; onActivated: root.activateServer(3) }
    Shortcut { sequence: "Ctrl+5"; onActivated: root.activateServer(4) }
    Shortcut { sequence: "Ctrl+6"; onActivated: root.activateServer(5) }
    Shortcut { sequence: "Ctrl+7"; onActivated: root.activateServer(6) }
    Shortcut { sequence: "Ctrl+8"; onActivated: root.activateServer(7) }
    Shortcut { sequence: "Ctrl+9"; onActivated: root.activateServer(8) }

    // Alt+Up / Alt+Down — cycle through text channels of the active server,
    // skipping categories and voice channels. Wraps at both ends.
    Shortcut {
        sequence: "Alt+Up"
        onActivated: root.cycleTextChannel(-1)
    }
    Shortcut {
        sequence: "Alt+Down"
        onActivated: root.cycleTextChannel(1)
    }

    // Flattens what the sidebar shows into an ordered array of text rooms —
    // the server's text channels, or in the @ view every DM — locates the
    // active room, and hops `dir` (-1 / +1) with wrap. The @ view used to be
    // skipped: Alt+Up/Down walked the hidden server's channels instead.
    function cycleTextChannel(dir) {
        if (serverManager.viewingDms) {
            var dms = serverManager.allDirectRooms();
            if (dms.length === 0) return;
            var cur = serverManager.activeServer;
            var at = -1;
            for (var d = 0; d < dms.length; d++) {
                if (cur && dms[d].serverUrl === cur.serverUrl
                    && dms[d].roomId === cur.activeRoomId) { at = d; break; }
            }
            if (at < 0) at = dir > 0 ? -1 : dms.length;
            var pick = dms[(at + dir + dms.length) % dms.length];
            serverManager.openRoom(pick.serverIndex, pick.roomId);
            return;
        }
        if (!serverManager.activeServer) return;
        var groups = serverManager.activeServer.categorizedRooms;
        var flat = [];
        for (var i = 0; i < groups.length; i++) {
            var ch = groups[i].channels || [];
            for (var j = 0; j < ch.length; j++) {
                if (!ch[j].isVoice) flat.push(ch[j].roomId);
            }
        }
        if (flat.length === 0) return;
        var active = serverManager.activeServer.activeRoomId || "";
        var idx = flat.indexOf(active);
        if (idx < 0) {
            // Nothing active yet — pick the first/last in the direction.
            idx = dir > 0 ? -1 : flat.length;
        }
        var next = (idx + dir + flat.length) % flat.length;
        serverManager.activeServer.setActiveRoom(flat[next]);
    }

    // Keyboard shortcuts for actions that were previously in the platform
    // menu bar. The menu bar itself is removed — it looked wrong on
    // Windows/Linux and all actions are in the user-profile popup anyway.
    Shortcut { sequence: "Ctrl+,"; onActivated: userSettingsGlobal.open() }
    Shortcut { sequence: "Ctrl+Shift+,"; onActivated: clientSettingsGlobal.open() }
    Shortcut { sequence: "Ctrl+/"; onActivated: shortcutsDialogGlobal.open() }
    Shortcut { sequence: "Ctrl+K"; onActivated: searchPopupGlobal.open() }
    // Ctrl+L focuses the message composer — standard "go to the
    // input field" shortcut borrowed from terminals + Discord.
    Shortcut {
        sequence: "Ctrl+L"
        onActivated: {
            if (serverManager.activeServer
                && serverManager.activeServer.activeRoomId) {
                root.focusComposer();
            }
        }
    }

    // Push-to-talk hotkey. The key's real press and release are tracked in
    // C++ (PttKeyFilter, owned by ServerManager) — a QML Shortcut only
    // reports presses, and the old "no auto-repeat for 120 ms = released"
    // timer fired inside the OS repeat delay, clipping every sentence.
    // Routed to the server that holds the call, not the one being browsed.
    readonly property bool pttArmed: appSettings.voiceMode === "ptt"
                                     && serverManager.voiceServer !== null
    function configurePtt() {
        serverManager.configurePushToTalk(pttArmed, appSettings.pttKeySequence)
    }
    onPttArmedChanged: configurePtt()
    Connections {
        target: appSettings
        function onPttKeySequenceChanged() { root.configurePtt() }
    }

    // Global popup instances. ChannelList reaches these via
    // ApplicationWindow.window.openUserSettings() / openClientSettings()
    // because QML ids don't cross file boundaries.
    UserSettings {
        id: userSettingsGlobal
        parent: Overlay.overlay
    }
    ClientSettings {
        id: clientSettingsGlobal
        parent: Overlay.overlay
    }
    ShortcutsDialog {
        id: shortcutsDialogGlobal
        parent: Overlay.overlay
    }
    SearchPopup {
        id: searchPopupGlobal
        parent: Overlay.overlay
        onResultActivated: (roomId, eventId) => {
            // Server-side search spans every visible channel, so the hit is
            // often not in the room on screen — jumpToRoomEvent switches
            // channel first and then emits scrollToEventRequested, which is
            // the same channel the cross-server message-link path uses.
            var s = serverManager.activeServer;
            if (s) s.jumpToRoomEvent(roomId, eventId);
        }
    }
    // Global role-assignment popup — reachable from any component via
    // Window.window.openRoleAssignment(userId, displayName).
    RoleAssignPopup {
        id: roleAssignGlobal
        parent: Overlay.overlay
    }

    // Member-facing self-assignable role picker. Global for the same reason
    // the others are — it is reached from the channel-list user menu, which
    // cannot see ids across file boundaries — and, unlike ServerSettings,
    // reachable with no permission at all.
    SelfRolePicker {
        id: selfRolePickerGlobal
        parent: Overlay.overlay
    }

    // Direct-messages surface now lives inline in ChannelList
    // (overlayed when `serverManager.viewingDms`); no separate
    // popup. openDirectMessages() just flips the view flag.

    // ── Safety surfaces: block, report, delete account ──
    //
    // Global for the reason the others are — they are opened from the message
    // bubble, the member list, the profile card and the settings popup, none
    // of which can see an id in another file — and reachable with no
    // permission at all, which is the point of them.
    //
    // MIRROR EVERY ONE OF THESE IN MobileMain.qml. A Window.window.openX()
    // that exists in one shell and not the other is a TypeError on whichever
    // platform was forgotten (U-C2), and for these three that platform is the
    // one whose store rules require them.
    ReportDialog {
        id: reportDialogGlobal
        parent: Overlay.overlay
    }
    BlockedUsersDialog {
        id: blockedUsersGlobal
        parent: Overlay.overlay
    }
    DeleteAccountDialog {
        id: deleteAccountGlobal
        parent: Overlay.overlay
    }

    // Presence + custom-status picker, reachable from the user
    // menu in the channel-list footer (and the mobile overflow).
    StatusPicker {
        id: statusPickerGlobal
        parent: Overlay.overlay
    }

    // App-wide toast surface. Every subsystem reports success/failure
    // through `Window.window.toast(text, kind)` or one of the kind-
    // shortcut helpers. Parented to Overlay.overlay so toasts float
    // above any open modal too.
    ToastHost {
        id: toastHostGlobal
        parent: Overlay.overlay
    }

    // Confirmations for spoofed links and non-media attachments, and the
    // toast for a refused link (LinkOpener, ServerConnection).
    ExternalOpenPrompts {}

    // Auto-update dialog — opens itself when the C++ Updater
    // reports an actionable state. Disabled on builds where the
    // `updater` context property is absent (mobile).
    //
    // `suppressed` is the one thing the dialog can't work out for
    // itself: whether the user is already looking at Client Settings →
    // Updates, which has the same status panel inline. Without it, a
    // Download pressed in that pane throws a modal over the dialog it
    // was pressed in.
    Loader {
        active: typeof updater !== "undefined"
        sourceComponent: UpdateDialog {
            suppressed: clientSettingsGlobal.opened
        }
    }

    function openUserSettings() { userSettingsGlobal.open(); }
    // "Add a server" lives in ChannelList's empty state and in the
    // ServerSidebar rail, both of which are shared with the mobile shell and
    // so cannot see `loginDialog` by id. Mirrored in MobileMain.qml.
    // Signed in to a BSFChat ID: "+" means "join a server", so open straight
    // at the address. Not signed in: the sign-in-or-join chooser.
    function openLoginDialog() {
        if (serverManager.identitySignedIn) loginDialog.openAtAddress();
        else loginDialog.open();
    }
    // Straight onto address entry, skipping the chooser. Mirrored in
    // MobileMain.qml — ChannelList's empty state offers it on both shells,
    // and a helper that exists on one is a TypeError on the other.
    function openJoinByAddress(prefill) { loginDialog.openAtAddress(prefill); }
    // bsfchat://invite/<server> for a server not in the list
    // (ServerManager::inviteLinkOpened): Add server with the address typed in.
    Connections {
        target: serverManager
        function onInviteLinkOpened(server) { root.openJoinByAddress(server); }
    }
    // Manual "Check for updates" — surfaced from ClientSettings →
    // About via Window.window.checkForUpdates().
    function checkForUpdates() {
        if (typeof updater !== "undefined") updater.checkNow();
    }
    function openSelfRoles() { selfRolePickerGlobal.openPicker(); }
    function openClientSettings() { clientSettingsGlobal.open(); }
    function openShortcutsDialog() { shortcutsDialogGlobal.open(); }
    function openSearch() { searchPopupGlobal.open(); }
    // DM chip click / overflow-menu / shortcut all route here.
    // Flipping the view flag is cheaper than opening a popup and
    // matches the "DMs sit in the sidebar as a destination" model.
    function openDirectMessages() {
        serverManager.setViewingDms(true);
    }
    function openStatusPicker() { statusPickerGlobal.open(); }
    // Forward the Ctrl+L shortcut — MessageView exposes
    // `focusComposer()` that walks to the MessageInput's TextArea
    // and forceActiveFocus().
    function focusComposer() {
        if (messageViewInstance && messageViewInstance.focusComposer)
            messageViewInstance.focusComposer();
    }
    function openRoleAssignment(userId, displayName) {
        roleAssignGlobal.openFor(userId, displayName);
    }
    // `kind` is "message" or "user". The trailing three are only read for a
    // message report; pass "" for a user one.
    function openReportDialog(kind, userId, displayName, roomId, eventId, preview) {
        reportDialogGlobal.openFor(kind, userId, displayName, roomId, eventId, preview);
    }
    function openBlockedUsers() { blockedUsersGlobal.open(); }
    function openDeleteAccount() { deleteAccountGlobal.openForServer(); }
    // The BSFChat ID itself, not this server's account (M2-2).
    function openDeleteIdentity() { deleteAccountGlobal.openForIdentity(); }
    // Toast API — kind defaults to "info". Shortcut helpers are also
    // exposed so call sites read naturally (`Window.window.toastError(...)`).
    function toast(text, kind)   { toastHostGlobal.toast(text, kind || "info"); }
    function toastInfo(text)     { toastHostGlobal.info(text); }
    function toastSuccess(text)  { toastHostGlobal.success(text); }
    function toastWarn(text)     { toastHostGlobal.warn(text); }
    function toastError(text)    { toastHostGlobal.error(text); }

    // Subscribe the toast surface to every error signal we currently
    // have. `Connections.target` re-binds when activeServer changes, so
    // we pick up the right ServerConnection without manual bookkeeping.
    Connections {
        target: serverManager
        // The BSFChat ID session on this device ended (expired or revoked).
        // Servers already joined keep working; the next join opens the browser.
        function onIdentitySessionEnded(reason) { toastWarn(reason); }
        // No OS keychain: sign-ins last until the app quits (ServerSecrets).
        function onCredentialsNotPersisted(message) { toastWarn(message); }
        // Voice errors from EVERY connection: the call's server is often
        // not the one being browsed, and its refusals used to go unseen.
        // Named by server when that is not the one on screen.
        function onVoiceErrorRaised(serverName, message) {
            var s = serverManager.activeServer;
            var here = s && s.serverName === serverName;
            toastError(here || !serverName ? "Voice: " + message
                                           : "Voice (" + serverName + "): " + message);
        }
        function onInviteReceived(serverIndex, roomId, roomName, inviterName, isDirect) {
            root.toastInfo(isDirect
                ? qsTr("%1 wants to message you. Accept in Direct Messages.").arg(inviterName)
                : qsTr("%1 invited you to %2. Accept it in the sidebar.")
                      .arg(inviterName).arg(roomName ? "#" + roomName : qsTr("a channel")));
        }
        function onLoginError(serverUrl, error) {
            // The dialog shows the error inline when it is up; toasting
            // the same string at the same moment is the duplicate surface
            // D-H5 is about. Toast only when nobody can see the inline one
            // — e.g. a saved server failing to re-authenticate at launch.
            // "Can see" means the dialog is up AND the failure is for the
            // attempt it is showing: it drops every other server's (U-5),
            // and those still have to be said somewhere.
            if (!loginDialog.opened || !loginDialog.ownsServerUrl(serverUrl))
                toastError("Sign-in failed: " + error);
        }
        function onIdentityLoginFailed(error) {
            // The dialog shows this one inline too; same one-message rule.
            if (!loginDialog.opened) toastError("BSFChat ID sign-in failed: " + error);
        }
        // The link itself is too long for a toast, so the toast says what
        // happened and puts the link where a browser can take it. The
        // LoginDialog shows it inline as well when it is up; this is the
        // only surface for the flows that have no dialog — the re-auth
        // banner's "sign in again", and a saved server re-authenticating
        // on its own.
        function onBrowserOpenFailed(authUrl) {
            serverManager.copyToClipboard(authUrl);
            toastError("Couldn't open a browser — the sign-in link is on your "
                       + "clipboard. Paste it into a browser to finish.");
        }
        function onReauthFailed(index, serverUrl, error) {
            // The browser-based OIDC flow has no dialog of its own to report
            // through; ReauthDialog shows the password case inline. A failed
            // sign-in has to say so somewhere, or the button looks broken and
            // the banner still reads "Signing in…".
            if (!reauthDialog.opened) toastError("Couldn't sign in: " + error);
        }
    }
    Connections {
        target: serverManager.activeServer
        ignoreUnknownSignals: true
        // No onLoginFailed / onRegisterFailed here. Both reach the user as
        // ServerManager::loginError (ServerManager::onLoginFailed forwards
        // every one), which the block above and the dialog already report;
        // toasting them here as well made one failed sign-in say so twice.
        function onMediaSendFailed(error) {
            toastError("Upload failed: " + error);
        }
        // Avatar and server-icon uploads reported their failures on
        // mediaSendFailed until they got a signal of their own, purely to
        // reach this toast. The toast is unchanged; what changed is that
        // MessageInput no longer hears them and no longer decrements its
        // in-flight count for an upload the composer never started.
        function onAvatarUploadFailed(error) {
            toastError("Upload failed: " + error);
        }
        // "Open this attachment" now downloads the bytes and hands the local
        // file to the desktop, so it can fail where opening a URL in a browser
        // could not. Silence would read as "the click did nothing".
        function onMediaOpenFailed(error) {
            toastError("Couldn't open that file: " + error);
        }
        function onMediaSendCompleted() {
            toastSuccess("Upload complete");
        }
        // The server refused a notification-level change and ServerConnection
        // has already put the local value back. The rollback is not visible
        // to the user who caused it: the context menu it corrects closed on
        // the click that started this. Without a line here the refusal looks
        // like a click that did nothing, and the user walks away believing
        // the channel is muted.
        function onNotifyLevelFailed(roomId, error) {
            toastError("Couldn't change notification settings: " + error);
        }
        function onStateWriteFailed(kind, status, error) {
            // ServerSettings has its own inline banner for the cases
            // where a setting dialog is open. Show a toast for the
            // "someone clicked Save then wandered away" case, too —
            // but only then: with the dialog open, both fired.
            if (root.serverSettingsShowsWriteErrors && !root.channelSettingsOpen) return;
            var msg;
            switch (kind) {
                case "role-assign":     msg = "Couldn't save role assignments"; break;
                case "server-name":     msg = "Couldn't update server name"; break;
                case "channel-override": msg = "Couldn't save channel permissions"; break;
                case "channel-settings": msg = "Couldn't update channel settings"; break;
                case "server-roles":    msg = "Couldn't save server roles"; break;
                case "screen-share":    msg = "Couldn't save the screen-share caps"; break;
                case "pin":             msg = "Couldn't pin or unpin that message"; break;
                default:                msg = "Save failed";
            }
            if (status === 403) msg += " — you don't have permission.";
            else if (error && error.length > 0) msg += " — " + error;
            toastError(msg);
        }
    }
}
