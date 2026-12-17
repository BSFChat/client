import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import BSFChat

// Bot management — the "Bots" page of Server Settings.
//
// A pane rather than a popup of its own, because Server Settings IS the modal
// this belongs in: bots are server-scope accounts governed by a server-scope
// permission, and every other thing in that category (roles, members, bans)
// is a page here. Opening a second modal on top of the first to manage them
// would put the bot list somewhere the admin cannot reach from the roles
// editor they just granted MANAGE_BOTS in.
//
// Everything with a decision in it lives in BotAdminModel (C++, unit-tested).
// This file is bindings: it renders `botAdminModel.bots`, calls four
// Q_INVOKABLEs, and owns exactly one piece of state of its own — the id
// awaiting deactivation confirmation.
//
// ─────────────────────────── the token ───────────────────────────
//
// A bot's access token exists outside the server for the length of one
// reply. It is shown in the banner below and nowhere else. Nothing in this
// file may console.log it, put it in a ToolTip that outlives the banner, or
// write it anywhere that persists — the client mirrors console output into a
// rotating log file on disk and QSettings is plain text on every platform we
// ship. The clipboard is the one export, because it is the one the operator
// explicitly asked for by clicking Copy.
Item {
    id: botPane

    Accessible.role: Accessible.Pane
    Accessible.name: qsTr("Bots")

    readonly property var _server: serverManager.activeServer
    readonly property var _model: _server ? _server.botAdminModel : null
    // Re-evaluated on every permission tick, the same way every other
    // permission-gated surface in this popup does it: a role edit that grants
    // MANAGE_BOTS must open this page without a reconnect.
    readonly property int _gen: _server ? _server.permissionsGeneration : 0
    readonly property bool _mayManage: {
        _gen;
        return !!_server && _server.canManageBots();
    }

    // The bot the confirmation dialog is currently asking about. Empty when
    // no confirmation is up. Held here rather than on the delegate because
    // `bots` is a QVariantList snapshot that is replaced wholesale on every
    // refresh — the delegate holding the state can be destroyed out from
    // under an open dialog, which is the same trap D-M4 describes for the
    // role editor's scratch state further up this file's sibling.
    property string pendingDeactivateId: ""

    // Populate on first reveal and whenever the admin comes back to the page.
    // Not on construction: the pane is built with the rest of Server Settings
    // for every user, and a member without MANAGE_BOTS would issue a request
    // that can only ever 403.
    onVisibleChanged: {
        if (visible && _mayManage && _model) _model.refresh();
        // And put the create field back to the prefix. The field's `text`
        // starts as a binding on it, but the first keystroke replaces that
        // binding with a plain value — so without this, the pane reopens
        // holding whatever half-typed name was abandoned last time, which is
        // the one state where the prefix can be missing and nothing says so.
        if (visible) localpartField.resetToPrefix();
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: Theme.sp.s7 * 2
        spacing: Theme.sp.s7

        RowLayout {
            Layout.fillWidth: true
            Text {
                text: "Bots"
                Accessible.ignored: true
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.xxl
                font.weight: Theme.fontWeight.semibold
                font.letterSpacing: Theme.trackTight.xxl
                color: Theme.fg0
                Layout.fillWidth: true
            }
            // Manual refresh. The list has no push channel — bots do not
            // arrive through /sync — so a second admin creating one is
            // invisible here until something asks again.
            Button {
                id: refreshBtn
                Accessible.role: Accessible.Button
                Accessible.name: qsTr("Refresh bot list")
                Accessible.onPressAction: if (refreshBtn.enabled) refreshBtn.clicked()
                visible: botPane._mayManage
                enabled: botPane._model && !botPane._model.busy
                implicitHeight: Theme.controlHeight.sm
                contentItem: Text {
                    text: "Refresh"
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.sm
                    color: refreshBtn.enabled ? Theme.fg1 : Theme.fg3
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                }
                background: Rectangle {
                    implicitWidth: 88
                    radius: Theme.r2
                    color: refreshBtn.hovered ? Theme.bg3 : "transparent"
                    border.color: Theme.line
                    border.width: 1
                }
                onClicked: botPane._model.refresh()
            }
        }
        Rectangle {
            Layout.fillWidth: true
            // Layout.preferredHeight, not height: a plain `height` on a
            // layout-managed item is undefined behaviour (qmllint flags it),
            // even though it happens to work for the sibling rules elsewhere
            // in Server Settings.
            Layout.preferredHeight: 1
            color: Theme.line
            Accessible.ignored: true
        }

        // ── No permission ─────────────────────────────────────────────────
        //
        // Shown rather than hiding the nav row, so a server owner who has not
        // granted themselves MANAGE_BOTS can find out that bots exist and
        // what to do about it. Naming the permission is the whole value of
        // this state — "you don't have permission" alone sends people to
        // support.
        ColumnLayout {
            Layout.fillWidth: true
            visible: !botPane._mayManage
            spacing: Theme.sp.s3
            InfoBanner {
                icon: "lock"
                text: "You need the \"Manage bots\" permission to create or manage bot accounts on this server. An administrator can grant it to one of your roles in the Roles tab."
            }
            Item { Layout.fillHeight: true }
        }

        // ── The one-time token banner ─────────────────────────────────────
        //
        // Accent-bordered and unmissable on purpose. It does not auto-dismiss,
        // does not time out, and is not cleared by the list refresh that lands
        // underneath it a moment later: the only way out is the button, which
        // is labelled with what the operator is asserting when they press it.
        Rectangle {
            Layout.fillWidth: true
            visible: botPane._mayManage && !!botPane._model
                     && botPane._model.hasIssuedToken
            Layout.preferredHeight: tokenColumn.implicitHeight + Theme.sp.s5 * 2
            radius: Theme.r2
            color: Qt.rgba(Theme.accent.r, Theme.accent.g, Theme.accent.b, 0.10)
            border.color: Theme.accent
            border.width: 1
            // Names the banner, not its contents: the token itself is the
            // TextEdit's value and must never be copied into a spoken label.
            Accessible.role: Accessible.AlertMessage
            Accessible.name: botPane._model && botPane._model.issuedTokenIsRotation
                ? qsTr("New token for %1").arg(
                      botPane._model.displayNameFor(botPane._model.issuedTokenUserId))
                : qsTr("Bot created — here is its token")

            ColumnLayout {
                id: tokenColumn
                anchors.fill: parent
                anchors.margins: Theme.sp.s5
                spacing: Theme.sp.s3

                RowLayout {
                    Layout.fillWidth: true
                    spacing: Theme.sp.s3
                    Icon { name: "lock"; size: 16; color: Theme.accent
                           Layout.alignment: Qt.AlignVCenter }
                    Text {
                        Layout.fillWidth: true
                        textFormat: Text.PlainText
                        text: botPane._model && botPane._model.issuedTokenIsRotation
                            ? "New token for " + (botPane._model
                                  ? botPane._model.displayNameFor(botPane._model.issuedTokenUserId)
                                  : "")
                            : "Bot created — here is its token"
                        Accessible.ignored: true
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.lg
                        font.weight: Theme.fontWeight.semibold
                        color: Theme.fg0
                        wrapMode: Text.WordWrap
                    }
                }

                Text {
                    Layout.fillWidth: true
                    textFormat: Text.PlainText
                    // The two cases genuinely differ and an operator acts on
                    // the difference: after a rotation something is already
                    // broken and needs the new value, whereas after a create
                    // nothing is deployed yet.
                    text: botPane._model && botPane._model.issuedTokenIsRotation
                        ? "This is the only time this token is shown. The bot's previous token stopped working the moment this one was issued — anything running with it is signed out until you update it."
                        : "This is the only time this token is shown. The server keeps no copy you can read back. If you lose it, the only way to recover is to rotate, which invalidates whatever you have already deployed."
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.sm
                    color: Theme.fg1
                    wrapMode: Text.WordWrap
                }

                // The value itself. Read-only and selectable so it can be
                // taken by keyboard as well as by the button; `TextEdit` with
                // no write path rather than a TextField, so there is no
                // editable buffer holding a credential.
                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: Math.max(Theme.controlHeight.md,
                                                     tokenText.implicitHeight + Theme.sp.s3 * 2)
                    radius: Theme.r2
                    color: Theme.bg0
                    border.color: Theme.line
                    border.width: 1
                    TextEdit {
                        id: tokenText
                        anchors.fill: parent
                        anchors.margins: Theme.sp.s3
                        text: botPane._model ? botPane._model.issuedToken : ""
                        readOnly: true
                        selectByMouse: true
                        Accessible.role: Accessible.EditableText
                        Accessible.name: qsTr("Bot access token")
                        wrapMode: TextEdit.WrapAnywhere
                        font.family: Theme.fontMono
                        font.pixelSize: Theme.fontSize.sm
                        color: Theme.fg0
                        verticalAlignment: TextEdit.AlignVCenter
                    }
                }

                RowLayout {
                    Layout.fillWidth: true
                    spacing: Theme.sp.s3

                    Button {
                        id: copyTokenBtn
                        implicitHeight: Theme.controlHeight.sm
                        // Flips to a confirmation for a moment. A copy button
                        // that does nothing visible is one an operator presses
                        // twice and then distrusts — and distrusting this one
                        // means dismissing the banner to "try again", which
                        // destroys the token.
                        property bool copied: false
                        // Stable name: it must not flip to "Copied", which is
                        // a transient label, not what the control is.
                        Accessible.role: Accessible.Button
                        Accessible.name: qsTr("Copy token to clipboard")
                        Accessible.description: qsTr("This token is not shown again")
                        Accessible.onPressAction: copyTokenBtn.clicked()
                        contentItem: RowLayout {
                            spacing: Theme.sp.s2
                            Icon {
                                name: copyTokenBtn.copied ? "check" : "copy"
                                size: 14; color: Theme.onAccent
                                Layout.leftMargin: Theme.sp.s3
                                Layout.alignment: Qt.AlignVCenter
                            }
                            Text {
                                textFormat: Text.PlainText
                                text: copyTokenBtn.copied ? "Copied" : "Copy token"
                                font.family: Theme.fontSans
                                font.pixelSize: Theme.fontSize.sm
                                font.weight: Theme.fontWeight.semibold
                                color: Theme.onAccent
                                Layout.rightMargin: Theme.sp.s3
                                Layout.alignment: Qt.AlignVCenter
                            }
                        }
                        background: Rectangle {
                            radius: Theme.r2
                            color: copyTokenBtn.hovered ? Theme.accentDim : Theme.accent
                        }
                        onClicked: {
                            // Straight from the model to the clipboard. Not
                            // via a local property: a copy held in QML is a
                            // copy that outlives dismissToken().
                            serverManager.copyToClipboard(botPane._model.issuedToken);
                            copied = true;
                            copiedResetTimer.restart();
                        }
                        Timer {
                            id: copiedResetTimer
                            interval: 1600
                            onTriggered: copyTokenBtn.copied = false
                        }
                    }

                    Button {
                        id: dismissTokenBtn
                        Accessible.role: Accessible.Button
                        Accessible.name: qsTr("Hide token")
                        Accessible.description: qsTr("Hides the token for good. It cannot be shown again; recovering means rotating it.")
                        Accessible.onPressAction: dismissTokenBtn.clicked()
                        implicitHeight: Theme.controlHeight.sm
                        contentItem: Text {
                            text: "I've saved it — hide"
                            font.family: Theme.fontSans
                            font.pixelSize: Theme.fontSize.sm
                            color: Theme.fg1
                            horizontalAlignment: Text.AlignHCenter
                            verticalAlignment: Text.AlignVCenter
                        }
                        background: Rectangle {
                            implicitWidth: 170
                            radius: Theme.r2
                            color: dismissTokenBtn.hovered ? Theme.bg3 : "transparent"
                            border.color: Theme.line
                            border.width: 1
                        }
                        onClicked: {
                            copyTokenBtn.copied = false;
                            botPane._model.dismissToken();
                        }
                    }
                    Item { Layout.fillWidth: true }
                }
            }
        }

        // ── Error line ────────────────────────────────────────────────────
        InfoBanner {
            visible: botPane._mayManage && !!botPane._model
                     && botPane._model.errorText.length > 0
            icon: "x"
            tint: Theme.danger
            text: botPane._model ? botPane._model.errorText : ""
        }

        // ── Create ────────────────────────────────────────────────────────
        ColumnLayout {
            Layout.fillWidth: true
            visible: botPane._mayManage
            spacing: Theme.sp.s3

            Text {
                text: "ADD A BOT"
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.xs
                font.weight: Theme.fontWeight.semibold
                font.letterSpacing: Theme.trackWidest.xs
                color: Theme.fg3
            }

            // One row on a desktop, a stack on a phone: two 180 pt fields,
            // a third and the button do not fit a phone pane side by side.
            GridLayout {
                Layout.fillWidth: true
                columns: Theme.isMobile ? 1 : 4
                columnSpacing: Theme.sp.s3
                rowSpacing: Theme.sp.s3

                component BotField: TextField {
                    id: botFieldRoot
                    color: Theme.fg0
                    font.family: Theme.fontSans
                    font.pixelSize: Theme.fontSize.md
                    leftPadding: Theme.sp.s4
                    rightPadding: Theme.sp.s4
                    topPadding: Theme.sp.s3
                    bottomPadding: Theme.sp.s3
                    background: Rectangle {
                        color: Theme.bg0
                        radius: Theme.r2
                        // Through the component's own id, not `parent`: the
                        // background's parent IS the control, but saying so
                        // explicitly survives anyone reparenting it.
                        border.color: botFieldRoot.activeFocus ? Theme.accent : Theme.line
                        border.width: 1
                    }
                }

                BotField {
                    id: localpartField
                    Accessible.role: Accessible.EditableText
                    Accessible.name: qsTr("Bot username")
                    Accessible.description: localpartField.problem.length > 0
                        ? localpartField.problem
                        : qsTr("Keeps the %1 prefix").arg(
                              botPane._model ? botPane._model.localpartPrefix : "")
                    Layout.preferredWidth: Theme.isMobile ? -1 : 180
                    Layout.fillWidth: Theme.isMobile
                    // Prefilled, not merely hinted. `bot_` is mandatory
                    // server-side (protocol bot::kLocalpartPrefix) and it is
                    // the one rule an operator has no way to guess: in the
                    // 2026-09-20 incident a server owner typed a bare name,
                    // got a 400 about a prefix nothing had mentioned, and had
                    // no idea the field wanted something different from every
                    // other username field he had ever filled in. Starting
                    // the field at the prefix makes the rule a thing you can
                    // SEE rather than a thing you can be told off about.
                    //
                    // The value comes from the model, which reads the
                    // protocol header — not a "bot_" literal here, which is
                    // how a client ends up prefilling a prefix the server
                    // stopped requiring.
                    text: botPane._model ? botPane._model.localpartPrefix : ""
                    placeholderText: botPane._model
                        ? botPane._model.localpartPrefix + "deploy" : "username"
                    // The server owns the real rule; this is the same check
                    // BotAdminModel.localpartError applies, asked here on
                    // every keystroke so Create can be disabled rather than
                    // attempted. Asking C++ keeps one copy of the grammar.
                    readonly property string problem:
                        text.length === 0 ? ""
                        : (botPane._model ? botPane._model.validateLocalpart(text) : "")

                    // Put the caret after the prefix on first focus rather
                    // than selecting the whole field, so typing does not wipe
                    // the thing we just prefilled. Only when the field still
                    // holds exactly the prefix — someone coming back to edit
                    // a longer name they already typed keeps their caret.
                    onActiveFocusChanged: {
                        if (activeFocus && botPane._model
                                && text === botPane._model.localpartPrefix) {
                            deselect();
                            cursorPosition = text.length;
                        }
                    }

                    // Reset to the prefix, not to empty: the field's job
                    // after a create is to be ready for the next bot, and an
                    // empty box would put the operator back in front of the
                    // same unguessable rule.
                    function resetToPrefix() {
                        text = botPane._model ? botPane._model.localpartPrefix : "";
                        cursorPosition = text.length;
                    }
                }
                BotField {
                    id: botNameField
                    Accessible.role: Accessible.EditableText
                    Accessible.name: qsTr("Bot display name")
                    Layout.preferredWidth: Theme.isMobile ? -1 : 180
                    Layout.fillWidth: Theme.isMobile
                    placeholderText: "Display name"
                }
                BotField {
                    id: botDescField
                    Accessible.role: Accessible.EditableText
                    Accessible.name: qsTr("What the bot is for")
                    Layout.fillWidth: true
                    placeholderText: "What is it for? (optional)"
                }

                Button {
                    id: createBotBtn
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Create bot")
                    Accessible.description: qsTr("Creates the account and shows its access token once")
                    Accessible.onPressAction: if (createBotBtn.enabled) createBotBtn.clicked()
                    implicitHeight: Theme.controlHeight.md
                    // `problem` carries the whole rule now, including "the
                    // prefix on its own is not a name" — which the old
                    // `text.length > 0` test could not express once the field
                    // starts out non-empty.
                    enabled: !!botPane._model && !botPane._model.busy
                             && localpartField.problem.length === 0
                    contentItem: RowLayout {
                        spacing: Theme.sp.s2
                        Icon {
                            name: "plus"; size: 14
                            color: createBotBtn.enabled ? Theme.onAccent : Theme.fg3
                            Layout.leftMargin: Theme.sp.s3
                            Layout.alignment: Qt.AlignVCenter
                        }
                        Text {
                            text: "Create bot"
                            font.family: Theme.fontSans
                            font.pixelSize: Theme.fontSize.md
                            font.weight: Theme.fontWeight.semibold
                            color: createBotBtn.enabled ? Theme.onAccent : Theme.fg3
                            Layout.rightMargin: Theme.sp.s3
                            Layout.alignment: Qt.AlignVCenter
                        }
                    }
                    background: Rectangle {
                        radius: Theme.r2
                        color: !createBotBtn.enabled ? Theme.bg3
                             : createBotBtn.hovered ? Theme.accentDim : Theme.accent
                    }
                    onClicked: {
                        botPane._model.createBot(localpartField.text.trim(),
                                                 botNameField.text.trim(),
                                                 botDescField.text.trim());
                        // Cleared optimistically. A failure puts the reason in
                        // the error line above, and re-typing a rejected
                        // username is cheaper than an admin wondering whether
                        // the second click created a second bot.
                        localpartField.resetToPrefix();
                        botNameField.clear();
                        botDescField.clear();
                    }
                }
            }

            Text {
                Layout.fillWidth: true
                visible: localpartField.problem.length > 0
                textFormat: Text.PlainText
                text: localpartField.problem
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.xs
                color: Theme.danger
                wrapMode: Text.WordWrap
            }
            Text {
                Layout.fillWidth: true
                visible: localpartField.problem.length === 0
                textFormat: Text.PlainText
                // Says the rule out loud even when nothing is wrong. The
                // prefill shows the prefix; this says why it is there and what
                // else the server will insist on, so the grammar is readable
                // before a rejection rather than only after one.
                text: botPane._model
                    ? ("The bot gets its own account and an access token you'll see once. "
                       + "Its username keeps the \"" + botPane._model.localpartPrefix
                       + "\" prefix, is at most " + botPane._model.maxLocalpartLength
                       + " characters, and uses lowercase letters, digits, . _ - only.")
                    : "The bot gets its own account and an access token you'll see once."
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.xs
                color: Theme.fg3
                wrapMode: Text.WordWrap
            }
        }

        // ── The list ──────────────────────────────────────────────────────
        ListView {
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: botPane._mayManage
            clip: true
            spacing: 4
            Accessible.role: Accessible.List
            Accessible.name: qsTr("Bots on this server")
            ScrollBar.vertical: ThemedScrollBar { id: botScrollBar }
            model: botPane._model ? botPane._model.bots : []

            // Two different empty states — "nothing here" and "not asked
            // yet" look identical from an empty list, and showing the first
            // while the request is still in flight reads as a failure.
            Text {
                anchors.centerIn: parent
                width: parent.width - Theme.sp.s7 * 2
                visible: parent.count === 0
                textFormat: Text.PlainText
                text: (botPane._model && botPane._model.loaded)
                    ? "No bots on this server yet."
                    : "Loading bots…"
                horizontalAlignment: Text.AlignHCenter
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.md
                color: Theme.fg3
                wrapMode: Text.WordWrap
            }

            delegate: Rectangle {
                id: botRow
                width: (ListView.view ? ListView.view.width : 400)
                       - botScrollBar.reservedWidth
                height: 56
                radius: Theme.r2
                color: botRowMouse.containsMouse ? Theme.bg3 : Theme.bg2
                border.color: Theme.line
                border.width: 1
                // A deactivated bot is dimmed rather than removed — it still
                // exists, still owns its user id, and its old messages still
                // carry the badge.
                opacity: modelData.deactivated ? 0.55 : 1.0
                // One announcement for the row; the actions on it stay
                // separately reachable.
                Accessible.role: Accessible.ListItem
                Accessible.name: modelData.deactivated === true
                    ? qsTr("%1, deactivated").arg(modelData.displayName || modelData.userId)
                    : (modelData.displayName || modelData.userId)
                Accessible.description: modelData.description
                                        && modelData.description.length > 0
                    ? qsTr("%1. %2").arg(modelData.description).arg(modelData.userId)
                    : modelData.userId

                MouseArea {
                    id: botRowMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    // Hover tint only — no action behind it.
                    Accessible.ignored: true
                }

                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: Theme.sp.s5
                    anchors.rightMargin: Theme.sp.s3
                    spacing: Theme.sp.s4

                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 0

                        RowLayout {
                            Layout.fillWidth: true
                            spacing: Theme.sp.s2
                            Text {
                                textFormat: Text.PlainText
                                text: modelData.displayName || modelData.userId
                                Accessible.ignored: true
                                font.family: Theme.fontSans
                                font.pixelSize: Theme.fontSize.md
                                font.weight: Theme.fontWeight.semibold
                                color: Theme.fg0
                                elide: Text.ElideRight
                                Layout.fillWidth: true
                            }
                            BotBadge { Layout.alignment: Qt.AlignVCenter }
                            Text {
                                visible: modelData.deactivated === true
                                text: "DEACTIVATED"
                                Accessible.ignored: true
                                font.family: Theme.fontSans
                                font.pixelSize: 9
                                font.weight: Theme.fontWeight.bold
                                font.letterSpacing: 0.5
                                color: Theme.danger
                            }
                        }
                        Text {
                            Layout.fillWidth: true
                            textFormat: Text.PlainText
                            text: modelData.description && modelData.description.length > 0
                                ? modelData.description : modelData.userId
                            Accessible.ignored: true
                            font.family: modelData.description
                                         && modelData.description.length > 0
                                         ? Theme.fontSans : Theme.fontMono
                            font.pixelSize: Theme.fontSize.xs
                            color: Theme.fg3
                            elide: Text.ElideRight
                        }
                    }

                    // Copy the bot's user id — the value an operator actually
                    // needs to configure the thing at the other end, and the
                    // one piece of a bot's identity that IS safe to hand out.
                    Button {
                        id: copyIdBtn
                        Accessible.role: Accessible.Button
                        Accessible.name: qsTr("Copy user ID for %1")
                            .arg(modelData.displayName || modelData.userId)
                        Accessible.onPressAction: copyIdBtn.clicked()
                        implicitHeight: Theme.controlHeight.sm
                        implicitWidth: Theme.controlHeight.sm
                        ToolTip.visible: hovered
                        ToolTip.delay: 500
                        ToolTip.text: "Copy user ID"
                        contentItem: Icon {
                            name: "copy"; size: 14
                            color: copyIdBtn.hovered ? Theme.fg0 : Theme.fg2
                        }
                        background: Rectangle {
                            radius: Theme.r1
                            color: copyIdBtn.hovered ? Theme.bg1 : "transparent"
                        }
                        onClicked: serverManager.copyToClipboard(modelData.userId)
                    }

                    Button {
                        id: rotateBtn
                        Accessible.role: Accessible.Button
                        Accessible.name: qsTr("Rotate token for %1")
                            .arg(modelData.displayName || modelData.userId)
                        Accessible.description: qsTr("Issues a new token and immediately stops the old one working. Anything running with the old token is signed out.")
                        Accessible.onPressAction: if (rotateBtn.enabled) rotateBtn.clicked()
                        implicitHeight: Theme.controlHeight.sm
                        // Nothing to rotate for a deactivated bot (audit 3).
                        enabled: !!botPane._model && !botPane._model.busy
                                 && modelData.deactivated !== true
                        ToolTip.visible: hovered
                        ToolTip.delay: 500
                        ToolTip.text: "Issues a new token and immediately stops the old one working."
                        contentItem: Text {
                            text: "Rotate token"
                            font.family: Theme.fontSans
                            font.pixelSize: Theme.fontSize.sm
                            color: rotateBtn.enabled ? Theme.fg1 : Theme.fg3
                            horizontalAlignment: Text.AlignHCenter
                            verticalAlignment: Text.AlignVCenter
                        }
                        background: Rectangle {
                            implicitWidth: 112
                            radius: Theme.r2
                            color: rotateBtn.hovered ? Theme.bg1 : "transparent"
                            border.color: Theme.line
                            border.width: 1
                        }
                        // Confirmed: it signs out whatever runs with the old
                        // token, at once (audit 3).
                        onClicked: {
                            rotateConfirm.payload = modelData.userId;
                            rotateConfirm.title = qsTr("Rotate the token for %1?")
                                .arg(modelData.displayName || modelData.userId);
                            rotateConfirm.open();
                        }
                    }

                    Button {
                        id: deactivateBtn
                        Accessible.role: Accessible.Button
                        Accessible.name: qsTr("Deactivate %1")
                            .arg(modelData.displayName || modelData.userId)
                        Accessible.description: qsTr("Asks to confirm. The bot can then no longer sign in or post, and its user ID stays taken.")
                        Accessible.onPressAction: if (deactivateBtn.enabled) deactivateBtn.clicked()
                        implicitHeight: Theme.controlHeight.sm
                        implicitWidth: Theme.controlHeight.sm
                        // Hidden, not disabled, once the bot is off: the
                        // server call is idempotent so a second press is
                        // harmless, but offering it says the row is still
                        // actionable when it is not.
                        visible: modelData.deactivated !== true
                        enabled: !!botPane._model && !botPane._model.busy
                        ToolTip.visible: hovered
                        ToolTip.delay: 500
                        ToolTip.text: "Deactivate"
                        contentItem: Icon {
                            name: "x"; size: 14
                            color: deactivateBtn.hovered ? Theme.danger : Theme.fg2
                        }
                        background: Rectangle {
                            radius: Theme.r1
                            color: deactivateBtn.hovered
                                ? Qt.rgba(Theme.danger.r, Theme.danger.g,
                                          Theme.danger.b, 0.15)
                                : "transparent"
                        }
                        onClicked: {
                            botPane.pendingDeactivateId = modelData.userId;
                            deactivateConfirm.open();
                        }
                    }
                }
            }
        }
    }

    // ── Deactivate confirmation ───────────────────────────────────────────
    //
    // Same vocabulary as the kick/ban confirm in ServerSettings: bg1 + r3,
    // danger-tinted icon tile, ghost Cancel, filled destructive action.
    Popup {
        id: deactivateConfirm
        parent: Overlay.overlay
        anchors.centerIn: Overlay.overlay
        // Clamped: a bare 420 overflows a phone (as ConfirmDialog does).
        width: Math.min(420, (Overlay.overlay ? Overlay.overlay.width : 420) - 32)
        modal: true
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        padding: Theme.sp.s7
        onClosed: botPane.pendingDeactivateId = ""


        // Destructive confirmation: focus the way out, not the way through.
        onOpened: cancelDeactivateBtn.forceActiveFocus()

        background: Rectangle {
            color: Theme.bg1
            radius: Theme.r3
            border.color: Theme.line
            border.width: 1
        }

        contentItem: ColumnLayout {
            // On the contentItem: a Popup is not an Item, so Accessible on the
            // root reached no screen reader and logged a warning (audit 3).
            Accessible.role: Accessible.Dialog
            Accessible.name: qsTr("Deactivate %1?").arg(
                botPane._model ? botPane._model.displayNameFor(botPane.pendingDeactivateId)
                               : botPane.pendingDeactivateId)
            spacing: Theme.sp.s4

            RowLayout {
                Layout.fillWidth: true
                spacing: Theme.sp.s3
                Rectangle {
                    Layout.preferredWidth: 32
                    Layout.preferredHeight: Theme.controlHeight.sm
                    radius: Theme.r2
                    color: Qt.rgba(Theme.danger.r, Theme.danger.g, Theme.danger.b, 0.15)
                    Accessible.ignored: true
                    Icon { anchors.centerIn: parent; name: "x"; size: 16
                           color: Theme.danger }
                }
                Text {
                    Layout.fillWidth: true
                    textFormat: Text.PlainText
                    text: "Deactivate "
                          + (botPane._model
                             ? botPane._model.displayNameFor(botPane.pendingDeactivateId)
                             : botPane.pendingDeactivateId)
                          + "?"
                    Accessible.ignored: true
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
                // Says what actually happens, including the parts that do
                // NOT: an admin deciding whether to press this needs to know
                // the history stays and the id is not freed up.
                text: "Its token stops working immediately and it can no longer sign in or post. Messages it has already sent stay in their channels, and its user ID stays taken."
                font.family: Theme.fontSans
                font.pixelSize: Theme.fontSize.sm
                color: Theme.fg2
                wrapMode: Text.WordWrap
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: Theme.sp.s2
                spacing: Theme.sp.s3
                Item { Layout.fillWidth: true }

                Button {
                    id: cancelDeactivateBtn
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Cancel")
                    Accessible.description: qsTr("Leave the bot as it is")
                    Accessible.onPressAction: cancelDeactivateBtn.clicked()
                    implicitHeight: Theme.controlHeight.md
                    contentItem: Text {
                        text: "Cancel"
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.md
                        color: Theme.fg1
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                    }
                    background: Rectangle {
                        implicitWidth: 92
                        radius: Theme.r2
                        color: cancelDeactivateBtn.hovered ? Theme.bg3 : "transparent"
                        border.color: Theme.line
                        border.width: 1
                    }
                    onClicked: deactivateConfirm.close()
                }

                Button {
                    id: confirmDeactivateBtn
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Deactivate %1").arg(
                        botPane._model ? botPane._model.displayNameFor(botPane.pendingDeactivateId)
                                       : botPane.pendingDeactivateId)
                    Accessible.description: qsTr("Its token stops working immediately and it can no longer sign in or post. This cannot be undone from here.")
                    Accessible.onPressAction: confirmDeactivateBtn.clicked()
                    implicitHeight: Theme.controlHeight.md
                    contentItem: Text {
                        text: "Deactivate"
                        font.family: Theme.fontSans
                        font.pixelSize: Theme.fontSize.md
                        font.weight: Theme.fontWeight.semibold
                        color: "#ffffff"
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                    }
                    background: Rectangle {
                        implicitWidth: 120
                        radius: Theme.r2
                        color: confirmDeactivateBtn.hovered
                            ? Qt.darker(Theme.danger, 1.15) : Theme.danger
                    }
                    onClicked: {
                        // Read the id before close() clears it — onClosed
                        // fires synchronously from close().
                        var target = botPane.pendingDeactivateId;
                        deactivateConfirm.close();
                        if (botPane._model && target.length > 0)
                            botPane._model.deactivateBot(target);
                    }
                }
            }
        }
    }

    ConfirmDialog {
        id: rotateConfirm
        message: qsTr("A new token is issued and the old one stops working immediately. "
                      + "Anything running with the old token is signed out until you "
                      + "deploy the new one.")
        confirmText: qsTr("Rotate token")
        onConfirmed: (userId) => { if (botPane._model) botPane._model.rotateToken(userId); }
    }
}
