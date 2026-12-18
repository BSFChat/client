import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window
import BSFChat
import "../js/ChannelSelection.js" as ChannelSelection
import "../js/VoiceRosterView.js" as VoiceRosterView
import "../js/UserIdentity.js" as UserIdentity

Rectangle {
    id: channelListRoot
    color: Theme.bg1
    implicitWidth: Theme.layout.channelSidebarW

    // Everything the selected-row highlight depends on, read HERE and
    // handed to ChannelSelection.js as a plain object.
    //
    // Two reasons it is a snapshot rather than passing the connection
    // straight through. The binding's dependencies are captured from the
    // property reads this expression performs, so doing them in QML — all
    // three, unconditionally, with no branch that can skip one — is the
    // version whose reactivity is obvious rather than inferred. And it is
    // evaluated once per change instead of once per visible row.
    //
    // It also means the .js file only ever sees plain objects, which is
    // what tests/qml/tst_channelselection.qml can build.
    readonly property var selectionView: {
        var s = serverManager.activeServer;
        if (!s) return null;
        return {
            activeRoomId: s.activeRoomId,
            activeVoiceRoomId: s.activeVoiceRoomId,
            viewingVoiceRoom: s.viewingVoiceRoom
        };
    }

    // Category collapse state
    property var collapsedCategories: ({})

    // During a cross-category drag this is set to the categoryId the
    // pointer is currently over (or "__none__" when outside any
    // category / over the source). Category delegates watch this to
    // show an accent outline — gives the user a clear "this is where
    // I'm about to drop" affordance. Sentinel rather than "" because
    // "" is the uncategorized bucket's real ID.
    property string dropHoverCategoryId: "__none__"

    // Nudges the channel-row bindings when mute or read-state
    // changes. QSettings reads are not reactive, so we drive a
    // counter that row bindings reference. Bumped on mute toggle,
    // on room-switch (from MessageView via the same appSettings
    // path), and periodically via the refresh timer.
    property int muteGeneration: 0
    property int unreadGeneration: 0

    // External lastReadTs updates (e.g. MessageView persisting on
    // room-switch) used to be picked up by an 800 ms forever-timer, which
    // re-evaluated every channel row four times a minute — including while
    // the window was in the background. Settings now reports the write
    // directly, and only when the stored value actually moved.
    Connections {
        target: appSettings
        ignoreUnknownSignals: true
        function onLastReadTsChanged(roomId) {
            channelListRoot.unreadGeneration++;
        }
    }

    // selfPresence()/selfStatusMessage() are invokables; this is the
    // dependency that makes the user menu's status label follow them
    // (audit 3: it never updated).
    property int _presenceGen: 0
    Connections {
        target: serverManager.activeServer
        ignoreUnknownSignals: true
        function onPresenceChanged() { channelListRoot._presenceGen++; }
    }

    // The server is the authority on per-room notify level now, so its answer
    // can disagree with the local cache (level set from another device) or undo
    // a write it refused. Either way the cached QSettings value has already been
    // updated on the C++ side; this just makes the bindings notice.
    Connections {
        target: serverManager.activeServer
        ignoreUnknownSignals: true
        function onNotifyLevelChanged(roomId, level) {
            channelListRoot.muteGeneration++;
        }
    }

    function isCategoryCollapsed(catId) {
        return collapsedCategories[catId] === true;
    }

    function toggleCategoryCollapsed(catId) {
        // Copy into a fresh object so QML notices the property change.
        // Mutating-and-reassigning the same reference is a no-op as far as
        // `property var` change signals are concerned, which is why the
        // previous version silently did nothing.
        var c = {};
        for (var k in collapsedCategories) c[k] = collapsedCategories[k];
        c[catId] = !(collapsedCategories[catId] === true);
        collapsedCategories = c;
    }

    // Kind of thing the create-prompt is about to create. "category" |
    // "text" | "voice". Category ID scopes new channels; ignored for
    // "category" since we don't support nesting.
    function openCreatePrompt(kind, categoryId) {
        createPrompt.kind = kind;
        createPrompt.categoryId = categoryId || "";
        createPrompt.nameField.text = "";
        createPrompt.open();
        createPrompt.nameField.forceActiveFocus();
    }

    // Popup menu used by right-click on empty sidebar and by every "+" button.
    function openCreateMenu(x, y, categoryId) {
        createMenu.categoryId = categoryId || "";
        createMenu.popup(x, y);
    }

    // Drag-reorder commit. Given a sibling array and a (fromIdx,
    // toIdx), rewrites every channel's sortOrder so the final
    // ordering matches `siblings` with `fromIdx` spliced into
    // `toIdx`. Stride of 10 leaves room for future single-step
    // inserts without touching every sibling. Issuing all the
    // setChannelOrder writes back-to-back is fine — the server
    // timestamps them individually and the sync echo rebuilds the
    // sidebar from the canonical positions.
    function moveChannelTo(siblings, fromIdx, toIdx) {
        if (!serverManager.activeServer || !siblings) return;
        if (fromIdx === toIdx) return;
        if (fromIdx < 0 || fromIdx >= siblings.length) return;
        if (toIdx   < 0 || toIdx   >= siblings.length) return;
        var arr = siblings.slice();
        var moved = arr.splice(fromIdx, 1)[0];
        arr.splice(toIdx, 0, moved);
        for (var i = 0; i < arr.length; i++) {
            var want = i * 10;
            if (arr[i].sortOrder !== want) {
                serverManager.activeServer.setChannelOrder(arr[i].roomId, want);
            }
        }
    }

    // Look up which category a scene-Y coordinate falls inside. Walks
    // the outer Repeater's instantiated delegates; each exposes
    // `categoryId` + `categoryChannels` as explicit properties so we
    // don't have to peek into the model from here.
    //
    // Returns null if the Y isn't over any category (e.g. below the
    // last row's bottom), so the caller can keep the drag on its
    // source category.
    function dropTargetAt(sceneY) {
        var container = channelColumn;
        if (!container) return null;
        for (var i = 0; i < container.children.length; i++) {
            var cat = container.children[i];
            if (!cat || cat.categoryId === undefined) continue;
            var topLeft = cat.mapToItem(null, 0, 0);
            if (sceneY >= topLeft.y && sceneY <= topLeft.y + cat.height) {
                return {
                    categoryId: cat.categoryId,
                    categoryChannels: cat.categoryChannels,
                    top: topLeft.y,
                    height: cat.height
                };
            }
        }
        return null;
    }

    // Cross-category drop. Moves `roomId` into `destCategoryId`, then
    // writes a sortOrder that puts it at `destSlot` among the
    // destination's existing channels. We don't rewrite all sort
    // orders — inserting at `destSlot` gets a value between the
    // neighbours, leaving siblings unchanged. Matches how Discord
    // feels: one source channel moved, nothing else disturbed.
    function moveChannelAcross(roomId, destCategoryId, destChannels, destSlot) {
        if (!serverManager.activeServer) return;
        var arr = destChannels || [];
        // Clamp slot to [0, arr.length].
        var slot = Math.max(0, Math.min(arr.length, destSlot));
        var before = slot > 0 ? arr[slot - 1].sortOrder : null;
        var after  = slot < arr.length ? arr[slot].sortOrder : null;
        var newOrder;
        if (before === null && after === null) newOrder = 0;
        else if (before === null)              newOrder = after - 10;
        else if (after  === null)              newOrder = before + 10;
        else                                   newOrder = Math.floor((before + after) / 2);
        serverManager.activeServer.moveChannelToCategory(roomId, destCategoryId);
        serverManager.activeServer.setChannelOrder(roomId, newOrder);
    }

    // Root-level right-click handler: anywhere in the sidebar that isn't a
    // channel/category row (those consume their own right-clicks) opens the
    // create menu. acceptedButtons intentionally excludes LeftButton so
    // left-clicks continue to reach the sidebar's children normally.
    MouseArea {
        anchors.fill: parent
        acceptedButtons: Qt.RightButton
        // Right-click-only backdrop, not a control: it covers the whole
        // sidebar and naming it would put an unreachable "button" over
        // every row in it. The same create menu is on the "+" in the
        // CHANNELS header, which IS named.
        Accessible.ignored: true
        onClicked: (mouse) => {
            channelListRoot.openCreateMenu(mouse.x, mouse.y, "");
        }
    }

    // Unified Direct Messages view — overlays the regular channel
    // list while `serverManager.viewingDms` is true. Aggregates
    // every 1:1 room across every connected server into one flat
    // list. Selecting a row routes to the hosting server + room
    // without clearing DM mode, so the rail keeps the @ chip
    // highlighted.
    Item {
        id: dmView
        anchors.fill: parent
        visible: serverManager.viewingDms
        // Rebuilt whenever a connection reports a new DM / message.
        property int _gen: 0
        readonly property var _rooms: {
            dmView._gen;  // dep
            return serverManager.allDirectRooms();
        }
        readonly property var _invites: {
            dmView._gen;  // dep
            return serverManager.allDirectInvites();
        }

        Connections {
            target: serverManager
            ignoreUnknownSignals: true
            function onActiveServerChanged() { dmView._gen++; }
            function onViewingDmsChanged() {
                if (serverManager.viewingDms) dmView._gen++;
            }
        }
        // Per-connection signal wiring — every connection emits
        // directRoomsChanged / categorizedRoomsChanged independently,
        // and we want to rebuild when any of them fire.
        Instantiator {
            model: serverManager.servers
            active: true
            delegate: QtObject {
                property var conn: {
                    var i = index;
                    return serverManager.connectionAt(i);
                }
                property var directConn: conn
                    ? conn.directRoomsChanged.connect(function() { dmView._gen++; })
                    : null
                property var listConn: conn
                    ? conn.categorizedRoomsChanged.connect(function() { dmView._gen++; })
                    : null
                // Typing state tick — bump the generation so
                // delegates re-evaluate peerTyping and swap the
                // timestamp for the typing-dots indicator.
                property var typingConn: conn
                    ? conn.roomTypingChanged.connect(function() { dmView._gen++; })
                    : null
                // Presence changes arrive as per-user events; we
                // don't get a notification per DM peer, so just
                // re-pull on any sync update. Cheap — capped by
                // N DMs.
                property var presenceConn: conn
                    ? conn.messageReceived.connect(function() { dmView._gen++; })
                    : null
                property var inviteConn: conn
                    ? conn.pendingInvitesChanged.connect(function() { dmView._gen++; })
                    : null
                // Reading a DM clears its pill: hasUnreadChanged fires when
                // any unread count moves, DMs included. It used to be
                // messageReceived alone, so the pill outlived the read
                // (a regression from 247ad33).
                property var unreadConn: conn
                    ? conn.hasUnreadChanged.connect(function() { dmView._gen++; })
                    : null
            }
        }

        ColumnLayout {
            anchors.fill: parent
            spacing: 0

            // Header. Matches the normal server-name header's height
            // + type scale so switching modes doesn't reflow the row
            // below on desktop.
            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: 48
                color: Theme.bg1
                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: Theme.sp.s7
                    anchors.rightMargin: Theme.sp.s5
                    spacing: Theme.sp.s3
                    Icon { name: "at"; size: 16; color: Theme.fg0 }
                    Text {
                        text: "Direct Messages"
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.md
                        font.weight: Theme.fontWeight.semibold
                        color: Theme.fg0
                        Layout.fillWidth: true
                        Accessible.role: Accessible.StaticText
                        Accessible.name: qsTr("Direct messages")
                    }
                }
                Rectangle { anchors.bottom: parent.bottom; width: parent.width
                    height: 1; color: Theme.line
                    Accessible.ignored: true }
            }

            // "New DM" inline composer — accepts @user:host and
            // routes through the currently-active server's
            // createDirectMessage. As the user types, a suggestions
            // list appears below showing matches from every
            // connected server's known-members table so they can
            // pick without remembering full MXIDs.
            ColumnLayout {
                Layout.fillWidth: true
                Layout.leftMargin: Theme.sp.s3
                Layout.rightMargin: Theme.sp.s3
                Layout.topMargin: Theme.sp.s3
                spacing: Theme.sp.s2

                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 44
                    radius: Theme.r2
                    color: Theme.bg0
                    border.color: newDmField.activeFocus ? Theme.accent : Theme.line
                    border.width: 1
                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: Theme.sp.s3
                        anchors.rightMargin: Theme.sp.s1
                        spacing: Theme.sp.s3
                        Icon { name: "plus"; size: 13; color: Theme.fg2 }
                        TextField {
                            id: newDmField
                            Layout.fillWidth: true
                            Accessible.role: Accessible.EditableText
                            Accessible.name: qsTr("New direct message")
                            Accessible.description: qsTr(
                                "Search by name, or type a full user ID")
                            placeholderText: "New DM — search name or @user:server"
                            background: Item {}
                            color: Theme.fg0
                            placeholderTextColor: Theme.fg3
                            font.family: Theme.fontSans
                            font.pixelSize: Theme.fontSize.sm
                            selectByMouse: true
                            Keys.onReturnPressed: dmView._submitNewDm()
                            onTextChanged: dmView._refreshSuggestions()
                        }
                        Rectangle {
                            Layout.preferredWidth: 32
                            Layout.preferredHeight: 32
                            radius: Theme.r1
                            color: submitMouse.containsMouse
                                   && newDmField.text.trim().length > 0
                                   ? Theme.accentDim : Theme.accent
                            opacity: newDmField.text.trim().length > 0 ? 1.0 : 0.5
                            // Icon-only send affordance for the field above.
                            Accessible.role: Accessible.Button
                            Accessible.name: qsTr("Start direct message")
                            Accessible.description: newDmField.text.trim().length > 0
                                ? qsTr("Open a conversation with %1").arg(
                                      newDmField.text.trim())
                                : qsTr("Type a name or user ID first")
                            Accessible.onPressAction: if (newDmField.text.trim().length > 0)
                                                          dmView._submitNewDm()
                            Icon { anchors.centerIn: parent; name: "send"
                                   size: 12; color: Theme.onAccent }
                            MouseArea {
                                id: submitMouse
                                anchors.fill: parent
                                hoverEnabled: true
                                enabled: newDmField.text.trim().length > 0
                                cursorShape: enabled ? Qt.PointingHandCursor
                                                     : Qt.ArrowCursor
                                onClicked: dmView._submitNewDm()
                            }
                        }
                    }
                }

                // Live match list — only visible while the input
                // has content AND we have results. Click a row to
                // start / open the DM with that user on the
                // server they're known from.
                Rectangle {
                    visible: dmView._suggestions.length > 0
                             && newDmField.text.trim().length > 0
                    Layout.fillWidth: true
                    Layout.preferredHeight: Math.min(
                        dmView._suggestions.length * 44 + 4, 220)
                    radius: Theme.r2
                    color: Theme.bg0
                    border.color: Theme.line
                    border.width: 1

                    ListView {
                        id: suggestionList
                        anchors.fill: parent
                        anchors.margins: 2
                        clip: true
                        model: dmView._suggestions
                        boundsBehavior: Flickable.StopAtBounds

                        delegate: Rectangle {
                            width: ListView.view ? ListView.view.width : 0
                            height: 40
                            radius: Theme.r1
                            color: sugHover.containsMouse
                                   ? Theme.bg2 : "transparent"
                            Behavior on color {
                                ColorAnimation { duration: Theme.motion.fastMs }
                            }
                            // Name, id and hosting server are one hit, not
                            // three; the three Texts below are ignored.
                            Accessible.role: Accessible.ListItem
                            Accessible.name: {
                                var n = modelData.displayName || modelData.userId;
                                return modelData.serverName
                                    ? qsTr("%1, %2 on %3").arg(n)
                                          .arg(modelData.userId)
                                          .arg(modelData.serverName)
                                    : qsTr("%1, %2").arg(n).arg(modelData.userId);
                            }
                            Accessible.onPressAction: dmView._pickSuggestion(modelData)
                            RowLayout {
                                anchors.fill: parent
                                anchors.leftMargin: Theme.sp.s3
                                anchors.rightMargin: Theme.sp.s3
                                spacing: Theme.sp.s3

                                Rectangle {
                                    Layout.preferredWidth: 22
                                    Layout.preferredHeight: 22
                                    radius: Theme.r1
                                    color: Theme.senderColor(modelData.userId)
                                    Text {
                                        anchors.centerIn: parent
                                        textFormat: Text.PlainText
                                        text: {
                                            var n = modelData.displayName
                                                  || modelData.userId;
                                            var s = n.replace(/^[\s!-\/:-@\[-`\x7b-~]+/, "");
                                            return (s.length > 0 ? s.charAt(0) : "?")
                                                .toUpperCase();
                                        }
                                        font.family: Theme.fontSans
                                        font.pixelSize: 11
                                        font.weight: Theme.fontWeight.semibold
                                        color: Theme.onAccent
                                        Accessible.ignored: true
                                    }
                                }
                                ColumnLayout {
                                    Layout.fillWidth: true
                                    spacing: 0
                                    Text {
                                        textFormat: Text.PlainText
                                        text: modelData.displayName
                                              || modelData.userId
                                        font.family: Theme.fontSans
                                        font.pixelSize: Theme.fontSize.sm
                                        color: Theme.fg0
                                        elide: Text.ElideRight
                                        Layout.fillWidth: true
                                        Accessible.ignored: true
                                    }
                                    Text {
                                        textFormat: Text.PlainText
                                        text: modelData.userId
                                              + (modelData.serverName
                                                  ? " · " + modelData.serverName
                                                  : "")
                                        font.family: Theme.fontMono
                                        font.pixelSize: 10
                                        color: Theme.fg3
                                        elide: Text.ElideMiddle
                                        Layout.fillWidth: true
                                        Accessible.ignored: true
                                    }
                                }
                            }
                            MouseArea {
                                id: sugHover
                                anchors.fill: parent
                                hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor
                                onClicked: dmView._pickSuggestion(modelData)
                            }
                        }
                    }
                }
            }

            PendingInviteList {
                Layout.fillWidth: true
                Layout.topMargin: Theme.sp.s2
                title: qsTr("MESSAGE REQUESTS")
                invites: dmView._invites
            }

            ListView {
                id: dmListView
                Layout.fillWidth: true
                Layout.fillHeight: true
                Layout.topMargin: Theme.sp.s2
                clip: true
                spacing: 0
                boundsBehavior: Flickable.StopAtBounds
                ScrollBar.vertical: ThemedScrollBar {}
                model: dmView._rooms

                Text {
                    anchors.centerIn: parent
                    visible: dmListView.count === 0
                    text: "No direct messages yet.\n"
                        + "Start one with @user:server above."
                    horizontalAlignment: Text.AlignHCenter
                    color: Theme.fg3
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.sm
                }

                delegate: Rectangle {
                    id: dmRow
                    width: ListView.view ? ListView.view.width : 0
                    height: Theme.isMobile ? 60 : 52
                    // Same "what is the pane showing" rule as the channel
                    // rows — a DM is a text room, so it stops being the
                    // highlighted row while the VoiceRoom is up.
                    readonly property bool isActive: {
                        var s = serverManager.activeServer;
                        return !!s && s.serverUrl === modelData.serverUrl
                            && ChannelSelection.textRowSelected(
                                   modelData.roomId, channelListRoot.selectionView);
                    }
                    color: isActive ? Theme.bg3
                         : rowMouse.containsMouse ? Theme.bg2 : "transparent"
                    Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }

                    // One sentence for the row: who, where, and what is
                    // new. Everything inside it is ignored, so a screen
                    // reader does not walk avatar-letter, name, subtitle,
                    // typing dots and unread pill one at a time.
                    Accessible.role: Accessible.ListItem
                    Accessible.name: {
                        var out = modelData.peerDisplayName || modelData.peerId;
                        if (modelData.peerPresence === "online")
                            out = qsTr("%1, online").arg(out);
                        else if (modelData.peerPresence === "unavailable")
                            out = qsTr("%1, away").arg(out);
                        if (modelData.peerStatusMessage
                            && modelData.peerStatusMessage.length > 0)
                            out = qsTr("%1, %2").arg(out)
                                      .arg(modelData.peerStatusMessage);
                        else
                            out = qsTr("%1, on %2").arg(out).arg(
                                      modelData.serverName || modelData.serverUrl);
                        if (modelData.peerTyping === true)
                            out = qsTr("%1, typing").arg(out);
                        else if (modelData.unreadCount > 0)
                            out = qsTr("%1, %n unread", "", modelData.unreadCount)
                                      .arg(out);
                        return out;
                    }
                    Accessible.onPressAction: serverManager.openRoom(modelData.serverIndex,
                                                                     modelData.roomId)
                    activeFocusOnTab: true
                    Keys.onReturnPressed: serverManager.openRoom(modelData.serverIndex,
                                                                 modelData.roomId)
                    Keys.onEnterPressed: serverManager.openRoom(modelData.serverIndex,
                                                                modelData.roomId)
                    Keys.onSpacePressed: serverManager.openRoom(modelData.serverIndex,
                                                                modelData.roomId)
                    Keys.onMenuPressed: dmRowMenu.openFor(modelData.serverIndex,
                                                          modelData.roomId,
                                                          modelData.peerDisplayName
                                                              || modelData.peerId)
                    border.width: activeFocus ? 2 : 0
                    border.color: Theme.accent

                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: Theme.sp.s4
                        anchors.rightMargin: Theme.sp.s4
                        spacing: Theme.sp.s3

                        Item {
                            Layout.preferredWidth: 32
                            Layout.preferredHeight: 32
                            Rectangle {
                                anchors.fill: parent
                                radius: Theme.r2
                                color: Theme.senderColor(modelData.peerId)
                                Text {
                                    anchors.centerIn: parent
                                    textFormat: Text.PlainText
                                    text: {
                                        var n = modelData.peerDisplayName
                                              || modelData.peerId;
                                        var s = n.replace(/^[\s!-\/:-@\[-`\x7b-~]+/, "");
                                        return (s.length > 0 ? s.charAt(0) : "?")
                                            .toUpperCase();
                                    }
                                    font.family: Theme.fontSans
                                    font.pixelSize: 13
                                    font.weight: Theme.fontWeight.semibold
                                    color: Theme.onAccent
                                    Accessible.ignored: true
                                }
                            }
                            // Presence dot overlaid on the bottom-
                            // right of the avatar chip. Same
                            // vocabulary as MemberList's presence
                            // halo. Hidden when the server hasn't
                            // told us anything about this user
                            // (empty string) so we don't render a
                            // misleading grey dot.
                            Rectangle {
                                anchors.right: parent.right
                                anchors.bottom: parent.bottom
                                anchors.rightMargin: -1
                                anchors.bottomMargin: -1
                                width: 10; height: 10
                                radius: 5
                                border.color: Theme.bg1
                                border.width: 2
                                visible: modelData.peerPresence !== undefined
                                         && modelData.peerPresence.length > 0
                                color: {
                                    switch (modelData.peerPresence) {
                                    case "online":      return Theme.online;
                                    case "unavailable": return Theme.warn;
                                    default:            return Theme.fg3;
                                    }
                                }
                                // Presence is in the row's name.
                                Accessible.ignored: true
                            }
                        }

                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 0
                            Text {
                                textFormat: Text.PlainText
                                text: modelData.peerDisplayName
                                      || modelData.peerId
                                font.family: Theme.fontSans
                                font.pixelSize: Theme.fontSize.base
                                font.weight: modelData.unreadCount > 0
                                    ? Theme.fontWeight.semibold
                                    : Theme.fontWeight.medium
                                color: Theme.fg0
                                elide: Text.ElideRight
                                Layout.fillWidth: true
                                Accessible.ignored: true
                            }
                            // Sub-label: prefer the peer's custom
                            // status message if they've set one,
                            // else show the hosting server (which
                            // is useful when the user is in DMs
                            // across multiple servers).
                            Text {
                                textFormat: Text.PlainText
                                text: {
                                    if (modelData.peerStatusMessage
                                        && modelData.peerStatusMessage.length > 0) {
                                        return modelData.peerStatusMessage;
                                    }
                                    return modelData.serverName
                                        || modelData.serverUrl;
                                }
                                font.family: Theme.fontSans
                                font.pixelSize: Theme.fontSize.xs
                                font.italic: modelData.peerStatusMessage
                                    && modelData.peerStatusMessage.length > 0
                                color: Theme.fg3
                                elide: Text.ElideRight
                                Layout.fillWidth: true
                                Accessible.ignored: true
                            }
                        }

                        // Right-edge trailing: typing indicator
                        // wins over the unread pill — if the peer
                        // is live-typing we want that signal front
                        // and centre. Three pulsing dots, same
                        // vocabulary as MessageInput's upload
                        // activity indicator.
                        Row {
                            visible: modelData.peerTyping === true
                            spacing: 3
                            // Pulse dots — "typing" is in the row's name.
                            Accessible.ignored: true
                            Repeater {
                                model: 3
                                delegate: Rectangle {
                                    required property int index
                                    width: 5; height: 5; radius: 2.5
                                    color: Theme.accent
                                    opacity: 0.35
                                    SequentialAnimation on opacity {
                                        loops: Animation.Infinite
                                        running: parent.parent.visible
                                        PauseAnimation { duration: index * 140 }
                                        NumberAnimation { to: 1.0; duration: 280 }
                                        NumberAnimation { to: 0.35; duration: 280 }
                                        PauseAnimation { duration: (2 - index) * 140 }
                                    }
                                }
                            }
                        }
                        // Unread pill, suppressed while typing.
                        Rectangle {
                            visible: modelData.unreadCount > 0
                                     && modelData.peerTyping !== true
                            implicitWidth: Math.max(20, unreadText.implicitWidth + 10)
                            implicitHeight: 18
                            radius: 9
                            color: Theme.danger
                            // The count is already in the row's name.
                            Accessible.ignored: true
                            Text {
                                id: unreadText
                                anchors.centerIn: parent
                                textFormat: Text.PlainText
                                text: modelData.unreadCount > 99
                                    ? "99+" : modelData.unreadCount
                                color: Theme.onAccent
                                font.family: Theme.fontSans
                                font.pixelSize: 10
                                font.weight: Theme.fontWeight.semibold
                                Accessible.ignored: true
                            }
                        }
                    }

                    MouseArea {
                        id: rowMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        acceptedButtons: Qt.LeftButton | Qt.RightButton
                        onPressAndHold: dmRowMenu.openFor(modelData.serverIndex,
                                                          modelData.roomId,
                                                          modelData.peerDisplayName
                                                              || modelData.peerId)
                        onClicked: (mouse) => {
                            if (mouse.button === Qt.RightButton) {
                                dmRowMenu.openFor(modelData.serverIndex, modelData.roomId,
                                                  modelData.peerDisplayName || modelData.peerId);
                                return;
                            }
                            // Switch to the owning server without
                            // clearing DM mode, then select the DM
                            // room. The @ chip stays highlighted.
                            // openRoom skips that server's channel
                            // restore, which history-filled a channel
                            // nobody asked for.
                            serverManager.openRoom(modelData.serverIndex,
                                                   modelData.roomId);
                        }
                    }
                }
            }
        }

        property var _suggestions: []

        function _refreshSuggestions() {
            var q = newDmField.text.trim();
            if (q.length === 0) { _suggestions = []; return; }
            _suggestions = serverManager.searchKnownUsers(q, 8);
        }

        function _pickSuggestion(m) {
            // Route createDirectMessage through the correct
            // connection — otherwise a user known only on server B
            // but typed while server A is active would end up with
            // a DM against a different homeserver that doesn't
            // host the account.
            serverManager.setActiveServer(m.serverIndex);
            var s = serverManager.activeServer;
            if (!s) return;
            if (m.userId === s.userId) return;
            // Jumps to the existing DM if there is one, creates
            // otherwise — the connection decides, not this file.
            s.createDirectMessage(m.userId);
            newDmField.text = "";
            _suggestions = [];
        }

        function _submitNewDm() {
            // If there's exactly one suggestion and the user hits
            // Enter without picking, take the first suggestion —
            // that's the typical "I typed what I wanted, just go"
            // flow. Otherwise fall back to raw MXID parsing.
            if (_suggestions.length > 0) {
                _pickSuggestion(_suggestions[0]);
                return;
            }
            var target = newDmField.text.trim();
            if (target.length === 0) return;
            if (!target.startsWith("@") && target.indexOf(":") > 0) {
                target = "@" + target;
            }
            var s = serverManager.activeServer;
            if (!s) {
                if (serverManager.servers.rowCount() > 0) {
                    serverManager.setActiveServer(0);
                    s = serverManager.activeServer;
                }
            }
            if (!s) return;
            if (target === s.userId) { newDmField.text = ""; return; }
            s.createDirectMessage(target);
            newDmField.text = "";
        }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0
        visible: !serverManager.viewingDms

        // Server name header (SPEC §3.2 top, 48h)
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 48
            color: Theme.bg1

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: Theme.sp.s7
                anchors.rightMargin: Theme.sp.s5
                spacing: Theme.sp.s3

                Text {
                    Layout.fillWidth: true
                    verticalAlignment: Text.AlignVCenter
                    textFormat: Text.PlainText
                    text: serverManager.activeServer ? serverManager.activeServer.serverName : "BSFChat"
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.lg
                    font.weight: Theme.fontWeight.semibold
                    font.letterSpacing: Theme.trackTight.lg
                    color: Theme.fg0
                    elide: Text.ElideRight
                    Accessible.role: Accessible.StaticText
                    Accessible.name: serverManager.activeServer
                        ? qsTr("Server %1").arg(
                              serverManager.activeServer.serverName)
                        : qsTr("BSFChat")
                }

                // Settings gear.
                //
                // Shown to every member of a server, not only to members who
                // may change something — and that is a deliberate reversal.
                //
                // It used to be gated on canManageRoles || canManageChannel ||
                // canKick || canBan, and vanished silently for everyone else.
                // On 2026-09-20 that cost a support call and an SSH session
                // into the production database: a server's own owner could not
                // find Server Settings, because he was signed in as an OIDC
                // account holding only @everyone while a DIFFERENT account of
                // his held the admin role. A missing gear says "this product
                // has no server settings". It cannot say "you, this account,
                // may not use them" — and those are the two things the person
                // in front of it needs to tell apart.
                //
                // So the gear stays, muted, and the modal behind it explains.
                // That is the same shape BotManagerPane already uses for its
                // own permission (the Bots nav row is present for everybody and
                // the PAGE explains), and the same reason: hiding the entry
                // point makes the feature undiscoverable to the owner who has
                // not yet granted it to the account they are actually using.
                //
                // "Clean" is preserved by what is behind it: a locked gear
                // opens onto one sentence and the signed-in identity, never
                // onto a modal full of controls that do nothing.
                Icon {
                    id: settingsGear
                    name: "settings"
                    size: 18
                    // permissionsGeneration is a real int dependency the
                    // AOT compiler won't eliminate; bumped by every
                    // apply*Event handler in ServerConnection.
                    readonly property bool unlocked: {
                        if (!serverManager.activeServer) return false;
                        var sc = serverManager.activeServer;
                        if (sc.permissionsGeneration < 0) return false;
                        return sc.canOpenServerSettings();
                    }
                    color: settingsGear.unlocked
                         ? (settingsGearMouse.containsMouse ? Theme.fg0 : Theme.fg2)
                         : (settingsGearMouse.containsMouse ? Theme.fg2 : Theme.fg3)
                    visible: !!serverManager.activeServer
                    Layout.alignment: Qt.AlignVCenter

                    // Names the account in the tooltip as well as in the modal.
                    // Hovering the thing that is not working is the cheapest
                    // possible step, and "which account am I?" is the question
                    // the incident turned on.
                    // Plain text: it carries the account's user id.
                    PlainToolTip {
                        visible: settingsGearMouse.containsMouse
                        delay: 400
                        text: settingsGear.unlocked
                            ? "Server Settings"
                            : ("Server Settings — not available to "
                               + (serverManager.activeServer
                                  ? serverManager.activeServer.userId : ""))
                    }

                    // Icon.qml ignores every icon, on the grounds that an
                    // icon is ornament inside a named control. This one is
                    // the control, so it opts back in. The locked case
                    // names the account for the same reason the tooltip
                    // does — "which account am I?" is the whole question.
                    Accessible.ignored: false
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Server settings")
                    Accessible.description: settingsGear.unlocked
                        ? qsTr("Open this server's settings")
                        : qsTr("Not available to %1").arg(
                              serverManager.activeServer
                              ? serverManager.activeServer.userId : "")
                    Accessible.onPressAction: serverSettings.open()

                    MouseArea {
                        id: settingsGearMouse
                        anchors.fill: parent
                        // The glyph is 18 px. On a phone this is the ONLY
                        // route into Server Settings — the drawer's channel
                        // header is where it lives and the overflow menu does
                        // not carry it — so the hit area is grown to the 44 pt
                        // minimum around it rather than the icon being drawn
                        // bigger, which would unbalance a 48 px header row.
                        // Same idiom as the pinned list's unpin control.
                        anchors.margins: Theme.isMobile ? -(44 - 18) / 2 : 0
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        // Opened in both cases. The popup decides what to show;
                        // a click that does nothing would be a third state, and
                        // indistinguishable from a broken button.
                        onClicked: serverSettings.open()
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

        // This server's channel invites (DM invites are in the @ view).
        PendingInviteList {
            id: channelInvites
            Layout.fillWidth: true
            Layout.topMargin: Theme.sp.s2
            invites: {
                var s = serverManager.activeServer;
                if (!s) return [];
                var out = [];
                var all = s.pendingInvites;
                for (var i = 0; i < all.length; ++i)
                    if (!all[i].isDirect) out.push(all[i]);
                return out;
            }
        }

        // Direct Messages section — rendered above the channel list.
        // Uses ServerConnection.directRooms() which returns one entry
        // per 1:1 room the current user has ever created/persisted on
        // this server. Empty ⇒ whole section collapses to zero height.
        Item {
            id: dmSection
            Layout.fillWidth: true
            Layout.preferredHeight: dmSectionColumn.implicitHeight
            visible: serverManager.activeServer !== null
                  && dmRepeater.count > 0

            // directRooms() is a Q_INVOKABLE, so reading it creates no
            // binding dependency and a new DM never appeared until something
            // else forced a rebuild (in practice, a server switch). Naming the
            // signal in an expression does not subscribe to it either — that
            // reads a property called "directRoomsChanged", which does not
            // exist. A Connections handler is the dependency; the repeater's
            // model binding reads the counter it bumps.
            property int _dmGen: 0
            Connections {
                target: serverManager.activeServer
                ignoreUnknownSignals: true
                function onDirectRoomsChanged() { dmSection._dmGen++; }
            }

            ColumnLayout {
                id: dmSectionColumn
                anchors.left: parent.left
                anchors.right: parent.right
                spacing: 0

                RowLayout {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 40
                    Layout.leftMargin: Theme.sp.s7
                    Layout.rightMargin: Theme.sp.s3

                    Text {
                        text: "DIRECT MESSAGES"
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.xs
                        font.weight: Theme.fontWeight.semibold
                        font.letterSpacing: Theme.trackWidest.xs
                        color: Theme.fg3
                        Layout.fillWidth: true
                        verticalAlignment: Text.AlignVCenter
                        // Named rather than left to the raw string: a
                        // wide-tracked all-caps label is spelled out
                        // letter by letter by some bridges.
                        Accessible.role: Accessible.StaticText
                        Accessible.name: qsTr("Direct messages")
                    }
                    Text {
                        id: dmPlus
                        text: "+"
                        font.pixelSize: Theme.fontSize.xl
                        color: dmPlusMouse.containsMouse || activeFocus ? Theme.accent : Theme.fg2
                        Layout.alignment: Qt.AlignVCenter
                        // A "+" is not a name. This is the control, so it
                        // carries one; the glyph is what it looks like.
                        Accessible.role: Accessible.Button
                        Accessible.name: qsTr("New direct message")
                        Accessible.onPressAction: newDmPrompt.open()
                        activeFocusOnTab: true
                        Keys.onReturnPressed: newDmPrompt.open()
                        Keys.onEnterPressed: newDmPrompt.open()
                        Keys.onSpacePressed: newDmPrompt.open()
                        MouseArea {
                            id: dmPlusMouse
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: newDmPrompt.open()
                        }
                    }
                }

                Repeater {
                    id: dmRepeater
                    model: {
                        dmSection._dmGen;  // dependency — see _dmGen above
                        return serverManager.activeServer
                            ? serverManager.activeServer.directRooms() : [];
                    }

                    delegate: Item {
                        width: channelListRoot.width
                        height: 36

                        readonly property bool _active:
                            ChannelSelection.textRowSelected(
                                modelData.roomId, channelListRoot.selectionView)

                        Rectangle {
                            anchors.fill: parent
                            anchors.leftMargin: Theme.sp.s2
                            anchors.rightMargin: Theme.sp.s2
                            radius: Theme.r1
                            color: _active ? Theme.bg3
                                 : (dmRowMouse.containsMouse ? Theme.bg2 : "transparent")
                            Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }

                            // Peer + presence in one announcement; the
                            // avatar letter, the dot and the name Text are
                            // ignored so it is not read four times.
                            Accessible.role: Accessible.ListItem
                            Accessible.name: {
                                var s = serverManager.activeServer;
                                var n = modelData.peerDisplayName || modelData.peerId;
                                var p = s ? s.presenceFor(modelData.peerId) : "offline";
                                var out = p === "online" ? qsTr("%1, online").arg(n)
                                                         : qsTr("%1, offline").arg(n);
                                return _active ? qsTr("%1, showing").arg(out) : out;
                            }
                            Accessible.onPressAction: {
                                if (serverManager.activeServer)
                                    serverManager.activeServer.setActiveRoom(modelData.roomId);
                            }

                            RowLayout {
                                anchors.fill: parent
                                anchors.leftMargin: Theme.sp.s3
                                anchors.rightMargin: Theme.sp.s3
                                spacing: Theme.sp.s3

                                Item {
                                    Layout.preferredWidth: 22
                                    Layout.preferredHeight: 22
                                    Rectangle {
                                        anchors.fill: parent
                                        radius: Theme.r2
                                        color: Theme.senderColor(modelData.peerId)
                                        Text {
                                            anchors.centerIn: parent
                                            textFormat: Text.PlainText
                                            text: {
                                                var n = (modelData.peerDisplayName || modelData.peerId || "?");
                                                var stripped = n.replace(/^[\s!-\/:-@\[-`\x7b-~]+/, "");
                                                return (stripped.charAt(0) || "?").toUpperCase();
                                            }
                                            font.family: Theme.fontSans
                                            font.pixelSize: 11
                                            font.weight: Theme.fontWeight.semibold
                                            color: Theme.onAccent
                                            Accessible.ignored: true
                                        }
                                    }
                                    // Tiny presence dot bottom-right.
                                    Rectangle {
                                        anchors.right: parent.right
                                        anchors.bottom: parent.bottom
                                        anchors.rightMargin: -1
                                        anchors.bottomMargin: -1
                                        width: 7; height: 7; radius: 3.5
                                        readonly property string _state: {
                                            var s = serverManager.activeServer;
                                            return s ? s.presenceFor(modelData.peerId) : "offline";
                                        }
                                        color: _state === "online" ? Theme.online : Theme.bg1
                                        border.width: 1.5
                                        border.color: _state === "offline" ? Theme.fg3 : Theme.bg1
                                        Accessible.ignored: true
                                    }
                                }

                                Text {
                                    textFormat: Text.PlainText
                                    text: modelData.peerDisplayName || modelData.peerId
                                    font.family: Theme.fontSans
                                    font.pixelSize: Theme.fontSize.base
                                    color: _active ? Theme.fg0 : Theme.fg1
                                    elide: Text.ElideRight
                                    Layout.fillWidth: true
                                    Accessible.ignored: true
                                }
                            }

                            activeFocusOnTab: true
                            border.width: activeFocus ? 2 : 0
                            border.color: Theme.accent
                            Keys.onReturnPressed: serverManager.activeServer
                                && serverManager.activeServer.setActiveRoom(modelData.roomId)
                            Keys.onEnterPressed: serverManager.activeServer
                                && serverManager.activeServer.setActiveRoom(modelData.roomId)
                            Keys.onSpacePressed: serverManager.activeServer
                                && serverManager.activeServer.setActiveRoom(modelData.roomId)
                            Keys.onMenuPressed: dmRowMenu.openFor(
                                serverManager.activeServerIndex, modelData.roomId,
                                modelData.peerDisplayName || modelData.peerId)

                            MouseArea {
                                id: dmRowMouse
                                anchors.fill: parent
                                hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor
                                acceptedButtons: Qt.LeftButton | Qt.RightButton
                                onPressAndHold: dmRowMenu.openFor(
                                    serverManager.activeServerIndex, modelData.roomId,
                                    modelData.peerDisplayName || modelData.peerId)
                                onClicked: (mouse) => {
                                    if (mouse.button === Qt.RightButton) {
                                        dmRowMenu.openFor(
                                            serverManager.activeServerIndex, modelData.roomId,
                                            modelData.peerDisplayName || modelData.peerId);
                                        return;
                                    }
                                    if (serverManager.activeServer)
                                        serverManager.activeServer.setActiveRoom(modelData.roomId);
                                }
                            }
                        }
                    }
                }

                // Thin divider separating DMs from regular channels.
                Rectangle {
                    Layout.fillWidth: true
                    Layout.leftMargin: Theme.sp.s7
                    Layout.rightMargin: Theme.sp.s5
                    Layout.topMargin: Theme.sp.s3
                    Layout.preferredHeight: 1
                    color: Theme.lineSoft
                    Accessible.ignored: true
                }
            }
        }

        // Channel category header with "+" button
        Item {
            Layout.fillWidth: true
            Layout.preferredHeight: 40
            visible: serverManager.activeServer !== null

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: Theme.sp.s7
                anchors.rightMargin: Theme.sp.s3

                Text {
                    text: "CHANNELS"
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.xs
                    font.weight: Theme.fontWeight.semibold
                    font.letterSpacing: Theme.trackWidest.xs
                    color: Theme.fg3
                    Layout.fillWidth: true
                    Accessible.role: Accessible.StaticText
                    Accessible.name: qsTr("Channels")
                }

                // Create room/category button — opens the same context menu
                // as right-click on empty sidebar, for discoverability.
                Text {
                    id: topPlus
                    text: "+"
                    font.pixelSize: Theme.fontSize.xl
                    color: topPlusMouse.containsMouse || activeFocus ? Theme.accent : Theme.fg2
                    Layout.alignment: Qt.AlignVCenter

                    // Opens the create menu (category / text / voice), the
                    // same one the sidebar's right-click backdrop opens —
                    // and, for a screen-reader user, the only one of the
                    // two that can be reached at all.
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Create channel or category")
                    Accessible.onPressAction: {
                        var p = topPlus.mapToItem(channelListRoot, 0, topPlus.height);
                        channelListRoot.openCreateMenu(p.x, p.y, "");
                    }
                    // Keyboard reachable (audit 3: the "+" buttons were mouse-only).
                    activeFocusOnTab: true
                    function activate() {
                        var p = topPlus.mapToItem(channelListRoot, 0, topPlus.height);
                        channelListRoot.openCreateMenu(p.x, p.y, "");
                    }
                    Keys.onReturnPressed: activate()
                    Keys.onEnterPressed: activate()
                    Keys.onSpacePressed: activate()

                    MouseArea {
                        id: topPlusMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: {
                            var p = topPlus.mapToItem(channelListRoot, 0, topPlus.height);
                            channelListRoot.openCreateMenu(p.x, p.y, "");
                        }
                    }
                }
            }
        }

        // Category-structured channel list
        Flickable {
            Layout.fillWidth: true
            Layout.fillHeight: true
            contentHeight: channelColumn.implicitHeight
            clip: true
            boundsBehavior: Flickable.StopAtBounds

            ScrollBar.vertical: ThemedScrollBar {}

            Column {
                id: channelColumn
                width: parent.width

                Repeater {
                    model: serverManager.activeServer ? serverManager.activeServer.categorizedRooms : []

                    delegate: Item {
                        id: categoryDelegate
                        width: channelColumn.width
                        // Size to the inner content Column; Column's
                        // implicitHeight tracks the stacked kids so we
                        // re-flow when channels collapse/expand.
                        implicitHeight: categoryContent.implicitHeight
                        height: implicitHeight

                        // Exposed to channelListRoot's drop-target
                        // scanner so it can attribute a scene-Y to
                        // the right category without hit-testing the
                        // private delegate hierarchy.
                        readonly property string categoryId: modelData.categoryId || ""
                        readonly property var    categoryChannels: modelData.channels || []

                        // Drop-target highlight: accent-tinted backdrop
                        // + dashed-feel border when this category is the
                        // active drop target. Sits behind the content
                        // (z: -1) so channels remain fully interactive.
                        Rectangle {
                            anchors.fill: parent
                            anchors.margins: 2
                            z: -1
                            radius: Theme.r2
                            // Drag affordance only, and drag is a
                            // desktop-pointer gesture to begin with.
                            Accessible.ignored: true
                            visible: channelListRoot.dropHoverCategoryId === categoryDelegate.categoryId
                            color: Qt.rgba(Theme.accent.r, Theme.accent.g,
                                           Theme.accent.b, 0.12)
                            border.color: Theme.accent
                            border.width: 1
                            Behavior on opacity { NumberAnimation { duration: Theme.motion.fastMs } }
                        }

                        Column {
                            id: categoryContent
                            width: parent.width

                        // Category header (skip for uncategorized).
                        Item {
                            id: catHeader
                            width: parent.width
                            // Tall enough on mobile to hold a 44 pt "+"
                            // and to be a collapse target a finger can hit.
                            height: modelData.categoryId !== ""
                                ? (Theme.isMobile ? Theme.touchTarget : 32) : 0
                            visible: modelData.categoryId !== ""

                            // The header is the collapse control, so it is
                            // the node the state hangs off. `checked` means
                            // collapsed; the name stays the category so it
                            // does not flip under the user, and the
                            // description says which way round "checked" is.
                            Accessible.role: Accessible.CheckBox
                            Accessible.name: modelData.categoryName || ""
                            Accessible.checkable: true
                            Accessible.checked: channelListRoot.isCategoryCollapsed(
                                                    modelData.categoryId)
                            Accessible.description:
                                channelListRoot.isCategoryCollapsed(modelData.categoryId)
                                ? qsTr("Collapsed. Activate to show its channels.")
                                : qsTr("Expanded. Activate to hide its channels.")
                            Accessible.onToggleAction:
                                channelListRoot.toggleCategoryCollapsed(modelData.categoryId)
                            Accessible.onPressAction:
                                channelListRoot.toggleCategoryCollapsed(modelData.categoryId)
                            activeFocusOnTab: true
                            Keys.onReturnPressed: channelListRoot.toggleCategoryCollapsed(modelData.categoryId)
                            Keys.onEnterPressed: channelListRoot.toggleCategoryCollapsed(modelData.categoryId)
                            Keys.onSpacePressed: channelListRoot.toggleCategoryCollapsed(modelData.categoryId)

                            // Backdrop click handler — left-click toggles
                            // collapse/expand; right-click opens the
                            // create menu scoped to this category. Child
                            // MouseAreas (the "+" add button) steal their
                            // own clicks because they're declared later
                            // and land on top.
                            MouseArea {
                                id: catHeaderMouse
                                anchors.fill: parent
                                acceptedButtons: Qt.LeftButton | Qt.RightButton
                                cursorShape: Qt.PointingHandCursor
                                hoverEnabled: true
                                onClicked: (mouse) => {
                                    if (mouse.button === Qt.RightButton) {
                                        var p = mapToItem(channelListRoot, mouse.x, mouse.y);
                                        channelListRoot.openCreateMenu(
                                            p.x, p.y, modelData.categoryId);
                                    } else {
                                        toggleCategoryCollapsed(modelData.categoryId);
                                    }
                                }
                                // Touch path to the same create menu.
                                onPressAndHold: (mouse) => {
                                    if (typeof haptics !== "undefined")
                                        haptics.longPress();
                                    var ph = mapToItem(channelListRoot, mouse.x, mouse.y);
                                    channelListRoot.openCreateMenu(
                                        ph.x, ph.y, modelData.categoryId);
                                }
                            }

                            RowLayout {
                                anchors.fill: parent
                                anchors.leftMargin: Theme.sp.s2
                                anchors.rightMargin: Theme.sp.s2

                                // Collapse chevron — rotates rather than
                                // swapping glyphs so the transition is
                                // continuous. Angle 0 = pointing right
                                // (collapsed); 90 = pointing down (open).
                                Icon {
                                    name: "chevron-right"
                                    size: 12
                                    color: catHeaderMouse.containsMouse
                                        ? Theme.fg0 : Theme.fg3
                                    rotation: isCategoryCollapsed(modelData.categoryId) ? 0 : 90
                                    Behavior on rotation {
                                        NumberAnimation { duration: Theme.motion.fastMs
                                                          easing.type: Easing.BezierSpline
                                                          easing.bezierCurve: Theme.motion.bezier }
                                    }
                                    Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
                                }

                                Text {
                                    textFormat: Text.PlainText
                                    text: modelData.categoryName ? modelData.categoryName.toUpperCase() : ""
                                    font.family: Theme.fontSans
                                    font.pixelSize: Theme.fontSize.xs
                                    font.weight: Theme.fontWeight.semibold
                                    font.letterSpacing: Theme.trackWidest.xs
                                    color: catHeaderMouse.containsMouse
                                        ? Theme.fg1 : Theme.fg3
                                    Layout.fillWidth: true
                                    Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
                                    // The header above is named after this.
                                    Accessible.ignored: true
                                }

                                // "+" to add channel in this category.
                                // Reveal-on-hover so the resting header
                                // stays quiet; covers the chevron+label
                                // vocabulary used in ServerSettings.
                                Rectangle {
                                    id: catPlus
                                    // Full touch target on mobile: at 22 px this
                                    // is half Apple's 44 pt minimum, and it is
                                    // the only always-visible way to create a
                                    // channel once reveal-on-hover is gone.
                                    Layout.preferredWidth: Theme.isMobile
                                        ? Theme.touchTarget : 22
                                    Layout.preferredHeight: Theme.isMobile
                                        ? Theme.touchTarget : 22
                                    Layout.alignment: Qt.AlignVCenter
                                    radius: Theme.r1
                                    color: catPlusMouse.containsMouse || activeFocus
                                        ? Theme.bg3 : "transparent"
                                    // Reveal-on-hover keeps the desktop list
                                    // quiet at rest; on touch there is no hover,
                                    // so an opacity-0 control is an absent one.
                                    opacity: Theme.isMobile
                                          || catHeaderMouse.containsMouse
                                          || catPlusMouse.containsMouse
                                          || activeFocus ? 1.0 : 0.0
                                    Behavior on color   { ColorAnimation { duration: Theme.motion.fastMs } }
                                    Behavior on opacity { NumberAnimation { duration: Theme.motion.fastMs } }

                                    // Icon-only, and reveal-on-hover: a
                                    // screen-reader user never sees it
                                    // appear, so the name has to carry the
                                    // whole thing, category included.
                                    Accessible.role: Accessible.Button
                                    Accessible.name: qsTr("Add channel to %1").arg(
                                                         modelData.categoryName || "")
                                    Accessible.onPressAction: {
                                        var p = catPlus.mapToItem(channelListRoot,
                                                                  0, catPlus.height);
                                        channelListRoot.openCreateMenu(
                                            p.x, p.y, modelData.categoryId);
                                    }
                                    activeFocusOnTab: true
                                    function activate() {
                                        var p = catPlus.mapToItem(channelListRoot,
                                                                  0, catPlus.height);
                                        channelListRoot.openCreateMenu(
                                            p.x, p.y, modelData.categoryId);
                                    }
                                    Keys.onReturnPressed: activate()
                                    Keys.onEnterPressed: activate()
                                    Keys.onSpacePressed: activate()

                                    Icon {
                                        anchors.centerIn: parent
                                        name: "plus"
                                        size: 12
                                        color: catPlusMouse.containsMouse
                                            ? Theme.accent : Theme.fg2
                                    }

                                    MouseArea {
                                        id: catPlusMouse
                                        anchors.fill: parent
                                        hoverEnabled: true
                                        cursorShape: Qt.PointingHandCursor
                                        onClicked: {
                                            var p = catPlus.mapToItem(channelListRoot, 0, catPlus.height);
                                            channelListRoot.openCreateMenu(p.x, p.y, modelData.categoryId);
                                        }
                                    }

                                    ToolTip.visible: catPlusMouse.containsMouse
                                    ToolTip.text: "Add channel"
                                    ToolTip.delay: 500
                                }
                            }
                        }

                        // Channels in this category (hidden when collapsed)
                        Column {
                            width: parent.width
                            visible: !isCategoryCollapsed(modelData.categoryId)

                            Repeater {
                                id: channelRepeater
                                model: modelData.channels

                                delegate: Item {
                                    id: channelDelegate
                                    width: parent.width
                                    height: channelItemContent.implicitHeight + 4

                                    readonly property int channelIndex: index
                                    // This row's room, named once. The nested
                                    // VoiceParticipantList needs it to know
                                    // whether a remote peer's audio level
                                    // belongs to these rows.
                                    readonly property string channelRoomId:
                                        modelData.roomId || ""

                                    // The people in this voice channel — the
                                    // ONE list both the count badge and the
                                    // nested participant rows are drawn from.
                                    //
                                    // For every channel but the one we are
                                    // connected to this is simply the room
                                    // model's sync-folded roster, exactly as
                                    // it always was. For that one it is the
                                    // poll-fed roster the call header counts,
                                    // because the drawer was photographed
                                    // badging `1` and omitting the local user
                                    // while the header said "2 in call".
                                    // VoiceRosterView.js has which source is
                                    // authoritative and why, and is explicit
                                    // about the delivery question this does
                                    // NOT answer.
                                    //
                                    // Computed once here rather than at each
                                    // of the three use sites: the badge's
                                    // visibility, its number and the list
                                    // below have to be the same vector or the
                                    // count starts disagreeing with the names
                                    // underneath it — the invariant
                                    // RoomListModel keeps for its own roster
                                    // and the one VoiceParticipantList.qml's
                                    // header promises.
                                    readonly property var voiceRoster: {
                                        var s = serverManager.activeServer;
                                        return VoiceRosterView.rosterFor({
                                            roomId: modelData.roomId || "",
                                            activeVoiceRoomId:
                                                s ? s.activeVoiceRoomId : "",
                                            connectedRoster:
                                                s ? s.voiceMembers : [],
                                            foldedRoster: modelData.voiceMembers
                                        });
                                    }

                                    // Live mute + unread flags. Gated by
                                    // muteGeneration / unreadGeneration so
                                    // QSettings changes flow into bindings.
                                    readonly property bool isMuted: {
                                        channelListRoot.muteGeneration;
                                        return appSettings.isRoomMuted(modelData.roomId);
                                    }
                                    // Live activity for this row, read from
                                    // the room model rather than from
                                    // modelData. categorizedRooms no longer
                                    // carries these three (they moved on
                                    // nearly every sync, and a new snapshot
                                    // makes the Repeaters destroy and rebuild
                                    // every row); RoomListModel's
                                    // activityGeneration is the dependency
                                    // that repaints just these bindings.
                                    readonly property var _roomModel:
                                        serverManager.activeServer
                                            ? serverManager.activeServer.roomListModel
                                            : null
                                    readonly property int unreadCount: {
                                        var m = _roomModel;
                                        if (!m) return 0;
                                        m.activityGeneration;
                                        return m.unreadCountFor(channelRoomId);
                                    }
                                    // Mentions of the local user in this room
                                    // since it was last opened.
                                    readonly property int mentionCount: {
                                        var m = _roomModel;
                                        if (!m) return 0;
                                        m.activityGeneration;
                                        return m.mentionCountFor(channelRoomId);
                                    }
                                    readonly property real lastMessageTime: {
                                        var m = _roomModel;
                                        if (!m) return 0;
                                        m.activityGeneration;
                                        return m.lastMessageTimeFor(channelRoomId);
                                    }
                                    readonly property bool hasUnread: {
                                        channelListRoot.unreadGeneration;
                                        channelListRoot.muteGeneration;
                                        if (isMuted) return false;
                                        if (modelData.isVoice) return false;
                                        // Never-opened channels work because /sync
                                        // seeds a marker on first sight of a room
                                        // (core/ReadState.h) — "caught up" for the
                                        // history a first login arrives with, so the
                                        // tree doesn't light up wholesale, and
                                        // comparable against everything after.
                                        return appSettings.isRoomUnread(
                                            modelData.roomId,
                                            channelDelegate.lastMessageTime);
                                    }
                                    // Drag state — while `dragging` is
                                    // true, the row lifts via bg + z
                                    // and translates by `dragY` to
                                    // follow the cursor. On release
                                    // we snap `dragY` to 0 and write
                                    // new sortOrders via the backend;
                                    // the sync echo then rebuilds the
                                    // final channel order.
                                    property bool dragging: false
                                    property real dragY: 0

                                    // Selected-row highlight. It follows what the
                                    // MAIN PANE is showing, not what is loaded:
                                    // joining voice leaves `activeRoomId` pointing
                                    // at the text channel you were reading (so
                                    // leaving voice returns you to it), and the old
                                    // predicates ignored `viewingVoiceRoom`, so both
                                    // rows lit up at once. ChannelSelection.js holds
                                    // the rule and tst_channelselection.qml pins it.
                                    readonly property bool isActiveText:
                                        !modelData.isVoice
                                        && ChannelSelection.textRowSelected(
                                               modelData.roomId, channelListRoot.selectionView)
                                    readonly property bool isActiveVoice:
                                        modelData.isVoice
                                        && ChannelSelection.voiceRowSelected(
                                               modelData.roomId, channelListRoot.selectionView)
                                    readonly property bool isActive: isActiveText || isActiveVoice

                                    Rectangle {
                                        id: channelItemBg
                                        anchors.fill: parent
                                        anchors.leftMargin: Theme.sp.s2
                                        anchors.rightMargin: Theme.sp.s2
                                        // Lift the row above its siblings while dragging
                                        // so it floats over the rest of the list. Anchor
                                        // offsets move the background with the drag.
                                        anchors.topMargin: channelDelegate.dragging
                                            ? channelDelegate.dragY : 0
                                        anchors.bottomMargin: channelDelegate.dragging
                                            ? -channelDelegate.dragY : 0
                                        z: channelDelegate.dragging ? 100 : 0
                                        opacity: channelDelegate.dragging ? 0.9
                                               : (channelDelegate.isMuted ? 0.5 : 1.0)
                                        radius: Theme.r1
                                        color: {
                                            if (channelDelegate.dragging) return Theme.bg3;
                                            if (parent.isActive) return Theme.bg3;
                                            if (channelItemMouse.containsMouse) return Theme.bg2;
                                            return "transparent";
                                        }
                                        border.color: channelDelegate.dragging || activeFocus
                                            ? Theme.accent : "transparent"
                                        border.width: activeFocus ? 2 : 1

                                        Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
                                        Behavior on opacity { NumberAnimation { duration: Theme.motion.fastMs } }

                                        // THE channel row. This item owns the
                                        // click handler, so this is where the
                                        // announcement lives; the icon, the
                                        // label, the badges and the dots
                                        // inside it are all ignored, and the
                                        // row is read as one sentence.
                                        //
                                        // Everything the eye gets off the row
                                        // is in here: what kind of channel it
                                        // is, its name, whether someone is
                                        // typing, mentions before plain
                                        // unread (a mention is a different
                                        // class of thing), muted, and how
                                        // many people are already in a voice
                                        // channel.
                                        Accessible.role: Accessible.ListItem
                                        Accessible.name: {
                                            var s = serverManager.activeServer;
                                            // Dependency, not a value — see the
                                            // typing Row below, which reads the
                                            // same counter for the same reason.
                                            if (s) s.typingGeneration;
                                            var out = modelData.isVoice
                                                ? qsTr("Voice channel %1").arg(modelData.displayName)
                                                : qsTr("Channel %1").arg(modelData.displayName);
                                            if (s && modelData.roomId !== s.activeRoomId
                                                && s.roomHasTyping(modelData.roomId))
                                                out = qsTr("%1, someone is typing").arg(out);
                                            if (channelDelegate.mentionCount > 0)
                                                out = qsTr("%1, %n mention(s)", "",
                                                           channelDelegate.mentionCount).arg(out);
                                            else if (channelDelegate.hasUnread)
                                                out = qsTr("%1, unread").arg(out);
                                            if (channelDelegate.isMuted)
                                                out = qsTr("%1, muted").arg(out);
                                            if (modelData.isVoice
                                                && channelDelegate.voiceRoster.length > 0)
                                                out = qsTr("%1, %n in call", "",
                                                           channelDelegate.voiceRoster.length).arg(out);
                                            return out;
                                        }
                                        // Mirrors what a click does on each
                                        // platform. Joining voice on mobile
                                        // runs an asynchronous microphone +
                                        // notification permission chain that
                                        // lives in the click handler below and
                                        // cannot be invoked from here without
                                        // duplicating it, so that one case is
                                        // left to the real tap.
                                        Accessible.onPressAction: {
                                            var srv = serverManager.activeServer;
                                            if (!srv) return;
                                            if (!modelData.isVoice) {
                                                srv.setActiveRoom(modelData.roomId);
                                                return;
                                            }
                                            if (Theme.isMobile) return;
                                            if (srv.activeVoiceRoomId === modelData.roomId)
                                                srv.showVoiceRoom();
                                            else
                                                srv.joinVoiceChannel(modelData.roomId);
                                        }
                                        // Keyboard: Tab to a channel, Enter/Space opens it,
                                        // Menu opens its context menu (audit 3: mouse-only).
                                        // Voice on mobile keeps its tap-only permission
                                        // chain, as above.
                                        activeFocusOnTab: true
                                        function activateFromKeyboard() {
                                            var srv = serverManager.activeServer;
                                            if (!srv) return;
                                            if (!modelData.isVoice) { srv.setActiveRoom(modelData.roomId); return; }
                                            if (Theme.isMobile) return;
                                            if (srv.activeVoiceRoomId === modelData.roomId) srv.showVoiceRoom();
                                            else srv.joinVoiceChannel(modelData.roomId);
                                        }
                                        Keys.onReturnPressed: activateFromKeyboard()
                                        Keys.onEnterPressed: activateFromKeyboard()
                                        Keys.onSpacePressed: activateFromKeyboard()
                                        Keys.onMenuPressed: {
                                            roomContextMenu.roomId = modelData.roomId;
                                            roomContextMenu.roomName = modelData.displayName;
                                            roomContextMenu.popup(channelItemBg, 0, channelItemBg.height);
                                        }

                                        // Invisible proxy for MouseArea.drag.target. We don't
                                        // actually move this item (it's unanchored, stays at
                                        // 0,0) — but handing MouseArea a drag target is what
                                        // unlocks its built-in drag-threshold behaviour, which
                                        // guarantees that a press-release under threshold falls
                                        // straight through to `onClicked` without ever
                                        // activating drag. The reorder logic reads mouseY
                                        // itself instead of relying on target movement.
                                        Item { id: dragProxy; width: 1; height: 1 }

                                        // Left accent stripe — on ANY active channel (text or voice),
                                        // per SPEC §3.2. Used to be voice-only.
                                        Rectangle {
                                            visible: parent.parent.isActive
                                            width: 2
                                            height: 16
                                            anchors.left: parent.left
                                            anchors.leftMargin: -1
                                            anchors.verticalCenter: parent.verticalCenter
                                            radius: 1
                                            color: Theme.accent
                                            // Selection stripe — decoration.
                                            Accessible.ignored: true
                                        }

                                        Column {
                                            id: channelItemContent
                                            anchors.left: parent.left
                                            anchors.right: parent.right
                                            anchors.verticalCenter: parent.verticalCenter
                                            anchors.leftMargin: Theme.sp.s4
                                            anchors.rightMargin: Theme.sp.s3

                                            RowLayout {
                                                width: parent.width
                                                // Fatter rows on mobile so the
                                                // tap target matches the 44 pt
                                                // Apple / Material guideline.
                                                height: Theme.isMobile ? 44 : 28
                                                spacing: Theme.sp.s3

                                                // This layout used to carry
                                                // the row's name. It has moved
                                                // up to channelItemBg, which is
                                                // the item that owns the click
                                                // handler and therefore the one
                                                // a screen reader can activate;
                                                // announcing from both would
                                                // read every channel twice.
                                                Accessible.ignored: true

                                                Icon {
                                                    name: modelData.isVoice ? "volume" : "hash"
                                                    size: 14
                                                    color: channelItemContent.parent.parent.isActive
                                                           ? Theme.accent
                                                           : Theme.fg2
                                                }

                                                Text {
                                                    textFormat: Text.PlainText
                                                    text: modelData.displayName
                                                    font.family: Theme.fontSans
                                                    font.pixelSize: Theme.fontSize.base
                                                    // Muted: not bold for plain unread,
                                                    // still bold for a mention.
                                                    readonly property bool _loud:
                                                        (channelDelegate.unreadCount > 0
                                                         && !channelDelegate.isMuted)
                                                        || channelDelegate.mentionCount > 0
                                                    font.weight: (channelItemContent.parent.parent.isActive
                                                                  || _loud)
                                                                 ? Theme.fontWeight.medium
                                                                 : Theme.fontWeight.regular
                                                    color: channelItemContent.parent.parent.isActive
                                                           ? Theme.fg0
                                                           : (_loud ? Theme.fg0 : Theme.fg1)
                                                    elide: Text.ElideRight
                                                    Layout.fillWidth: true
                                                    Accessible.ignored: true
                                                }

                                                // Typing indicator — three pulsing accent
                                                // dots on any channel (other than the
                                                // active one, which already shows the
                                                // full typing banner below the messages)
                                                // where at least one non-self user is
                                                // typing. Hidden otherwise. Binds to
                                                // typingGeneration so sync updates
                                                // re-evaluate the roomHasTyping check.
                                                Row {
                                                    readonly property int _typingGen:
                                                        serverManager.activeServer
                                                            ? serverManager.activeServer.typingGeneration : 0
                                                    readonly property bool hasTyping: {
                                                        _typingGen;
                                                        var s = serverManager.activeServer;
                                                        if (!s) return false;
                                                        if (modelData.roomId === s.activeRoomId) return false;
                                                        return s.roomHasTyping(modelData.roomId);
                                                    }
                                                    visible: hasTyping
                                                    spacing: 2
                                                    Layout.alignment: Qt.AlignVCenter
                                                    // Pulse dots; the row says
                                                    // "someone is typing".
                                                    Accessible.ignored: true
                                                    Repeater {
                                                        model: 3
                                                        delegate: Rectangle {
                                                            required property int index
                                                            width: 3; height: 3; radius: 1.5
                                                            color: Theme.accent
                                                            opacity: 0.3
                                                            SequentialAnimation on opacity {
                                                                loops: Animation.Infinite
                                                                running: parent.parent.visible
                                                                PauseAnimation { duration: index * 140 }
                                                                NumberAnimation { to: 1.0; duration: 280 }
                                                                NumberAnimation { to: 0.3; duration: 280 }
                                                                PauseAnimation { duration: (2 - index) * 140 }
                                                            }
                                                        }
                                                    }
                                                }

                                                // Mute indicator — shown for muted channels
                                                // so the dim styling doesn't look like a bug.
                                                Icon {
                                                    visible: channelDelegate.isMuted
                                                    name: "volume-off"
                                                    size: 12
                                                    color: Theme.fg3
                                                    Layout.alignment: Qt.AlignVCenter
                                                }

                                                // Mention badge — a counted pill, not the plain
                                                // unread dot, because "someone named you" is a
                                                // different class of signal from "there is new
                                                // traffic". Deliberately NOT suppressed for
                                                // muted channels: muting means "stop shouting
                                                // at me about this room", not "hide messages
                                                // addressed to me".
                                                Rectangle {
                                                    visible: channelDelegate.mentionCount > 0
                                                    Layout.preferredWidth: Math.max(
                                                        16, mentionBadgeText.implicitWidth + 8)
                                                    Layout.preferredHeight: 16
                                                    Layout.alignment: Qt.AlignVCenter
                                                    radius: 8
                                                    color: Theme.danger
                                                    // Count is in the row name.
                                                    Accessible.ignored: true
                                                    Text {
                                                        id: mentionBadgeText
                                                        anchors.centerIn: parent
                                                        textFormat: Text.PlainText
                                                        text: channelDelegate.mentionCount > 99
                                                              ? "99+" : channelDelegate.mentionCount
                                                        color: Theme.onAccent
                                                        font.family: Theme.fontSans
                                                        font.pixelSize: 10
                                                        font.weight: Theme.fontWeight.semibold
                                                        Accessible.ignored: true
                                                    }
                                                }

                                                // Unread dot — 8px accent circle, shown when
                                                // the room has messages newer than the stored
                                                // lastReadTs. Hidden for muted channels, and
                                                // superseded by the mention badge (which
                                                // already says "unread", more loudly).
                                                Rectangle {
                                                    visible: channelDelegate.hasUnread
                                                             && channelDelegate.mentionCount === 0
                                                    Layout.preferredWidth: 8
                                                    Layout.preferredHeight: 8
                                                    Layout.alignment: Qt.AlignVCenter
                                                    radius: 4
                                                    color: Theme.accent
                                                    // "unread" is in the row name.
                                                    Accessible.ignored: true
                                                }

                                                // Voice participant count pill — subtle
                                                // bg3 chip with a `users` icon + count.
                                                // Only shown on voice channels with at
                                                // least one member. Sized from
                                                // channelDelegate.voiceRoster — the same
                                                // vector the participant rows below are
                                                // drawn from, never a separately tracked
                                                // integer. It used to read the room
                                                // model's voiceMemberCount directly,
                                                // which is the roster this badge showed
                                                // `1` from while the call header said
                                                // "2 in call".
                                                Rectangle {
                                                    visible: modelData.isVoice
                                                             && channelDelegate.voiceRoster.length > 0
                                                    Layout.preferredWidth: voiceCountRow.implicitWidth + 10
                                                    Layout.preferredHeight: 18
                                                    radius: 9
                                                    color: modelData.roomId === (serverManager.activeServer
                                                            ? serverManager.activeServer.activeVoiceRoomId : "")
                                                        ? Qt.rgba(Theme.accent.r, Theme.accent.g,
                                                                  Theme.accent.b, 0.18)
                                                        : Theme.bg3
                                                    border.color: modelData.roomId === (serverManager.activeServer
                                                            ? serverManager.activeServer.activeVoiceRoomId : "")
                                                        ? Theme.accent : Theme.line
                                                    border.width: 1
                                                    // "N in call" is in the
                                                    // row's name.
                                                    Accessible.ignored: true

                                                    Row {
                                                        id: voiceCountRow
                                                        anchors.centerIn: parent
                                                        spacing: 3
                                                        Icon {
                                                            anchors.verticalCenter: parent.verticalCenter
                                                            name: "users"
                                                            size: 10
                                                            color: modelData.roomId === (serverManager.activeServer
                                                                    ? serverManager.activeServer.activeVoiceRoomId : "")
                                                                ? Theme.accent : Theme.fg2
                                                        }
                                                        Text {
                                                            anchors.verticalCenter: parent.verticalCenter
                                                            textFormat: Text.PlainText
                                                            text: channelDelegate.voiceRoster.length
                                                            font.family: Theme.fontMono
                                                            font.pixelSize: 11
                                                            font.weight: Theme.fontWeight.semibold
                                                            Accessible.ignored: true
                                                            color: modelData.roomId === (serverManager.activeServer
                                                                    ? serverManager.activeServer.activeVoiceRoomId : "")
                                                                ? Theme.accent : Theme.fg2
                                                        }
                                                    }
                                                }
                                            }

                                            // Everyone currently in this voice
                                            // channel, nested under its row.
                                            // Rendered for EVERY voice channel,
                                            // not just the one we're in — the
                                            // roster comes from the room list's
                                            // per-room m.call.member state, so
                                            // "who's already in there" is
                                            // visible before you join.
                                            VoiceParticipantList {
                                                width: parent.width
                                                participants: channelDelegate.voiceRoster
                                                connection: serverManager.activeServer
                                                // Which channel this roster is
                                                // for. The list needs it to
                                                // decide whether a remote
                                                // peer's audio level belongs to
                                                // these rows — see the note on
                                                // its remoteLevelsApply.
                                                roomId: channelDelegate.channelRoomId
                                            }
                                        }

                                        // Unified click + drag handler. Uses MouseArea's
                                        // built-in drag (with drag.target: dragProxy) so
                                        // taps under the 6-pixel threshold fall straight
                                        // through to onClicked for channel selection, and
                                        // only a deliberate drag past threshold activates
                                        // reorder mode — fixes the "clicks don't work"
                                        // pathology from the old DragHandler approach.
                                        MouseArea {
                                            id: channelItemMouse
                                            anchors.fill: parent
                                            hoverEnabled: true
                                            cursorShape: Qt.PointingHandCursor
                                            acceptedButtons: Qt.LeftButton | Qt.RightButton
                                            // No drag-to-reorder on touch. A
                                            // MouseArea with a YAxis drag target
                                            // inside a Flickable wins the vertical
                                            // grab at 6 px, which on a phone means
                                            // scrolling the channel list either
                                            // does nothing or silently reorders the
                                            // channel you started the swipe on.
                                            // Reordering stays a desktop gesture;
                                            // the long press below is what touch
                                            // gets instead.
                                            drag.target: Theme.isMobile ? null : dragProxy
                                            drag.axis: Drag.YAxis
                                            drag.threshold: 6

                                            // Long press → the same menu the right
                                            // click opens. Follows MemberList's
                                            // precedent: without it "Mute channel",
                                            // "Copy link", "Mark as read" and
                                            // "Delete channel" are right-click-only,
                                            // i.e. unreachable on a phone.
                                            onPressAndHold: {
                                                if (typeof haptics !== "undefined")
                                                    haptics.longPress();
                                                roomContextMenu.roomId = modelData.roomId;
                                                roomContextMenu.roomName = modelData.displayName;
                                                roomContextMenu.popup();
                                            }

                                            // Scene-Y of the press point — invariant to the
                                            // row's own lift via anchor.topMargin (which
                                            // moves the MouseArea and would otherwise feed
                                            // back into local mouse.y, causing oscillation).
                                            property real _pressSceneY: 0

                                            onPressed: (mouse) => {
                                                _pressSceneY = mapToItem(null, mouse.x, mouse.y).y;
                                            }

                                            onPositionChanged: (mouse) => {
                                                if (!drag.active) return;
                                                channelDelegate.dragging = true;
                                                var scene = mapToItem(null, mouse.x, mouse.y);
                                                channelDelegate.dragY = scene.y - _pressSceneY;
                                                var t = channelListRoot.dropTargetAt(scene.y);
                                                channelListRoot.dropHoverCategoryId =
                                                    (t && t.categoryId !== categoryDelegate.categoryId)
                                                        ? t.categoryId : "__none__";
                                            }

                                            onReleased: (mouse) => {
                                                if (!channelDelegate.dragging) return;
                                                var scene = mapToItem(null, mouse.x, mouse.y);
                                                var t = channelListRoot.dropTargetAt(scene.y);
                                                var sourceCat = categoryDelegate.categoryId;
                                                channelListRoot.dropHoverCategoryId = "__none__";
                                                if (t && t.categoryId !== sourceCat) {
                                                    var relY = scene.y - t.top;
                                                    var slot = Math.round(relY / channelDelegate.height);
                                                    channelListRoot.moveChannelAcross(
                                                        modelData.roomId, t.categoryId,
                                                        t.categoryChannels, slot);
                                                } else {
                                                    var slots = Math.round(
                                                        channelDelegate.dragY / channelDelegate.height);
                                                    var fromIdx = channelDelegate.channelIndex;
                                                    var toIdx = Math.max(0, Math.min(
                                                        channelRepeater.count - 1, fromIdx + slots));
                                                    if (toIdx !== fromIdx) {
                                                        channelListRoot.moveChannelTo(
                                                            channelRepeater.model, fromIdx, toIdx);
                                                    }
                                                }
                                                channelDelegate.dragY = 0;
                                                channelDelegate.dragging = false;
                                            }

                                            onClicked: (mouse) => {
                                                if (mouse.button === Qt.RightButton) {
                                                    roomContextMenu.roomId = modelData.roomId;
                                                    roomContextMenu.roomName = modelData.displayName;
                                                    roomContextMenu.popup();
                                                    return;
                                                }
                                                if (!serverManager.activeServer) return;
                                                if (modelData.isVoice) {
                                                    // Mobile voice needs TWO permissions before join:
                                                    //   RECORD_AUDIO         — for the mic
                                                    //   POST_NOTIFICATIONS   — for the foreground
                                                    //                          service notification.
                                                    // Without POST_NOTIFICATIONS on Android 13+ the
                                                    // FGS silently fails to surface and the OS may
                                                    // demote the service, killing the call the
                                                    // moment the app backgrounds. We chain the two
                                                    // dialogs so the user answers them in sequence.
                                                    var rid = modelData.roomId;
                                                    // Re-resolve the connection at call time
                                                    // rather than capturing it: the permission
                                                    // dialogs below are asynchronous and the
                                                    // user can switch servers — or log out of
                                                    // one — while a dialog is up, which left
                                                    // this closure holding a ServerConnection
                                                    // that removeServer had already deleted
                                                    // (U-M6).
                                                    var join = function() {
                                                        var srv = serverManager.activeServer;
                                                        if (!srv) return;
                                                        if (srv.activeVoiceRoomId === rid) {
                                                            srv.showVoiceRoom();
                                                        } else {
                                                            srv.joinVoiceChannel(rid);
                                                        }
                                                    };

                                                    if (!Theme.isMobile
                                                        || typeof androidPerms === "undefined") {
                                                        join();
                                                        return;
                                                    }

                                                    var askMic = function(afterMic) {
                                                        if (androidPerms.hasMicrophone()) {
                                                            afterMic(true);
                                                            return;
                                                        }
                                                        var once = null;
                                                        once = function(granted) {
                                                            androidPerms.microphoneResult.disconnect(once);
                                                            afterMic(granted);
                                                        };
                                                        androidPerms.microphoneResult.connect(once);
                                                        androidPerms.requestMicrophone();
                                                    };
                                                    var askNotifs = function(afterNotifs) {
                                                        if (androidPerms.hasNotifications()) {
                                                            afterNotifs(true);
                                                            return;
                                                        }
                                                        var once = null;
                                                        once = function(granted) {
                                                            androidPerms.notificationsResult.disconnect(once);
                                                            // Non-fatal if user denies — the
                                                            // foreground service will still run,
                                                            // just without the persistent
                                                            // notification, which Android may then
                                                            // demote out of FGS state. We warn
                                                            // but proceed.
                                                            afterNotifs(granted);
                                                        };
                                                        androidPerms.notificationsResult.connect(once);
                                                        androidPerms.requestNotifications();
                                                    };

                                                    askMic(function(micGranted) {
                                                        if (!micGranted) {
                                                            var w = Window.window;
                                                            if (w && w.toast) {
                                                                w.toast("Microphone permission "
                                                                      + "is required to join voice.",
                                                                      "error");
                                                            }
                                                            return;
                                                        }
                                                        askNotifs(function(notifGranted) {
                                                            if (!notifGranted) {
                                                                var w = Window.window;
                                                                if (w && w.toast) {
                                                                    w.toast("Allow notifications "
                                                                          + "to keep voice running "
                                                                          + "in the background.",
                                                                          "info");
                                                                }
                                                            }
                                                            join();
                                                        });
                                                    });
                                                    return;
                                                } else {
                                                    serverManager.activeServer.setActiveRoom(modelData.roomId);
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        } // categoryContent Column
                    }
                }
            }
        }

        // VoiceStatusCard (SPEC §3.2 bottom) — compact "you're in a voice
        // room" summary shown in the channel sidebar. Distinct from the
        // main-column VoiceDock (which carries the full control set). Only
        // visible when actually connected to a voice channel.
        Item {
            Layout.fillWidth: true
            Layout.leftMargin: Theme.sp.s3
            Layout.rightMargin: Theme.sp.s3
            Layout.topMargin: Theme.sp.s3
            Layout.preferredHeight: visible ? 72 : 0
            // From the click (voiceConnecting), not from the server's answer.
            visible: serverManager.activeServer !== null
                     && (serverManager.activeServer.inVoiceChannel
                         || serverManager.activeServer.voiceConnecting)

            Rectangle {
                id: voiceStatusCard
                anchors.fill: parent
                radius: Theme.r2
                // Guarded (U-M6): `visible` on the parent is not a guard —
                // QML evaluates a child's bindings whether or not its
                // ancestor is visible, and the removeServer path re-runs
                // every one of them with activeServer already null.
                readonly property bool _viewingVoice:
                    serverManager.activeServer
                    ? serverManager.activeServer.viewingVoiceRoom : false
                color: voiceCardHover.containsMouse && !voiceStatusCard._viewingVoice
                       ? Theme.bg3 : Theme.bg2
                border.width: 1
                border.color: voiceStatusCard._viewingVoice
                              ? Theme.accent : Theme.line
                Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
                Behavior on border.color { ColorAnimation { duration: Theme.motion.fastMs } }

                // The card is one thing: "you are in voice, here". Its
                // three stacked Texts are ignored below. The disconnect
                // button inside it is NOT — it stays separately reachable,
                // because it is separately actionable.
                Accessible.role: Accessible.Button
                Accessible.name: {
                    var s = serverManager.activeServer;
                    if (s && s.voiceConnecting) {
                        var cn = s.roomListModel
                                 ? s.roomListModel.roomDisplayName(s.voiceConnectingRoomId)
                                 : s.voiceConnectingRoomId;
                        return qsTr("Connecting to voice in %1").arg(cn);
                    }
                    if (!s || !s.activeVoiceRoomId) return qsTr("Voice connected");
                    var n = s.roomListModel
                            ? s.roomListModel.roomDisplayName(s.activeVoiceRoomId)
                            : s.activeVoiceRoomId;
                    return qsTr("Voice connected to %1").arg(n);
                }
                Accessible.description: qsTr("Open the call")
                Accessible.onPressAction: if (serverManager.activeServer)
                                              serverManager.activeServer.showVoiceRoom()

                // Faint accent tab along the left edge — echoes the active-
                // channel stripe in the list above so the connection status
                // reads at a glance.
                Rectangle {
                    width: 3
                    height: parent.height - 16
                    anchors.left: parent.left
                    anchors.verticalCenter: parent.verticalCenter
                    anchors.leftMargin: 0
                    radius: 1.5
                    color: Theme.accent
                    Accessible.ignored: true
                }

                // Click anywhere on the card (except the disconnect button)
                // to jump back into the VoiceRoom view. The disconnect
                // MouseArea sits above this one in QML ordering so its
                // onClicked consumes the event first.
                MouseArea {
                    id: voiceCardHover
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: if (serverManager.activeServer)
                                   serverManager.activeServer.showVoiceRoom()
                }

                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: Theme.sp.s5
                    anchors.rightMargin: Theme.sp.s3
                    anchors.topMargin: Theme.sp.s3
                    anchors.bottomMargin: Theme.sp.s3
                    spacing: Theme.sp.s3

                    // Signal-bars icon tinted accent — stands in for "live
                    // voice connection" in the same spot where the active-
                    // stripe would sit on a normal row.
                    Icon {
                        name: "signal"
                        size: 18
                        color: Theme.accent
                        Layout.alignment: Qt.AlignVCenter
                    }

                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 0

                        // "Voice connected" label in fg2, small caps wide-
                        // tracked so it reads as a status line not a title.
                        Text {
                            textFormat: Text.PlainText
                            text: serverManager.activeServer
                                  && serverManager.activeServer.voiceConnecting
                                  ? "CONNECTING…" : "VOICE CONNECTED"
                            font.family: Theme.fontSans
                            font.pixelSize: 10
                            font.weight: Theme.fontWeight.semibold
                            font.letterSpacing: Theme.trackWidest.xl
                            color: Theme.fg3
                            Layout.fillWidth: true
                            // Part of the card's one announcement.
                            Accessible.ignored: true
                        }
                        // Active voice channel name — the "#room" line.
                        Text {
                            textFormat: Text.PlainText
                            text: {
                                var s = serverManager.activeServer;
                                if (!s) return "";
                                var rid = s.voiceConnecting ? s.voiceConnectingRoomId
                                                            : s.activeVoiceRoomId;
                                if (!rid) return "";
                                var n = s.roomListModel
                                        ? s.roomListModel.roomDisplayName(rid)
                                        : rid;
                                return "#" + n;
                            }
                            font.family: Theme.fontSans
                            font.pixelSize: Theme.fontSize.base
                            font.weight: Theme.fontWeight.semibold
                            color: Theme.fg0
                            elide: Text.ElideRight
                            Layout.fillWidth: true
                            Accessible.ignored: true
                        }
                        // Latency placeholder — the controller doesn't
                        // publish one yet, so we fall back to the server
                        // host. When CallController.latencyMs lands, swap.
                        Text {
                            textFormat: Text.PlainText
                            text: serverManager.activeServer
                                  ? serverManager.activeServer.serverName : ""
                            font.family: Theme.fontMono
                            font.pixelSize: Theme.fontSize.xs
                            color: Theme.fg2
                            elide: Text.ElideRight
                            Layout.fillWidth: true
                            Accessible.ignored: true
                        }
                    }

                    // Ghost-style disconnect button — danger-tinted X that
                    // solidifies to a filled red square on hover. Keeps the
                    // card quiet until the user means it.
                    Rectangle {
                        Layout.preferredWidth: 28
                        Layout.preferredHeight: 28
                        Layout.alignment: Qt.AlignVCenter
                        radius: Theme.r2
                        color: disconnectArea.containsMouse ? Theme.danger : "transparent"
                        border.width: disconnectArea.containsMouse ? 0 : 1
                        border.color: Theme.line
                        Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }

                        // Same action, and so the same name, as the one in
                        // VoiceDock.qml. Icon-only; the tooltip says
                        // "Disconnect", which on its own does not say from
                        // what.
                        Accessible.role: Accessible.Button
                        Accessible.name: qsTr("Leave voice channel")
                        Accessible.description: qsTr("Disconnect from the call")
                        Accessible.onPressAction: if (serverManager.activeServer)
                                                      serverManager.activeServer.leaveVoiceChannel()

                        Icon {
                            anchors.centerIn: parent
                            name: "phone-off"
                            size: 14
                            color: disconnectArea.containsMouse ? "white" : Theme.danger
                        }
                        MouseArea {
                            id: disconnectArea
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: if (serverManager.activeServer)
                                           serverManager.activeServer.leaveVoiceChannel()
                        }
                        ToolTip.visible: disconnectArea.containsMouse
                        ToolTip.text: "Disconnect"
                        ToolTip.delay: 400
                    }
                }
            }

            Behavior on Layout.preferredHeight {
                NumberAnimation { duration: Theme.motion.normalMs
                                  easing.type: Easing.BezierSpline
                                  easing.bezierCurve: Theme.motion.bezier }
            }
        }

        // "Join room by ID" field — legacy dev affordance, dropped from
        // the SPEC. Invite-based joining replaces it when that feature
        // lands. Kept here as a 0-height placeholder so removing the
        // block doesn't break any layout.
        Item { Layout.preferredHeight: 0 }

        // Self-user panel at bottom (SPEC §3.2, 52h, bg bg0).
        // Left: profile cluster (clickable — opens the user menu).
        // Right: mute / deafen / settings icon buttons.
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 52
            color: Theme.bg0

            // Top divider — softens the join between scrolling channel list
            // and the fixed footer.
            Rectangle {
                anchors.top: parent.top
                anchors.left: parent.left
                anchors.right: parent.right
                height: 1
                color: Theme.line
            }

            // Shared spec for the three 28×28 icon buttons on the right
            // (mute / deafen / settings). `toggled` paints the glyph in
            // danger — SPEC §3.5 DockButton convention applied here too,
            // so the vocabulary reads the same in both places.
            component FooterButton: Rectangle {
                id: fbtn
                property string icon: ""
                property bool   toggled: false
                property string tooltip: ""
                signal clicked()

                implicitWidth: 28
                implicitHeight: 28
                radius: Theme.r1
                color: toggled
                       ? Qt.rgba(Theme.danger.r, Theme.danger.g, Theme.danger.b, 0.18)
                       : fbtnHover.containsMouse ? Theme.bg3 : "transparent"
                Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }

                // Floor for all three buttons: icon-only, so the tooltip
                // is the name it would have had. The two that are toggles
                // override this with a stable noun plus checked state —
                // a name that flips between "Mute" and "Unmute" is a name
                // that never says which way round you currently are.
                Accessible.role: Accessible.Button
                Accessible.name: fbtn.tooltip
                Accessible.onPressAction: fbtn.clicked()

                Icon {
                    anchors.centerIn: parent
                    name: fbtn.icon
                    size: 16
                    color: fbtn.toggled ? Theme.danger
                         : fbtnHover.containsMouse ? Theme.fg0
                         : Theme.fg1
                }

                MouseArea {
                    id: fbtnHover
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: fbtn.clicked()
                }
                ToolTip.visible: fbtnHover.containsMouse && tooltip.length > 0
                ToolTip.text: tooltip
                ToolTip.delay: 500
            }

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: Theme.sp.s4
                anchors.rightMargin: Theme.sp.s2
                spacing: Theme.sp.s3

                // Profile cluster on the left — avatar + name + mxid. The
                // cluster itself is the menu opener; the buttons on the
                // right get their own click handlers via FooterButton.
                Rectangle {
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    Layout.topMargin: 4
                    Layout.bottomMargin: 4
                    radius: Theme.r1
                    color: userInfoMouse.containsMouse ? Theme.bg2 : "transparent"
                    Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }

                    // The account row: one announcement carrying both the
                    // name and the full mxid, un-elided. "Which account am
                    // I signed in as" is the question this block exists to
                    // answer, and a screen reader cannot hover the tooltip
                    // that answers it for everyone else.
                    Accessible.role: Accessible.Button
                    Accessible.name: serverManager.activeServer
                        ? qsTr("Account %1, %2").arg(
                              UserIdentity.accountTitle(
                                  serverManager.activeServer.userId,
                                  serverManager.activeServer.displayName))
                              .arg(serverManager.activeServer.userId)
                        : qsTr("Account")
                    Accessible.description: qsTr("Open the account menu")
                    Accessible.onPressAction: userMenu.popup(0, -userMenu.implicitHeight)

                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: 4
                        anchors.rightMargin: 4
                        spacing: Theme.sp.s3

                        // Avatar with integrated presence dot — status
                        // overlays the bottom-right of the avatar rather
                        // than floating separately beside it.
                        Item {
                            Layout.preferredWidth: Theme.avatar.md
                            Layout.preferredHeight: Theme.avatar.md
                            Layout.alignment: Qt.AlignVCenter

                            Rectangle {
                                anchors.fill: parent
                                radius: Theme.r2
                                color: Theme.senderColor(serverManager.activeServer
                                                         ? serverManager.activeServer.userId : "")

                                Image {
                                    anchors.fill: parent
                                    source: {
                                        if (!serverManager.activeServer) return "";
                                        // Read and compared — see UserSettings.qml
                                        // for why the epoch has to be in the
                                        // binding at all.
                                        if (serverManager.activeServer.mediaTicketEpoch < 0) return "";
                                        if (serverManager.activeServer.avatarUrl !== "") {
                                            return serverManager.activeServer.resolveMediaUrl(serverManager.activeServer.avatarUrl);
                                        }
                                        return "";
                                    }
                                    visible: source !== ""
                                    fillMode: Image.PreserveAspectCrop
                                    layer.enabled: true
                                }

                                Text {
                                    anchors.centerIn: parent
                                    textFormat: Text.PlainText
                                    text: {
                                        if (!serverManager.activeServer) return "?";
                                        var name = serverManager.activeServer.displayName
                                                || serverManager.activeServer.userId;
                                        var i = name.charAt(0) === '@' ? 1 : 0;
                                        return i < name.length ? name.charAt(i).toUpperCase() : "?";
                                    }
                                    font.family: Theme.fontSans
                                    font.pixelSize: 13
                                    font.weight: Theme.fontWeight.semibold
                                    color: Theme.onAccent
                                    visible: !serverManager.activeServer || serverManager.activeServer.avatarUrl === ""
                                    Accessible.ignored: true
                                }
                            }

                            // Presence-style dot — tracks connection status.
                            Rectangle {
                                anchors.right: parent.right
                                anchors.bottom: parent.bottom
                                anchors.rightMargin: -2
                                anchors.bottomMargin: -2
                                width: 12
                                height: 12
                                radius: 6
                                border.color: Theme.bg0
                                border.width: 2
                                color: {
                                    if (!serverManager.activeServer) return Theme.fg3;
                                    switch (serverManager.activeServer.connectionStatus) {
                                    case 1: return Theme.online;
                                    case 2: return Theme.warn;
                                    case 4: return Theme.fg3;  // connecting
                                    default: return Theme.danger;
                                    }
                                }
                                Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
                                // Connection state; the banner in the main
                                // pane is what announces it.
                                Accessible.ignored: true
                            }
                        }

                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 0

                            // Both lines go through UserIdentity so the row
                            // never renders a truncated OIDC subject as if it
                            // were the user's handle — see that file for the
                            // whole argument and for where the full mxid
                            // still lives (the account menu below, and
                            // Settings → Account → USER ID).
                            Text {
                                textFormat: Text.PlainText
                                text: serverManager.activeServer
                                    ? UserIdentity.accountTitle(
                                          serverManager.activeServer.userId,
                                          serverManager.activeServer.displayName)
                                    : ""
                                font.family: Theme.fontSans
                                font.pixelSize: Theme.fontSize.md
                                font.weight: Theme.fontWeight.semibold
                                color: Theme.fg0
                                elide: Text.ElideRight
                                Layout.fillWidth: true
                                // Both lines are in the row's name above.
                                Accessible.ignored: true
                            }

                            Text {
                                textFormat: Text.PlainText
                                text: serverManager.activeServer
                                    ? UserIdentity.accountSubtitle(
                                          serverManager.activeServer.userId)
                                    : ""
                                font.family: Theme.fontMono
                                font.pixelSize: Theme.fontSize.xs
                                color: Theme.fg3
                                // Middle, not right. Whatever ends up here is
                                // worth more at its ends than at its start: a
                                // handle that does not fit is still recognised
                                // from "@josh…:bsfchat.com", and eliding right
                                // is what produced "@oidc_fe982c2…" in the
                                // first place.
                                elide: Text.ElideMiddle
                                visible: text.length > 0
                                Layout.fillWidth: true
                                Accessible.ignored: true
                            }
                        }
                    }

                    // Hovering the block gives the un-elided id without
                    // opening anything. The menu below is the one-click answer;
                    // this is the zero-click one, and it costs nothing.
                    // Plain text: a display name is whatever its owner typed.
                    PlainToolTip {
                        visible: userInfoMouse.containsMouse && text !== ""
                        delay: 600
                        text: serverManager.activeServer
                            ? (serverManager.activeServer.displayName + "\n"
                               + serverManager.activeServer.userId)
                            : ""
                    }

                    MouseArea {
                        id: userInfoMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: {
                            // Anchor above the profile block so it opens
                            // upward rather than clipping off-screen.
                            userMenu.popup(0, -userMenu.implicitHeight);
                        }
                    }
                }

                // Mute / deafen / settings trio (SPEC §3.2). Bound to the
                // server holding the call (else the one on screen, whose
                // toggles carry into its next join), the same one the
                // VoiceDock acts on, so the two always agree. Hidden
                // on mobile since voice is off there and the buttons
                // eat precious horizontal space that the user's
                // display name + MXID need (otherwise they elide to
                // "@j…" / "@jo…" in the 272 px channel drawer).
                FooterButton {
                    Layout.alignment: Qt.AlignVCenter
                    icon: serverManager.voiceTarget
                          && serverManager.voiceTarget.voiceMuted ? "mic-off" : "mic"
                    toggled: serverManager.voiceTarget
                             && serverManager.voiceTarget.voiceMuted
                    tooltip: toggled ? "Unmute" : "Mute microphone"
                    Accessible.role: Accessible.CheckBox
                    Accessible.checkable: true
                    Accessible.checked: !!serverManager.voiceTarget
                                        && serverManager.voiceTarget.voiceMuted
                    Accessible.name: qsTr("Microphone")
                    Accessible.description: serverManager.voiceTarget
                                            && serverManager.voiceTarget.voiceMuted
                        ? qsTr("Currently muted. Activate to unmute.")
                        : qsTr("Currently live. Activate to mute.")
                    Accessible.onToggleAction: if (serverManager.voiceTarget)
                                                   serverManager.voiceTarget.toggleMute()
                    onClicked: if (serverManager.voiceTarget)
                                   serverManager.voiceTarget.toggleMute()
                }
                FooterButton {
                    Layout.alignment: Qt.AlignVCenter
                    icon: serverManager.voiceTarget
                          && serverManager.voiceTarget.voiceDeafened
                          ? "headphones-off" : "headphones"
                    toggled: serverManager.voiceTarget
                             && serverManager.voiceTarget.voiceDeafened
                    tooltip: toggled ? "Undeafen" : "Deafen headphones"
                    Accessible.role: Accessible.CheckBox
                    Accessible.checkable: true
                    Accessible.checked: !!serverManager.voiceTarget
                                        && serverManager.voiceTarget.voiceDeafened
                    Accessible.name: qsTr("Headphones")
                    Accessible.description: serverManager.voiceTarget
                                            && serverManager.voiceTarget.voiceDeafened
                        ? qsTr("Currently deafened. Activate to hear others again.")
                        : qsTr("Currently hearing others. Activate to deafen.")
                    Accessible.onToggleAction: if (serverManager.voiceTarget)
                                                   serverManager.voiceTarget.toggleDeafen()
                    onClicked: if (serverManager.voiceTarget)
                                   serverManager.voiceTarget.toggleDeafen()
                }
                FooterButton {
                    Layout.alignment: Qt.AlignVCenter
                    icon: "settings"
                    tooltip: "Client settings"
                    Accessible.name: qsTr("Client settings")
                    onClicked: Window.window.openClientSettings()
                }
            }

            // Menu for the bottom user-profile block. Inline-styled items
            // so the custom chrome actually renders (Menu.delegate only
            // applies to model-bound items, not declared children).
            Menu {
                id: userMenu
                background: Rectangle {
                    color: Theme.bg1
                    radius: Theme.r2
                    border.color: Theme.line
                    border.width: 1
                    implicitWidth: 220
                }

                component ThemedUserItem: MenuItem {
                    id: ui
                    implicitHeight: visible ? 34 : 0
            height: implicitHeight
                    property string iconName: ""
                    property color labelColor: Theme.fg0

                    // Every row here is a press-once action and its label
                    // already says what it does, so the label is the name.
                    Accessible.role: Accessible.Button
                    Accessible.name: ui.text
                    Accessible.onPressAction: ui.triggered()

                    contentItem: RowLayout {
                        spacing: Theme.sp.s3
                        Icon {
                            name: ui.iconName
                            size: 14
                            color: ui.hovered ? Theme.fg0 : Theme.fg2
                            Layout.leftMargin: Theme.sp.s3
                        }
                        Text {
                            textFormat: Text.PlainText
                            text: ui.text
                            font.family: Theme.fontSans
                            font.pixelSize: Theme.fontSize.md
                            color: ui.labelColor
                            Layout.fillWidth: true
                            verticalAlignment: Text.AlignVCenter
                            Accessible.ignored: true
                        }
                    }
                    background: Rectangle {
                        color: ui.hovered ? Theme.bg2 : "transparent"
                        radius: Theme.r1
                        Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
                    }
                }

                // ── Who you are ─────────────────────────────────────
                //
                // The full mxid, unelided, one click from anywhere — clicking
                // your own name is where a person looks when they are asking
                // "who am I signed in as", and it was the one place that did
                // not say.
                //
                // The footer two lines below this menu already renders the
                // mxid, but it elides: the sidebar is 240px and the mute /
                // deafen / settings trio eats most of it, so
                // "@josh.oidc:bsfchat.com" arrives as "@josh.oid…". That is
                // worse than useless for the case this exists for — on
                // 2026-09-20 a server owner had TWO accounts on one homeserver
                // with near-identical display names, one of them an OIDC
                // account holding only @everyone, and diagnosing which one he
                // was using took an SSH session and a database query. Two
                // accounts that differ after the tenth character look
                // identical once elided; they do not look identical here.
                //
                // Not a MenuItem: there is nothing to trigger, and a row that
                // highlights on hover promises an action it does not have.
                Rectangle {
                    implicitHeight: identityColumn.implicitHeight + Theme.sp.s3 * 2
                    color: "transparent"

                    // Three Texts that are one fact. Read as one sentence,
                    // with the mxid whole — the elision this block exists
                    // to undo is exactly what a fragmented announcement
                    // would reintroduce.
                    Accessible.role: Accessible.StaticText
                    Accessible.name: serverManager.activeServer
                        ? qsTr("Signed in as %1, %2")
                              .arg(serverManager.activeServer.displayName)
                              .arg(serverManager.activeServer.userId)
                        : qsTr("Not signed in")

                    ColumnLayout {
                        id: identityColumn
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        anchors.leftMargin: Theme.sp.s3
                        anchors.rightMargin: Theme.sp.s3
                        spacing: 1

                        Text {
                            text: "SIGNED IN AS"
                            font.family: Theme.fontSans
                            font.pixelSize: Theme.fontSize.xs
                            font.weight: Theme.fontWeight.semibold
                            font.letterSpacing: Theme.trackWidest.xs
                            color: Theme.fg3
                            Layout.fillWidth: true
                            Accessible.ignored: true
                        }
                        // The NAME — what the member list prints for this same
                        // account, from the same fold (see the self branch in
                        // ServerConnection's m.room.member handler), and the
                        // localpart when there is genuinely no name to print.
                        //
                        // Wrapped rather than elided, like the id below it and
                        // for the same reason: in the no-name case this line
                        // IS an identifier, and an identifier cut off at the
                        // 20th character is the ambiguity this whole block was
                        // added to end. A popup menu can afford a second row.
                        Text {
                            textFormat: Text.PlainText
                            text: serverManager.activeServer
                                  ? serverManager.activeServer.displayName : ""
                            font.family: Theme.fontSans
                            font.pixelSize: Theme.fontSize.md
                            font.weight: Theme.fontWeight.semibold
                            color: Theme.fg0
                            wrapMode: Text.Wrap
                            Layout.fillWidth: true
                            Accessible.ignored: true
                        }
                        // Wrapped, never elided. The whole point of this line
                        // is the characters an elide would eat; a menu that
                        // grows a row taller is a far cheaper price than an
                        // id that cannot be read.
                        Text {
                            textFormat: Text.PlainText
                            text: serverManager.activeServer
                                  ? serverManager.activeServer.userId : ""
                            font.family: Theme.fontMono
                            font.pixelSize: Theme.fontSize.xs
                            color: Theme.fg2
                            wrapMode: Text.WrapAnywhere
                            Layout.fillWidth: true
                            Accessible.ignored: true
                        }
                    }
                }

                MenuSeparator { }

                // Quick access to the presence + custom status
                // picker. Users open this most often, hence top
                // of menu. Renders a tiny presence dot in the
                // text label so it doubles as a state indicator.
                ThemedUserItem {
                    text: {
                        channelListRoot._presenceGen;  // dep, see above
                        var s = serverManager.activeServer;
                        if (!s) return "Set status…";
                        var msg = s.selfStatusMessage();
                        if (msg && msg.length > 0)
                            return "Status: " + msg;
                        switch (s.selfPresence()) {
                        case "online":      return "Set status…  (Online)";
                        case "unavailable": return "Set status…  (Away)";
                        case "offline":     return "Set status…  (Offline)";
                        }
                        return "Set status…";
                    }
                    iconName: "smile"
                    onTriggered: Window.window.openStatusPicker()
                }

                MenuSeparator { }

                ThemedUserItem {
                    text: "Manage Account"
                    iconName: "shield"
                    onTriggered: {
                        // Open the identity portal in the default browser.
                        // Uses this server's identity provider — the live
                        // OIDC session's, or the one restored from settings
                        // — and falls back to id.bsfchat.com only when the
                        // server never told us of one.
                        var base = serverManager.activeServer
                            ? serverManager.activeServer.identityProviderUrl()
                            : "";
                        if (!base) base = "https://id.bsfchat.com";
                        // The base is server-supplied, so it takes the
                        // same scheme check as any other link.
                        linkOpener.open(base + "/profile.html");
                    }
                }
                ThemedUserItem {
                    text: "Edit Server Profile"
                    iconName: "edit"
                    onTriggered: Window.window.openUserSettings()
                }
                // Sits next to the profile entry, not behind the settings
                // gear above: everything behind that gear is administration
                // and opt-in roles are for the members who administer
                // nothing. (The gear itself is no longer permission-gated —
                // see its comment in the header — but what it opens still
                // is, so this entry would be no more reachable there.) Hidden
                // when the server publishes none, so it is not a dead entry
                // on the servers that do not use them.
                ThemedUserItem {
                    text: "Your Roles"
                    iconName: "gift"
                    visible: {
                        var s = serverManager.activeServer;
                        if (!s || !s.selfRoleModel) return false;
                        return s.selfRoleModel.roles.length > 0;
                    }
                    onTriggered: Window.window.openSelfRoles()
                }
                ThemedUserItem {
                    text: "Client Settings"
                    iconName: "settings"
                    onTriggered: Window.window.openClientSettings()
                }
                ThemedUserItem {
                    text: "Keyboard Shortcuts"
                    iconName: "crosshair"
                    visible: !Theme.isMobile
                    onTriggered: Window.window.openShortcutsDialog()
                }
            }
        }
    }

    // Empty state — shown when the user hasn't selected a server (no
    // servers added, or they're on the add-server flow). Mirrors the
    // empty-state vocabulary we use elsewhere: accent-tinted icon tile,
    // headline, subtext, then a primary action pulling the LoginDialog.
    ColumnLayout {
        id: welcomeState
        anchors.centerIn: parent
        visible: serverManager.activeServer === null
        width: Math.min(parent.width - Theme.sp.s7 * 2, 280)
        spacing: Theme.sp.s4

        // rowCount() is a function, not a property: a binding that calls it
        // is evaluated once and never again. So the welcome copy and both
        // CTAs kept whatever the count was when this view was created — on a
        // launch with one saved server, signing out of it (or a failed add
        // removing it) left "Pick a server from the sidebar" over an empty
        // sidebar, with the "Add a server" button hidden. Re-read on every
        // insert/remove instead.
        property int serverCount: serverManager.servers ? serverManager.servers.rowCount() : 0
        function _recount() {
            welcomeState.serverCount = serverManager.servers ? serverManager.servers.rowCount() : 0;
        }
        Connections {
            target: serverManager.servers
            ignoreUnknownSignals: true
            function onRowsInserted() { welcomeState._recount(); }
            function onRowsRemoved() { welcomeState._recount(); }
            function onModelReset() { welcomeState._recount(); }
        }

        Rectangle {
            Layout.alignment: Qt.AlignHCenter
            Layout.preferredWidth: 56
            Layout.preferredHeight: 56
            radius: Theme.r3
            color: Theme.bg2
            border.color: Theme.line
            border.width: 1
            Icon {
                anchors.centerIn: parent
                name: "hash"
                size: 24
                color: Theme.accent
            }
        }
        Text {
            Layout.alignment: Qt.AlignHCenter
            textFormat: Text.PlainText
            text: welcomeState.serverCount === 0 ? "Welcome to BSFChat" : "No server selected"
            color: Theme.fg0
            font.family: Theme.fontSans
            font.pixelSize: Theme.fontSize.lg
            font.weight: Theme.fontWeight.semibold
            font.letterSpacing: Theme.trackTight.lg
        }
        Text {
            Layout.alignment: Qt.AlignHCenter
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignHCenter
            textFormat: Text.PlainText
            text: {
                return welcomeState.serverCount === 0
                    ? "Add a server to start chatting. Sign in with a BSFChat ID to pull in all the servers you've joined."
                    : "Pick a server from the sidebar to see its channels.";
            }
            color: Theme.fg2
            font.family: Theme.fontSans
            font.pixelSize: Theme.fontSize.sm
            wrapMode: Text.WordWrap
        }

        // Primary action — accent pill opens the login / add-server
        // dialog. Only shown in the true "no servers at all" state; once
        // the user has servers, the "Pick a server" subtext directs them
        // to the rail without another competing CTA.
        Button {
            id: addServerCta
            Layout.alignment: Qt.AlignHCenter
            Layout.topMargin: Theme.sp.s2
            visible: welcomeState.serverCount === 0
            Accessible.role: Accessible.Button
            Accessible.name: qsTr("Add a server")
            Accessible.onPressAction: Window.window.openLoginDialog()
            contentItem: RowLayout {
                spacing: Theme.sp.s2
                Icon {
                    name: "plus"; size: 14; color: Theme.onAccent
                    Layout.alignment: Qt.AlignVCenter
                }
                Text {
                    text: "Add a server"
                    color: Theme.onAccent
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.md
                    font.weight: Theme.fontWeight.semibold
                    Layout.alignment: Qt.AlignVCenter
                    Accessible.ignored: true
                }
            }
            background: Rectangle {
                color: addServerCta.hovered ? Theme.accentDim : Theme.accent
                radius: Theme.r2
                implicitHeight: 40
                implicitWidth: 160
                Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
            }
            onClicked: Window.window.openLoginDialog()
        }

        // The second half of the same choice, said out loud.
        //
        // "Add a server" opens a dialog that then asks which way; on a
        // phone that dialog is the whole screen and the address path used
        // to be a text link inside it. BSFChat is self-hosted — being
        // handed an address by the person who runs the server is the
        // normal way in — so the address path gets a control of its own,
        // here, at the size of a thumb.
        Button {
            id: joinByAddressCta
            Layout.alignment: Qt.AlignHCenter
            visible: welcomeState.serverCount === 0
            Accessible.role: Accessible.Button
            Accessible.name: qsTr("Join a server by address")
            Accessible.description: qsTr(
                "For when someone has given you a server's address")
            Accessible.onPressAction: Window.window.openJoinByAddress()
            contentItem: Text {
                text: "Join a server by address"
                color: joinByAddressCta.hovered ? Theme.fg0 : Theme.fg1
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.sm
                font.weight: Theme.fontWeight.medium
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
                Accessible.ignored: true
            }
            background: Rectangle {
                color: joinByAddressCta.hovered ? Theme.bg3 : "transparent"
                border.color: Theme.line
                border.width: 1
                radius: Theme.r2
                implicitHeight: Theme.touchTarget
                implicitWidth: 200
                Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
            }
            onClicked: Window.window.openJoinByAddress()
        }
    }

    // Room context menu — inline-styled items, danger action uses
    // `labelColor: Theme.danger` to distinguish itself.
    Menu {
        id: roomContextMenu
        property string roomId: ""
        property string roomName: ""

        // Pull the server's notify level as the menu opens. The local QSettings
        // copy is only a cache now (it's what NotificationManager reads
        // synchronously per message), so this is what makes a level set on
        // another device show up here. The answer arrives asynchronously and
        // bumps muteGeneration, which re-evaluates the checkmarks below.
        onAboutToShow: {
            if (serverManager.activeServer
                && serverManager.activeServer.refreshRoomNotifyLevel) {
                serverManager.activeServer.refreshRoomNotifyLevel(roomContextMenu.roomId);
            }
        }

        background: Rectangle {
            color: Theme.bg1
            radius: Theme.r2
            border.color: Theme.line
            border.width: 1
            implicitWidth: 200
        }

        component ThemedRoomItem: MenuItem {
            id: ri
            implicitHeight: visible ? 34 : 0
            height: implicitHeight
            property string iconName: ""
            property color labelColor: Theme.fg0

            // Floor for the menu. Every instance below overrides the name
            // to say which channel it acts on: this menu is opened by
            // right-clicking a row, so out of context "Delete Channel"
            // does not say which channel is about to go.
            Accessible.role: Accessible.Button
            Accessible.name: ri.text
            Accessible.onPressAction: ri.triggered()

            contentItem: RowLayout {
                spacing: Theme.sp.s3
                Icon {
                    name: ri.iconName
                    size: 14
                    color: !ri.enabled ? Theme.fg3
                         : (ri.hovered ? ri.labelColor : Theme.fg2)
                    Layout.leftMargin: Theme.sp.s3
                }
                Text {
                    textFormat: Text.PlainText
                    text: ri.text
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.md
                    color: !ri.enabled ? Theme.fg3 : ri.labelColor
                    Layout.fillWidth: true
                    verticalAlignment: Text.AlignVCenter
                    Accessible.ignored: true
                }
            }
            background: Rectangle {
                color: ri.hovered && ri.enabled ? Theme.bg2 : "transparent"
                radius: Theme.r1
                Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
            }
        }

        ThemedRoomItem {
            text: "Mark as Read"
            iconName: "check"
            Accessible.name: qsTr("Mark %1 as read").arg(roomContextMenu.roomName)
            // Newest origin_server_ts in the menu's room, 0 if unknown.
            readonly property real lastMessageTs: {
                if (!serverManager.activeServer) return 0;
                var rid = roomContextMenu.roomId;
                if (!rid) return 0;
                var m = serverManager.activeServer.roomListModel;
                if (!m) return 0;
                m.activityGeneration;   // dep — see the channel rows
                return m.lastMessageTimeFor(rid);
            }
            enabled: {
                channelListRoot.unreadGeneration;
                // Only offer when there's actually something unread.
                return appSettings.isRoomUnread(roomContextMenu.roomId,
                                                lastMessageTs);
            }
            onTriggered: {
                // The marker is compared against origin_server_ts, so it has
                // to be written in the SERVER's clock: Date.now() here hid
                // the next messages behind a fast client clock and left the
                // dot stuck on behind a slow one. Routed through the
                // connection so the server-side read marker (and the unread
                // count it drives) advances with it. lastReadTsChanged bumps
                // unreadGeneration through the Connections above.
                var rid = roomContextMenu.roomId;
                var ts = lastMessageTs;
                if (!rid || ts <= 0) return;
                var s = serverManager.activeServer;
                if (s && s.markRoomRead) s.markRoomRead(rid, ts);
                else appSettings.setLastReadTs(rid, ts);
            }
        }

        ThemedRoomItem {
            text: appSettings.isRoomMuted(roomContextMenu.roomId)
                  ? "Unmute Channel" : "Mute Channel"
            iconName: "volume-off"
            // A menu row, not a toggle: the label is the action that is
            // about to happen, and the name follows it.
            Accessible.name: {
                channelListRoot.muteGeneration;   // dep — QSettings is not reactive
                return appSettings.isRoomMuted(roomContextMenu.roomId)
                    ? qsTr("Unmute %1").arg(roomContextMenu.roomName)
                    : qsTr("Mute %1").arg(roomContextMenu.roomName);
            }
            onTriggered: {
                var rid = roomContextMenu.roomId;
                appSettings.setRoomMuted(rid, !appSettings.isRoomMuted(rid));
                channelListRoot.muteGeneration++;
            }
        }

        // Three-state notification mode selector via stacked menu
        // items (Menu doesn't support submenus that feel native on
        // mobile, so we list the choices inline with a check on the
        // currently-selected mode).
        //
        // Changes go through ServerConnection.setRoomNotifyLevel, which writes
        // the local cache (consumed by NotificationManager at the next inbound
        // message) AND PUTs to the server — the server needs it to decide what
        // to push, and it is what makes the choice follow you to another
        // device. A rejected PUT rolls the local value back.
        MenuSeparator {
            contentItem: Rectangle {
                implicitWidth: 180
                implicitHeight: 1
                color: Theme.line
            }
        }
        // Effective level for the row the menu was opened on. Gated on
        // muteGeneration so it re-reads when the value changes — QSettings is
        // not a reactive source, and the server's answer to the GET above
        // arrives after the menu is already on screen.
        readonly property string notifyLevel: {
            channelListRoot.muteGeneration;
            return appSettings.roomNotificationMode(roomContextMenu.roomId);
        }
        function _setNotifyLevel(level) {
            var s = serverManager.activeServer;
            if (s && s.setRoomNotifyLevel) {
                s.setRoomNotifyLevel(roomContextMenu.roomId, level);
            } else {
                // No connection (or an older build): keep the local-only
                // behaviour rather than silently dropping the user's choice.
                appSettings.setRoomNotificationMode(roomContextMenu.roomId, level);
            }
            channelListRoot.muteGeneration++;
        }

        // The three rows below are one three-way choice, and the only
        // thing that says which one is current is a "✓" glued onto the
        // label. RadioButton + checked is how that tick is said out loud;
        // the name stays the level so it does not flip, and the tick is
        // left out of it because the state attribute now carries it.
        ThemedRoomItem {
            text: roomContextMenu.notifyLevel === "all"
                  ? "Notifications: All ✓" : "Notifications: All"
            iconName: "inbox"
            Accessible.role: Accessible.RadioButton
            Accessible.name: qsTr("Notifications: all messages")
            Accessible.checkable: true
            Accessible.checked: roomContextMenu.notifyLevel === "all"
            onTriggered: roomContextMenu._setNotifyLevel("all")
        }
        ThemedRoomItem {
            text: roomContextMenu.notifyLevel === "mentions"
                  ? "Notifications: @Mentions only ✓"
                  : "Notifications: @Mentions only"
            iconName: "at"
            Accessible.role: Accessible.RadioButton
            Accessible.name: qsTr("Notifications: mentions only")
            Accessible.checkable: true
            Accessible.checked: roomContextMenu.notifyLevel === "mentions"
            onTriggered: roomContextMenu._setNotifyLevel("mentions")
        }
        ThemedRoomItem {
            text: roomContextMenu.notifyLevel === "none"
                  ? "Notifications: None ✓"
                  : "Notifications: None"
            iconName: "minus"
            Accessible.role: Accessible.RadioButton
            Accessible.name: qsTr("Notifications: none")
            Accessible.checkable: true
            Accessible.checked: roomContextMenu.notifyLevel === "none"
            onTriggered: roomContextMenu._setNotifyLevel("none")
        }

        // Where Discord puts "Invite People", so it is where people look.
        //
        // The member-list header carries the same action for the channel you
        // are currently IN; this one works on whichever channel was
        // right-clicked, which is why it passes roomContextMenu.roomId rather
        // than reading activeRoomId.
        //
        // Enabled-gated rather than hidden, matching the two entries below —
        // and see AddMemberDialog.qml's header for why the dialog itself
        // still opens for a member without the permission from the member
        // list. A greyed menu row and a muted icon say the same thing in the
        // two vocabularies those surfaces already use.
        ThemedRoomItem {
            text: "Add member…"
            iconName: "users"
            Accessible.name: qsTr("Add member to %1").arg(roomContextMenu.roomName)
            enabled: {
                if (!serverManager.activeServer) return false;
                if (serverManager.activeServer.permissionsGeneration < 0) return false;
                // MANAGE_CHANNELS in this room — the flag handle_invite
                // checks, resolved through the shared mirror.
                return serverManager.activeServer.canManageChannel(roomContextMenu.roomId);
            }
            onTriggered: {
                addMemberFromMenu.roomId = roomContextMenu.roomId;
                addMemberFromMenu.roomName = roomContextMenu.roomName;
                addMemberFromMenu.open();
            }
        }

        ThemedRoomItem {
            text: "Channel Settings…"
            iconName: "settings"
            Accessible.name: qsTr("Settings for %1").arg(roomContextMenu.roomName)
            enabled: {
                if (!serverManager.activeServer) return false;
                if (serverManager.activeServer.permissionsGeneration < 0) return false;
                return serverManager.activeServer.canManageChannel(roomContextMenu.roomId);
            }
            onTriggered: {
                channelSettingsPopup.roomId = roomContextMenu.roomId;
                channelSettingsPopup.roomName = roomContextMenu.roomName;
                channelSettingsPopup.open();
            }
        }

        // Leaving is open to anyone in the channel (audit 3: there was no
        // way to leave one at all). Confirmed, because coming back to a
        // private channel takes a new invite.
        ThemedRoomItem {
            text: qsTr("Leave Channel…")
            iconName: "x"
            labelColor: Theme.danger
            Accessible.name: qsTr("Leave %1").arg(roomContextMenu.roomName)
            onTriggered: {
                var s = serverManager.activeServer;
                leaveConfirm.payload = { serverIndex: serverManager.activeServerIndex,
                                         roomId: roomContextMenu.roomId };
                leaveConfirm.title = qsTr("Leave #%1?").arg(roomContextMenu.roomName);
                leaveConfirm.message = qsTr(
                    "It leaves your sidebar and you stop getting its messages. "
                    + "To come back to a private channel you need a new invite.");
                leaveConfirm.confirmText = qsTr("Leave channel");
                leaveConfirm.open();
            }
        }

        ThemedRoomItem {
            text: "Delete Channel"
            iconName: "x"
            labelColor: Theme.danger
            Accessible.name: qsTr("Delete %1").arg(roomContextMenu.roomName)
            enabled: {
                if (!serverManager.activeServer) return false;
                if (serverManager.activeServer.permissionsGeneration < 0) return false;
                return serverManager.activeServer.canManageChannel(roomContextMenu.roomId);
            }
            onTriggered: {
                deleteChannelConfirm.roomId = roomContextMenu.roomId;
                deleteChannelConfirm.roomName = roomContextMenu.roomName;
                deleteChannelConfirm.open();
            }
        }
    }

    // Leave a channel / close a DM. One dialog for both; `payload` says which
    // connection and room.
    ConfirmDialog {
        id: leaveConfirm
        onConfirmed: (p) => {
            var c = p ? serverManager.connectionAt(p.serverIndex) : null;
            if (c) c.leaveRoom(p.roomId);
        }
    }

    // Right-click / long-press / Menu key on a DM row, in either list.
    Menu {
        id: dmRowMenu
        property int serverIndex: -1
        property string roomId: ""
        property string peerName: ""
        function openFor(serverIndex, roomId, peerName) {
            dmRowMenu.serverIndex = serverIndex;
            dmRowMenu.roomId = roomId;
            dmRowMenu.peerName = peerName || "";
            dmRowMenu.popup();
        }
        background: Rectangle {
            color: Theme.bg1
            radius: Theme.r2
            border.color: Theme.line
            border.width: 1
            implicitWidth: 200
        }
        MenuItem {
            text: qsTr("Open")
            Accessible.role: Accessible.MenuItem
            Accessible.name: qsTr("Open conversation with %1").arg(dmRowMenu.peerName)
            onTriggered: serverManager.openRoom(dmRowMenu.serverIndex, dmRowMenu.roomId)
        }
        MenuItem {
            text: qsTr("Close conversation…")
            Accessible.role: Accessible.MenuItem
            Accessible.name: qsTr("Close conversation with %1").arg(dmRowMenu.peerName)
            onTriggered: {
                leaveConfirm.payload = { serverIndex: dmRowMenu.serverIndex,
                                         roomId: dmRowMenu.roomId };
                leaveConfirm.title = qsTr("Close the conversation with %1?")
                                         .arg(dmRowMenu.peerName);
                leaveConfirm.message = qsTr(
                    "You leave it and it is removed from your direct messages.");
                leaveConfirm.confirmText = qsTr("Close conversation");
                leaveConfirm.open();
            }
        }
    }

    // "Add member…" from the channel context menu. A second instance of the
    // dialog the member list also declares — see the note beside that one:
    // it carries no state across opens, so two instances cannot disagree.
    AddMemberDialog {
        id: addMemberFromMenu
        parent: Overlay.overlay
    }

    // Confirmation popup for channel deletion. Keeps us from nuking a
    // channel with a misclick; MANAGE_CHANNELS already gates the action
    // server-side but the UX still needs the prompt.
    Popup {
        id: deleteChannelConfirm
        parent: Overlay.overlay
        anchors.centerIn: Overlay.overlay
        width: Math.min(400, (parent ? parent.width : 400) - 32)
        modal: true
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        padding: Theme.sp.s7

        property string roomId: ""
        property string roomName: ""
        // Focus on Cancel (audit 3: confirmations had no initial focus).
        onOpened: deleteCancelBtn.forceActiveFocus()

        // Match the rest of the dialog vocabulary: bg1 body + r3 + line
        // border, not the older bg2/bg3/r2 treatment this used to use.
        background: Rectangle {
            color: Theme.bg1
            radius: Theme.r3
            border.color: Theme.line
            border.width: 1
        }

        contentItem: ColumnLayout {
            Accessible.role: Accessible.Dialog
            Accessible.name: qsTr("Delete #%1?").arg(deleteChannelConfirm.roomName)
            spacing: Theme.sp.s4

            // Danger icon + title, so a destructive confirmation reads at a
            // glance even without the button colour cue.
            RowLayout {
                Layout.fillWidth: true
                spacing: Theme.sp.s3
                Rectangle {
                    Layout.preferredWidth: 32
                    Layout.preferredHeight: 32
                    radius: Theme.r2
                    color: Qt.rgba(Theme.danger.r, Theme.danger.g, Theme.danger.b, 0.15)
                    Icon {
                        anchors.centerIn: parent
                        name: "x"
                        size: 16
                        color: Theme.danger
                    }
                }
                Text {
                    Layout.fillWidth: true
                    textFormat: Text.PlainText
                    text: "Delete #" + deleteChannelConfirm.roomName + "?"
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.xl
                    font.weight: Theme.fontWeight.semibold
                    font.letterSpacing: Theme.trackTight.xl
                    color: Theme.fg0
                    wrapMode: Text.WordWrap
                }
            }
            Text {
                Layout.fillWidth: true
                text: "This removes the channel and every message in it for everyone. Cannot be undone."
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.sm
                color: Theme.fg2
                wrapMode: Text.WordWrap
            }
            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: Theme.sp.s1
                spacing: Theme.sp.s3

                Item { Layout.fillWidth: true }

                Button {
                    id: deleteCancelBtn
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Cancel")
                    Accessible.description: qsTr("Keep the channel")
                    Accessible.onPressAction: deleteChannelConfirm.close()
                    contentItem: Text {
                        text: "Cancel"
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.md
                        font.weight: Theme.fontWeight.medium
                        color: Theme.fg1
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                        Accessible.ignored: true
                    }
                    background: Rectangle {
                        color: deleteCancelBtn.hovered ? Theme.bg3 : "transparent"
                        border.color: Theme.line
                        border.width: 1
                        radius: Theme.r2
                        implicitWidth: 100
                        implicitHeight: 36
                        Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
                    }
                    onClicked: deleteChannelConfirm.close()
                }
                Button {
                    id: deleteConfirmBtn
                    Accessible.role: Accessible.Button
                    // Names the channel: a confirmation whose button says
                    // only "Delete channel" tells someone who cannot see
                    // the title above it nothing about which one.
                    Accessible.name: qsTr("Delete channel %1").arg(
                                         deleteChannelConfirm.roomName)
                    Accessible.description: qsTr(
                        "Removes it and every message in it, for everyone. Cannot be undone.")
                    Accessible.onPressAction: {
                        if (serverManager.activeServer && deleteChannelConfirm.roomId !== "") {
                            serverManager.activeServer.deleteChannel(deleteChannelConfirm.roomId);
                        }
                        deleteChannelConfirm.close();
                    }
                    contentItem: Text {
                        text: "Delete channel"
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.md
                        font.weight: Theme.fontWeight.semibold
                        color: Theme.onAccent
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                        Accessible.ignored: true
                    }
                    background: Rectangle {
                        color: deleteConfirmBtn.hovered ? Qt.lighter(Theme.danger, 1.1) : Theme.danger
                        radius: Theme.r2
                        implicitWidth: 140
                        implicitHeight: 36
                        Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
                    }
                    onClicked: {
                        if (serverManager.activeServer && deleteChannelConfirm.roomId !== "") {
                            serverManager.activeServer.deleteChannel(deleteChannelConfirm.roomId);
                        }
                        deleteChannelConfirm.close();
                    }
                }
            }
        }
    }

    ChannelSettings {
        id: channelSettingsPopup
        // Must reparent to the application Overlay so width/height bindings
        // resolve against the full window, not the 240-px channel-list pane.
        parent: Overlay.overlay
    }

    // Create-item context menu: category / text channel / voice channel.
    // Category context (if any) is set by the caller; "Create Category" ignores
    // it because categories can't nest in our model.
    //
    // Each MenuItem styles itself inline. `Menu.delegate` only applies to
    // model-bound items, so declared children have to carry their own
    // contentItem/background.
    Menu {
        id: createMenu
        property string categoryId: ""

        background: Rectangle {
            color: Theme.bg1
            radius: Theme.r2
            border.color: Theme.line
            border.width: 1
            implicitWidth: 220
        }

        component ThemedCreateItem: MenuItem {
            id: ci
            implicitHeight: visible ? 34 : 0
            height: implicitHeight
            property string iconName: ""

            // Three press-once rows whose labels already say exactly what
            // they make, so the label is the name.
            Accessible.role: Accessible.Button
            Accessible.name: ci.text
            Accessible.onPressAction: ci.triggered()

            contentItem: RowLayout {
                spacing: Theme.sp.s3
                Icon {
                    name: ci.iconName
                    size: 14
                    color: ci.hovered ? Theme.fg0 : Theme.fg2
                    Layout.leftMargin: Theme.sp.s3
                }
                Text {
                    textFormat: Text.PlainText
                    text: ci.text
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.md
                    color: Theme.fg0
                    Layout.fillWidth: true
                    verticalAlignment: Text.AlignVCenter
                    Accessible.ignored: true
                }
            }
            background: Rectangle {
                color: ci.hovered ? Theme.bg2 : "transparent"
                radius: Theme.r1
                Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
            }
        }

        ThemedCreateItem {
            text: "Create Category"
            iconName: "chevron-down"
            onTriggered: channelListRoot.openCreatePrompt("category", "")
        }
        ThemedCreateItem {
            text: "Create Text Channel"
            iconName: "hash"
            onTriggered: channelListRoot.openCreatePrompt("text", createMenu.categoryId)
        }
        ThemedCreateItem {
            text: "Create Voice Channel"
            iconName: "volume"
            onTriggered: channelListRoot.openCreatePrompt("voice", createMenu.categoryId)
        }
    }

    // Minimal "just give it a name" prompt used for all three create flows.
    // The type was already chosen in the context menu so we don't re-ask here.
    Popup {
        id: createPrompt
        parent: Overlay.overlay
        anchors.centerIn: Overlay.overlay
        width: 380
        modal: true
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        padding: Theme.sp.s7

        property string kind: "text"            // category|text|voice
        property string categoryId: ""          // where to place a text/voice channel
        property alias nameField: nameInput
        property bool makePrivate: false        // only used for text/voice
        // On a server that does not hide the channel itself, private needs
        // MANAGE_ROLES (a second write); offering it to anyone else only
        // ends with the channel deleted again.
        readonly property bool canMakePrivate: {
            var s = serverManager.activeServer;
            if (!s) return false;
            s.permissionsGeneration;   // dependency: invokable below
            return s.canCreatePrivateChannel();
        }

        readonly property string promptTitle: kind === "category" ? "Create Category"
                                             : kind === "voice"   ? "Create Voice Channel"
                                             :                      "Create Text Channel"
        readonly property string placeholder: kind === "category" ? "Announcements"
                                            : kind === "voice"    ? "General Voice"
                                            :                       "general"

        // Match the rest of the dialog vocabulary: bg1 body + r3 + line.
        background: Rectangle {
            color: Theme.bg1
            radius: Theme.r3
            border.color: Theme.line
            border.width: 1
        }

        function submit() {
            var name = nameInput.text.trim();
            if (!name || !serverManager.activeServer) return;
            if (createPrompt.kind === "category") {
                serverManager.activeServer.createCategory(name);
            } else {
                var voice = createPrompt.kind === "voice";
                serverManager.activeServer.createChannelInCategory(
                    name, createPrompt.categoryId, voice,
                    createPrompt.makePrivate && createPrompt.canMakePrivate);
            }
            createPrompt.close();
        }

        onOpened: {
            // Reset transient state whenever a fresh prompt opens.
            makePrivate = false;
        }

        contentItem: ColumnLayout {
            spacing: Theme.sp.s4

            // Title + divider — matches the SPEC §3.10 section-header
            // vocabulary used across the other settings dialogs.
            ColumnLayout {
                Layout.fillWidth: true
                spacing: Theme.sp.s3
                Text {
                    textFormat: Text.PlainText
                    text: createPrompt.promptTitle
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.xl
                    font.weight: Theme.fontWeight.semibold
                    font.letterSpacing: Theme.trackTight.xl
                    color: Theme.fg0
                }
                Rectangle { Layout.fillWidth: true; height: 1; color: Theme.line }
            }

            // Channel-name label — widest-tracked small-caps fg3 matches
            // the rest of the app's label vocabulary.
            Text {
                textFormat: Text.PlainText
                text: createPrompt.kind === "category" ? "CATEGORY NAME" : "CHANNEL NAME"
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.xs
                font.weight: Theme.fontWeight.semibold
                font.letterSpacing: Theme.trackWidest.xs
                color: Theme.fg3
            }

            TextField {
                id: nameInput
                Layout.fillWidth: true
                Accessible.role: Accessible.EditableText
                Accessible.name: createPrompt.kind === "category"
                    ? qsTr("Category name") : qsTr("Channel name")
                placeholderText: createPrompt.placeholder
                placeholderTextColor: Theme.fg2
                color: Theme.fg0
                font.pixelSize: Theme.fontSize.md
                background: Rectangle {
                    color: Theme.bg0
                    radius: Theme.r2
                    border.color: nameInput.activeFocus ? Theme.accent : Theme.line
                    border.width: 1
                }
                padding: Theme.sp.s3
                Keys.onReturnPressed: createPrompt.submit()
                Keys.onEscapePressed: createPrompt.close()
            }

            // Privacy toggle. Only meaningful for text/voice — categories
            // don't carry overrides themselves. When on, we apply an
            // @everyone DENY VIEW_CHANNEL on the new room so it's hidden
            // from non-admin roles until explicitly allowed.
            RowLayout {
                Layout.fillWidth: true
                visible: createPrompt.kind !== "category"
                spacing: Theme.sp.s3

                Column {
                    Layout.fillWidth: true
                    spacing: 2
                    Text {
                        text: "Private channel"
                        color: Theme.fg0
                        font.pixelSize: Theme.fontSize.md
                    }
                    Text {
                        text: createPrompt.canMakePrivate
                            ? "Only roles that explicitly allow View channel will see it."
                            : "Needs the Manage Roles permission on this server."
                        textFormat: Text.PlainText
                        color: Theme.fg2
                        font.pixelSize: Theme.fontSize.sm
                        wrapMode: Text.WordWrap
                        width: 260
                    }
                }
                ThemedSwitch {
                    // ThemedSwitch is a Switch, so the role and the
                    // checked state are Qt's; only the label was missing,
                    // and it lives in the left column where a screen
                    // reader would never associate it with this control.
                    Accessible.name: qsTr("Private channel")
                    Accessible.description: qsTr(
                        "Only roles that explicitly allow View channel will see it")
                    enabled: createPrompt.canMakePrivate
                    checked: createPrompt.makePrivate && createPrompt.canMakePrivate
                    onToggled: createPrompt.makePrivate = checked
                }
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: Theme.sp.s1
                spacing: Theme.sp.s3

                Item { Layout.fillWidth: true }

                Button {
                    id: createCancelBtn
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Cancel")
                    Accessible.onPressAction: createPrompt.close()
                    contentItem: Text {
                        text: "Cancel"
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.md
                        font.weight: Theme.fontWeight.medium
                        color: Theme.fg1
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                        Accessible.ignored: true
                    }
                    background: Rectangle {
                        color: createCancelBtn.hovered ? Theme.bg3 : "transparent"
                        border.color: Theme.line
                        border.width: 1
                        radius: Theme.r2
                        implicitWidth: 100
                        implicitHeight: 36
                        Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
                    }
                    onClicked: createPrompt.close()
                }
                Button {
                    id: createSubmitBtn
                    enabled: nameInput.text.trim().length > 0
                    Accessible.role: Accessible.Button
                    Accessible.name: createPrompt.kind === "category"
                        ? qsTr("Create category")
                        : (createPrompt.kind === "voice"
                           ? qsTr("Create voice channel")
                           : qsTr("Create channel"))
                    Accessible.description: createSubmitBtn.enabled
                        ? qsTr("Create it with the name you typed")
                        : qsTr("Type a name first")
                    Accessible.onPressAction: if (createSubmitBtn.enabled)
                                                  createPrompt.submit()
                    contentItem: Text {
                        textFormat: Text.PlainText
                        text: createPrompt.kind === "category"
                              ? "Create category"
                              : (createPrompt.kind === "voice"
                                 ? "Create voice channel"
                                 : "Create channel")
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.md
                        font.weight: Theme.fontWeight.semibold
                        color: createSubmitBtn.enabled ? Theme.onAccent : Theme.fg3
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                        Accessible.ignored: true
                    }
                    background: Rectangle {
                        color: !createSubmitBtn.enabled
                               ? Theme.bg2
                               : (createSubmitBtn.hovered ? Theme.accentDim : Theme.accent)
                        radius: Theme.r2
                        implicitWidth: 160
                        implicitHeight: 36
                        Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
                    }
                    onClicked: createPrompt.submit()
                }
            }
        }
    }


    // Per-server settings popup — stays local since only the gear in this
    // component reaches it. UserSettings / ClientSettings live in main.qml
    // so the File menu and this pane share a single instance.
    ServerSettings {
        id: serverSettings
        parent: Overlay.overlay
        // Channels-tab rows emit this when clicked — hop into the per-room
        // ChannelSettings popup declared above.
        onChannelSettingsRequested: function(rid, rname) {
            channelSettingsPopup.roomId = rid;
            channelSettingsPopup.roomName = rname;
            channelSettingsPopup.open();
        }
        // Channels-tab trash icon. Route through the same confirm popup the
        // sidebar's right-click menu uses — single source of truth for
        // delete confirmations.
        onChannelDeleteRequested: function(rid, rname) {
            deleteChannelConfirm.roomId = rid;
            deleteChannelConfirm.roomName = rname;
            deleteChannelConfirm.open();
        }
        // "+ Add category" / per-category "+ text" / "+ voice" — seed and
        // open the shared create-prompt.
        onCreateChannelRequested: function(kind, catId) {
            channelListRoot.openCreatePrompt(kind, catId);
        }
    }

    // New DM popup — asks for a user MXID (e.g. @alice:bsfchat.com)
    // and calls createDirectMessage on the active server. On success
    // the channel list rebuilds and drops the user into the new room.
    Popup {
        id: newDmPrompt
        parent: Overlay.overlay
        anchors.centerIn: Overlay.overlay
        width: Math.min(400, (parent ? parent.width : 400) - 32)
        modal: true
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        padding: Theme.sp.s7

        background: Rectangle {
            color: Theme.bg1
            radius: Theme.r3
            border.color: Theme.line
            border.width: 1
        }

        function submit() {
            var target = dmTargetField.text.trim();
            if (target.length === 0) return;
            if (!serverManager.activeServer) return;
            serverManager.activeServer.createDirectMessage(target);
            close();
        }

        onOpened: { dmTargetField.text = ""; dmTargetField.forceActiveFocus(); }

        contentItem: ColumnLayout {
            spacing: Theme.sp.s4

            Text {
                text: "New Direct Message"
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.lg
                font.weight: Theme.fontWeight.semibold
                color: Theme.fg0
            }

            Text {
                text: "Enter the Matrix ID of a user on this server."
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.sm
                color: Theme.fg2
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }

            TextField {
                id: dmTargetField
                Layout.fillWidth: true
                Accessible.role: Accessible.EditableText
                Accessible.name: qsTr("User ID")
                Accessible.description: qsTr(
                    "The Matrix ID of a user on this server")
                placeholderText: "@alice:bsfchat.com"
                color: Theme.fg0
                placeholderTextColor: Theme.fg3
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.md
                background: Rectangle {
                    color: Theme.bg0
                    radius: Theme.r2
                    border.color: dmTargetField.activeFocus ? Theme.accent : Theme.line
                    border.width: 1
                }
                leftPadding: Theme.sp.s4
                rightPadding: Theme.sp.s4
                topPadding: Theme.sp.s3
                bottomPadding: Theme.sp.s3
                Keys.onReturnPressed: newDmPrompt.submit()
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: Theme.sp.s3
                spacing: Theme.sp.s3
                Item { Layout.fillWidth: true }

                Button {
                    text: "Cancel"
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Cancel")
                    Accessible.onPressAction: newDmPrompt.close()
                    onClicked: newDmPrompt.close()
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
                        color: parent.hovered ? Theme.bg3 : Theme.bg2
                        radius: Theme.r2
                        implicitWidth: 100
                        implicitHeight: 36
                        Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
                    }
                }

                Button {
                    id: dmSubmitBtn
                    text: "Start DM"
                    enabled: dmTargetField.text.trim().length > 0
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Start direct message")
                    Accessible.description: dmSubmitBtn.enabled
                        ? qsTr("Open a conversation with %1").arg(
                              dmTargetField.text.trim())
                        : qsTr("Type a user ID first")
                    Accessible.onPressAction: if (dmSubmitBtn.enabled)
                                                  newDmPrompt.submit()
                    onClicked: newDmPrompt.submit()
                    contentItem: Text {
                        textFormat: Text.PlainText
                        text: parent.text
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.md
                        font.weight: Theme.fontWeight.semibold
                        color: dmSubmitBtn.enabled ? Theme.onAccent : Theme.fg3
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                        Accessible.ignored: true
                    }
                    background: Rectangle {
                        color: !dmSubmitBtn.enabled
                            ? Theme.bg2
                            : (dmSubmitBtn.hovered ? Theme.accentDim : Theme.accent)
                        radius: Theme.r2
                        implicitWidth: 120
                        implicitHeight: 36
                        Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
                    }
                }
            }
        }
    }
}
