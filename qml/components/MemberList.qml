import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window
import BSFChat

// Member list (SPEC §3 — "memberListW 220"). Quiet bg1 surface, widely-
// tracked "MEMBERS — N" label in fg3, 32×32 avatars with rounded-square
// shape to echo the ServerRail. Names inherit the user's highest-
// positioned hoisted role's colour so role hierarchy reads at a glance.
Rectangle {
    id: memberListRoot
    color: Theme.bg1
    implicitWidth: Theme.layout.memberListW

    // Re-evaluate role lookups whenever the server's permission state
    // ticks — role assignment, role edit, role create/delete all bump
    // permissionsGeneration. Child delegate bindings depend on this so
    // they refresh in lockstep with server-side changes.
    readonly property int _gen: serverManager.activeServer
        ? serverManager.activeServer.permissionsGeneration : 0

    // Presence dots re-evaluate on every `presenceChanged` tick (sender
    // activity observed, self-status set). The underlying presenceFor()
    // lookup is a plain QMap read; this property just drives the refresh.
    property int _presenceGen: 0
    Connections {
        target: serverManager.activeServer
        ignoreUnknownSignals: true
        function onPresenceChanged() { memberListRoot._presenceGen++; }
    }
    // The 5-minute "seen recently" window is a function of wall-clock time,
    // so nothing but a tick can expire it — but it only has to tick while
    // someone is looking. Gated on visibility and on the app being active, so
    // a backgrounded or hidden member list costs nothing (U-M4). Both
    // transitions re-run the bindings on the way back in via the bump below,
    // so no decay is missed while it was stopped.
    Timer {
        id: presenceDecayTimer
        running: memberListRoot.visible && memberListRoot.Window.active
        repeat: true
        interval: 60 * 1000
        onTriggered: memberListRoot._presenceGen++
        onRunningChanged: if (running) memberListRoot._presenceGen++
    }

    // Resolve a user's highest-position hoisted role (Discord-style: the
    // most senior role with `hoist` flag determines the name colour +
    // dot). Returns null if the user has no applicable role or the
    // server doesn't expose roles.
    function _highestRoleFor(userId) {
        _gen;
        if (!serverManager.activeServer) return null;
        var ids = serverManager.activeServer.memberRoles(userId);
        if (!ids || ids.length === 0) return null;
        var roles = serverManager.activeServer.serverRoles;
        if (!roles) return null;
        var best = null;
        for (var i = 0; i < ids.length; ++i) {
            var id = ids[i];
            if (id === "everyone") continue;
            for (var j = 0; j < roles.length; ++j) {
                var r = roles[j];
                var rid = r.id || r.name;
                if (rid === id && (!best || (r.position || 0) > (best.position || 0))) {
                    best = r;
                }
            }
        }
        return best;
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        // Header. Member count derived from the active-room roster; falls
        // back to 0 while the model isn't bound.
        Item {
            id: headerItem
            Layout.fillWidth: true
            // A header bar, not a control — Theme.headerHeight is the token
            // for these and is what every other pane header uses.
            Layout.preferredHeight: Theme.headerHeight

            // memberListView.count tracks model.rowCount reactively —
                // rowCount() as a direct call wouldn't re-evaluate when
                // rows are inserted/removed.
            readonly property int memberCount: memberListView.count

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: Theme.sp.s7
                anchors.rightMargin: Theme.sp.s7
                spacing: Theme.sp.s2

                Text {
                    text: "MEMBERS"
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.xs
                    font.weight: Theme.fontWeight.semibold
                    font.letterSpacing: Theme.trackWidest.xs
                    color: Theme.fg3
                    verticalAlignment: Text.AlignVCenter
                    // The label and the "— N" beside it are one fact. Said
                    // here once, with the count folded in; the count element
                    // is ignored below so it is not read a second time.
                    Accessible.role: Accessible.StaticText
                    Accessible.name: qsTr("%n member(s)", "", headerItem.memberCount)
                }
                Text {
                    textFormat: Text.PlainText
                    text: "— " + headerItem.memberCount
                    font.family: Theme.fontMono
                    font.pixelSize: Theme.fontSize.xs
                    color: Theme.fg3
                    verticalAlignment: Text.AlignVCenter
                    visible: headerItem.memberCount > 0
                    Accessible.ignored: true
                }
                Item { Layout.fillWidth: true }

                // Add a member to this channel.
                //
                // Here because this panel is the answer to "who is in this
                // channel", and "and one more" is the same question. The
                // channel's right-click menu carries the same action for
                // people who look where Discord puts "Invite People"; both
                // open AddMemberDialog.
                //
                // PRESENT WITHOUT THE PERMISSION, muted rather than gone, and
                // it opens the dialog either way — the precedent
                // BotManagerPane.qml set and that
                // fix/identity-permission-discoverability applied to the
                // Server Settings gear. The reasoning is in
                // AddMemberDialog.qml's header; the short version is that a
                // control which vanishes says "this product cannot do that"
                // when the truth is "this account may not", and telling those
                // apart is the whole job. A click that did nothing would be a
                // third state and indistinguishable from a broken button.
                Icon {
                    id: addMemberIcon
                    name: "plus"
                    size: 14
                    // MANAGE_CHANNELS in THIS room — what handle_invite
                    // checks. _gen above re-evaluates it on every permission
                    // tick, so a role edit unlocks it without a reconnect.
                    readonly property bool unlocked: {
                        memberListRoot._gen;
                        var s = serverManager.activeServer;
                        if (!s) return false;
                        if (s.permissionsGeneration < 0) return false;
                        return s.canManageChannel(s.activeRoomId || "");
                    }
                    color: addMemberIcon.unlocked
                         ? (addMemberMouse.containsMouse ? Theme.fg0 : Theme.fg2)
                         : (addMemberMouse.containsMouse ? Theme.fg2 : Theme.fg3)
                    visible: !!serverManager.activeServer
                             && (serverManager.activeServer.activeRoomId || "") !== ""
                    Layout.alignment: Qt.AlignVCenter

                    // Names the account in the locked case, for the same
                    // reason the gear's tooltip does: hovering the thing that
                    // is not working is the cheapest possible step, and
                    // "which account am I?" is the question the 2026-09-20
                    // incident turned on.
                    // Plain text: it carries the account's user id.
                    PlainToolTip {
                        visible: addMemberMouse.containsMouse
                        delay: 400
                        text: addMemberIcon.unlocked
                            ? "Add a member to this channel"
                            : ("Add a member — not available to "
                               + (serverManager.activeServer
                                  ? serverManager.activeServer.userId : ""))
                    }

                    // Icon.qml ignores itself, because an icon is normally
                    // ornament inside a named control. Here the icon IS the
                    // control — it owns the MouseArea below — so this one
                    // opts back in and carries the name. Same shape as the
                    // Server Settings gear in ChannelList.qml.
                    Accessible.ignored: false
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Add a member to this channel")
                    // The locked case says so, and says which account is
                    // being refused — the tooltip's reasoning applies
                    // exactly as much to someone who cannot see the muting.
                    Accessible.description: addMemberIcon.unlocked
                        ? qsTr("Invite someone to this channel")
                        : qsTr("Not available to %1").arg(
                              serverManager.activeServer
                              ? serverManager.activeServer.userId : "")
                    Accessible.onPressAction: {
                        var s = serverManager.activeServer;
                        if (!s) return;
                        addMemberDialog.roomId = s.activeRoomId || "";
                        addMemberDialog.roomName = s.activeRoomName || "";
                        addMemberDialog.open();
                    }

                    MouseArea {
                        id: addMemberMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: {
                            var s = serverManager.activeServer;
                            if (!s) return;
                            addMemberDialog.roomId = s.activeRoomId || "";
                            addMemberDialog.roomName = s.activeRoomName || "";
                            addMemberDialog.open();
                        }
                    }
                }
            }

            Rectangle {
                anchors.bottom: parent.bottom
                width: parent.width
                height: 1
                color: Theme.line
            }
        }

        // Member list
        ListView {
            id: memberListView
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            spacing: 2
            ScrollBar.vertical: ThemedScrollBar {}
            model: serverManager.activeServer ? serverManager.activeServer.memberListModel : null

            // Loading, failed and empty (U-4). The list used to be a blank
            // panel in all three — indistinguishable from each other and from
            // a broken pane. A footer rather than a child: a ListView is a
            // Flickable and reparents its children into the scrolling content
            // (see qml/js/TimelineOverlay.js), and with no rows the footer
            // sits at the top where the first row would be.
            footer: Item {
                id: membersState
                readonly property var _s: serverManager.activeServer
                // 0 ready, 1 loading, 2 failed — ServerConnection::membersStatus.
                readonly property int _status: _s ? _s.membersStatus : 0
                readonly property bool _show: memberListView.count === 0
                    && !!_s && (_s.activeRoomId || "") !== ""
                width: ListView.view ? ListView.view.width : 0
                height: _show ? membersStateCol.implicitHeight + 2 * Theme.sp.s5 : 0
                visible: _show

                Column {
                    id: membersStateCol
                    anchors.centerIn: parent
                    width: parent.width - 2 * Theme.sp.s4
                    spacing: Theme.sp.s2

                    // The timeline's own pagination spinner, so the two
                    // panes say "loading" the same way.
                    Text {
                        id: membersSpinner
                        anchors.horizontalCenter: parent.horizontalCenter
                        visible: membersState._status === 1
                        text: "\u21BB"
                        font.pixelSize: 16
                        color: Theme.fg3
                        Accessible.ignored: true
                        RotationAnimation on rotation {
                            from: 0; to: 360; duration: 900
                            loops: Animation.Infinite
                            running: membersSpinner.visible
                        }
                    }
                    Text {
                        width: parent.width
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.Wrap
                        textFormat: Text.PlainText
                        text: membersState._status === 1 ? "Loading members…"
                            : membersState._status === 2 ? "Couldn't load the member list."
                            : "No members to show."
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.sm
                        color: membersState._status === 2 ? Theme.fg2 : Theme.fg3
                        Accessible.role: membersState._status === 2
                                         ? Accessible.AlertMessage : Accessible.StaticText
                        Accessible.name: text
                    }
                    Text {
                        id: membersRetry
                        anchors.horizontalCenter: parent.horizontalCenter
                        visible: membersState._status === 2
                        text: "Try again"
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.sm
                        font.weight: Theme.fontWeight.semibold
                        color: Theme.accent
                        font.underline: membersRetryMouse.containsMouse
                        Accessible.role: Accessible.Button
                        Accessible.name: qsTr("Try loading the member list again")
                        Accessible.onPressAction: if (membersState._s) membersState._s.retryMembers()
                        MouseArea {
                            id: membersRetryMouse
                            anchors.fill: parent
                            anchors.margins: -Theme.sp.s2
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: if (membersState._s) membersState._s.retryMembers()
                        }
                    }
                }
            }

            delegate: Item {
                id: memberDelegate
                width: ListView.view.width
                // 40 is below Apple's 44 pt minimum, and this row is
                // where Block and Report live on mobile — the two
                // controls the store guidelines are actually about.
                height: Theme.isMobile ? 48 : 40

                // Role + name colour lookup, bound to the outer `_gen` so
                // a role save ripples through to every row instantly.
                readonly property var _role: memberListRoot._highestRoleFor(model.userId)
                readonly property color _roleColor: _role && _role.color ? _role.color : Theme.fg1

                Rectangle {
                    anchors.fill: parent
                    anchors.leftMargin: Theme.sp.s2
                    anchors.rightMargin: Theme.sp.s2
                    radius: Theme.r1
                    color: memberMouse.containsMouse ? Theme.bg3 : "transparent"
                    Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
                    // Keyboard: Tab to a row, Enter opens the profile, the
                    // Menu key (or Shift+F10) the member menu (audit 3).
                    activeFocusOnTab: true
                    border.width: activeFocus ? 2 : 0
                    border.color: Theme.accent
                    Keys.onReturnPressed: {
                        memberProfileCard.userId = model.userId;
                        memberProfileCard.profileDisplayName = model.displayName;
                        memberProfileCard.open();
                    }
                    Keys.onMenuPressed: {
                        memberContextMenu.userId = model.userId;
                        memberContextMenu.displayName = model.displayName || model.userId;
                        memberContextMenu.popup(this, 0, height);
                    }
                    Keys.onPressed: (event) => {
                        if (event.key === Qt.Key_F10 && (event.modifiers & Qt.ShiftModifier)) {
                            memberContextMenu.userId = model.userId;
                            memberContextMenu.displayName = model.displayName || model.userId;
                            memberContextMenu.popup(this, 0, height);
                            event.accepted = true;
                        }
                    }

                    // One announcement for the whole row (docs/accessibility
                    // §7): name, speaking, bot-ness, presence, hoisted role,
                    // custom status — in the order the eye takes them off the
                    // row. Every Text inside is ignored so this is read as one
                    // sentence instead of four fragments. The name is here
                    // rather than on the delegate Item because this is the
                    // item that owns the MouseArea.
                    //
                    // SPEAKING IS IN THE NAME, AND IS NOT ANNOUNCED.
                    // docs/accessibility §5 puts non-binary state in the name
                    // because there is no platform attribute for it, and this
                    // is the case it names. It is also the only tolerable
                    // design: an Accessible.announce() on each transition
                    // would fire every time anyone in the call started a
                    // sentence, and in a six-person call that is a screen
                    // reader talking over itself for the duration. In the
                    // name, the state is there the moment the user navigates
                    // to the row and silent until they do — which is how a
                    // sighted user reads the ring too. The binding does the
                    // rest: Qt raises NameChanged when it re-evaluates, so a
                    // reader parked on the row follows the change without
                    // anything imperative here.
                    //
                    // Second, immediately after the name, rather than last:
                    // presence, role and status are things you already know
                    // about a person, and in a call this is the one fact you
                    // are navigating the list to find. It should not be
                    // behind four static clauses.
                    //
                    // Silence says nothing. A ", not speaking" on every other
                    // row would double the length of every announcement in a
                    // fifty-person list to carry no information.
                    Accessible.role: Accessible.ListItem
                    Accessible.name: {
                        memberListRoot._presenceGen;   // dep — see below
                        var s = serverManager.activeServer;
                        var out = model.displayName || model.userId;
                        if (model.isSpeaking === true)
                            out = qsTr("%1, speaking").arg(out);
                        if (model.isBot === true)
                            out = qsTr("%1, bot").arg(out);
                        var p = s ? s.presenceFor(model.userId) : "offline";
                        if (p === "online")      out = qsTr("%1, online").arg(out);
                        else if (p === "idle")   out = qsTr("%1, idle").arg(out);
                        // Matrix "unavailable" is the status picker's Away; it
                        // fell through to "offline" here (audit 3).
                        else if (p === "unavailable") out = qsTr("%1, away").arg(out);
                        else if (p === "dnd")    out = qsTr("%1, do not disturb").arg(out);
                        else                     out = qsTr("%1, offline").arg(out);
                        var r = memberDelegate._role;
                        if (r && r.hoist && r.name)
                            out = qsTr("%1, %2").arg(out).arg(r.name);
                        var msg = s ? s.statusMessageFor(model.userId) : "";
                        if (msg && msg.length > 0)
                            out = qsTr("%1, %2").arg(out).arg(msg);
                        return out;
                    }
                    Accessible.description: qsTr("Open profile")
                    Accessible.onPressAction: {
                        memberProfileCard.userId = model.userId;
                        memberProfileCard.profileDisplayName = model.displayName;
                        memberProfileCard.open();
                    }

                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: Theme.sp.s4
                        anchors.rightMargin: Theme.sp.s4
                        spacing: Theme.sp.s4

                        // Avatar — rounded-square so it rhymes with the
                        // ServerRail tiles rather than Discord's round pill.
                        Item {
                            width: Theme.avatar.md
                            height: Theme.avatar.md

                            Rectangle {
                                anchors.fill: parent
                                radius: Theme.r2
                                color: Theme.senderColor(model.userId)

                                Text {
                                    anchors.centerIn: parent
                                    textFormat: Text.PlainText
                                    text: {
                                        var n = model.displayName || "?";
                                        var stripped = n.replace(/^[\s!-\/:-@\[-`\x7b-~]+/, "");
                                        return (stripped.length > 0
                                                ? stripped.charAt(0)
                                                : "?").toUpperCase();
                                    }
                                    font.family: Theme.fontSans
                                    font.pixelSize: 13
                                    font.weight: Theme.fontWeight.semibold
                                    color: Theme.onAccent
                                    // The initial is a picture of the name
                                    // the row already announces.
                                    Accessible.ignored: true
                                }
                            }

                            // Speaking ring — the accent halo the voice grid
                            // already uses for this (ParticipantTile.qml),
                            // at member-row scale. Sits OUTSIDE the avatar
                            // on negative margins, exactly as the presence
                            // dot below does, so lighting it cannot resize
                            // the avatar or shift the name beside it.
                            // Opacity rather than visible, for the same
                            // reason and to give the fade something to
                            // animate. Declared before the presence dot so
                            // the dot stays on top of it.
                            Rectangle {
                                anchors.fill: parent
                                anchors.margins: -2
                                radius: Theme.r2 + 2
                                color: "transparent"
                                border.width: 2
                                border.color: Theme.accent
                                opacity: model.isSpeaking === true ? 1.0 : 0.0
                                Behavior on opacity {
                                    NumberAnimation { duration: Theme.motion.fastMs }
                                }
                                // The row's name already says "speaking";
                                // this is the picture of that.
                                Accessible.ignored: true
                            }

                            // Presence dot — online/idle/dnd/offline colour,
                            // offline rendered as a hollow ring so it reads
                            // as a meaningful absence rather than "no dot".
                            // Bumps memberListRoot._presenceGen when sync
                            // runs so QSettings-style lookups refresh.
                            Rectangle {
                                readonly property string _state: {
                                    memberListRoot._presenceGen;
                                    var s = serverManager.activeServer;
                                    return s ? s.presenceFor(model.userId) : "offline";
                                }
                                anchors.right: parent.right
                                anchors.bottom: parent.bottom
                                anchors.rightMargin: -2
                                anchors.bottomMargin: -2
                                width: 10
                                height: 10
                                radius: 5
                                color: {
                                    switch (_state) {
                                    case "online": return Theme.online;
                                    case "idle":   return Theme.warn;
                                    case "unavailable": return Theme.warn;
                                    case "dnd":    return Theme.danger;
                                    default:       return Theme.bg1;
                                    }
                                }
                                border.width: _state === "offline" ? 1.5 : 2
                                border.color: _state === "offline" ? Theme.fg3 : Theme.bg1
                                visible: true
                                // Presence is in the row's name already.
                                Accessible.ignored: true
                            }
                        }

                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 0

                            // Name + BOT pill. The pill lives in a RowLayout
                            // beside the name rather than appended to the
                            // name's text so that eliding a long name cannot
                            // eat it: `model.displayName + " BOT"` would be
                            // truncated from the right, which is precisely
                            // where the badge would be, and the one row where
                            // it matters most — a bot with a long name — is
                            // the one that would lose it.
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: Theme.sp.s2

                                Text {
                                    textFormat: Text.PlainText
                                    // Bold on hover, tinted by highest role
                                    // normally. Falls back to fg1 for roleless
                                    // members (e.g. @everyone-only).
                                    text: model.displayName
                                    font.family: Theme.fontSans
                                    font.pixelSize: Theme.fontSize.base
                                    font.weight: Theme.fontWeight.medium
                                    color: {
                                        if (memberMouse.containsMouse) return Theme.fg0;
                                        return memberDelegate._role ? memberDelegate._roleColor
                                                                    : Theme.fg1;
                                    }
                                    elide: Text.ElideRight
                                    Layout.fillWidth: true
                                    Accessible.ignored: true
                                }

                                // `model.isBot` is MemberListModel's IsBotRole,
                                // read straight off the m.room.member event
                                // that built this row, beside membership and
                                // the nickname. Nothing is fetched or awaited.
                                BotBadge {
                                    visible: model.isBot === true
                                    Layout.alignment: Qt.AlignVCenter
                                    // BotBadge names itself "Bot account",
                                    // which is right where it stands alone.
                                    // Here the row already says "bot", so the
                                    // pill would be the second time.
                                    Accessible.ignored: true
                                }
                            }

                            // Custom status — wins over the role tag
                            // when set. Italic distinguishes user-
                            // authored copy from the role label.
                            Text {
                                textFormat: Text.PlainText
                                text: {
                                    // statusMessageFor is a Q_INVOKABLE: calling
                                    // it subscribes to nothing, so a status set
                                    // after the row was built never repainted.
                                    // presenceChanged is emitted whenever a
                                    // status message moves (sync presence block
                                    // and setSelfStatusMessage both do), and
                                    // _presenceGen tracks it (U-M10).
                                    memberListRoot._presenceGen;
                                    var s = serverManager.activeServer;
                                    return s ? s.statusMessageFor(model.userId)
                                             : "";
                                }
                                visible: text.length > 0
                                font.family: Theme.fontSans
                                font.pixelSize: Theme.fontSize.xs
                                font.italic: true
                                color: Theme.fg3
                                elide: Text.ElideRight
                                Layout.fillWidth: true
                                Accessible.ignored: true
                            }
                            // Role tag under the name — only shown for
                            // hoisted roles so @everyone-only members
                            // don't get a blank subtext line. Hidden
                            // when a custom status is shown above.
                            Text {
                                textFormat: Text.PlainText
                                text: memberDelegate._role && memberDelegate._role.hoist
                                    ? (memberDelegate._role.name || "") : ""
                                // Hide when a custom status is being
                                // shown above — keeps the row from
                                // stacking two subtitle lines.
                                readonly property bool _hasStatus: {
                                    memberListRoot._presenceGen;  // see above
                                    var s = serverManager.activeServer;
                                    if (!s) return false;
                                    return s.statusMessageFor(model.userId).length > 0;
                                }
                                visible: text.length > 0 && !_hasStatus
                                font.family: Theme.fontSans
                                font.pixelSize: Theme.fontSize.xs
                                font.weight: Theme.fontWeight.medium
                                color: memberDelegate._roleColor
                                opacity: 0.75
                                elide: Text.ElideRight
                                Layout.fillWidth: true
                                Accessible.ignored: true
                            }
                        }
                    }

                    MouseArea {
                        id: memberMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        acceptedButtons: Qt.LeftButton | Qt.RightButton
                        // MobileMain embeds this very component in a drawer,
                        // so until this existed the member menu was reachable
                        // only by right-click — which is to say, not at all on
                        // a phone. That is where Block and Report now live, and
                        // where the store guidelines that require them are
                        // enforced, so the long press is not a nicety.
                        //
                        // pressAndHold rather than a second TapHandler because
                        // this MouseArea already owns the press; two handlers
                        // competing for it is how the left-tap profile card
                        // would start opening behind the menu.
                        onPressAndHold: {
                            if (typeof haptics !== "undefined") haptics.longPress();
                            memberContextMenu.userId = model.userId;
                            memberContextMenu.displayName = model.displayName || model.userId;
                            memberContextMenu.popup();
                        }
                        onClicked: (mouse) => {
                            if (mouse.button === Qt.RightButton) {
                                memberContextMenu.userId = model.userId;
                                memberContextMenu.displayName = model.displayName || model.userId;
                                memberContextMenu.popup();
                            } else {
                                memberProfileCard.userId = model.userId;
                                memberProfileCard.profileDisplayName = model.displayName;
                                memberProfileCard.open();
                            }
                        }
                    }
                }
            }
        }
    }

    // Profile card for clicking on member names
    UserProfileCard {
        id: memberProfileCard
        parent: Overlay.overlay
    }

    // "Add someone to this channel", opened by the + in the header above.
    // Declared here AND in ChannelList.qml, the same way RoleAssignPopup is
    // declared here and in main.qml: one user-facing behaviour, instantiated
    // where each entry point can reach it. It holds no state between opens —
    // the caller sets roomId/roomName and onOpened resets the rest — so two
    // instances cannot disagree about anything.
    AddMemberDialog {
        id: addMemberDialog
        parent: Overlay.overlay
    }

    // Shared role-assignment popup — triggered from the context menu.
    // Declared here AND in main.qml. Both points to the same user-facing
    // behaviour; the context menu uses this local one directly, while
    // the profile-card button uses the global one via Window.window.
    RoleAssignPopup {
        id: roleAssignPopup
        parent: Overlay.overlay
    }

    ConfirmDialog {
        id: memberConfirm
        onConfirmed: (p) => {
            var s = serverManager.activeServer;
            if (!s || !p) return;
            if (p.action === "block") s.blockUser(p.userId);
            else if (p.action === "kick") s.kickFromServer(p.userId);
            else if (p.action === "ban") s.banFromServer(p.userId);
        }
    }

    // Right-click member-context menu. Permission-gated: Manage Roles
    // only shown to users with MANAGE_ROLES; self is filtered out of
    // destructive actions.
    Menu {
        id: memberContextMenu
        property string userId: ""
        property string displayName: ""

        onAboutToShow: peerVolumeSlider.value = appSettings.peerVolume(userId)

        readonly property bool isSelf: serverManager.activeServer
            && userId === serverManager.activeServer.userId
        // Probe a real roomId for the permission check — Members list is
        // channel-scoped (its model is the active-room's roster), so
        // activeRoomId is always populated here.
        // Each reads permissionsGeneration first: the calls are invokables
        // and cannot notify, so a role change left the menu stale (audit 3).
        readonly property bool canManageRoles: {
            var s = serverManager.activeServer;
            if (!s || s.permissionsGeneration < 0) return false;
            return s.canManageRoles(s.activeRoomId);
        }
        readonly property bool canKick: {
            var s = serverManager.activeServer;
            if (!s || s.permissionsGeneration < 0 || memberContextMenu.isSelf) return false;
            return s.canKick(s.activeRoomId);
        }
        readonly property bool canBan: {
            var s = serverManager.activeServer;
            if (!s || s.permissionsGeneration < 0 || memberContextMenu.isSelf) return false;
            return s.canBan(s.activeRoomId);
        }
        // Reading `users` is what subscribes this to the model's change
        // signal — isUserBlocked() is a plain invokable and cannot notify on
        // its own, so a binding that only called it would be evaluated once
        // and go stale. Same trick as permissionsGeneration.
        readonly property bool isBlocked: {
            var s = serverManager.activeServer;
            if (!s || memberContextMenu.userId === "") return false;
            var subscribe = s.blockedUsersModel.users;
            return s.isUserBlocked(memberContextMenu.userId);
        }

        background: Rectangle {
            color: Theme.bg1
            radius: Theme.r2
            border.color: Theme.line
            border.width: 1
            implicitWidth: 220
        }

        component MemberCtxItem: MenuItem {
            id: mi
            // See MessageBubble.CtxItem: invisible Menu rows otherwise
            // leave a blank slot because Qt Controls Menu doesn't always
            // skip them in layout. Folding implicitHeight to 0 removes
            // the gap cleanly.
            implicitHeight: visible ? 34 : 0
            height: implicitHeight
            property string iconName: ""
            property color labelColor: Theme.fg0

            // Floor for every row in this menu: the visible label is the
            // name, and pressing it triggers it. Rows that can say WHICH
            // member they act on override the name below — "Block" on its
            // own in a rotor is four identical words away from useful.
            Accessible.role: Accessible.Button
            Accessible.name: mi.text
            Accessible.onPressAction: mi.triggered()

            contentItem: RowLayout {
                spacing: Theme.sp.s3
                Icon {
                    name: mi.iconName; size: 14
                    color: !mi.enabled ? Theme.fg3
                         : mi.hovered ? mi.labelColor : Theme.fg2
                    Layout.leftMargin: Theme.sp.s3
                }
                Text {
                    textFormat: Text.PlainText
                    text: mi.text
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.md
                    color: !mi.enabled ? Theme.fg3 : mi.labelColor
                    Layout.fillWidth: true
                    verticalAlignment: Text.AlignVCenter
                    // The row is the node; its label is not a second one.
                    Accessible.ignored: true
                }
            }
            background: Rectangle {
                color: mi.hovered && mi.enabled ? Theme.bg2 : "transparent"
                radius: Theme.r1
                Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
            }
        }

        MemberCtxItem {
            text: "View profile"
            iconName: "at"
            Accessible.name: qsTr("View profile of %1").arg(
                                 memberContextMenu.displayName)
            onTriggered: {
                memberProfileCard.userId = memberContextMenu.userId;
                memberProfileCard.profileDisplayName = memberContextMenu.displayName;
                memberProfileCard.open();
            }
        }
        // Start or reveal a DM with the selected member.
        // createDirectMessage jumps to the existing room when there
        // is one and only otherwise creates — do not scan
        // directRooms() here, that check belongs to the connection.
        MemberCtxItem {
            text: "Send direct message"
            iconName: "send"
            Accessible.name: qsTr("Send direct message to %1").arg(
                                 memberContextMenu.displayName)
            enabled: serverManager.activeServer
                     && memberContextMenu.userId !== ""
                     && memberContextMenu.userId !== serverManager.activeServer.userId
            onTriggered: {
                var s = serverManager.activeServer;
                if (!s) return;
                s.createDirectMessage(memberContextMenu.userId);
            }
        }
        MemberCtxItem {
            text: "Copy user ID"
            iconName: "copy"
            Accessible.name: qsTr("Copy user ID of %1").arg(
                                 memberContextMenu.displayName)
            onTriggered: {
                if (serverManager) serverManager.copyToClipboard(memberContextMenu.userId);
            }
        }

        // Per-user volume: how loud YOU hear this person, 0-200%. Local to
        // this device (Settings::setPeerVolume), never sent to them or the
        // server. Applied live by the audio worker to that user's decoded
        // stream before the mix, and the mix ends in the limiter, so a
        // boosted voice cannot clip. The common case is turning one loud
        // person down without turning everyone down.
        //
        // Not a MenuItem, like the identity block in ChannelList's user
        // menu: there is nothing to trigger. Folded to zero height for
        // yourself — your own voice is never played back to you.
        Item {
            id: peerVolumeRow
            visible: !memberContextMenu.isSelf && memberContextMenu.userId !== ""
            implicitWidth: 220
            implicitHeight: visible ? peerVolumeCol.implicitHeight + Theme.sp.s3 * 2 : 0
            height: implicitHeight
            ColumnLayout {
                id: peerVolumeCol
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                anchors.leftMargin: Theme.sp.s3
                anchors.rightMargin: Theme.sp.s3
                spacing: 2
                RowLayout {
                    Layout.fillWidth: true
                    Text {
                        text: "User volume"
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.sm
                        color: Theme.fg1
                        Layout.fillWidth: true
                        // Label and readout for the slider below, which
                        // carries both its name and its value itself.
                        Accessible.ignored: true
                    }
                    Text {
                        textFormat: Text.PlainText
                        text: Math.round(peerVolumeSlider.value) + "%"
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.sm
                        color: Theme.fg2
                        Accessible.ignored: true
                    }
                }
                ThemedSlider {
                    id: peerVolumeSlider
                    Layout.fillWidth: true
                    // ThemedSlider is a Slider, so the role and the value
                    // come for free; only the label was missing.
                    Accessible.name: qsTr("Volume for %1").arg(
                                         memberContextMenu.displayName)
                    Accessible.description: qsTr(
                        "How loud you hear this person, on this device only")
                    from: 0; to: 200; stepSize: 5
                    // Set imperatively in the menu's onAboutToShow: the stored
                    // value is not a notifying property, and a binding the
                    // slider breaks on its first drag would show the previous
                    // person's volume the next time the menu opens.
                    value: 100
                    onMoved: appSettings.setPeerVolume(memberContextMenu.userId,
                                                       Math.round(value))
                }
            }
        }

        MenuSeparator {
            visible: !memberContextMenu.isSelf
            contentItem: Rectangle {
                implicitWidth: 180
                implicitHeight: 1
                color: Theme.line
            }
        }

        // Block and report, offered together and to everybody. Blocking is
        // instant and private — the server stops delivering that account's
        // messages, mentions and push to this one, and never tells them.
        // Reporting changes nothing by itself; it files a row for a server
        // administrator. Neither needs a permission, which is the point: they
        // are what a member has when a moderator is not around.
        MemberCtxItem {
            text: memberContextMenu.isBlocked ? "Unblock" : "Block"
            iconName: "lock"
            labelColor: memberContextMenu.isBlocked ? Theme.fg0 : Theme.danger
            visible: !memberContextMenu.isSelf
            // A menu row, not a toggle: the label is the action about to
            // happen, so the name follows the label rather than staying a
            // stable noun with a checked state beside it.
            Accessible.name: memberContextMenu.isBlocked
                ? qsTr("Unblock %1").arg(memberContextMenu.displayName)
                : qsTr("Block %1").arg(memberContextMenu.displayName)
            onTriggered: {
                var s = serverManager.activeServer;
                if (!s) return;
                if (memberContextMenu.isBlocked) { s.unblockUser(memberContextMenu.userId); return; }
                // Blocking is confirmed (audit 3); unblocking is not — it only
                // gives back what the user chose to hide.
                memberConfirm.payload = { action: "block", userId: memberContextMenu.userId };
                memberConfirm.title = qsTr("Block %1?").arg(memberContextMenu.displayName);
                memberConfirm.message = qsTr(
                    "You stop seeing their messages and mentions, and they are not told.");
                memberConfirm.confirmText = qsTr("Block");
                memberConfirm.open();
            }
        }
        MemberCtxItem {
            text: "Report user…"
            iconName: "bolt"
            visible: !memberContextMenu.isSelf
            Accessible.name: qsTr("Report %1").arg(memberContextMenu.displayName)
            onTriggered: Window.window.openReportDialog(
                "user", memberContextMenu.userId,
                memberContextMenu.displayName, "", "", "")
        }

        // Moderation, for those allowed it (audit 3: only reachable from
        // Server Settings before). Server-wide, like Server Settings' own
        // kick and ban, and confirmed.
        MemberCtxItem {
            text: qsTr("Kick from server…")
            iconName: "x"
            labelColor: Theme.danger
            visible: memberContextMenu.canKick
            Accessible.name: qsTr("Kick %1 from the server").arg(memberContextMenu.displayName)
            onTriggered: {
                memberConfirm.payload = { action: "kick", userId: memberContextMenu.userId };
                memberConfirm.title = qsTr("Kick %1?").arg(memberContextMenu.displayName);
                memberConfirm.message = qsTr(
                    "They are removed from every channel on this server. They can come back "
                    + "if they are invited again.");
                memberConfirm.confirmText = qsTr("Kick");
                memberConfirm.open();
            }
        }
        MemberCtxItem {
            text: qsTr("Ban from server…")
            iconName: "x"
            labelColor: Theme.danger
            visible: memberContextMenu.canBan
            Accessible.name: qsTr("Ban %1 from the server").arg(memberContextMenu.displayName)
            onTriggered: {
                memberConfirm.payload = { action: "ban", userId: memberContextMenu.userId };
                memberConfirm.title = qsTr("Ban %1?").arg(memberContextMenu.displayName);
                memberConfirm.message = qsTr(
                    "They are removed from every channel on this server and cannot rejoin "
                    + "until they are unbanned in Server Settings.");
                memberConfirm.confirmText = qsTr("Ban");
                memberConfirm.open();
            }
        }

        MenuSeparator {
            visible: memberContextMenu.canManageRoles
            contentItem: Rectangle {
                implicitWidth: 180
                implicitHeight: 1
                color: Theme.line
            }
        }
        MemberCtxItem {
            text: "Manage roles…"
            iconName: "shield"
            visible: memberContextMenu.canManageRoles
            Accessible.name: qsTr("Manage roles for %1").arg(
                                 memberContextMenu.displayName)
            onTriggered: roleAssignPopup.openFor(
                memberContextMenu.userId,
                memberContextMenu.displayName)
        }
    }
}
