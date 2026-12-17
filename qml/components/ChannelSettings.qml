import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import BSFChat

// Channel-level settings: slowmode, privacy shortcut, per-role allow/deny
// overrides. Sectioned layout with a ScrollView so it degrades on short
// screens, plus a reusable TriToggle for Allow / Neutral / Deny.
Popup {
    id: channelSettings
    anchors.centerIn: Overlay.overlay
    // Full viewport on a phone: 0.9 × 0.88 of a 390 pt screen is a box
    // barely smaller than the screen, drawn as a floating dialog with an
    // apologetic margin — and the permission grid inside it needs every
    // point it can get. See Theme.mobileGutter.
    width: Theme.isMobile
        ? (parent ? parent.width - 2 * Theme.mobileGutter : 360)
        : Math.min(parent ? parent.width * 0.9 : 780, 780)
    height: Theme.isMobile
        ? (parent ? parent.height - 2 * Theme.mobileGutter : 600)
        : Math.min(parent ? parent.height * 0.88 : 720, 720)
    modal: true
    focus: true
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside

    property string roomId: ""
    // The name as of the moment the opener pushed it in. It is a snapshot and
    // cannot be anything else — the opener assigns it imperatively — so do not
    // read it directly for display. Use `liveRoomName`.
    property string roomName: ""

    // D-M5. A rename that arrives from another device, or from another admin,
    // never reached this dialog: `roomName` is written once by whoever opened
    // it and there was no change handler, so the header and the name field
    // went on showing the old name — and saving an unrelated setting from a
    // dialog captioned with a stale name is how an admin ends up believing a
    // rename failed.
    //
    // The room model is the authority, so ask it. roomDisplayName is a
    // Q_INVOKABLE and therefore not a binding dependency on its own, hence the
    // generation counter: categorizedRoomsChanged is emitted (since U-H2, only
    // on a real change) whenever the channel tree moves, which includes a
    // rename landing.
    property int _nameGen: 0
    Connections {
        target: serverManager.activeServer
        ignoreUnknownSignals: true
        function onCategorizedRoomsChanged() { channelSettings._nameGen++; }
    }

    readonly property string liveRoomName: {
        channelSettings._nameGen;
        var s = serverManager.activeServer;
        if (!s || !s.roomListModel || !channelSettings.roomId)
            return channelSettings.roomName;
        var resolved = s.roomListModel.roomDisplayName(channelSettings.roomId);
        // Fall back to the pushed-in name rather than blanking the header
        // during the window where the room is not in the model yet.
        return resolved ? resolved : channelSettings.roomName;
    }

    // The surface a screen reader lands on when this opens, named with the
    // same wording the header bar shows.

    // Tells main.qml that this dialog covers Server Settings' error banner,
    // so the global toast reports a failed write instead.
    onVisibleChanged: {
        var w = contentItem ? contentItem.Window.window : null;
        if (w && w.channelSettingsOpen !== undefined) w.channelSettingsOpen = visible;
    }

    onOpened: {
        // D-L: the dialog opened with nothing focused, so the first keypress
        // went nowhere.
        contentItem.forceActiveFocus();
    }

    // Flags that actually make sense per-channel. Members / role-admin flags
    // (MANAGE_ROLES, MANAGE_SERVER, ADMINISTRATOR) are intentionally omitted —
    // those are server-wide concepts, and gating them on a per-channel override
    // was a privilege-escalation hole.
    //
    // Everything listed here IS evaluated by the server at channel scope, so an
    // override actually changes the outcome. MANAGE_CHANNELS and
    // MENTION_EVERYONE were missing even though the server checks both against
    // this channel's overrides — an admin could see a role deleting messages or
    // pinging @everyone in one channel with no switch to stop it.
    //
    // DO NOT ADD, and the reason is the inverse of the one above: KICK_MEMBERS
    // (0x0080), BAN_MEMBERS (0x0100), CHANGE_NICKNAME (0x0800) and
    // MANAGE_NICKNAMES (0x1000) are evaluated by the server at SERVER scope only,
    // so a toggle for any of them here would render, save, and then do nothing —
    // an operator would believe they had granted a moderator kick rights in one
    // channel while the server ignored the override entirely. Kicks, bans and
    // nicknames belong to the whole server (as in Discord); grant them with a role
    // in Server Settings → Roles.
    readonly property var channelFlags: [
        {key: "view",    label: "View channel",    flag: 0x0001,
         hint: "Whether members with this role can see this channel at all."},
        {key: "send",    label: "Send messages",   flag: 0x0002, hint: ""},
        {key: "attach",  label: "Attach files",    flag: 0x0004, hint: ""},
        {key: "embed",   label: "Embed links",     flag: 0x0008, hint: ""},
        {key: "react",   label: "Add reactions",   flag: 0x4000,
         hint: "React to messages in this channel."},
        {key: "manmsg",  label: "Manage messages", flag: 0x0010,
         hint: "Delete anyone's message. Also bypasses slowmode."},
        {key: "mentall", label: "Mention @everyone", flag: 0x0200,
         hint: "Use @everyone and @here in this channel."},
        {key: "manchan", label: "Manage this channel", flag: 0x0020,
         hint: "Rename, move, or delete this channel and invite people to it. "
             + "Does not allow creating new channels — that is a server-wide permission."}
    ]

    // Depend on permissionsGeneration so override state updates immediately
    // after we write one.
    readonly property int _gen: serverManager.activeServer
        ? serverManager.activeServer.permissionsGeneration : 0

    readonly property var allOverrides: {
        if (!serverManager.activeServer) return [];
        _gen; // dependency
        return serverManager.activeServer.channelOverrides(roomId);
    }

    function overrideFor(targetKey) {
        for (var i = 0; i < allOverrides.length; i++) {
            if (allOverrides[i].target === targetKey) {
                return {
                    allow: Number(allOverrides[i].allowFlags),
                    deny:  Number(allOverrides[i].denyFlags)
                };
            }
        }
        return {allow: 0, deny: 0};
    }

    background: Rectangle {
        color: Theme.bg1
        radius: Theme.r3
        border.color: Theme.line
        border.width: 1
    }

    // ----- Reusable subcomponents -----

    // Group header — widest-tracked small-caps fg3 label with a `line`
    // divider filling the rest of the row. Matches the rest of the app's
    // label vocabulary.
    component SectionHeader: Item {
        property alias text: label.text
        Layout.fillWidth: true
        Layout.preferredHeight: Theme.controlHeight.sm
        Text {
            id: label
            anchors.left: parent.left
            anchors.verticalCenter: parent.verticalCenter
            font.family: Theme.fontSans
            font.pixelSize: Theme.fontSize.xs
            font.weight: Theme.fontWeight.semibold
            font.letterSpacing: Theme.trackWidest.xs
            color: Theme.fg3
        }
        Rectangle {
            anchors.left: label.right
            anchors.leftMargin: Theme.sp.s4
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            height: 1
            color: Theme.line
            Accessible.ignored: true
        }
    }

    // Row with a title/description on the left and an arbitrary control slot
    // (default property) on the right. Used for the slowmode and private
    // channel rows.
    // A GridLayout rather than a RowLayout so the same declaration is a row
    // on a desktop and a STACK on a phone: `columns: 1` puts the control
    // underneath its title instead of beside it, which is the only way a
    // desktop-width control fits a phone pane. Same change, same reasoning,
    // as ClientSettings.qml's SettingRow.
    component SettingRow: GridLayout {
        property string title: ""
        property string description: ""
        default property alias rightControl: rightContainer.children
        Layout.fillWidth: true
        columns: Theme.isMobile ? 1 : 2
        columnSpacing: Theme.sp.s7
        rowSpacing: Theme.sp.s3

        ColumnLayout {
            Layout.fillWidth: true
            spacing: 2
            Text {
                textFormat: Text.PlainText
                text: title
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.md
                font.bold: true
                color: Theme.fg0
            }
            Text {
                visible: description.length > 0
                Layout.fillWidth: true
                textFormat: Text.PlainText
                text: description
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.sm
                color: Theme.fg2
                wrapMode: Text.WordWrap
            }
        }
        Item {
            id: rightContainer
            // Stacked on a phone, so it starts at the left margin under the
            // title rather than floating in the middle of its own row.
            Layout.alignment: Theme.isMobile ? Qt.AlignLeft : Qt.AlignVCenter
            implicitWidth: childrenRect.width
            implicitHeight: childrenRect.height
        }
    }

    // 3-segment Allow / Neutral / Deny control (SPEC §3.10 Segment pattern).
    // state = -1 deny, 0 neutral, 1 allow. Emits stateChangeRequested(newState).
    //
    // Visual: all three segments share a single rounded container with the
    // selected segment raised onto a semantic-coloured pill. Colors come
    // from Theme.online / Theme.fg3 / Theme.danger so they track the
    // active theme (dark / light) and stay consistent with the rest of
    // the app rather than hard-coded Discord green/red.
    component TriToggle: Rectangle {
        id: tri
        property int state: 0
        // What these three segments are about (the permission name, at the
        // one call site). Supplied by the row so each segment announces
        // something unique instead of a bare "Allow" repeated per row.
        property string subject: ""
        signal stateChangeRequested(int newState)

        implicitWidth: 228
        implicitHeight: 30
        radius: Theme.r2
        color: Theme.bg0
        border.color: Theme.line
        border.width: 1

        Row {
            anchors.fill: parent
            anchors.margins: 2
            spacing: 2
            Repeater {
                model: [
                    {label: "Allow",   value:  1, role: "online" },
                    {label: "Neutral", value:  0, role: "neutral"},
                    {label: "Deny",    value: -1, role: "danger" }
                ]
                delegate: Rectangle {
                    width: (tri.width - 4 - 4) / 3   // container - margins - 2×2 gaps
                    height: parent.height
                    radius: Theme.r1
                    readonly property bool isSelected: tri.state === modelData.value
                    readonly property color roleColor:
                        modelData.role === "online" ? Theme.online
                      : modelData.role === "danger" ? Theme.danger
                                                     : Theme.fg3
                    color: isSelected ? roleColor
                         : segHover.containsMouse ? Theme.bg3
                         : "transparent"
                    Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }

                    // The three segments are one choice, so each is a radio
                    // button whose name says both what it sets and what it
                    // is for. The handler lives on the MouseArea below, but
                    // attached accessibility only works on an Item, so the
                    // segment rectangle is the node.
                    Accessible.role: Accessible.RadioButton
                    Accessible.checkable: true
                    Accessible.checked: isSelected
                    Accessible.name: tri.subject.length > 0
                        ? qsTr("%1: %2").arg(tri.subject).arg(modelData.label)
                        : modelData.label
                    Accessible.onPressAction: tri.stateChangeRequested(modelData.value)
                    Accessible.onToggleAction: tri.stateChangeRequested(modelData.value)

                    Text {
                        anchors.centerIn: parent
                        textFormat: Text.PlainText
                        text: modelData.label
                        // Part of the segment's own announcement.
                        Accessible.ignored: true
                        color: parent.isSelected ? Theme.onAccent : Theme.fg2
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.sm
                        font.weight: parent.isSelected
                                     ? Theme.fontWeight.semibold
                                     : Theme.fontWeight.medium
                    }
                    MouseArea {
                        id: segHover
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: tri.stateChangeRequested(modelData.value)
                    }
                }
            }
        }
    }

    // ----- Layout -----


    contentItem: ColumnLayout {
        // On the contentItem: a Popup is not an Item, so Accessible on the
        // root reached no screen reader and logged a warning (audit 3).
        Accessible.role: Accessible.Dialog
        Accessible.name: channelSettings.liveRoomName
            ? qsTr("Channel settings for %1").arg(channelSettings.liveRoomName)
            : qsTr("Channel settings")
        anchors.fill: parent
        spacing: 0

        // Header bar
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 56
            color: "transparent"
            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: Theme.sp.s7
                anchors.rightMargin: Theme.sp.s7
                Text {
                    Layout.fillWidth: true
                    textFormat: Text.PlainText
                    text: channelSettings.liveRoomName
                        ? ("Channel settings — #" + channelSettings.liveRoomName)
                        : "Channel settings"
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.xl
                    font.weight: Theme.fontWeight.semibold
                    font.letterSpacing: Theme.trackTight.xl
                    color: Theme.fg0
                    elide: Text.ElideRight
                }
                // Close X as a proper icon button rather than a unicode glyph.
                Rectangle {
                    Layout.alignment: Qt.AlignVCenter
                    // 44 pt on a phone. These panes take the whole screen
                    // there, Esc does not exist and click-outside has nowhere
                    // to land, so this X is the ONLY way back out — at 28 it
                    // was well under the touch minimum.
                    Layout.preferredWidth: Theme.isMobile ? 44 : 28
                    Layout.preferredHeight: Theme.isMobile ? 44 : 28
                    radius: Theme.r1
                    color: closeXMouse.containsMouse ? Theme.bg3 : "transparent"
                    // Icon-only, and on a phone the only way out of this pane.
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Close channel settings")
                    Accessible.onPressAction: channelSettings.close()
                    Icon {
                        anchors.centerIn: parent
                        name: "x"
                        size: 16
                        color: closeXMouse.containsMouse ? Theme.fg0 : Theme.fg2
                    }
                    MouseArea {
                        id: closeXMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: channelSettings.close()
                    }
                }
            }
            Rectangle {
                anchors.bottom: parent.bottom
                width: parent.width
                height: 1
                color: Theme.line
                Accessible.ignored: true
            }
        }

        // Scrollable body
        ScrollView {
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
            // Explicit ThemedScrollBar rather than the style default, so
            // this dialog matches the other two AND so there is something
            // to subtract a gutter from below.
            ScrollBar.vertical: ThemedScrollBar { id: channelBodyScrollBar }

            ColumnLayout {
                // No reservedWidth subtraction here, unlike the two panes
                // built on a bare Flickable: this column is already inset
                // Theme.sp.s7 (16px) from the ScrollView's right edge, and
                // the bar's widest state is channelBodyScrollBar.reservedWidth
                // (14px), so it floats over the margin and never the content.
                // Taking another gutter out would make the right inset 30px
                // against a 16px left one, which is visible in a dialog this
                // narrow. What was wrong was the STYLE default bar this used
                // to get — wide, with a painted track — sitting in that 16px.
                width: channelSettings.width - Theme.sp.s7 * 2
                x: Theme.sp.s7
                y: Theme.sp.s7
                spacing: Theme.sp.s7 * 1.25

                // ====== OVERVIEW ======
                SectionHeader { text: "OVERVIEW" }

                // Channel name. Rebuilds on each open from the
                // RoomListModel; the save handler writes m.room.name
                // and the sync echo flows back into the sidebar.
                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: Theme.sp.s1
                    Text {
                        text: "CHANNEL NAME"
                        color: Theme.fg3
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.xs
                        font.weight: Theme.fontWeight.semibold
                        font.letterSpacing: Theme.trackWidest.xs
                    }
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: Theme.sp.s3

                        TextField {
                            id: nameField
                            Layout.fillWidth: true
                            Layout.maximumWidth: 420
                            color: Theme.fg0
                            font.family: Theme.fontSans
                            font.pixelSize: Theme.fontSize.md
                            background: Rectangle {
                                color: Theme.bg0
                                radius: Theme.r2
                                border.color: nameField.activeFocus ? Theme.accent : Theme.line
                                border.width: 1
                            }
                            leftPadding: Theme.sp.s4
                            rightPadding: Theme.sp.s4
                            topPadding: Theme.sp.s3
                            bottomPadding: Theme.sp.s3

                            // Original value — seeded when the popup
                            // opens, refreshed when the server's sync
                            // echo bumps `roomName`. Used to disable the
                            // Save button when nothing's changed and to
                            // revert on Esc.
                            property string _original: ""
                            function _resync() {
                                _original = channelSettings.liveRoomName;
                                text = _original;
                            }

                            // A rename that landed while this dialog is open.
                            // The saved baseline always moves, so the Save
                            // button stops offering to re-send a name the
                            // server already has — but the visible text is only
                            // replaced when the user has not typed anything,
                            // because silently overwriting an in-progress edit
                            // is worse than showing a name that is one beat
                            // behind.
                            function _adoptRemote() {
                                var incoming = channelSettings.liveRoomName;
                                if (incoming === _original) return;
                                var untouched = (text === _original);
                                _original = incoming;
                                if (untouched) text = incoming;
                            }

                            Keys.onEscapePressed: _resync()
                            // Same gate as the button: Enter used to save an empty name.
                            Keys.onReturnPressed: if (saveNameBtn.enabled) saveNameBtn.clicked()
                        }
                        Button {
                            id: saveNameBtn
                            enabled: nameField.text.trim().length > 0
                                  && nameField.text !== nameField._original
                            // Two buttons in this pane say "Save"; the name
                            // has to say which one. Why it is greyed out is
                            // invisible without the description.
                            Accessible.role: Accessible.Button
                            Accessible.name: qsTr("Save channel name")
                            Accessible.description: saveNameBtn.enabled
                                ? qsTr("Rename this channel to the text in the field")
                                : qsTr("Unavailable until you type a different name")
                            Accessible.onPressAction: if (saveNameBtn.enabled) saveNameBtn.clicked()
                            contentItem: Text {
                                text: "Save"
                                font.family: Theme.fontSans
                                font.pixelSize: Theme.fontSize.md
                                font.weight: Theme.fontWeight.semibold
                                color: saveNameBtn.enabled ? Theme.onAccent : Theme.fg3
                                horizontalAlignment: Text.AlignHCenter
                                verticalAlignment: Text.AlignVCenter
                            }
                            background: Rectangle {
                                color: !saveNameBtn.enabled ? Theme.bg2
                                     : (saveNameBtn.hovered ? Theme.accentDim : Theme.accent)
                                radius: Theme.r2
                                implicitWidth: 80
                                implicitHeight: Theme.controlHeight.md
                                Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
                            }
                            onClicked: {
                                if (!serverManager.activeServer) return;
                                serverManager.activeServer.setRoomName(
                                    channelSettings.roomId, nameField.text.trim());
                                nameField._original = nameField.text;
                            }
                        }
                    }
                }

                // Channel topic (Matrix m.room.topic). Plain single-line
                // for now — Matrix topics are descriptive text, not
                // formatted, so a TextField is sufficient.
                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: Theme.sp.s1
                    Text {
                        text: "TOPIC"
                        color: Theme.fg3
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.xs
                        font.weight: Theme.fontWeight.semibold
                        font.letterSpacing: Theme.trackWidest.xs
                    }
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: Theme.sp.s3

                        TextField {
                            id: topicField
                            Layout.fillWidth: true
                            placeholderText: "Describe what this channel is for"
                            placeholderTextColor: Theme.fg3
                            color: Theme.fg0
                            font.family: Theme.fontSans
                            font.pixelSize: Theme.fontSize.md
                            background: Rectangle {
                                color: Theme.bg0
                                radius: Theme.r2
                                border.color: topicField.activeFocus ? Theme.accent : Theme.line
                                border.width: 1
                            }
                            leftPadding: Theme.sp.s4
                            rightPadding: Theme.sp.s4
                            topPadding: Theme.sp.s3
                            bottomPadding: Theme.sp.s3

                            property string _original: ""
                            function _resync() {
                                if (!serverManager.activeServer
                                    || !serverManager.activeServer.roomListModel) {
                                    _original = "";
                                } else {
                                    _original = serverManager.activeServer.roomListModel
                                        .roomTopic(channelSettings.roomId);
                                }
                                text = _original;
                            }

                            Keys.onEscapePressed: _resync()
                            Keys.onReturnPressed: if (saveTopicBtn.enabled) saveTopicBtn.clicked()
                        }
                        Button {
                            id: saveTopicBtn
                            enabled: topicField.text !== topicField._original
                            Accessible.role: Accessible.Button
                            Accessible.name: qsTr("Save channel topic")
                            Accessible.description: saveTopicBtn.enabled
                                ? qsTr("Set this channel's topic to the text in the field")
                                : qsTr("Unavailable until you change the topic")
                            Accessible.onPressAction: if (saveTopicBtn.enabled) saveTopicBtn.clicked()
                            contentItem: Text {
                                text: "Save"
                                font.family: Theme.fontSans
                                font.pixelSize: Theme.fontSize.md
                                font.weight: Theme.fontWeight.semibold
                                color: saveTopicBtn.enabled ? Theme.onAccent : Theme.fg3
                                horizontalAlignment: Text.AlignHCenter
                                verticalAlignment: Text.AlignVCenter
                            }
                            background: Rectangle {
                                color: !saveTopicBtn.enabled ? Theme.bg2
                                     : (saveTopicBtn.hovered ? Theme.accentDim : Theme.accent)
                                radius: Theme.r2
                                implicitWidth: 80
                                implicitHeight: Theme.controlHeight.md
                                Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
                            }
                            onClicked: {
                                if (!serverManager.activeServer) return;
                                serverManager.activeServer.setRoomTopic(
                                    channelSettings.roomId, topicField.text);
                                topicField._original = topicField.text;
                            }
                        }
                    }
                }

                // Re-sync the editable fields whenever the popup is about to
                // show, so the user sees the freshest server-side values and
                // never the stale text from a previous edit session — and,
                // unlike onOpened, never paints that stale text first. These
                // two fields are written imperatively (the user types in them),
                // which is exactly the case D-C1 is about.
                Connections {
                    target: channelSettings
                    function onAboutToShow() {
                        nameField._resync();
                        topicField._resync();
                    }
                    // Reopened for a DIFFERENT channel without closing in
                    // between: the fields would otherwise still hold the
                    // previous channel's values.
                    function onRoomIdChanged() {
                        nameField._resync();
                        topicField._resync();
                    }
                    // D-M5: a rename arriving from elsewhere.
                    function onLiveRoomNameChanged() {
                        nameField._adoptRemote();
                    }
                }

                SettingRow {
                    title: "Slowmode"
                    description: "Members must wait this long between messages. Users with Manage messages bypass."
                    ThemedComboBox {
                        id: slowmodeCombo
                        implicitWidth: 160
                        // The visible label lives in the row's left column, so
                        // without this the box announces only its value.
                        Accessible.name: qsTr("Slowmode")
                        Accessible.description: qsTr("How long members must wait between messages")
                        readonly property var _presets: [
                            {label: "Off",        seconds: 0},
                            {label: "5 seconds",  seconds: 5},
                            {label: "10 seconds", seconds: 10},
                            {label: "30 seconds", seconds: 30},
                            {label: "1 minute",   seconds: 60},
                            {label: "5 minutes",  seconds: 300},
                            {label: "10 minutes", seconds: 600},
                            {label: "1 hour",     seconds: 3600}
                        ]
                        // The stored value. A value set elsewhere that is not
                        // one of the presets (a bot, another client, 15 s) gets
                        // its own row rather than being shown as "Off".
                        property int _stored: 0
                        model: {
                            var m = _presets.slice();
                            var found = false;
                            for (var i = 0; i < m.length; i++)
                                if (m[i].seconds === _stored) found = true;
                            if (!found && _stored > 0) {
                                var at = 0;
                                while (at < m.length && m[at].seconds < _stored) at++;
                                m.splice(at, 0, {label: _customLabel(_stored), seconds: _stored});
                            }
                            return m;
                        }
                        textRole: "label"
                        valueRole: "seconds"

                        function _customLabel(sec) {
                            if (sec % 3600 === 0) return (sec / 3600) + (sec === 3600 ? " hour" : " hours");
                            if (sec % 60 === 0) return (sec / 60) + (sec === 60 ? " minute" : " minutes");
                            return sec + (sec === 1 ? " second" : " seconds");
                        }

                        // Re-read the stored value whenever it may differ from
                        // what is shown: a sync bump, the dialog reopening, a
                        // different channel, and a refused write (the box would
                        // otherwise keep showing the value the server said no to).
                        Component.onCompleted: syncIndex()
                        Connections {
                            target: channelSettings
                            function on_GenChanged() { slowmodeCombo.syncIndex(); }
                            function onAboutToShow() { slowmodeCombo.syncIndex(); }
                            function onRoomIdChanged() { slowmodeCombo.syncIndex(); }
                        }
                        Connections {
                            target: serverManager.activeServer
                            ignoreUnknownSignals: true
                            function onStateWriteFailed(kind, status, error) {
                                if (kind === "channel-settings") slowmodeCombo.syncIndex();
                            }
                        }
                        function syncIndex() {
                            if (!serverManager.activeServer) return;
                            _stored = serverManager.activeServer.channelSlowmode(
                                channelSettings.roomId);
                            for (var i = 0; i < model.length; i++) {
                                if (model[i].seconds === _stored) {
                                    currentIndex = i;
                                    return;
                                }
                            }
                            currentIndex = 0;
                        }
                        onActivated: {
                            if (!serverManager.activeServer) return;
                            serverManager.activeServer.setChannelSlowmode(
                                channelSettings.roomId, model[currentIndex].seconds);
                        }
                    }
                }

                SettingRow {
                    id: privateRow
                    title: "Private channel"
                    description: "When on, @everyone is denied View Channel here. Only roles with an explicit Allow override can see it."

                    readonly property var _evOverride: channelSettings.overrideFor("role:everyone")
                    readonly property bool isPrivate: (_evOverride.deny & 0x1) !== 0

                    ThemedSwitch {
                        id: privateSwitch
                        checked: privateRow.isPrivate
                        // Label is in the row's left column. The name stays the
                        // stable noun; the platform reads the checked state.
                        Accessible.name: qsTr("Private channel")
                        Accessible.checkable: true
                        Accessible.checked: privateRow.isPrivate
                        Accessible.description: privateRow.isPrivate
                            ? qsTr("On. Everyone is denied View channel here except roles with an explicit Allow.")
                            : qsTr("Off. Everyone can see this channel.")
                        // Same path a click takes: flip, then emit, so the
                        // existing onToggled does the write.
                        Accessible.onPressAction: { privateSwitch.toggle(); privateSwitch.toggled(); }
                        Accessible.onToggleAction: { privateSwitch.toggle(); privateSwitch.toggled(); }
                        onToggled: {
                            if (!serverManager.activeServer) return;
                            var ov = privateRow._evOverride;
                            var deny = ov.deny;
                            if (checked) deny |= 0x1; else deny &= ~0x1;
                            serverManager.activeServer.setChannelOverride(
                                channelSettings.roomId, "role:everyone", ov.allow, deny);
                            // Follow the stored override again rather than
                            // the click: a refused write (403) left the
                            // switch showing a privacy the channel did not
                            // have (audit 3). It flips when the change lands.
                            checked = Qt.binding(function() { return privateRow.isPrivate; });
                        }
                    }
                }

                // ====== PERMISSIONS ======
                SectionHeader { text: "ROLE OVERRIDES" }

                Text {
                    Layout.fillWidth: true
                    text: "Pick a role, then tune its permissions in this channel. Allow grants, Deny revokes, Neutral inherits from the role's server-wide permissions."
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.sm
                    color: Theme.fg2
                    wrapMode: Text.WordWrap
                }

                RowLayout {
                    Layout.fillWidth: true
                    spacing: Theme.sp.s3
                    Text {
                        text: "ROLE"
                        color: Theme.fg3
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.xs
                        font.weight: Theme.fontWeight.semibold
                        font.letterSpacing: Theme.trackWidest.xs
                    }
                    ThemedComboBox {
                        id: roleCombo
                        Layout.fillWidth: true
                        Accessible.name: qsTr("Role")
                        Accessible.description: qsTr("Choose which role's permissions in this channel to edit")
                        model: serverManager.activeServer
                            ? serverManager.activeServer.serverRoles : []
                        textRole: "name"
                        currentIndex: 0
                    }
                }

                // Permission grid
                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 6

                    Repeater {
                        model: channelSettings.channelFlags
                        delegate: Rectangle {
                            Layout.fillWidth: true
                            implicitHeight: permRow.implicitHeight + Theme.sp.s4 * 2
                            radius: Theme.r2
                            color: Theme.bg2
                            border.color: Theme.line
                            border.width: 1

                            // One announcement for the label and its hint; the
                            // three segments stay separately reachable because
                            // they are separately actionable.
                            Accessible.role: Accessible.Pane
                            Accessible.name: flagInfo.label
                            Accessible.description: flagInfo.hint

                            readonly property var flagInfo: modelData
                            // Use activeServer + currentIndex + permissionsGeneration as deps
                            readonly property int _gen: channelSettings._gen
                            readonly property var selectedRole:
                                roleCombo.currentIndex >= 0 && roleCombo.model.length > 0
                                    ? roleCombo.model[roleCombo.currentIndex] : null
                            readonly property string targetKey: selectedRole
                                ? ("role:" + (selectedRole.id || selectedRole.name)) : ""
                            readonly property var current: channelSettings.overrideFor(targetKey)
                            readonly property int triState:
                                (current.allow & flagInfo.flag) !== 0 ?  1 :
                                (current.deny  & flagInfo.flag) !== 0 ? -1 : 0

                            function apply(newState) {
                                if (!serverManager.activeServer) return;
                                if (!targetKey) return;
                                var allow = current.allow & ~flagInfo.flag;
                                var deny  = current.deny  & ~flagInfo.flag;
                                if (newState === 1)  allow |= flagInfo.flag;
                                if (newState === -1) deny  |= flagInfo.flag;
                                serverManager.activeServer.setChannelOverride(
                                    channelSettings.roomId, targetKey, allow, deny);
                            }

                            RowLayout {
                                id: permRow
                                anchors.fill: parent
                                anchors.leftMargin: Theme.sp.s5
                                anchors.rightMargin: Theme.sp.s4
                                spacing: Theme.sp.s4

                                ColumnLayout {
                                    Layout.fillWidth: true
                                    spacing: 2
                                    Text {
                                        textFormat: Text.PlainText
                                        text: flagInfo.label
                                        // Carried by the row's own name.
                                        Accessible.ignored: true
                                        color: Theme.fg0
                                        font.family: Theme.fontSans
                                        font.pixelSize: Theme.fontSize.md
                                    }
                                    Text {
                                        visible: flagInfo.hint.length > 0
                                        Layout.fillWidth: true
                                        // Carried by the row's own description.
                                        Accessible.ignored: true
                                        textFormat: Text.PlainText
                                        text: flagInfo.hint
                                        color: Theme.fg2
                                        font.family: Theme.fontSans
                                        font.pixelSize: Theme.fontSize.sm
                                        wrapMode: Text.WordWrap
                                    }
                                }
                                TriToggle {
                                    state: triState
                                    subject: flagInfo.label
                                    onStateChangeRequested: function(s) { apply(s); }
                                }
                            }
                        }
                    }
                }

                Item { Layout.preferredHeight: Theme.sp.s3 }
            }
        }

        // Footer — changes save on toggle, so this is just a dismissal rail.
        // Keep it quiet: top hairline + right-aligned accent "Done".
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 64
            color: Theme.bg0
            Rectangle {
                anchors.top: parent.top
                width: parent.width
                height: 1
                color: Theme.line
                Accessible.ignored: true
            }
            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: Theme.sp.s7
                anchors.rightMargin: Theme.sp.s7
                Text {
                    Layout.fillWidth: true
                    text: "Changes save automatically."
                    color: Theme.fg3
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.sm
                }
                Rectangle {
                    id: doneBtn
                    Layout.preferredWidth: 120
                    Layout.preferredHeight: Theme.controlHeight.md
                    radius: Theme.r2
                    color: doneBtnMouse.containsMouse ? Theme.accentDim : Theme.accent
                    Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Done")
                    Accessible.description: qsTr("Close. Changes are already saved.")
                    Accessible.onPressAction: channelSettings.close()
                    Text {
                        anchors.centerIn: parent
                        text: "Done"
                        Accessible.ignored: true
                        color: Theme.onAccent
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.md
                        font.weight: Theme.fontWeight.semibold
                    }
                    MouseArea {
                        id: doneBtnMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: channelSettings.close()
                    }
                }
            }
        }
    }
}
