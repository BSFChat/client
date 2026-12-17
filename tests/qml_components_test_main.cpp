// Runner for the QML tests under tests/qml_components/ — the ones that
// instantiate REAL shipped components out of the BSFChat module.
//
// This is the target that the whole bsfchat-lib split exists for. Until the
// QML module moved off the executable and onto a static library, no test
// binary could `import BSFChat`, so every QML test under tests/qml/ is a
// hand-built REPLICA of the structure it means to check: the rules in
// qml/js/*.js get exercised, and whether the shipped .qml file actually reads
// those rules is asserted by grepping its source text in
// tests/test_qml_hygiene.cpp. A timeline-anchoring bug shipped through that
// gap.
//
// Here the component under test is the file that ships. Nothing is copied.
//
// WHAT THIS RUNNER HAS TO PROVIDE
//
// A shipped component is not a pure function; it expects the environment
// src/main.cpp builds around it. Two pieces of that, and only two, are needed
// to bring ConnectionBanner.qml up:
//
//   * the `AppSettings` QML SINGLETON, because qml/theme/Theme.qml binds
//     isDark/variant/accentHue/accessibility to it and every component in the
//     module reads Theme. main.cpp registers the real Settings here.
//   * the `serverManager` CONTEXT PROPERTY, which is what the banner reads
//     its four connection properties from and what its button calls.
//
// VoiceMemberChip.qml needs the same two and nothing else, plus three more
// members on the fake connection: `userId` (so a row can be recognised as
// ourselves), `micLevel` (a Q_PROPERTY, our own level) and `peerLevel(userId)`
// (a Q_INVOKABLE with a peerLevelChanged(userId) signal, everyone else's).
// Those three are the REAL shape of ServerConnection's level surface, and the
// shape is the point: an invokable plus a signal is not a binding dependency,
// which is precisely the trap the chip's `_levelGen` counter exists to avoid
// and which a property-only fake would hide.
//
// Both are stubbed rather than real, deliberately, and for different reasons:
//
//   * Settings' constructor builds a QMediaDevices on desktop to keep the
//     audio device lists live. That brings up Qt's multimedia backend, and
//     this machine's rule is that no test touches the microphone or camera
//     stack. FakeAppSettings answers the four properties Theme.qml reads,
//     with the real defaults from src/core/Settings.cpp, and the real
//     Theme.qml computes every colour from them.
//   * ServerManager/ServerConnection would need a server. The banner reads
//     four Q_PROPERTYs off the active connection and calls one method on the
//     manager; FakeServerManager has exactly that surface, with the same
//     names, types and NOTIFY-signal behaviour, so the binding dependency
//     tracking under test is the real thing.
//
// The stubs are the ENVIRONMENT. The component is not stubbed.
#include <QtQuickTest>

#include <QImage>
#include <QMap>
#include <QObject>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QString>
#include <QTimer>
#include <QHash>
#include <QSet>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

// The REAL timeline model, out of bsfchat-lib. Not a stub: the point of
// tst_messageview_real.qml is to measure what the shipped ListView does with
// a real row count, real delegate heights and the real countChanged /
// rowsInserted traffic a MessageModel emits. A QAbstractListModel stub would
// reproduce the row count and none of the timing, and the timing is where
// the bottom-anchor bug lived.
#include "model/MessageModel.h"
#include "util/MarkdownParser.h"

// The REAL member model, out of bsfchat-lib. MemberList.qml's rows are
// driven by it in production and are driven by it here — only the connection
// around it is substituted. Its speaking state is the thing under test in
// tests/qml_components/tst_memberlist_real.qml, so faking the model would
// have left nothing worth asserting.
#include "model/MemberListModel.h"

// The REAL blocked-users model: MessageBubble's senderBlocked binding reads
// `blockedUsersModel.users`, and a null here threw a TypeError per row.
#include "model/BlockedUsersModel.h"
// The REAL tinted-icon provider, registered as src/main.cpp does, so Icon.qml's
// image://tinted/… sources resolve instead of logging per icon.
#include "core/TintedIconProvider.h"

#include <bsfchat/Constants.h>
#include <bsfchat/MatrixTypes.h>

// A stand-in for src/net/ServerConnection.h, carrying only the four
// properties qml/js/ConnectionBanner.js reads. Writable from QML so a test
// case can drive the connection through its states and watch the real
// component react — the thing a replica cannot do at all.
//
// connectionStatus is the same int contract ServerConnection documents:
// 0 = disconnected, 1 = connected/syncing, 2 = reconnecting, 3 = expired.
class FakeServerConnection : public QObject
{
    Q_OBJECT
    Q_PROPERTY(int connectionStatus READ connectionStatus
               WRITE setConnectionStatus NOTIFY connectionStatusChanged)
    Q_PROPERTY(QString syncErrorMessage READ syncErrorMessage
               WRITE setSyncErrorMessage NOTIFY syncErrorMessageChanged)
    Q_PROPERTY(bool needsReauth READ needsReauth
               WRITE setNeedsReauth NOTIFY needsReauthChanged)
    Q_PROPERTY(bool reauthInProgress READ reauthInProgress
               WRITE setReauthInProgress NOTIFY reauthInProgressChanged)
    // The voice surface VoiceMemberChip reads. userId and micLevel are
    // Q_PROPERTYs on the real class too; peerLevel is deliberately NOT one.
    Q_PROPERTY(QString userId READ userId WRITE setUserId NOTIFY userIdChanged)
    Q_PROPERTY(float micLevel READ micLevel WRITE setMicLevel
               NOTIFY micLevelChanged)

    // ── the surface qml/components/MessageView.qml reads ───────────────
    //
    // Added for tests/qml_components/tst_messageview_real.qml. The banner
    // cases above do not touch any of it and are unaffected.
    //
    // `messageModel` hands out a REAL MessageModel (src/model/MessageModel.h,
    // already in bsfchat-lib). MessageView's whole scroll apparatus is
    // written against that class by name — it calls isPinnedToEnd,
    // scrollPolicy, restoreIndexForDivider and firstUnreadEventIdAfterTs on
    // it as Q_INVOKABLEs — so substituting a QAbstractListModel stub would
    // not merely be less real, it would not load.
    Q_PROPERTY(QObject* messageModel READ messageModel CONSTANT)
    Q_PROPERTY(QString activeRoomId READ activeRoomId
               WRITE setActiveRoomId NOTIFY activeRoomIdChanged)
    Q_PROPERTY(QString activeRoomName READ activeRoomName
               WRITE setActiveRoomName NOTIFY activeRoomNameChanged)
    Q_PROPERTY(QString activeRoomTopic READ activeRoomTopic
               WRITE setActiveRoomTopic NOTIFY activeRoomTopicChanged)
    Q_PROPERTY(QString typingDisplay READ typingDisplay
               WRITE setTypingDisplay NOTIFY typingDisplayChanged)
    Q_PROPERTY(QString serverUrl READ serverUrl CONSTANT)
    Q_PROPERTY(bool initialSyncComplete READ initialSyncComplete
               WRITE setInitialSyncComplete NOTIFY initialSyncCompleteChanged)
    Q_PROPERTY(QVariantList categorizedRooms READ categorizedRooms
               NOTIFY categorizedRoomsChanged)

    // ── the surface qml/components/MessageInput.qml adds ───────────────
    //
    // For tst_composer_send_real.qml. The byte budget is real: the composer's
    // `overLimit` binding is what disarms the send control, so a test that
    // wants to see the control refuse has to be able to move the limit.
    Q_PROPERTY(int maxMessageBytes READ maxMessageBytes CONSTANT)
    Q_PROPERTY(int permissionsGeneration READ permissionsGeneration
               NOTIFY permissionsGenerationChanged)
    Q_PROPERTY(QObject* memberListModel READ memberListModel CONSTANT)

    // ── the surface MemberList.qml reads ────────────────────────────────
    //
    // Added for tst_memberlist_real.qml. MemberList.qml (and the profile
    // card and role popup it declares) touch nothing outside this list and
    // `appSettings` — checked by grepping the three files for
    // `serverManager.activeServer.` — so this is the whole environment that
    // component needs, not a guess at one.
    //
    // memberListModel is the REAL MemberListModel. Everything else is a
    // constant or a recorder, because nothing else is under test.
    Q_PROPERTY(QObject* blockedUsersModel READ blockedUsersModel CONSTANT)
    Q_PROPERTY(QString userId READ userId WRITE setUserId NOTIFY userIdChanged)
    Q_PROPERTY(int botFlagsGeneration READ botFlagsGeneration
               NOTIFY permissionsGenerationChanged)
    Q_PROPERTY(int mediaTicketEpoch READ mediaTicketEpoch
               NOTIFY permissionsGenerationChanged)
    Q_PROPERTY(QVariantList serverRoles READ serverRoles CONSTANT)
    // canManageChannel / canManageRoles / canChangeNickname /
    // canManageNicknames are Q_INVOKABLEs on the real class (see below);
    // they were Q_PROPERTYs here, so every `s.canManageChannel(room)` threw
    // "is not a function".

    // ── messaging surface added with the r4 chat work ────────────────
    Q_PROPERTY(int pinnedGeneration READ pinnedGeneration CONSTANT)
    Q_PROPERTY(double maxUploadBytes READ maxUploadBytes CONSTANT)
    Q_PROPERTY(bool linkPreviewsEnabled READ linkPreviewsEnabled CONSTANT)
    Q_PROPERTY(bool linkPreviewsSupported READ linkPreviewsSupported CONSTANT)
    // ServerConnection::membersStatus — 0 ready, 1 loading, 2 failed. Writable
    // here so tst_memberlist_real can drive the list's empty states (U-4).
    Q_PROPERTY(int membersStatus READ membersStatus WRITE setMembersStatus
               NOTIFY membersStatusChanged)

public:
    using QObject::QObject;

    int connectionStatus() const { return m_status; }
    void setConnectionStatus(int v)
    {
        if (m_status == v) return;
        m_status = v;
        emit connectionStatusChanged();
    }

    QString syncErrorMessage() const { return m_syncError; }
    void setSyncErrorMessage(const QString& v)
    {
        if (m_syncError == v) return;
        m_syncError = v;
        emit syncErrorMessageChanged();
    }

    bool needsReauth() const { return m_needsReauth; }
    void setNeedsReauth(bool v)
    {
        if (m_needsReauth == v) return;
        m_needsReauth = v;
        emit needsReauthChanged();
    }

    bool reauthInProgress() const { return m_reauthInProgress; }
    void setReauthInProgress(bool v)
    {
        if (m_reauthInProgress == v) return;
        m_reauthInProgress = v;
        emit reauthInProgressChanged();
    }

    // ── MessageView's reads ────────────────────────────────────────────

    QObject* messageModel() const { return m_messageModel; }
    MessageModel* typedMessageModel() const { return m_messageModel; }

    QString activeRoomId() const { return m_activeRoomId; }
    void setActiveRoomId(const QString& v)
    {
        if (m_activeRoomId == v) return;
        m_activeRoomId = v;
        emit activeRoomIdChanged();
    }

    QString activeRoomName() const { return m_activeRoomName; }
    void setActiveRoomName(const QString& v)
    {
        if (m_activeRoomName == v) return;
        m_activeRoomName = v;
        emit activeRoomNameChanged();
    }

    QString activeRoomTopic() const { return m_activeRoomTopic; }
    void setActiveRoomTopic(const QString& v)
    {
        if (m_activeRoomTopic == v) return;
        m_activeRoomTopic = v;
        emit activeRoomTopicChanged();
    }

    QString typingDisplay() const { return m_typingDisplay; }
    void setTypingDisplay(const QString& v)
    {
        if (m_typingDisplay == v) return;
        m_typingDisplay = v;
        emit typingDisplayChanged();
    }

    QString serverUrl() const { return QStringLiteral("https://test.invalid"); }

    // PERMISSION QUERIES ARE FUNCTIONS OF A ROOM, NOT PROPERTIES.
    //
    // The shipped call sites are `s.canAttach(s.activeRoomId)`,
    // `serverManager.activeServer.canSend(activeRoomId)`,
    // `channelSlowmode(activeRoomId)` and `s.pinnedEventIds(s.activeRoomId)`.
    // Declaring any of them as a Q_PROPERTY makes the binding throw
    // "is not a function", which QML swallows into a false/undefined — the
    // composer then silently refuses to send and the test looks like a
    // product bug. Worth the comment: it cost a debugging round here.
    Q_INVOKABLE bool canAttach(const QString& = {}) const { return m_canAttach; }
    Q_INVOKABLE void setCanAttachForTest(bool v)
    {
        if (m_canAttach == v) return;
        m_canAttach = v;
        emit canAttachChanged();
    }
    Q_INVOKABLE QStringList pinnedEventIds(const QString& = {}) const
    {
        return m_pinnedEventIds;
    }

    bool initialSyncComplete() const { return m_initialSyncComplete; }
    void setInitialSyncComplete(bool v)
    {
        if (m_initialSyncComplete == v) return;
        m_initialSyncComplete = v;
        emit initialSyncCompleteChanged();
    }

    QVariantList categorizedRooms() const { return m_categorizedRooms; }

    // The calls MessageView makes into the connection. Recorded rather than
    // ignored where a test asserts on them; inert otherwise. None of them
    // does any work, because none of the behaviour under measurement is on
    // the far side of one — MessageView's timeline geometry is decided
    // entirely by the model's row count and the view's own bookkeeping.
    // One argument, as on ServerConnection. With history left on the fake
    // server (setServerHistory) it answers the way the real one does: later,
    // as one prepend followed by olderMessagesLoaded.
    Q_INVOKABLE void loadOlderMessages(int limit = 50)
    {
        ++m_loadOlderCalls;
        if (m_serverHistory <= 0) return;
        m_messageModel->setLoadingHistory(true);
        QTimer::singleShot(m_historyDelayMs, this, [this, limit] {
            m_messageModel->setLoadingHistory(false);
            prependHistory(qMin(limit, m_serverHistory));
        });
    }
    Q_INVOKABLE void fillHistoryForViewport(const QString& = {}, int = 0) {}
    Q_INVOKABLE void markRoomRead(const QString& = {}, qint64 = 0) {}
    Q_INVOKABLE void noteTimelineVisible(bool = true) {}
    Q_INVOKABLE void setTimelineAtBottom(bool v) { m_timelineAtBottom = v; }
    Q_INVOKABLE void togglePinnedEvent(const QString& = {}) {}
    Q_INVOKABLE void toggleReaction(const QString& = {}, const QString& = {}) {}
    Q_INVOKABLE void addReaction(const QString& = {}, const QString& = {}) {}
    Q_INVOKABLE void redactEvent(const QString& = {}, const QString& = {}) {}
    Q_INVOKABLE QString sendMediaMessage(const QString& = {}, const QString& = {})
    {
        return {};
    }
    Q_INVOKABLE void activateRoomByName(const QString& = {}) {}
    Q_INVOKABLE QString messageLink(const QString& eventId) const
    {
        return QStringLiteral("https://test.invalid/#/room/!r/") + eventId;
    }

    // ── MessageInput's reads and calls ─────────────────────────────────

    Q_INVOKABLE bool canSend(const QString& = {}) const { return m_canSend; }
    Q_INVOKABLE void setCanSendForTest(bool v)
    {
        if (m_canSend == v) return;
        m_canSend = v;
        emit canSendChanged();
    }
    int maxMessageBytes() const { return 65536; }
    // Zero, so the composer's client-side slowmode tracker never arms. A
    // test that wants to see slowmode refuse would raise it; none does yet.
    Q_INVOKABLE int channelSlowmode(const QString& = {}) const { return 0; }
    int permissionsGeneration() const { return 1; }
    QObject* memberListModel() const { return m_members; }

    Q_INVOKABLE int messageByteLength(const QString& body) const
    {
        return body.toUtf8().size();
    }
    // Zero arguments, as on ServerConnection.
    Q_INVOKABLE void sendTypingNotification() {}
    Q_INVOKABLE void editMessage(const QString& = {}, const QString& = {},
                                 const QString& = {}, const QStringList& = {}) {}
    Q_INVOKABLE void replyToMessage(const QString& = {}, const QString& = {},
                                    const QString& = {}, const QStringList& = {}) {}
    Q_INVOKABLE void sendThreadReply(const QString& = {}, const QString& = {},
                                     const QString& = {}, const QStringList& = {}) {}
    Q_INVOKABLE void createDirectMessage(const QString& = {}) {}
    Q_INVOKABLE QVariantMap editLastMessageWithSed(const QString&)
    {
        return {{QStringLiteral("isSed"), false}};
    }
    Q_INVOKABLE bool canEditMessage(const QString& = {}) const { return true; }
    Q_INVOKABLE void retryLocalEcho(const QString& = {}) {}
    // The real renderer, as ServerConnection::composerHtml.
    Q_INVOKABLE QString composerHtml(const QString& text) const
    {
        const QString html = MarkdownParser::toHtml(text);
        return html == MarkdownParser::plainToHtml(text) ? QString() : html;
    }
    Q_INVOKABLE void cancelMediaUpload(const QString& = {}) {}
    Q_INVOKABLE bool isEventPinned(const QString& = {}, const QString& = {}) const
    {
        return false;
    }
    Q_INVOKABLE bool canManageMessages(const QString& = {}) const { return false; }
    Q_INVOKABLE bool isDirectRoom(const QString& = {}) const { return false; }
    Q_INVOKABLE QVariantList directRooms() const { return {}; }
    Q_INVOKABLE void forwardMessage(const QString& = {}, const QString& = {}) {}
    Q_INVOKABLE bool requestLinkPreview(const QString& = {}) { return false; }
    Q_INVOKABLE QVariantMap linkPreview(const QString& = {}) const
    {
        return {{QStringLiteral("state"), QStringLiteral("none")}};
    }
    Q_INVOKABLE void openMediaExternally(const QString& = {}, bool = false,
                                         const QString& = {}) {}
    int pinnedGeneration() const { return 0; }
    double maxUploadBytes() const { return 50.0 * 1024 * 1024; }
    bool linkPreviewsEnabled() const { return false; }
    bool linkPreviewsSupported() const { return false; }

    // The three the composer's send path can land on. Recorded, because
    // "pressing the shipped control reaches the shipped send" is the whole
    // claim tst_composer_send_real.qml makes, and it is wiring no text
    // check can see.
    Q_INVOKABLE void sendMessage(const QString& body)
    {
        ++m_sendCalls;
        m_lastSentBody = body;
        emit sendRecordChanged();
    }
    Q_INVOKABLE void sendRichMessage(const QString& body, const QString&,
                                     const QStringList& = {})
    {
        ++m_sendCalls;
        m_lastSentBody = body;
        emit sendRecordChanged();
    }
    Q_INVOKABLE void sendEmote(const QString& body)
    {
        ++m_sendCalls;
        m_lastSentBody = body;
        emit sendRecordChanged();
    }
    Q_INVOKABLE int sendCalls() const { return m_sendCalls; }
    Q_INVOKABLE QString lastSentBody() const { return m_lastSentBody; }
    Q_INVOKABLE void resetSendRecording()
    {
        m_sendCalls = 0;
        m_lastSentBody.clear();
        emit sendRecordChanged();
    }

    // ── the test's own handles on the model ────────────────────────────
    //
    // appendLocalEcho is the cheapest real row there is: no bsfchat::RoomEvent
    // to build, no own-user-id plumbing, and it lands through
    // beginInsertRows/endInsertRows + countChanged exactly as a synced
    // message does — which is the signal traffic MessageView's
    // _jumpToEnd/onCountChanged path keys off.
    Q_INVOKABLE void pushMessages(int n)
    {
        for (int i = 0; i < n; ++i) {
            const QString id = QStringLiteral("echo-%1").arg(++m_echoSeq);
            m_messageModel->appendLocalEcho(
                id,
                QStringLiteral("message %1").arg(m_echoSeq),
                QString(),
                QStringLiteral("@tester:test.invalid"));
        }
    }

    // ── history, as the server hands it out ────────────────────────────
    //
    // Real events with real timestamps, newest last, so a test can open a
    // channel the way the app does: a few rows from the cache, then the
    // /messages pages PREPENDED under them while the view is still settling.
    Q_INVOKABLE void setServerHistory(int rows, int delayMs)
    {
        m_serverHistory = rows;
        m_historyDelayMs = delayMs;
        m_messageModel->setPrevBatchToken(rows > 0 ? QStringLiteral("t")
                                                   : QString());
    }
    Q_INVOKABLE void prependHistory(int n, bool announce = true)
    {
        QVector<bsfchat::RoomEvent> page;
        for (int i = 0; i < n; ++i)
            page.prepend(historyEvent(--m_oldestSeq));
        m_serverHistory = qMax(0, m_serverHistory - n);
        m_messageModel->setPrevBatchToken(
            m_serverHistory > 0 ? QStringLiteral("t") : QString());
        m_messageModel->prependEvents(page, m_userId);
        if (announce) emit olderMessagesLoaded();
    }
    Q_INVOKABLE void setLoadingHistory(bool on) { m_messageModel->setLoadingHistory(on); }
    Q_INVOKABLE void announceOlderLoaded() { emit olderMessagesLoaded(); }
    // One-line rows: a cached window this short leaves the view slack.
    Q_INVOKABLE void appendShort(int n)
    {
        for (int i = 0; i < n; ++i) {
            auto ev = historyEvent(m_newestSeq++);
            ev.content.data["body"] = "short " + std::to_string(m_newestSeq);
            m_messageModel->appendEvent(ev, m_userId);
        }
    }
    Q_INVOKABLE void appendLive(int n)
    {
        for (int i = 0; i < n; ++i)
            m_messageModel->appendEvent(historyEvent(m_newestSeq++), m_userId);
    }
    // `body` empty renders the stock text; `mxc` non-empty makes it an image.
    Q_INVOKABLE void appendImage(const QString& name, const QString& mxc)
    {
        auto ev = historyEvent(m_newestSeq++);
        ev.content.data = {{"msgtype", "m.image"}, {"body", name.toStdString()},
                           {"url", mxc.toStdString()}};
        m_messageModel->appendEvent(ev, m_userId);
    }
    // How many different colours the window shows inside `item`'s rect. A row
    // the view laid out but left culled is a hole on screen that no geometry
    // read can see; a blank rect has exactly one.
    Q_INVOKABLE int coloursIn(QQuickItem* item) const
    {
        if (!item || !item->window()) return 0;
        const QImage img = item->window()->grabWindow();
        const QRectF r = item->mapRectToScene(item->boundingRect());
        const QRect px = r.toAlignedRect().intersected(img.rect());
        QSet<QRgb> seen;
        for (int y = px.top(); y <= px.bottom(); ++y)
            for (int x = px.left(); x <= px.right(); ++x)
                seen.insert(img.pixel(x, y));
        return seen.size();
    }

    Q_INVOKABLE void clearMessages()
    {
        m_messageModel->clear();
        m_messageModel->setLoadingHistory(false);
        m_serverHistory = 0;
        m_oldestSeq = m_newestSeq = 100000;
        m_echoSeq = 0;
    }

    Q_INVOKABLE int messageCount() const { return m_messageModel->rowCount(); }
    Q_INVOKABLE bool timelineAtBottom() const { return m_timelineAtBottom; }
    Q_INVOKABLE int loadOlderCalls() const { return m_loadOlderCalls; }
    Q_INVOKABLE void resetTimelineRecording()
    {
        m_loadOlderCalls = 0;
        m_timelineAtBottom = false;
    }

    // ── member list ─────────────────────────────────────────────────────

    QObject* blockedUsersModel() const { return m_blocked; }

    QString userId() const { return m_userId; }
    void setUserId(const QString& v)
    {
        if (m_userId == v) return;
        m_userId = v;
        emit userIdChanged();
    }

    int botFlagsGeneration() const { return 0; }
    int mediaTicketEpoch() const { return 0; }
    QVariantList serverRoles() const { return {}; }
    Q_INVOKABLE bool canManageRoles(const QString& = {}) const { return false; }
    Q_INVOKABLE bool canManageChannel(const QString& = {}) const { return false; }
    Q_INVOKABLE bool canChangeNickname() const { return false; }
    Q_INVOKABLE bool canManageNicknames() const { return false; }

    // Constants rather than recorders: none of these is what a member-list
    // test is about, and a row whose bindings throw is a row whose
    // accessible name is never computed.
    Q_INVOKABLE QString presenceFor(const QString& uid) const
    {
        return m_presence.value(uid, QStringLiteral("offline"));
    }
    Q_INVOKABLE QString statusMessageFor(const QString&) const { return {}; }
    Q_INVOKABLE QVariantList memberRoles(const QString&) const { return {}; }
    Q_INVOKABLE void setMemberRoles(const QString&, const QVariantList&) {}
    Q_INVOKABLE bool isUserBlocked(const QString&) const { return false; }
    Q_INVOKABLE void blockUser(const QString&) {}
    Q_INVOKABLE void unblockUser(const QString&) {}
    Q_INVOKABLE bool isBot(const QString& uid) const
    {
        return m_members->isBot(uid);
    }
    Q_INVOKABLE void fetchProfile(const QString&) {}
    int membersStatus() const { return m_membersStatus; }
    void setMembersStatus(int v)
    {
        if (m_membersStatus == v) return;
        m_membersStatus = v;
        emit membersStatusChanged();
    }
    Q_INVOKABLE void retryMembers() { ++m_retryMembersCalls; }
    Q_INVOKABLE int retryMembersCalls() const { return m_retryMembersCalls; }
    Q_INVOKABLE void fetchNickname(const QString&) {}
    Q_INVOKABLE void setNickname(const QString&, const QString&) {}
    Q_INVOKABLE QString resolveMediaUrl(const QString& mxc) const { return mxc; }

    // ── what a member-list test drives ──────────────────────────────────
    //
    // The two voice calls are the exact ones ServerConnection makes from its
    // VoiceEngine::peerLevelChanged / micLevelChanged handlers — a raw level
    // forwarded to the model, with the thresholding left where it lives.

    Q_INVOKABLE void addMemberForTest(const QString& uid, const QString& name)
    {
        bsfchat::RoomEvent ev;
        ev.event_id = "$m" + uid.toStdString();
        ev.sender = uid.toStdString();
        ev.type = std::string(bsfchat::event_type::kRoomMember);
        ev.state_key = uid.toStdString();
        ev.origin_server_ts = 1000;
        ev.content.data = {{"membership", "join"},
                           {"displayname", name.toStdString()}};
        m_members->processEvent(ev);
    }

    Q_INVOKABLE void setVoiceLevelForTest(const QString& uid, qreal level)
    {
        m_members->setVoiceLevel(uid, float(level));
    }

    Q_INVOKABLE void clearVoiceLevelsForTest() { m_members->clearVoiceLevels(); }

    Q_INVOKABLE void resetMembersForTest()
    {
        m_members->clearVoiceLevels();
        m_members->clear();
        m_presence.clear();
    }

    float micLevel() const { return m_micLevel; }
    void setMicLevel(float v)
    {
        if (qFuzzyCompare(m_micLevel + 1.0f, v + 1.0f)) return;
        m_micLevel = v;
        emit micLevelChanged();
    }

    // ServerConnection::peerLevel is Q_INVOKABLE and answers 0 for an unknown
    // peer. Copied exactly, because "0 for someone we have no media connection
    // to" is what makes a roster row for a channel we are not in show no ring.
    Q_INVOKABLE float peerLevel(const QString& userId) const
    {
        return m_peerLevels.value(userId, 0.0f);
    }

    // The writer a test drives. Separate from the reader, and emitting the
    // signal rather than a property change, so that a chip which forgot to
    // depend on peerLevelChanged simply never updates — the failure the real
    // component's `_levelGen` counter is there to prevent, reproduced here
    // instead of papered over.
    Q_INVOKABLE void setPeerLevel(const QString& userId, float level)
    {
        m_peerLevels[userId] = level;
        emit peerLevelChanged(userId);
    }

    Q_INVOKABLE void clearPeerLevels()
    {
        const auto ids = m_peerLevels.keys();
        m_peerLevels.clear();
        for (const QString& id : ids)
            emit peerLevelChanged(id);
    }

signals:
    void connectionStatusChanged();
    void syncErrorMessageChanged();
    void needsReauthChanged();
    void reauthInProgressChanged();
    void userIdChanged();

    void activeRoomIdChanged();
    void activeRoomNameChanged();
    void activeRoomTopicChanged();
    void typingDisplayChanged();
    void canAttachChanged();
    void canSendChanged();
    void permissionsGenerationChanged();
    void sendRecordChanged();
    void initialSyncCompleteChanged();
    void pinnedEventIdsChanged();
    void categorizedRoomsChanged();
    // MessageView's Connections block declares onMessageReceived. Declared
    // here so that block resolves rather than warning about a signal the
    // target does not have — nothing in these tests emits it.
    void messageReceived(const QString& roomId, const QString& senderDisplayName,
                         const QString& body, const QString& eventId,
                         bool mentionsMe);
    void olderMessagesLoaded();
    void micLevelChanged();
    void peerLevelChanged(const QString& userId);
    void membersStatusChanged();

private:
    int m_membersStatus = 0;
    int m_retryMembersCalls = 0;
    // Default to the healthy state, so every test case starts from "the
    // banner says nothing" and has to put it into the state it asserts on.
    int m_status = 1;
    QString m_syncError;
    bool m_needsReauth = false;
    bool m_reauthInProgress = false;

    MessageModel* m_messageModel = new MessageModel(this);
    QString m_activeRoomId = QStringLiteral("!room:test.invalid");
    QString m_activeRoomName = QStringLiteral("general");
    QString m_activeRoomTopic;
    QString m_typingDisplay;
    bool m_canAttach = true;
    bool m_initialSyncComplete = true;
    QStringList m_pinnedEventIds;
    QVariantList m_categorizedRooms;
    int m_echoSeq = 0;
    int m_loadOlderCalls = 0;
    bool m_timelineAtBottom = false;
    static bsfchat::RoomEvent historyEvent(int seq)
    {
        static const char* senders[] = {"@ann:x", "@bob:x", "@cyn:x"};
        std::string body = "history " + std::to_string(seq);
        // Rows of very different heights: the estimate a ListView makes for
        // the rows it has not built is wrong in both directions.
        if (seq % 5 == 0)
            for (int i = 0; i < 12; ++i) body += " and some more wrapped words";
        if (seq % 11 == 0)
            for (int i = 0; i < 14; ++i) body += "\nline " + std::to_string(i);
        bsfchat::RoomEvent ev;
        ev.event_id = "$h" + std::to_string(seq);
        ev.sender = senders[(seq / 3) % 3];
        ev.type = std::string(bsfchat::event_type::kRoomMessage);
        ev.origin_server_ts = 1700000000000LL + seq * 600000LL;
        ev.content.data = {{"msgtype", "m.text"}, {"body", body}};
        return ev;
    }
    int m_serverHistory = 0;
    int m_historyDelayMs = 0;
    int m_oldestSeq = 100000;
    int m_newestSeq = 100000;
    bool m_canSend = true;
    int m_sendCalls = 0;
    QString m_lastSentBody;
    MemberListModel* m_members = new MemberListModel(this);
    BlockedUsersModel* m_blocked = new BlockedUsersModel(this);
    QString m_userId = QStringLiteral("@me:test");
    QHash<QString, QString> m_presence;
    float m_micLevel = 0.0f;
    QMap<QString, float> m_peerLevels;
};

// A stand-in for src/net/ServerManager.h with the three members the banner
// touches: the active connection, its index, and the re-auth call the button
// makes. reauthCalls/lastReauthIndex are the recording half — they are what
// lets a test assert that pressing the real Button reaches the real slot with
// the real index, which is wiring no .js-level test can see.
class FakeServerManager : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QObject* activeServer READ activeServer
               WRITE setActiveServer NOTIFY activeServerChanged)
    Q_PROPERTY(int activeServerIndex READ activeServerIndex
               WRITE setActiveServerIndex NOTIFY activeServerIndexChanged)
    Q_PROPERTY(int reauthCalls READ reauthCalls NOTIFY reauthCallsChanged)
    Q_PROPERTY(int lastReauthIndex READ lastReauthIndex
               NOTIFY reauthCallsChanged)

public:
    explicit FakeServerManager(QObject* parent = nullptr)
        : QObject(parent), m_connection(new FakeServerConnection(this))
    {
    }

    QObject* activeServer() const { return m_activeServer; }
    void setActiveServer(QObject* v)
    {
        if (m_activeServer == v) return;
        m_activeServer = v;
        emit activeServerChanged();
    }

    int activeServerIndex() const { return m_activeServerIndex; }
    void setActiveServerIndex(int v)
    {
        if (m_activeServerIndex == v) return;
        m_activeServerIndex = v;
        emit activeServerIndexChanged();
    }

    int reauthCalls() const { return m_reauthCalls; }
    int lastReauthIndex() const { return m_lastReauthIndex; }

    // Back to the state a fresh test case expects. Called from init() in the
    // QML TestCase rather than relying on case ordering.
    Q_INVOKABLE void resetForTest()
    {
        m_connection->setConnectionStatus(1);
        m_connection->setSyncErrorMessage(QString());
        m_connection->setNeedsReauth(false);
        m_connection->setReauthInProgress(false);
        m_connection->clearMessages();
        m_connection->resetTimelineRecording();
        m_connection->resetSendRecording();
        m_connection->setCanSendForTest(true);
        m_connection->setActiveRoomId(QStringLiteral("!room:test.invalid"));
        m_connection->resetMembersForTest();
        m_connection->setUserId(QStringLiteral("@me:example.org"));
        m_connection->setMicLevel(0.0f);
        m_connection->clearPeerLevels();
        setActiveServer(m_connection);
        setActiveServerIndex(0);
        m_reauthCalls = 0;
        m_lastReauthIndex = -1;
        m_copiedText.clear();
        m_openedLinks.clear();
        emit reauthCallsChanged();
    }

    Q_INVOKABLE void reauthenticateServer(int index)
    {
        ++m_reauthCalls;
        m_lastReauthIndex = index;
        emit reauthCallsChanged();
    }

    // MessageView's context-menu actions. Recorded, so a test can say the
    // shipped menu item reached the shipped call rather than that the string
    // appears in the file.
    Q_INVOKABLE void copyToClipboard(const QString& text) { m_copiedText = text; }
    Q_INVOKABLE void openMessageLink(const QString& url) { m_openedLinks << url; }
    Q_INVOKABLE QString lastCopiedText() const { return m_copiedText; }
    Q_INVOKABLE QStringList openedLinks() const { return m_openedLinks; }

    // The live connection, typed, so a QML test can drive the timeline.
    Q_INVOKABLE QObject* connection() const { return m_connection; }

signals:
    void activeServerChanged();
    void activeServerIndexChanged();
    void reauthCallsChanged();

private:
    FakeServerConnection* m_connection = nullptr;
    QObject* m_activeServer = nullptr;
    int m_activeServerIndex = 0;
    int m_reauthCalls = 0;
    int m_lastReauthIndex = -1;
    QString m_copiedText;
    QStringList m_openedLinks;
};

// The two remaining context properties anything under MessageView reaches
// for. Both are recorders rather than no-ops: `haptics` is what
// MessageBubble's long-press path calls, and `appSettings` carries the read
// marker MessageView's unread divider is computed from, so a test that wants
// a divider has to be able to set it.
//
// NOT the real Haptics (it drives the platform's taptic engine) and NOT the
// real Settings (its constructor builds a QMediaDevices — see this file's
// header).
class FakeHaptics : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;
    Q_INVOKABLE void tick() { ++m_ticks; }
    Q_INVOKABLE void longPress() { ++m_longPresses; }
    Q_INVOKABLE int ticks() const { return m_ticks; }
    Q_INVOKABLE int longPresses() const { return m_longPresses; }
    Q_INVOKABLE void resetForTest() { m_ticks = 0; m_longPresses = 0; }

private:
    int m_ticks = 0;
    int m_longPresses = 0;
};

class FakeAppSettingsContext : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;
    // src/core/Settings.cpp's shape: keyed by room id, 0 when unset.
    Q_INVOKABLE qint64 lastReadTs(const QString& roomId) const
    {
        return m_lastRead.value(roomId, 0);
    }
    Q_INVOKABLE void setLastReadTs(const QString& roomId, qint64 ts)
    {
        m_lastRead.insert(roomId, ts);
    }
    Q_INVOKABLE void resetForTest() { m_lastRead.clear(); }

private:
    QHash<QString, qint64> m_lastRead;
};

// The four properties qml/theme/Theme.qml binds to, with the defaults
// src/core/Settings.cpp returns when nothing is stored. Theme.qml itself is
// the shipped file — only its input is substituted.
class FakeAppSettings : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString theme READ theme WRITE setTheme NOTIFY themeChanged)
    Q_PROPERTY(QString layoutVariant READ layoutVariant
               WRITE setLayoutVariant NOTIFY layoutVariantChanged)
    Q_PROPERTY(int accentHue READ accentHue
               WRITE setAccentHue NOTIFY accentHueChanged)
    Q_PROPERTY(bool accessibilityMode READ accessibilityMode
               WRITE setAccessibilityMode NOTIFY accessibilityModeChanged)

public:
    using QObject::QObject;

    QString theme() const { return m_theme; }
    void setTheme(const QString& v)
    {
        if (m_theme == v) return;
        m_theme = v;
        emit themeChanged();
    }

    QString layoutVariant() const { return m_layoutVariant; }
    void setLayoutVariant(const QString& v)
    {
        if (m_layoutVariant == v) return;
        m_layoutVariant = v;
        emit layoutVariantChanged();
    }

    int accentHue() const { return m_accentHue; }
    void setAccentHue(int v)
    {
        if (m_accentHue == v) return;
        m_accentHue = v;
        emit accentHueChanged();
    }

    bool accessibilityMode() const { return m_accessibilityMode; }
    void setAccessibilityMode(bool v)
    {
        if (m_accessibilityMode == v) return;
        m_accessibilityMode = v;
        emit accessibilityModeChanged();
    }

    // Per-peer output volume, off the `appSettings` CONTEXT PROPERTY rather
    // than the AppSettings singleton — MemberList.qml's context menu binds a
    // slider to it. In src/main.cpp both names are the one Settings object,
    // and they are the one object here too.
    Q_INVOKABLE qreal peerVolume(const QString& uid) const
    {
        return m_peerVolume.value(uid, 1.0);
    }
    Q_INVOKABLE void setPeerVolume(const QString& uid, qreal v)
    {
        m_peerVolume[uid] = v;
    }

signals:
    void themeChanged();
    void layoutVariantChanged();
    void accentHueChanged();
    void accessibilityModeChanged();

private:
    // src/core/Settings.cpp: theme "dark", layoutVariant "standard",
    // accentHue 180, accessibilityMode false.
    QString m_theme = QStringLiteral("dark");
    QString m_layoutVariant = QStringLiteral("standard");
    int m_accentHue = 180;
    bool m_accessibilityMode = false;
    QHash<QString, qreal> m_peerVolume;
};

class QmlComponentsSetup : public QObject
{
    Q_OBJECT

public:
    QmlComponentsSetup() = default;

public slots:
    void qmlEngineAvailable(QQmlEngine* engine)
    {
        // Same registration as src/main.cpp, for the same reason: QML
        // singletons cannot see context properties, so Theme.qml needs
        // AppSettings as a typed singleton on the BSFChat URI.
        auto* settings = new FakeAppSettings(this);
        QQmlEngine::setObjectOwnership(settings, QQmlEngine::CppOwnership);
        qmlRegisterSingletonInstance<FakeAppSettings>(
            "BSFChat", 1, 0, "AppSettings", settings);
        // …and the same object again as the `appSettings` context property,
        // which is how src/main.cpp exposes it and how everything outside
        // Theme.qml reaches it.
        engine->rootContext()->setContextProperty("appSettings", settings);

        auto* manager = new FakeServerManager(this);
        QQmlEngine::setObjectOwnership(manager, QQmlEngine::CppOwnership);
        manager->resetForTest();
        engine->rootContext()->setContextProperty("serverManager", manager);

        auto* haptics = new FakeHaptics(this);
        QQmlEngine::setObjectOwnership(haptics, QQmlEngine::CppOwnership);
        engine->rootContext()->setContextProperty("haptics", haptics);

        // src/main.cpp's provider, the real class.
        engine->addImageProvider(QStringLiteral("tinted"), new TintedIconProvider);

        auto* appSettings = new FakeAppSettingsContext(this);
        QQmlEngine::setObjectOwnership(appSettings, QQmlEngine::CppOwnership);
        engine->rootContext()->setContextProperty("appSettings", appSettings);
    }
};

QUICK_TEST_MAIN_WITH_SETUP(qml_components, QmlComponentsSetup)

#include "qml_components_test_main.moc"
