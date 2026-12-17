import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window
import BSFChat
import "../js/MainSurface.js" as MainSurface

// Mobile entry point — loaded instead of main.qml on iOS/Android.
// Reuses every desktop leaf component (MessageView, MessageBubble,
// MessageInput, MemberList, ChannelList) inside a phone-native chrome:
// left drawer for servers+channels, right drawer for members, chat
// occupies the main column.
//
// The three-panel desktop layout doesn't fit a phone; we swap it for
// an overlay-drawer pattern borrowed from Discord / Slack mobile.
// Server rail + channel list live in the left drawer; member list
// lives in the right drawer; everything else is the chat view.
ApplicationWindow {
    id: root
    visible: true
    visibility: Window.Maximized
    color: Theme.bg0
    // Every attached `ToolTip.text:` in the app shares one instance drawn
    // by the Basic style, which paints it from these two palette roles —
    // a white box in the dark theme until they were set. (Untrusted text
    // still goes through PlainToolTip: this colours the box, it does not
    // make the style's Text plain.)
    palette.toolTipBase: Theme.bg3
    palette.toolTipText: Theme.fg0

    // ── Safe-area handling ───────────────────────────────────────
    //
    // Read from Qt's own SafeArea attached property (QtQuick 6.9+), which
    // on iOS is UIKit's safeAreaInsets and on Android the window insets.
    // It replaces a hardcoded `topInset: 0`.
    //
    // Honest note on what this did and did not fix. On the device these
    // margins come back 0/0/0/0, and that is CORRECT rather than broken:
    // the window is 440x860 on a 440x956 screen, so Qt has already laid
    // it out inside the safe area and there is nothing left to inset. The
    // header was never under the Dynamic Island, and the report of a
    // message row under the status clock was the platform translating the
    // whole scene for the keyboard, not a missing inset.
    //
    // It stays because it is right rather than because it repaid itself:
    // Android does not inset for us the same way, and a hardcoded zero
    // cannot be right on both. On Android 15+ the app IS edge-to-edge
    // whether Qt asks for it or not (targetSdk 36; the platform no longer
    // honours the opt-out), so there these margins are the status and
    // navigation bar heights, and they are what keep the header out from
    // under the status bar. Not yet checked on an Android 15 device.
    //
    // The margins are read off a probe Item rather than off the window,
    // because SafeArea reports the margins OF THE ITEM it is attached to:
    // attach it to something whose geometry these numbers then change and
    // you get a binding loop. ApplicationWindow's contentItem is exactly
    // such an item (the header height below is derived from topInset, and
    // the header height is what positions contentItem). The overlay is
    // not — it always fills the whole window, whatever the header does —
    // so the probe lives there and nothing it reports feeds back into it.
    //
    // It draws nothing and accepts nothing; it exists only to be measured.
    // Deliberately left visible rather than `visible: false` — SafeArea is
    // a geometry calculation and an invisible item is not worth betting
    // that it still runs.
    Item {
        id: safeAreaProbe
        parent: Overlay.overlay
        anchors.fill: parent
        enabled: false
    }
    readonly property int topInset:    Math.ceil(safeAreaProbe.SafeArea.margins.top)
    readonly property int leftInset:   Math.ceil(safeAreaProbe.SafeArea.margins.left)
    readonly property int rightInset:  Math.ceil(safeAreaProbe.SafeArea.margins.right)
    // Bottom inset for the iOS home indicator / Android gesture bar. The
    // 16px floor on Android is the old hardcoded value, kept for Android
    // 14 and older, where the window is laid out above the bars and this
    // reports 0: dropping it would change how those devices look.
    readonly property int bottomInset:
        Math.max(Math.ceil(safeAreaProbe.SafeArea.margins.bottom),
                 Qt.platform.os === "android" ? 16 : 0)

    // ── Software keyboard avoidance ──────────────────────────────
    //
    // The comment here used to promise "a Binding below" that pushed the
    // layout up. There was no Binding, and nothing read keyboardHeight —
    // the whole strategy was Android's `adjustResize`
    // (android/AndroidManifest.xml), which shrinks the window so the
    // layout gets out of the keyboard's way by itself. iOS has no
    // equivalent: the window stays full-screen and the keyboard is simply
    // drawn on top of it, which in a chat app means on top of the
    // composer you are typing into. Hence the explicit push below.
    //
    // Units: QInputMethod::keyboardRectangle is documented as window
    // coordinates, but Android's platform plugin reports device pixels
    // (which is why the old expression divided by devicePixelRatio) while
    // iOS reports UIKit points, i.e. already-window coordinates. Rather
    // than hardcode either assumption, normalise by the one thing that is
    // true on both: a docked software keyboard spans the full width of
    // the window, so width tells us the scale factor. A floating keyboard
    // (Android) reports an empty rectangle, which falls through to 0.
    readonly property int keyboardHeight: {
        if (!Qt.inputMethod.visible) return 0;
        var kr = Qt.inputMethod.keyboardRectangle;
        if (!kr || kr.width <= 0 || kr.height <= 0) return 0;
        var scale = root.width / kr.width;
        // Guard against a keyboard that is not full-width after all
        // (an iPad floating keyboard; we do not ship iPad, but a wrong
        // scale here would shove the composer off-screen).
        if (!(scale > 0.2 && scale < 1.5)) scale = 1;
        return Math.ceil(Math.min(kr.height * scale, root.height * 0.7));
    }

    // How far the layout still has to move after everything else has
    // already moved it. Three terms, all measured, which is why there is
    // no per-platform branch here any more:
    //
    //   windowShrink    the window got shorter — Android's adjustResize
    //                   does this, and on iOS MobileKeyboard does it by
    //                   hand for the same reason.
    //   platformScroll  the iOS plugin translated the whole scene up
    //                   instead. Only happens now if the window resize
    //                   was refused; see src/core/MobileKeyboard.h.
    //   the remainder   is ours, and on a platform that does neither it
    //                   is the whole keyboard.
    //
    // Getting this wrong in both directions is what the device caught:
    // first a push added on top of the platform's scroll, which left the
    // composer a whole keyboard height in the air over a void, and then
    // one frame of the same before the correction landed.
    readonly property int keyboardPush:
        Math.max(0, keyboardHeight
                    - mobileKeyboard.platformScroll
                    - mobileKeyboard.windowShrink)

    // The gap between the bottom of the content and the bottom of the
    // window: the keyboard when it is up, the home indicator / gesture
    // bar when it is not. They are alternatives, never a sum — the
    // keyboard covers the home indicator.
    readonly property int bottomGap:
        Qt.inputMethod.visible ? keyboardPush : bottomInset

    // Deliberately NOT animated. An eased push looks nicer in isolation
    // and is actively harmful here: the platform measures where the
    // cursor is at the moment it is asked, so a gap that is still
    // travelling reads as a gap that is not there yet, and the plugin
    // scrolls the scene to compensate for a push that was about to
    // happen anyway. Instant also matches Android, where the window
    // resize has never been animated.
    onBottomGapChanged: keyboardSettle.kick()

    // The gap is not the only thing that makes the platform reconsider.
    // QIOSInputContext re-runs scrollToCursor() whenever the text cursor
    // moves (Qt::ImCursorRectangle, and nothing else in the query set),
    // and the composer moves it without the keyboard, the window or the
    // gap changing at all: swiping a message to reply grows MessageInput
    // by the reply banner's height and nudges the text area down with it
    // (qml/components/MessageInput.qml, _bannerHeight and inputCore's
    // topMargin). bottomGap is identical either side of that, so none of
    // the four triggers above fired and the cadence never ran.
    //
    // Qt does ask the platform once by itself — republishing the cursor
    // rectangle is what raises this signal in the first place — and that
    // single ask is the problem rather than the cure: it lands DURING
    // the layout pass that moved the cursor, which is the moment the
    // comment on the Timer below is about. The plugin answers from a
    // half-moved layout, keeps the answer, and nothing afterwards asks
    // it again or re-reads how far it translated the scene. When the
    // answer was to translate, that is the whole channel area — header
    // included — sitting off the top of the screen until the next time
    // the keyboard or the window happens to change.
    //
    // Kicks the SAME cadence rather than doing anything of its own: the
    // fix is to let the existing convergence run at a moment it was
    // missing, not to add a second correction that could fight it.
    Connections {
        target: mobileKeyboard
        function onCursorMoved() { keyboardSettle.kick(); }
    }

    // The platform recomputes its scroll from whatever it sees when
    // asked, so asking once — before the QML layout pass, before the
    // scene graph sync that republishes the cursor rectangle, and long
    // before the keyboard has finished its own ~250ms slide — proves
    // nothing. Ask across that whole window instead and let it converge.
    Timer {
        id: keyboardSettle
        interval: 50
        repeat: true
        property int ticksLeft: 0
        function kick() { ticksLeft = 8; restart(); }
        onTriggered: {
            mobileKeyboard.settle(root._keyboardState());
            if (--ticksLeft <= 0) stop();
        }
    }

    // What gets logged next to the platform's own numbers under
    // `bsfchat.mobile.keyboard`. This is the only place the real values
    // can be seen: the keyboard rectangle's units differ per platform and
    // the insets belong to the device, so neither can be checked by
    // reading this file.
    function _keyboardState() {
        var kr = Qt.inputMethod.keyboardRectangle;
        var cr = Qt.inputMethod.cursorRectangle;
        return {
            "imVisible":  Qt.inputMethod.visible,
            // Position is NOT trustworthy — the platform converts this
            // rectangle through its own translated layer, so the y moves
            // with the scroll. Logged anyway precisely so that stays
            // visible. Only the size is load-bearing.
            "kbRect":     Math.round(kr.x) + "," + Math.round(kr.y)
                          + "," + Math.round(kr.width) + "x" + Math.round(kr.height),
            "kbScale":    (kr.width > 0 ? (root.width / kr.width).toFixed(3) : "n/a"),
            "kbHeight":   root.keyboardHeight,
            // The actual input to the platform's own decision, in Qt
            // window coordinates. If this is above the keyboard's true
            // top and it still scrolls, the containment test is comparing
            // spaces that do not line up.
            "curRect":    Math.round(cr.x) + "," + Math.round(cr.y)
                          + "," + Math.round(cr.width) + "x" + Math.round(cr.height),
            "push":       root.keyboardPush,
            "bottomGap":  root.bottomGap,
            "insetsTRBL": root.topInset + "/" + root.rightInset + "/"
                          + root.bottomInset + "/" + root.leftInset,
            "window":     Math.round(root.width) + "x" + Math.round(root.height),
            // Where the window sits on the screen, which is the offset
            // between the two coordinate spaces above.
            "winOrigin":  Math.round(root.x) + "," + Math.round(root.y),
            "screen":     Math.round(Screen.width) + "x" + Math.round(Screen.height),
            "dpr":        Screen.devicePixelRatio
        };
    }

    // Android hardware-back should cascade through the UI: close the
    // nearest drawer/popup, not blow past everything and quit the
    // app. Qt 6 fires Keys.onBackPressed on ApplicationWindow for
    // the Android hardware-back gesture. We intercept and dispatch.
    onClosing: (close) => {
        // Cascade: thread panel → right drawer → left drawer → modal
        // popups → flip out of voice-room view → default back-to-OS.
        // We don't leave the voice channel on back — the user can
        // keep listening while reading a text channel or another
        // app foreground — only the full-screen voice VIEW closes.
        if (threadPanelOpen()) {
            close.accepted = false;
            closeThread();
        } else if (rightDrawer.opened) {
            close.accepted = false;
            rightDrawer.close();
        } else if (leftDrawer.opened) {
            close.accepted = false;
            leftDrawer.close();
        } else if (searchPopupGlobal.opened) {
            close.accepted = false;
            searchPopupGlobal.close();
        } else if (serverManager.viewingDms
                   && (!serverManager.activeServer
                       || !serverManager.activeServer.activeRoomId)) {
            // DM view with no DM selected → back to normal
            // channel view; matches the "back unwinds DM mode"
            // expectation when there's no active conversation.
            close.accepted = false;
            serverManager.setViewingDms(false);
        } else if (reportDialogGlobal.opened) {
            close.accepted = false;
            reportDialogGlobal.close();
        } else if (deleteAccountGlobal.opened) {
            // Back cancels it, which also abandons any UIA challenge — see
            // DeleteAccountDialog.onClosed. Nothing is deleted by leaving.
            close.accepted = false;
            deleteAccountGlobal.close();
        } else if (blockedUsersGlobal.opened) {
            close.accepted = false;
            blockedUsersGlobal.close();
        } else if (clientSettingsGlobal.opened) {
            close.accepted = false;
            clientSettingsGlobal.close();
        } else if (userSettingsGlobal.opened) {
            close.accepted = false;
            userSettingsGlobal.close();
        } else if (serverManager.activeServer
                   && serverManager.activeServer.viewingVoiceRoom) {
            close.accepted = false;
            serverManager.activeServer.setActiveRoom(
                serverManager.activeServer.activeRoomId);
        }
    }
    // ThreadPanel doesn't have a global id to poke — use a helper.
    function threadPanelOpen() {
        return chatView && chatView.threadPanelOpen
            ? chatView.threadPanelOpen() : false;
    }
    function closeThread() {
        if (chatView && chatView.closeThread) chatView.closeThread();
    }

    // Reactive emptiness check — `servers.rowCount` is a function on
    // QAbstractListModel, not a property, so comparing directly
    // always reads as truthy. Poll via an invocation bound to
    // ListView.count on a hidden Instantiator so it updates live.
    property int _serverCount: 0
    Instantiator {
        active: serverManager && serverManager.servers
        model: serverManager ? serverManager.servers : null
        delegate: QtObject {}
        onObjectAdded: root._serverCount = count
        onObjectRemoved: root._serverCount = count
        onModelChanged: root._serverCount = model ? model.rowCount() : 0
    }
    readonly property bool _noServers: _serverCount === 0

    // A server is connected, has finished its first sync, and still has no
    // channels at all. Distinct from "no channel is selected", which is what
    // the empty-state page said in both cases — and on a server with nothing
    // in it, "tap the menu button to pick a server and channel" sends the
    // reader to an empty list and leaves them there.
    //
    // GATED ON initialSyncComplete, and that gate is the whole difficulty. An
    // empty room list before the first sync looks exactly like an empty
    // server, so without it every cold start would flash "No channels yet"
    // for a round trip — trading a rare wrong message for a common one.
    // Waiting for a channel to ARRIVE is not an alternative: the list is a
    // snapshot that only signals when it changes, so a server that has always
    // had zero channels never emits anything to wait for.
    //
    // Sums the channels in every category, because an empty category is still
    // nothing to open. The desktop shell asks the same question through
    // TimelineOverlay.emptyStateKind's `channelCount`, and passes `undefined`
    // before the first sync for the same reason.
    readonly property bool _noChannels: {
        var s = serverManager.activeServer;
        if (!s || !s.initialSyncComplete) return false;
        var groups = s.categorizedRooms || [];
        for (var i = 0; i < groups.length; i++)
            if ((groups[i].channels || []).length > 0) return false;
        return true;
    }

    // Every global popup positions itself against THIS item rather than
    // against Overlay.overlay directly. A Popup's `parent` is only its
    // positioning frame — the popup item itself still lives in the
    // overlay, so the modal dim still covers the whole window — which
    // means shrinking the frame is all it takes for `anchors.centerIn:
    // parent` (LoginDialog, SearchPopup, ReportDialog, …) to centre in
    // what the user can actually see — above the keyboard and inside the
    // notch — without every one of those files growing its own copy of
    // the arithmetic. On Android the window resize does most of this
    // already; on iOS nothing did, so the sign-in dialog, which is the
    // first screen a reviewer sees, centred its password field behind
    // the keyboard.
    Item {
        id: popupSurface
        parent: Overlay.overlay
        anchors.fill: parent
        anchors.topMargin: root.topInset
        anchors.leftMargin: root.leftInset
        anchors.rightMargin: root.rightInset
        anchors.bottomMargin: root.bottomGap
    }

    // Toast host for every subsystem — reachable via Window.window.toast().
    ToastHost { id: toastHostGlobal; parent: popupSurface }
    // Link / attachment confirmations; this shell has no mediaOpenFailed
    // toast of its own, so the prompts host carries it.
    ExternalOpenPrompts { popupParent: popupSurface; toastMediaFailures: true }
    // ToastHost's API is toast()/info()/success()/warn()/error(). This
    // called a `show()` that has never existed, so EVERY toast on mobile
    // threw a TypeError and nothing was ever shown (U-C2). Kept
    // name-for-name in step with main.qml:471-475 so a call site written
    // against one shell works in the other.
    function toast(t, kind)  { toastHostGlobal.toast(t, kind || "info"); }
    function toastInfo(t)    { toastHostGlobal.info(t); }
    function toastSuccess(t) { toastHostGlobal.success(t); }
    function toastWarn(t)    { toastHostGlobal.warn(t); }
    function toastError(t)   { toastHostGlobal.error(t); }

    // Upload, save, notification-level, open-file and voice failures. The
    // desktop shell had these and this one did not, so on a phone each of
    // them failed in silence.
    ConnectionErrorToasts { toaster: root }

    // ── Top bar ──────────────────────────────────────────────────
    // Minimal: channel name + burger (drawers). Title taps open the
    // channel list drawer; the avatar on the right opens the member
    // list drawer. The bar's background extends up behind the status
    // bar / notch (height includes topInset) while its CONTENT is
    // inset by it, so the cutout sits on Theme.bg1 rather than on the
    // wallpaper-coloured window background. Left/right insets matter
    // in landscape, where the notch eats one side of the screen.
    header: Rectangle {
        color: Theme.bg1
        height: 48 + root.topInset

        Rectangle {
            anchors.bottom: parent.bottom
            width: parent.width; height: 1; color: Theme.line
        }

        RowLayout {
            anchors.fill: parent
            anchors.topMargin: root.topInset
            // Theme.mobileGutter, not s4 — the header, the timeline and
            // the composer are all full-width surfaces on a phone and all
            // three now keep the same margin clear of the display's
            // rounded corners. See the token's comment for the arithmetic.
            // The insets are additive rather than alternative: the gutter
            // clears the corner radius, the inset clears a landscape
            // notch, and a device can present both.
            anchors.leftMargin: Theme.mobileGutter + root.leftInset
            anchors.rightMargin: Theme.mobileGutter + root.rightInset
            spacing: Theme.sp.s3

            // Burger → left drawer
            Rectangle {
                Layout.preferredWidth: Theme.touchTarget
                Layout.preferredHeight: Theme.touchTarget
                radius: Theme.r1
                color: burgerMouse.pressed ? Theme.bg3 : "transparent"
                // TalkBack / VoiceOver read this as "Channels, button".
                // Role=Button + name + clickable onPressAction gives
                // screen-reader users a usable navigation target.
                Accessible.role: Accessible.Button
                Accessible.name: qsTr("Channels")
                Accessible.description: qsTr("Open the server and channel drawer")
                Accessible.onPressAction: leftDrawer.open()
                Icon { anchors.centerIn: parent; name: "menu"; size: 20; color: Theme.fg0 }
                MouseArea {
                    id: burgerMouse
                    anchors.fill: parent
                    onClicked: leftDrawer.open()
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 0
                Text {
                    textFormat: Text.PlainText
                    text: {
                        var s = serverManager.activeServer;
                        // In-DM always takes priority — the title
                        // shows the peer you're talking to.
                        if (s && s.activeRoomId
                            && s.isDirectRoom && s.isDirectRoom(s.activeRoomId)) {
                            return "@" + s.directRoomPeer(s.activeRoomId);
                        }
                        // DM view with nothing selected yet — show
                        // the section title so the user knows why
                        // they don't see channels.
                        if (serverManager.viewingDms) return "Direct Messages";
                        if (!s || !s.activeRoomId) return "BSFChat";
                        var n = s.roomListModel
                            ? s.roomListModel.roomDisplayName(s.activeRoomId)
                            : s.activeRoomId;
                        return "#" + n;
                    }
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.lg
                    font.weight: Theme.fontWeight.semibold
                    color: Theme.fg0
                    elide: Text.ElideRight
                    Layout.fillWidth: true
                }
                Text {
                    textFormat: Text.PlainText
                    text: serverManager.activeServer
                        ? serverManager.activeServer.serverName : ""
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.xs
                    color: Theme.fg3
                    visible: text.length > 0
                    Layout.fillWidth: true
                    elide: Text.ElideRight
                }
            }

            Rectangle {
                Layout.preferredWidth: Theme.touchTarget
                Layout.preferredHeight: Theme.touchTarget
                radius: Theme.r1
                color: membersMouse.pressed ? Theme.bg3 : "transparent"
                Accessible.role: Accessible.Button
                Accessible.name: qsTr("Members")
                Accessible.description: qsTr("Open the member list")
                Accessible.onPressAction: rightDrawer.open()
                Icon { anchors.centerIn: parent; name: "users"; size: 20; color: Theme.fg0 }
                MouseArea {
                    id: membersMouse
                    anchors.fill: parent
                    onClicked: rightDrawer.open()
                }
            }

            Rectangle {
                Layout.preferredWidth: Theme.touchTarget
                Layout.preferredHeight: Theme.touchTarget
                radius: Theme.r1
                color: overflowMouse.pressed ? Theme.bg3 : "transparent"
                // The desktop scatters these across a chat-header cluster
                // and a footer gear, neither of which exists here, so this
                // one unlabelled glyph is the only way to reach settings,
                // search or sign out on a phone.
                Accessible.role: Accessible.Button
                Accessible.name: qsTr("More")
                Accessible.description: qsTr("Settings, search and sign out")
                Accessible.onPressAction: overflowMenu.popup(
                    overflowMouse.parent,
                    overflowMouse.parent.width - 200,
                    overflowMouse.parent.height)
                Icon {
                    anchors.centerIn: parent
                    name: "more-horizontal"
                    size: 20
                    color: Theme.fg0
                }
                MouseArea {
                    id: overflowMouse
                    anchors.fill: parent
                    onClicked: overflowMenu.popup(parent, parent.width - 200, parent.height)
                }

                // Overflow menu: settings, search, sign out. Adds back
                // the entry points that the desktop version scatters
                // across chat-header buttons + footer gear — none of
                // which are visible on mobile.
                Menu {
                    id: overflowMenu
                    background: Rectangle {
                        color: Theme.bg1
                        radius: Theme.r2
                        border.color: Theme.line
                        border.width: 1
                        implicitWidth: 200
                    }

                    component OverflowItem: MenuItem {
                        id: omi
                        implicitHeight: 40
                        // One annotation for every item in the menu; the
                        // item's own text is what a sighted user reads.
                        Accessible.role: Accessible.MenuItem
                        Accessible.name: omi.text
                        Accessible.onPressAction: if (omi.enabled) omi.triggered()
                        property string iconName: ""
                        contentItem: RowLayout {
                            spacing: Theme.sp.s3
                            Icon {
                                name: omi.iconName
                                size: 14
                                color: omi.hovered ? Theme.fg0 : Theme.fg2
                                Layout.leftMargin: Theme.sp.s3
                            }
                            Text {
                                textFormat: Text.PlainText
                                text: omi.text
                                Accessible.ignored: true
                                font.family: Theme.fontSans
                                font.pixelSize: Theme.fontSize.md
                                color: Theme.fg0
                                Layout.fillWidth: true
                                verticalAlignment: Text.AlignVCenter
                            }
                        }
                        background: Rectangle {
                            color: omi.hovered ? Theme.bg2 : "transparent"
                            radius: Theme.r1
                        }
                    }

                    OverflowItem {
                        text: {
                            var s = serverManager.activeServer;
                            if (!s) return "Set status…";
                            var msg = s.selfStatusMessage();
                            return msg && msg.length > 0
                                ? "Status: " + msg : "Set status…";
                        }
                        iconName: "smile"
                        onTriggered: root.openStatusPicker()
                    }
                    OverflowItem {
                        text: "Direct messages"
                        iconName: "at"
                        onTriggered: root.openDirectMessages()
                    }
                    OverflowItem {
                        text: "Search messages"
                        iconName: "search"
                        onTriggered: root.openSearch()
                    }
                    // The desktop chat header carries a pin button; that
                    // whole header is hidden on mobile, which left the
                    // pinned list — and the only unpin control anywhere in
                    // the app — with no way in on a phone.
                    OverflowItem {
                        text: "Pinned messages"
                        iconName: "pin"
                        enabled: serverManager.activeServer !== null
                              && serverManager.activeServer.activeRoomId !== ""
                        onTriggered: root.openPinnedMessages()
                    }
                    OverflowItem {
                        text: "Client settings"
                        iconName: "settings"
                        onTriggered: root.openClientSettings()
                    }
                    OverflowItem {
                        text: "Your profile"
                        iconName: "at"
                        onTriggered: root.openUserSettings()
                    }

                    MenuSeparator { }

                    // Switch server / add another account. Opens the
                    // same LoginDialog used on first launch; users
                    // can pick an existing server from the list or
                    // add a new one without having to sign out first.
                    OverflowItem {
                        text: "Switch server…"
                        iconName: "forward"
                        // The server rail lives in the left drawer; this
                        // opened the add-a-server dialog instead (audit 3).
                        onTriggered: leftDrawer.open()
                    }

                    // The same act once you already have a server: someone
                    // hands you an address for a second one. Its own item
                    // rather than a step inside "Switch server…" — on a
                    // phone every step inside a dialog is a step somebody
                    // does not find.
                    OverflowItem {
                        text: "Join a server by address…"
                        iconName: "plus"
                        onTriggered: root.openJoinByAddress()
                    }

                    // Sign out of the active server. Preserves saved
                    // credentials for other servers — we remove just
                    // the current one. Confirmed first (U-1): one tap in a
                    // menu used to forget the server outright.
                    OverflowItem {
                        text: "Sign out"
                        iconName: "phone-off"
                        enabled: serverManager.activeServerIndex >= 0
                        onTriggered: {
                            var idx = serverManager.activeServerIndex;
                            if (idx < 0) return;
                            var s = serverManager.activeServer;
                            signOutConfirm.openFor(
                                idx, s ? (s.serverName || s.serverUrl) : "", true);
                        }
                    }
                }
            }
        }
    }

    // ── Main content ─────────────────────────────────────────────
    // Three surfaces can own the main column, and exactly one of them
    // ever does: the message timeline, the voice room (reached by
    // tapping the voice channel, the VoiceStatusCard, or the VoiceDock),
    // and the shell's own empty state promoting the user to open the
    // drawer.
    //
    // They are three PAGES OF ONE StackLayout rather than a stack of
    // items with visibility rules, and that is load-bearing. The empty
    // state used to be a sibling of the layout reading `!chatView.visible`
    // — but a StackLayout writes `visible` on every child each time
    // currentIndex changes, so that expression meant "the chat page is
    // not on top", which is also true while the voice room is up. The
    // owner's Pixel 6 Pro photographed the result on 2026-09-24: "No
    // channel selected" composited across two participants' live video.
    // The same pair of lines failed the other way round too — the
    // layout's write does not kill MessageView's own `visible:` binding,
    // so a channel arriving while the voice view was showing re-fired it
    // and painted the timeline over the video. Pages can do neither: the
    // layout is the only writer and it shows exactly one.
    //
    // See qml/js/MainSurface.js and tests/qml/tst_mainsurface.qml.
    Rectangle {
        id: mainArea
        anchors.fill: parent
        // This is where the keyboard push lands: shrinking the content
        // area from the bottom lifts the composer (and the thread
        // composer, and the VoiceDock) clear of the keyboard, rather than
        // leaving Qt's iOS fallback to scroll the entire root view — which
        // takes the header off the top of the screen with it.
        anchors.bottomMargin: root.bottomGap
        anchors.leftMargin: root.leftInset
        anchors.rightMargin: root.rightInset
        color: Theme.bg0

        ColumnLayout {
            anchors.fill: parent
            spacing: 0

            // Connection / sync / re-auth strip, ABOVE the page swap.
            //
            // A ROW of this column, not an item anchored over it. It used to
            // be the first row inside MessageView, which is page 0 of the
            // StackLayout below — so the layout hid it along with the
            // timeline and a user in a call was told nothing when their
            // session expired or the socket dropped. Hoisted here it is on
            // screen whichever of the three surfaces is showing.
            //
            // It must stay a row. Anchoring it over the column would put it
            // in exactly the position the empty state was in on 2026-09-24,
            // compositing over live video; see the block comment below and
            // qml/js/MainSurface.js.
            ConnectionBanner { }

            StackLayout {
                id: mainStack
                Layout.fillWidth: true
                Layout.fillHeight: true

                // A plain snapshot, built here so the binding's dependencies
                // are the two property reads below rather than something a
                // shared .js file did out of sight. Same shape and same
                // reasoning as ChannelList's `selectionView`.
                readonly property var surfaceView: {
                    var s = serverManager.activeServer;
                    if (!s) return null;
                    return {
                        activeRoomId: s.activeRoomId,
                        viewingVoiceRoom: s.viewingVoiceRoom
                    };
                }
                currentIndex: MainSurface.mainPage(surfaceView)

                // NOTHING in here may carry its own `visible:`. The layout
                // owns that property on its children, and a second writer is
                // exactly the bug described above. Enforced by
                // theMobileMainColumnHasExactlyOneWriter() in
                // tests/test_qml_hygiene.cpp.
                MessageView { id: chatView }
                VoiceRoom { id: voiceRoomView }

                // The empty state, now a page like the other two. Wrapped in
                // a bare Item so the StackLayout sizes IT and the content
                // centres inside — otherwise the layout would stretch the
                // ColumnLayout to fill the column and the centring would be
                // done by the column, not by the text.
                Item {
                    id: emptyStatePage

                    ColumnLayout {
                        anchors.centerIn: parent
                        spacing: Theme.sp.s5
                        Icon {
                            name: (_noServers || _noChannels) ? "plus" : "hash"
                            size: 48
                            color: Theme.fg3
                            Layout.alignment: Qt.AlignHCenter
                        }
                        Text {
                            textFormat: Text.PlainText
                            text: _noServers
                                ? "No servers yet"
                                : _noChannels
                                    ? "No channels yet"
                                    : "No channel selected"
                            font.family: Theme.fontSans
                            font.pixelSize: Theme.fontSize.xl
                            font.weight: Theme.fontWeight.semibold
                            color: Theme.fg1
                            Layout.alignment: Qt.AlignHCenter
                        }
                        Text {
                            textFormat: Text.PlainText
                            text: _noServers
                                ? "Sign in with your BSFChat ID, or join a server by the "
                                  + "address whoever runs it gave you."
                                : _noChannels
                                    ? "This server doesn't have any channels yet. Open the "
                                      + "channel list to add the first one."
                                    : "Tap the menu button to pick a server and channel."
                            font.family: Theme.fontSans
                            font.pixelSize: Theme.fontSize.md
                            color: Theme.fg3
                            Layout.alignment: Qt.AlignHCenter
                            horizontalAlignment: Text.AlignHCenter
                            // Off the PAGE, not off `parent`: parent here is
                            // the ColumnLayout, whose width is its children's
                            // implicit width, so the old `parent.width * 0.8`
                            // was a width that depended on itself.
                            Layout.preferredWidth: Math.min(emptyStatePage.width * 0.8, 320)
                            wrapMode: Text.WordWrap
                        }
                        // Re-open the login dialog — first-launch opens it via
                        // Component.onCompleted but if it closes we need a way
                        // back in that doesn't require a force-quit.
                        //
                        // TWO buttons, not one behind the other. This screen is what a
                        // store reviewer sees on a fresh install if they dismiss the
                        // dialog, and "join a server by address" was, until now,
                        // reachable only through a text link inside it. It is the
                        // product's central act on a self-hosted chat system; it gets
                        // a button.
                        //
                        // These two `visible:`s are on grandchildren of the
                        // layout, not on a page, so they are not the second
                        // writer the comment above warns about.
                        Button {
                            id: signInCta
                            // The whole screen on a fresh install. If this
                            // is unnamed there is no app.
                            Accessible.role: Accessible.Button
                            Accessible.name: qsTr("Sign in with BSFChat ID")
                            Accessible.onPressAction: signInCta.clicked()
                            visible: _noServers
                            text: "Sign in with BSFChat ID"
                            Layout.alignment: Qt.AlignHCenter
                            onClicked: root.openLoginDialog()
                            contentItem: Text {
                                textFormat: Text.PlainText
                                text: parent.text
                                font.family: Theme.fontSans
                                font.pixelSize: Theme.fontSize.md
                                font.weight: Theme.fontWeight.semibold
                                color: Theme.onAccent
                                horizontalAlignment: Text.AlignHCenter
                                verticalAlignment: Text.AlignVCenter
                            }
                            background: Rectangle {
                                color: signInCta.hovered ? Theme.accentDim : Theme.accent
                                radius: Theme.r2
                                implicitWidth: 240
                                implicitHeight: Theme.touchTarget
                            }
                        }
                        Button {
                            id: emptyJoinByAddressCta
                            Accessible.role: Accessible.Button
                            Accessible.name: qsTr("Join a server by address")
                            Accessible.description: qsTr("For a server you already have the address of")
                            Accessible.onPressAction: emptyJoinByAddressCta.clicked()
                            visible: _noServers
                            text: "Join a server by address"
                            Layout.alignment: Qt.AlignHCenter
                            onClicked: root.openJoinByAddress()
                            contentItem: Text {
                                textFormat: Text.PlainText
                                text: parent.text
                                font.family: Theme.fontSans
                                font.pixelSize: Theme.fontSize.md
                                font.weight: Theme.fontWeight.semibold
                                color: Theme.fg0
                                horizontalAlignment: Text.AlignHCenter
                                verticalAlignment: Text.AlignVCenter
                            }
                            background: Rectangle {
                                color: emptyJoinByAddressCta.hovered ? Theme.bg3 : "transparent"
                                border.color: Theme.accent
                                border.width: 1
                                radius: Theme.r2
                                implicitWidth: 240
                                implicitHeight: Theme.touchTarget
                            }
                        }
                        // The way out of an empty server, and the counterpart
                        // of the two above: this page is a dead end without a
                        // control on it, and on a phone the channel list — and
                        // the "+" that creates one — is behind a drawer the
                        // reader has no reason to think contains anything.
                        //
                        // It opens the DRAWER rather than the create prompt.
                        // The prompt is a Popup inside ChannelList, which
                        // lives in that drawer, so driving it from out here
                        // would mean opening a popup in a closed container.
                        // The "+" beside CHANNELS is the first thing in the
                        // drawer and is an ordinary tap target, not a hover or
                        // right-click affordance.
                        //
                        // A grandchild of the layout, like the two above, so
                        // its `visible:` is not the second writer that
                        // theMobileMainColumnHasExactlyOneWriter() forbids.
                        Button {
                            id: emptyOpenChannelsCta
                            Accessible.role: Accessible.Button
                            Accessible.name: qsTr("Open channel list")
                            Accessible.onPressAction: emptyOpenChannelsCta.clicked()
                            visible: !_noServers && _noChannels
                            text: "Open channel list"
                            Layout.alignment: Qt.AlignHCenter
                            onClicked: leftDrawer.open()
                            contentItem: Text {
                                textFormat: Text.PlainText
                                text: parent.text
                                font.family: Theme.fontSans
                                font.pixelSize: Theme.fontSize.md
                                font.weight: Theme.fontWeight.semibold
                                color: Theme.onAccent
                                horizontalAlignment: Text.AlignHCenter
                                verticalAlignment: Text.AlignVCenter
                            }
                            background: Rectangle {
                                color: emptyOpenChannelsCta.hovered ? Theme.accentDim : Theme.accent
                                radius: Theme.r2
                                implicitWidth: 240
                                implicitHeight: Theme.touchTarget
                            }
                        }
                    }
                }
            }

            // Persistent VoiceDock — only rendered while connected to
            // a voice channel. Gives the user a one-tap mute/deafen
            // target and a way to flip back to the chat view.
            VoiceDock {
                Layout.fillWidth: true
                // From the tap (voiceConnecting), so the join is acknowledged
                // before the server has answered.
                visible: serverManager.activeServer
                      && (serverManager.activeServer.inVoiceChannel
                          || serverManager.activeServer.voiceConnecting)
            }
        }
    }

    // ── Left drawer: servers + channels ──────────────────────────
    Drawer {
        id: leftDrawer
        // A drawer that opens without moving focus leaves a screen
        // reader parked on the timeline behind it, reading a surface
        // the user can no longer touch. docs/accessibility.md §9.
        // On the Drawer (a Popup), which Qt warns about and supports
        // anyway — see docs/accessibility.md §11.
        Accessible.role: Accessible.Dialog
        Accessible.name: qsTr("Servers and channels")
        onOpened: leftDrawer.forceActiveFocus()
        width: Math.min(root.width * 0.85, 340)
        height: root.height
        edge: Qt.LeftEdge
        // Swipe-from-edge gesture area — Qt's Drawer defaults to a
        // 20-px hot edge which feels natural.

        // A drawer covers the whole window height, notch included, so it
        // carries its own safe-area padding: without it the first server
        // tile in the rail sits under the Dynamic Island and the last
        // channel row under the home indicator. Padding rather than
        // margins so the background still paints edge to edge.
        topPadding: root.topInset
        bottomPadding: root.bottomInset
        leftPadding: root.leftInset
        rightPadding: 0

        background: Rectangle { color: Theme.bg1 }

        RowLayout {
            anchors.fill: parent
            spacing: 0

            // Server rail — reused as-is (72px wide).
            ServerSidebar {
                Layout.preferredWidth: Theme.layout.serverRailW
                Layout.fillHeight: true
            }

            // Channel list — reused as-is.
            ChannelList {
                Layout.fillWidth: true
                Layout.fillHeight: true
            }
        }

        // Auto-close after the user picks a channel so they drop
        // straight into the chat. Binding-as-trigger: cache the
        // last seen activeRoomId and close when it changes. More
        // reliable than Connections{} which wasn't firing here —
        // likely because `serverManager.activeServer` is a
        // property whose changes re-target the Connections without
        // re-wiring activeRoomIdChanged.
        property string _lastRoom: ""
        readonly property string _currentRoom: serverManager.activeServer
            ? serverManager.activeServer.activeRoomId : ""
        on_CurrentRoomChanged: {
            if (_currentRoom !== "" && _currentRoom !== _lastRoom) {
                _lastRoom = _currentRoom;
                leftDrawer.close();
            }
        }
    }

    // ── Right drawer: member list ────────────────────────────────
    Drawer {
        id: rightDrawer
        // On the Drawer (a Popup), which Qt warns about and supports
        // anyway — see docs/accessibility.md §11.
        Accessible.role: Accessible.Dialog
        Accessible.name: qsTr("Members")
        onOpened: rightDrawer.forceActiveFocus()
        width: Math.min(root.width * 0.75, 280)
        height: root.height
        edge: Qt.RightEdge
        topPadding: root.topInset
        bottomPadding: root.bottomInset
        leftPadding: 0
        rightPadding: root.rightInset
        background: Rectangle { color: Theme.bg1 }

        MemberList { anchors.fill: parent }
    }

    // Global popups — reachable via Window.window.openXyz() helpers.
    UserSettings   { id: userSettingsGlobal;   parent: popupSurface }
    ClientSettings { id: clientSettingsGlobal; parent: popupSurface }
    RoleAssignPopup { id: roleAssignGlobal;    parent: popupSurface }
    // Member-facing self-assignable role picker. Mirrored from main.qml for
    // the reason the safety surfaces below are: ChannelList's "Your Roles"
    // item is shared source, it calls Window.window.openSelfRoles(), and a
    // helper that exists on one shell only is a TypeError on the other.
    // Sized exactly like RoleAssignPopup above, which already works here.
    SelfRolePicker { id: selfRolePickerGlobal; parent: popupSurface }
    SearchPopup {
        id: searchPopupGlobal
        parent: popupSurface
        onResultActivated: (roomId, eventId) => {
            // Switches channel first — a server-side hit is usually not in the
            // room currently on screen.
            if (serverManager.activeServer)
                serverManager.activeServer.jumpToRoomEvent(roomId, eventId);
        }
    }
    StatusPicker {
        id: statusPickerGlobal
        parent: popupSurface
    }

    // ── Safety surfaces: block, report, delete account ──
    //
    // Mirrored from main.qml, name for name. These are the App Store gates
    // (guideline 1.2 user-generated content, 5.1.1(v) account deletion) and
    // this is the shell the stores actually review, so a helper that exists
    // only on the desktop side would be a TypeError exactly where it matters
    // most (U-C2).
    ReportDialog        { id: reportDialogGlobal; parent: popupSurface }
    BlockedUsersDialog  { id: blockedUsersGlobal; parent: popupSurface }
    DeleteAccountDialog { id: deleteAccountGlobal; parent: popupSurface }

    function openUserSettings()   { userSettingsGlobal.open(); }
    function openSelfRoles()      { selfRolePickerGlobal.openPicker(); }
    // "Add a server" — the empty state of a fresh install, so on a phone this
    // is the only way into the app at all. Name-for-name with main.qml.
    function openLoginDialog()    { loginDialogGlobal.open(); }
    // The product's central act on a phone: somebody gives you an address,
    // you join their server. Name-for-name with main.qml.
    function openJoinByAddress(prefill) { loginDialogGlobal.openAtAddress(prefill); }
    // bsfchat://invite/<server> for a server not in the list
    // (ServerManager::inviteLinkOpened): Add server with the address typed in.
    Connections {
        target: serverManager
        function onInviteLinkOpened(server) { root.openJoinByAddress(server); }
    }
    function openClientSettings() { clientSettingsGlobal.open(); }
    function openSearch()         { searchPopupGlobal.open(); }
    function openStatusPicker()   { statusPickerGlobal.open(); }
    // Drawer + sidebar need to be open for the DM list to be
    // visible; flipping `viewingDms` alone would leave the user
    // staring at "No channel selected" with no obvious next step.
    function openDirectMessages() {
        serverManager.setViewingDms(true);
        leftDrawer.open();
    }
    function openShortcutsDialog() { /* no-op on mobile */ }
    // Forwarded to the chat view, which owns the popover — same shape as
    // threadPanelOpen()/closeThread() above.
    function openPinnedMessages() {
        if (chatView && chatView.openPinnedMessages) chatView.openPinnedMessages();
    }
    function openRoleAssignment(userId, displayName) {
        roleAssignGlobal.openFor(userId, displayName);
    }
    // `kind` is "message" or "user". Kept name-for-name with main.qml so a
    // call site written against one shell works in the other.
    function openReportDialog(kind, userId, displayName, roomId, eventId, preview) {
        reportDialogGlobal.openFor(kind, userId, displayName, roomId, eventId, preview);
    }
    function openBlockedUsers() { blockedUsersGlobal.open(); }
    function openDeleteAccount() { deleteAccountGlobal.openForServer(); }
    // The BSFChat ID itself, not this server's account (M2-2).
    function openDeleteIdentity() { deleteAccountGlobal.openForIdentity(); }

    // showMemberList on mobile is always "the right drawer"; shim
    // the desktop-level property for components that peek at it.
    //
    // It is a BINDING, so it is read-only from the outside: assigning to
    // it (which MessageView's header button used to do) replaces the
    // binding with a static value and the drawer stops tracking it
    // forever after (U-M12). toggleMemberList drives the drawer itself.
    property bool showMemberList: rightDrawer.opened
    function toggleMemberList() {
        if (rightDrawer.opened) rightDrawer.close(); else rightDrawer.open();
    }

    // Login dialog when not authenticated to any server. Mobile builds
    // hit the same LoginDialog; the OIDC flow behind it is mobile-specific
    // in C++ (IdentityClient): iOS presents ASWebAuthenticationSession,
    // Android opens the browser and gets the redirect back through an
    // intent-filter. There is no WebView anywhere in this app — an earlier
    // version of this comment claimed one, and said the flow worked, at a
    // time when it could not complete on either platform.
    LoginDialog {
        id: loginDialogGlobal
        parent: popupSurface
    }
    RemoveServerDialog {
        id: signOutConfirm
        parent: popupSurface
    }
    // Sign in again to a password-flow server already in the drawer. This
    // shell never had one: reauthPasswordRequired went unheard, the banner
    // sat on "Signing in…" and the session stayed in Reauthenticating, where
    // every later "Sign in again" is refused. Same component as desktop.
    ReauthDialog {
        id: reauthDialogGlobal
        parent: popupSurface
    }
    Component.onCompleted: {
        if (!serverManager || !serverManager.servers
            || serverManager.servers.rowCount() === 0) {
            loginDialogGlobal.open();
        } else {
            _maybeAutoSelect();
        }
    }

    // Drop the user into a channel the moment we have one. The rule
    // (remembered channel for THIS server → first text channel → wait,
    // because sync may not have delivered the list yet) lives in
    // ServerConnection::restoreLastTextRoom, shared with the desktop
    // shell. Voice rooms are never restored: auto-rejoining voice would
    // push the user's mic onto the network the instant the app opens.
    function _maybeAutoSelect() {
        var s = serverManager ? serverManager.activeServer : null;
        if (!s) {
            if (serverManager && serverManager.activeServerIndex < 0
                && serverManager.servers
                && serverManager.servers.rowCount() > 0) {
                serverManager.setActiveServer(0);
                Qt.callLater(_maybeAutoSelect);
            }
            return;
        }
        s.restoreLastTextRoom();
    }

    // Component.onCompleted can beat the connection coming up; the
    // sync-side retry inside restoreLastTextRoom covers the rest.
    Connections {
        target: serverManager ? serverManager.activeServer : null
        ignoreUnknownSignals: true
        function onConnectedChanged() { _maybeAutoSelect(); }
    }

    // A sign-in that fails AFTER the login dialog has gone has to say so
    // somewhere, and on this shell it had nowhere to say it.
    //
    // The identity-first flow closes the dialog on identityLoginComplete —
    // the account sign-in worked and the servers are populating — and only
    // then runs the per-server BSFChat ID sign-in that produces the
    // audience-bound id_token. When THAT failed, ServerManager emitted
    // loginError and removed the connection; LoginDialog's handler set an
    // errorMessage on a dialog nobody was looking at, and the desktop shell's
    // toast fallback (main.qml) has no counterpart here. So the sidebar
    // emptied itself and the app said nothing at all — which is what the
    // owner saw on 2026-09-24 while the browser held a 403 he never got back
    // to. Mirrors main.qml's block, including the "only when the dialog is
    // not up" rule that keeps one failure to one message (D-H5).
    Connections {
        target: serverManager
        ignoreUnknownSignals: true
        // The BSFChat ID session on this device ended (expired or revoked).
        function onIdentitySessionEnded(reason) { toastWarn(reason); }
        function onCredentialsNotPersisted(message) { toastWarn(message); }
        function onLoginError(serverUrl, error) {
            // The open dialog shows only its own attempt's failures (U-5).
            if (!loginDialogGlobal.opened || !loginDialogGlobal.ownsServerUrl(serverUrl))
                root.toastError("Couldn't sign in: " + error);
        }
        function onIdentityLoginFailed(error) {
            if (!loginDialogGlobal.opened) root.toastError("BSFChat ID sign-in failed: " + error);
        }
        function onReauthFailed(index, serverUrl, error) {
            // ReauthDialog shows the password case inline; one message.
            if (!reauthDialogGlobal.opened) root.toastError("Couldn't sign in: " + error);
        }
        // Signing in with a BSFChat ID takes TWO browser trips, and the
        // second one is a surprise: the first proves who you are and fetches
        // your servers, the second is the one that produces the token for a
        // particular server — an id_token is audience-bound to exactly one
        // (identity/OidcRequest.h), so there is no way to fold them into one
        // trip. The dialog closes between them, so from the phone's side the
        // app simply threw the user back into the browser with no
        // explanation. Say what is happening before it does.
        function onIdentityLoginComplete(serverUrls) {
            if (serverUrls && serverUrls.length > 0) {
                // Servers that trust the ID sign in without a browser, so
                // "approve it in your browser" was usually untrue (audit 3).
                // The browser opens by itself for any that do need it.
                root.toastInfo(serverUrls.length === 1
                    ? "Signed in. Connecting to your server…"
                    : "Signed in. Connecting to your " + serverUrls.length + " servers…");
            }
        }
    }

    // A message in another room while the app is open, where the OS shows
    // no banner (iOS). NotificationManager decides when; this only shows it.
    Connections {
        target: typeof notificationManager !== "undefined" ? notificationManager : null
        ignoreUnknownSignals: true
        function onInAppMessage(serverIndex, roomId, title, preview) {
            toastHostGlobal.actionToast(title + ": " + preview, "info", qsTr("Open"),
                function() { serverManager.openRoom(serverIndex, roomId); });
        }
    }

    // New invites on any server (audit 3, #6).
    Connections {
        target: serverManager
        ignoreUnknownSignals: true
        function onInviteReceived(serverIndex, roomId, roomName, inviterName, isDirect) {
            root.toastInfo(isDirect
                ? qsTr("%1 wants to message you. Accept in Direct Messages.").arg(inviterName)
                : qsTr("%1 invited you to %2. Accept it in the sidebar.")
                      .arg(inviterName).arg(roomName ? "#" + roomName : qsTr("a channel")));
        }
    }

    // Send-side feedback (rate limits, permission errors, …) as
    // toasts. ServerConnection pre-formats the copy + severity.
    Connections {
        target: serverManager ? serverManager.activeServer : null
        ignoreUnknownSignals: true
        function onSendFeedback(text, kind) {
            root.toast(text, kind || "error");
        }
    }

    // Mirrors the desktop shell's handler of the same name (main.qml). A
    // sign-in that cannot reach a browser has to say so on every platform:
    // on Android that is a device with no browser able to take the
    // ACTION_VIEW, which is rare and, unreported, indistinguishable from a
    // dead button. The LoginDialog — the same component both shells use —
    // shows the link inline; this is the surface when it is not up.
    Connections {
        target: serverManager
        ignoreUnknownSignals: true
        function onBrowserOpenFailed(authUrl) {
            serverManager.copyToClipboard(authUrl);
            root.toastError("Couldn't open a browser — the sign-in link is on "
                            + "your clipboard. Paste it into a browser to finish.");
        }
    }

    // (Persisting the active text channel moved into
    // ServerConnection::setActiveRoom — same write, but on the side of
    // the boundary that also owns the restore, and reached by every path
    // that opens a channel rather than only the ones this shell sees.)

    // Android "Share to BSFChat" (M-4). Nothing is posted until the user
    // confirms on shareSheet: the share target is exported, so any app can
    // hand us a payload, and the old handler uploaded it on arrival. Files
    // reach here only as another app's content:// URI (UrlHandler +
    // core/SharePolicy.h refuse file:// and anything backed by our own
    // storage), and go up through sendSharedMediaMessage, which re-checks.
    Connections {
        target: typeof urlHandler !== "undefined" ? urlHandler : null
        // The target is null on every build without the Android share
        // intent, and non-null builds may not carry this signal — either
        // way an unguarded Connections is a hard QML error at load (U-M6).
        ignoreUnknownSignals: true
        function onSharedPayloadReceived(payload, mimeType, isFile) {
            if (isFile) return;  // files arrive as sharedFileReceived
            shareSheet.offer(false, payload, "", -1);
        }
        function onSharedFileReceived(uri, mimeType, displayName, sizeBytes) {
            shareSheet.offer(true, uri, displayName, sizeBytes);
        }
        function onShareRejected(reason) {
            root.toastError(reason);
        }
    }

    Drawer {
        id: shareSheet
        // The connection's upload ceiling (the server's m.upload.size, else
        // SharePolicy::kDefaultMaxUploadBytes). sendMediaMessage enforces it
        // again; this is so the sheet can say so before anything is read.
        readonly property real maxBytes: serverManager.activeServer
            && serverManager.activeServer.maxUploadBytes > 0
            ? serverManager.activeServer.maxUploadBytes : 50 * 1024 * 1024
        property bool isFile: false
        property string payload: ""
        property string fileName: ""
        property real sizeBytes: -1
        // The destination is pinned when the sheet opens; if the channel
        // changes underneath it, Send refuses rather than posting elsewhere.
        property var targetServer: null
        property string targetRoomId: ""
        property string targetRoomName: ""
        readonly property bool tooLarge: isFile && sizeBytes > maxBytes

        // A share that arrived before any channel was open — typically a
        // cold start, where the share intent is read before the session is
        // restored. Held here rather than refused, and offered as soon as a
        // channel is active. A newer share replaces it.
        property var pending: null
        readonly property string _readyRoomId: serverManager.activeServer
                                               && serverManager.activeServer.activeRoomId
                                               ? serverManager.activeServer.activeRoomId : ""
        on_ReadyRoomIdChanged: {
            if (pending && _readyRoomId.length > 0 && !opened) {
                var p = pending;
                pending = null;
                // Let the channel switch settle before the sheet pins it.
                Qt.callLater(function() { offer(p.file, p.value, p.name, p.size); });
            }
        }

        function offer(file, value, name, size) {
            var s = serverManager.activeServer;
            if (!s || !s.activeRoomId || s.activeRoomId.length === 0) {
                var first = pending === null;
                pending = { file: file, value: value, name: name, size: size };
                if (first)
                    root.toast(qsTr("Open a channel to send what you shared."), "info");
                return;
            }
            pending = null;
            isFile = file;
            payload = value;
            fileName = name && name.length > 0 ? name : (file ? "attachment" : "");
            sizeBytes = size;
            targetServer = s;
            targetRoomId = s.activeRoomId;
            targetRoomName = s.activeRoomName || "";
            open();
        }
        function _sizeText() {
            if (sizeBytes < 0) return "Size unknown";
            if (sizeBytes < 1024) return sizeBytes + " B";
            if (sizeBytes < 1024 * 1024) return (sizeBytes / 1024).toFixed(1) + " KB";
            return (sizeBytes / (1024 * 1024)).toFixed(1) + " MB";
        }
        function send() {
            var s = serverManager.activeServer;
            close();
            if (!s || s !== targetServer || s.activeRoomId !== targetRoomId) {
                root.toast("The channel changed — share again to post it.", "info");
                return;
            }
            if (isFile) {
                if (tooLarge) return;
                // Same two lines, in the same order, as every other site that
                // starts a composer upload — see MessageInput.noteUploadStarted
                // (U-H6: the upload's completion reaches the composer's
                // counter regardless of who started it).
                // fileName is the provider's display name, so the upload
                // is not named after the content:// id.
                s.sendSharedMediaMessage(payload, fileName);
                chatView.noteUploadStarted();
                root.toast("Uploading shared file…", "info");
            } else {
                s.sendMessage(payload);
                root.toast("Shared text posted", "success");
            }
        }
        onClosed: { payload = ""; targetServer = null; }

        // On the Drawer (a Popup) — docs/accessibility.md §11.
        Accessible.role: Accessible.Dialog
        Accessible.name: isFile ? qsTr("Send %1 to #%2?").arg(fileName).arg(targetRoomName)
                                : qsTr("Post shared text to #%1?").arg(targetRoomName)
        // Focus the way out: this posts into a channel other people read,
        // on behalf of an app the user may not have meant to trust.
        onOpened: shareCancel.forceActiveFocus()
        edge: Qt.BottomEdge
        width: root.width
        height: shareColumn.implicitHeight + Theme.sp.s4 * 2 + root.bottomInset
        modal: true
        interactive: false
        topPadding: Theme.sp.s4
        bottomPadding: Theme.sp.s4 + root.bottomInset
        leftPadding: Theme.sp.s4 + root.leftInset
        rightPadding: Theme.sp.s4 + root.rightInset
        background: Rectangle { color: Theme.bg1; radius: Theme.r3 }

        ColumnLayout {
            id: shareColumn
            anchors.left: parent.left
            anchors.right: parent.right
            spacing: Theme.sp.s3

            Text {
                Layout.fillWidth: true
                textFormat: Text.PlainText
                text: shareSheet.isFile ? "Send this file?" : "Post this text?"
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.lg
                font.weight: Theme.fontWeight.semibold
                color: Theme.fg0
                Accessible.ignored: true
            }
            Text {
                Layout.fillWidth: true
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                maximumLineCount: shareSheet.isFile ? 2 : 6
                elide: Text.ElideRight
                text: shareSheet.isFile
                      ? shareSheet.fileName + " · " + shareSheet._sizeText()
                      : shareSheet.payload
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.md
                color: Theme.fg1
                Accessible.role: Accessible.StaticText
                Accessible.name: text
            }
            Text {
                Layout.fillWidth: true
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                text: shareSheet.tooLarge
                      ? ("This file is larger than the " + Math.round(shareSheet.maxBytes / (1024 * 1024)) + " MB upload limit.")
                      : "Shared by another app. It will be posted in #"
                        + shareSheet.targetRoomName + " for everyone there to see."
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.sm
                color: shareSheet.tooLarge ? Theme.danger : Theme.fg2
                Accessible.role: Accessible.StaticText
                Accessible.name: text
            }
            RowLayout {
                Layout.alignment: Qt.AlignRight
                spacing: Theme.sp.s3
                Button {
                    id: shareCancel
                    text: "Cancel"
                    flat: true
                    Layout.preferredHeight: Theme.touchTarget
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Cancel")
                    Accessible.description: qsTr("Discard the shared item")
                    Accessible.onPressAction: shareSheet.close()
                    contentItem: Text {
                        textFormat: Text.PlainText
                        text: parent.text
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.md
                        color: Theme.fg1
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                        Accessible.ignored: true
                    }
                    background: Rectangle {
                        color: parent.pressed ? Theme.bg2 : "transparent"
                        radius: Theme.r2
                    }
                    onClicked: shareSheet.close()
                }
                Button {
                    text: "Send"
                    enabled: !shareSheet.tooLarge
                    Layout.preferredHeight: Theme.touchTarget
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Send to #%1").arg(shareSheet.targetRoomName)
                    Accessible.onPressAction: shareSheet.send()
                    contentItem: Text {
                        textFormat: Text.PlainText
                        text: parent.text
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.md
                        font.weight: Theme.fontWeight.semibold
                        color: Theme.onAccent
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                        Accessible.ignored: true
                    }
                    background: Rectangle {
                        color: parent.enabled ? Theme.accent : Theme.bg3
                        radius: Theme.r2
                    }
                    onClicked: shareSheet.send()
                }
            }
        }
    }
}
