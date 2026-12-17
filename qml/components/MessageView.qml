import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import BSFChat
import "../js/TimelineOverlay.js" as TimelineOverlay

// Message view (playing the role of SPEC §3.6 ChatPanel while we're
// still text-first). bg0 backdrop — matches the VoiceRoom and the
// window, so the main column reads as a single continuous surface
// across the view swap, with bg1 sidebars lifting either side. When the
// real SPEC §3.6 ChatPanel lands as a 320w right-rail variant, it'll
// switch to bg1 to read as the "panel" surface instead.
Rectangle {
    id: messageViewRoot
    color: Theme.bg0

    // Called by Ctrl+L shortcut in main.qml. Walks to the composer's
    // TextArea and gives it focus.
    function focusComposer() {
        if (messageInput && messageInput.inputArea)
            messageInput.inputArea.forceActiveFocus();
    }

    // ── The timeline announces incoming messages ─────────────────────
    //
    // A message arriving is the event this whole application exists to
    // deliver, and it is invisible to someone who is not looking at the
    // screen. docs/accessibility.md §8.
    //
    // Driven off ServerConnection::messageReceived rather than the
    // ListView's onCountChanged, deliberately. onCountChanged fires for
    // back-pagination too — pressing "Load older messages" would read
    // fifty of them aloud — and it fires for edits and reactions
    // re-landing rows. messageReceived is emitted once per inbound
    // m.room.message that came from somebody else and is not an edit or
    // a reaction, which is exactly the set worth speaking.
    //
    // Only for the room actually on screen: the same signal drives
    // NotificationManager, which is what handles the other rooms, and
    // hearing every room read out would make the app unusable rather
    // than accessible.
    //
    // A message naming you interrupts; anything else waits its turn.
    Connections {
        target: serverManager.activeServer
        function onMessageReceived(roomId, senderDisplayName, body,
                                   eventId, mentionsMe) {
            var s = serverManager.activeServer;
            if (!s || roomId !== s.activeRoomId) return;
            messageViewRoot.Accessible.announce(
                mentionsMe ? qsTr("%1 mentioned you: %2")
                               .arg(senderDisplayName).arg(body)
                           : qsTr("%1: %2").arg(senderDisplayName).arg(body),
                mentionsMe ? Accessible.AnnouncementPoliteness.Assertive
                           : Accessible.AnnouncementPoliteness.Polite);
        }
    }

    // Tell the composer an upload it will hear the end of has begun.
    //
    // Exposed for the mobile shell: MobileMain.qml's Android share-intent
    // handler calls sendMediaMessage on the active connection, which posts
    // into the composer's own room and reports on the composer's own
    // mediaSendCompleted / mediaSendFailed — so the composer WILL be handed
    // the decrement whether or not anybody told it about the increment. It
    // was not being told, which made every shared file an unmatched decrement
    // and, if the user had an attachment uploading at the time, unlocked the
    // composer with their file still on the wire.
    //
    // A forwarder rather than a property alias so the mobile shell never
    // reaches into this component's children; there is exactly one thing it
    // needs from the composer here and this is it.
    function noteUploadStarted() {
        if (messageInput) messageInput.noteUploadStarted();
    }

    // Thread-panel state exposed so the mobile shell's hardware-back
    // handler can close the panel before popping any other UI.
    function threadPanelOpen() {
        return threadPanel && threadPanel.rootEventId !== "";
    }
    function closeThread() {
        if (threadPanel) threadPanel.closePanel();
    }

    // Pinned messages, for the mobile shell's overflow menu. The only
    // other way in is the pin button in the chat header, and that header
    // is `visible: !Theme.isMobile` — so on a phone the pinned list, and
    // with it the only unpin control in the app, could not be opened at
    // all. Same forwarder shape as the two above: the shell asks this
    // component for a behaviour, it does not reach into its children.
    function openPinnedMessages() {
        pinnedPopover.openCentred();
    }

    // Drag-and-drop file uploads. Anchored over the whole MessageView
    // so dropping anywhere in the chat pane — message list, composer,
    // empty state — uploads the files into the current channel. Only
    // accepts drops while the user has an active channel AND
    // ATTACH_FILES permission (canAttach is a live binding).
    DropArea {
        id: fileDrop
        anchors.fill: parent
        z: 100
        // A single drag-enter session can carry multiple files. We
        // accept the drag if *any* URL looks like a local file; each
        // URL is then re-checked on drop before uploading so we don't
        // send empty selections.
        keys: ["text/uri-list"]

        property bool canUploadHere: {
            var s = serverManager.activeServer;
            if (!s || !s.activeRoomId) return false;
            return s.canAttach(s.activeRoomId);
        }

        onEntered: (drag) => {
            if (!canUploadHere || !drag.hasUrls) {
                drag.accepted = false;
                return;
            }
            drag.accepted = true;
        }
        onDropped: (drop) => {
            if (!canUploadHere) { drop.accepted = false; return; }
            var uploaded = 0;
            var webLinks = [];
            for (var i = 0; i < drop.urls.length; ++i) {
                var u = drop.urls[i];
                if (!u) continue;
                // Accept only local file:// URLs for now; Matrix media
                // upload reads the bytes off disk. Remote URLs would
                // need a separate fetch-and-reupload path.
                var s = u.toString();
                if (s.indexOf("file://") === 0) {
                    serverManager.activeServer.sendMediaMessage(s);
                    uploaded++;
                } else if (/^https?:\/\//i.test(s)) {
                    // A link dragged from a browser: it was silently
                    // ignored. Put it in the composer as text instead.
                    webLinks.push(s);
                }
            }
            if (webLinks.length > 0 && messageInput && messageInput.inputArea) {
                var ta = messageInput.inputArea;
                var pos = ta.cursorPosition;
                var before = ta.text.substring(0, pos);
                var sep = before.length > 0 && !/\s$/.test(before) ? " " : "";
                ta.insert(pos, sep + webLinks.join(" "));
                ta.forceActiveFocus();
            }
            // One per file, so the composer stays locked until the LAST
            // of a multi-file drop lands (U-H6). Counting after the sends
            // rather than alongside them is safe because sendMediaMessage
            // never reports a failure before it returns — the invariant is
            // held in ServerConnection::emitPreflightMediaFailure, and a
            // synchronous pre-flight failure here would have locked the
            // composer for the channel.
            //
            // Genuinely safe, not accidentally so, and this site is the one
            // that needs the invariant most: it is not "one send, one count
            // on the next line" but N sends and only then N counts, so a
            // synchronous failure on file 1 would land with the count still
            // at zero and N-1 further sends still to go. The deferral is what
            // covers it — every terminal signal for this drop is queued behind
            // the return of this handler, so all N increments are in place
            // before the first one is delivered. Note also that `uploaded`
            // counts sends ATTEMPTED, not files that will succeed: a drop
            // mixing a readable and an unreadable file counts both, and both
            // report back. tests/test_composer_upload_lock.cpp holds this.
            for (var j = 0; j < uploaded; ++j) messageInput.noteUploadStarted();
            drop.accepted = uploaded > 0 || webLinks.length > 0;
        }
    }

    // Drag overlay — fades in while a drag is hovering the DropArea.
    // Accent-tinted scrim + centered card so there's an unmissable
    // "drop here to upload" affordance regardless of what's underneath.
    Rectangle {
        anchors.fill: parent
        z: 99
        visible: opacity > 0.01
        opacity: fileDrop.containsDrag && fileDrop.canUploadHere ? 1.0 : 0.0
        Behavior on opacity {
            NumberAnimation { duration: Theme.motion.fastMs
                              easing.type: Easing.OutCubic }
        }
        color: Qt.rgba(Theme.accent.r, Theme.accent.g, Theme.accent.b, 0.14)
        border.color: Theme.accent
        border.width: 2
        radius: Theme.r2

        ColumnLayout {
            anchors.centerIn: parent
            spacing: Theme.sp.s4

            Rectangle {
                Layout.alignment: Qt.AlignHCenter
                Layout.preferredWidth: 72
                Layout.preferredHeight: 72
                radius: Theme.r3
                color: Theme.bg1
                border.color: Theme.accent
                border.width: 2
                Icon {
                    anchors.centerIn: parent
                    name: "paperclip"
                    size: 28
                    color: Theme.accent
                }
            }
            Text {
                Layout.alignment: Qt.AlignHCenter
                text: qsTr("Drop to upload")
                color: Theme.fg0
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.lg
                font.weight: Theme.fontWeight.semibold
                font.letterSpacing: Theme.trackTight.lg
            }
            Text {
                Layout.alignment: Qt.AlignHCenter
                textFormat: Text.PlainText
                // A DM is named after the person, not "#name".
                text: {
                    var s = serverManager.activeServer;
                    if (!s) return "";
                    return s.isDirectRoom && s.isDirectRoom(s.activeRoomId)
                        ? qsTr("Files dropped here are sent to %1").arg(s.activeRoomName)
                        : qsTr("Files dropped here are sent to #%1").arg(s.activeRoomName);
                }
                color: Theme.fg2
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.sm
            }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        // (The sync / re-auth banner that used to be the first row here now
        // lives in qml/components/ConnectionBanner.qml, mounted by each
        // shell as a row of its own main column. It was a child of this
        // component, so a StackLayout hid it along with the timeline every
        // time the user flipped to the voice room — see ConnectionBanner.js.)

        // Header bar (SPEC §3.6 top, 40-48h) — hash + channel name, inline
        // topic, right-aligned action cluster, bottom divider. Hidden on
        // mobile because MobileMain's own top bar already renders the
        // channel + server name; stacking both would waste vertical space
        // a phone doesn't have.
        Rectangle {
            visible: !Theme.isMobile
            Layout.fillWidth: true
            Layout.preferredHeight: visible ? 48 : 0
            color: Theme.bg0

            // Icon-button primitive for the action cluster. 28×28 ghost
            // tile, bg2 hover, optional toggled state that paints the
            // glyph in the accent. Matches ChannelList.FooterButton.
            component HeaderButton: Rectangle {
                id: hbtn
                property string icon: ""
                property string tooltip: ""
                property bool toggled: false
                signal clicked()

                // Icon-only, 28x28, no text anywhere in the control. The
                // tooltip already IS the label a sighted user gets on
                // hover, so it is the accessible name — annotated on the
                // component so every HeaderButton in the header gets it
                // and none can be added without one. `toggled` is real
                // two-state, so it is reported as such rather than being
                // folded into the wording.
                Accessible.role: Accessible.Button
                Accessible.name: hbtn.tooltip
                Accessible.checkable: hbtn.toggled
                Accessible.checked: hbtn.toggled
                Accessible.onPressAction: hbtn.clicked()

                Layout.preferredWidth: 28
                Layout.preferredHeight: 28
                Layout.alignment: Qt.AlignVCenter
                radius: Theme.r1
                color: toggled
                    ? Qt.rgba(Theme.accent.r, Theme.accent.g, Theme.accent.b, 0.16)
                    : (hbtnMouse.containsMouse ? Theme.bg2 : "transparent")
                Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }

                Icon {
                    anchors.centerIn: parent
                    name: hbtn.icon
                    size: 16
                    color: hbtn.toggled ? Theme.accent
                         : hbtnMouse.containsMouse ? Theme.fg0
                         : Theme.fg2
                }

                MouseArea {
                    id: hbtnMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: hbtn.clicked()
                }

                ToolTip.visible: hbtnMouse.containsMouse && hbtn.tooltip.length > 0
                ToolTip.text: hbtn.tooltip
                ToolTip.delay: 500
            }

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: Theme.sp.s7
                anchors.rightMargin: Theme.sp.s5
                spacing: Theme.sp.s5

                Icon {
                    name: "hash"
                    size: 20
                    color: Theme.fg3
                    visible: serverManager.activeServer !== null && serverManager.activeServer.activeRoomId !== ""
                }

                Text {
                    textFormat: Text.PlainText
                    text: serverManager.activeServer ? serverManager.activeServer.activeRoomName : ""
                    // Its own width when there is room, elided when there is
                    // not: at its full implicit width a long channel name
                    // pushed the pin, search and member buttons off the end
                    // of the header.
                    elide: Text.ElideRight
                    Layout.fillWidth: true
                    Layout.maximumWidth: implicitWidth
                    Layout.minimumWidth: Math.min(implicitWidth, 80)
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.lg
                    font.weight: Theme.fontWeight.semibold
                    font.letterSpacing: Theme.trackTight.lg
                    color: Theme.fg0
                }

                // Topic separator
                Rectangle {
                    width: 1
                    height: 18
                    color: Theme.line
                    visible: topicText.text !== ""
                }

                Text {
                    id: topicText
                    textFormat: Text.PlainText
                    text: serverManager.activeServer ? serverManager.activeServer.activeRoomTopic : ""
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.sm
                    color: Theme.fg2
                    elide: Text.ElideRight
                    Layout.fillWidth: true
                    visible: text !== ""
                }

                Item { Layout.fillWidth: true; visible: topicText.text === "" }

                // Action cluster — thin vertical rule separates from title,
                // then 28px ghost buttons. Hidden when there's no active
                // channel so we don't advertise actions that can't fire.
                Rectangle {
                    Layout.preferredWidth: 1
                    Layout.preferredHeight: 18
                    Layout.alignment: Qt.AlignVCenter
                    color: Theme.line
                    visible: serverManager.activeServer !== null
                           && serverManager.activeServer.activeRoomId !== ""
                }

                HeaderButton {
                    id: pinnedBtn
                    icon: "pin"
                    tooltip: "Pinned messages"
                    visible: serverManager.activeServer !== null
                           && serverManager.activeServer.activeRoomId !== ""
                    onClicked: pinnedPopover.openBelow(pinnedBtn)
                }

                HeaderButton {
                    icon: "search"
                    tooltip: "Search messages  (⌃K)"
                    visible: serverManager.activeServer !== null
                           && serverManager.activeServer.activeRoomId !== ""
                    onClicked: Window.window.openSearch
                        ? Window.window.openSearch()
                        : null
                }

                HeaderButton {
                    icon: "users"
                    tooltip: Window.window.showMemberList
                        ? "Hide member list  (⌃M)"
                        : "Show member list  (⌃M)"
                    toggled: Window.window.showMemberList
                    visible: serverManager.activeServer !== null
                    // Ask the shell to toggle rather than assigning to its
                    // property (U-M12): on mobile `showMemberList` is a
                    // BINDING to `rightDrawer.opened`, and writing to it
                    // destroyed that binding — after which the button
                    // flipped a now-dead bool and the drawer never moved
                    // again, in either direction.
                    onClicked: Window.window.toggleMemberList()
                }
            }

            Rectangle {
                anchors.bottom: parent.bottom
                width: parent.width
                height: 1
                color: Theme.line
            }
        }

        // ── The timeline, and the overlays that float over it ────────
        //
        // U-H1, corrected. The audit expected the pagination spinner, the
        // scroll-to-latest chevron and the empty state to be scrolling
        // away with the conversation, because they were declared inside
        // the ListView and a Flickable reparents its visual children into
        // `contentItem` — the item that moves.
        //
        // That is true of Flickable and NOT of ListView. QQuickItemView
        // keeps inline children as direct children of the VIEW, so all
        // three were already anchored to the viewport and the reported
        // symptom does not reproduce. tests/qml/tst_timelineoverlay.qml
        // pins both halves of that difference, because it is the kind of
        // thing that is obvious only once somebody has measured it.
        //
        // They are siblings of the list now anyway. The placement no
        // longer rests on a subclass overriding a default property — a
        // detail nothing in this file mentioned and no test covered — and
        // the overlays stop inheriting the list's `clip` and its
        // `opacity: initialLoad ? 0 : 1` fade, so the empty state is
        // visible during the initial-load grace window instead of being
        // faded out with a list that has nothing in it. The wrapper Item
        // carries the Layout attachments the list used to hold; the list
        // fills it, and the overlay fills the list.
        Item {
            id: timelineArea
            Layout.fillWidth: true
            Layout.fillHeight: true
            // On a phone this is the same number the composer and the
            // shell's header row use — see Theme.mobileGutter. It happens
            // to equal the desktop s7, and is written as the token anyway
            // so the three of them stay locked together.
            Layout.leftMargin: Theme.isMobile ? Theme.mobileGutter : Theme.sp.s7
            Layout.rightMargin: Theme.isMobile ? Theme.mobileGutter : Theme.sp.s7

            ListView {
                id: messageListView

                // Named so the timeline is a landmark a screen reader can
                // jump to, rather than an unlabelled scroll container
                // between the header and the composer.
                Accessible.role: Accessible.List
                Accessible.name: qsTr("Message timeline")
                anchors.fill: parent
                clip: true
                verticalLayoutDirection: ListView.TopToBottom
                spacing: 2

                // Bottom-anchor a history that does not fill the screen, so
                // the newest message sits on the composer instead of a screen
                // away from it. Rationale, and why this is a top margin rather
                // than `verticalLayoutDirection: ListView.BottomToTop`, is in
                // TimelineOverlay.bottomAnchorSlack() — the short version is
                // that BottomToTop renumbers the view and inverts the sign of
                // every scroll statement in this file, and this is inert
                // (slack === 0) the moment the content is taller than the
                // viewport, which is the case all of that bookkeeping is
                // written for.
                //
                // Safe as a binding: `topMargin` is a Flickable property and
                // does NOT feed into `contentHeight`, which QQuickItemView
                // computes from delegate heights, spacing, header and footer
                // alone. So this reads contentHeight without being able to
                // change it, and there is no loop. Measured on a real
                // ListView in tests/qml/tst_timelineoverlay.qml.
                topMargin: TimelineOverlay.bottomAnchorSlack(height, contentHeight)

                // Prevent rubber-band overshoot. Without this, async delegate
                // height changes (image loads, reaction chip layout) combined
                // with positionViewAtEnd() during the initial settle could
                // park `contentY` thousands of pixels past `contentHeight`,
                // from which the normal "am I at bottom?" heuristic couldn't
                // recover.
                boundsBehavior: Flickable.StopAtBounds

                // Named so `_userDrivenScroll()` can read `pressed` — a thumb
                // drag is real user input but raises no movementStarted, so it
                // is the one user gesture the movement signals cannot see.
                ScrollBar.vertical: ThemedScrollBar { id: verticalScrollBar }

                // Hide the list while it's mid-settle on a fresh channel
                // open. Without this, every batch of messages and every
                // async delegate-height resolution kicks off another
                // _scrollToEndSoon, and the user sees contentY bounce
                // through several intermediate positions before parking
                // at the divider / bottom. Fading in only once initialLoad
                // clears makes the room appear "ready" instead of churning.
                opacity: initialLoad ? 0 : 1
                Behavior on opacity {
                    NumberAnimation { duration: Theme.motion.fastMs
                                      easing.type: Easing.OutCubic }
                }

                // ── NEVER READ `model` FROM THIS VIEW'S OWN HANDLERS ──────
                //
                // Reading a ListView's `model` property is NOT safe from any
                // handler that can run while the model is being swapped, and a
                // JS null check cannot save you: the fault happens INSIDE the
                // property read, before a value ever comes back.
                //
                // QQuickItemView::model() is, in Qt 6.9+, a tail call:
                //     ldr x0, [d, #0x590]        // d->model, unchecked
                //     b   QQmlDelegateModel::model()
                // With d->model null, QQmlDelegateModel::model() runs with
                // `this == nullptr` and its Q_D reads d_ptr at +0x8 —
                // EXC_BAD_ACCESS at 0x0000000000000008.
                //
                // d->model IS null for part of QQuickItemView::setModel(): the
                // old delegate model is released, then `setPosition(0)` drives
                // setContentY → setViewportY → contentItem->setY → a geometry
                // change that emits contentYChanged — all before the new
                // delegate model is installed. So `onContentYChanged` is
                // re-entered, from inside setModel, with a null delegate model.
                //
                // `messageModelRef` reaches the same object from the OTHER
                // side — ServerConnection's own `messageModel` property — so
                // the read never touches QQuickItemView at all. Every handler
                // and helper below uses it. The `model:` binding is pointed at
                // it too, so there is exactly one source of truth.
                readonly property var messageModelRef: serverManager.activeServer
                    ? serverManager.activeServer.messageModel : null

                model: messageModelRef

                // ── Unread-messages divider ───────────────────────────────
                // When the user enters a room, we snapshot the stored
                // "last read" timestamp into `unreadBoundaryMs`. The
                // delegate draws a red "New" divider above the first
                // message whose ts > boundary. The boundary is frozen for
                // the visit so the divider doesn't jump while messages
                // arrive. On leaving the room we write the newest loaded
                // message's ts back into settings, marking it read.
                property real unreadBoundaryMs: 0
                property string unreadDividerEventId: ""
                property string _currentRoomId: ""

                function _recomputeUnreadDivider() {
                    var mm = messageModelRef;   // never the view's `model`
                    if (!mm || unreadBoundaryMs <= 0) {
                        unreadDividerEventId = "";
                        return;
                    }
                    // Own messages are not candidates — see
                    // MessageModel::firstUnreadEventIdAfterTs. A divider above
                    // your own message is both wrong on its face and, because
                    // the anchor doubles as the re-entry scroll target, the
                    // thing that parks you above the batch you just sent.
                    unreadDividerEventId =
                        mm.firstUnreadEventIdAfterTs(unreadBoundaryMs) || "";
                }

                function _persistLastReadForCurrent() {
                    if (!_currentRoomId) return;
                    var mm = messageModelRef;   // never the view's `model`
                    if (!mm) return;
                    // Only the model those rows actually came from can answer
                    // "what was the newest message in the room I'm leaving?".
                    // On a SERVER switch the `model` binding has already been
                    // re-pointed at the incoming server's model by the time we
                    // get here, and reading it would stamp the outgoing room's
                    // read marker with a timestamp from a different server's
                    // timeline. Skipping is safe: `_persistLastReadIfAtBottom`
                    // has been rolling the marker forward on every count change
                    // throughout the visit, and ServerConnection advances it
                    // from /sync for the active room as well.
                    if (mm !== _currentModel) return;
                    // Only when the user was actually caught up (U-M3).
                    // This ran unconditionally, so leaving a room halfway
                    // up its history stamped the newest LOADED message as
                    // read and the unread divider never came back.
                    if (!atBottom) return;
                    var ts = mm.newestServerTimestampMs();
                    if (ts > 0) _markRead(ts);
                }

                // Routes through the connection rather than writing
                // settings directly: the read marker the SERVER holds and
                // the timestamp the divider is computed from have to
                // advance together, or the badge and the divider disagree.
                function _markRead(ts) {
                    if (!_currentRoomId) return;
                    var s = serverManager.activeServer;
                    if (s && s.markRoomRead) s.markRoomRead(_currentRoomId, ts);
                    else appSettings.setLastReadTs(_currentRoomId, ts);
                }

                // Rows count as read only while someone can be reading them:
                // the timeline is on screen (not swapped out for the voice
                // room's view, which keeps the text room active underneath)
                // and the window is the active one. The connection's own
                // viewingVoiceRoom is checked as well as `visible`, because
                // the shells flip it before the page swap lands.
                function _timelineOnScreen() {
                    var s = serverManager.activeServer;
                    if (s && s.viewingVoiceRoom === true) return false;
                    if (!messageViewRoot.visible) return false;
                    var w = messageListView.Window.window;
                    return !w || w.active;
                }

                // Continuously refresh the persisted last-read marker
                // while the user is parked at the bottom of the loaded
                // history. Called from `onCountChanged` whenever new
                // rows arrive while atBottom is true: by definition,
                // the user is reading those rows as they appear, so
                // the persisted ts should track the model's newest.
                // This makes the divider on next room re-entry
                // correspond to "messages that arrived after I left",
                // not "messages I might have missed because we raced
                // the model-clear at switch time".
                function _persistLastReadIfAtBottom() {
                    if (!atBottom) return;
                    if (!_currentRoomId) return;
                    if (!_timelineOnScreen()) return;
                    var mm = messageModelRef;   // never the view's `model`
                    if (!mm) return;
                    if (mm !== _currentModel) return;   // see above
                    var ts = mm.newestServerTimestampMs();
                    if (ts > 0) _markRead(ts);
                }

                // ── Room-context entry ────────────────────────────────────
                //
                // WHAT IS ON SCREEN IS A (server, room, model) TRIPLE, NOT A
                // ROOM ID. This is the whole reason "switch server, come back,
                // land short of the bottom" survived every previous fix.
                //
                // The reset below used to hang off a
                // `Connections { target: activeServer; onActiveRoomIdChanged }`.
                // Neither half of that fires on a server switch:
                //
                //   • ServerManager::setActiveServer emits activeServerChanged
                //     only — it never touches any connection's activeRoomId, so
                //     the room id genuinely does not change; each connection
                //     keeps the room it was last reading.
                //   • Re-binding a Connections target does not replay its
                //     handlers for the new object.
                //
                // So on a server switch the ONLY thing that reset was
                // onModelChanged's `initialLoad = true`, and `unreadBoundaryMs`
                // / `unreadDividerEventId` survived from whichever room last
                // emitted activeRoomIdChanged. `_recomputeUnreadDivider` then
                // resolved that stale, frozen boundary against the incoming
                // model and initial placement anchored on it — parking the view
                // mid-history and setting atBottom = false, which disables every
                // subsequent scroll-to-end. Adding more scroll-to-end calls
                // could never fix that; they were all gated off by the very
                // state the bad anchor had just set.
                //
                // Keying on the triple makes the entry run on BOTH transitions,
                // and on a connection being replaced in place (reconnect), where
                // the url and room id are unchanged but the model object is new.
                readonly property string roomContextKey: {
                    var s = serverManager.activeServer;
                    if (!s) return "";
                    // U+001F (unit separator) cannot occur in either half.
                    return s.serverUrl + "\u001f" + s.activeRoomId;
                }
                property bool _contextEntered: false
                property string _enteredContextKey: ""
                property var _currentModel: null
                // Bindings can evaluate while the object tree is still being
                // built, and `scrollTimer` is a sibling declared further down —
                // referencing it from a binding-triggered handler that ran early
                // would be a ReferenceError. Component.onCompleted opens the
                // gate and then performs the first entry itself.
                property bool _ready: false

                onRoomContextKeyChanged: _enterRoomContext()

                function _enterRoomContext() {
                    if (!_ready) return;
                    var s = serverManager.activeServer;
                    var nextModel = s ? s.messageModel : null;
                    var key = roomContextKey;
                    if (_contextEntered && key === _enteredContextKey
                        && nextModel === _currentModel) return;

                    // Persist newest-seen ts for the room we're leaving. No-ops
                    // when the model has already been re-pointed (server switch).
                    _persistLastReadForCurrent();

                    _contextEntered = true;
                    _enteredContextKey = key;
                    _currentRoomId = s ? s.activeRoomId : "";
                    _currentModel = nextModel;
                    // Re-snapshot the read marker from settings on EVERY entry.
                    // The in-memory boundary is deliberately frozen for the
                    // duration of a visit so the divider doesn't crawl as
                    // messages arrive — which means it is stale the moment the
                    // visit ends, and re-reading here is what makes it a
                    // per-visit snapshot rather than a per-lifetime one.
                    unreadBoundaryMs = _currentRoomId
                        ? appSettings.lastReadTs(_currentRoomId) : 0;
                    // Defer recompute until the model has repopulated for the
                    // new room. Trigger via onCountChanged below. Clearing it
                    // here is what stops another room's anchor from being
                    // honoured by the initial placement.
                    unreadDividerEventId = "";
                    // Reset scroll state so the new context enters its own
                    // initial-load grace window. Without this, switching reuses
                    // the previous room's atBottom/initialLoad values — which,
                    // after a back-paginate or any non-bottom dwell, leaves both
                    // false and skips the scroll-to-end on re-entry.
                    initialLoad = true;
                    // Entering a room is an intent to read its newest message,
                    // so both flags reset. `_jumpToUnreadDivider` revokes the
                    // intent again if there is genuinely-unread content to land
                    // on instead.
                    followEnd = true;
                    atBottom = true;
                    _forceFollow = false;
                    // In-flight bookkeeping belongs to the room we just left.
                    _disarmPaginationAnchor();
                    _jumpPendingEventId = "";
                    _jumpAttemptsLeft = 10;
                    // The shared reaction picker is for a row of the room
                    // being left. A per-row picker went down with its row;
                    // this one has to be told.
                    if (messageViewRoot._reactPicker)
                        messageViewRoot._reactPicker.close();
                    settleTimer.stop();
                    scrollTimer.restart();

                    // The model may ALREADY hold rows. ServerConnection
                    // replays the room's cached window synchronously inside
                    // setActiveRoom (store/RoomTimelineCache.h), so a warm
                    // channel is populated before this handler runs and there
                    // is no later countChanged to trigger the first
                    // positioning — without this the list would sit at
                    // opacity 0 until the 2-second fallback timer, which is
                    // the opposite of what the cache is for. `_scrollToEndSoon`
                    // is a guarded callLater, so doing it here as well as from
                    // onCountChanged is harmless whichever order they run in.
                    if (count > 0) _scrollToEndSoon();
                }

                // Initial-load: pick up whichever room is already active
                // when the view is constructed, so the divider works on
                // first app start (not just after a room switch).
                Component.onCompleted: {
                    _ready = true;
                    _enterRoomContext();
                }

                // ── Resume from the background is the end of one visit
                //    and the start of another ────────────────────────────
                //
                // `unreadBoundaryMs` is snapshotted exactly once per visit,
                // in `_enterRoomContext`, and that entry is keyed on the
                // (server, room, model) triple. A phone comes back from the
                // background into the SAME triple — same connection, same
                // room, same model object — so nothing above re-ran and the
                // frozen boundary, and the "New messages" divider drawn from
                // it, survived from the previous visit. Not for a moment:
                // until the user switched rooms and came back, which on a
                // one-channel server may be never. The divider sat parked
                // above messages the user had read hours ago.
                //
                // Freezing the boundary FOR a visit is right and stays. What
                // was missing is that backgrounding ends a visit. So:
                //
                //   suspended → persist what was read, exactly as leaving a
                //               room does (no-op unless the user was parked
                //               at the bottom — `_persistLastReadForCurrent`
                //               owns that rule, and it is the same rule here)
                //   activated → re-read the marker and recompute the anchor,
                //               so the divider means "arrived while I was
                //               away" again.
                //
                // Deliberately NOT a re-entry: no scroll, no initialLoad, no
                // followEnd/atBottom reset. The user's viewport is theirs;
                // coming back to your phone should not yank you somewhere
                // else in the history. Only the divider moves.
                //
                // Suspended/Hidden ONLY, never Inactive. Inactive is a
                // transient loss of focus — the notification shade, an
                // incoming-call banner, a permission sheet, and on the
                // desktop every single click on another window. Re-reading
                // the marker on those would clear the divider every time the
                // user alt-tabbed, which is the opposite of what the divider
                // is for. iOS reports Inactive on the way out AND on the way
                // back in (resignActive → background → foreground →
                // becomeActive), so the flag is what tells the two apart.
                property bool _wasBackgrounded: false
                function _onApplicationStateChanged(appState) {
                    if (!_ready) return;
                    if (appState === Qt.ApplicationSuspended
                        || appState === Qt.ApplicationHidden) {
                        _wasBackgrounded = true;
                        _persistLastReadForCurrent();
                    } else if (appState === Qt.ApplicationActive
                               && _wasBackgrounded) {
                        _wasBackgrounded = false;
                        _resnapshotUnreadBoundary();
                    }
                }
                function _resnapshotUnreadBoundary() {
                    unreadBoundaryMs = _currentRoomId
                        ? appSettings.lastReadTs(_currentRoomId) : 0;
                    // The model has not changed, so nothing will fire
                    // onCountChanged for us — recompute here or the new
                    // boundary sits unread until the next message lands.
                    _recomputeUnreadDivider();
                }
                // `Application`, QtQuick's singleton, rather than
                // `Qt.application`. The two are the same object at runtime,
                // but the JS handle is typed as QQmlApplication by the
                // linter while `state` is declared on the QtQuick subclass,
                // so the working form reports as a missing property. (Do not
                // start a comment line in this file with the linter's own
                // name, either — it reads that as a directive.)
                // Back on screen at the bottom: what arrived meanwhile has
                // now been seen.
                Connections {
                    target: messageListView.Window.window
                    ignoreUnknownSignals: true
                    function onActiveChanged() { messageListView._persistLastReadIfAtBottom(); }
                }
                Connections {
                    target: messageViewRoot
                    function onVisibleChanged() { messageListView._persistLastReadIfAtBottom(); }
                }
                Connections {
                    target: serverManager.activeServer
                    ignoreUnknownSignals: true
                    function onViewingVoiceRoomChanged() {
                        messageListView._persistLastReadIfAtBottom();
                    }
                }

                Connections {
                    target: Application
                    function onStateChanged() {
                        messageListView._onApplicationStateChanged(
                            Application.state);
                    }
                }

                // ── TWO FLAGS, DELIBERATELY. DO NOT MERGE THEM AGAIN. ─────
                //
                // `followEnd` is INTENT: does the user want to be reading the
                // newest message? Only user input changes it — a drag, a
                // flick, a wheel tick, a scrollbar-thumb drag, the
                // jump-to-latest button, an explicit jump-to-event, or
                // entering a room. Layout never touches it.
                //
                // `atBottom` is a SAMPLE: is the viewport, at this instant, at
                // the end of the content? It drives the jump-to-latest chevron
                // and the read marker, and it is re-derived on every contentY
                // tick.
                //
                // These used to be one variable, and that was the defect
                // behind three separate bug reports — server-switch, exiting
                // fullscreen video, and "the newest message is a video and the
                // view drifts up on its own". Most contentY ticks come from
                // LAYOUT, not the user: a video card renders small and grows
                // when its metadata arrives, an image resolves its intrinsic
                // size, a link preview appears, the window resizes and every
                // text delegate re-wraps. Each of those produces samples taken
                // from a half-updated (contentHeight, contentY, height) triple.
                // One sample outside the tolerance band used to clear the pin
                // for good, and because the MODEL never changes in any of those
                // scenarios, nothing ever restored it.
                //
                // That is also why every previous fix failed: they all set the
                // position once. The position was right when it was set and
                // stale a frame later, and the flag that would have re-run it
                // had already been destroyed by the same reflow.
                //
                // See bsfchat::client::followEndAfterContentYSample.
                property bool followEnd: true
                property bool atBottom: true
                property bool initialLoad: true

                // First paint, reported to C++ for the channel-switch trace
                // (util/TimelineTrace.h). `initialLoad` going false is the
                // exact instant the `opacity: initialLoad ? 0 : 1` fade above
                // starts — i.e. the first moment the user can read anything —
                // and it is cleared from three places (the deferred first
                // positioning, the 2 s fallback timer, and a user gesture), so
                // the one handler on the property is the only way to catch all
                // three. The connection latches it to one line per switch.
                onInitialLoadChanged: {
                    if (initialLoad) return;
                    var s = serverManager.activeServer;
                    if (s && s.noteTimelineVisible) s.noteTimelineVisible(count);
                }
                // Tolerance for "near the bottom" — wider on mobile so a
                // touch flick's kinetic overshoot doesn't flap `atBottom`
                // false and flicker the jump-to-latest button.
                readonly property int bottomTolerance: Theme.isMobile ? 160 : 80

                // Back-pagination bookkeeping. Record contentHeight AND contentY
                // just before we request older messages; after they prepend we
                // use both to figure out whether Qt's ListView auto-shifted
                // contentY (it does, for inserts at index 0) or we need to
                // nudge it ourselves. Double-adjusting caused the view to
                // jump back toward the bottom after pagination.
                property real paginationAnchorContentHeight: -1
                property real paginationAnchorContentY: 0
                // The row the reader is looking at, and where it sits in the
                // viewport. Restoring THAT row's offset is what keeps the
                // reader in place: whether Qt pushes the loaded rows down or
                // moves originY up instead depends on where row 0 was when
                // the insert happened, and contentY reads the same in both.
                property string _paginationAnchorEventId: ""
                property real _paginationAnchorOffset: 0
                readonly property int paginationTriggerPx: 200

                // ── Which growth is the prepend? (U-M1, U-M2) ─────────
                //
                // "contentHeight went up and an anchor is armed" is not
                // the same question as "the page we asked for landed",
                // and treating them as one is U-M2: a live message
                // arriving while the /messages request is in flight grows
                // the content too, gets read as the prepend, and shoves
                // the reader down by the height of somebody else's
                // message. These two flags key the anchor on the
                // REQUEST/RESPONSE transitions instead.
                //
                //   _paginationRequested  we asked; nothing has come back
                //   _paginationLanded     rows were prepended; the height
                //                         change that follows is ours
                property bool _paginationRequested: false
                property bool _paginationLanded: false
                property int _paginationAnchorCount: 0

                // Record where the reader is, at the moment the request
                // goes out. jumpToLoadedEvent used to set only the height
                // half and leave contentY at whatever a previous
                // pagination had left behind (U-M1), so a paginate-until-
                // found jump anchored on a stale position.
                function _armPaginationAnchor() {
                    paginationAnchorContentHeight = contentHeight;
                    paginationAnchorContentY = contentY;
                    _paginationAnchorCount = count;
                    _paginationRequested = true;
                    _paginationLanded = false;
                    _recordPaginationAnchorRow();
                }

                // Re-taken whenever the view moves while the request is in
                // flight: the reader (or a jump to the end) may be somewhere
                // else entirely by the time the page lands.
                function _recordPaginationAnchorRow() {
                    _paginationAnchorEventId = "";
                    var idx = indexAt(width / 2, contentY + height / 2);
                    if (idx < 0) idx = indexAt(width / 2, contentY + 1);
                    var it = idx >= 0 ? itemAtIndex(idx) : null;
                    // The delegate's own alias; an unsent echo has no id and
                    // cannot anchor.
                    var eid = it && it.bubble ? it.bubble.eventId : "";
                    if (!eid) return;
                    _paginationAnchorEventId = eid;
                    _paginationAnchorOffset = it.y - contentY;
                }

                function _disarmPaginationAnchor() {
                    paginationAnchorContentHeight = -1;
                    _paginationRequested = false;
                    _paginationLanded = false;
                    _paginationAnchorEventId = "";
                }

                Connections {
                    target: serverManager.activeServer
                    ignoreUnknownSignals: true
                    function onOlderMessagesLoaded() {
                        // Whatever landed, the view may still be short of
                        // full — check once the new rows have laid out.
                        viewportFillTimer.restart();
                        if (!messageListView._paginationRequested) return;
                        messageListView._paginationRequested = false;
                        if (messageListView.count
                            > messageListView._paginationAnchorCount) {
                            messageListView._paginationLanded = true;
                        } else {
                            // The page was empty, or every event in it was
                            // already loaded. Nothing was prepended, so
                            // there is no shift to compensate — and the
                            // anchor must not be left armed for the next
                            // live message to trip over.
                            messageListView._disarmPaginationAnchor();
                        }
                    }
                }

                // ── A list that cannot scroll can never scroll to the top ──
                //
                // Back-pagination used to have exactly one trigger: contentY
                // coming within paginationTriggerPx of the top. A channel
                // whose loaded window is mostly edits — #notifications on
                // 2026-09-22, 786 of its 832 events edits of one bot board —
                // renders one or two rows, the list does not overflow,
                // onContentYChanged returns before it gets that far, and the
                // channel looks empty for good. (The owner's first question
                // was whether the bot was deleting messages.)
                //
                // So when the rows do not fill the viewport, ask for more.
                // Every stop condition is enforced in C++, where it is
                // tested (util/HistoryFill.h, MessageModel::beginHistoryFill):
                // the start of the room, a fill already running, and the
                // per-visit automatic page budget. The checks repeated here
                // only save a call; none of them is the guard.
                //
                // Run from viewportFillTimer — after a fill lands, and after
                // every settle (resize, content resolving its size) — never
                // synchronously, because contentHeight straight after a count
                // change is still an estimate.
                function _maybeFillViewport() {
                    if (!_ready) return;
                    var s = serverManager.activeServer;
                    if (!s) return;
                    var mm = s.messageModel;
                    if (!mm || mm !== _currentModel) return;
                    if (!mm.hasMoreHistory || mm.loadingHistory
                        || mm.historyAutoFillSpent) return;
                    if (contentHeight > height) return;  // scrollable: contentY's trigger covers it
                    // Anchor it like any other prepend, so the rows already on
                    // screen stay where they are while older ones land above.
                    if (count > 0) _armPaginationAnchor();
                    s.fillHistoryForViewport();
                }

                Timer {
                    id: viewportFillTimer
                    interval: 120
                    onTriggered: messageListView._maybeFillViewport()
                }

                function _maybeLoadOlder() {
                    if (!serverManager.activeServer) return;
                    var mm = serverManager.activeServer.messageModel;
                    if (!mm || !mm.hasMoreHistory || mm.loadingHistory) return;
                    if (count === 0) return;
                    _armPaginationAnchor();
                    serverManager.activeServer.loadOlderMessages(50);
                }

                // Fires whenever contentY moves, from any source: user drag,
                // wheel, kinetic flick, ScrollBar drag, positionViewAtEnd().
                // This is the one chokepoint that catches every way of
                // scrolling, including ScrollBar drags (which bypass
                // movementStarted because they poke contentY programmatically).
                //
                // Two jobs:
                //   1. If the new contentY is not near the bottom, drop the
                //      "pin to end" state so subsequent content growth doesn't
                //      snap us back. This also ends the 2-second initial-load
                //      grace window.
                //   2. Near the top, kick off back-pagination.
                // Helper: is `contentY` currently within the tight band at
                // the end of the list? Unlike a one-sided check, this rejects
                // contentY values PAST the valid end (dist < 0) as "not at
                // bottom" — those come from transient layout churn, not from
                // the user intentionally being at the end.
                function _isAtEnd() {
                    var mm = messageModelRef;   // never the view's `model`
                    if (!mm) return true;
                    // `contentY - originY`, not `contentY`. The end of the
                    // content is at `originY + contentHeight - height` —
                    // that is literally what `_jumpToEnd()` assigns — so a
                    // test written against a bare contentY is off by
                    // originY, and answers "no" at the exact position the
                    // jump just put us in. originY is 0 until a
                    // back-pagination prepends rows, at which point Qt moves
                    // it by the height of everything it inserted: hundreds
                    // or thousands of pixels, i.e. far outside the tolerance
                    // band either way. The read marker rides on this answer,
                    // so getting it wrong means a channel the user has
                    // scrolled back through is never marked read again.
                    return mm.isPinnedToEnd(contentHeight, contentY - originY,
                                            height, bottomTolerance);
                }

                // Policy constants — mirror bsfchat::client::PositionPolicy,
                // returned as ints by MessageModel::scrollPolicy because the
                // model isn't a registered QML type and can't export an enum.
                readonly property int kPreserve: 0
                readonly property int kFollowEnd: 1
                readonly property int kReenter: 2

                // What the change that just happened means for scroll position.
                // The decision lives in C++ (util/ScrollAnchor.h) so it can be
                // tested; the view only routes the answer.
                function _scrollPolicy(paginating) {
                    var mm = messageModelRef;   // never the view's `model`
                    if (!mm) return kPreserve;
                    // INTENT drives the policy, not the instantaneous sample.
                    return mm.scrollPolicy(initialLoad, paginating,
                                           followEnd, _forceFollow);
                }

                // Is the contentY change we are looking at the user's doing?
                //
                // Drags, flicks and wheel ticks all raise movementStarted, which
                // revokes the intent directly. A scrollbar-thumb drag does NOT —
                // it pokes contentY programmatically — so it is resolved from the
                // thumb's own pressed state. Between them these are every way a
                // user can scroll this list; everything else that moves contentY
                // is layout, and layout does not get a vote on intent.
                // `_ready` short-circuits first so the scrollbar id is never
                // read before the object tree is built (see `_ready` below).
                function _userDrivenScroll() {
                    return _ready && verticalScrollBar
                        && verticalScrollBar.pressed === true;
                }

                onContentYChanged: {
                    if (contentHeight <= height) return;
                    // Don't clear `initialLoad` here. ListView shifts contentY
                    // on its own during async delegate creation / incremental
                    // height correction; reading those programmatic shifts as
                    // "user scrolled away from end" used to clear initialLoad
                    // before our deferred scroll-to-end could fire, parking
                    // the user at the top of a freshly opened channel.
                    // initialLoad is now cleared only by movementStarted
                    // (real user input) or scrollTimer expiry.
                    var live = _isAtEnd();
                    atBottom = live;
                    var mm = messageModelRef;
                    if (mm) {
                        // A thumb dragged UP is leaving the end even while it
                        // is still inside the tolerance band; only the very
                        // end, or a drag downward into the band, re-pins.
                        var userDriven = _userDrivenScroll();
                        var pin = live;
                        if (userDriven && contentY < _lastContentY - 0.5
                            && !_atVeryEnd())
                            pin = false;
                        followEnd = mm.followEndAfterContentYSample(
                            followEnd, userDriven, pin);
                    }
                    _lastContentY = contentY;
                    if (_paginationRequested && !_paginationLanded) {
                        paginationAnchorContentY = contentY;
                        _recordPaginationAnchorRow();
                    }
                    // Only a reader who has LEFT the end is scrolling toward
                    // the top. While followEnd holds, a contentY near the top
                    // is layout: the bottom-anchor margin falling away when a
                    // short cached window is joined by the first /messages
                    // page snaps contentY to the top for an instant, and
                    // treating that as a scroll armed a back-pagination
                    // anchored on the transient top. When that page landed
                    // the "restore" put the view at the top of the history,
                    // or thousands of pixels past the end with nothing drawn
                    // (first open of a busy channel).
                    // Measured from originY, like _isAtEnd(): the top of the
                    // content is at originY, which ListView moves by
                    // whatever it estimates as rows come and go. A bare
                    // contentY never got under the trigger when originY sat
                    // above it, and scrolling to the top loaded nothing.
                    if (!initialLoad && !followEnd
                        && contentY - originY < paginationTriggerPx) {
                        _maybeLoadOlder();
                    }
                }

                // ── Viewport geometry ─────────────────────────────────────
                //
                // Window resize, fullscreen enter/exit (the video card sets
                // Window.visibility = Window.FullScreen), member-list toggle.
                // The model is untouched, so NONE of the model-change paths
                // fire — this case simply had no handler at all, which is why
                // leaving fullscreen video left the list scrolled up.
                //
                // Both `height` and `width` matter: width re-wraps every text
                // delegate, which moves contentHeight just as surely.
                onHeightChanged: _onViewportGeometryChanged()
                onWidthChanged: _onViewportGeometryChanged()

                function _onViewportGeometryChanged() {
                    if (!_ready) return;
                    var mm = messageModelRef;
                    if (mm && mm.geometryChangePolicy(followEnd) !== kPreserve)
                        _scrollToEndSoon();
                    // A resize is not one event: the viewport changes, then
                    // delegates re-wrap over the following frames. Re-assert
                    // once the dust settles rather than trusting any single
                    // moment during it.
                    settleTimer.restart();
                }

                // Event id to pulse-highlight after a reply/link jump. Set by
                // onJumpToEvent / scrollToEventRequested, cleared by
                // highlightTimer. Each delegate binds its overlay visibility to
                // (highlightedEventId === model.eventId).
                property string highlightedEventId: ""
                Timer {
                    id: highlightTimer
                    interval: 1500
                    onTriggered: messageListView.highlightedEventId = ""
                }

                function jumpToLoadedEvent(eventId) {
                    if (!serverManager.activeServer) return false;
                    var mm = serverManager.activeServer.messageModel;
                    if (!mm) return false;
                    var idx = mm.indexForEventId(eventId);
                    if (idx < 0) {
                        // Not in the loaded timeline — try back-paginating up
                        // to a cap and re-check on each response. The cap
                        // prevents an unbounded hammer if the target event
                        // doesn't exist or was redacted.
                        if (mm.hasMoreHistory && _jumpAttemptsLeft > 0) {
                            _jumpPendingEventId = eventId;
                            _jumpAttemptsLeft -= 1;
                            _armPaginationAnchor();
                            serverManager.activeServer.loadOlderMessages(100);
                            return false;
                        }
                        console.warn("MessageView: target event not in loaded history:",
                                     eventId);
                        // Say so rather than doing nothing: either the budget
                        // ran out or the start of the room was reached.
                        var w = messageListView.Window.window;
                        if (w && w.toastInfo) {
                            w.toastInfo(mm.hasMoreHistory
                                ? qsTr("That message is too far back — open search to find it.")
                                : qsTr("That message isn't in this channel any more."));
                        }
                        _jumpPendingEventId = "";
                        _jumpAttemptsLeft = 10;
                        return false;
                    }
                    // Disable auto-scroll-to-bottom so the jump sticks even if
                    // content height updates arrive right after. Revoking the
                    // INTENT is what makes it stick — clearing only the derived
                    // sample would let the next reflow re-pin them.
                    messageListView.followEnd = false;
                    messageListView.atBottom = false;
                    settleTimer.stop();
                    messageListView.positionViewAtIndex(idx, ListView.Center);
                    messageListView.highlightedEventId = eventId;
                    highlightTimer.restart();
                    _jumpPendingEventId = "";
                    _jumpAttemptsLeft = 10;
                    return true;
                }

                // ── Keyboard navigation (U-3) ─────────────────────────────
                //
                // Focus lives on the focused row's MessageBubble itself, not on
                // this ListView, so a screen reader reads the message the
                // moment it gains focus (the bubble is the one accessible node
                // per message, docs/accessibility.md §7). currentIndex and
                // ListView's own key navigation are deliberately NOT used:
                // currentIndex drags the view to follow it, and every scroll
                // statement in this file assumes nothing but its own code and
                // the user moves contentY.
                //
                // Entry: Up from an empty composer (MessageInput's
                // timelineFocusRequested), or Tab onto the list. Keys on a
                // focused message are handled in _kbKey; Escape goes back to
                // the composer. See ShortcutsDialog.qml and
                // docs/accessibility.md §12.
                property string kbEventId: ""
                property int _kbLastIndex: -1
                activeFocusOnTab: true
                keyNavigationEnabled: false
                // Tab landed on the list: hand focus to a message.
                // Only when the list ITSELF took focus — a click into a
                // message's selectable text also makes this a focus ancestor,
                // and must not move the view.
                onActiveFocusChanged: {
                    if (activeFocus && Window.activeFocusItem === messageListView)
                        _kbFocusIndex(_kbIndexOrNewest());
                }

                function _kbIndexOrNewest() {
                    var mm = messageModelRef;   // never the view's `model`
                    if (!mm) return -1;
                    var idx = kbEventId !== "" ? mm.indexForEventId(kbEventId) : -1;
                    return idx >= 0 ? idx : count - 1;
                }
                // Focus the newest message (the composer's Up arrow).
                function kbEnterAtNewest() {
                    if (count === 0) return false;
                    return _kbFocusIndex(count - 1);
                }
                function _kbFocusIndex(idx) {
                    if (count === 0) return false;
                    idx = Math.max(0, Math.min(count - 1, idx));
                    // Same intent bookkeeping as jumpToLoadedEvent: a keyboard
                    // move away from the newest row is the user leaving the
                    // bottom, and arriving back on it re-pins.
                    initialLoad = false;
                    scrollTimer.stop();
                    settleTimer.stop();
                    if (idx === count - 1) {
                        followEnd = true;
                        positionViewAtIndex(idx, ListView.End);
                    } else {
                        followEnd = false;
                        atBottom = false;
                        positionViewAtIndex(idx, ListView.Contain);
                    }
                    var row = itemAtIndex(idx);
                    var b = row ? row["bubble"] : null;   // the delegate's alias
                    if (!b) return false;
                    _kbLastIndex = idx;
                    b.forceActiveFocus(Qt.TabFocusReason);
                    return true;
                }
                function _kbInsideList(item) {
                    for (var p = item; p; p = p.parent)
                        if (p === messageListView) return true;
                    return false;
                }
                function _kbMove(fromIdx, delta) {
                    var target = fromIdx + delta;
                    if (target < 0) {
                        // A page jump from row 3 lands on row 0 first; only
                        // a move FROM the top asks for more (it used to stall
                        // on row 3 and load instead).
                        if (fromIdx > 0) { _kbFocusIndex(0); return; }
                        // Off the top of what is loaded: ask for more, stay put.
                        _maybeLoadOlder();
                        return;
                    }
                    if (target >= count && fromIdx < count - 1) {
                        _kbFocusIndex(count - 1);
                        return;
                    }
                    if (target >= count) return;
                    _kbFocusIndex(target);
                }
                // After a popup opened from the keyboard closes, put focus back
                // on the message — unless the action moved it somewhere real
                // (reply and edit focus the composer).
                property bool _kbPopupPending: false
                function _kbRestoreSoon() {
                    if (!_kbPopupPending) return;
                    _kbPopupPending = false;
                    Qt.callLater(function() {
                        var w = messageListView.Window.window;
                        var f = w ? w.activeFocusItem : null;
                        if (f && f !== w.contentItem && f.visible
                            && f !== messageListView) return;
                        var mm = messageListView.messageModelRef;
                        var idx = mm && kbEventId !== "" ? mm.indexForEventId(kbEventId) : -1;
                        if (idx < 0) idx = Math.min(_kbLastIndex, count - 1);
                        if (idx >= 0) _kbFocusIndex(idx);
                        else messageViewRoot.focusComposer();
                    });
                }
                function _kbKey(event, bubble, idx) {
                    var shift = (event.modifiers & Qt.ShiftModifier) !== 0;
                    var mods = event.modifiers & (Qt.ControlModifier | Qt.AltModifier
                                                  | Qt.MetaModifier);
                    var k = event.key;
                    event.accepted = true;
                    if (mods === 0 && k === Qt.Key_Up) { _kbMove(idx, -1); return; }
                    if (mods === 0 && k === Qt.Key_Down) { _kbMove(idx, 1); return; }
                    if (mods === 0 && k === Qt.Key_PageUp) { _kbMove(idx, -10); return; }
                    if (mods === 0 && k === Qt.Key_PageDown) {
                        _kbFocusIndex(Math.min(count - 1, idx + 10)); return;
                    }
                    if (mods === 0 && k === Qt.Key_Home) { _kbFocusIndex(0); return; }
                    if (mods === 0 && k === Qt.Key_End) { _kbFocusIndex(count - 1); return; }
                    if (k === Qt.Key_Escape) { messageViewRoot.focusComposer(); return; }
                    // Shift+Tab leaves the list backwards. Left to the default
                    // chain it lands on the list itself, whose
                    // onActiveFocusChanged hands focus straight back to a
                    // message: a trap (C2-7). Skip past the list instead.
                    if (k === Qt.Key_Backtab || (k === Qt.Key_Tab && shift)) {
                        var prev = messageListView.nextItemInFocusChain(false);
                        if (prev && prev !== messageListView && !_kbInsideList(prev))
                            prev.forceActiveFocus(Qt.BacktabFocusReason);
                        else
                            messageViewRoot.focusComposer();
                        return;
                    }
                    if (k === Qt.Key_Return || k === Qt.Key_Enter || k === Qt.Key_Menu
                        || (k === Qt.Key_F10 && shift)) {
                        _kbPopupPending = true;
                        bubble.openContextMenuFromKeyboard();
                        return;
                    }
                    if (mods === 0 && k === Qt.Key_R && bubble.eventId !== "") {
                        bubble.replyRequested(bubble.eventId, bubble.body,
                                              bubble.senderDisplayName);
                        return;
                    }
                    if (mods === 0 && k === Qt.Key_E && bubble.canEdit) {
                        bubble.editRequested(bubble.eventId, bubble.body);
                        return;
                    }
                    if (mods === 0 && (k === Qt.Key_Delete || k === Qt.Key_Backspace)
                        && bubble.canDelete) {
                        _kbPopupPending = true;
                        bubble.deleteRequested(bubble.eventId);
                        return;
                    }
                    // A failed send has no event to delete; Del discards it.
                    if (mods === 0 && (k === Qt.Key_Delete || k === Qt.Key_Backspace)
                        && bubble.eventId === "" && bubble.localId !== ""
                        && bubble.deliveryState === 2) {
                        bubble.discardRequested(bubble.localId);
                        return;
                    }
                    // `+` however the layout produces it (Shift+= on US keys,
                    // a dedicated key elsewhere, the keypad).
                    if ((event.text === "+" || k === Qt.Key_Plus) && bubble.eventId !== "") {
                        _kbPopupPending = true;
                        bubble.openReactPicker();
                        return;
                    }
                    event.accepted = false;
                }

                // Paginate-until-found state for jumpToLoadedEvent. When a
                // reply-target isn't loaded yet, we kick off back-pagination
                // and re-try after each batch lands, up to _jumpAttemptsLeft
                // pages. Fresh jumps reset the counter.
                property string _jumpPendingEventId: ""
                property int _jumpAttemptsLeft: 10

                // The model object changes on a SERVER switch (each connection
                // owns its own MessageModel). Route it through the same entry
                // point as a room switch — `_enterRoomContext` is idempotent on
                // the (server, room, model) triple, so whichever of the two
                // notifications lands first does the work and the other no-ops.
                onModelChanged: _enterRoomContext()

                // Any user-driven scroll (drag, flick, wheel) cancels the
                // initial-load grace period and its pending scroll-to-end
                // timer. Without this, scrolling up in the first ~2s after a
                // channel loaded got yanked back to the bottom when the timer
                // fired — or when an inline image loaded and
                // onContentHeightChanged triggered a forced end-scroll while
                // initialLoad was still true.
                // Any user-driven movement cancels the 2-second initial-load
                // grace window. The `atBottom` state is derived from position
                // in onContentYChanged now (bidirectional), so we don't
                // preemptively flip it false here — a short wheel tick that
                // happens to land inside the end band shouldn't be punished
                // by having atBottom first set false and then back true.
                property real _movementStartY: 0
                property real _lastContentY: 0
                function _atVeryEnd() {
                    return contentY >= TimelineOverlay.restingContentY(
                        originY, topMargin, contentHeight, height) - 1;
                }

                onMovementStarted: {
                    _movementStartY = contentY;
                    initialLoad = false;
                    scrollTimer.stop();
                    // User dragging / wheeling means they explicitly
                    // want to leave the bottom — release every pin
                    // mechanism: the post-send follow lock AND the
                    // tolerance-band atBottom flag. Without the
                    // latter, a small upward drag stays inside the
                    // 80-px tolerance band → atBottom remains true →
                    // any subsequent contentHeight reflow (link
                    // preview resolving, an edit, an emoji react) re-
                    // pins them and they appear to "bounce back" the
                    // moment they let go.
                    //
                    // movementEnded re-evaluates _isAtEnd, so if the
                    // user lets go while still inside the tolerance
                    // band, atBottom will correctly snap back to true
                    // and the normal pin behaviour resumes.
                    _forceFollow = false;
                    atBottom = false;
                    // Revoke the intent. This is the direction that must never
                    // regress: from here on, nothing — no image load, no video
                    // card growing, no window resize — may move this user.
                    followEnd = false;
                    settleTimer.stop();
                }

                onMovementEnded: {
                    // The user let go. Where they landed IS their intent, so
                    // this is one of the few places allowed to set both.
                    //
                    // Direction matters. One wheel notch up from the end moves
                    // less than bottomTolerance, so "inside the band" alone
                    // re-pinned it and the next reflow yanked the reader back
                    // down: a slow wheel could never leave the bottom. A move
                    // UP keeps the pin only if it somehow ended at the very
                    // end; a move down into the band is reaching the end and
                    // re-pins as before.
                    atBottom = _isAtEnd();
                    var movedUp = contentY < _movementStartY - 0.5;
                    followEnd = atBottom && (!movedUp || _atVeryEnd());
                }

                // When content grows (new message, image loaded), auto-scroll
                // if we were at the bottom before the growth. Exception:
                // if a back-pagination just landed, shift contentY by the
                // growth delta so the user's viewport stays on the same
                // message instead of being shoved downward by the prepended
                // batch.
                //
                // Which of those applies is `positionPolicyForModelChange` in
                // util/ScrollAnchor.h — including the invariant that matters
                // most here: a user who has scrolled away from the end is left
                // alone, whatever the content does.
                onContentHeightChanged: {
                    if (_paginationRequested && !_paginationLanded) {
                        // Growth while our request is still in flight
                        // cannot be the prepend: it is a live message, or
                        // a delegate resolving its real height. Re-baseline
                        // so the delta we eventually apply is the
                        // prepend's alone (U-M2).
                        paginationAnchorContentHeight = contentHeight;
                        paginationAnchorContentY = contentY;
                        _recordPaginationAnchorRow();
                    }
                    var paginating = _paginationLanded
                                  && paginationAnchorContentHeight >= 0
                                  && contentHeight > paginationAnchorContentHeight;
                    // Content that resolves its real size AFTER being laid out —
                    // a video card growing when its metadata lands, an image
                    // resolving its intrinsic dimensions, a link preview
                    // appearing, an embed — arrives here, and may arrive several
                    // times. Re-assert on the last one too, not just on the ones
                    // that happen to be followed by another signal.
                    if (!paginating && _ready) settleTimer.restart();
                    if (_scrollPolicy(paginating) !== kPreserve) {
                        // Reenter (initial placement: divider or end) and
                        // FollowEnd (chase the growing bottom) share one
                        // deferred dispatcher, which re-checks the state at
                        // fire time. _forceFollow is what lets a post-send jump
                        // catch up when the new delegate's height materialises a
                        // few frames after the count change.
                        _scrollToEndSoon();
                        return;
                    }
                    if (!paginating) return;
                    var amm = messageModelRef;
                    var aidx = _paginationAnchorEventId !== "" && amm
                        ? amm.indexForEventId(_paginationAnchorEventId) : -1;
                    var aitem = aidx >= 0 ? itemAtIndex(aidx) : null;
                    if (aitem) {
                        // Put the row the reader was looking at back where it
                        // was in the viewport, whichever way Qt laid out the
                        // insert.
                        var want = aitem.y - _paginationAnchorOffset;
                        if (Math.abs(contentY - want) >= 1) contentY = want;
                        _disarmPaginationAnchor();
                        return;
                    }
                    {
                        var delta = contentHeight - paginationAnchorContentHeight;
                        // Has Qt already shifted contentY to compensate for the
                        // prepend? It does this for inserts at index 0 when
                        // they're outside the visible area. If the current cY
                        // is already at/near (anchorCY + delta), we'd be
                        // double-adjusting by adding delta again — which
                        // pushed the view back toward the bottom. Only nudge
                        // contentY if Qt hasn't.
                        var expectedAuto = paginationAnchorContentY + delta;
                        var alreadyShifted = Math.abs(contentY - expectedAuto) < 2;
                        if (!alreadyShifted) {
                            contentY = paginationAnchorContentY + delta;
                        }
                        _disarmPaginationAnchor();
                    }
                }

                // Sticky "follow latest" flag. Set when the user sends
                // a message; cleared the moment they manually scroll
                // away (movementStarted on the Flickable) or once we
                // reach the bottom and atBottom takes over.
                //
                // Replaces an earlier 5-second `_justSent` window that
                // had two failure modes: it expired before slow media
                // finished loading, and (worse) it kept overriding
                // every contentHeight reflow during those 5s, so users
                // couldn't scroll up at all if they tried within the
                // window.
                property bool _forceFollow: false

                Connections {
                    target: messageInput
                    ignoreUnknownSignals: true
                    function onLastSentAtChanged() {
                        if (messageInput.lastSentAt > 0) {
                            messageListView._forceFollow = true;
                        }
                    }
                }

                // Once we successfully reach the bottom, the regular
                // atBottom pin-to-end behaviour takes over and we no
                // longer need the post-send override. Also persist
                // last-read here so a user who scrolls down to catch
                // up (without any new messages arriving while they
                // do) still gets their position recorded.
                onAtBottomChanged: {
                    // Mirror the sample into the connection so the
                    // room-switch path, which persists before the model is
                    // cleared and therefore cannot ask us, knows whether
                    // the user was caught up when they left (U-M3).
                    var conn = serverManager.activeServer;
                    if (conn && conn.setTimelineAtBottom)
                        conn.setTimelineAtBottom(atBottom);
                    if (atBottom) {
                        _forceFollow = false;
                        _persistLastReadIfAtBottom();
                    }
                }

                // ── The re-assertion that makes "pinned" survive ──────────
                //
                // A one-shot jump is correct at the instant it runs and stale
                // the moment anything below the viewport resolves its real
                // size. The event-driven chase above handles each individual
                // reflow; this handles the LAST one, which by definition has
                // no following signal to react to. Restarted by every content
                // and geometry change, so it fires once the churn stops.
                //
                // It re-asserts INTENT and nothing else: with followEnd false
                // it does not move the view, it only refreshes the derived
                // sample so the chevron tells the truth.
                Timer {
                    id: settleTimer
                    interval: 160
                    onTriggered: {
                        if (messageListView.followEnd) {
                            messageListView.forceLayout();
                            messageListView._jumpToEnd();
                            messageListView.atBottom = true;
                        } else {
                            messageListView.atBottom = messageListView._isAtEnd();
                        }
                        // The dust has settled, so contentHeight is real:
                        // does it fill the viewport yet?
                        messageListView._maybeFillViewport();
                    }
                }

                onCountChanged: {
                    // Rows arriving is never a back-pagination as far as this
                    // handler is concerned — prepends are anchored by
                    // onContentHeightChanged, which sees the height delta.
                    if (_scrollPolicy(false) !== kPreserve) {
                        _scrollToEndSoon();
                        if (initialLoad) scrollTimer.restart();
                        // _forceFollow is consumed by `_scrollToEndSoon`
                        // itself once the deferred jump runs — clearing
                        // it here would invalidate the deferred lambda's
                        // own re-check and silently no-op the scroll.
                    }
                    _recomputeUnreadDivider();
                    // Roll the persisted last-read forward if the user
                    // is at the bottom — they're seeing the newest row
                    // as it lands, so it's "read".
                    _persistLastReadIfAtBottom();
                }

                // Don't try to scroll the moment lastSentAt advances —
                // the message hasn't landed yet, so jumping immediately
                // parks us at the bottom of the *old* content, and the
                // subsequent insert pushes the new row below the
                // viewport. We rely on onCountChanged + _forceFollow to
                // pick up the scroll AFTER the row is in the model.

                // Jump to the end. We used to call the builtin
                // `positionViewAtEnd()`, but during layout flap (async image
                // loads, delegate recycling) it computed targets from stale
                // item heights and parked contentY well past the actual end
                // of content — which then latched atBottom=false because dist
                // went negative. Doing the arithmetic ourselves against the
                // live contentHeight/height is both simpler and stable.
                //
                // Routed through TimelineOverlay.restingContentY so the
                // un-scrollable case accounts for the bottom-anchor top
                // margin. It used to read `contentY = originY`, which with a
                // top margin is one whole margin ABOVE where the list rests:
                // it dragged the rows back up under the header and put the
                // dead space back. This runs on every count change, so the
                // gap returned the moment anybody said anything.
                function _jumpToEnd() {
                    contentY = TimelineOverlay.restingContentY(
                        originY, topMargin, contentHeight, height);
                }

                // Guarded callLater — re-checks the pin state at fire time so
                // a mid-frame user scroll can abort a pending auto-scroll.
                // `_forceFollow` opts in even when the user has
                // scrolled up — the local user explicitly authored
                // that message and expects to see it land. We DON'T
                // consume it here: ListView creates the new row's
                // delegate lazily, so the first jump may run before
                // the delegate's height is committed and undershoots
                // by ~1 row. Leaving _forceFollow set means subsequent
                // contentHeight / count changes (delegate creation,
                // image-info resolve, etc.) keep chasing the bottom
                // until atBottom flips true (normal pin takes over)
                // or the user starts scrolling (movementStarted clears
                // it).
                function _scrollToEndSoon() {
                    Qt.callLater(function() {
                        if (initialLoad) {
                            // First positioning after a room switch:
                            // prefer landing on the unread divider if
                            // there's one resolved in the loaded
                            // history, otherwise fall through to the
                            // bottom. Either way we forceLayout first so
                            // contentHeight / row indices are real.
                            forceLayout();
                            if (!_jumpToUnreadDivider()) _jumpToEnd();
                            // First successful positioning — reveal the
                            // list. Subsequent contentHeight / count
                            // changes (delegate height correction, new
                            // messages arriving) are handled by the
                            // atBottom path and produce smooth single-
                            // step jumps instead of the multi-bounce
                            // settle the user otherwise sees on room
                            // switch. scrollTimer is still armed as a
                            // fallback in case the first jump was a no-op
                            // (e.g. count was 0).
                            if (count > 0) {
                                initialLoad = false;
                                scrollTimer.stop();
                            }
                            return;
                        }
                        if (followEnd || _forceFollow) {
                            // Force the ListView to commit any pending
                            // delegate heights so contentHeight is the
                            // real post-insert value instead of a
                            // pre-creation snapshot. Without this the
                            // jump consistently lands ~1 row short of
                            // the actual end.
                            forceLayout();
                            _jumpToEnd();
                        }
                    });
                }

                // If the user has genuinely-unread messages in this
                // room, position the first-unread row at the top of
                // the viewport so they can read forward from where
                // they left off.
                //
                // Source of truth is the SERVER's per-room unread
                // count exposed by RoomListModel.unreadCountFor —
                // authoritative, not derived from a local last-read
                // timestamp. The earlier `firstEventIdAfterTs(stored)`
                // approach raced the model-clear at room-switch time:
                // if the user left the channel before all newer
                // messages had loaded, we'd persist a partial-history
                // timestamp that on every subsequent re-entry resolved
                // to the same intermediate event, dragging them up.
                // Server unread counts have no such race — they reset
                // on read-marker and only grow on actual new events.
                function _jumpToUnreadDivider() {
                    // Source of truth is `unreadDividerEventId` —
                    // computed by `_recomputeUnreadDivider` from the
                    // local last-read timestamp persisted as the user
                    // dwells at the bottom of the channel (see
                    // _persistLastReadIfAtBottom below). This avoids
                    // depending on the server's `count_unread` which
                    // can lag behind read-marker writes and lead to
                    // phantom-unread positioning. If the user's
                    // last-read ts equals the newest loaded message,
                    // firstEventIdAfterTs returns "" → no divider →
                    // fall through to scroll-to-end.
                    var mm = messageModelRef;   // never the view's `model`
                    if (!mm) return false;
                    // `restoreIndexForDivider` returns -1 for "scroll to the
                    // end" — an empty anchor, an anchor from another room that
                    // isn't in this model, or row 0 (indistinguishable from
                    // "top of the loaded history", so honouring it would park
                    // the user at the top of a back-paginated page pretending
                    // it's the start of the unread run). See
                    // bsfchat::client::chooseRestoreTarget.
                    var idx = mm.restoreIndexForDivider(unreadDividerEventId);
                    if (idx < 0) return false;
                    positionViewAtIndex(idx, ListView.Beginning);
                    // Deliberate: the user is being placed at genuinely-unread
                    // content, so the pin-to-bottom behaviour must not drag
                    // them off it. This is also why the anchor has to be
                    // correct — a wrong one disables every later scroll-to-end.
                    followEnd = false;
                    atBottom = false;
                    settleTimer.stop();
                    return true;
                }

                Timer {
                    id: scrollTimer
                    interval: 2000
                    onTriggered: {
                        // Final pass after the 2-second initial-load
                        // grace window. Same dispatch as _scrollToEndSoon's
                        // first branch — divider takes priority if one's
                        // pending; otherwise pin to end.
                        if (messageListView.initialLoad) {
                            messageListView.forceLayout();
                            if (!messageListView._jumpToUnreadDivider()) {
                                messageListView._jumpToEnd();
                            }
                        } else if (messageListView.followEnd) {
                            messageListView._jumpToEnd();
                        }
                        messageListView.initialLoad = false;
                    }
                }

                // Date separator helper
                function formatDateSeparator(timestamp) {
                    var date = new Date(timestamp);
                    var today = new Date();
                    var yesterday = new Date();
                    yesterday.setDate(yesterday.getDate() - 1);
                    if (date.toDateString() === today.toDateString()) return "Today";
                    if (date.toDateString() === yesterday.toDateString()) return "Yesterday";
                    return date.toLocaleDateString(Qt.locale(), "MMMM d, yyyy");
                }

                delegate: Column {
                    // Clear of the scroll bar, which overlays the list's right
                    // edge: file cards and wrapped text ran under it. A fixed
                    // reservation, not one tied to the bar's visibility — see
                    // ThemedScrollBar.reservedWidth. On a phone the bar is a
                    // transient non-interactive hairline and the width is
                    // worth more.
                    width: messageListView.width
                           - (Theme.isMobile ? 0 : verticalScrollBar.reservedWidth)
                    spacing: 0
                    // For keyboard navigation (_kbFocusIndex).
                    readonly property alias bubble: rowBubble

                    // "New messages" divider — accent-coloured hairline with
                    // a pill on the right, rendered above the first unread
                    // message in the loaded timeline. Computed once per
                    // channel-enter via `_recomputeUnreadDivider` and
                    // frozen there for the visit, so it doesn't jump as
                    // new messages arrive.
                    Item {
                        width: parent.width
                        height: visible ? 18 : 0
                        // A hairline and a 9px pill reading "NEW". Spelt
                        // out, because "N E W" is what a screen reader
                        // makes of a three-letter all-caps pill, and
                        // because the line itself is where the unread
                        // boundary is — the most useful landmark in the
                        // timeline for someone returning to a channel.
                        Accessible.role: Accessible.StaticText
                        Accessible.name: qsTr("New messages below this point")
                        visible: messageListView.unreadDividerEventId !== ""
                              && messageListView.unreadDividerEventId === model.eventId

                        Rectangle {
                            anchors.verticalCenter: parent.verticalCenter
                            anchors.left: parent.left
                            anchors.right: parent.right
                            height: 1
                            color: Theme.danger
                        }

                        Rectangle {
                            anchors.verticalCenter: parent.verticalCenter
                            anchors.right: parent.right
                            anchors.rightMargin: Theme.sp.s2
                            width: newPill.implicitWidth + Theme.sp.s3 * 2
                            height: 14
                            radius: Theme.r1
                            color: Theme.danger

                            Text {
                                id: newPill
                                anchors.centerIn: parent
                                Accessible.ignored: true
                                text: "NEW"
                                font.family: Theme.fontSans
                                font.pixelSize: 9
                                font.weight: Theme.fontWeight.semibold
                                font.letterSpacing: Theme.trackWidest.xs
                                color: "white"
                            }
                        }
                    }

                    // Date separator — thin `line` rule spanning the full
                    // width, with a widest-tracked small-caps pill floating
                    // on top. Matches the section-header vocabulary used in
                    // ServerSettings / ChannelSettings.
                    Item {
                        width: parent.width
                        height: visible ? 44 : 0
                        visible: model.showDateSeparator

                        Rectangle {
                            anchors.verticalCenter: parent.verticalCenter
                            anchors.left: parent.left
                            anchors.right: parent.right
                            height: 1
                            color: Theme.line
                        }

                        Rectangle {
                            anchors.centerIn: parent
                            width: dateSepText.implicitWidth + Theme.sp.s5 * 2
                            height: 22
                            color: Theme.bg1
                            radius: Theme.r4
                            border.color: Theme.line
                            border.width: 1

                            Text {
                                id: dateSepText
                                anchors.centerIn: parent
                                textFormat: Text.PlainText
                                text: messageListView.formatDateSeparator(model.timestamp).toUpperCase()
                                font.family: Theme.fontSans
                                font.pixelSize: Theme.fontSize.xs
                                font.weight: Theme.fontWeight.semibold
                                font.letterSpacing: Theme.trackWidest.xs
                                color: Theme.fg3
                            }
                        }
                    }

                    MessageBubble {
                        id: rowBubble
                        width: parent.width
                        eventId: model.eventId
                        highlighted: messageListView.highlightedEventId === model.eventId
                        // Keyboard navigation — see _kbKey.
                        Keys.onPressed: (event) => messageListView._kbKey(event, rowBubble, index)
                        onActiveFocusChanged: if (activeFocus) messageListView.kbEventId = model.eventId
                        onKeyboardPopupClosed: messageListView._kbRestoreSoon()
                        sender: model.sender
                        senderDisplayName: model.senderDisplayName
                        senderIsBot: model.senderIsBot === true
                        body: model.body
                        formattedBody: model.formattedBody
                        revealedBody: model.revealedBody || ""
                        previewBody: model.previewBody || ""
                        plainBody: model.plainBody === true
                        timestamp: model.timestamp
                        msgtype: model.msgtype
                        mediaUrl: model.mediaUrl || ""
                        mediaMxc: model.mediaMxc || ""
                        mediaFileName: model.mediaFileName || ""
                        mediaFileSize: model.mediaFileSize || 0
                        mediaWidth: model.mediaWidth || 0
                        mediaHeight: model.mediaHeight || 0
                        isOwnMessage: model.isOwnMessage
                        showSender: model.showSender
                        edited: model.edited || false
                        replyToEventId: model.replyToEventId || ""
                        replyToSender: model.replyToSender || ""
                        replyPreview: model.replyPreview || ""
                        reactions: model.reactions || []
                        deliveryState: model.deliveryState || 0
                        localId: model.localId || ""
                        failureReason: model.failureReason || ""
                        onRetryRequested: (lid) => {
                            if (serverManager.activeServer)
                                serverManager.activeServer.retryLocalEcho(lid);
                        }
                        onDiscardRequested: (lid) => {
                            var s = serverManager.activeServer;
                            if (s && s.messageModel) s.messageModel.discardLocalEcho(lid);
                        }
                        threadRootId: model.threadRootId || ""
                        threadReplyCount: model.threadReplyCount || 0
                        // Row-level mention highlight, so a message naming you is
                        // findable while scrolling — the inline anchor alone is
                        // easy to miss in a busy channel.
                        mentionsMe: (model.mentionsMe || false)
                                    || (model.mentionsRoom || false)
                        onThreadOpenRequested: (rootId) => {
                            threadPanel.openFor(rootId);
                        }
                        onEditHistoryRequested: (eid) => {
                            editHistoryDialog.openFor(eid);
                        }

                        onSenderClicked: (userId, displayName) => {
                            messageProfileCard.userId = userId;
                            messageProfileCard.profileDisplayName = displayName;
                            messageProfileCard.open();
                        }
                        onEditRequested: (targetId, currentBody) => {
                            // A spoiler message's body holds the hidden text
                            // unmarked; editableBody wraps it back in
                            // ||…|| so saving keeps it a spoiler.
                            var es = serverManager.activeServer;
                            var editable = (es && es.messageModel)
                                ? es.messageModel.editableBody(targetId) : "";
                            messageInput.beginEditing(targetId,
                                                      editable !== "" ? editable : currentBody);
                        }
                        onReplyRequested: (targetId, body, senderName) => {
                            // The spoiler-safe text for the reply banner.
                            var rs = serverManager.activeServer;
                            var ep = (rs && rs.messageModel)
                                ? rs.messageModel.eventPreview(targetId) : null;
                            if (ep && ep.body !== undefined) body = ep.body;
                            var preview = body.length > 80 ? body.substring(0, 80) + "\u2026" : body;
                            messageInput.beginReplying(targetId, senderName, preview);
                        }
                        onForwardRequested: (targetId, body, senderName) => {
                            forwardDialog.openFor(targetId, body, senderName);
                        }
                        onJumpToEvent: (targetId) => {
                            messageListView._jumpAttemptsLeft = 10;
                            messageListView.jumpToLoadedEvent(targetId);
                        }
                        // #channel tag clicked inside a message body — switch
                        // the active server to that channel if one matches.
                        onChannelLinkClicked: (name) => {
                            if (serverManager.activeServer)
                                serverManager.activeServer.activateRoomByName(name);
                        }
                        // bsfchat://message/... clicked — ServerManager resolves
                        // the server URL, switches, opens the room, scrolls.
                        onMessageLinkClicked: (link) => {
                            serverManager.openMessageLink(link);
                        }
                        // @mention anchor clicked — show the profile card for
                        // the target user id.
                        onUserLinkClicked: (userId, displayName) => {
                            messageProfileCard.userId = userId;
                            messageProfileCard.profileDisplayName = displayName;
                            messageProfileCard.open();
                        }
                        // Copy-link button — ask the active connection for the
                        // canonical URL and stuff it on the clipboard.
                        onCopyLinkRequested: (targetId) => {
                            if (!serverManager.activeServer) return;
                            var link = serverManager.activeServer.messageLink(targetId);
                            if (link) serverManager.copyToClipboard(link);
                        }
                        // Reaction chip clicked or emoji picker selection —
                        // toggle the current user's reaction for that emoji.
                        onReactionToggled: (targetId, emoji) => {
                            if (!serverManager.activeServer) return;
                            serverManager.activeServer.toggleReaction(targetId, emoji);
                        }
                        // Hover-bar smiley or "Add reaction" — open the ONE
                        // shared picker for this row (see reactPicker below).
                        reactPickerOpen: messageViewRoot.reactPickerEventId !== ""
                                         && messageViewRoot.reactPickerEventId === model.eventId
                        onReactPickerRequested: (targetId) => {
                            messageViewRoot.openReactPickerFor(targetId);
                        }
                        // Inline image left-click — route to the shared
                        // lightbox. Middle-click bypasses this entirely and
                        // downloads-then-opens the local file (in the bubble).
                        onImageOpenRequested: (url, mxc, filename, size) => {
                            imageViewer.openFor(url, mxc, filename, size, model.eventId);
                        }
                        // Context-menu delete → confirm, then redact. The
                        // server enforces MANAGE_MESSAGES / sender-ownership
                        // so a spoofed client at worst gets a 403, but the
                        // confirmation step prevents honest right-click
                        // slips on your own messages.
                        onDeleteRequested: (targetId) => {
                            deleteConfirm.eventId = targetId;
                            deleteConfirm.preview =
                                (model.body || "").substring(0, 140);
                            deleteConfirm.senderName = model.senderDisplayName || "";
                            deleteConfirm.open();
                        }
                    }
                }

            }

            // Viewport-anchored, never reparented into contentItem.
            Item {
                id: timelineOverlay
                anchors.fill: messageListView

                // What each overlay shows is decided in
                // qml/js/TimelineOverlay.js so the rules can be tested
                // (tests/qml/tst_timelineoverlay.qml); this file only
                // draws the answers.
                readonly property bool _hasServer: serverManager.activeServer !== null
                readonly property string _roomId: serverManager.activeServer
                    ? serverManager.activeServer.activeRoomId : ""
                readonly property bool _loadingHistory:
                    serverManager.activeServer
                    && serverManager.activeServer.messageModel
                    ? serverManager.activeServer.messageModel.loadingHistory : false
                readonly property bool _hasMoreHistory:
                    serverManager.activeServer
                    && serverManager.activeServer.messageModel
                    ? serverManager.activeServer.messageModel.hasMoreHistory : false
                readonly property bool _autoFillSpent:
                    serverManager.activeServer
                    && serverManager.activeServer.messageModel
                    ? serverManager.activeServer.messageModel.historyAutoFillSpent : false
                // "Loading" for the empty state includes the gap between two
                // automatic fills: with budget left and nothing on screen,
                // the viewport check is about to ask again, and flashing
                // "Nothing recent to show" for that instant would be a lie.
                // Channels across every category, so "no channel is selected"
                // can be told apart from "there is nothing to select". A
                // category with nothing in it is not a channel, which is why
                // this sums the groups rather than counting them.
                //
                // `undefined` until the first sync has landed, which
                // emptyStateKind reads as "not known" and answers as it always
                // did. An empty room list before then is not an empty server,
                // it is a question nobody has asked yet, and reporting 0 would
                // put "No channels yet" on screen for a round trip on every
                // cold start. Undefined for "no server" too: that case is
                // already answered by "no-server", and a 0 here would be a
                // claim about a server that is not there.
                readonly property var _channelCount: {
                    var s = serverManager.activeServer;
                    if (!s) return undefined;
                    if (!s.initialSyncComplete) return undefined;
                    var groups = s.categorizedRooms || [];
                    var n = 0;
                    for (var i = 0; i < groups.length; i++)
                        n += (groups[i].channels || []).length;
                    return n;
                }
                readonly property string _emptyKind: TimelineOverlay.emptyStateKind(
                    _hasServer, _roomId, messageListView.count,
                    _loadingHistory || (_hasMoreHistory && !_autoFillSpent),
                    _hasMoreHistory, _channelCount)

                // Back-pagination loading indicator at the top of the list.
                // Visible while a /messages request is in flight; stays tiny
                // so it doesn't crowd the conversation.
                Rectangle {
                    id: paginationSpinner
                    anchors.top: parent.top
                    anchors.horizontalCenter: parent.horizontalCenter
                    anchors.topMargin: 6
                    width: 20; height: 20; radius: 10
                    color: Theme.bg3
                    opacity: 0.9
                    visible: TimelineOverlay.spinnerVisible(timelineOverlay._loadingHistory)
                    Text {
                        anchors.centerIn: parent
                        text: "\u21BB"
                        font.pixelSize: 12
                        color: Theme.fg0
                        RotationAnimation on rotation {
                            from: 0; to: 360; duration: 900
                            loops: Animation.Infinite
                            running: paginationSpinner.visible
                        }
                    }
                }

                // "Load older messages" — the way to ask for history once the
                // client has stopped asking on its own (its per-visit page
                // budget is spent, util/HistoryFill.h) in a list too short to
                // scroll to the top. Same slot as the spinner, which is never
                // visible at the same time (the button needs !loading).
                Rectangle {
                    id: loadOlderBtn
                    anchors.top: parent.top
                    anchors.horizontalCenter: parent.horizontalCenter
                    anchors.topMargin: Theme.sp.s3
                    width: loadOlderLabel.implicitWidth + 2 * Theme.sp.s5
                    height: 28
                    radius: 14
                    color: loadOlderMouse.containsMouse ? Theme.accent : Theme.bg1
                    border.color: loadOlderMouse.containsMouse ? Theme.accent : Theme.line
                    border.width: 1
                    visible: TimelineOverlay.loadOlderVisible(
                        timelineOverlay._hasMoreHistory, timelineOverlay._loadingHistory,
                        messageListView.contentHeight > messageListView.height,
                        timelineOverlay._autoFillSpent)

                    Text {
                        id: loadOlderLabel
                        anchors.centerIn: parent
                        // Spoken through the button below.
                        Accessible.ignored: true
                        text: qsTr("Load older messages")
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.sm
                        color: loadOlderMouse.containsMouse ? Theme.onAccent : Theme.fg1
                    }

                    MouseArea {
                        id: loadOlderMouse
                        Accessible.role: Accessible.Button
                        Accessible.name: loadOlderLabel.text
                        Accessible.description: qsTr("Fetches the previous fifty messages in this channel")
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: {
                            var s = serverManager.activeServer;
                            if (!s) return;
                            if (messageListView.count > 0)
                                messageListView._armPaginationAnchor();
                            // A user request: not charged to the automatic
                            // budget, still capped per fill.
                            s.loadOlderMessages(50);
                        }
                    }
                }

                // Scroll-to-bottom button. Desktop: compact bg1/line pill
                // centred above the composer, hover-tints into accent.
                // Mobile: 44×44 accent fab in the bottom-right corner so
                // it sits in the natural reach zone of a one-handed grip.
                Rectangle {
                    id: scrollToBottomBtn
                    // A bare chevron. Without a name it is the unlabelled
                    // control that appears and disappears under your
                    // thumb on a phone.
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Jump to the newest message")
                    Accessible.onPressAction: {
                        messageListView.followEnd = true;
                        messageListView.forceLayout();
                        messageListView._jumpToEnd();
                        messageListView.atBottom = true;
                    }
                    anchors.bottom: parent.bottom
                    anchors.bottomMargin: Theme.sp.s3
                    anchors.right: Theme.isMobile ? parent.right : undefined
                    anchors.rightMargin: Theme.isMobile ? Theme.sp.s5 : 0
                    anchors.horizontalCenter: Theme.isMobile ? undefined : parent.horizontalCenter
                    width: Theme.isMobile ? 44 : 40
                    height: Theme.isMobile ? 44 : 32
                    radius: Theme.isMobile ? 22 : 16
                    color: Theme.isMobile
                        ? (scrollBottomMouse.containsMouse ? Theme.accentDim : Theme.accent)
                        : (scrollBottomMouse.containsMouse ? Theme.accent : Theme.bg1)
                    border.color: Theme.isMobile
                        ? Theme.bg0
                        : (scrollBottomMouse.containsMouse ? Theme.accent : Theme.line)
                    border.width: Theme.isMobile ? 2 : 1
                    visible: TimelineOverlay.chevronVisible(messageListView.atBottom,
                                                            messageListView.count)

                    Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
                    Behavior on border.color { ColorAnimation { duration: Theme.motion.fastMs } }

                    Icon {
                        anchors.centerIn: parent
                        name: "chevron-down"
                        size: Theme.isMobile ? 20 : 16
                        color: Theme.isMobile
                            ? Theme.onAccent
                            : (scrollBottomMouse.containsMouse ? Theme.onAccent : Theme.fg1)
                    }

                    MouseArea {
                        id: scrollBottomMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: {
                            // The most explicit statement of intent there is:
                            // set the intent, not just the sample, so content
                            // that resolves its size a moment later is chased
                            // rather than lost.
                            messageListView.followEnd = true;
                            messageListView.forceLayout();
                            messageListView._jumpToEnd();
                            messageListView.atBottom = true;
                        }
                    }
                }

                // Empty state — iconic hash mark above a quiet prompt line.
                // Separates "no server" (meta problem), "no channel selected"
                // (user action needed), and "no history yet" (channel is new).
                ColumnLayout {
                    anchors.centerIn: parent
                    visible: timelineOverlay._emptyKind !== ""
                    spacing: Theme.sp.s5

                    Rectangle {
                        Layout.alignment: Qt.AlignHCenter
                        width: 64; height: 64
                        radius: 32
                        color: Theme.bg3
                        Icon {
                            anchors.centerIn: parent
                            name: TimelineOverlay.emptyStateIcon(timelineOverlay._emptyKind)
                            size: 28
                            color: Theme.fg3
                        }
                    }

                    Text {
                        Layout.alignment: Qt.AlignHCenter
                        horizontalAlignment: Text.AlignHCenter
                        textFormat: Text.PlainText
                        text: TimelineOverlay.emptyStateTitle(timelineOverlay._emptyKind)
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.xl
                        font.weight: Theme.fontWeight.semibold
                        color: Theme.fg1
                    }

                    Text {
                        Layout.alignment: Qt.AlignHCenter
                        horizontalAlignment: Text.AlignHCenter
                        textFormat: Text.PlainText
                        text: TimelineOverlay.emptyStateBody(timelineOverlay._emptyKind)
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.md
                        color: Theme.fg3
                        wrapMode: Text.WordWrap
                        Layout.maximumWidth: 320
                    }
                }
            }
        }

        // Typing indicator — animated three-dot bounce + status text.
        // Fades in/out with a height transition so the composer doesn't
        // jump when someone starts typing.
        Item {
            id: typingBar
            Layout.fillWidth: true
            Layout.leftMargin: Theme.sp.s7
            Layout.preferredHeight: visible ? 20 : 0
            visible: serverManager.activeServer
                     && serverManager.activeServer.typingDisplay !== ""

            RowLayout {
                anchors.left: parent.left
                anchors.verticalCenter: parent.verticalCenter
                spacing: Theme.sp.s2

                // Three-dot bounce — staggered opacity animation keeps the
                // indicator unambiguous even at low text size.
                Row {
                    spacing: 3
                    Repeater {
                        model: 3
                        delegate: Rectangle {
                            required property int index
                            width: 4; height: 4; radius: 2
                            color: Theme.fg2
                            opacity: 0.3
                            SequentialAnimation on opacity {
                                loops: Animation.Infinite
                                running: typingBar.visible
                                PauseAnimation { duration: index * 140 }
                                NumberAnimation { to: 1.0; duration: 280 }
                                NumberAnimation { to: 0.3; duration: 280 }
                                PauseAnimation { duration: (2 - index) * 140 }
                            }
                        }
                    }
                }

                Text {
                    textFormat: Text.PlainText
                    text: serverManager.activeServer
                          ? serverManager.activeServer.typingDisplay : ""
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.sm
                    font.italic: true
                    color: Theme.fg2
                }
            }

            Behavior on Layout.preferredHeight {
                NumberAnimation { duration: Theme.motion.fastMs
                                  easing.type: Easing.BezierSpline
                                  easing.bezierCurve: Theme.motion.bezier }
            }
        }

        // Message input
        MessageInput {
            id: messageInput
            // Up from an empty composer: into the timeline (U-3).
            onTimelineFocusRequested: messageListView.kbEnterAtNewest()
            Layout.fillWidth: true
            // The composer used to take a TIGHTER gutter than the timeline
            // above it (s3 = 8 against s7 = 16) on the theory that it
            // should have "the full viewport width minus a small gutter".
            // That made its rounded border the outermost thing on the
            // screen, and at 8 pt in — with the keyboard up, so its bottom
            // margin is small — the bottom-right corner of that border
            // falls inside the display's own corner radius and is cut off.
            // The arithmetic is in Theme.mobileGutter. Same number as the
            // timeline and the shell header now; the chat column reads as
            // one column instead of three ragged ones.
            Layout.leftMargin: Theme.isMobile ? Theme.mobileGutter : Theme.sp.s7
            Layout.rightMargin: Theme.isMobile ? Theme.mobileGutter : Theme.sp.s7
            Layout.topMargin: Theme.sp.s3
            // On mobile this is only the gap between the composer and
            // whatever is below it — a small constant. The home
            // indicator / gesture bar and the software keyboard are both
            // the shell's business now (MobileMain's bottomGap shrinks
            // the whole content area), because they are also the thread
            // composer's and the VoiceDock's business and this file
            // cannot see either of them.
            Layout.bottomMargin: Theme.isMobile ? Theme.sp.s3 : Theme.sp.s7
            Layout.minimumHeight: Theme.isMobile ? 56 : 48
            visible: serverManager.activeServer !== null && serverManager.activeServer.activeRoomId !== ""
            roomName: serverManager.activeServer ? serverManager.activeServer.activeRoomName : ""
        }
    }

    // Cross-room/server jump. ServerManager emits scrollToEventRequested on
    // the target connection after switching the room; we listen on whatever
    // the currently-active server is (target is automatically reassigned
    // when activeServer changes).
    Connections {
        target: serverManager.activeServer
        ignoreUnknownSignals: true
        function onScrollToEventRequested(eventId) {
            // Reset the attempt counter for a fresh jump origin.
            messageListView._jumpAttemptsLeft = 10;
            messageListView.jumpToLoadedEvent(eventId);
        }
        // After a back-paginate lands, if there's a pending jump, try
        // again — the target event may now be in the loaded timeline.
        function onOlderMessagesLoaded() {
            if (messageListView._jumpPendingEventId !== "") {
                messageListView.jumpToLoadedEvent(
                    messageListView._jumpPendingEventId);
            }
        }
    }

    // Profile card for clicking on sender names
    UserProfileCard {
        id: messageProfileCard
        parent: Overlay.overlay
    }

    // Modal channel picker for "Forward message". MVP scope is the
    // currently-active server's channels only.
    ForwardDialog {
        id: forwardDialog
        parent: Overlay.overlay
    }

    // Full-window image lightbox. Shared across every bubble in the
    // channel so reopening a new image replaces the current one instead
    // of stacking modals.
    ImageViewer {
        id: imageViewer
    }

    // Pinned-messages popover — anchored below the chat-header "pin"
    // button. Shows the current room's pinned events (computed from
    // ServerConnection's m.room.pinned_events cache). Clicking a row
    // scrolls the timeline to that event via the same code path as
    // reply-jump. Unpin button (admins/mods only) removes it live.
    Popup {
        id: pinnedPopover
        parent: Overlay.overlay
        // 380 overflows a phone; clamp to the viewport with a gutter.
        width: Math.min(380, (parent ? parent.width : 380) - 2 * Theme.sp.s7)
        height: Math.min(420, contentColumn.implicitHeight + 24)
        padding: 0
        modal: false
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside

        function openBelow(anchor) {
            var p = anchor.mapToItem(Overlay.overlay,
                                      anchor.width, anchor.height + 4);
            x = Math.max(8, p.x - width);
            y = p.y;
            open();
        }

        // Mobile has no chat header to hang this off, so it opens as a
        // plain centred sheet from the overflow menu instead. Centred
        // twice: `height` is bound to the content column, which has not
        // been laid out yet on the first open of a room with pins, so the
        // first sum is against a stale height. The callLater runs after
        // that layout pass.
        function openCentred() {
            open();
            _recentre();
            Qt.callLater(_recentre);
        }
        function _recentre() {
            if (!parent) return;
            x = Math.max(8, (parent.width - width) / 2);
            y = Math.max(8, (parent.height - height) / 2);
        }

        // Reactive list of pinned ids, rebuilt when the server signals a
        // pinned-events state change. `_gen` gives the binding a real
        // dependency the QML engine can observe.
        property int _gen: 0
        readonly property var pinnedIds: {
            _gen;
            var s = serverManager.activeServer;
            if (!s || !s.activeRoomId) return [];
            return s.pinnedEventIds(s.activeRoomId);
        }
        Connections {
            target: serverManager.activeServer
            ignoreUnknownSignals: true
            function onRoomPinnedEventsChanged(roomId) { pinnedPopover._gen++; }
        }

        background: Rectangle {
            color: Theme.bg1
            radius: Theme.r2
            border.color: Theme.line
            border.width: 1
        }

        contentItem: ColumnLayout {
            id: contentColumn
            // On the contentItem: a Popup is not an Item (docs/accessibility.md §11).
            Accessible.role: Accessible.Dialog
            Accessible.name: qsTr("Pinned messages")
            spacing: 0

            // Header
            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: 40
                color: Theme.bg2
                radius: Theme.r2
                Text {
                    anchors.left: parent.left
                    anchors.leftMargin: Theme.sp.s4
                    anchors.verticalCenter: parent.verticalCenter
                    text: "PINNED MESSAGES"
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.xs
                    font.weight: Theme.fontWeight.semibold
                    font.letterSpacing: Theme.trackWidest.xs
                    color: Theme.fg3
                }
                Rectangle {
                    anchors.bottom: parent.bottom
                    width: parent.width; height: 1; color: Theme.line
                }
            }

            // Body
            ListView {
                Layout.fillWidth: true
                Layout.preferredHeight: Math.min(320, count * 66 + 2)
                visible: pinnedPopover.pinnedIds.length > 0
                clip: true
                model: pinnedPopover.pinnedIds
                spacing: 0
                boundsBehavior: Flickable.StopAtBounds

                delegate: Rectangle {
                    required property string modelData
                    required property int index
                    width: ListView.view.width
                    height: 66
                    color: pinRowHover.containsMouse || unpinMouse.containsMouse
                           ? Theme.bg2 : "transparent"
                    Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }

                    // Look up the pinned event's preview fields from the
                    // MessageModel. If it isn't loaded we still show a
                    // stub so admins know something is pinned.
                    readonly property var preview: {
                        var s = serverManager.activeServer;
                        if (!s || !s.messageModel) return null;
                        var p = s.messageModel.eventPreview(modelData);
                        return (p && p.sender !== undefined) ? p : null;
                    }

                    // Declared BEFORE the row's contents, so it sits under
                    // them: declared after, it covered the Unpin button and
                    // every click on the "x" jumped to the message instead.
                    MouseArea {
                        id: pinRowHover
                        Accessible.role: Accessible.ListItem
                        Accessible.name: preview && preview.body && preview.body.length > 0
                            ? qsTr("Pinned: %1").arg(preview.body)
                            : qsTr("A pinned message that has not loaded yet")
                        Accessible.description: qsTr("Go to it in the timeline")
                        Accessible.onPressAction: {
                            messageListView.jumpToLoadedEvent(modelData);
                            pinnedPopover.close();
                        }
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: {
                            messageListView.jumpToLoadedEvent(modelData);
                            pinnedPopover.close();
                        }
                    }

                    ColumnLayout {
                        anchors.fill: parent
                        anchors.margins: Theme.sp.s3
                        spacing: 2

                        RowLayout {
                            Layout.fillWidth: true
                            spacing: Theme.sp.s2

                            Text {
                                textFormat: Text.PlainText
                                text: preview ? preview.sender : "Not loaded yet"
                                font.family: Theme.fontSans
                                font.pixelSize: Theme.fontSize.sm
                                font.weight: Theme.fontWeight.semibold
                                color: Theme.fg0
                                elide: Text.ElideRight
                                Layout.fillWidth: true
                            }
                            Text {
                                visible: preview !== null
                                textFormat: Text.PlainText
                                text: {
                                    if (!preview) return "";
                                    var d = new Date(preview.timestamp);
                                    return d.toLocaleString(Qt.locale(), "MMM d, h:mm ap");
                                }
                                font.family: Theme.fontSans
                                font.pixelSize: Theme.fontSize.xs
                                color: Theme.fg3
                            }
                            // Unpin — reveal on hover on desktop, always
                            // shown on mobile, where there is no hover and an
                            // opacity-0 control is simply a missing one: the
                            // pinned-messages popover was the only place to
                            // unpin, so on a phone nothing could be unpinned.
                            Icon {
                                name: "x"
                                size: 12
                                color: unpinMouse.containsMouse
                                    ? Theme.danger : Theme.fg3
                                opacity: (Theme.isMobile || pinRowHover.containsMouse
                                          || unpinMouse.containsMouse)
                                    ? 1.0 : 0.0
                                Behavior on opacity { NumberAnimation { duration: Theme.motion.fastMs } }
                                MouseArea {
                                    id: unpinMouse
                                    // The only route to unpinning
                                    // anything, and on desktop it is an
                                    // opacity-0 glyph until you hover it.
                                    Accessible.role: Accessible.Button
                                    Accessible.name: qsTr("Unpin this message")
                                    Accessible.onPressAction: {
                                        var s = serverManager.activeServer;
                                        if (s) s.togglePinnedEvent(s.activeRoomId, modelData);
                                    }
                                    anchors.fill: parent
                                    // Negative margins grow the hit area past
                                    // the 12 px glyph: to the 44 pt minimum on
                                    // touch, to a comfortable 24 on desktop.
                                    anchors.margins: Theme.isMobile
                                        ? -(Theme.touchTarget - 12) / 2 : -6
                                    hoverEnabled: true
                                    cursorShape: Qt.PointingHandCursor
                                    onClicked: {
                                        var s = serverManager.activeServer;
                                        if (s) s.togglePinnedEvent(s.activeRoomId, modelData);
                                    }
                                }
                            }
                        }
                        Text {
                            textFormat: Text.PlainText
                            text: preview && preview.body && preview.body.length > 0
                                ? preview.body
                                : "(scroll up — this pinned message hasn't loaded yet)"
                            font.family: Theme.fontSans
                            font.pixelSize: Theme.fontSize.sm
                            color: preview ? Theme.fg1 : Theme.fg3
                            font.italic: !preview
                            elide: Text.ElideRight
                            maximumLineCount: 1
                            Layout.fillWidth: true
                        }
                    }

                }
            }

            // Empty state
            Item {
                Layout.fillWidth: true
                Layout.preferredHeight: 120
                visible: pinnedPopover.pinnedIds.length === 0
                ColumnLayout {
                    anchors.centerIn: parent
                    spacing: Theme.sp.s2
                    Icon {
                        name: "pin"
                        size: 20
                        color: Theme.fg3
                        Layout.alignment: Qt.AlignHCenter
                    }
                    Text {
                        text: "No pinned messages"
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.sm
                        color: Theme.fg2
                        Layout.alignment: Qt.AlignHCenter
                    }
                    Text {
                        text: "Right-click a message → Pin"
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.xs
                        color: Theme.fg3
                        Layout.alignment: Qt.AlignHCenter
                    }
                }
            }
        }
    }

    // The reaction picker every timeline row shares. Each MessageBubble used
    // to build its own EmojiPicker — a Popup holding a GridView over the
    // whole emoji table, a category bar and a JS filter — the moment the row
    // was created, so switching to a channel built thirty-odd of them for
    // the one a user might open. Now there is one, created the first time it
    // is asked for, and the row it was opened for is remembered here.
    //
    // Parented and centred on the window overlay exactly as each row's own
    // picker was, modal as it was, and the pick goes through the same
    // toggleReaction call the row's reactionToggled handler makes.
    property string reactPickerEventId: ""
    property var _reactPicker: null
    function openReactPickerFor(eventId) {
        if (!eventId) return;
        if (!_reactPicker) _reactPicker = reactPickerComponent.createObject(messageViewRoot);
        if (!_reactPicker) return;
        reactPickerEventId = eventId;
        _reactPicker.open();
    }
    Component {
        id: reactPickerComponent
        EmojiPicker {
            id: sharedReactPicker
            parent: Overlay.overlay
            anchors.centerIn: Overlay.overlay
            modal: true
            onEmojiSelected: function(emoji) {
                var target = messageViewRoot.reactPickerEventId;
                // Add, never toggle: the chip under the message is the toggle.
                if (target && serverManager.activeServer)
                    serverManager.activeServer.addReaction(target, emoji);
                sharedReactPicker.close();
            }
            onClosed: {
                messageViewRoot.reactPickerEventId = "";
                messageListView._kbRestoreSoon();
            }
        }
    }

    // Confirm popup for message deletion. Fields are populated by the
    // MessageBubble's onDeleteRequested so the modal shows a preview of
    // exactly what's about to be redacted — easy to bail on a misclick.
    Popup {
        id: deleteConfirm
        // Focus lands on Cancel, not on Delete. §9 says the primary
        // action, but the primary action here is irreversible and
        // destructive, and an initial focus that deletes a message on a
        // space-bar press is a trap, not an affordance.
        onOpened: cancelDeleteBtn.forceActiveFocus()
        onClosed: messageListView._kbRestoreSoon()
        parent: Overlay.overlay
        anchors.centerIn: Overlay.overlay
        // Fits a phone: the margin ForwardDialog keeps.
        width: Math.min(420, (parent ? parent.width : 420) - 32)
        modal: true
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        padding: Theme.sp.s7

        property string eventId: ""
        property string preview: ""
        property string senderName: ""

        background: Rectangle {
            color: Theme.bg1
            radius: Theme.r3
            border.color: Theme.line
            border.width: 1
        }

        contentItem: ColumnLayout {
            // On the contentItem: a Popup is not an Item (docs/accessibility.md §11).
            Accessible.role: Accessible.Dialog
            Accessible.name: qsTr("Delete this message?")
            spacing: Theme.sp.s4

            RowLayout {
                Layout.fillWidth: true
                spacing: Theme.sp.s3
                Rectangle {
                    Layout.preferredWidth: 32
                    Layout.preferredHeight: 32
                    radius: Theme.r2
                    color: Qt.rgba(Theme.danger.r, Theme.danger.g,
                                   Theme.danger.b, 0.15)
                    Icon {
                        anchors.centerIn: parent
                        name: "x"
                        size: 16
                        color: Theme.danger
                    }
                }
                Text {
                    Layout.fillWidth: true
                    text: "Delete message?"
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.xl
                    font.weight: Theme.fontWeight.semibold
                    font.letterSpacing: Theme.trackTight.xl
                    color: Theme.fg0
                }
            }

            // Preview — shows what's about to disappear. Capped to 140
            // chars at the emit site so the dialog doesn't balloon on a
            // long message.
            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: previewCol.implicitHeight + Theme.sp.s4 * 2
                color: Theme.bg2
                radius: Theme.r2
                border.color: Theme.line
                border.width: 1
                visible: deleteConfirm.preview.length > 0
                ColumnLayout {
                    id: previewCol
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    anchors.leftMargin: Theme.sp.s4
                    anchors.rightMargin: Theme.sp.s4
                    spacing: 2
                    Text {
                        visible: deleteConfirm.senderName.length > 0
                        textFormat: Text.PlainText
                        text: deleteConfirm.senderName
                        color: Theme.accent
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.xs
                        font.weight: Theme.fontWeight.semibold
                    }
                    Text {
                        Layout.fillWidth: true
                        textFormat: Text.PlainText
                        text: deleteConfirm.preview
                        color: Theme.fg1
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.sm
                        wrapMode: Text.Wrap
                        elide: Text.ElideRight
                        maximumLineCount: 3
                    }
                }
            }

            Text {
                Layout.fillWidth: true
                text: "This can't be undone. The message will be removed for everyone in the channel."
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.sm
                color: Theme.fg2
                wrapMode: Text.WordWrap
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: Theme.sp.s3
                spacing: Theme.sp.s3
                Item { Layout.fillWidth: true }

                Button {
                    id: cancelDeleteBtn
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Cancel")
                    Accessible.description: qsTr("Leaves the message where it is")
                    Accessible.onPressAction: cancelDeleteBtn.clicked()
                    contentItem: Text {
                        text: "Cancel"
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.md
                        font.weight: Theme.fontWeight.medium
                        color: Theme.fg1
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                    }
                    background: Rectangle {
                        color: cancelDeleteBtn.hovered ? Theme.bg3 : "transparent"
                        border.color: Theme.line
                        border.width: 1
                        radius: Theme.r2
                        implicitWidth: 100
                        implicitHeight: 36
                        Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
                    }
                    onClicked: deleteConfirm.close()
                }
                Button {
                    id: confirmDeleteBtn
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Delete")
                    // The consequence, in full, because this is the last
                    // step before it happens and a screen-reader user has
                    // not read the paragraph above unless they went
                    // looking for it.
                    Accessible.description: qsTr("Deletes this message for everyone in the channel. This cannot be undone.")
                    Accessible.onPressAction: confirmDeleteBtn.clicked()
                    contentItem: Text {
                        text: "Delete"
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.md
                        font.weight: Theme.fontWeight.semibold
                        color: Theme.onAccent
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                    }
                    background: Rectangle {
                        color: confirmDeleteBtn.hovered
                            ? Qt.lighter(Theme.danger, 1.1) : Theme.danger
                        radius: Theme.r2
                        implicitWidth: 120
                        implicitHeight: 36
                        Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
                    }
                    onClicked: {
                        if (!serverManager.activeServer
                            || deleteConfirm.eventId === "") {
                            deleteConfirm.close();
                            return;
                        }
                        serverManager.activeServer.redactEvent(
                            serverManager.activeServer.activeRoomId,
                            deleteConfirm.eventId);
                        deleteConfirm.close();
                    }
                }
            }
        }
    }

    // Edit history viewer — chronological list of all known
    // revisions of the message. In-memory only for now.
    Popup {
        id: editHistoryDialog
        parent: Overlay.overlay
        anchors.centerIn: Overlay.overlay
        width: Math.min(480, (parent ? parent.width : 480) - 32)
        height: Math.min(parent ? parent.height * 0.7 : 480, 560)
        modal: true
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside

        property var entries: []
        function openFor(eid) {
            var s = serverManager.activeServer;
            if (!s || !s.messageModel) return;
            entries = s.messageModel.editHistory(eid);
            open();
        }
        background: Rectangle {
            color: Theme.bg1
            radius: Theme.r3
            border.color: Theme.line
            border.width: 1
        }
        contentItem: ColumnLayout {
            spacing: Theme.sp.s3
            Text {
                text: "EDIT HISTORY"
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.xs
                font.weight: Theme.fontWeight.semibold
                font.letterSpacing: Theme.trackWidest.xs
                color: Theme.fg3
            }
            ListView {
                Layout.fillWidth: true
                Layout.fillHeight: true
                clip: true
                spacing: Theme.sp.s3
                ScrollBar.vertical: ThemedScrollBar {}
                model: editHistoryDialog.entries
                delegate: Rectangle {
                    required property var modelData
                    required property int index
                    width: ListView.view.width
                    readonly property bool current: modelData.isCurrent === true
                    readonly property bool original: index === 0
                    height: col.implicitHeight + Theme.sp.s4 * 2
                    radius: Theme.r2
                    color: current ? Qt.rgba(Theme.accent.r, Theme.accent.g,
                                             Theme.accent.b, 0.08)
                                   : Theme.bg2
                    border.color: current ? Theme.accent : Theme.line
                    border.width: 1
                    ColumnLayout {
                        id: col
                        anchors.fill: parent
                        anchors.margins: Theme.sp.s4
                        spacing: 4
                        RowLayout {
                            Text {
                                textFormat: Text.PlainText
                                text: {
                                    if (original) return "Original";
                                    if (current) return "Current";
                                    return "Revision " + index;
                                }
                                font.family: Theme.fontSans
                                font.pixelSize: Theme.fontSize.xs
                                font.weight: Theme.fontWeight.semibold
                                font.letterSpacing: Theme.trackWidest.xs
                                color: current ? Theme.accent : Theme.fg3
                                Layout.fillWidth: true
                            }
                            Text {
                                textFormat: Text.PlainText
                                text: {
                                    var d = new Date(modelData.timestamp);
                                    return d.toLocaleString(Qt.locale(),
                                        "MMM d, h:mm:ss ap");
                                }
                                font.family: Theme.fontSans
                                font.pixelSize: Theme.fontSize.xs
                                color: Theme.fg3
                            }
                        }
                        Text {
                            textFormat: Text.PlainText
                            text: modelData.body
                            font.family: Theme.fontSans
                            font.pixelSize: Theme.fontSize.base
                            color: Theme.fg0
                            wrapMode: Text.Wrap
                            Layout.fillWidth: true
                        }
                    }
                }
            }
        }
    }

    // Threading side-drawer. Overlays the right portion of the chat
    // area; hidden until a thread is explicitly opened. Closes on
    // backdrop click or the X in its header.
    ThreadPanel {
        id: threadPanel
        anchors.fill: parent
        z: 50
        // Mention anchors inside thread replies reuse the timeline's
        // profile card rather than the drawer growing its own.
        onUserLinkClicked: (userId, displayName) => {
            messageProfileCard.userId = userId;
            messageProfileCard.profileDisplayName = displayName;
            messageProfileCard.open();
        }
        // Row actions in the drawer reuse the timeline's picker and confirm.
        onReactRequested: (eventId) => messageViewRoot.openReactPickerFor(eventId)
        onDeleteRequested: (eventId, body, senderName) => {
            deleteConfirm.eventId = eventId;
            deleteConfirm.preview = (body || "").substring(0, 140);
            deleteConfirm.senderName = senderName || "";
            deleteConfirm.open();
        }
    }
}
