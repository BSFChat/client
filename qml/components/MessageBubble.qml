import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window
import BSFChat
import "../js/PlaybackMath.js" as PlaybackMath
import "../js/LinkExtract.js" as LinkExtract

Item {
    id: bubble

    // A message still on its way to the server reads as slightly faded, and
    // one that did not make it says so. Deliberately understated: the common
    // case is a sub-second Sending state that the eye should barely catch,
    // and a permanent badge on every message you send would be noise.
    opacity: deliveryState === 1 ? 0.55 : 1.0
    Behavior on opacity { NumberAnimation { duration: 120 } }

    property string eventId
    property string sender
    property string senderDisplayName
    // True when this message's sender is a bot account. Set from the model's
    // senderIsBot role, which MessageModel stamps onto the row from the
    // sender's membership at append time — exactly as it stamps the sender's
    // display name. A bubble that asked the connection per row would turn one
    // fact about an account into a lookup per rendered message.
    property bool senderIsBot: false
    property string body
    property string formattedBody
    // formattedBody with spoilers shown; swapped in once the user clicks a
    // hidden spoiler (model role revealedBody). Per row, not persisted.
    property string revealedBody: ""
    property bool spoilersRevealed: false
    // The body as plain text with any spoiler replaced by "[spoiler]" (model
    // role previewBody). The plain `body` of a spoiler message carries the
    // hidden text in the clear, so the spoken sentence and link unfurling
    // read this instead. Falls back to `body` when unset.
    property string previewBody: ""
    readonly property string _safeBody: previewBody !== "" ? previewBody : body
    // The model's plainBody role: formattedBody is nothing but the escaped
    // body (no markdown, links, mentions or sender formatting), so the body
    // can be shown as plain text without changing a pixel of meaning.
    property bool plainBody: false
    property real timestamp
    property string msgtype: "m.text"
    property string mediaUrl: ""
    // The mxc:// URI behind mediaUrl. Media URLs now carry a short-lived signed
    // ticket rather than the session token, so the URL is not a stable handle —
    // it expires, and it is not what the "open this file" path should be given.
    // Everything that leaves the app works from the mxc instead.
    property string mediaMxc: ""
    property string mediaFileName: ""
    property real mediaFileSize: 0
    // Intrinsic media dimensions from the m.image / m.video event's
    // info block. Used to reserve the right-shaped row box at
    // create time so the bubble's height doesn't change when the
    // image / video bytes finish downloading. 0 = unknown (older
    // server, missing field) — fall back to a 4:3 default.
    property int mediaWidth: 0
    property int mediaHeight: 0
    property bool isOwnMessage
    property bool showSender
    property bool edited: false
    // True while this bubble is the target of a reply-jump or message-link
    // navigation. MessageView sets it for ~1.5s so the user gets a visible
    // "here it is" pulse after the ListView centers on this row.
    property bool highlighted: false
    // True when this message names the local user (m.mentions.user_ids) or
    // broadcasts to the channel (m.mentions.room). Drives a persistent row
    // tint + left bar — distinct from `highlighted`, which is a transient
    // navigation pulse.
    property bool mentionsMe: false
    // Reply metadata — populated from the MessageModel when this message
    // carries an m.in_reply_to relation. Empty replyToEventId means not a reply.
    property string replyToEventId: ""
    property string replyToSender: ""
    property string replyPreview: ""
    // Aggregated reactions for this message. Each entry is
    // {emoji, count, reacted, eventIds}. Bound from model.reactions.
    property var reactions: []
    // 0 = confirmed (the server has it), 1 = sending, 2 = failed.
    // Mirrors MessageModel::DeliveryState. Only ever non-zero for a message
    // this client sent in this session — everything that arrived over /sync
    // is on the server by definition.
    property int deliveryState: 0
    // Transaction id of a row this client sent; the handle for Retry/Discard.
    property string localId: ""
    // Why a failed send was refused; shown beside "Not sent".
    property string failureReason: ""
    signal retryRequested(string localId)
    signal discardRequested(string localId)
    // Edit is offered only on prose this client sent and the server has.
    // A media row's body is its file name, and an m.replace carries no
    // url/info, so "editing" an image used to replace it with text (the
    // server folds m.new_content in as the event's content). No caption
    // editing either: nothing in this client renders a media caption.
    readonly property bool canEdit: isOwnMessage && deliveryState === 0
        && eventId !== ""
        && (msgtype === "m.text" || msgtype === "m.notice" || msgtype === "m.emote")

    signal senderClicked(string userId, string displayName)
    // Emitted when the user clicks a reaction chip (toggle) or picks an
    // emoji from the popup. MessageView forwards to ServerConnection.
    signal reactionToggled(string eventId, string emoji)
    signal editRequested(string eventId, string currentBody)
    // Reply action on the hover bar. Payload mirrors what MessageInput
    // needs to populate its "Replying to…" banner.
    signal replyRequested(string eventId, string body, string senderDisplayName)
    // Forward action on the hover bar. MessageView opens the picker.
    signal forwardRequested(string eventId, string body, string senderDisplayName)
    // Clicking the reply preamble asks the view to scroll to the target.
    signal jumpToEvent(string eventId)
    // Copy-link button on the hover bar. MessageView builds the link
    // (via ServerConnection.messageLink) and stuffs it into the clipboard.
    signal copyLinkRequested(string eventId)
    // Clicking a `#channel` link in the rendered message body. MessageView
    // resolves the name to a roomId on the active server and switches.
    signal channelLinkClicked(string name)
    // Clicking a `bsfchat://message/...` link — originates from forwarded
    // message preambles or copy-pasted links. MessageView delegates to
    // ServerManager.openMessageLink.
    signal messageLinkClicked(string link)
    // Clicking a `bsfchat://user/<userId>` link — inline @mention anchor.
    // MessageView opens the profile card for that user.
    signal userLinkClicked(string userId, string displayName)
    // Left-click on an inline image asks MessageView to open the
    // in-app ImageViewer (zoomable / pannable lightbox). Middle-click
    // bypasses this and opens in the OS browser instead.
    signal imageOpenRequested(string url, string mxc, string filename, real size)
    // Right-click context-menu action: redact (delete) the message.
    // Allowed for the sender or anyone with MANAGE_MESSAGES.
    signal deleteRequested(string eventId)
    signal editHistoryRequested(string eventId)
    // User chose "Reply in Thread" — MessageView opens the ThreadPanel
    // anchored on this event. If the message is already part of a
    // thread (threadRootId set), we open the thread, not a new one.
    signal threadOpenRequested(string rootEventId)

    // Whether the SENDER of this message is on our block list.
    //
    // Reading `blockedUsersModel.users` is what makes this a live binding:
    // isUserBlocked() is a plain invokable and cannot notify on its own, so a
    // binding that only called it would evaluate once and then show "Block"
    // forever on a user who had just been blocked. The list property changes
    // identity on every rebuild, which is the dependency this needs.
    readonly property bool senderBlocked: {
        var s = serverManager.activeServer;
        if (!s) return false;
        var subscribe = s.blockedUsersModel.users;
        return s.isUserBlocked(bubble.sender);
    }
    readonly property bool senderIsSelf: serverManager.activeServer
        && bubble.sender === serverManager.activeServer.userId

    // Threading fields — mirrored from the model.
    property string threadRootId: ""
    property int threadReplyCount: 0

    // ── Accessibility ────────────────────────────────────────────────
    //
    // A bubble is a dozen Text elements: an avatar initial, a sender
    // name, a timestamp, a reply preamble in two parts, a body that the
    // markdown renderer may have cut into styled spans, a filename, a
    // size, and a chip per reaction. Qt gives every one of them a default
    // StaticText interface, so left alone a screen reader reads a message
    // in twelve swipes and it sounds like a stack trace.
    //
    // So: THE BUBBLE IS THE NODE. Every Text that contributes to the
    // sentence below carries Accessible.ignored, and the sentence is
    // assembled here, once, in one place. The bubble's interactive
    // children — hover actions, reaction chips, the file card, the
    // sender — are NOT ignored: they stay separately reachable, because
    // they are separately actionable. docs/accessibility.md §7.

    // What was sent, as a clause with the sender in it. Reads from
    // `body`, never `formattedBody`: the latter is HTML, and a screen
    // reader handed "<span style=…>" reads the markup out.
    readonly property string _spokenSaid: {
        var who = bubble.senderDisplayName;
        var cap = bubble._safeBody;
        switch (bubble.msgtype) {
        case "m.image":
            return bubble.mediaFileName !== ""
                ? qsTr("%1 sent an image: %2").arg(who).arg(bubble.mediaFileName)
                : qsTr("%1 sent an image").arg(who);
        case "m.video":
            return bubble.mediaFileName !== ""
                ? qsTr("%1 sent a video: %2").arg(who).arg(bubble.mediaFileName)
                : qsTr("%1 sent a video").arg(who);
        case "m.audio":
            return bubble.mediaFileName !== ""
                ? qsTr("%1 sent an audio clip: %2").arg(who).arg(bubble.mediaFileName)
                : qsTr("%1 sent an audio clip").arg(who);
        case "m.file":
            return bubble.mediaFileName !== ""
                ? qsTr("%1 sent a file: %2").arg(who).arg(bubble.mediaFileName)
                : qsTr("%1 sent a file").arg(who);
        // "/me waves" renders as "* josh waves" on screen; spoken, the
        // asterisk is noise and the third person is the whole point.
        case "m.emote":
            return qsTr("%1 %2").arg(who).arg(cap);
        }
        return qsTr("%1: %2").arg(who).arg(cap);
    }

    // Spoken timestamp. Same today/yesterday/absolute shape the visible
    // one uses, but through Locale formats rather than a hard-coded
    // "MM/dd/yyyy", because a screen reader says a date better than it
    // says a slash-separated number.
    readonly property string _spokenTime: {
        var d = new Date(bubble.timestamp);
        var t = d.toLocaleTimeString(Qt.locale(), Locale.ShortFormat);
        var today = new Date();
        var yesterday = new Date();
        yesterday.setDate(yesterday.getDate() - 1);
        if (d.toDateString() === today.toDateString())
            return qsTr("Today at %1").arg(t);
        if (d.toDateString() === yesterday.toDateString())
            return qsTr("Yesterday at %1").arg(t);
        return qsTr("%1 at %2")
                 .arg(d.toLocaleDateString(Qt.locale(), Locale.LongFormat)).arg(t);
    }

    // Order: what makes this message worth stopping on, then who said
    // what, then when, then the rest. "Mentions you" leads deliberately —
    // it is the one fact that decides whether to keep listening, and
    // putting it after a timestamp buries it. Everything else follows
    // docs/accessibility.md §7: body before time, state suffixes last.
    // A ListItem of the "Message timeline" List: since U-3 a message is a
    // keyboard focus stop (MessageView._kbKey), and focusable/focused are
    // what let a screen reader follow that focus onto it.
    Accessible.role: Accessible.ListItem
    Accessible.focusable: true
    Accessible.focused: bubble.activeFocus
    Accessible.description: bubble.activeFocus && !Theme.isMobile
        ? (bubble.canEdit
           ? qsTr("Return for actions. R to reply, E to edit, Delete to delete, plus to react. Escape returns to the composer.")
           : (bubble.canDelete
              ? qsTr("Return for actions. R to reply, Delete to delete, plus to react. Escape returns to the composer.")
              : qsTr("Return for actions. R to reply, plus to react. Escape returns to the composer.")))
        : ""
    Accessible.name: {
        var s = [];
        if (bubble.mentionsMe) s.push(qsTr("Mentions you"));
        if (bubble.replyToEventId !== "")
            s.push(qsTr("Replying to %1: %2")
                     .arg(bubble.replyToSender !== "" ? bubble.replyToSender
                                                      : qsTr("an unknown sender"))
                     .arg(bubble.replyPreview !== "" ? bubble.replyPreview
                                                     : qsTr("message unavailable")));
        if (bubble.senderIsBot)
            s.push(qsTr("From a bot account"));
        s.push(bubble._spokenSaid);
        s.push(bubble._spokenTime);
        if (bubble.edited) s.push(qsTr("Edited"));
        if (bubble.deliveryState === 1) s.push(qsTr("Sending"));
        else if (bubble.deliveryState === 2) s.push(qsTr("Not sent"));
        var rc = (bubble.reactions && bubble.reactions.length) ? bubble.reactions.length : 0;
        if (rc > 0) s.push(qsTr("%n reaction(s)", "", rc));
        if (bubble.threadReplyCount > 0)
            s.push(qsTr("%n reply(s) in thread", "", bubble.threadReplyCount));
        return s.join(qsTr(". "));
    }

    // URLs to unfurl — extracted once per body change. Capped at 2 so
    // a spam-linked message doesn't explode into preview cards.
    readonly property var _previewUrls: {
        // Only unfurl plain-text messages. Attachments (image/file/
        // video) already carry their own preview chrome; a URL buried
        // in an image caption isn't worth fetching.
        if (bubble.msgtype !== "m.text") return [];
        // Balanced parentheses stay in the URL (wiki links), prose
        // punctuation at the end does not — see js/LinkExtract.js.
        return LinkExtract.previewUrls(bubble._safeBody, 2);
    }

    implicitHeight: contentLayout.implicitHeight + (showSender ? Theme.sp.s7 : 2)

    // HoverHandler tracks hover across the whole bubble regardless of
    // child event consumption — the MouseArea below goes false the moment
    // the cursor lands on the TextEdit (which grabs mouse events for
    // selectByMouse). Using `bubbleHovered` as the single source of truth
    // for hover-sensitive UI keeps the action bar stable.
    HoverHandler {
        id: bubbleHoverHandler
    }
    readonly property bool bubbleHovered: bubbleHoverHandler.hovered

    // Keyboard focus ring (U-3). Drawn over the row rather than tinting it,
    // so it reads the same on a highlighted, mentioned or hovered message.
    Rectangle {
        anchors.fill: parent
        z: 100
        visible: bubble.activeFocus
        color: "transparent"
        border.color: Theme.accent
        border.width: 2
        radius: Theme.r2
        Accessible.ignored: true
    }

    // Right-click anywhere on the bubble pops the context menu. Using a
    // TapHandler instead of a MouseArea so it cooperates with the
    // TextEdit body's selectByMouse — children still handle their own
    // left-drag text selection, and we only grab the right button here.
    // Desktop-only: on Android Qt synthesises a right-click from any
    // touch that lingers past the long-press threshold, which was
    // firing this handler on a simple video tap before the video's
    // own MouseArea got the release. Mobile uses onLongPressed below.
    TapHandler {
        enabled: !Theme.isMobile
        acceptedButtons: Qt.RightButton
        // popup() with no args uses the OS cursor position, which is
        // what we want for a right-click context menu. popup(pos)
        // expects coords in the Menu's parent item's frame, and mixing
        // that with scene-root coords from a TapHandler eventPoint put
        // the menu half a screen away from the actual click.
        onTapped: bubble.openContextMenu()
    }

    // Mobile long-press → context menu. Separate handler so it only
    // runs on iOS/Android — on desktop we don't want Qt's built-in
    // touch-to-right-click synthesis (which fires an extra context
    // menu half a second after any slow click).
    TapHandler {
        enabled: Theme.isMobile
        acceptedButtons: Qt.LeftButton
        // Default threshold is ~500ms on Android, which matches
        // platform long-press feel.
        onLongPressed: {
            if (typeof haptics !== "undefined") haptics.longPress();
            bubble.openContextMenu();
        }
    }

    // Swipe-right-to-reply on mobile. Uses a DragHandler rather than
    // a MouseArea so nested click-targets (links, attached images,
    // video cards) still receive their own taps — PointerHandlers
    // cooperate with each other via exclusive grabs rather than
    // eating all input like a top-level MouseArea would. The handler
    // only acts on horizontal motion so vertical scrolling still
    // drives MessageView's Flickable.
    DragHandler {
        id: swipeReplyDrag
        enabled: Theme.isMobile
        target: null
        xAxis.enabled: true
        yAxis.enabled: false
        // Small activation threshold so light taps don't trigger.
        // Qt handles this via the QPointingDevice::MouseEmulation grab.
        property real dragX: 0
        onActiveTranslationChanged: {
            if (active) {
                // Only rightward, capped so the bubble doesn't slide
                // off the right edge of the screen.
                dragX = Math.max(0, Math.min(activeTranslation.x, 120));
            }
        }
        onActiveChanged: {
            if (!active) {
                if (dragX > 80) {
                    if (typeof haptics !== "undefined") haptics.longPress();
                    bubble.replyRequested(bubble.eventId, bubble.body,
                        bubble.senderDisplayName);
                }
                snapBack.from = dragX;
                snapBack.start();
            }
        }
    }
    NumberAnimation {
        id: snapBack
        target: swipeReplyDrag
        property: "dragX"
        to: 0
        duration: Theme.motion.fastMs
        easing.type: Easing.OutCubic
    }
    // Reply hint peeks in from the left edge as the bubble drags.
    Icon {
        visible: Theme.isMobile && swipeReplyDrag.dragX > 4
        anchors.left: parent.left
        anchors.verticalCenter: parent.verticalCenter
        anchors.leftMargin: Theme.sp.s4
        name: "reply"
        size: 22
        color: Theme.accent
        opacity: Math.min(1.0, swipeReplyDrag.dragX / 80)
    }
    transform: Translate { x: swipeReplyDrag.dragX }

    // True when we can show the "Delete" menu item. Either we sent the
    // message, or we have MANAGE_MESSAGES in the active room.
    // permissionsGeneration is the NOTIFY the invokable lacks (U-7).
    //
    // Never for a message the server has not given an id yet: a redaction
    // needs one, and the menu item did nothing. A failed one is discarded
    // instead (see the context menu).
    readonly property bool canDelete: eventId !== "" && (isOwnMessage
        || (serverManager.activeServer
            && serverManager.activeServer.permissionsGeneration >= 0
            && serverManager.activeServer.canManageMessages(
                   serverManager.activeServer.activeRoomId)))

    // ── Popups are built on first use, not per row ───────────────────
    //
    // Both menus, the reaction picker and the mobile text-selection sheet
    // used to be declared inline, so EVERY row built them the moment it was
    // created: two Menus of ~20 items, a second TextEdit, and an EmojiPicker
    // (a GridView over the whole emoji table) — for 30-40 rows on every
    // channel switch, for popups nobody opens on almost any of them. That
    // was the single biggest cost of switching channels.
    //
    // Now each is a Component, instantiated by createObject(bubble) the
    // first time it is asked for and kept for the life of the row. Parenting
    // to the bubble keeps everything the inline declaration gave: the Popup
    // resolves its parent item from its QObject parent, so popup() with no
    // arguments still opens at the cursor, the row's destruction still takes
    // the popup with it, and every `bubble.*` binding inside is unchanged.
    // The reaction picker goes further — there is ONE, in MessageView, and
    // the row only asks for it (reactPickerRequested).
    property var _contextMenu: null
    property var _userContextMenu: null
    property var _textSelectionSheet: null

    function openContextMenu() {
        if (!_contextMenu) _contextMenu = contextMenuComponent.createObject(bubble);
        if (_contextMenu) _contextMenu.popup();
    }
    // Keyboard (Return / Menu / Shift+F10 on a focused message): at the
    // message rather than at wherever the mouse pointer happens to be, and
    // tells MessageView when it closes so focus can come back here.
    signal keyboardPopupClosed()
    property bool _kbMenu: false
    function openContextMenuFromKeyboard() {
        if (!_contextMenu) _contextMenu = contextMenuComponent.createObject(bubble);
        if (!_contextMenu) return;
        _kbMenu = true;
        _contextMenu.popup(bubble, Theme.sp.s7, Math.min(bubble.height, Theme.sp.s5));
    }
    function openUserContextMenu() {
        if (!_userContextMenu)
            _userContextMenu = userContextMenuComponent.createObject(bubble);
        if (_userContextMenu) _userContextMenu.popup();
    }
    function openTextSelectionSheet() {
        if (!_textSelectionSheet)
            _textSelectionSheet = textSelectionSheetComponent.createObject(bubble);
        if (_textSelectionSheet) _textSelectionSheet.open();
    }

    component CtxItem: MenuItem {
        id: ci
        // Annotated once here rather than at each of the ~a dozen
        // call sites: the item's own `text` is the label a sighted
        // user reads, so it is exactly the right accessible name,
        // and the keyboard shortcut goes in the description where a
        // screen reader offers it without interrupting the label.
        Accessible.role: Accessible.MenuItem
        Accessible.name: ci.text
        Accessible.description: ci.shortcut
        Accessible.onPressAction: if (ci.enabled) ci.triggered()
        // Collapse vertical footprint when hidden. Qt Controls Menu
        // doesn't always skip invisible MenuItems in its layout, so
        // an `Edit` item on someone else's message would leave a
        // blank 34px slot in the popup. Gating implicitHeight on
        // visibility is the canonical way to fold it cleanly.
        implicitHeight: visible ? 34 : 0
        height: implicitHeight
        property string iconName: ""
        property color labelColor: Theme.fg0
        property string shortcut: ""
        contentItem: RowLayout {
            spacing: Theme.sp.s3
            Icon {
                name: ci.iconName
                size: 14
                color: !ci.enabled ? Theme.fg3
                     : ci.hovered ? ci.labelColor : Theme.fg2
                Layout.leftMargin: Theme.sp.s3
            }
            Text {
                textFormat: Text.PlainText
                text: ci.text
                Accessible.ignored: true
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.md
                color: !ci.enabled ? Theme.fg3 : ci.labelColor
                Layout.fillWidth: true
                verticalAlignment: Text.AlignVCenter
            }
            Text {
                textFormat: Text.PlainText
                text: ci.shortcut
                Accessible.ignored: true
                visible: ci.shortcut.length > 0
                font.family: Theme.fontMono
                font.pixelSize: Theme.fontSize.xs
                color: Theme.fg3
                Layout.rightMargin: Theme.sp.s3
            }
        }
        background: Rectangle {
            color: ci.hovered && ci.enabled ? Theme.bg2 : "transparent"
            radius: Theme.r1
            Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
        }
    }

    // Right-click context menu. Created on the bubble (see above) so the
    // position popup() picks is in the bubble's frame and works regardless
    // of where in the bubble the user clicked.
    Component {
        id: contextMenuComponent
    Menu {
        id: contextMenu
        onClosed: {
            if (!bubble._kbMenu) return;
            bubble._kbMenu = false;
            bubble.keyboardPopupClosed();
        }

        background: Rectangle {
            color: Theme.bg1
            radius: Theme.r2
            border.color: Theme.line
            border.width: 1
            implicitWidth: 200
        }

        // Reply, forward, thread, react, link, pin, report and delete all
        // name the message by its event id, so none of them can act on a
        // local echo that has not been sent: they are hidden until it is.
        CtxItem {
            text: qsTr("Reply")
            iconName: "reply"
            shortcut: Theme.isMobile ? "" : "R"
            visible: bubble.eventId !== ""
            onTriggered: bubble.replyRequested(bubble.eventId, bubble.body,
                                               bubble.senderDisplayName)
        }
        CtxItem {
            text: qsTr("Forward")
            iconName: "forward"
            visible: bubble.eventId !== ""
            onTriggered: bubble.forwardRequested(bubble.eventId, bubble.body,
                                                 bubble.senderDisplayName)
        }
        CtxItem {
            // If this message IS a thread reply, "Open Thread" jumps
            // to its root; otherwise "Reply in Thread" starts a new
            // thread with this message as the root.
            text: bubble.threadRootId !== ""
                  ? qsTr("Open Thread")
                  : (bubble.threadReplyCount > 0 ? qsTr("Open Thread")
                                                 : qsTr("Reply in Thread"))
            iconName: "forward"
            visible: bubble.eventId !== ""
            onTriggered: {
                var target = bubble.threadRootId !== ""
                    ? bubble.threadRootId : bubble.eventId;
                bubble.threadOpenRequested(target);
            }
        }
        CtxItem {
            text: qsTr("Edit")
            iconName: "edit"
            shortcut: Theme.isMobile ? "" : "E"
            visible: bubble.canEdit
            onTriggered: bubble.editRequested(bubble.eventId, bubble.body)
        }

        MenuSeparator {
            contentItem: Rectangle {
                implicitWidth: 160
                implicitHeight: 1
                color: Theme.line
            }
        }

        CtxItem {
            text: qsTr("Show edit history")
            iconName: "edit"
            visible: bubble.edited
            onTriggered: bubble.editHistoryRequested(bubble.eventId)
        }
        // Add reaction — mobile's only entry point for adding a
        // new emoji reaction, since the hover-revealed smile-plus
        // button never fires on touch. Desktop still uses the
        // hover bar; we show this on both platforms so the context
        // menu is a complete surface.
        CtxItem {
            text: qsTr("Add reaction")
            iconName: "smile-plus"
            shortcut: Theme.isMobile ? "" : "+"
            visible: bubble.eventId !== ""
            onTriggered: bubble.openReactPicker()
        }
        CtxItem {
            text: qsTr("Copy text")
            iconName: "copy"
            onTriggered: {
                if (serverManager) serverManager.copyToClipboard(bubble.body);
            }
        }
        // Mobile-only: Android's default long-press-to-select-text
        // gesture is shadowed by our context menu's long-press
        // trigger. Give the user an explicit affordance that opens
        // a sheet with the message body inside a selectable TextEdit
        // so native copy/share gestures work.
        CtxItem {
            text: qsTr("Select text")
            iconName: "annotate"
            visible: Theme.isMobile
            onTriggered: bubble.openTextSelectionSheet()
        }
        CtxItem {
            text: qsTr("Copy message link")
            iconName: "link"
            visible: bubble.eventId !== ""
            onTriggered: bubble.copyLinkRequested(bubble.eventId)
        }

        CtxItem {
            text: {
                var s = serverManager.activeServer;
                // pinnedGeneration is the NOTIFY isEventPinned lacks.
                if (s && s.pinnedGeneration >= 0
                    && s.isEventPinned(s.activeRoomId, bubble.eventId))
                    return qsTr("Unpin message");
                return qsTr("Pin message");
            }
            iconName: "pin"
            visible: bubble.eventId !== ""
            enabled: {
                var s = serverManager.activeServer;
                if (!s) return false;
                if (s.permissionsGeneration < 0) return false;
                return s.canManageChannel(s.activeRoomId);
            }
            onTriggered: {
                var s = serverManager.activeServer;
                if (s) s.togglePinnedEvent(s.activeRoomId, bubble.eventId);
            }
        }

        MenuSeparator {
            visible: bubble.canDelete || (!bubble.senderIsSelf && bubble.eventId !== "")
                     || (bubble.eventId === "" && bubble.localId !== ""
                         && bubble.deliveryState === 2)
            contentItem: Rectangle {
                implicitWidth: 160
                implicitHeight: 1
                color: Theme.line
            }
        }

        // Reporting your own message would file a report against yourself,
        // which is the only case the server would happily accept and no
        // administrator could act on.
        CtxItem {
            text: qsTr("Report message…")
            iconName: "bolt"
            visible: !bubble.senderIsSelf && bubble.eventId !== ""
            onTriggered: Window.window.openReportDialog(
                "message", bubble.sender, bubble.senderDisplayName,
                serverManager.activeServer ? serverManager.activeServer.activeRoomId : "",
                bubble.eventId, bubble.body)
        }

        CtxItem {
            text: qsTr("Delete message")
            iconName: "x"
            shortcut: Theme.isMobile ? "" : "Del"
            labelColor: Theme.danger
            visible: bubble.canDelete
            onTriggered: bubble.deleteRequested(bubble.eventId)
        }
        // What "delete" means for a message that never reached the server:
        // the same Discard as the link under it.
        CtxItem {
            text: qsTr("Discard message")
            iconName: "x"
            shortcut: Theme.isMobile ? "" : "Del"
            labelColor: Theme.danger
            visible: bubble.eventId === "" && bubble.localId !== ""
                     && bubble.deliveryState === 2
            onTriggered: bubble.discardRequested(bubble.localId)
        }
    }
    }

    // User-scope context menu — popped by right-click on the sender
    // avatar or sender name. Distinct from the message-scope menu
    // (which is fired by right-click on the bubble body) so "reply"/
    // "delete" actions don't appear when the user meant to reach out
    // to the person. Mirrors the MemberList right-click vocabulary.
    Component {
        id: userContextMenuComponent
    Menu {
        id: userContextMenu
        readonly property bool isSelfUser: serverManager.activeServer
            && bubble.sender === serverManager.activeServer.userId
        readonly property bool canManageRoles: serverManager.activeServer
            && serverManager.activeServer.permissionsGeneration >= 0
            && serverManager.activeServer.canManageRoles(
                   serverManager.activeServer.activeRoomId)

        background: Rectangle {
            color: Theme.bg1
            radius: Theme.r2
            border.color: Theme.line
            border.width: 1
            implicitWidth: 220
        }

        CtxItem {
            text: qsTr("View profile")
            iconName: "at"
            onTriggered: bubble.senderClicked(bubble.sender,
                                              bubble.senderDisplayName)
        }
        CtxItem {
            text: qsTr("Copy user ID")
            iconName: "copy"
            onTriggered: {
                if (serverManager) serverManager.copyToClipboard(bubble.sender);
            }
        }

        MenuSeparator {
            visible: !userContextMenu.isSelfUser
            contentItem: Rectangle {
                implicitWidth: 180
                implicitHeight: 1
                color: Theme.line
            }
        }

        // Block and report, in that order and together. They are not the same
        // thing and the pair is the point: blocking stops it now and privately,
        // reporting asks a server administrator to deal with it and changes
        // nothing by itself. Neither is permission-gated — this is what an
        // ordinary member has instead of moderation.
        CtxItem {
            text: bubble.senderBlocked
                ? "Unblock " + bubble.senderDisplayName
                : "Block " + bubble.senderDisplayName
            iconName: "lock"
            labelColor: bubble.senderBlocked ? Theme.fg0 : Theme.danger
            visible: !userContextMenu.isSelfUser
            onTriggered: {
                var s = serverManager.activeServer;
                if (!s) return;
                if (bubble.senderBlocked) s.unblockUser(bubble.sender);
                else s.blockUser(bubble.sender);
            }
        }
        CtxItem {
            text: qsTr("Report user…")
            iconName: "bolt"
            visible: !userContextMenu.isSelfUser
            onTriggered: Window.window.openReportDialog(
                "user", bubble.sender, bubble.senderDisplayName, "", "", "")
        }

        MenuSeparator {
            visible: userContextMenu.canManageRoles
            contentItem: Rectangle {
                implicitWidth: 180
                implicitHeight: 1
                color: Theme.line
            }
        }
        CtxItem {
            text: qsTr("Manage roles…")
            iconName: "shield"
            visible: userContextMenu.canManageRoles
            onTriggered: Window.window.openRoleAssignment(
                bubble.sender, bubble.senderDisplayName)
        }
    }
    }

    Rectangle {
        id: hoverBg
        anchors.fill: parent
        anchors.leftMargin: -Theme.sp.s3
        anchors.rightMargin: -Theme.sp.s3
        color: bubble.bubbleHovered ? Qt.rgba(0, 0, 0, 0.06) : "transparent"
        radius: Theme.r1
    }

    // Mention tint — a persistent warm wash plus a left bar on any message
    // that names the local user, so it is findable at a glance while
    // scrolling. Sits below the navigation pulse so both can show at once.
    Rectangle {
        visible: bubble.mentionsMe
        anchors.fill: parent
        anchors.leftMargin: -Theme.sp.s3
        anchors.rightMargin: -Theme.sp.s3
        radius: Theme.r1
        color: Theme.warn
        opacity: 0.10
        z: -1

        Rectangle {
            anchors.left: parent.left
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            width: 2
            color: Theme.warn
            opacity: 1.0
        }
    }

    // Pulse overlay — fires when MessageView.highlightedEventId matches
    // this bubble. Fades in/out via Behavior for a smooth flash.
    Rectangle {
        id: highlightPulse
        anchors.fill: parent
        anchors.leftMargin: -Theme.sp.s3
        anchors.rightMargin: -Theme.sp.s3
        radius: Theme.r1
        color: Theme.accent
        opacity: bubble.highlighted ? 0.18 : 0.0
        z: 0
        Behavior on opacity { NumberAnimation { duration: 300 } }
    }

    // Hover action bar — visible on mouse-over. Contains reply/forward for
    // any text message and edit for own messages. Three compact icon
    // buttons sit in a row; each highlights its glyph on hover.
    //
    // Built only while it can be seen. It is five buttons of Rectangle +
    // Icon + MouseArea, and it used to exist (hidden) on every row; it is
    // shown on hover only, so a Loader gated on the same condition the
    // visibility was gated on changes nothing a user can observe — the
    // buttons were never reachable while invisible, by pointer or by a
    // screen reader (an invisible item is not in the accessibility tree).
    Loader {
        id: hoverActionsLoader
        anchors.top: parent.top
        anchors.right: parent.right
        anchors.topMargin: 0
        anchors.rightMargin: Theme.sp.s1
        z: 1
        // `bubbleHovered` (HoverHandler) stays true across the whole
        // bubble — including while the cursor is on the selectable
        // TextEdit, which would swallow hover from a plain MouseArea.
        // The per-button MouseAreas OR'd in (through `anyButtonHovered`)
        // keep the bar up while the cursor has travelled off the bubble
        // onto a button itself.
        // Every message kind, not just m.text: an image or a file can be
        // replied to, reacted to and forwarded just the same.
        //
        // Through a plain property the bar writes, not `item.anyButtonHovered`:
        // reading the Loader's own `item` here made `active` depend on what
        // `active` creates, a binding loop reported for every row.
        active: bubble.eventId !== "" && (bubble.bubbleHovered
                 || bubble._hoverBarHovered)
        sourceComponent: hoverActionsComponent
        onItemChanged: if (!item) bubble._hoverBarHovered = false
    }
    property bool _hoverBarHovered: false
    Component {
        id: hoverActionsComponent
    Row {
        id: hoverActions
        spacing: 0
        readonly property bool anyButtonHovered: replyMouse.containsMouse
                 || forwardMouse.containsMouse
                 || copyLinkMouse.containsMouse
                 || reactMouse.containsMouse
                 || editMouse.containsMouse
        onAnyButtonHoveredChanged: bubble._hoverBarHovered = anyButtonHovered

        // Reply
        Rectangle {
            width: 28; height: 24
            radius: Theme.r1
            Accessible.role: Accessible.Button
            Accessible.name: qsTr("Reply to %1").arg(bubble.senderDisplayName)
            Accessible.onPressAction: bubble.replyRequested(
                bubble.eventId, bubble.body, bubble.senderDisplayName)
            color: replyMouse.containsMouse ? Theme.bg3 : Theme.bg1
            border.color: Theme.line
            border.width: 1
            Icon {
                anchors.centerIn: parent
                name: "reply"
                size: 14
                color: replyMouse.containsMouse ? Theme.accent : Theme.fg1
            }
            MouseArea {
                id: replyMouse
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                onClicked: bubble.replyRequested(bubble.eventId, bubble.body,
                                                 bubble.senderDisplayName)
            }
        }

        // Forward
        Rectangle {
            width: 28; height: 24
            radius: Theme.r1
            Accessible.role: Accessible.Button
            Accessible.name: qsTr("Forward the message from %1")
                               .arg(bubble.senderDisplayName)
            Accessible.onPressAction: bubble.forwardRequested(
                bubble.eventId, bubble.body, bubble.senderDisplayName)
            color: forwardMouse.containsMouse ? Theme.bg3 : Theme.bg1
            border.color: Theme.line
            border.width: 1
            Icon {
                anchors.centerIn: parent
                name: "forward"
                size: 14
                color: forwardMouse.containsMouse ? Theme.accent : Theme.fg1
            }
            MouseArea {
                id: forwardMouse
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                onClicked: bubble.forwardRequested(bubble.eventId, bubble.body,
                                                   bubble.senderDisplayName)
            }
        }

        // Copy-link — produces a bsfchat://message/... URL on the clipboard
        // so the user can paste it into another channel and let recipients
        // jump straight to the original.
        Rectangle {
            width: 28; height: 24
            radius: Theme.r1
            Accessible.role: Accessible.Button
            Accessible.name: qsTr("Copy a link to this message")
            Accessible.description: qsTr("Puts a link on the clipboard that jumps back to this message")
            Accessible.onPressAction: bubble.copyLinkRequested(bubble.eventId)
            color: copyLinkMouse.containsMouse ? Theme.bg3 : Theme.bg1
            border.color: Theme.line
            border.width: 1
            Icon {
                anchors.centerIn: parent
                name: "link"
                size: 14
                color: copyLinkMouse.containsMouse ? Theme.accent : Theme.fg1
            }
            MouseArea {
                id: copyLinkMouse
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                onClicked: bubble.copyLinkRequested(bubble.eventId)
            }
        }

        // Quick-react — opens the EmojiPicker anchored to this button.
        // Selecting an emoji fires reactionToggled and closes the popup.
        Rectangle {
            id: reactButton
            width: 28; height: 24
            radius: Theme.r1
            Accessible.role: Accessible.Button
            Accessible.name: qsTr("Add a reaction")
            Accessible.onPressAction: bubble.openReactPicker()
            color: reactMouse.containsMouse || bubble.reactPickerOpen
                   ? Theme.bg3 : Theme.bg1
            border.color: Theme.line
            border.width: 1
            Icon {
                anchors.centerIn: parent
                name: "smile-plus"
                size: 14
                color: reactMouse.containsMouse || bubble.reactPickerOpen
                       ? Theme.accent : Theme.fg1
            }
            MouseArea {
                id: reactMouse
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                // Route through bubble.openReactPicker() so the
                // desktop hover bar and mobile context menu share
                // one code path (and one picker instance).
                onClicked: bubble.openReactPicker()
            }
        }

        // Edit — only on your own prose messages (see canEdit).
        Rectangle {
            width: 28; height: 24
            radius: Theme.r1
            Accessible.role: Accessible.Button
            Accessible.name: qsTr("Edit your message")
            Accessible.onPressAction: bubble.editRequested(bubble.eventId, bubble.body)
            color: editMouse.containsMouse ? Theme.bg3 : Theme.bg1
            border.color: Theme.line
            border.width: 1
            visible: bubble.canEdit
            Icon {
                anchors.centerIn: parent
                name: "edit"
                size: 14
                color: editMouse.containsMouse ? Theme.accent : Theme.fg1
            }
            MouseArea {
                id: editMouse
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                onClicked: bubble.editRequested(bubble.eventId, bubble.body)
            }
        }
    }
    }

    RowLayout {
        id: contentLayout
        anchors.fill: parent
        anchors.topMargin: showSender ? Theme.sp.s3 : 0
        spacing: Theme.sp.s7

        // Avatar area (shown when showSender is true)
        Item {
            Layout.preferredWidth: 40
            Layout.preferredHeight: 40
            Layout.alignment: Qt.AlignTop
            visible: showSender

            Rectangle {
                id: senderAvatar
                width: 40
                height: 40
                // Same target as the sender name beside it, so it gets
                // the same label rather than a second, differently-worded
                // route to the same profile.
                Accessible.role: Accessible.Button
                Accessible.name: qsTr("%1, open profile").arg(bubble.senderDisplayName)
                Accessible.onPressAction: bubble.senderClicked(
                    bubble.sender, bubble.senderDisplayName)
                // Rounded square, not a circle. Every other avatar in
                // the tree is one — UserSettings.qml says so in as many
                // words ("64x64 rounded-square ... instead of a circle")
                // and fourteen of the eighteen `Theme.senderColor` fills
                // already use a Theme.r* token. This was one of the four
                // that did not, so the same person was a circle in the
                // timeline and a squircle in the drawer, on one screen.
                radius: Theme.r2
                color: Theme.senderColor(bubble.sender)
                scale: senderAvatarMouse.containsMouse ? 1.06 : 1.0
                Behavior on scale {
                    NumberAnimation { duration: Theme.motion.fastMs
                                      easing.type: Easing.BezierSpline
                                      easing.bezierCurve: Theme.motion.bezier }
                }

                Text {
                    anchors.centerIn: parent
                    // Strip leading non-alphanumerics (@, _, etc.) before
                    // picking the initial — otherwise "@josh" renders as
                    // "@" and the swatch looks like a typo.
                    textFormat: Text.PlainText
                    text: {
                        var n = bubble.senderDisplayName || "?";
                        var s = n.replace(/^[^a-zA-Z0-9]+/, "");
                        return (s.length > 0 ? s.charAt(0) : "?").toUpperCase();
                    }
                    // One letter of decoration. The sender's full name is
                    // in the bubble's sentence.
                    Accessible.ignored: true
                    font.family: Theme.fontSans
                    font.pixelSize: 16
                    font.weight: Theme.fontWeight.semibold
                    color: Theme.onAccent
                }

                // Avatar click target. Left-click opens the profile card
                // (same as clicking the sender name next to it). Right-
                // click opens the user context menu. Matches MemberList.
                MouseArea {
                    id: senderAvatarMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    acceptedButtons: Qt.LeftButton | Qt.RightButton
                    onClicked: (m) => {
                        if (m.button === Qt.RightButton) {
                            bubble.openUserContextMenu();
                        } else {
                            bubble.senderClicked(bubble.sender,
                                                 bubble.senderDisplayName);
                        }
                    }
                }
            }
        }

        // Compact timestamp for grouped messages (visible on hover)
        Item {
            Layout.preferredWidth: 40
            Layout.alignment: Qt.AlignTop
            Layout.topMargin: 2
            visible: !showSender

            Text {
                anchors.centerIn: parent
                textFormat: Text.PlainText
                text: {
                    var date = new Date(bubble.timestamp);
                    return date.toLocaleTimeString(Qt.locale(), "HH:mm");
                }
                // Reveal-on-hover gutter clock for grouped messages. The
                // time is in the bubble's sentence whether or not this is
                // showing, which is the better answer for a reader who
                // has no hover.
                Accessible.ignored: true
                font.pixelSize: 10
                color: Theme.fg2
                visible: bubble.bubbleHovered
            }
        }

        // Message content
        ColumnLayout {
            Layout.fillWidth: true
            spacing: 2

            // Sender name and timestamp
            RowLayout {
                visible: showSender
                spacing: Theme.sp.s3

                Text {
                    textFormat: Text.PlainText
                    text: bubble.senderDisplayName
                    // Names may be 256 bytes; the timestamp and badges
                    // after it must stay on screen (U-6). parent.parent is
                    // the content column, the width actually available.
                    elide: Text.ElideRight
                    Layout.maximumWidth: Math.max(48, parent.parent.width
                        - senderTimestamp.implicitWidth
                        - (bubble.senderIsBot ? 56 : 0) - 2 * Theme.sp.s3)
                    // The name is spoken as part of the message. What is
                    // worth reaching separately is the ACTION on it, so
                    // this element is a button onto the profile rather
                    // than a second reading of the name.
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("%1, open profile").arg(bubble.senderDisplayName)
                    Accessible.onPressAction: bubble.senderClicked(
                        bubble.sender, bubble.senderDisplayName)
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.md
                    font.weight: Theme.fontWeight.semibold
                    font.letterSpacing: Theme.trackTight.md
                    color: Theme.senderColor(bubble.sender)

                    // Same left/right routing as the avatar, so the name
                    // and the avatar feel like one user-target. The
                    // outer right-click TapHandler on the bubble root
                    // wins anywhere else and shows the message menu —
                    // this MouseArea steals right-clicks only over the
                    // sender name's actual glyph bounds.
                    MouseArea {
                        anchors.fill: parent
                        cursorShape: Qt.PointingHandCursor
                        acceptedButtons: Qt.LeftButton | Qt.RightButton
                        onClicked: (m) => {
                            if (m.button === Qt.RightButton) {
                                bubble.openUserContextMenu();
                            } else {
                                bubble.senderClicked(bubble.sender,
                                                     bubble.senderDisplayName);
                            }
                        }
                    }
                }

                // Sits between the name and the timestamp — the same place
                // the member list puts it relative to the name, so the two
                // views agree about what the pill is attached to.
                BotBadge {
                    visible: bubble.senderIsBot
                    Layout.alignment: Qt.AlignVCenter
                    // The badge names itself "Bot account" for the places
                    // it stands alone. Here the bubble's sentence already
                    // says it, so speaking it again would interrupt the
                    // message between the name and the body.
                    Accessible.ignored: true
                }

                Text {
                    id: senderTimestamp
                    textFormat: Text.PlainText
                    text: {
                        var date = new Date(bubble.timestamp);
                        var today = new Date();
                        var yesterday = new Date();
                        yesterday.setDate(yesterday.getDate() - 1);
                        // The user's locale for both halves: MM/dd/yyyy and a
                        // 24-hour clock were hard-coded.
                        var timeStr = date.toLocaleTimeString(Qt.locale(), Locale.ShortFormat);
                        if (date.toDateString() === today.toDateString()) {
                            return qsTr("Today at %1").arg(timeStr);
                        }
                        if (date.toDateString() === yesterday.toDateString()) {
                            return qsTr("Yesterday at %1").arg(timeStr);
                        }
                        return date.toLocaleDateString(Qt.locale(), Locale.ShortFormat) + " " + timeStr;
                    }
                    Accessible.ignored: true
                    font.family: Theme.fontMono
                    font.pixelSize: 11
                    color: Theme.fg3

                    // Hover tooltip with the full absolute date + time
                    // (with seconds). "Today at 14:41" is great for
                    // scanning; a hover tooltip gives users the exact
                    // moment when they need it — referencing a specific
                    // message, cross-checking logs, etc.
                    HoverHandler { id: timestampHover }
                    ToolTip.visible: timestampHover.hovered
                    ToolTip.delay: 500
                    ToolTip.text: {
                        var d = new Date(bubble.timestamp);
                        return d.toLocaleString(Qt.locale(),
                            "dddd, MMMM d, yyyy 'at' h:mm:ss AP");
                    }
                }
            }

            // Reply preamble — shown when this message is a reply. Accent
            // bar on the left, quoted sender + short preview. Clicking
            // asks the MessageView to scroll to the original.
            Item {
                Layout.fillWidth: true
                Layout.preferredHeight: visible ? replyPreambleRow.implicitHeight + 4 : 0
                // The quoted text is already read as part of the bubble's
                // sentence (see Accessible.name above), so what this node
                // is FOR, to a screen reader, is the jump.
                Accessible.role: Accessible.Button
                Accessible.name: qsTr("Go to the message from %1 that this replies to")
                                   .arg(bubble.replyToSender !== "" ? bubble.replyToSender
                                                                    : qsTr("an unknown sender"))
                Accessible.onPressAction: bubble.jumpToEvent(bubble.replyToEventId)
                visible: bubble.replyToEventId !== ""

                RowLayout {
                    id: replyPreambleRow
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    spacing: Theme.sp.s1

                    Rectangle {
                        Layout.preferredWidth: 3
                        Layout.fillHeight: true
                        Layout.minimumHeight: 16
                        color: Theme.accent
                        radius: 1.5
                    }

                    // Small curved reply-arrow to cue "this is a reply"
                    // without having to read the @ prefix first.
                    Icon {
                        name: "reply"
                        size: 12
                        color: Theme.accent
                    }

                    Text {
                        textFormat: Text.PlainText
                        text: bubble.replyToSender !== ""
                              ? bubble.replyToSender : qsTr("unknown")
                        Accessible.ignored: true
                        // A long display name must not push the quote away.
                        elide: Text.ElideRight
                        Layout.maximumWidth: 180
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.sm
                        font.weight: Theme.fontWeight.semibold
                        color: Theme.accent
                    }

                    Text {
                        textFormat: Text.PlainText
                        text: bubble.replyPreview !== ""
                              ? bubble.replyPreview
                              : qsTr("(message unavailable)")
                        Accessible.ignored: true
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.sm
                        color: Theme.fg3
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                }

                MouseArea {
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: bubble.jumpToEvent(bubble.replyToEventId)
                }
            }

            // Inline video for m.video messages. Uses QtMultimedia
            // (already linked). Paused by default — Discord-style;
            // click the big play overlay to start. Transport bar
            // appears once playing, fades out while the cursor isn't
            // on the card so a muted video-in-background doesn't
            // clutter the message row.
            Loader {
                Layout.fillWidth: true
                // Reserve the row from the event's info.w/h, not from the
                // card. The card doesn't exist until mediaUrl resolves and
                // item.implicitHeight is 0 until it does, so reserving from
                // the item reserves late — contentHeight grows under the
                // viewport and the channel looks like it scrolled up. Same
                // helpers the card lays itself out with, so the reservation
                // and the card cannot disagree. Keyed on msgtype, NOT on
                // `active`: keying it on active would reserve only once
                // mediaUrl resolves, which is the jump we're removing.
                Layout.preferredHeight: bubble.msgtype === "m.video"
                    ? PlaybackMath.cardHeight(
                          bubble.mediaWidth, bubble.mediaHeight, Theme.isMobile,
                          bubble.mediaFileName !== "", Theme.fontSize.sm,
                          Theme.sp.s1)
                    : 0
                active: bubble.msgtype === "m.video" && bubble.mediaUrl !== ""
                sourceComponent: VideoPlayerCard {
                    source: bubble.mediaUrl
                    sourceMxc: bubble.mediaMxc
                    eventId: bubble.eventId
                    fileName: bubble.mediaFileName
                    fileSize: bubble.mediaFileSize
                    mediaWidth: bubble.mediaWidth
                    mediaHeight: bubble.mediaHeight
                }
            }

            // Inline player for m.audio messages. Keyed on mediaUrl like the
            // video card: MediaPlayer needs a URL. The card is a fixed-height
            // strip, so reserving from the item doesn't move the row later
            // than a file card would.
            Loader {
                Layout.preferredHeight: item ? item.implicitHeight : 0
                active: bubble.msgtype === "m.audio" && bubble.mediaUrl !== ""
                sourceComponent: AudioPlayerCard {
                    source: bubble.mediaUrl
                    sourceMxc: bubble.mediaMxc
                    eventId: bubble.eventId
                    fileName: bubble.mediaFileName
                    fileSize: bubble.mediaFileSize
                }
            }

            // Inline image for m.image messages
            Loader {
                Layout.fillWidth: true
                Layout.preferredHeight: item ? item.implicitHeight : 0
                // Keyed on the mxc as well as the URL: an image whose media
                // ticket is refused (or not minted yet) has no URL, and used
                // to render as nothing at all. The box below shows it as
                // loading, then as unavailable, with its file name under it.
                active: bubble.msgtype === "m.image"
                        && (bubble.mediaUrl !== "" || bubble.mediaMxc !== "")
                sourceComponent: Component {
                    ColumnLayout {
                        spacing: Theme.sp.s1

                        Rectangle {
                            id: imageBox
                            // Cap at 260 on mobile so the image doesn't
                            // overflow the narrow phone bubble. Desktop
                            // keeps the 400×300 inline-image norm.
                            //
                            // Box dimensions resolve from the
                            // event's intrinsic info.w/info.h —
                            // fixed at row-create time, never
                            // depending on mediaImage.sourceSize.
                            // This kills the reflow that previously
                            // happened when the image bytes finished
                            // downloading and the row resized
                            // mid-scroll. Falls back to a 4:3 box
                            // at the cap when the server omitted
                            // the dimensions.
                            readonly property int maxW: Theme.isMobile ? 260 : 400
                            readonly property int maxH: Theme.isMobile ? 240 : 300
                            readonly property int boxW: {
                                if (bubble.mediaWidth > 0 && bubble.mediaHeight > 0) {
                                    var s = Math.min(maxW / bubble.mediaWidth,
                                                     maxH / bubble.mediaHeight, 1.0);
                                    return Math.round(bubble.mediaWidth * s);
                                }
                                return maxW;
                            }
                            readonly property int boxH: {
                                if (bubble.mediaWidth > 0 && bubble.mediaHeight > 0) {
                                    var s = Math.min(maxW / bubble.mediaWidth,
                                                     maxH / bubble.mediaHeight, 1.0);
                                    return Math.round(bubble.mediaHeight * s);
                                }
                                // 4:3 fallback at the cap.
                                return Math.round(maxW * 3 / 4);
                            }
                            Layout.preferredWidth: boxW
                            Layout.preferredHeight: boxH
                            Layout.maximumWidth: maxW
                            Layout.maximumHeight: maxH
                            radius: Theme.r2
                            color: Theme.bg3
                            clip: true

                            Image {
                                id: mediaImage
                                anchors.fill: parent
                                source: bubble.mediaUrl
                                fillMode: Image.PreserveAspectFit
                                asynchronous: true
                                cache: true
                                // Decode at the size it is shown at. The box
                                // is fixed at row creation (boxW/boxH above),
                                // so this never changes under a relayout and
                                // never re-decodes; a phone photo is 12 MP and
                                // was being decoded in full for a 400x300
                                // box, per row, on every channel open. Both
                                // dimensions set + PreserveAspectFit scales
                                // to fit inside, keeping the aspect ratio.
                                // The in-app viewer loads its own full-size
                                // copy.
                                sourceSize.width: Math.ceil(parent.boxW * Screen.devicePixelRatio)
                                sourceSize.height: Math.ceil(parent.boxH * Screen.devicePixelRatio)
                            }

                            // No URL yet is "loading" for a while — the ticket
                            // is one short round trip — and then a failure:
                            // a ticket the server refuses never arrives.
                            property bool noUrlGaveUp: false
                            Timer {
                                interval: 4000
                                running: mediaImage.status === Image.Null
                                         && !imageBox.noUrlGaveUp
                                onTriggered: imageBox.noUrlGaveUp = true
                            }

                            // Loading placeholder — subtle bg2 on the
                            // card, "Loading…" copy, accent progress bar
                            // along the bottom edge tracking real bytes
                            // (mediaImage.progress is 0..1).
                            Rectangle {
                                anchors.fill: parent
                                color: Theme.bg2
                                radius: Theme.r2
                                // Transient chrome over an image whose
                                // description is already in the bubble's
                                // sentence. "Loading…" is a spinner in
                                // words, not information.
                                Accessible.ignored: true
                                visible: mediaImage.status === Image.Loading
                                         || (mediaImage.status === Image.Null
                                             && !imageBox.noUrlGaveUp)

                                ColumnLayout {
                                    anchors.centerIn: parent
                                    spacing: Theme.sp.s2
                                    Icon {
                                        Layout.alignment: Qt.AlignHCenter
                                        name: "paperclip"
                                        size: 20
                                        color: Theme.fg3
                                        opacity: 0.6
                                    }
                                    Text {
                                        Layout.alignment: Qt.AlignHCenter
                                        Accessible.ignored: true
                                        text: qsTr("Loading…")
                                        font.family: Theme.fontSans
                                        font.pixelSize: Theme.fontSize.sm
                                        color: Theme.fg2
                                    }
                                }

                                Rectangle {
                                    anchors.bottom: parent.bottom
                                    anchors.left: parent.left
                                    height: 3
                                    width: parent.width * mediaImage.progress
                                    color: Theme.accent
                                    radius: 1
                                    Behavior on width {
                                        NumberAnimation { duration: 120 }
                                    }
                                }
                            }

                            // Error state — danger icon + explanatory copy
                            // + retry-in-browser hint. Matches the
                            // empty-state vocabulary used in the Bans /
                            // Members tabs for consistency.
                            Rectangle {
                                anchors.fill: parent
                                color: Theme.bg2
                                radius: Theme.r2
                                // The failure IS worth saying, and the
                                // sighted version of it is two lines of
                                // copy plus an icon. One node, one
                                // sentence. The two Texts inside stay
                                // visible; they are read through this.
                                Accessible.role: Accessible.StaticText
                                Accessible.name: qsTr("This image could not be loaded")
                                visible: mediaImage.status === Image.Error
                                         || (mediaImage.status === Image.Null
                                             && imageBox.noUrlGaveUp)

                                ColumnLayout {
                                    anchors.centerIn: parent
                                    spacing: Theme.sp.s2
                                    Icon {
                                        Layout.alignment: Qt.AlignHCenter
                                        name: "eye"
                                        size: 22
                                        color: Theme.danger
                                    }
                                    Text {
                                        Layout.alignment: Qt.AlignHCenter
                                        Accessible.ignored: true
                                        text: qsTr("Couldn't load image")
                                        font.family: Theme.fontSans
                                        font.pixelSize: Theme.fontSize.sm
                                        font.weight: Theme.fontWeight.semibold
                                        color: Theme.fg0
                                    }
                                    Text {
                                        Layout.alignment: Qt.AlignHCenter
                                        Accessible.ignored: true
                                        // No middle button on a phone.
                                        text: Theme.isMobile ? qsTr("Tap to open it")
                                                             : qsTr("Middle-click to open it")
                                        textFormat: Text.PlainText
                                        font.family: Theme.fontSans
                                        font.pixelSize: Theme.fontSize.xs
                                        color: Theme.fg3
                                    }
                                }
                            }

                            MouseArea {
                                // Named on the handler's own node rather
                                // than on the frame, because the frame
                                // also holds the loading and error
                                // states, which speak for themselves.
                                Accessible.role: Accessible.Button
                                Accessible.name: bubble.mediaFileName !== ""
                                    ? qsTr("Open the image %1").arg(bubble.mediaFileName)
                                    : qsTr("Open this image")
                                Accessible.onPressAction: bubble.imageOpenRequested(
                                    bubble.mediaUrl, bubble.mediaMxc,
                                    bubble.mediaFileName, bubble.mediaFileSize)
                                anchors.fill: parent
                                cursorShape: Qt.PointingHandCursor
                                acceptedButtons: Qt.LeftButton | Qt.MiddleButton
                                onClicked: (mouse) => {
                                    // Left-click opens the in-app viewer
                                    // (zoom + pan). Middle-click is the
                                    // escape hatch to the OS browser.
                                    if (mouse.button === Qt.MiddleButton) {
                                        // Downloads with an Authorization
                                        // header and opens the LOCAL file. It
                                        // used to hand this URL to the system
                                        // browser, which is the click that
                                        // completed the takeover chain.
                                        if (serverManager.activeServer) {
                                            serverManager.activeServer
                                                .openMediaExternally(bubble.mediaMxc, false, bubble.eventId);
                                        }
                                    } else {
                                        bubble.imageOpenRequested(
                                            bubble.mediaUrl,
                                            bubble.mediaMxc,
                                            bubble.mediaFileName,
                                            bubble.mediaFileSize);
                                    }
                                }
                            }
                        }

                        // Filename and size below image
                        RowLayout {
                            spacing: Theme.sp.s1
                            visible: bubble.mediaFileName !== ""

                            Text {
                                textFormat: Text.PlainText
                                text: bubble.mediaFileName
                                Accessible.ignored: true
                                font.pixelSize: Theme.fontSize.sm
                                color: Theme.fg2
                                elide: Text.ElideMiddle
                                Layout.maximumWidth: Theme.isMobile ? 200 : 300
                            }

                            Text {
                                textFormat: Text.PlainText
                                text: bubble.mediaFileSize > 0 ? formatFileSize(bubble.mediaFileSize) : ""
                                Accessible.ignored: true
                                font.pixelSize: Theme.fontSize.sm
                                color: Theme.fg2
                                visible: text !== ""
                            }
                        }
                    }
                }
            }

            // File attachment for m.file messages
            Loader {
                Layout.fillWidth: true
                Layout.preferredHeight: item ? item.implicitHeight : 0
                // Keyed on the mxc, not on mediaUrl. The card is a filename and
                // a size with a click target; it needs no download URL, and its
                // click works from the mxc. Gating it on mediaUrl would make it
                // appear one ticket round-trip late for no reason — and pop the
                // row's height at that moment. Images and video still wait for a
                // URL, because Image.source and MediaPlayer.source need one.
                active: bubble.msgtype === "m.file" && bubble.mediaMxc !== ""
                sourceComponent: Component {
                    Rectangle {
                        id: fileCard
                        // Size belongs here rather than in the bubble's
                        // sentence: it is what you want before deciding
                        // to download, and it is the wrong thing to hear
                        // in the middle of a conversation.
                        Accessible.role: Accessible.Button
                        Accessible.name: bubble.mediaFileName !== ""
                            ? qsTr("Open the file %1").arg(bubble.mediaFileName)
                            : qsTr("Open this file")
                        Accessible.description: bubble.mediaFileSize > 0
                            ? qsTr("%1, downloads and opens it")
                                .arg(bubble.formatFileSize(bubble.mediaFileSize))
                            : qsTr("Downloads and opens it")
                        Accessible.onPressAction: {
                            if (serverManager.activeServer)
                                serverManager.activeServer
                                    .openMediaExternally(bubble.mediaMxc, false, bubble.eventId);
                        }
                        implicitHeight: fileRow.implicitHeight + Theme.sp.s7
                        implicitWidth: fileRow.implicitWidth + Theme.sp.s7 * 2
                        width: Math.min(360, implicitWidth)
                        // Subtle container — bg2 card with a line border,
                        // lifts to bg3 on hover. Keeps the file affordance
                        // distinct from the message body without competing
                        // with the rest of the chat for attention.
                        color: fileCardMouse.containsMouse ? Theme.bg3 : Theme.bg2
                        radius: Theme.r2
                        border.color: fileCardMouse.containsMouse ? Theme.fg3 : Theme.line
                        border.width: 1
                        Behavior on color       { ColorAnimation { duration: Theme.motion.fastMs } }
                        Behavior on border.color { ColorAnimation { duration: Theme.motion.fastMs } }

                        RowLayout {
                            id: fileRow
                            anchors.fill: parent
                            anchors.margins: Theme.sp.s4
                            spacing: Theme.sp.s4

                            // Icon tile — subtle accent-tinted swatch with
                            // a paperclip glyph, lifts to fully-accent on
                            // card hover to cue "click to open".
                            Rectangle {
                                Layout.preferredWidth: 40
                                Layout.preferredHeight: 40
                                radius: Theme.r2
                                color: fileCardMouse.containsMouse
                                    ? Theme.accent
                                    : Qt.rgba(Theme.accent.r, Theme.accent.g,
                                              Theme.accent.b, 0.16)
                                Behavior on color { ColorAnimation { duration: Theme.motion.fastMs } }
                                Icon {
                                    anchors.centerIn: parent
                                    name: "paperclip"
                                    size: 18
                                    color: fileCardMouse.containsMouse
                                        ? Theme.onAccent : Theme.accent
                                }
                            }

                            ColumnLayout {
                                Layout.fillWidth: true
                                spacing: 2
                                Text {
                                    textFormat: Text.PlainText
                                    text: bubble.mediaFileName
                                    Accessible.ignored: true
                                    font.family: Theme.fontSans
                                    font.pixelSize: Theme.fontSize.md
                                    font.weight: Theme.fontWeight.semibold
                                    color: Theme.fg0
                                    elide: Text.ElideMiddle
                                    Layout.fillWidth: true
                                }
                                Text {
                                    textFormat: Text.PlainText
                                    text: bubble.mediaFileSize > 0
                                        ? formatFileSize(bubble.mediaFileSize)
                                          + " · click to open"
                                        : "File · click to open"
                                    // "click to open" is mouse advice,
                                    // and the card says what it does in
                                    // its own description.
                                    Accessible.ignored: true
                                    font.family: Theme.fontSans
                                    font.pixelSize: Theme.fontSize.sm
                                    color: Theme.fg3
                                }
                            }
                        }

                        MouseArea {
                            id: fileCardMouse
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            // The file card's single left-click. This was
                            // Qt.openUrlExternally(bubble.mediaUrl) — one click,
                            // no confirmation, the viewer's 90-day token into
                            // the system browser's address bar. It now fetches
                            // the bytes with an Authorization header and asks
                            // the desktop to open the local copy.
                            onClicked: {
                                if (serverManager.activeServer) {
                                    serverManager.activeServer
                                        .openMediaExternally(bubble.mediaMxc, false, bubble.eventId);
                                }
                            }
                        }
                    }
                }
            }

            // Message body (only for text messages or as caption).
            // TextEdit instead of Text so the content is selectable and
            // copyable via the native shortcuts (⌘C on macOS, Ctrl+C elsewhere).
            // The " (edited)" suffix is appended right into the rich text
            // so it sits inline at the end of the message — same pattern
            // Discord uses.
            TextEdit {
                Layout.fillWidth: true
                // The single most important ignore in the file. This is a
                // RichText TextEdit: its accessible text is the MARKUP,
                // and the markdown renderer has already cut prose into
                // styled spans. Left in the tree a screen reader reads
                // the message a second time, in pieces, with the span
                // attributes. The plain body is in the bubble's sentence.
                Accessible.ignored: true
                visible: bubble.msgtype === "m.text"
                      || (bubble.msgtype !== "m.image"
                          && bubble.msgtype !== "m.video"
                          && bubble.msgtype !== "m.audio"
                          && bubble.msgtype !== "m.file")
                // Concatenation only. Every byte of body markup here comes
                // from MessageModel, which escapes a plain body AND keeps its
                // line breaks (MarkdownParser::plainToHtml). This used to
                // escape the body itself and stop there, and since HTML folds
                // a newline into a space, editing a three-line message —
                // which is what first promotes a plain body to RichText for
                // the badge — re-rendered it as one line. Building body HTML
                // in here is untestable without a GUI; test_message_render
                // fails if it comes back.
                // The cheap path. Most messages are a line of ordinary prose,
                // and for those the markup the model built is only the
                // escaped body: handing it to a RichText TextEdit pays for an
                // HTML import to show what PlainText shows directly — same
                // characters, same line breaks, still selectable. Edited and
                // /me rows keep RichText for the badge and the prefix.
                readonly property bool _plain: bubble.plainBody && !bubble.edited
                                               && bubble.msgtype !== "m.emote"
                text: {
                    if (_plain) return bubble.body;
                    var fb = bubble.spoilersRevealed && bubble.revealedBody !== ""
                        ? bubble.revealedBody : bubble.formattedBody;
                    var base = fb !== "" ? fb : bubble.body;
                    var suffix = '<span style="color:#8e9297;font-size:small"> (edited)</span>';
                    // m.emote ("/me foo") renders as "<sender> foo" in italics
                    // and with accent colour, same convention Element / Fluffy
                    // use. Italics + sender prefix means we always promote to
                    // RichText for emotes.
                    if (bubble.msgtype === "m.emote") {
                        // The display name is the one string the model does
                        // not render for us. It is a single line, so escaping
                        // is all it needs.
                        var senderEsc = bubble.senderDisplayName
                            .replace(/&/g, "&amp;").replace(/</g, "&lt;")
                            .replace(/>/g, "&gt;");
                        var out = '<span style="color:' + Theme.accent
                            + ';font-weight:600">* ' + senderEsc
                            + '</span> <i>' + fb + '</i>';
                        if (bubble.edited) out += suffix;
                        return out;
                    }
                    if (!bubble.edited) return base;
                    // RichText mode lets us style the badge; PlainText mode
                    // appends raw text. Promote to RichText when editing —
                    // `base` is already markup, because the model renders
                    // every prose body it holds.
                    return base + suffix;
                }
                textFormat: !_plain
                            && (bubble.msgtype === "m.emote"
                                || bubble.formattedBody !== ""
                                || bubble.edited)
                            ? TextEdit.RichText : TextEdit.PlainText
                wrapMode: TextEdit.Wrap
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.base
                color: Theme.fg1
                readOnly: true
                selectByMouse: true
                selectedTextColor: "white"
                selectionColor: Theme.accent
                persistentSelection: false
                onLinkActivated: (link) => {
                    // Intercept internal scheme; everything else goes through
                    // LinkOpener (scheme allowlist + spoofed-text check).
                    if (link === "bsfchat://spoiler") {
                        bubble.spoilersRevealed = true;
                    } else if (link.indexOf("bsfchat://channel/") === 0) {
                        bubble.channelLinkClicked(
                            link.substring("bsfchat://channel/".length));
                    } else if (link.indexOf("bsfchat://message/") === 0) {
                        bubble.messageLinkClicked(link);
                    } else if (link.indexOf("bsfchat://user/") === 0) {
                        // Strip the scheme prefix; the anchor's text was
                        // the display name. We don't have it here, so pass
                        // the user id for both and let the profile card
                        // resolve the name.
                        var uid = decodeURIComponent(
                            link.substring("bsfchat://user/".length));
                        bubble.userLinkClicked(uid, uid);
                    } else {
                        // The markup on screen — after a reveal that is
                        // revealedBody, where a link inside a spoiler is
                        // visible; formattedBody has it hidden, and the
                        // spoofed-link check could not see its text.
                        linkOpener.open(link, bubble.spoilersRevealed
                                              && bubble.revealedBody !== ""
                                              ? bubble.revealedBody : bubble.formattedBody);
                    }
                }
                MouseArea {
                    anchors.fill: parent
                    acceptedButtons: Qt.NoButton
                    cursorShape: parent.hoveredLink ? Qt.PointingHandCursor : Qt.IBeamCursor
                }
            }

            // Link previews — OpenGraph-style unfurl cards for any
            // URLs in the body. Cap at 2 so a message full of links
            // doesn't produce a wall of previews. Each LinkPreview
            // self-hides if the target page has no usable metadata.
            Repeater {
                model: bubble._previewUrls
                delegate: LinkPreview {
                    Layout.topMargin: 4
                    // Up to its natural 420 (video 480) and no wider than the
                    // column: at a fixed width it ran past the edge of a
                    // narrow window or a phone.
                    Layout.fillWidth: true
                    Layout.maximumWidth: implicitWidth
                    url: modelData
                }
            }

            // Reaction chips: one per unique emoji + a trailing "+" chip that
            // The first reaction is added exclusively from the hover bar's
            // smiley button; this row only appears once at least one
            // reaction exists, so a message with none stays visually quiet.
            Flow {
                id: reactionsFlow
                Layout.fillWidth: true
                Layout.topMargin: (bubble.reactions && bubble.reactions.length > 0) ? 4 : 0
                spacing: 4
                visible: bubble.reactions && bubble.reactions.length > 0

                Repeater {
                    model: bubble.reactions
                    delegate: Rectangle {
                        id: chip
                        property var entry: modelData
                        property bool reacted: entry && entry.reacted === true
                        // A chip is a toggle, so it declares checkable /
                        // checked rather than flipping its label between
                        // "React" and "Unreact" — docs/accessibility.md
                        // §5. The count goes in the name because there is
                        // no attribute for it.
                        Accessible.role: Accessible.CheckBox
                        Accessible.checkable: true
                        Accessible.checked: chip.reacted
                        Accessible.name: qsTr("%1 reaction, %n so far", "",
                                              chip.entry ? chip.entry.count : 0)
                                           .arg(chip.entry ? chip.entry.emoji : "")
                        Accessible.description: chip.reacted
                            ? qsTr("You reacted. Activate to take it back.")
                            : qsTr("Activate to react with this.")
                        Accessible.onToggleAction: if (chip.entry)
                            bubble.reactionToggled(bubble.eventId, chip.entry.emoji)
                        Accessible.onPressAction: if (chip.entry)
                            bubble.reactionToggled(bubble.eventId, chip.entry.emoji)
                        height: 22
                        width: chipRow.implicitWidth + 14
                        // r5 per SPEC — pill-ish rounded tag.
                        radius: Theme.r5
                        // Three-state fill: reacted (accent-tinted), hover
                        // (slightly brighter neutral), rest (bg3).
                        color: {
                            if (chip.reacted) {
                                return chipMouse.containsMouse
                                    ? Qt.rgba(Theme.accent.r, Theme.accent.g,
                                              Theme.accent.b, 0.32)
                                    : Qt.rgba(Theme.accent.r, Theme.accent.g,
                                              Theme.accent.b, 0.22);
                            }
                            return chipMouse.containsMouse ? Theme.bg4 : Theme.bg3;
                        }
                        border.width: 1
                        border.color: chip.reacted ? Theme.accent
                                                   : chipMouse.containsMouse
                                                     ? Theme.fg3
                                                     : Theme.line
                        Behavior on color       { ColorAnimation { duration: Theme.motion.fastMs } }
                        Behavior on border.color { ColorAnimation { duration: Theme.motion.fastMs } }

                        Row {
                            id: chipRow
                            anchors.centerIn: parent
                            spacing: 5
                            Text {
                                textFormat: Text.PlainText
                                text: entry ? entry.emoji : ""
                                Accessible.ignored: true
                                font.family: Theme.fontSans
                                font.pixelSize: 13
                                anchors.verticalCenter: parent.verticalCenter
                            }
                            Text {
                                textFormat: Text.PlainText
                                text: entry ? entry.count : 0
                                Accessible.ignored: true
                                font.family: Theme.fontMono
                                font.pixelSize: 11
                                font.weight: chip.reacted
                                             ? Theme.fontWeight.semibold
                                             : Theme.fontWeight.medium
                                color: chip.reacted ? Theme.fg0 : Theme.fg2
                                anchors.verticalCenter: parent.verticalCenter
                            }
                        }

                        MouseArea {
                            id: chipMouse
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: {
                                if (!entry) return;
                                bubble.reactionToggled(bubble.eventId, entry.emoji);
                            }
                        }

                        // Tooltip lists who reacted. Resolves each userId
                        // through the shared sender display-name map so
                        // the strings match what people see everywhere
                        // else. Our own reaction surfaces as "you" for
                        // extra self-recognition.
                        // Plain text: these are other people's display
                        // names and their chosen emoji keys, and a ToolTip's
                        // own Text would render `<img src=…>` in one as a
                        // fetch from every client that hovers the chip.
                        PlainToolTip {
                            visible: chipMouse.containsMouse
                                     && chip.width > 0
                            delay: 500
                            text: {
                                if (!entry) return "";
                                var ids = entry.userIds || [];
                                if (ids.length === 0) return entry.emoji;
                                var names = [];
                                var ownId = serverManager.activeServer
                                            ? serverManager.activeServer.userId : "";
                                for (var i = 0; i < Math.min(ids.length, 6); ++i) {
                                    if (ids[i] === ownId) {
                                        names.push("you");
                                    } else if (serverManager.activeServer
                                               && serverManager.activeServer.memberListModel) {
                                        var n = serverManager.activeServer
                                            .memberListModel.displayNameForUser(ids[i]);
                                        names.push(n && n.length > 0 ? n : ids[i]);
                                    } else {
                                        names.push(ids[i]);
                                    }
                                }
                                var more = ids.length - names.length;
                                var list = names.join(", ");
                                if (more > 0) list += " and " + more + " more";
                                return list + " reacted with " + entry.emoji;
                            }
                        }
                    }
                }

            }

            // Thread indicator: "3 replies" under a thread root, opening the
            // thread. There was none — a thread was findable only through
            // the context menu of the right message.
            Rectangle {
                id: threadChip
                readonly property bool shown: bubble.threadReplyCount > 0
                    && (bubble.threadRootId === "" || bubble.threadRootId === bubble.eventId)
                visible: shown
                Layout.topMargin: shown ? 4 : 0
                Layout.preferredHeight: shown ? 24 : 0
                Layout.preferredWidth: threadChipRow.implicitWidth + 16
                radius: Theme.r5
                color: threadChipMouse.containsMouse || activeFocus ? Theme.bg3 : "transparent"
                border.width: 1
                border.color: threadChipMouse.containsMouse || activeFocus ? Theme.accent : Theme.line
                activeFocusOnTab: shown
                Accessible.role: Accessible.Button
                Accessible.name: qsTr("%n reply(s) in thread", "", bubble.threadReplyCount)
                Accessible.description: qsTr("Open the thread")
                Accessible.onPressAction: bubble.threadOpenRequested(bubble.eventId)
                Keys.onReturnPressed: bubble.threadOpenRequested(bubble.eventId)
                Keys.onSpacePressed: bubble.threadOpenRequested(bubble.eventId)
                Row {
                    id: threadChipRow
                    anchors.centerIn: parent
                    spacing: 6
                    Icon { name: "forward"; size: 12; color: Theme.accent
                           anchors.verticalCenter: parent.verticalCenter }
                    Text {
                        textFormat: Text.PlainText
                        text: qsTr("%n reply(s)", "", bubble.threadReplyCount)
                        Accessible.ignored: true
                        color: Theme.accent
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.xs
                        font.weight: Theme.fontWeight.semibold
                        anchors.verticalCenter: parent.verticalCenter
                    }
                }
                MouseArea {
                    id: threadChipMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: bubble.threadOpenRequested(bubble.eventId)
                }
            }
        }
    }

    function formatFileSize(bytes) {
        if (bytes < 1024) return bytes + " B";
        if (bytes < 1024 * 1024) return (bytes / 1024).toFixed(1) + " KB";
        if (bytes < 1024 * 1024 * 1024) return (bytes / (1024 * 1024)).toFixed(1) + " MB";
        return (bytes / (1024 * 1024 * 1024)).toFixed(1) + " GB";
    }

    // Reaction picker reachable from both the hover-bar smile-plus
    // button (desktop) and the context menu's "Add reaction" entry
    // (both platforms, but mobile relies on it). The picker itself is ONE
    // shared instance in MessageView — an EmojiPicker is a GridView over the
    // whole emoji table, and every row used to build its own. The row only
    // asks for it; MessageView opens it, remembers which event it is for, and
    // routes the pick through the same toggleReaction a chip click uses.
    // `reactPickerOpen` is MessageView telling the row the shared picker is
    // currently open for it, so the hover button keeps its pressed look.
    signal reactPickerRequested(string eventId)
    property bool reactPickerOpen: false
    function openReactPicker() {
        bubble.reactPickerRequested(bubble.eventId);
    }

    // Mobile text-selection sheet. Opened from the "Select text"
    // context-menu entry. Renders the raw message body inside a
    // TextEdit with mobile-native selection handles so the user
    // can Android-copy part of a message rather than all of it.
    // Built on first use, like the menus (see openTextSelectionSheet).
    Component {
        id: textSelectionSheetComponent
    Popup {
        id: textSelectionSheet
        parent: Overlay.overlay
        anchors.centerIn: Overlay.overlay
        width: parent ? parent.width - 32 : 320
        height: parent ? Math.min(parent.height * 0.6, 480) : 360
        modal: true
        padding: Theme.sp.s4
        background: Rectangle {
            color: Theme.bg1
            radius: Theme.r3
            border.color: Theme.line
            border.width: 1
        }

        ColumnLayout {
            anchors.fill: parent
            spacing: Theme.sp.s3
            Text {
                Accessible.role: Accessible.StaticText
                Accessible.name: qsTr("Select text")
                text: qsTr("Select text")
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.md
                font.weight: Theme.fontWeight.semibold
                color: Theme.fg0
            }
            Flickable {
                Layout.fillWidth: true
                Layout.fillHeight: true
                contentWidth: width
                contentHeight: bodyEdit.contentHeight + 8
                clip: true
                TextEdit {
                    id: bodyEdit
                    width: parent.width
                    text: bubble.body
                    wrapMode: TextEdit.Wrap
                    readOnly: true
                    selectByMouse: true
                    selectByKeyboard: true
                    persistentSelection: true
                    color: Theme.fg0
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.base
                }
            }
            RowLayout {
                Layout.alignment: Qt.AlignRight
                spacing: Theme.sp.s3

                // Quick "Copy all" — Android's selection handles in
                // a readonly TextEdit are reliable but not always
                // obvious on first use. An explicit button gives
                // new users a clear affordance.
                Button {
                    text: qsTr("Copy")
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Copy")
                    Accessible.description: qsTr("Copies the selection, or the whole message if nothing is selected")
                    Accessible.onPressAction: copyAllButton.clicked()
                    id: copyAllButton
                    onClicked: {
                        var toCopy = bodyEdit.selectedText.length > 0
                            ? bodyEdit.selectedText : bubble.body;
                        if (serverManager)
                            serverManager.copyToClipboard(toCopy);
                        if (typeof haptics !== "undefined") haptics.tick();
                        textSelectionSheet.close();
                    }
                    contentItem: Text {
                        textFormat: Text.PlainText
                        text: parent.text
                        color: Theme.fg0
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.base
                        font.weight: Theme.fontWeight.medium
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                    }
                    background: Rectangle {
                        color: parent.hovered ? Theme.bg3 : Theme.bg2
                        border.color: Theme.line
                        border.width: 1
                        radius: Theme.r2
                        implicitWidth: 88
                        implicitHeight: 40
                    }
                }

                Button {
                    id: selectionDoneButton
                    text: qsTr("Done")
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Done")
                    Accessible.description: qsTr("Closes the text selection sheet")
                    Accessible.onPressAction: selectionDoneButton.clicked()
                    onClicked: textSelectionSheet.close()
                    contentItem: Text {
                        textFormat: Text.PlainText
                        text: parent.text
                        color: Theme.onAccent
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.base
                        font.weight: Theme.fontWeight.semibold
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                    }
                    background: Rectangle {
                        color: parent.hovered ? Theme.accentDim : Theme.accent
                        radius: Theme.r2
                        implicitWidth: 88
                        implicitHeight: 40
                    }
                }
            }
        }
    }
    }

    // The send failed. The row stays where it is — the text is not lost and
    // it is obvious WHICH message did not go — with a quiet marker rather
    // than a dialog.
    Rectangle {
        visible: bubble.deliveryState === 2
        anchors.left: parent.left
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        width: 2
        color: Theme.danger
        Accessible.ignored: true
    }

    // "Not sent · Retry · Discard". Retry re-sends the row the way it was
    // sent (reply, thread, /me); Discard drops it. Both used to be missing,
    // so a failed message sat there with no way to send or remove it.
    Row {
        visible: bubble.deliveryState === 2
        anchors.right: parent.right
        anchors.rightMargin: Theme.sp.s3
        anchors.top: parent.top
        spacing: Theme.sp.s3
        z: 2
        Text {
            textFormat: Text.PlainText
            text: bubble.failureReason !== ""
                ? qsTr("Not sent: %1").arg(bubble.failureReason)
                : qsTr("Not sent")
            // Already the last clause of the bubble's sentence.
            Accessible.ignored: true
            color: Theme.danger
            font.family: Theme.fontSans
            font.pixelSize: Theme.fontSize.xs
            anchors.verticalCenter: parent.verticalCenter
            // A long reason must not push Retry and Discard off the bubble.
            width: Math.min(implicitWidth, bubble.width * 0.6)
            elide: Text.ElideRight
            maximumLineCount: 1
        }
        Repeater {
            model: bubble.localId !== "" ? [
                { label: qsTr("Retry"), retry: true },
                { label: qsTr("Discard"), retry: false }
            ] : []
            delegate: Text {
                required property var modelData
                text: modelData.label
                textFormat: Text.PlainText
                color: echoActionMouse.containsMouse || activeFocus ? Theme.fg0 : Theme.accent
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.xs
                font.underline: echoActionMouse.containsMouse || activeFocus
                anchors.verticalCenter: parent ? parent.verticalCenter : undefined
                activeFocusOnTab: true
                Accessible.role: Accessible.Button
                Accessible.name: modelData.retry ? qsTr("Retry sending")
                                                 : qsTr("Discard unsent message")
                Accessible.onPressAction: _fire()
                Keys.onReturnPressed: _fire()
                Keys.onSpacePressed: _fire()
                function _fire() {
                    if (modelData.retry) bubble.retryRequested(bubble.localId);
                    else bubble.discardRequested(bubble.localId);
                }
                MouseArea {
                    id: echoActionMouse
                    anchors.fill: parent
                    anchors.margins: Theme.isMobile ? -10 : -2
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: parent._fire()
                }
            }
        }
    }
}
