import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window
import BSFChat

// VoiceDock (SPEC §3.5) — persistent 64h call-controls bar anchored below
// the main content. Visible only while in a voice channel.
//
// LEAVE IS ANCHORED TO THE DOCK'S RIGHT EDGE, NOT LAID OUT WITH THE REST.
// Everything else lives in a RowLayout that ends where that button begins.
// This is structural and it is the point of the arrangement, so do not
// "tidy" the button back into the control cluster.
//
// The comment that used to be here claimed this layout "never overflows
// when the main column is narrow". It was a single RowLayout with fixed
// margins, and a RowLayout neither wraps nor clips: when its children's
// preferred widths exceed the width available, it simply lays them out
// past the edge. Measured on a 412 dp Pixel 6 Pro with the full desktop
// control set, the row wanted 655 dp and the disconnect button — last
// child of the centre cluster — started at x = 569. It was 197 dp off the
// right of the screen. The owner reported a call he could not hang up.
//
// Three properties keep that from coming back, and each is load-bearing:
//
//   • the leave button's position is derived from the SCREEN EDGE, so no
//     number of controls added to its left can move it;
//   • the identity cluster is the only thing that grows, and it is the
//     only thing allowed to shrink (fillWidth on a phone, minimumWidth 0,
//     elided text), so it absorbs every squeeze;
//   • the row clips, so a future overrun is a truncated control rather
//     than one painted over the one control you always need.
//
// tests/test_qml_hygiene.cpp measures the worst-case width against the
// narrowest phone we support and fails if it stops fitting.
Rectangle {
    id: dock
    color: Theme.bg1
    implicitHeight: visible ? Theme.layout.voiceDockH : 0
    // From the click, not from the server's answer: voiceConnecting is set
    // the moment the user asks to join, so the dock itself acknowledges it.
    visible: dock.call
             && (dock.call.inVoiceChannel
                 || dock.call.voiceConnecting)

    // The server that holds the call, NOT the one being browsed: every
    // control below acts on this (audit 3 — the dock used to follow
    // activeServer, so mute and leave hit whichever server was on screen).
    readonly property var call: serverManager.callServer
    // Browsing another server (or the DM list) mid-call: the identity
    // line says where the call is and a click jumps back to it.
    readonly property bool callElsewhere: !!call
        && (call !== serverManager.activeServer || serverManager.viewingDms)

    // Top-edge divider.
    Rectangle {
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        height: 1
        color: Theme.line
    }

    // 40×40 dock button with a tintable SVG icon.
    //
    // THREE STATES, AND THE COLOUR IS THE WHOLE POINT. The owner
    // photographed this row on an iPhone with the camera running and the
    // camera button was painted the SAME RED as the disconnect button
    // immediately to its right. Red on a call bar reads as "off",
    // "muted", or "about to end something"; it was in fact saying "your
    // camera is live". A reviewer's first look at the app should not have
    // the only destructive control and the only "you are broadcasting"
    // control wearing one colour.
    //
    // The cause was that one property, `toggled`, was doing two opposite
    // jobs. Mute and deafen use it to mean "a SUPPRESSING state is
    // engaged" — red is right there, the feature of the button is that
    // something is switched off. Screen-share and camera used the same
    // property to mean "this capture is LIVE", which is the opposite kind
    // of fact and wants the opposite colour.
    //
    // So the two meanings are now two properties:
    //
    //   toggled  a suppressing state is engaged (muted, deafened)
    //            → danger tint, danger glyph
    //   active   this control's capture or transmission is LIVE
    //            (PTT held, screen share up, camera on)
    //            → accent tint, accent ring, accent glyph
    //   danger   the destructive action (disconnect)
    //            → SOLID danger fill, white glyph
    //
    // Accent-means-live is not invented here: VoiceRoom's header already
    // tints its member-strip and fullscreen toggles with Theme.accent for
    // exactly this, and the PTT button below had ALREADY had to override
    // `color` inline to escape the red — the workaround is deleted now
    // that the shared state exists. That override is also why the held
    // PTT button used to draw a Theme.danger GLYPH on a Theme.accent
    // background: it overrode the fill and could not reach the icon.
    //
    // Solid fill stays reserved for `danger`, so the one irreversible
    // control in the row remains the only one with that weight. `active`
    // deliberately settles for a tint plus a ring rather than the solid
    // accent the PTT button used to paint while held — a little less
    // shout in exchange for a row where one colour means one thing.
    component DockButton: Rectangle {
        id: btn
        property string icon: ""
        property bool   toggled: false
        property bool   active:  false
        property bool   danger:  false
        property string tooltip: ""
        property bool   enabled2: true

        // ── Accessibility ────────────────────────────────────────────
        //
        // Every control in this dock is a bare glyph. Without a name a
        // screen-reader user running a call gets five identical unnamed
        // buttons in a row, one of which hangs up.
        //
        // The default here is the tooltip, which is the label a sighted
        // user gets on hover. Every button that is a TOGGLE overrides it
        // with a stable noun plus checkable/checked, because the tooltip
        // flips wording ("Mute" → "Unmute") and a name that changes under
        // you is not a name. docs/accessibility.md §5.
        Accessible.role: Accessible.Button
        Accessible.name: btn.tooltip
        Accessible.onPressAction: if (btn.enabled2) btn.clicked()
        signal clicked()
        // Secondary action. Only the camera button uses it so far (its
        // per-share IP-privacy option); every other DockButton simply has no
        // handler and a right-click does nothing.
        signal rightClicked()

        // 44 on touch — Apple HIG / Material minimum, and these are the
        // controls a call is run from. Desktop stays at the compact 40.
        implicitWidth: Theme.isMobile ? 44 : 40
        implicitHeight: Theme.isMobile ? 44 : 40
        radius: Theme.r2
        // `danger` first, then `active`, then `toggled`: a button is never
        // meant to be two of these at once, and if a future one ever is,
        // the destructive reading must win over the reassuring one.
        color: danger     ? Theme.danger
             : active     ? Qt.rgba(Theme.accent.r, Theme.accent.g, Theme.accent.b, 0.18)
             : toggled    ? Qt.rgba(Theme.danger.r, Theme.danger.g, Theme.danger.b, 0.18)
             : hover.containsMouse && enabled2 ? Theme.bg3
             : Theme.bg2
        // The ring is what keeps `active` from reading as nothing more
        // than the hover highlight (Theme.bg3) on a phone, where there is
        // no hover to compare it against and the tint is the only
        // difference.
        //
        // The WIDTH is what switches, not the colour. A Rectangle draws
        // its border as its own band inset from the edge, so a permanent
        // `border.width: 1` with a transparent colour does not leave the
        // fill showing through — it leaves a 1px transparent ring around
        // every button in the dock. Nothing here resizes with the border
        // either: the button's size is its implicitWidth/Height and the
        // glyph is centred, so there is no layout reason to pin it.
        border.width: active ? 1 : 0
        border.color: Theme.accent
        opacity: enabled2 ? 1.0 : 0.45
        Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }

        Icon {
            anchors.centerIn: parent
            name: btn.icon
            size: 18
            color: btn.danger  ? "white"
                 : btn.active  ? Theme.accent
                 : btn.toggled ? Theme.danger
                 : Theme.fg1
        }

        MouseArea {
            id: hover
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: btn.enabled2 ? Qt.PointingHandCursor : Qt.ArrowCursor
            enabled: btn.enabled2
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            onClicked: function(mouse) {
                if (mouse.button === Qt.RightButton) btn.rightClicked();
                else btn.clicked();
            }
        }

        ToolTip.visible: hover.containsMouse && tooltip.length > 0
        ToolTip.text: tooltip
        ToolTip.delay: 500
    }

    // Hang up. Declared BEFORE the row so the row can anchor to it.
    //
    // Anchored, not laid out: its right edge is one gutter in from the
    // dock's, whatever else the dock contains. Nothing to its left can
    // push it anywhere, which is the one guarantee this control needs.
    DockButton {
        id: leaveBtn
        // Declared before the row, so paint order would put the row on top.
        // The row clips short of this button and cannot reach it, but the
        // whole point here is not depending on that arithmetic staying true.
        z: 1
        anchors.right: parent.right
        anchors.rightMargin: Theme.isMobile ? Theme.mobileGutter : Theme.sp.s7
        anchors.verticalCenter: parent.verticalCenter
        icon: "phone-off"
        danger: true
        tooltip: "Disconnect"
        // The one control in here a screen-reader user must be able to
        // find by name. It had no Accessible block at all.
        Accessible.role: Accessible.Button
        Accessible.name: qsTr("Leave voice channel")
        Accessible.description: qsTr("Disconnect from the call")
        Accessible.onPressAction: leaveBtn.clicked()
        onClicked: if (dock.call)
                       dock.call.leaveVoiceChannel()
    }

    RowLayout {
        anchors.left: parent.left
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        // Ends where the leave button begins — that button is not in this
        // layout and this layout may not reach past it.
        anchors.right: leaveBtn.left
        anchors.leftMargin: Theme.isMobile ? Theme.mobileGutter : Theme.sp.s7
        anchors.rightMargin: Theme.sp.s5
        // A RowLayout does not wrap. If the controls ever outgrow the
        // space again, they are cut off here rather than drawn over the
        // hang-up button.
        clip: true
        spacing: Theme.sp.s5

        // ─── Left cluster: self identity + connection line ──────────
        // Click-to-focus: tapping anywhere in this cluster swaps the main
        // area back to the VoiceRoom view (handy when the user wandered
        // into a text channel mid-call and wants to see the participant
        // grid again). r1 hover tint gives visual confirmation it's live.
        Rectangle {
            id: leftCluster
            Layout.alignment: Qt.AlignVCenter
            // THE compressible item. On a phone it takes the slack and
            // gives it all back again when the controls need the room —
            // down to nothing, which is correct: you are holding your own
            // phone and already know who you are. On a desktop it keeps
            // its natural width so the two spacers still centre the
            // controls exactly as before.
            Layout.fillWidth: Theme.isMobile
            Layout.minimumWidth: 0
            Layout.preferredWidth: leftClusterRow.implicitWidth + Theme.sp.s3 * 2
            Layout.maximumWidth: Theme.isMobile
                ? Number.POSITIVE_INFINITY
                : leftClusterRow.implicitWidth + Theme.sp.s3 * 2
            clip: true
            implicitHeight: leftClusterRow.implicitHeight + Theme.sp.s2 * 2
            radius: Theme.r1
            color: leftClusterHover.containsMouse && dock.call
                   && (dock.callElsewhere || !dock.call.viewingVoiceRoom)
                   ? Theme.bg2 : "transparent"
            Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }

            MouseArea {
                id: leftClusterHover
                Accessible.role: Accessible.Button
                Accessible.name: dock.callElsewhere
                    ? qsTr("In call on %1").arg(dock.call.serverName)
                    : qsTr("Show the call")
                Accessible.description: qsTr("Switches the main area back to the voice room")
                Accessible.onPressAction: serverManager.showCall()
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: dock.call
                             && (dock.callElsewhere || !dock.call.viewingVoiceRoom)
                             ? Qt.PointingHandCursor : Qt.ArrowCursor
                // Switches to the call's server first when it is not the
                // one on screen.
                onClicked: serverManager.showCall()
            }

            RowLayout {
                id: leftClusterRow
                anchors.verticalCenter: parent.verticalCenter
                anchors.left: parent.left
                anchors.leftMargin: Theme.sp.s3
                // Bounded on the right too. Anchored only on the left, this
                // row kept its full implicit width and spilled straight out
                // of the cluster that was supposed to be clipping it, so
                // the elide below never engaged.
                anchors.right: parent.right
                anchors.rightMargin: Theme.sp.s3
                spacing: Theme.sp.s3

                Rectangle {
                    Layout.preferredWidth: Theme.avatar.md
                    Layout.preferredHeight: Theme.avatar.md
                    Layout.minimumWidth: 0
                    width: Theme.avatar.md; height: Theme.avatar.md
                    // Rounded-square to match every other avatar in the
                    // app (ServerRail / MemberList / UserSettings / profile
                    // card). We were still on the circular legacy here.
                    radius: Theme.r2
                    color: Theme.senderColor(dock.call
                        ? (dock.call.userId || "") : "")
                    Text {
                        anchors.centerIn: parent
                        textFormat: Text.PlainText
                        text: {
                            if (!dock.call) return "?";
                            var n = dock.call.displayName
                                 || dock.call.userId;
                            var stripped = n.replace(/^[^a-zA-Z0-9]+/, "");
                            return (stripped.length > 0
                                    ? stripped.charAt(0) : "?").toUpperCase();
                        }
                        font.family: Theme.fontSans
                        font.pixelSize: 14
                        font.weight: Theme.fontWeight.semibold
                        color: Theme.onAccent
                    }
                }

                ColumnLayout {
                    spacing: 0
                    Layout.maximumWidth: 180
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0

                    Text {
                        // Your own name, on your own phone. It is the least
                        // informative thing in the dock and the widest, so on
                        // a phone it is the first thing to go — the channel
                        // line below it is the part that answers "which call
                        // am I in?" while you are off reading a text channel.
                        visible: !Theme.isMobile
                        textFormat: Text.PlainText
                        text: dock.call
                              ? dock.call.displayName : ""
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.base
                        font.weight: Theme.fontWeight.semibold
                        color: Theme.fg0
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                    }
                    RowLayout {
                        spacing: Theme.sp.s1
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                    // Pulsing while connecting; gone once audio is running,
                    // which is the "you are in" moment (the chime plays then).
                    Rectangle {
                        visible: !!dock.call
                                 && dock.call.voiceConnecting
                        width: 6; height: 6; radius: 3
                        color: Theme.accent
                        Layout.alignment: Qt.AlignVCenter
                        SequentialAnimation on opacity {
                            running: parent.visible
                            loops: Animation.Infinite
                            NumberAnimation { from: 1.0; to: 0.25; duration: 600 }
                            NumberAnimation { from: 0.25; to: 1.0; duration: 600 }
                        }
                    }
                    Text {
                        textFormat: Text.PlainText
                        text: {
                            var s = dock.call;
                            if (!s) return "";
                            var where = dock.callElsewhere && s.serverName
                                ? (Theme.isMobile ? " · " : " on ") + s.serverName : "";
                            // An established call whose audio dropped: say
                            // so, rather than "Connecting to" a room the
                            // user is already in.
                            if (s.voiceReconnecting && s.activeVoiceRoomId) {
                                var rn = s.roomListModel
                                         ? s.roomListModel.roomDisplayName(s.activeVoiceRoomId)
                                         : s.activeVoiceRoomId;
                                return "Reconnecting… #" + rn + where;
                            }
                            if (s.voiceConnecting) {
                                var cn = s.roomListModel
                                         ? s.roomListModel.roomDisplayName(s.voiceConnectingRoomId)
                                         : s.voiceConnectingRoomId;
                                return (Theme.isMobile ? "Connecting… #" : "Connecting to #") + cn
                                       + (Theme.isMobile ? "" : "…") + where;
                            }
                            if (!s.activeVoiceRoomId) return "";
                            var name = s.roomListModel
                                       ? s.roomListModel.roomDisplayName(s.activeVoiceRoomId)
                                       : s.activeVoiceRoomId;
                            // "Connected to #general" is three words of
                            // preamble and one word of information. On a
                            // phone the dock is only ever visible while you
                            // ARE connected, so the preamble says nothing the
                            // dock's own presence has not already said.
                            if (dock.callElsewhere)
                                return "In call on " + s.serverName + " · #" + name;
                            return (Theme.isMobile ? "#" : "Connected to #") + name;
                        }
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.xs
                        color: Theme.fg2
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                    }
                    }
                }

                // ─── The IP-privacy shield ──────────────────────────
                //
                // Shown only while the local transport policy is relay-only,
                // and it does NOT claim an address is hidden until the
                // selected candidate pair actually is relayed — that decision
                // is voice::ipExposure()'s, made in C++, and both strings
                // below arrive through a Q_PROPERTY. Nothing about how a call
                // is routed may be written here: a label composed in QML is a
                // label nothing can check, which is exactly how the media
                // badge once came to claim a protocol this client does not
                // implement. See src/voice/IpPrivacy.h.
                Rectangle {
                    // Keyed off the PROPERTY, not off whether a sibling Text
                    // happens to be rendering. It used to read
                    // `ipShieldText.text.length > 0`, which coupled the
                    // badge's existence to that one label and meant the label
                    // could not simply be hidden on a phone — it had to be
                    // squashed to zero width instead, which in turn read to
                    // the touch-target scan as somebody sizing a 0 pt button.
                    visible: dock.call
                             && dock.call.voiceIpPrivacyBadge.length > 0
                    // Icon-only on a phone. The badge's four words are what
                    // made it wide; the tap-to-open detail below carries the
                    // whole sentence either way, so the shield keeps its
                    // meaning at a third of the width rather than being cut
                    // from the one surface that answers "can they see my IP?".
                    implicitWidth: ipShieldRow.implicitWidth + Theme.sp.s3
                    Layout.minimumWidth: 0
                    // On a phone this badge is a shield glyph and nothing
                    // else — the four words are dropped for width and the
                    // sentence is behind a tap. Spoken, it can carry both
                    // at once, so the accessible name is the badge plus
                    // the whole detail. This is the client's answer to
                    // "can the other people in this call see my IP
                    // address?" and it should not be behind a gesture.
                    Accessible.role: Accessible.StaticText
                    Accessible.name: dock.call
                        ? (dock.call.voiceIpPrivacyDetail.length > 0
                            ? qsTr("%1. %2")
                                .arg(dock.call.voiceIpPrivacyBadge)
                                .arg(dock.call.voiceIpPrivacyDetail)
                            : dock.call.voiceIpPrivacyBadge)
                        : ""
                    implicitHeight: 20
                    radius: Theme.r1
                    color: Theme.accentGlow
                    Layout.alignment: Qt.AlignVCenter

                    RowLayout {
                        id: ipShieldRow
                        anchors.centerIn: parent
                        spacing: Theme.sp.s1

                        Icon {
                            name: "shield"
                            size: 12
                            color: Theme.accent
                        }
                        Text {
                            id: ipShieldText
                            // Read through the badge above, together with
                            // the detail it only hints at.
                            Accessible.ignored: true
                            visible: !Theme.isMobile
                            textFormat: Text.PlainText
                            text: dock.call
                                ? dock.call.voiceIpPrivacyBadge : ""
                            font.family: Theme.fontSans
                            font.pixelSize: 10
                            font.weight: Theme.fontWeight.semibold
                            color: Theme.accent
                        }
                    }

                    // The badge is four words; the cost is not. Same shape as
                    // the protection badge in VoiceRoom — detail verbatim from
                    // the property, `contentWidth` so it wraps instead of
                    // laying out as one screen-wide line.
                    //
                    // Tappable on touch, where nothing hovers: this badge
                    // is the client's answer to "can the other people in
                    // this call see my IP address?", and on a phone the
                    // answer itself — four words of badge — was all you
                    // could get. Same tap-to-open / tap-or-timeout-to-close
                    // treatment as VoiceRoom's protection badge.
                    MouseArea {
                        id: ipShieldHover
                        // Pins the hover tooltip open on touch. The
                        // sentence it reveals is already in the badge's
                        // name, so there is nothing here to activate.
                        Accessible.ignored: true
                        anchors.fill: parent
                        hoverEnabled: true
                        onClicked: {
                            if (!Theme.isMobile) return;
                            ipShieldPin.pinned = !ipShieldPin.pinned;
                            if (ipShieldPin.pinned) ipShieldPin.restart();
                            else ipShieldPin.stop();
                        }
                    }
                    Timer {
                        id: ipShieldPin
                        property bool pinned: false
                        interval: 8000
                        onTriggered: pinned = false
                    }
                    PlainToolTip {
                        visible: (ipShieldHover.containsMouse
                                  || ipShieldPin.pinned) && text.length > 0
                        text: dock.call
                            ? dock.call.voiceIpPrivacyDetail : ""
                        delay: 400
                        contentWidth: 320
                    }
                }
            }
        }

        // Flexible spacers — these are what centre the control cluster on a
        // desktop. Hidden on a phone: there is no slack to distribute there,
        // and the identity cluster is the thing that flexes instead.
        Item { Layout.fillWidth: true; visible: !Theme.isMobile }

        // ─── Center cluster ─────────────────────────────────────────
        RowLayout {
            spacing: Theme.sp.s3
            Layout.alignment: Qt.AlignVCenter

            // PTT mode replaces the toggle-mute button with a
            // hold-to-talk variant. The underlying ServerConnection
            // already wires setPttPressed() into the AudioEngine's
            // effective-muted state — the dock button is just a
            // chrome: press = transmit, release = silence. The
            // button tints bright-accent while held so the user
            // has a clear "you're live" signal.
            DockButton {
                id: pttBtn
                visible: appSettings
                         && appSettings.voiceMode === "ptt"
                icon: "mic"
                // `active`, not `toggled`: being held down is the one
                // moment this button is LIVE, and the inline `color`
                // override that used to be needed to escape the danger
                // tint is gone with it. It could only reach the fill, so
                // the held button drew a red glyph on an accent
                // background; DockButton now colours both.
                active: dock.call
                        && dock.call.pttPressed
                tooltip: active ? "Transmitting" : "Hold to talk"
                // Held, not pressed: `checked` here means "your voice is
                // going out right now", which is the single fact this
                // control exists to report.
                Accessible.name: qsTr("Push to talk")
                Accessible.checkable: true
                Accessible.checked: pttBtn.active
                Accessible.description: pttBtn.active
                    ? qsTr("Transmitting. Release to stop.")
                    : qsTr("Hold to transmit.")

                MouseArea {
                    anchors.fill: parent
                    onPressed: serverManager.setPttPressed(true)
                    onReleased: serverManager.setPttPressed(false)
                    // If the finger leaves the button entirely we
                    // also release — prevents a stuck-open PTT
                    // from dragging off the widget.
                    onCanceled: serverManager.setPttPressed(false)
                }
            }

            DockButton {
                visible: !(appSettings && appSettings.voiceMode === "ptt")
                icon: dock.call
                      && dock.call.voiceMuted ? "mic-off" : "mic"
                toggled: dock.call
                         && dock.call.voiceMuted
                tooltip: toggled ? "Unmute" : "Mute"
                // "Mute, checked" means muted. The noun stays put and
                // the state is the state — the tooltip's Mute/Unmute
                // flip is right for a hover label and wrong for a name.
                Accessible.name: qsTr("Mute")
                Accessible.checkable: true
                Accessible.checked: dock.call
                                    && dock.call.voiceMuted
                Accessible.description: (dock.call
                                         && dock.call.voiceMuted)
                    ? qsTr("Your microphone is off. Activate to turn it on.")
                    : qsTr("Your microphone is live. Activate to mute it.")
                Accessible.onToggleAction: if (dock.call)
                                               dock.call.toggleMute()
                onClicked: if (dock.call)
                               dock.call.toggleMute()
            }

            DockButton {
                icon: dock.call
                      && dock.call.voiceDeafened
                      ? "headphones-off" : "headphones"
                toggled: dock.call
                         && dock.call.voiceDeafened
                tooltip: toggled ? "Undeafen" : "Deafen"
                Accessible.name: qsTr("Deafen")
                Accessible.checkable: true
                Accessible.checked: dock.call
                                    && dock.call.voiceDeafened
                Accessible.description: (dock.call
                                         && dock.call.voiceDeafened)
                    ? qsTr("You cannot hear the call and nobody can hear you. Activate to rejoin the audio.")
                    : qsTr("Activate to silence the call and mute yourself.")
                Accessible.onToggleAction: if (dock.call)
                                               dock.call.toggleDeafen()
                onClicked: if (dock.call)
                               dock.call.toggleDeafen()
            }

            // Screen-share + camera context properties only get set
            // on platforms where their capture path is implemented
            // (macOS/Windows/Linux desktop + Android via its own
            // controller; not iOS). The `typeof … !== "undefined"`
            // guard hides the button cleanly on unsupported
            // platforms — see main.cpp for the platform gate.
            DockButton {
                visible: typeof screenShare !== "undefined"
                icon: "screen-share"
                tooltip: visible && screenShare.active
                    ? "Stop sharing screen"
                    : "Share screen or window…"
                // A share that is up is a live transmission, not a
                // suppressed state — accent, never the disconnect red.
                active: visible && screenShare.active
                Accessible.name: qsTr("Share screen")
                Accessible.checkable: true
                Accessible.checked: typeof screenShare !== "undefined"
                                    && screenShare.active
                Accessible.description: (typeof screenShare !== "undefined"
                                         && screenShare.active)
                    ? qsTr("You are sharing your screen. Activate to stop.")
                    : qsTr("Activate to pick a screen or window to share.")
                onClicked: {
                    if (!visible) return;
                    if (screenShare.active) {
                        screenShare.stop();
                        return;
                    }
                    // macOS has a native window/app/display picker
                    // (SCContentSharingPicker) behind showPicker();
                    // Windows/Linux get our QML picker, which lists
                    // displays (QScreenCapture) and individual
                    // windows (QWindowCapture). Always a dialog now —
                    // even one monitor leaves windows to choose from.
                    // Android: AndroidScreenShareController.showPicker()
                    // asks for MediaProjection consent and starts; the
                    // desktop dialog lists nothing there (audit 3).
                    if (Qt.platform.os === "osx" || Qt.platform.os === "android") {
                        screenShare.showPicker();
                    } else {
                        screenPickerDialog.open();
                    }
                }
                ScreenPickerDialog { id: screenPickerDialog }
                Connections {
                    target: typeof screenShare !== "undefined"
                            ? screenShare : null
                    // `dock.` is load-bearing. Connections is a QObject, not
                    // an Item, so an unqualified Window.window attaches to
                    // Connections itself — which Qt rejects ("Window.window
                    // does only support types deriving from Item") and
                    // evaluates to null. The error was then dropped on the
                    // floor: a screen-share failure raised no toast at all.
                    // Going through the dock, which is an Item, attaches it
                    // where it works.
                    function onLastErrorChanged() {
                        var err = screenShare.lastError;
                        var win = dock.Window.window;
                        if (err && err.length > 0 && win && win.toastError) {
                            win.toastError(err);
                        }
                    }
                }
            }

            DockButton {
                id: cameraBtn
                visible: typeof camera !== "undefined"
                icon: "video"
                tooltip: visible && camera.active
                    ? "Stop camera" : "Start camera"
                // The button the owner photographed. A running camera is
                // the reassuring state, and it is now the accent one.
                active: visible && camera.active
                Accessible.name: qsTr("Camera")
                Accessible.checkable: true
                Accessible.checked: typeof camera !== "undefined" && camera.active
                Accessible.description: (typeof camera !== "undefined" && camera.active)
                    ? qsTr("Your camera is on. Activate to turn it off.")
                    : qsTr("Activate to turn your camera on.")
                // Right-click is where the per-share option lives for the
                // camera. There is no camera picker to put it in — the button
                // starts the camera on click — and a second permanently
                // visible control beside an already-crowded dock buys less
                // than a menu that is there when you look for it. The default
                // still follows the global setting, so somebody who never
                // opens this menu gets exactly what they asked for in
                // Settings.
                onRightClicked: {
                    if (!visible) return;
                    cameraHideIpItem.checked =
                        camera.hideIpForShare()
                        || appSettings.voiceRelayMode === "relayOnly";
                    cameraMenu.popup();
                }

                Menu {
                    id: cameraMenu
                    MenuItem {
                        id: cameraHideIpItem
                        text: "Hide my IP address while my camera is on"
                        Accessible.role: Accessible.CheckBox
                        Accessible.name: cameraHideIpItem.text
                        Accessible.checkable: true
                        Accessible.checked: cameraHideIpItem.checked
                        Accessible.description: cameraHideIpItem.enabled
                            ? qsTr("Routes this camera share through the relay")
                            : qsTr("Unavailable: this server has no relay to use")
                        Accessible.onToggleAction: if (cameraHideIpItem.enabled)
                            cameraHideIpItem.triggered()
                        checkable: true
                        // Shown disabled with no relay to use, for the same
                        // reason the picker's switch is: an option that is
                        // simply absent explains nothing.
                        enabled: typeof camera !== "undefined"
                                 && camera.canHideIpWhileSharing()
                        onTriggered: {
                            camera.setHideIpForShare(checked);
                            // Show what is in force: it can be refused
                            // mid-camera, and the global setting wins.
                            checked = camera.hideIpForShare()
                                || appSettings.voiceRelayMode === "relayOnly";
                        }
                    }
                }

                onClicked: {
                    if (!visible) return;
                    if (camera.active) {
                        camera.stop();
                        return;
                    }
                    // The menu's value is a per-share intent, so it is pushed
                    // fresh at every start rather than only when the menu item
                    // is clicked: a user who has never opened the menu still
                    // gets their global setting honoured here.
                    camera.setHideIpForShare(
                        cameraHideIpItem.checked
                        || appSettings.voiceRelayMode === "relayOnly");
                    // Mobile: ask for CAMERA runtime perm before the
                    // first start. Desktop's hasCamera() short-
                    // circuits to true so this branch is free there.
                    if (Theme.isMobile
                        && typeof androidPerms !== "undefined"
                        && !androidPerms.hasCamera()) {
                        var once = null;
                        once = function(granted) {
                            androidPerms.cameraResult.disconnect(once);
                            if (granted) {
                                camera.start();
                            } else if (dock.Window.window
                                       && dock.Window.window.toastError) {
                                dock.Window.window.toastError(
                                    "Camera permission is required.");
                            }
                        };
                        androidPerms.cameraResult.connect(once);
                        androidPerms.requestCamera();
                        return;
                    }
                    camera.start();
                }
                Connections {
                    target: typeof camera !== "undefined" ? camera : null
                    // Same as the screen-share Connections above: the window
                    // has to be reached through an Item, or it is null here.
                    function onLastErrorChanged() {
                        var err = camera.lastError;
                        var win = dock.Window.window;
                        if (err && err.length > 0 && win && win.toastError) {
                            win.toastError(err);
                        }
                    }
                }
            }

        }

        Item { Layout.fillWidth: true; visible: !Theme.isMobile }

        // ─── Right cluster: mic level meter ─────────────────────────
        // Six 3 px bars. Informative on a desktop you are sitting back
        // from; on a phone it is 38 dp of decoration competing with the
        // hang-up button, and the mute control already carries the state
        // that matters.
        RowLayout {
            visible: !Theme.isMobile
            spacing: Theme.sp.s1
            Layout.alignment: Qt.AlignVCenter

            Repeater {
                model: 6
                delegate: Rectangle {
                    required property int index
                    width: 3
                    height: 10 + index * 2
                    radius: 1.5
                    readonly property real level:
                        dock.call
                        ? dock.call.micLevel : 0
                    readonly property real threshold: (index + 1) / 7
                    color: {
                        if (dock.call
                            && dock.call.micSilent) return Theme.danger;
                        return level >= threshold ? Theme.accent : Theme.bg3;
                    }
                    Behavior on color { ColorAnimation { duration: 60 } }
                }
            }
        }
    }
}
