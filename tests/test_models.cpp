#include <QTest>
#include <QAbstractListModel>
#include <QFile>
#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QRegularExpression>
#include <QSet>
#include <QSignalSpy>

#include "model/MessageModel.h"
#include "store/RoomTimelineCache.h"
#include "net/MediaTicketCache.h"
#include "model/ThreadFilterModel.h"
#include "model/RoomListModel.h"
#include "model/MemberListModel.h"
#include "model/ServerListModel.h"
#include "util/MarkdownParser.h"
#include "util/MediaUrl.h"
#include "util/MentionBadge.h"
#include "util/MentionRenderer.h"
#include "util/ModerationScope.h"
#include "util/PermissionMath.h"
#include "util/ScrollAnchor.h"
#include "util/ChannelRestore.h"
#include "util/SearchParser.h"
#include "util/VoiceRoster.h"
#include "util/MemberCache.h"
#include "net/MemberJson.h"
#include "net/MessageContent.h"

#include <bsfchat/MatrixTypes.h>
#include <bsfchat/Constants.h>
#include <bsfchat/Permissions.h>

#include <string_view>

// ── History-fill fixtures ────────────────────────────────────────────────
// Synthetic /messages pages, oldest-first as MessageModel receives them.
// The shape is #notifications on 2026-09-22: a bot board edited every ~2
// minutes, so a page of history can be nothing but m.replace events whose
// original is far older than anything loaded.
namespace hist {

inline bsfchat::RoomEvent message(const std::string& id, int64_t ts,
                                  const std::string& body = "hello")
{
    bsfchat::RoomEvent e;
    e.event_id = id;
    e.sender = "@alice:server";
    e.type = std::string(bsfchat::event_type::kRoomMessage);
    e.origin_server_ts = ts;
    e.content.data = {{"msgtype", "m.text"}, {"body", body}};
    return e;
}

inline bsfchat::RoomEvent edit(const std::string& id, const std::string& target,
                               int64_t ts, const std::string& body)
{
    bsfchat::RoomEvent e = message(id, ts, "* " + body);
    e.sender = "@bot:server";
    e.content.data["m.relates_to"] = {{"rel_type", "m.replace"}, {"event_id", target}};
    e.content.data["m.new_content"] = {{"msgtype", "m.text"}, {"body", body}};
    return e;
}

// `n` edits of `target`, ids prefix0..prefixN-1, one per 132 s from baseTs.
inline QVector<bsfchat::RoomEvent> editPage(int n, const std::string& target,
                                            const std::string& prefix, int64_t baseTs)
{
    QVector<bsfchat::RoomEvent> page;
    for (int i = 0; i < n; ++i)
        page.append(edit(prefix + std::to_string(i), target, baseTs + i * 132000,
                         "board v" + std::to_string(i)));
    return page;
}

inline QVector<bsfchat::RoomEvent> messagePage(int n, const std::string& prefix,
                                               int64_t baseTs)
{
    QVector<bsfchat::RoomEvent> page;
    for (int i = 0; i < n; ++i)
        page.append(message(prefix + std::to_string(i), baseTs + i * 1000));
    return page;
}

inline bsfchat::RoomEvent reaction(const std::string& id, const std::string& target)
{
    bsfchat::RoomEvent e;
    e.event_id = id;
    e.sender = "@bob:server";
    e.type = "m.reaction";
    e.origin_server_ts = 1;
    e.content.data = {{"m.relates_to", {{"rel_type", "m.annotation"},
                                        {"event_id", target}, {"key", "+1"}}}};
    return e;
}

// One m.call.member state event — voice presence, not room content.
inline bsfchat::RoomEvent callMember(const std::string& userId, int64_t ts)
{
    bsfchat::RoomEvent e;
    e.event_id = "$call" + userId;
    e.sender = userId;
    e.type = std::string(bsfchat::event_type::kCallMember);
    e.state_key = userId;
    e.origin_server_ts = ts;
    e.content.data = {{"active", true}};
    return e;
}

using Kind = bsfchat::client::HistoryFillKind;
using Stop = bsfchat::client::HistoryFillStop;
using Outcome = MessageModel::HistoryPageOutcome;

} // namespace hist

class TestModels : public QObject {
    Q_OBJECT

private:
    bsfchat::RoomEvent makeMessageEvent(const std::string& eventId,
                                          const std::string& sender,
                                          const std::string& body,
                                          int64_t timestamp = 1000)
    {
        bsfchat::RoomEvent event;
        event.event_id = eventId;
        event.sender = sender;
        event.type = std::string(bsfchat::event_type::kRoomMessage);
        event.origin_server_ts = timestamp;
        event.content.data = {
            {"msgtype", "m.text"},
            {"body", body}
        };
        return event;
    }

    // One row of a /members reply, the shape the server sends.
    QJsonObject membersRow(const QString& userId, const QString& displayName,
                           const QString& nickname = QString(),
                           const QString& avatarUrl = QString(),
                           bool isBot = false,
                           const QString& membership = QStringLiteral("join"))
    {
        QJsonObject content{{"membership", membership}};
        if (!displayName.isEmpty()) content["displayname"] = displayName;
        // Absent, not empty: the server omits each of these when unset.
        if (!nickname.isEmpty()) content["bsfchat.nickname"] = nickname;
        if (!avatarUrl.isEmpty()) content["avatar_url"] = avatarUrl;
        if (isBot) content["bsfchat.bot"] = true;
        return QJsonObject{
            {"type", QString::fromUtf8(bsfchat::event_type::kRoomMember)},
            {"sender", userId},
            {"state_key", userId},
            {"content", content}};
    }

    static QString readSource(const QString& path)
    {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return QString();
        return QString::fromUtf8(f.readAll());
    }

    // A member event as the SERVER writes one once a nickname is set: `displayname`
    // already holds the EFFECTIVE name (the nickname), and `bsfchat.nickname`
    // carries the nickname separately so the UI can tell why the name is what it
    // is. Passing an empty nickname omits the key entirely, which is how "no
    // nickname" is represented on the wire.
    bsfchat::RoomEvent makeMemberEventWithNickname(const std::string& userId,
                                                   const std::string& effectiveName,
                                                   const std::string& nickname,
                                                   const std::string& membership = "join")
    {
        bsfchat::RoomEvent event;
        event.event_id = "$member_" + userId;
        event.sender = userId;
        event.type = std::string(bsfchat::event_type::kRoomMember);
        event.state_key = userId;
        event.origin_server_ts = 1000;
        event.content.data = {
            {"membership", membership},
            {"displayname", effectiveName}
        };
        if (!nickname.empty()) event.content.data["bsfchat.nickname"] = nickname;
        return event;
    }

    bsfchat::RoomEvent makeMemberEvent(const std::string& userId,
                                         const std::string& displayName,
                                         const std::string& membership)
    {
        bsfchat::RoomEvent event;
        event.event_id = "$member_" + userId;
        event.sender = userId;
        event.type = std::string(bsfchat::event_type::kRoomMember);
        event.state_key = userId;
        event.origin_server_ts = 1000;
        event.content.data = {
            {"membership", membership},
            {"displayname", displayName}
        };
        return event;
    }

    bsfchat::RoomEvent makeEditEvent(const std::string& eventId,
                                       const std::string& sender,
                                       const std::string& targetId,
                                       const std::string& newBody)
    {
        auto event = makeMessageEvent(eventId, sender, "* " + newBody, 5000);
        event.content.data["m.relates_to"] = {
            {"rel_type", "m.replace"}, {"event_id", targetId}
        };
        event.content.data["m.new_content"] = {
            {"msgtype", "m.text"}, {"body", newBody}
        };
        return event;
    }

    bsfchat::RoomEvent makeReactionEvent(const std::string& eventId,
                                          const std::string& sender,
                                          const std::string& targetId,
                                          const std::string& key)
    {
        bsfchat::RoomEvent event;
        event.event_id = eventId;
        event.sender = sender;
        event.type = "m.reaction";
        event.origin_server_ts = 6000;
        event.content.data = {
            {"m.relates_to", {{"rel_type", "m.annotation"},
                              {"event_id", targetId},
                              {"key", key}}}
        };
        return event;
    }

    bsfchat::RoomEvent makeRedactionEvent(const std::string& eventId,
                                           const std::string& sender,
                                           const std::string& targetId,
                                           int64_t timestamp = 9000)
    {
        bsfchat::RoomEvent event;
        event.event_id = eventId;
        event.sender = sender;
        event.type = std::string(bsfchat::event_type::kRoomRedaction);
        event.origin_server_ts = timestamp;
        event.content.data = {{"redacts", targetId}};
        return event;
    }

    bsfchat::RoomEvent makeThreadReply(const std::string& eventId,
                                         const std::string& sender,
                                         const std::string& rootId,
                                         const std::string& body,
                                         int64_t timestamp = 7000)
    {
        auto event = makeMessageEvent(eventId, sender, body, timestamp);
        event.content.data["m.relates_to"] = {
            {"rel_type", "m.thread"}, {"event_id", rootId}
        };
        return event;
    }

    // A timeline event as the SERVER now hands it over once the message has
    // been edited: `content` is already the post-edit text, the edit that
    // produced it is named in unsigned.m.relations.m.replace, and the pre-edit
    // content sits under unsigned.bsfchat.original_content. See
    // server/src/store/SqliteStore.cpp's timeline row loader.
    bsfchat::RoomEvent makeReconciledEvent(const std::string& eventId,
                                            const std::string& sender,
                                            const std::string& currentBody,
                                            const std::string& originalBody,
                                            const std::string& replaceEventId,
                                            int64_t originalTs = 1000,
                                            int64_t editTs = 5000)
    {
        auto event = makeMessageEvent(eventId, sender, currentBody, originalTs);
        nlohmann::json unsignedData;
        unsignedData["m.relations"]["m.replace"] = {
            {"event_id", replaceEventId},
            {"sender", sender},
            {"origin_server_ts", editTs}
        };
        unsignedData["bsfchat.original_content"] = {
            {"msgtype", "m.text"}, {"body", originalBody}
        };
        event.unsigned_data = bsfchat::EventContent{unsignedData};
        return event;
    }

    bsfchat::RoomEvent makeMentionEvent(const std::string& eventId,
                                         const std::string& sender,
                                         const std::string& body,
                                         const std::vector<std::string>& userIds,
                                         bool roomMention = false,
                                         int64_t timestamp = 1000)
    {
        auto event = makeMessageEvent(eventId, sender, body, timestamp);
        nlohmann::json mentions = nlohmann::json::object();
        if (!userIds.empty()) mentions["user_ids"] = userIds;
        if (roomMention) mentions["room"] = true;
        event.content.data["m.mentions"] = mentions;
        return event;
    }

    // A server-reconciled edited event where the ORIGINAL and the CURRENT
    // content carry different mention sets — the shape that makes "who did this
    // message actually notify" answerable. An empty vector means the key is
    // absent entirely, which is how "mentioned nobody" appears on the wire and
    // is exactly the case an edit-added mention has to be told apart from.
    bsfchat::RoomEvent makeReconciledMentionEvent(
        const std::string& eventId, const std::string& sender,
        const std::string& currentBody, const std::vector<std::string>& currentMentions,
        const std::string& originalBody, const std::vector<std::string>& originalMentions,
        bool includeReplaceRelation = true)
    {
        auto event = makeMessageEvent(eventId, sender, currentBody, 1000);
        if (!currentMentions.empty())
            event.content.data["m.mentions"] = {{"user_ids", currentMentions}};

        nlohmann::json original = {{"msgtype", "m.text"}, {"body", originalBody}};
        if (!originalMentions.empty())
            original["m.mentions"] = {{"user_ids", originalMentions}};

        nlohmann::json unsignedData;
        if (includeReplaceRelation) {
            unsignedData["m.relations"]["m.replace"] = {
                {"event_id", eventId + "_edit"},
                {"sender", sender},
                {"origin_server_ts", 5000}
            };
        }
        unsignedData["bsfchat.original_content"] = original;
        event.unsigned_data = bsfchat::EventContent{unsignedData};
        return event;
    }

    // Number of rows covered by every dataChanged emission in `spy`.
    static int rowsTouched(const QSignalSpy& spy)
    {
        int n = 0;
        for (const auto& call : spy) {
            const auto topLeft = call.at(0).value<QModelIndex>();
            const auto bottomRight = call.at(1).value<QModelIndex>();
            n += bottomRight.row() - topLeft.row() + 1;
        }
        return n;
    }

private slots:
    // MessageModel tests
    void testMessageModelAppend()
    {
        MessageModel model;
        auto event = makeMessageEvent("$ev1", "@alice:server", "Hello world", 1000);
        model.appendEvent(event, "@bob:server");

        QCOMPARE(model.rowCount(), 1);

        auto idx = model.index(0);
        QCOMPARE(model.data(idx, MessageModel::EventIdRole).toString(), "$ev1");
        QCOMPARE(model.data(idx, MessageModel::SenderRole).toString(), "@alice:server");
        QCOMPARE(model.data(idx, MessageModel::BodyRole).toString(), "Hello world");
        QCOMPARE(model.data(idx, MessageModel::IsOwnMessageRole).toBool(), false);
    }

    void testMessageModelOwnMessage()
    {
        MessageModel model;
        auto event = makeMessageEvent("$ev1", "@alice:server", "My message");
        model.appendEvent(event, "@alice:server");

        auto idx = model.index(0);
        QCOMPARE(model.data(idx, MessageModel::IsOwnMessageRole).toBool(), true);
    }

    void testMessageModelDuplicateRejection()
    {
        MessageModel model;
        auto event = makeMessageEvent("$ev1", "@alice:server", "Hello");
        model.appendEvent(event, "@bob:server");
        model.appendEvent(event, "@bob:server"); // duplicate

        QCOMPARE(model.rowCount(), 1);
    }

    void testMessageModelClear()
    {
        MessageModel model;
        model.appendEvent(makeMessageEvent("$ev1", "@alice:server", "Hello"), "@bob:server");
        model.appendEvent(makeMessageEvent("$ev2", "@bob:server", "World"), "@bob:server");
        QCOMPARE(model.rowCount(), 2);

        model.clear();
        QCOMPARE(model.rowCount(), 0);
    }

    void testMessageModelShowSender()
    {
        MessageModel model;
        model.appendEvent(makeMessageEvent("$ev1", "@alice:server", "Hello", 1000), "@bob:server");
        model.appendEvent(makeMessageEvent("$ev2", "@alice:server", "World", 2000), "@bob:server");
        model.appendEvent(makeMessageEvent("$ev3", "@bob:server", "Hey", 3000), "@bob:server");

        // First message always shows sender
        QCOMPARE(model.data(model.index(0), MessageModel::ShowSenderRole).toBool(), true);
        // Second from same sender: don't show
        QCOMPARE(model.data(model.index(1), MessageModel::ShowSenderRole).toBool(), false);
        // Different sender: show
        QCOMPARE(model.data(model.index(2), MessageModel::ShowSenderRole).toBool(), true);
    }

    void testMessageModelIgnoresNonMessageEvents()
    {
        MessageModel model;
        bsfchat::RoomEvent event;
        event.event_id = "$state1";
        event.sender = "@alice:server";
        event.type = std::string(bsfchat::event_type::kRoomName);
        event.content.data = {{"name", "General"}};
        model.appendEvent(event, "@bob:server");

        QCOMPARE(model.rowCount(), 0);
    }

    // RoomListModel tests
    void testRoomListEnsureRoom()
    {
        RoomListModel model;
        model.ensureRoom("!room1:server");
        QCOMPARE(model.rowCount(), 1);

        // Ensure is idempotent
        model.ensureRoom("!room1:server");
        QCOMPARE(model.rowCount(), 1);
    }

    void testRoomListUpdateName()
    {
        RoomListModel model;
        model.updateRoomName("!room1:server", "General");
        QCOMPARE(model.rowCount(), 1);

        auto idx = model.index(0);
        QCOMPARE(model.data(idx, RoomListModel::DisplayNameRole).toString(), "General");
        QCOMPARE(model.data(idx, RoomListModel::RoomIdRole).toString(), "!room1:server");
    }

    void testRoomListUpdateTopic()
    {
        RoomListModel model;
        model.updateRoomTopic("!room1:server", "Welcome to general");
        auto idx = model.index(0);
        QCOMPARE(model.data(idx, RoomListModel::TopicRole).toString(), "Welcome to general");
    }

    void testRoomListLastMessage()
    {
        RoomListModel model;
        model.updateLastMessage("!room1:server", "Hello!", 12345);
        auto idx = model.index(0);
        QCOMPARE(model.data(idx, RoomListModel::LastMessageRole).toString(), "Hello!");
        QCOMPARE(model.data(idx, RoomListModel::LastMessageTimeRole).toLongLong(), 12345);
    }

    void testRoomActivityGenerationCoalescesLiveChanges()
    {
        // The sidebar's rows read unread / mention / last-message-time live
        // through these invokables, gated on activityGeneration, because the
        // categorized snapshot no longer carries them (it rebuilt every row
        // on every sync). The generation must move for each of the three, and
        // once per burst rather than once per room.
        RoomListModel model;
        model.ensureRoom("!a:server");
        model.ensureRoom("!b:server");
        QCoreApplication::processEvents();
        QSignalSpy gen(&model, &RoomListModel::activityGenerationChanged);

        model.updateLastMessage("!a:server", "hi", 4242);
        model.setUnreadCount("!a:server", 3);
        model.setMentionCount("!b:server", 1);
        QCOMPARE(gen.count(), 0);   // queued, not emitted inline
        QTRY_COMPARE(gen.count(), 1);
        QCOMPARE(model.lastMessageTimeFor("!a:server"), qint64(4242));
        QCOMPARE(model.unreadCountFor("!a:server"), 3);
        QCOMPARE(model.mentionCountFor("!b:server"), 1);
        QCOMPARE(model.lastMessageTimeFor("!nope:server"), qint64(0));

        // A no-op last-message update is silent.
        model.updateLastMessage("!a:server", "hi", 4242);
        QCoreApplication::processEvents();
        QCOMPARE(gen.count(), 1);

        // A role the rows do not read does not bump it.
        model.updateRoomTopic("!a:server", "topic");
        QCoreApplication::processEvents();
        QCOMPARE(gen.count(), 1);
    }

    void testRoomDisplayName()
    {
        RoomListModel model;
        model.ensureRoom("!room1:server");
        // Without name set, should return roomId
        QCOMPARE(model.roomDisplayName("!room1:server"), "!room1:server");

        model.updateRoomName("!room1:server", "General");
        QCOMPARE(model.roomDisplayName("!room1:server"), "General");
    }

    void testRoomListClear()
    {
        RoomListModel model;
        model.ensureRoom("!room1:server");
        model.ensureRoom("!room2:server");
        QCOMPARE(model.rowCount(), 2);

        model.clear();
        QCOMPARE(model.rowCount(), 0);
    }

    // ServerListModel tests
    void testServerListAdd()
    {
        ServerListModel model;
        model.addServer("My Server", "http://localhost:8008");
        QCOMPARE(model.rowCount(), 1);

        auto idx = model.index(0);
        QCOMPARE(model.data(idx, ServerListModel::DisplayNameRole).toString(), "My Server");
        QCOMPARE(model.data(idx, ServerListModel::ServerUrlRole).toString(), "http://localhost:8008");
    }

    void testServerListRemove()
    {
        ServerListModel model;
        model.addServer("Server 1", "http://s1");
        model.addServer("Server 2", "http://s2");
        QCOMPARE(model.rowCount(), 2);

        model.removeServer(0);
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.data(model.index(0), ServerListModel::DisplayNameRole).toString(), "Server 2");
    }

    // MemberListModel tests
    void testMemberListJoin()
    {
        MemberListModel model;
        auto event = makeMemberEvent("@alice:server", "Alice", "join");
        model.processEvent(event);
        QCOMPARE(model.rowCount(), 1);

        auto idx = model.index(0);
        QCOMPARE(model.data(idx, MemberListModel::UserIdRole).toString(), "@alice:server");
        QCOMPARE(model.data(idx, MemberListModel::DisplayNameRole).toString(), "Alice");
    }

    void testMemberListLeave()
    {
        MemberListModel model;
        model.processEvent(makeMemberEvent("@alice:server", "Alice", "join"));
        QCOMPARE(model.rowCount(), 1);

        model.processEvent(makeMemberEvent("@alice:server", "Alice", "leave"));
        QCOMPARE(model.rowCount(), 0);
    }

    // ── per-server nicknames ────────────────────────────────────────────
    //
    // The rendered name is DisplayNameRole and nothing else: the server resolves
    // nickname-over-global-name and writes the winner into the member event's
    // `displayname`, so no client code has to choose. NicknameRole exists only so
    // admin UI can distinguish "this IS a nickname" from "this is their real name",
    // which is what makes a "Remove nickname" affordance possible.
    void testMemberListResetFromEventsIsOneResetAndIndexesRows()
    {
        // A room switch rebuilds the roster from cached member events. It
        // used to be one insertion per member through processEvent, with a
        // linear findMember per event — O(n^2) for the rebuild alone.
        MemberListModel model;
        QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
        QSignalSpy inserts(&model, &QAbstractItemModel::rowsInserted);
        model.resetFromEvents({makeMemberEvent("@a:server", "A", "join"),
                               makeMemberEvent("@b:server", "B", "join"),
                               makeMemberEvent("@c:server", "C", "join"),
                               makeMemberEvent("@gone:server", "G", "leave")});
        QCOMPARE(resets.count(), 1);
        QCOMPARE(inserts.count(), 0);
        QCOMPARE(model.rowCount(), 3);
        QCOMPARE(model.displayNameForUser("@c:server"), QString("C"));

        // The index survives a removal in the middle: rows after it moved.
        model.processEvent(makeMemberEvent("@a:server", "A", "leave"));
        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(model.displayNameForUser("@a:server"), QString());
        QCOMPARE(model.displayNameForUser("@c:server"), QString("C"));
        model.processEvent(makeMemberEvent("@c:server", "C2", "join"));
        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(model.data(model.index(1), MemberListModel::DisplayNameRole).toString(),
                 QString("C2"));

        model.clear();
        QCOMPARE(model.displayNameForUser("@b:server"), QString());
    }

    void testMemberListNicknamePreferredOverGlobalName()
    {
        MemberListModel model;
        QMap<QString, QString> cache;
        // The global display name is in the cache, as a profile fetch would leave it.
        cache["@alice:server"] = "Alice Anderson";
        model.setDisplayNameCache(&cache);

        model.processEvent(makeMemberEventWithNickname("@alice:server", "Ali", "Ali"));

        auto idx = model.index(0);
        // The nickname wins over the cached global name — and it wins because the
        // event carries it, not because the client re-ranked anything.
        QCOMPARE(model.data(idx, MemberListModel::DisplayNameRole).toString(), "Ali");
        QCOMPARE(model.data(idx, MemberListModel::NicknameRole).toString(), "Ali");
    }

    void testMemberListNicknameAbsentWhenNoneSet()
    {
        MemberListModel model;
        model.processEvent(makeMemberEvent("@bob:server", "Bob", "join"));

        auto idx = model.index(0);
        QCOMPARE(model.data(idx, MemberListModel::DisplayNameRole).toString(), "Bob");
        // Empty, not "Bob": a UI must be able to tell that Bob has NO nickname, or
        // it would offer to remove one that does not exist.
        QCOMPARE(model.data(idx, MemberListModel::NicknameRole).toString(), QString());
    }

    void testMemberListNicknameIsClearedByAnEventWithoutIt()
    {
        MemberListModel model;
        model.processEvent(makeMemberEventWithNickname("@alice:server", "Ali", "Ali"));
        QCOMPARE(model.data(model.index(0), MemberListModel::NicknameRole).toString(), "Ali");

        // Clearing a nickname re-emits the member event with the key ABSENT and the
        // global name restored. A stale nickname surviving that would leave the UI
        // offering "Remove nickname" forever.
        model.processEvent(makeMemberEvent("@alice:server", "Alice Anderson", "join"));
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.data(model.index(0), MemberListModel::DisplayNameRole).toString(),
                 "Alice Anderson");
        QCOMPARE(model.data(model.index(0), MemberListModel::NicknameRole).toString(), QString());
    }

    void testMemberListNicknameLookupByUserId()
    {
        MemberListModel model;
        model.processEvent(makeMemberEventWithNickname("@alice:server", "Ali", "Ali"));
        model.processEvent(makeMemberEvent("@bob:server", "Bob", "join"));

        QCOMPARE(model.nicknameForUser("@alice:server"), "Ali");
        QCOMPARE(model.nicknameForUser("@bob:server"), QString());
        QCOMPARE(model.nicknameForUser("@nobody:server"), QString());
        // displayNameForUser is Q_INVOKABLE so QML can actually call it; it was a
        // plain member function while MessageBubble.qml already called it.
        QCOMPARE(model.displayNameForUser("@alice:server"), "Ali");
    }

    // ── the /members roster path ────────────────────────────────────────
    //
    // Every other path into MemberListModel hands it an event the protocol
    // parsed, content copied across whole. /members is the exception: the
    // reply reaches ServerConnection as Qt JSON, so each row is REBUILT into
    // a RoomEvent field by field (net/MemberJson.h), and a content key nobody
    // names in that rebuild is silently dropped.
    //
    // Two were: `bsfchat.nickname` and `avatar_url`, from the initial commit.
    // It is the worst place to drop one, because the handler clears the model
    // before it runs — so the FIRST roster a user sees on opening a channel is
    // this one, and the missing field stays missing until the next
    // m.room.member for that user happens to come over /sync.
    //
    // These drive the rebuild into the real model, which is the only assertion
    // that means anything: a field is "carried" exactly when the role reads it.

    // The regression. Alice has a nickname; the server resolves it into
    // `displayname` AND sends it separately, and both have to survive.
    void testMembersReplyCarriesNicknameIntoTheModel()
    {
        MemberListModel model;
        auto ev = bsfchat::client::joinedMemberEventFromJson(
            membersRow("@alice:server", "Ali", "Ali"));
        QVERIFY(ev.has_value());
        model.processEvent(*ev);

        auto idx = model.index(0);
        QCOMPARE(model.data(idx, MemberListModel::DisplayNameRole).toString(), "Ali");
        // Was empty before this fix, on every channel open. NicknameRole is
        // what lets admin UI offer "Remove nickname" only when there is one,
        // so blank here reads as "Alice has no nickname" — the wrong answer.
        QCOMPARE(model.data(idx, MemberListModel::NicknameRole).toString(), "Ali");
    }

    // A member with no nickname must still read as having none, or the fix
    // would have traded one wrong answer for the opposite one.
    void testMembersReplyLeavesNicknameEmptyWhenUnset()
    {
        MemberListModel model;
        auto ev = bsfchat::client::joinedMemberEventFromJson(
            membersRow("@bob:server", "Bob"));
        QVERIFY(ev.has_value());
        model.processEvent(*ev);

        QCOMPARE(model.data(model.index(0), MemberListModel::DisplayNameRole).toString(), "Bob");
        QCOMPARE(model.data(model.index(0), MemberListModel::NicknameRole).toString(), QString());
    }

    // The other field the rebuild had always dropped. Found while checking
    // whether nickname was the only one.
    void testMembersReplyCarriesAvatarUrl()
    {
        MemberListModel model;
        auto ev = bsfchat::client::joinedMemberEventFromJson(
            membersRow("@alice:server", "Ali", QString(), "mxc://server/abc"));
        QVERIFY(ev.has_value());
        model.processEvent(*ev);

        QCOMPARE(model.data(model.index(0), MemberListModel::AvatarUrlRole).toString(),
                 "mxc://server/abc");
    }

    // Already carried, pinned so the rebuild cannot lose it again.
    void testMembersReplyCarriesBotFlag()
    {
        MemberListModel model;
        auto bot = bsfchat::client::joinedMemberEventFromJson(
            membersRow("@build:server", "Build Bot", QString(), QString(), true));
        auto human = bsfchat::client::joinedMemberEventFromJson(
            membersRow("@josh:server", "Josh"));
        QVERIFY(bot.has_value());
        QVERIFY(human.has_value());
        model.processEvent(*bot);
        model.processEvent(*human);

        QCOMPARE(model.data(model.index(0), MemberListModel::IsBotRole).toBool(), true);
        QCOMPARE(model.data(model.index(1), MemberListModel::IsBotRole).toBool(), false);
        // The caller's bot-flag cache reads the same event rather than a
        // second parse of the JSON, so the two cannot disagree.
        QVERIFY(bsfchat::client::memberEventIsBot(*bot));
        QVERIFY(!bsfchat::client::memberEventIsBot(*human));
    }

    // All four content fields at once, on one member — the realistic row, and
    // the one that would catch a rebuild that handles each field only when the
    // others are absent.
    void testMembersReplyCarriesEveryFieldAtOnce()
    {
        MemberListModel model;
        auto ev = bsfchat::client::joinedMemberEventFromJson(
            membersRow("@build:server", "Ali", "Ali", "mxc://server/abc", true));
        QVERIFY(ev.has_value());
        model.processEvent(*ev);

        auto idx = model.index(0);
        QCOMPARE(model.data(idx, MemberListModel::UserIdRole).toString(), "@build:server");
        QCOMPARE(model.data(idx, MemberListModel::DisplayNameRole).toString(), "Ali");
        QCOMPARE(model.data(idx, MemberListModel::NicknameRole).toString(), "Ali");
        QCOMPARE(model.data(idx, MemberListModel::AvatarUrlRole).toString(), "mxc://server/abc");
        QCOMPARE(model.data(idx, MemberListModel::IsBotRole).toBool(), true);
        QCOMPARE(model.data(idx, MemberListModel::MembershipRole).toString(), "join");
    }

    // The filter the handler's loop relies on to skip a row rather than build
    // a useless event from it.
    void testMembersReplySkipsNonJoinAndNonMemberRows()
    {
        QVERIFY(!bsfchat::client::joinedMemberEventFromJson(
                     membersRow("@alice:server", "Ali", QString(), QString(), false,
                                QStringLiteral("leave")))
                     .has_value());
        QVERIFY(!bsfchat::client::joinedMemberEventFromJson(
                     membersRow("@alice:server", "Ali", QString(), QString(), false,
                                QStringLiteral("ban")))
                     .has_value());
        QVERIFY(!bsfchat::client::joinedMemberEventFromJson(
                     membersRow("@alice:server", "Ali", QString(), QString(), false,
                                QStringLiteral("invite")))
                     .has_value());

        QJsonObject notAMember = membersRow("@alice:server", "Ali");
        notAMember["type"] = QStringLiteral("m.room.message");
        QVERIFY(!bsfchat::client::joinedMemberEventFromJson(notAMember).has_value());

        // A row with no content at all must not throw or produce a member.
        QVERIFY(!bsfchat::client::joinedMemberEventFromJson(QJsonObject{}).has_value());
    }

    // The guard that makes the list above maintainable: every content key
    // MemberListModel::processEvent READS must be named in MemberJson.h.
    //
    // Without it, this whole class of bug comes back the next time a field is
    // added to the model — the model reads it, /sync carries it, the rebuild
    // does not, and nothing fails. This is a source scan, in the spirit of
    // test_qml_hygiene.cpp: it cannot prove the rebuild is correct, but it
    // fails on the commit that introduces the omission.
    void testMemberJsonNamesEveryContentKeyTheModelReads()
    {
        const QString modelSrc =
            readSource(QStringLiteral(BSFCHAT_SRC_DIR "/model/MemberListModel.cpp"));
        const QString rebuildSrc =
            readSource(QStringLiteral(BSFCHAT_SRC_DIR "/net/MemberJson.h"));
        QVERIFY2(!modelSrc.isEmpty() && !rebuildSrc.isEmpty(),
                 "sources not readable — check BSFCHAT_SRC_DIR");

        // Matches the spellings the model uses:
        //   content.data.value("displayname", "")
        //   content.data.value(std::string("bsfchat.nickname"), std::string())
        //   jsonsafe::qstr(event.content.data, "displayname")
        //
        // Spelled with escapes rather than R"(...)": moc's lexer does not
        // survive a raw string containing a quote — it loses track of the rest
        // of the file, finds no Q_OBJECT, and the test links with no vtable.
        static const QRegularExpression reader(
            QStringLiteral("(?:content\\.data\\.value\\(\\s*(?:std::string\\(\\s*)?"
                           "|jsonsafe::\\w+\\(\\s*event\\.content\\.data,\\s*)\"([^\"]+)\""));

        QStringList keys;
        auto it = reader.globalMatch(modelSrc);
        while (it.hasNext()) {
            const QString key = it.next().captured(1);
            if (!keys.contains(key)) keys << key;
        }
        // If this trips, the regex stopped matching the model — fix it here
        // rather than letting the check silently pass on an empty list.
        QVERIFY2(keys.size() >= 5,
                 qPrintable(QStringLiteral("expected the model to read at least 5 member "
                                           "content keys, found: ") + keys.join(", ")));

        for (const QString& key : keys) {
            QVERIFY2(rebuildSrc.contains(QLatin1Char('"') + key + QLatin1Char('"')),
                     qPrintable(QStringLiteral(
                         "MemberListModel::processEvent reads member content key \"%1\", but "
                         "net/MemberJson.h never names it — every member built from a /members "
                         "reply will have it blank until /sync happens to resend that member.")
                         .arg(key)));
        }
    }

    // ── speaking state ──────────────────────────────────────────────────
    //
    // IsSpeakingRole is the only role on this model that no member event
    // carries. ServerConnection pushes VoiceEngine's levels in — the same
    // numbers the voice grid reads through peerLevel()/micLevel() — and the
    // model turns a stream of floats into an edge.
    //
    // Everything below drives setVoiceLevelAt()/expireSpeakingAt() with an
    // explicit clock rather than the wall one. A test that slept out a 400 ms
    // hold would cost 400 ms per case and would still be a flake on a loaded
    // machine, which is the wrong trade for an assertion about a threshold.

    void testSpeakingIsFalseUntilSomebodySaysOtherwise()
    {
        MemberListModel model;
        model.processEvent(makeMemberEvent("@alice:server", "Alice", "join"));
        QCOMPARE(model.data(model.index(0), MemberListModel::IsSpeakingRole).toBool(),
                 false);
        QCOMPARE(model.isSpeaking("@alice:server"), false);
        // Role name, because the QML reads `model.isSpeaking` and a rename
        // here would fail nowhere else.
        QCOMPARE(model.roleNames().value(MemberListModel::IsSpeakingRole),
                 QByteArray("isSpeaking"));
    }

    void testALevelOverTheFloorMakesAMemberSpeak()
    {
        MemberListModel model;
        model.processEvent(makeMemberEvent("@alice:server", "Alice", "join"));

        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        model.setVoiceLevelAt("@alice:server", 0.30f, 1000);

        QCOMPARE(model.data(model.index(0), MemberListModel::IsSpeakingRole).toBool(),
                 true);
        QCOMPARE(spy.count(), 1);
        // Exactly one role, and the right one: an empty role list means
        // "every role changed", which re-evaluates every binding on the row —
        // avatar, presence, role colour — 12 times a second for the length of
        // the call.
        const auto roles = spy.at(0).at(2).value<QList<int>>();
        QCOMPARE(roles, QList<int>{int(MemberListModel::IsSpeakingRole)});
    }

    void testALevelUnderTheFloorIsNotSpeech()
    {
        MemberListModel model;
        model.processEvent(makeMemberEvent("@alice:server", "Alice", "join"));

        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        // Room tone, and the floor itself — the comparison is strictly
        // greater-than, so the boundary value is silence.
        model.setVoiceLevelAt("@alice:server", 0.01f, 1000);
        model.setVoiceLevelAt("@alice:server",
                              MemberListModel::kSpeakingLevelFloor, 1000);

        QCOMPARE(model.isSpeaking("@alice:server"), false);
        QCOMPARE(spy.count(), 0);
    }

    // The reason the hold exists. Speech is gaps: the silence between two
    // words drops below the floor, and without a hold the ring would strobe
    // and the accessible name would change mid-sentence.
    void testTheHoldCarriesAMemberAcrossTheGapBetweenWords()
    {
        MemberListModel model;
        model.processEvent(makeMemberEvent("@alice:server", "Alice", "join"));

        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        model.setVoiceLevelAt("@alice:server", 0.30f, 1000);
        QCOMPARE(model.isSpeaking("@alice:server"), true);

        // 200 ms later, mid-gap. Nothing arrives that clears the floor, and
        // nothing expires.
        QCOMPARE(model.expireSpeakingAt(1200), 0);
        QCOMPARE(model.isSpeaking("@alice:server"), true);

        // Next word. The hold is re-armed, and — this is the part that keeps
        // the screen reader quiet — no second dataChanged is emitted, because
        // nothing the view can see has changed.
        model.setVoiceLevelAt("@alice:server", 0.40f, 1250);
        QCOMPARE(spy.count(), 1);

        // What was the original deadline (1400) is now past, but the re-arm
        // moved it to 1650.
        QCOMPARE(model.expireSpeakingAt(1450), 0);
        QCOMPARE(model.isSpeaking("@alice:server"), true);
    }

    void testTheHoldRunsOutWhenTheTalkingStops()
    {
        MemberListModel model;
        model.processEvent(makeMemberEvent("@alice:server", "Alice", "join"));

        model.setVoiceLevelAt("@alice:server", 0.30f, 1000);
        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);

        // Exactly on the deadline, which is the release edge.
        QCOMPARE(model.expireSpeakingAt(1000 + MemberListModel::kSpeakingHoldMs), 1);
        QCOMPARE(model.isSpeaking("@alice:server"), false);
        QCOMPARE(model.data(model.index(0), MemberListModel::IsSpeakingRole).toBool(),
                 false);
        QCOMPARE(spy.count(), 1);
        const auto roles = spy.at(0).at(2).value<QList<int>>();
        QCOMPARE(roles, QList<int>{int(MemberListModel::IsSpeakingRole)});

        // Idempotent: a second sweep has nothing to release and says nothing.
        QCOMPARE(model.expireSpeakingAt(9999), 0);
        QCOMPARE(spy.count(), 1);
    }

    void testEachSpeakerIsHeldSeparately()
    {
        MemberListModel model;
        model.processEvent(makeMemberEvent("@alice:server", "Alice", "join"));
        model.processEvent(makeMemberEvent("@bob:server", "Bob", "join"));

        model.setVoiceLevelAt("@alice:server", 0.30f, 1000);
        model.setVoiceLevelAt("@bob:server", 0.30f, 1300);

        QCOMPARE(model.expireSpeakingAt(1400), 1);
        QCOMPARE(model.isSpeaking("@alice:server"), false);
        QCOMPARE(model.isSpeaking("@bob:server"), true);
        QCOMPARE(model.data(model.index(1), MemberListModel::IsSpeakingRole).toBool(),
                 true);
    }

    // peerDisconnected. Somebody who has left the call is not pausing between
    // words, so they do not get the hold.
    void testADepartedPeerStopsSpeakingImmediately()
    {
        MemberListModel model;
        model.processEvent(makeMemberEvent("@alice:server", "Alice", "join"));
        model.processEvent(makeMemberEvent("@bob:server", "Bob", "join"));
        model.setVoiceLevelAt("@alice:server", 0.30f, 1000);
        model.setVoiceLevelAt("@bob:server", 0.30f, 1000);

        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        model.clearVoiceLevel("@alice:server");

        QCOMPARE(model.isSpeaking("@alice:server"), false);
        QCOMPARE(model.isSpeaking("@bob:server"), true);
        QCOMPARE(spy.count(), 1);

        // Clearing somebody who was not speaking is a no-op, not a spurious
        // repaint.
        model.clearVoiceLevel("@alice:server");
        QCOMPARE(spy.count(), 1);
    }

    // teardownVoiceSession. Leaving ends everybody's turn at once rather than
    // draining 400 ms of holds one by one.
    void testLeavingTheCallSilencesEveryone()
    {
        MemberListModel model;
        model.processEvent(makeMemberEvent("@alice:server", "Alice", "join"));
        model.processEvent(makeMemberEvent("@bob:server", "Bob", "join"));
        model.setVoiceLevelAt("@alice:server", 0.30f, 1000);
        model.setVoiceLevelAt("@bob:server", 0.30f, 1000);

        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        model.clearVoiceLevels();

        QCOMPARE(model.isSpeaking("@alice:server"), false);
        QCOMPARE(model.isSpeaking("@bob:server"), false);
        QCOMPARE(spy.count(), 2);
        QCOMPARE(model.data(model.index(0), MemberListModel::IsSpeakingRole).toBool(),
                 false);
        QCOMPARE(model.data(model.index(1), MemberListModel::IsSpeakingRole).toBool(),
                 false);
    }

    // The race the state is keyed by user id for: a voice level can land
    // before the m.room.member event that creates the row (joining a call and
    // a channel at once), and the roster is cleared and rebuilt on every room
    // switch while the call carries on. Neither may lose the state, and
    // neither may crash.
    void testSpeakingSurvivesTheRowNotBeingThereYet()
    {
        MemberListModel model;
        model.setVoiceLevelAt("@alice:server", 0.30f, 1000);
        QCOMPARE(model.rowCount(), 0);
        QCOMPARE(model.isSpeaking("@alice:server"), true);

        model.processEvent(makeMemberEvent("@alice:server", "Alice", "join"));
        QCOMPARE(model.data(model.index(0), MemberListModel::IsSpeakingRole).toBool(),
                 true);
    }

    void testSpeakingSurvivesARoomSwitch()
    {
        MemberListModel model;
        model.processEvent(makeMemberEvent("@alice:server", "Alice", "join"));
        model.setVoiceLevelAt("@alice:server", 0.30f, 1000);

        // clear() is the room switch. The call did not end, so Alice is still
        // talking when the next channel's roster arrives.
        model.clear();
        QCOMPARE(model.rowCount(), 0);
        model.processEvent(makeMemberEvent("@alice:server", "Alice", "join"));
        QCOMPARE(model.data(model.index(0), MemberListModel::IsSpeakingRole).toBool(),
                 true);
    }

    void testAnEmptyUserIdIsIgnored()
    {
        MemberListModel model;
        model.setVoiceLevelAt(QString(), 0.30f, 1000);
        QCOMPARE(model.isSpeaking(QString()), false);
    }

    // MarkdownParser tests
    void testMarkdownBold()
    {
        QString result = MarkdownParser::toHtml("This is **bold** text");
        QVERIFY(result.contains("<b>bold</b>"));
    }

    void testMarkdownItalic()
    {
        QString result = MarkdownParser::toHtml("This is *italic* text");
        QVERIFY(result.contains("<i>italic</i>"));
    }

    void testMarkdownInlineCode()
    {
        QString result = MarkdownParser::toHtml("Use `code` here");
        QVERIFY(result.contains("<code"));
        QVERIFY(result.contains("code"));
    }

    void testMarkdownLinks()
    {
        QString result = MarkdownParser::toHtml("Visit [Google](https://google.com)");
        QVERIFY(result.contains("<a href"));
        QVERIFY(result.contains("Google"));
        QVERIFY(result.contains("https://google.com"));
    }

    void testMarkdownPlainText()
    {
        QString result = MarkdownParser::toHtml("Just plain text");
        QVERIFY(result.contains("Just plain text"));
        QVERIFY(!result.contains("<b>"));
        QVERIFY(!result.contains("<i>"));
    }

    void testMarkdownHtmlEscaping()
    {
        QString result = MarkdownParser::toHtml("<script>alert('xss')</script>");
        QVERIFY(!result.contains("<script>"));
        QVERIFY(result.contains("&lt;script&gt;"));
    }

    // --- media download URLs -------------------------------------------
    //
    // These four used to assert the OPPOSITE: that the URL ended in
    // "?access_token=<the viewer's 90-day session token>". That was the
    // exfiltration channel of the one-click account takeover (audit A1) and it
    // wrote every user's live token into nginx's access log on every fetch.
    //
    // The token is gone. buildMediaDownloadUrl now returns the bare object URL
    // and nothing else; a URL that actually fetches is composed by
    // MediaTicketCache from a short-lived server-signed ticket.

    void testMediaUrlCarriesNoCredential()
    {
        const QString url = bsfchat::client::buildMediaDownloadUrl(
            "https://bsfchat.example", "mxc://bsfchat.example/AbCdEf");
        QCOMPARE(url, QStringLiteral("https://bsfchat.example")
                      + QString::fromUtf8(bsfchat::api_path::kMediaDownload)
                      + QStringLiteral("bsfchat.example/AbCdEf"));
        QVERIFY(!url.contains("access_token"));
        QVERIFY(!url.contains(QLatin1Char('?')));
    }

    void testMediaUrlRejectsNonMxcAndEmptyHomeserver()
    {
        QVERIFY(bsfchat::client::buildMediaDownloadUrl("https://h", "http://evil/x").isEmpty());
        QVERIFY(bsfchat::client::buildMediaDownloadUrl("", "mxc://h/id").isEmpty());
    }

    void testTicketUrlCarriesTheTicketAndTheSignedExpiry()
    {
        // `exp` goes out verbatim because it is inside the signature; the
        // ticket is percent-encoded because nothing guarantees a base64url
        // payload stays query-safe if the format ever changes.
        const QString url = bsfchat::client::MediaTicketCache::composeUrl(
            "https://h", "mxc://h/id", "QGE6aA.sig+/=", 1700000000);
        QVERIFY(url.startsWith("https://h"));
        QVERIFY(url.contains("/id?mt="));
        QVERIFY(url.endsWith("&exp=1700000000"));
        QVERIFY(!url.contains("access_token"));
        QVERIFY(url.contains("%2B")); // the '+' survived as an escape
    }

    void testTicketCacheMintsOnceThenServesFromCache()
    {
        bsfchat::client::MediaTicketCache cache;
        cache.setHomeserver("https://h");
        QSignalSpy mints(&cache, &bsfchat::client::MediaTicketCache::mintRequested);

        // No ticket yet: "" now, and exactly one mint scheduled however many
        // times a binding asks.
        QVERIFY(cache.urlFor("mxc://h/id").isEmpty());
        QVERIFY(cache.urlFor("mxc://h/id").isEmpty());
        QVERIFY(mints.wait(500));
        QCOMPARE(mints.count(), 1);

        cache.storeTicket("mxc://h/id", "tkt", 1700000000, 300000);
        QVERIFY(cache.urlFor("mxc://h/id").contains("mt=tkt"));
        QCOMPARE(mints.count(), 1); // served from cache, no second mint
    }

    void testTicketCacheAnnouncesLateArrivals()
    {
        bsfchat::client::MediaTicketCache cache;
        cache.setHomeserver("https://h");
        QSignalSpy ready(&cache, &bsfchat::client::MediaTicketCache::ticketReady);

        cache.storeTicket("mxc://h/id", "tkt", 1700000000, 300000);
        QCOMPARE(ready.count(), 1);
        QCOMPARE(ready.at(0).at(0).toString(), QStringLiteral("mxc://h/id"));
        QVERIFY(ready.at(0).at(1).toString().contains("mt=tkt"));
    }

    void testTicketCacheRefreshesBeforeExpiryWithoutBlanking()
    {
        // The property that keeps a long-lived Image from blinking: inside the
        // refresh margin the cache keeps serving the still-valid URL AND mints
        // a replacement, rather than going empty and waiting.
        qint64 now = 1000000;
        bsfchat::client::MediaTicketCache cache(nullptr, [&now] { return now; });
        cache.setHomeserver("https://h");
        QSignalSpy mints(&cache, &bsfchat::client::MediaTicketCache::mintRequested);

        cache.storeTicket("mxc://h/id", "tkt", 1700000000, 300000);
        QVERIFY(!cache.urlFor("mxc://h/id").isEmpty());
        QCOMPARE(mints.count(), 0);

        // Past the margin, still live.
        now += 300000 - bsfchat::client::MediaTicketCache::kRefreshMarginMs + 1;
        QVERIFY(!cache.urlFor("mxc://h/id").isEmpty());
        QVERIFY(mints.wait(500));
        QCOMPARE(mints.count(), 1);

        // Past the deadline: nothing to serve.
        now += bsfchat::client::MediaTicketCache::kRefreshMarginMs + 1;
        QVERIFY(cache.urlFor("mxc://h/id").isEmpty());
    }

    void testTicketCacheBacksOffOnRefusal()
    {
        // An object in a channel the user cannot see answers 404 forever. Without
        // a backoff that is one HTTP request per binding evaluation, per repaint.
        qint64 now = 1000000;
        bsfchat::client::MediaTicketCache cache(nullptr, [&now] { return now; });
        cache.setHomeserver("https://h");
        QSignalSpy mints(&cache, &bsfchat::client::MediaTicketCache::mintRequested);

        QVERIFY(cache.urlFor("mxc://h/nope").isEmpty());
        QVERIFY(mints.wait(500));
        QCOMPARE(mints.count(), 1);
        cache.mintFailed("mxc://h/nope", "404");

        for (int i = 0; i < 20; ++i) QVERIFY(cache.urlFor("mxc://h/nope").isEmpty());
        QTest::qWait(50);
        QCOMPARE(mints.count(), 1);

        now += bsfchat::client::MediaTicketCache::kFirstBackoffMs + 1;
        QVERIFY(cache.urlFor("mxc://h/nope").isEmpty());
        QVERIFY(mints.wait(500));
        QCOMPARE(mints.count(), 2);
    }

    void testTicketCacheIsClearedWhenTheSessionChanges()
    {
        // A ticket names the user it was minted for, so another session's are
        // worthless — and a stale one would be handed to an Image until it aged
        // out.
        bsfchat::client::MediaTicketCache cache;
        cache.setHomeserver("https://h");
        cache.storeTicket("mxc://h/id", "tkt", 1700000000, 300000);
        QVERIFY(cache.hasLiveTicket("mxc://h/id"));

        cache.clear();
        QVERIFY(!cache.hasLiveTicket("mxc://h/id"));
        QVERIFY(cache.urlFor("mxc://h/id").isEmpty());
    }

    void testMessageModelResolvesMediaThroughTheTicketCache()
    {
        MessageModel model;
        model.setHomeserver("https://bsfchat.example");

        // With no cache there is deliberately no URL at all. The only other
        // thing it could return is one with a credential in it.
        QVERIFY(model.resolveMediaUrl("mxc://bsfchat.example/id").isEmpty());

        bsfchat::client::MediaTicketCache cache;
        cache.setHomeserver("https://bsfchat.example");
        model.setMediaTicketCache(&cache);

        QVERIFY(model.resolveMediaUrl("mxc://bsfchat.example/id").isEmpty());
        cache.storeTicket("mxc://bsfchat.example/id", "tkt", 1700000000, 300000);
        const QString url = model.resolveMediaUrl("mxc://bsfchat.example/id");
        QVERIFY(url.contains("mt=tkt"));
        QVERIFY(!url.contains("access_token"));
    }

    void testMessageModelRepaintsTheRowWhenATicketArrives()
    {
        // The whole reason resolveMediaUrl is allowed to answer "": the row's
        // mediaUrl has to become real on its own once the ticket lands.
        MessageModel model;
        model.setHomeserver("https://bsfchat.example");
        bsfchat::client::MediaTicketCache cache;
        cache.setHomeserver("https://bsfchat.example");
        model.setMediaTicketCache(&cache);

        bsfchat::RoomEvent event = makeMessageEvent("$img", "@a:h", "pic.png");
        event.content.data["msgtype"] = "m.image";
        event.content.data["url"] = "mxc://bsfchat.example/PicId";
        model.appendEvent(event, "@me:h");

        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.data(model.index(0, 0), MessageModel::MediaMxcRole).toString(),
                 QStringLiteral("mxc://bsfchat.example/PicId"));
        QVERIFY(model.data(model.index(0, 0),
                           MessageModel::MediaUrlRole).toString().isEmpty());

        QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
        cache.storeTicket("mxc://bsfchat.example/PicId", "tkt", 1700000000, 300000);

        QCOMPARE(changed.count(), 1);
        const QString baked = model.data(model.index(0, 0),
                                         MessageModel::MediaUrlRole).toString();
        QVERIFY(baked.contains("mt=tkt"));
        QVERIFY(!baked.contains("access_token"));
        QCOMPARE(baked, model.resolveMediaUrl("mxc://bsfchat.example/PicId"));
    }

    // --- event-id indexing / targeted repaints ---------------------------
    // MessageModel used to answer "which row is event X?" with a linear scan
    // in six separate places, and refreshDisplayNames() repainted the whole
    // model for a single rename. These tests pin the row-level behaviour so
    // the index can't silently drift out of step with m_messages.

    void testMessageModelIndexForEventId()
    {
        MessageModel model;
        for (int i = 0; i < 5; ++i) {
            model.appendEvent(makeMessageEvent("$ev" + std::to_string(i),
                                               "@alice:server", "m", 1000 + i * 1000),
                              "@bob:server");
        }
        QCOMPARE(model.indexForEventId("$ev0"), 0);
        QCOMPARE(model.indexForEventId("$ev4"), 4);
        QCOMPARE(model.indexForEventId("$nope"), -1);
        QCOMPARE(model.indexForEventId(QString()), -1);
    }

    void testMessageModelPrependRebuildsIndex()
    {
        MessageModel model;
        model.appendEvent(makeMessageEvent("$new1", "@alice:server", "new", 3000),
                          "@bob:server");
        model.appendEvent(makeMessageEvent("$new2", "@alice:server", "newer", 4000),
                          "@bob:server");

        QVector<bsfchat::RoomEvent> older{
            makeMessageEvent("$old1", "@alice:server", "old", 1000),
            makeMessageEvent("$old2", "@alice:server", "older", 2000),
        };
        model.prependEvents(older, "@bob:server");
        QCOMPARE(model.rowCount(), 4);

        // Every existing row shifted by two; the index has to follow, or an
        // edit lands on the wrong message.
        QCOMPARE(model.indexForEventId("$old1"), 0);
        QCOMPARE(model.indexForEventId("$new1"), 2);
        QCOMPARE(model.indexForEventId("$new2"), 3);

        model.appendEvent(makeEditEvent("$edit", "@alice:server", "$new1", "edited"),
                          "@bob:server");
        QCOMPARE(model.data(model.index(2), MessageModel::BodyRole).toString(), "edited");
        QCOMPARE(model.data(model.index(3), MessageModel::BodyRole).toString(), "newer");
    }

    void testMessageModelPrependIgnoresDuplicatesWithinBatch()
    {
        MessageModel model;
        QVector<bsfchat::RoomEvent> page{
            makeMessageEvent("$a", "@alice:server", "one", 1000),
            makeMessageEvent("$a", "@alice:server", "one", 1000),
            makeMessageEvent("$b", "@alice:server", "two", 2000),
        };
        model.prependEvents(page, "@bob:server");
        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(model.indexForEventId("$b"), 1);
    }

    void testMessageModelEditRepaintsOnlyTargetRow()
    {
        MessageModel model;
        for (int i = 0; i < 6; ++i) {
            model.appendEvent(makeMessageEvent("$ev" + std::to_string(i),
                                               "@alice:server", "m", 1000 + i * 1000),
                              "@bob:server");
        }

        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        model.appendEvent(makeEditEvent("$edit", "@alice:server", "$ev2", "fixed"),
                          "@bob:server");

        QCOMPARE(spy.count(), 1);
        QCOMPARE(spy.at(0).at(0).value<QModelIndex>().row(), 2);
        QCOMPARE(spy.at(0).at(1).value<QModelIndex>().row(), 2);
        const auto roles = spy.at(0).at(2).value<QList<int>>();
        QVERIFY(roles.contains(MessageModel::BodyRole));
        QCOMPARE(model.data(model.index(2), MessageModel::BodyRole).toString(), "fixed");
        QCOMPARE(model.data(model.index(2), MessageModel::EditedRole).toBool(), true);
    }

    void testMessageModelReactionRepaintsOnlyTargetRow()
    {
        MessageModel model;
        for (int i = 0; i < 4; ++i) {
            model.appendEvent(makeMessageEvent("$ev" + std::to_string(i),
                                               "@alice:server", "m", 1000 + i * 1000),
                              "@bob:server");
        }

        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        model.appendEvent(makeReactionEvent("$r1", "@carol:server", "$ev1", "👍"),
                          "@bob:server");
        QCOMPARE(spy.count(), 1);
        QCOMPARE(spy.at(0).at(0).value<QModelIndex>().row(), 1);
        QCOMPARE(spy.at(0).at(1).value<QModelIndex>().row(), 1);
        QCOMPARE(spy.at(0).at(2).value<QList<int>>(),
                 QList<int>{MessageModel::ReactionsRole});

        QCOMPARE(model.ownReactionEventId("$ev1", "👍", "@carol:server"), "$r1");
        QVERIFY(model.ownReactionEventId("$ev1", "👍", "@dave:server").isEmpty());
        QVERIFY(model.ownReactionEventId("$missing", "👍", "@carol:server").isEmpty());

        // Redacting the reaction must land on the same row, not rescan.
        spy.clear();
        bsfchat::RoomEvent redaction;
        redaction.event_id = "$red1";
        redaction.sender = "@carol:server";
        redaction.type = std::string(bsfchat::event_type::kRoomRedaction);
        redaction.origin_server_ts = 9000;
        redaction.content.data = {{"redacts", "$r1"}};
        model.appendEvent(redaction, "@bob:server");

        QCOMPARE(spy.count(), 1);
        QCOMPARE(spy.at(0).at(0).value<QModelIndex>().row(), 1);
        QVERIFY(model.ownReactionEventId("$ev1", "👍", "@carol:server").isEmpty());
    }

    // ── U-H5: a redacted message leaves the timeline ─────────────────
    //
    // The redaction branch used to say message redactions were "handled
    // elsewhere" and elsewhere did not exist, so a deleted message sat in
    // the view until the room was re-entered.

    void testRedactionRemovesTheMessageRow()
    {
        MessageModel model;
        for (int i = 0; i < 4; ++i) {
            model.appendEvent(makeMessageEvent("$ev" + std::to_string(i),
                                               "@alice:server", "m", 1000 + i * 1000),
                              "@bob:server");
        }
        QCOMPARE(model.rowCount(), 4);

        QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
        QSignalSpy counted(&model, &MessageModel::countChanged);
        model.appendEvent(makeRedactionEvent("$red", "@alice:server", "$ev1"),
                          "@bob:server");

        QCOMPARE(model.rowCount(), 3);
        QCOMPARE(removed.count(), 1);
        QCOMPARE(removed.at(0).at(1).toInt(), 1);   // first
        QCOMPARE(removed.at(0).at(2).toInt(), 1);   // last
        QCOMPARE(counted.count(), 1);

        // The survivors closed up, and the index followed them.
        QCOMPARE(model.indexForEventId("$ev1"), -1);
        QCOMPARE(model.indexForEventId("$ev2"), 1);
        QCOMPARE(model.indexForEventId("$ev3"), 2);
        QCOMPARE(model.data(model.index(1), MessageModel::EventIdRole).toString(),
                 "$ev2");
    }

    // The row that inherits the deleted one's slot has a new predecessor,
    // so its sender header and date separator may have flipped.
    void testRedactionRepaintsTheRowThatSlidUp()
    {
        MessageModel model;
        model.appendEvent(makeMessageEvent("$a", "@alice:server", "one", 1000),
                          "@bob:server");
        model.appendEvent(makeMessageEvent("$b", "@alice:server", "two", 2000),
                          "@bob:server");
        model.appendEvent(makeMessageEvent("$c", "@carol:server", "three", 3000),
                          "@bob:server");

        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        model.appendEvent(makeRedactionEvent("$red", "@alice:server", "$b"),
                          "@bob:server");

        QCOMPARE(spy.count(), 1);
        QCOMPARE(spy.at(0).at(0).value<QModelIndex>().row(), 1);
        const auto roles = spy.at(0).at(2).value<QList<int>>();
        QVERIFY(roles.contains(MessageModel::ShowSenderRole));
        QVERIFY(roles.contains(MessageModel::ShowDateSeparator));
    }

    // Reaction redactions must keep working — they share the branch.
    void testRedactionOfAReactionDoesNotRemoveARow()
    {
        MessageModel model;
        model.appendEvent(makeMessageEvent("$ev0", "@alice:server", "m", 1000),
                          "@bob:server");
        model.appendEvent(makeReactionEvent("$r1", "@carol:server", "$ev0", "\xf0\x9f\x91\x8d"),
                          "@bob:server");

        QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
        model.appendEvent(makeRedactionEvent("$red", "@carol:server", "$r1"),
                          "@bob:server");

        QCOMPARE(removed.count(), 0);
        QCOMPARE(model.rowCount(), 1);
    }

    // Reaching us twice — once optimistically from redactEvent, once from
    // /sync — must not remove a second, innocent row.
    void testRedactionIsIdempotentAndIgnoresUnknownTargets()
    {
        MessageModel model;
        model.appendEvent(makeMessageEvent("$a", "@alice:server", "one", 1000),
                          "@bob:server");
        model.appendEvent(makeMessageEvent("$b", "@alice:server", "two", 2000),
                          "@bob:server");

        QVERIFY(model.removeMessage("$a"));
        QCOMPARE(model.rowCount(), 1);
        // Second delivery of the same redaction.
        QVERIFY(!model.removeMessage("$a"));
        model.appendEvent(makeRedactionEvent("$red", "@alice:server", "$a"),
                          "@bob:server");
        QCOMPARE(model.rowCount(), 1);
        // Never-loaded target.
        model.appendEvent(makeRedactionEvent("$red2", "@alice:server", "$gone"),
                          "@bob:server");
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.data(model.index(0), MessageModel::EventIdRole).toString(), "$b");
    }

    // Deleting a thread reply shrinks its root's badge.
    void testRedactionOfAThreadReplyUpdatesTheRootCount()
    {
        MessageModel model;
        model.appendEvent(makeMessageEvent("$root", "@alice:server", "topic", 1000),
                          "@bob:server");
        model.appendEvent(makeThreadReply("$t1", "@carol:server", "$root", "a", 2000),
                          "@bob:server");
        model.appendEvent(makeThreadReply("$t2", "@carol:server", "$root", "b", 3000),
                          "@bob:server");
        QCOMPARE(model.threadReplyCount("$root"), 2);

        model.appendEvent(makeRedactionEvent("$red", "@carol:server", "$t1"),
                          "@bob:server");
        QCOMPARE(model.threadReplyCount("$root"), 1);
        QCOMPARE(model.data(model.index(0), MessageModel::ThreadReplyCountRole).toInt(), 1);
    }

    // The reaction bookkeeping for a deleted message has to go with it, or
    // a later reaction redaction resolves an event id with no row.
    void testRedactionDropsTheDeletedMessagesReactionIndex()
    {
        MessageModel model;
        model.appendEvent(makeMessageEvent("$a", "@alice:server", "one", 1000),
                          "@bob:server");
        model.appendEvent(makeMessageEvent("$b", "@alice:server", "two", 2000),
                          "@bob:server");
        model.appendEvent(makeReactionEvent("$r1", "@carol:server", "$a", "\xf0\x9f\x91\x8d"),
                          "@bob:server");
        QCOMPARE(model.ownReactionEventId("$a", "\xf0\x9f\x91\x8d", "@carol:server"), "$r1");

        model.appendEvent(makeRedactionEvent("$red", "@alice:server", "$a"),
                          "@bob:server");
        QCOMPARE(model.rowCount(), 1);

        // The reaction's redaction now names nothing. It must be a no-op,
        // not a removal of the row that took $a's place.
        QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
        model.appendEvent(makeRedactionEvent("$red2", "@carol:server", "$r1"),
                          "@bob:server");
        QCOMPARE(removed.count(), 0);
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.data(model.index(0), MessageModel::EventIdRole).toString(), "$b");
    }

    // ── U-M7: the former row 0 is repainted on prepend ───────────────
    //
    // ShowSenderRole and ShowDateSeparator both special-case row 0 as
    // "always true" and otherwise compare against the previous row. After
    // a back-pagination the old row 0 is no longer row 0, but the view had
    // no reason to re-query it — so it kept a sender header and a date
    // separator it no longer earns, at every page boundary.

    void testPrependRepaintsTheFormerFirstRow()
    {
        MessageModel model;
        // One message from alice, then two older ones from alice on the
        // same day: after the prepend the former row 0 is a continuation.
        model.appendEvent(makeMessageEvent("$new", "@alice:server", "new", 300000),
                          "@bob:server");
        QCOMPARE(model.data(model.index(0), MessageModel::ShowSenderRole).toBool(), true);
        QCOMPARE(model.data(model.index(0), MessageModel::ShowDateSeparator).toBool(), true);

        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        QVector<bsfchat::RoomEvent> older{
            makeMessageEvent("$old1", "@alice:server", "old", 100000),
            makeMessageEvent("$old2", "@alice:server", "older", 200000),
        };
        model.prependEvents(older, "@bob:server");

        QCOMPARE(spy.count(), 1);
        QCOMPARE(spy.at(0).at(0).value<QModelIndex>().row(), 2);
        QCOMPARE(spy.at(0).at(1).value<QModelIndex>().row(), 2);
        const auto roles = spy.at(0).at(2).value<QList<int>>();
        QVERIFY(roles.contains(MessageModel::ShowSenderRole));
        QVERIFY(roles.contains(MessageModel::ShowDateSeparator));

        // And the value the repaint exists to correct.
        QCOMPARE(model.data(model.index(2), MessageModel::ShowSenderRole).toBool(), false);
        QCOMPARE(model.data(model.index(2), MessageModel::ShowDateSeparator).toBool(), false);
    }

    void testPrependOfNothingEmitsNothing()
    {
        MessageModel model;
        model.appendEvent(makeMessageEvent("$a", "@alice:server", "one", 1000),
                          "@bob:server");
        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);
        // Already loaded — the whole batch dedupes away.
        QVector<bsfchat::RoomEvent> page{
            makeMessageEvent("$a", "@alice:server", "one", 1000),
        };
        model.prependEvents(page, "@bob:server");
        QCOMPARE(inserted.count(), 0);
        QCOMPARE(spy.count(), 0);
    }

    // ── U-M8: the thread drawer's list is a live proxy ───────────────
    //
    // It used to be a plain JS array rebuilt from eventPreview() +
    // threadReplies() every time the room's message count ticked. Two
    // consequences, both visible: an edit or a reaction inside a thread
    // never showed (neither changes the count, and nothing else re-ran the
    // builder), and every rebuild handed the ListView a brand-new model
    // object, so the drawer's scroll position jumped to the top.

    void testThreadModelHoldsRootAndItsRepliesOnly()
    {
        MessageModel model;
        model.appendEvent(makeMessageEvent("$root", "@alice:server", "topic", 1000),
                          "@bob:server");
        model.appendEvent(makeMessageEvent("$other", "@alice:server", "unrelated", 1500),
                          "@bob:server");
        model.appendEvent(makeThreadReply("$t1", "@carol:server", "$root", "a", 2000),
                          "@bob:server");
        model.appendEvent(makeMessageEvent("$root2", "@alice:server", "other topic", 2500),
                          "@bob:server");
        model.appendEvent(makeThreadReply("$u1", "@carol:server", "$root2", "x", 2600),
                          "@bob:server");
        model.appendEvent(makeThreadReply("$t2", "@dave:server", "$root", "b", 3000),
                          "@bob:server");

        auto* proxy = qobject_cast<ThreadFilterModel*>(model.threadModel("$root"));
        QVERIFY(proxy != nullptr);

        // Root first, then its replies oldest-first — the order the hand-
        // built array produced, now falling out of the source order.
        QCOMPARE(proxy->rowCount(), 3);
        QCOMPARE(proxy->data(proxy->index(0, 0), MessageModel::EventIdRole).toString(),
                 "$root");
        QCOMPARE(proxy->data(proxy->index(1, 0), MessageModel::EventIdRole).toString(),
                 "$t1");
        QCOMPARE(proxy->data(proxy->index(2, 0), MessageModel::EventIdRole).toString(),
                 "$t2");

        // Another thread's replies and unrelated messages stay out.
        for (int i = 0; i < proxy->rowCount(); ++i) {
            const QString id =
                proxy->data(proxy->index(i, 0), MessageModel::EventIdRole).toString();
            QVERIFY(id != "$other" && id != "$root2" && id != "$u1");
        }
    }

    // The whole point: an edit repaints a row instead of being invisible.
    void testThreadModelSeesAnEditWithoutARowCountChange()
    {
        MessageModel model;
        model.appendEvent(makeMessageEvent("$root", "@alice:server", "topic", 1000),
                          "@bob:server");
        model.appendEvent(makeThreadReply("$t1", "@carol:server", "$root", "typo", 2000),
                          "@bob:server");

        auto* proxy = model.threadModel("$root");
        QVERIFY(proxy != nullptr);
        QCOMPARE(proxy->rowCount(), 2);

        QSignalSpy spy(proxy, &QAbstractItemModel::dataChanged);
        model.appendEvent(makeEditEvent("$e", "@carol:server", "$t1", "fixed"),
                          "@bob:server");

        QCOMPARE(proxy->rowCount(), 2);           // no insert, no reset
        QCOMPARE(spy.count(), 1);
        QCOMPARE(spy.at(0).at(0).value<QModelIndex>().row(), 1);
        QCOMPARE(proxy->data(proxy->index(1, 0), MessageModel::BodyRole).toString(),
                 "fixed");
    }

    void testThreadModelSeesAReaction()
    {
        MessageModel model;
        model.appendEvent(makeMessageEvent("$root", "@alice:server", "topic", 1000),
                          "@bob:server");
        model.appendEvent(makeThreadReply("$t1", "@carol:server", "$root", "a", 2000),
                          "@bob:server");
        auto* proxy = model.threadModel("$root");

        QSignalSpy spy(proxy, &QAbstractItemModel::dataChanged);
        model.appendEvent(makeReactionEvent("$r", "@dave:server", "$t1", "\xf0\x9f\x91\x8d"),
                          "@bob:server");

        QCOMPARE(spy.count(), 1);
        QCOMPARE(spy.at(0).at(2).value<QList<int>>(),
                 QList<int>{MessageModel::ReactionsRole});
    }

    // A new reply is an insert into the proxy, not a rebuild — which is
    // what lets the drawer keep its scroll position.
    void testThreadModelInsertsANewReply()
    {
        MessageModel model;
        model.appendEvent(makeMessageEvent("$root", "@alice:server", "topic", 1000),
                          "@bob:server");
        auto* proxy = model.threadModel("$root");
        QCOMPARE(proxy->rowCount(), 1);

        QSignalSpy inserted(proxy, &QAbstractItemModel::rowsInserted);
        QSignalSpy reset(proxy, &QAbstractItemModel::modelReset);
        model.appendEvent(makeThreadReply("$t1", "@carol:server", "$root", "a", 2000),
                          "@bob:server");

        QCOMPARE(proxy->rowCount(), 2);
        QCOMPARE(inserted.count(), 1);
        QCOMPARE(reset.count(), 0);

        // A reply in a DIFFERENT thread must not touch this proxy at all.
        inserted.clear();
        model.appendEvent(makeMessageEvent("$root2", "@alice:server", "other", 2500),
                          "@bob:server");
        model.appendEvent(makeThreadReply("$u1", "@carol:server", "$root2", "x", 2600),
                          "@bob:server");
        QCOMPARE(proxy->rowCount(), 2);
        QCOMPARE(inserted.count(), 0);
    }

    // Redacting a reply removes it from the thread view too (U-H5 seen
    // through the proxy).
    void testThreadModelDropsARedactedReply()
    {
        MessageModel model;
        model.appendEvent(makeMessageEvent("$root", "@alice:server", "topic", 1000),
                          "@bob:server");
        model.appendEvent(makeThreadReply("$t1", "@carol:server", "$root", "a", 2000),
                          "@bob:server");
        model.appendEvent(makeThreadReply("$t2", "@carol:server", "$root", "b", 3000),
                          "@bob:server");
        auto* proxy = model.threadModel("$root");
        QCOMPARE(proxy->rowCount(), 3);

        model.appendEvent(makeRedactionEvent("$red", "@carol:server", "$t1"),
                          "@bob:server");
        QCOMPARE(proxy->rowCount(), 2);
        QCOMPARE(proxy->data(proxy->index(1, 0), MessageModel::EventIdRole).toString(),
                 "$t2");
    }

    // One proxy per model, re-pointed as the user opens another thread.
    void testThreadModelIsReusedAndRetargeted()
    {
        MessageModel model;
        model.appendEvent(makeMessageEvent("$root", "@alice:server", "topic", 1000),
                          "@bob:server");
        model.appendEvent(makeThreadReply("$t1", "@carol:server", "$root", "a", 2000),
                          "@bob:server");
        model.appendEvent(makeMessageEvent("$root2", "@alice:server", "other", 2500),
                          "@bob:server");

        auto* first = model.threadModel("$root");
        auto* second = model.threadModel("$root2");
        QCOMPARE(first, second);
        QCOMPARE(second->rowCount(), 1);
        QCOMPARE(second->data(second->index(0, 0), MessageModel::EventIdRole).toString(),
                 "$root2");

        // An empty root is "no thread open", not an unfiltered timeline.
        QVERIFY(model.threadModel(QString()) == nullptr);
    }

    // A root that is not loaded yet yields an empty view rather than
    // leaking every message in the room into the drawer.
    void testThreadModelIsEmptyForAnUnknownRoot()
    {
        MessageModel model;
        model.appendEvent(makeMessageEvent("$a", "@alice:server", "one", 1000),
                          "@bob:server");
        auto* proxy = model.threadModel("$nope");
        QVERIFY(proxy != nullptr);
        QCOMPARE(proxy->rowCount(), 0);
    }

    // Roles survive the proxy — the drawer renders from the same roles the
    // timeline does, which the snapshot list could never offer.
    void testThreadModelPreservesRoles()
    {
        MessageModel model;
        model.appendEvent(makeMessageEvent("$root", "@alice:server", "topic", 1000),
                          "@bob:server");
        model.appendEvent(makeThreadReply("$t1", "@carol:server", "$root", "reply", 2000),
                          "@bob:server");
        auto* proxy = model.threadModel("$root");

        const auto names = proxy->roleNames();
        QVERIFY(names.value(MessageModel::FormattedBodyRole) == "formattedBody");
        QVERIFY(names.value(MessageModel::MentionsMeRole) == "mentionsMe");
        QCOMPARE(proxy->data(proxy->index(1, 0),
                             MessageModel::SenderRole).toString(), "@carol:server");
        QCOMPARE(proxy->data(proxy->index(1, 0),
                             MessageModel::ThreadRootIdRole).toString(), "$root");
    }

    void testMessageModelThreadReplyCountIsIndexed()
    {
        MessageModel model;
        model.appendEvent(makeMessageEvent("$root", "@alice:server", "topic", 1000),
                          "@bob:server");
        model.appendEvent(makeMessageEvent("$other", "@alice:server", "unrelated", 1500),
                          "@bob:server");
        QCOMPARE(model.threadReplyCount("$root"), 0);

        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        model.appendEvent(makeThreadReply("$t1", "@carol:server", "$root", "re", 2000),
                          "@bob:server");
        model.appendEvent(makeThreadReply("$t2", "@dave:server", "$root", "re2", 3000),
                          "@bob:server");

        QCOMPARE(model.threadReplyCount("$root"), 2);
        QCOMPARE(model.threadReplyCount("$other"), 0);
        QCOMPARE(model.threadReplyCount(QString()), 0);
        QCOMPARE(model.data(model.index(0), MessageModel::ThreadReplyCountRole).toInt(), 2);
        QCOMPARE(model.threadReplies("$root").size(), 2);

        // Each reply refreshes the root's badge, and nothing else.
        QCOMPARE(spy.count(), 2);
        for (const auto& call : spy) {
            QCOMPARE(call.at(0).value<QModelIndex>().row(), 0);
            QCOMPARE(call.at(1).value<QModelIndex>().row(), 0);
            QCOMPARE(call.at(2).value<QList<int>>(),
                     QList<int>{MessageModel::ThreadReplyCountRole});
        }

        model.clear();
        QCOMPARE(model.threadReplyCount("$root"), 0);
    }

    void testMessageModelDisplayNameRefreshIsBounded()
    {
        MessageModel model;
        QMap<QString, QString> cache;
        model.setDisplayNameCache(&cache);
        // alice, bob, alice, bob, alice, bob
        for (int i = 0; i < 6; ++i) {
            model.appendEvent(makeMessageEvent(
                "$ev" + std::to_string(i),
                (i % 2) ? "@bob:server" : "@alice:server", "m", 1000 + i * 1000),
                "@me:server");
        }
        QCOMPARE(model.data(model.index(1), MessageModel::SenderDisplayNameRole).toString(),
                 "bob");

        // One user renames. The whole-model dataChanged this replaced meant a
        // single rename rebuilt every delegate in the timeline.
        cache["@bob:server"] = "Bobby";
        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        model.refreshDisplayNames();

        QCOMPARE(model.data(model.index(1), MessageModel::SenderDisplayNameRole).toString(),
                 "Bobby");
        QCOMPARE(model.data(model.index(0), MessageModel::SenderDisplayNameRole).toString(),
                 "alice");
        // Three of six rows changed, and none of the emissions may reach
        // beyond them.
        QCOMPARE(rowsTouched(spy), 3);
        for (const auto& call : spy) {
            QCOMPARE(call.at(2).value<QList<int>>(),
                     QList<int>{MessageModel::SenderDisplayNameRole});
            QVERIFY(call.at(0).value<QModelIndex>().row() % 2 == 1);
        }

        // A no-op refresh must stay silent rather than repaint.
        spy.clear();
        model.refreshDisplayNames();
        QCOMPARE(spy.count(), 0);
    }

    void testMessageModelDisplayNameRefreshCollapsesManyRanges()
    {
        // Pathological case: every row belongs to a different user and they
        // all resolve at once (an initial member-state batch). The emission
        // count is capped, but must still be bounded by the changed rows.
        MessageModel model;
        QMap<QString, QString> cache;
        model.setDisplayNameCache(&cache);
        constexpr int kRows = 60;
        for (int i = 0; i < kRows; ++i) {
            const std::string user = "@u" + std::to_string(i) + ":server";
            model.appendEvent(makeMessageEvent("$ev" + std::to_string(i), user,
                                               "m", 1000 + i * 1000),
                              "@me:server");
        }
        // Leave row 0 alone so the collapsed span cannot be the whole model.
        for (int i = 1; i < kRows; ++i) {
            cache[QStringLiteral("@u%1:server").arg(i)] = QStringLiteral("User %1").arg(i);
        }

        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        model.refreshDisplayNames();
        QCOMPARE(spy.count(), 1);
        QCOMPARE(spy.at(0).at(0).value<QModelIndex>().row(), 1);
        QCOMPARE(spy.at(0).at(1).value<QModelIndex>().row(), kRows - 1);
    }

    // --- server-reconciled edits -----------------------------------------
    // The server applies edits before sending, so a timeline event arrives
    // with the post-edit body plus a bundle naming the edit and carrying the
    // original. The replacement is ALSO still an ordinary timeline event, so
    // the same edit reaches the client twice and the model has to recognise
    // the second copy as old news.

    void testEditHistorySeededFromServerBundle()
    {
        MessageModel model;
        model.appendEvent(makeReconciledEvent("$msg", "@alice:server",
                                              "second draft", "first draft",
                                              "$edit", 1000, 5000),
                          "@bob:server");

        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.data(model.index(0), MessageModel::BodyRole).toString(),
                 "second draft");
        // The bundle alone is enough to mark the message edited — no sibling
        // event required, which is what makes this correct on a cold load.
        QCOMPARE(model.data(model.index(0), MessageModel::EditedRole).toBool(), true);

        const auto history = model.editHistory("$msg");
        QCOMPARE(history.size(), 2);
        QCOMPARE(history.at(0).toMap().value("body").toString(), "first draft");
        QCOMPARE(history.at(0).toMap().value("timestamp").toLongLong(), 1000);
        QCOMPARE(history.at(1).toMap().value("body").toString(), "second draft");
        // editedAt comes from the bundle, not from the original's ts.
        QCOMPARE(history.at(1).toMap().value("timestamp").toLongLong(), 5000);
        QCOMPARE(history.at(1).toMap().value("isCurrent").toBool(), true);
    }

    void testReconciledEditSiblingDoesNotDuplicateHistory()
    {
        // The regression: the sibling used to push the ALREADY-current body
        // into history and re-set it as the body, so "Show edit history"
        // listed "second draft" twice and never showed "first draft".
        MessageModel model;
        model.appendEvent(makeReconciledEvent("$msg", "@alice:server",
                                              "second draft", "first draft",
                                              "$edit"),
                          "@bob:server");
        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        model.appendEvent(makeEditEvent("$edit", "@alice:server", "$msg",
                                        "second draft"),
                          "@bob:server");

        // Not a row of its own, and not a repaint either — nothing changed.
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(spy.count(), 0);

        const auto history = model.editHistory("$msg");
        QCOMPARE(history.size(), 2);
        QCOMPARE(history.at(0).toMap().value("body").toString(), "first draft");
        QCOMPARE(history.at(1).toMap().value("body").toString(), "second draft");
    }

    void testLiveEditStillAppliesAfterReconciledLoad()
    {
        // Skipping the bundled edit must not turn into skipping *all* edits:
        // a later edit arriving over /sync while the user watches the room has
        // a different event id and still has to land.
        MessageModel model;
        model.appendEvent(makeReconciledEvent("$msg", "@alice:server",
                                              "v2", "v1", "$edit1"),
                          "@bob:server");
        model.appendEvent(makeEditEvent("$edit1", "@alice:server", "$msg", "v2"),
                          "@bob:server");

        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        model.appendEvent(makeEditEvent("$edit2", "@alice:server", "$msg", "v3"),
                          "@bob:server");

        QCOMPARE(model.data(model.index(0), MessageModel::BodyRole).toString(), "v3");
        QCOMPARE(model.data(model.index(0), MessageModel::EditedRole).toBool(), true);
        // Exactly one row repainted — the "(edited)" marker updates in place.
        QCOMPARE(rowsTouched(spy), 1);
        QCOMPARE(spy.at(0).at(0).value<QModelIndex>().row(), 0);

        const auto history = model.editHistory("$msg");
        QCOMPARE(history.size(), 3);
        QCOMPARE(history.at(0).toMap().value("body").toString(), "v1");
        QCOMPARE(history.at(1).toMap().value("body").toString(), "v2");
        QCOMPARE(history.at(2).toMap().value("body").toString(), "v3");
    }

    void testReplayedEditSiblingIsIdempotent()
    {
        // Same edit event twice with no server bundle involved (an ordinary
        // sync replay). The old code appended to history on every copy.
        MessageModel model;
        model.appendEvent(makeMessageEvent("$msg", "@alice:server", "v1", 1000),
                          "@bob:server");
        model.appendEvent(makeEditEvent("$edit", "@alice:server", "$msg", "v2"),
                          "@bob:server");
        model.appendEvent(makeEditEvent("$edit", "@alice:server", "$msg", "v2"),
                          "@bob:server");

        const auto history = model.editHistory("$msg");
        QCOMPARE(history.size(), 2);
        QCOMPARE(history.at(0).toMap().value("body").toString(), "v1");
        QCOMPARE(history.at(1).toMap().value("body").toString(), "v2");
    }

    void testPrependDropsReplacementEvents()
    {
        // Back-pagination used to insert every edit in the fetched page as its
        // own row rendering the "* new text" fallback body.
        MessageModel model;
        QVector<bsfchat::RoomEvent> page{
            makeReconciledEvent("$old1", "@alice:server", "fixed typo",
                                "fxied typo", "$edit1", 1000, 1500),
            makeEditEvent("$edit1", "@alice:server", "$old1", "fixed typo"),
            makeMessageEvent("$old2", "@alice:server", "next", 2000),
        };
        model.prependEvents(page, "@bob:server");

        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(model.indexForEventId("$edit1"), -1);
        QCOMPARE(model.data(model.index(0), MessageModel::BodyRole).toString(),
                 "fixed typo");
        QCOMPARE(model.data(model.index(1), MessageModel::BodyRole).toString(), "next");
        // The prepended original still carries its history from the bundle.
        QCOMPARE(model.data(model.index(0), MessageModel::EditedRole).toBool(), true);
        const auto history = model.editHistory("$old1");
        QCOMPARE(history.size(), 2);
        QCOMPARE(history.at(0).toMap().value("body").toString(), "fxied typo");
    }


    // --- History fills: count what is VISIBLE, not what arrived ----------
    //
    // #notifications, 2026-09-22: 832 message events, 786 of them edits of
    // one bot board, the newest 20 all edits. Opening the room fetched 50 raw
    // events, rendered one row, and the list was too short to scroll — so
    // back-pagination, which only a scroll could trigger, never ran. See
    // util/HistoryFill.h.

    void testRendersAsRowCountsOnlyVisibleMessages()
    {
        QVERIFY(MessageModel::rendersAsRow(hist::message("$m", 1)));
        QVERIFY(!MessageModel::rendersAsRow(hist::edit("$e", "$m", 2, "x")));
        QVERIFY(!MessageModel::rendersAsRow(hist::reaction("$r", "$m")));
        QVERIFY(!MessageModel::rendersAsRow(
            makeRedactionEvent("$x", "@alice:server", "$m")));
        QVERIFY(!MessageModel::rendersAsRow(
            makeMemberEvent("@bob:server", "Bob", "join")));
        // Voice membership. Named explicitly because on THIS server it is
        // the biggest producer of invisible timeline events, and the one
        // most likely to turn a channel open into a multi-page fill: the
        // server writes an m.call.member row on every join, leave and reap
        // sweep (see VoiceSession.cpp), so a channel anyone talks in
        // accumulates them far faster than messages. A dev database taken
        // 2026-09-23 held 164 m.call.member against 51 m.room.message, and
        // one room's newest 50 events contained ZERO renderable rows.
        QVERIFY(!MessageModel::rendersAsRow(hist::callMember("@bob:server", 3)));
    }

    // --- The per-room timeline cache ------------------------------------
    //
    // store/RoomTimelineCache.h. What makes a channel switch instant, and the
    // freshness rule that stops it making the timeline wrong.

    void testTimelineCacheKeepsTheNewestSliceOfEveryRoom()
    {
        bsfchat::client::RoomTimelineCache cache;
        QVERIFY(cache.window("!a") == nullptr);

        for (const auto& e : hist::messagePage(3, "$a", 1000))
            cache.appendLive("!a", e);
        for (const auto& e : hist::messagePage(2, "$b", 1000))
            cache.appendLive("!b", e);

        QCOMPARE(cache.eventCount("!a"), 3);
        QCOMPARE(cache.eventCount("!b"), 2);
        // Rooms are independent, and a room the user has never opened is
        // cached too — that is the point, it makes the FIRST switch fast.
        QCOMPARE(cache.window("!a")->first().event_id, std::string("$a0"));

        // Replaying the same event is a no-op, which matters because /sync
        // repeats event ids freely.
        cache.appendLive("!a", hist::message("$a0", 1000));
        QCOMPARE(cache.eventCount("!a"), 3);
    }

    void testTimelineCacheKeepsOnlyWhatCanEverBeDisplayed()
    {
        // Production, 2026-09-23: 791 m.call.member against 1182
        // m.room.message in the newest 2000 events server-wide, because the
        // server writes one on every voice join, leave and reap sweep. An
        // unfiltered window in a channel people both talk in and sit in
        // voice in would be flushed of messages by a single busy call — and
        // none of those events can ever put a row on screen.
        using bsfchat::client::RoomTimelineCache;
        QVERIFY(RoomTimelineCache::cacheable(hist::message("$m", 1)));
        QVERIFY(RoomTimelineCache::cacheable(hist::edit("$e", "$m", 2, "x")));
        QVERIFY(RoomTimelineCache::cacheable(hist::reaction("$r", "$m")));
        QVERIFY(RoomTimelineCache::cacheable(
            makeRedactionEvent("$x", "@alice:server", "$m")));
        QVERIFY(!RoomTimelineCache::cacheable(hist::callMember("@bob:server", 3)));
        QVERIFY(!RoomTimelineCache::cacheable(
            makeMemberEvent("@bob:server", "Bob", "join")));

        RoomTimelineCache cache;
        cache.appendLive("!a", hist::message("$keep", 1000));
        for (int i = 0; i < 50; ++i)
            cache.appendLive("!a", hist::callMember("@u" + std::to_string(i), 1001 + i));
        cache.appendLive("!a", hist::reaction("$react", "$keep"));

        QCOMPARE(cache.eventCount("!a"), 2);
        QCOMPARE(cache.window("!a")->first().event_id, std::string("$keep"));
        QCOMPARE(cache.window("!a")->last().event_id, std::string("$react"));
    }

    void testTimelineCacheDropsTheOldestAtItsCap()
    {
        bsfchat::client::RoomTimelineCache cache;
        const int cap = bsfchat::client::RoomTimelineCache::kMaxEventsPerRoom;
        for (const auto& e : hist::messagePage(cap + 25, "$e", 1000))
            cache.appendLive("!a", e);

        QCOMPARE(cache.eventCount("!a"), cap);
        // The OLDEST go. A window is only ever replayed as "the newest
        // slice", and head-currency is the property everything rests on.
        QCOMPARE(cache.window("!a")->first().event_id, std::string("$e25"));
        QCOMPARE(cache.window("!a")->last().event_id,
                 "$e" + std::to_string(cap + 24));
    }

    void testTimelineCacheIsStaleUntilASyncVouchesForIt()
    {
        // The freshness rule. A window may only be replayed when the client
        // knows nothing newer is missing, because the fill's first page is
        // PREPENDED under whatever is loaded — replay a stale window and the
        // newest messages land above week-old ones.
        bsfchat::client::RoomTimelineCache cache;
        QVERIFY(!cache.isFresh());

        cache.appendLive("!a", hist::message("$a0", 1000));
        QVERIFY2(!cache.isFresh(),
                 "holding events is not the same as vouching for them");

        cache.markFresh();
        QVERIFY(cache.isFresh());

        // A token the server rejects breaks the chain of syncs that made the
        // window current, so it must stop being replayed — but not be thrown
        // away, because the next full sync makes it good again.
        cache.markStale();
        QVERIFY(!cache.isFresh());
        QCOMPARE(cache.eventCount("!a"), 1);
    }

    void testTimelineCacheRebuildsAStaleWindowFromFetchedHistory()
    {
        bsfchat::client::RoomTimelineCache cache;
        cache.adopt("!a", hist::messagePage(3, "$disk", 1000));
        QCOMPARE(cache.eventCount("!a"), 3);
        QVERIFY(!cache.isFresh());

        // While stale, a fetched page cannot be ordered against what is held
        // — the page may contain messages NEWER than all of it. The window
        // starts over from the page rather than interleaving wrongly.
        cache.prependHistory("!a", hist::messagePage(2, "$net", 9000));
        QCOMPARE(cache.eventCount("!a"), 2);
        QCOMPARE(cache.window("!a")->first().event_id, std::string("$net0"));

        // Once fresh, pages go in FRONT of what is held: a fill walks
        // backwards, so each page is older than the last.
        cache.markFresh();
        cache.prependHistory("!a", hist::messagePage(2, "$older", 100));
        QCOMPARE(cache.eventCount("!a"), 4);
        QCOMPARE(cache.window("!a")->first().event_id, std::string("$older0"));
        QCOMPARE(cache.window("!a")->last().event_id, std::string("$net1"));
    }

    void testTimelineCacheGenerationMovesOnlyWhenTheWindowDoes()
    {
        // ServerConnection skips rewriting a room's window to disk on a
        // switch when this has not moved since the last write — so it must
        // move on every real change and on nothing else.
        bsfchat::client::RoomTimelineCache cache;
        QCOMPARE(cache.generation("!a"), quint64(0));
        cache.adopt("!a", hist::messagePage(3, "$disk", 1000));
        const quint64 g0 = cache.generation("!a");
        QVERIFY(g0 != 0);

        // A replayed event and a page of already-held events change nothing.
        cache.appendLive("!a", hist::message("$disk0", 1000));
        cache.markFresh();
        cache.prependHistory("!a", hist::messagePage(3, "$disk", 1000));
        QCOMPARE(cache.generation("!a"), g0);
        // Unrelated rooms do not touch it.
        cache.appendLive("!b", hist::message("$b", 1));
        QCOMPARE(cache.generation("!a"), g0);

        cache.appendLive("!a", hist::message("$new", 5000));
        const quint64 g1 = cache.generation("!a");
        QVERIFY(g1 != g0);
        cache.prependHistory("!a", hist::messagePage(1, "$older", 10));
        QVERIFY(cache.generation("!a") != g1);

        // Never reused: a room forgotten and re-adopted with the same events
        // must not look like the window that was written before.
        const quint64 before = cache.generation("!a");
        cache.forget("!a");
        QCOMPARE(cache.generation("!a"), quint64(0));
        cache.adopt("!a", hist::messagePage(3, "$disk", 1000));
        QVERIFY(cache.generation("!a") > before);
    }

    void testCachedWindowReplaysAsOneInsertionWithItsRelations()
    {
        // The replay path a room switch takes. Two things matter: the model
        // ends up with the right rows, and it gets there in ONE insertion —
        // MessageView answers every countChanged with a timeline scan, so a
        // per-event replay of a 400-event window would be quadratic at the
        // exact moment the user is waiting to see the channel.
        MessageModel model;
        QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);

        QVector<bsfchat::RoomEvent> window = hist::messagePage(5, "$m", 1000);
        window.append(hist::reaction("$react", "$m1"));
        window.append(hist::edit("$ed", "$m2", 2000, "edited"));
        window.append(makeRedactionEvent("$red", "@alice:server", "$m3"));
        window.append(hist::callMember("@bob:server", 1500));

        model.ingestCachedWindow(window, "@me:server");

        QCOMPARE(inserted.count(), 1);
        // $m3 redacted away, the voice-membership event never a row.
        QCOMPARE(model.rowCount(), 4);
        QCOMPARE(model.ownReactionEventId("$m1", "+1", "@bob:server"), "$react");
        QCOMPARE(model.data(model.index(2), MessageModel::BodyRole).toString(),
                 QString("edited"));
        QCOMPARE(model.data(model.index(0), MessageModel::EventIdRole).toString(),
                 QString("$m0"));
        QCOMPARE(model.data(model.index(3), MessageModel::EventIdRole).toString(),
                 QString("$m4"));
    }

    void testOpenFillPrependsUnderACachedWindow()
    {
        // The switch, end to end: a warm channel paints from cache, and the
        // background fill's first page — older history — lands ABOVE it
        // without disturbing the rows the user is already reading.
        MessageModel model;
        model.ingestCachedWindow(hist::messagePage(4, "$cached", 900000000),
                                 "@me:server");
        QCOMPARE(model.rowCount(), 4);

        QVERIFY(model.beginHistoryFill(hist::Kind::Open,
                                       bsfchat::client::kHistoryFirstPageLimit)
                    .has_value());
        // The page overlaps the cached window (the server returns the newest
        // events, which the cache already had) and carries two older ones.
        QVector<bsfchat::RoomEvent> page = hist::messagePage(2, "$older", 800000000);
        page += hist::messagePage(4, "$cached", 900000000);
        const auto res = model.absorbHistoryPage(QString(), page, "t1", "@me:server");

        // The overlap deduplicated, the older two on top, nothing reordered.
        // And the open stops there: the page overlapped the cached window.
        QCOMPARE(res.outcome, hist::Outcome::Done);
        QCOMPARE(model.rowCount(), 6);
        QCOMPARE(model.data(model.index(0), MessageModel::EventIdRole).toString(),
                 QString("$older0"));
        QCOMPARE(model.data(model.index(2), MessageModel::EventIdRole).toString(),
                 QString("$cached0"));
        QCOMPARE(model.data(model.index(5), MessageModel::EventIdRole).toString(),
                 QString("$cached3"));
        // And the cursor is live, so the user can still scroll back.
        QVERIFY(model.hasMoreHistory());
    }

    void testOpenFillShowsPageOneBeforeTheFillEnds()
    {
        // The whole point of flushing: a room that needs three requests must
        // not be blank for all three. The spinner is bound 1:1 to
        // loadingHistory, so "rows before the fill ends" is literally "the
        // user can read something while it is still spinning".
        MessageModel model;
        QVERIFY(model.beginHistoryFill(hist::Kind::Open,
                                       bsfchat::client::kHistoryFirstPageLimit)
                    .has_value());

        auto r1 = model.absorbHistoryPage(
            QString(), hist::messagePage(8, "$a", 700000000), "t1", "@me:server");
        QCOMPARE(r1.outcome, hist::Outcome::FetchMore);
        // Eight rows, on screen, with two more requests still to come.
        QCOMPARE(model.rowCount(), 8);
        QVERIFY(model.loadingHistory());

        // Page two is OLDER, so its rows land ABOVE the ones already shown.
        auto r2 = model.absorbHistoryPage(
            "t1", hist::messagePage(6, "$b", 600000000), "t2", "@me:server");
        QCOMPARE(r2.outcome, hist::Outcome::FetchMore);
        QCOMPARE(model.rowCount(), 14);
        QCOMPARE(model.data(model.index(0), MessageModel::EventIdRole).toString(),
                 QString("$b0"));
        QCOMPARE(model.data(model.index(13), MessageModel::EventIdRole).toString(),
                 QString("$a7"));
    }

    void testColdOpenPageArrivesAsOneInsertion()
    {
        // A cold open (nothing cached) used to replay its first page through
        // appendEvent, one insertion and one countChanged per row — and
        // MessageView answers every countChanged with a divider scan and a
        // read-marker update. The page must land as one insertion, with its
        // relations still applied in order, and with a reaction that /sync
        // delivered before its target folded in.
        MessageModel model;
        model.appendEvent(hist::reaction("$early", "$m4"), "@me:server");
        QCOMPARE(model.rowCount(), 0);

        QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);
        QSignalSpy counted(&model, &MessageModel::countChanged);
        QVERIFY(model.beginHistoryFill(hist::Kind::Open,
                                       bsfchat::client::kHistoryFirstPageLimit)
                    .has_value());
        QVector<bsfchat::RoomEvent> page = hist::messagePage(40, "$m", 700000000);
        page.append(hist::reaction("$react", "$m1"));
        page.append(hist::edit("$ed", "$m2", 700100000, "edited"));
        page.append(makeRedactionEvent("$red", "@alice:server", "$m3"));
        model.absorbHistoryPage(QString(), page, "t1", "@me:server");

        QCOMPARE(inserted.count(), 1);
        // One for the insertion, one for the redaction taking $m3 out.
        QCOMPARE(counted.count(), 2);
        QCOMPARE(model.rowCount(), 39);
        QCOMPARE(model.ownReactionEventId("$m1", "+1", "@bob:server"), "$react");
        QCOMPARE(model.ownReactionEventId("$m4", "+1", "@bob:server"), "$early");
        QCOMPARE(model.data(model.index(2), MessageModel::BodyRole).toString(),
                 QString("edited"));
        QCOMPARE(model.indexForEventId("$m3"), -1);
    }

    void testOpenFillOverACachedWindowStopsOnOverlap()
    {
        // A cache hit still sends the open fill — for the pagination cursor,
        // not for rows. A first page that overlaps the cached window has
        // proved the window is head-current and handed over the cursor, so
        // there is nothing left for the open to do: no second and third
        // serial round trip that the viewport/gesture fills would cover
        // anyway if the user wants older history.
        MessageModel model;
        model.ingestCachedWindow(hist::messagePage(6, "$cached", 900000000),
                                 "@me:server");
        QVERIFY(model.beginHistoryFill(hist::Kind::Open,
                                       bsfchat::client::kHistoryFirstPageLimit)
                    .has_value());
        QVector<bsfchat::RoomEvent> page = hist::editPage(20, "$board", "$e", 800000000);
        page += hist::messagePage(6, "$cached", 900000000);
        const auto r = model.absorbHistoryPage(QString(), page, "t1", "@me:server");
        QCOMPARE(r.outcome, hist::Outcome::Done);
        QCOMPARE(model.historyFill().pagesThisFill(), 1);
        QCOMPARE(model.rowCount(), 6);
        QVERIFY(!model.loadingHistory());
        QVERIFY(model.hasMoreHistory());
        // The automatic budget is not spent: a viewport that is still not
        // full may top up once, as before.
        QVERIFY(!model.historyAutoFillSpent());
    }

    void testOpenFillAppliesRelationsCarriedByLaterPages()
    {
        // The regression this guards: flushing page by page sends every page
        // after the first through prependEvents, which keeps rows and drops
        // everything else. Without the relation routing in
        // ingestHistoryEvents, the reaction, the edit and the redaction below
        // are silently thrown away and this test fails on all three.
        MessageModel model;
        QVERIFY(model.beginHistoryFill(hist::Kind::Open,
                                       bsfchat::client::kHistoryFirstPageLimit)
                    .has_value());

        // Page 1: enough rows to put the model out of its "empty" branch, but
        // short of the 30-row target so a second page is asked for.
        auto r1 = model.absorbHistoryPage(
            QString(), hist::messagePage(4, "$a", 700000000), "t1", "@me:server");
        QCOMPARE(r1.outcome, hist::Outcome::FetchMore);
        QCOMPARE(model.rowCount(), 4);

        // Page 2: three older messages, plus a reaction on one of them, an
        // edit of another, and a redaction of the third.
        QVector<bsfchat::RoomEvent> page2 = hist::messagePage(3, "$b", 600000000);
        page2.append(hist::reaction("$react", "$b0"));
        page2.append(hist::edit("$ed", "$b1", 650000000, "edited body"));
        page2.append(makeRedactionEvent("$red", "@alice:server", "$b2"));
        auto r2 = model.absorbHistoryPage("t1", page2, "t2", "@me:server");
        QCOMPARE(r2.outcome, hist::Outcome::FetchMore);

        // $b2 was redacted away; $b0 and $b1 remain above page one's four.
        QCOMPARE(model.rowCount(), 6);
        QCOMPARE(model.data(model.index(0), MessageModel::EventIdRole).toString(),
                 QString("$b0"));
        QCOMPARE(model.data(model.index(1), MessageModel::EventIdRole).toString(),
                 QString("$b1"));
        // The reaction folded into its target's chips.
        QCOMPARE(model.ownReactionEventId("$b0", "+1", "@bob:server"), "$react");
        // The edit folded into its target's body.
        QCOMPARE(model.data(model.index(1), MessageModel::BodyRole).toString(),
                 QString("edited body"));
        QCOMPARE(model.data(model.index(1), MessageModel::EditedRole).toBool(), true);
        // And no relation became a row of its own.
        for (int i = 0; i < model.rowCount(); ++i) {
            const QString id =
                model.data(model.index(i), MessageModel::EventIdRole).toString();
            QVERIFY(id != "$react" && id != "$ed" && id != "$red");
        }
    }

    void testScrollBackAppliesRelationsCarriedByTheFetchedPage()
    {
        // The same routing, on the path that had been losing relations since
        // before any of this: a Gesture fill always lands in a populated
        // model, so its page has ALWAYS gone through prependEvents. Scroll
        // far enough back and the reaction chips stopped appearing.
        MessageModel model;
        model.appendEvents(hist::messagePage(3, "$new", 900000000), "@me:server");
        model.setPrevBatchToken("t1");
        QCOMPARE(model.rowCount(), 3);

        auto g = model.beginHistoryFill(hist::Kind::Gesture, 50);
        QVERIFY(g.has_value());
        QCOMPARE(g->from, QString("t1"));

        QVector<bsfchat::RoomEvent> page = hist::messagePage(2, "$old", 500000000);
        page.append(hist::reaction("$react", "$old0"));
        const auto res = model.absorbHistoryPage("t1", page, QString(), "@me:server");
        QCOMPARE(res.outcome, hist::Outcome::Done);

        QCOMPARE(model.rowCount(), 5);
        QCOMPARE(model.ownReactionEventId("$old0", "+1", "@bob:server"), "$react");
    }

    void testOpenFillStopsAtTheOpenPageCapInAChannelWithNoMessages()
    {
        // Production, 2026-09-23: two voice channels of 1300+ events each with
        // ZERO renderable rows in their newest 150. Before kHistoryOpenMaxPages
        // this ran the open to ten pages and the viewport trigger spent ten
        // more — twenty serial round trips to display nothing. It must now
        // stop at three and admit it, so MessageView can show "Nothing recent
        // to show" with a Load-older button instead of a spinner.
        MessageModel model;
        QVERIFY(model.beginHistoryFill(hist::Kind::Open,
                                       bsfchat::client::kHistoryFirstPageLimit)
                    .has_value());

        QString from;
        int requests = 0;
        for (int page = 0; page < 12; ++page) {
            QVector<bsfchat::RoomEvent> voiceChurn;
            for (int i = 0; i < 40; ++i)
                voiceChurn.append(hist::callMember(
                    "@u" + std::to_string(page) + "_" + std::to_string(i), 1000 + i));
            ++requests;
            const QString next = QStringLiteral("t%1").arg(page + 1);
            const auto res = model.absorbHistoryPage(from, voiceChurn, next, "@me:server");
            if (res.outcome != hist::Outcome::FetchMore) break;
            from = res.next.from;
        }

        QCOMPARE(requests, bsfchat::client::kHistoryOpenMaxPages);
        QCOMPARE(model.historyFill().pagesThisFill(),
                 bsfchat::client::kHistoryOpenMaxPages);
        QCOMPARE(model.historyFill().lastStop(), hist::Stop::PageCap);
        QCOMPARE(model.rowCount(), 0);
        QVERIFY(!model.loadingHistory());
        // There IS more history — the empty state must say "nothing recent",
        // not "no messages ever" (see qml/js/TimelineOverlay.js).
        QVERIFY(model.hasMoreHistory());
        // What the client must NOT do is keep asking: one viewport top-up is
        // all the per-visit budget leaves after a three-page open, and then
        // the decision is the user's. testRoomOfOnlyEditsStopsAtPageCaps
        // walks that budget to its end.
        QVERIFY(model.beginHistoryFill(hist::Kind::Viewport,
                                       bsfchat::client::kHistoryFollowPageLimit)
                    .has_value());
        model.absorbHistoryPage("t3", {}, "t4", "@me:server");
        QVERIFY(model.historyAutoFillSpent());
    }

    void testOpenFillPaginatesPastAPageOfEdits()
    {
        MessageModel model;
        auto first = model.beginHistoryFill(hist::Kind::Open,
                                            bsfchat::client::kHistoryFirstPageLimit);
        QVERIFY(first.has_value());
        QCOMPARE(first->from, QString());
        QCOMPARE(first->limit, 50);
        QVERIFY(model.loadingHistory());

        // Page 1 (newest): 20 edits of a board whose original is not loaded.
        // Before the fix this WAS the room: zero rows, and no way to ask for
        // more. Now it is just a page that added nothing.
        auto r1 = model.absorbHistoryPage(
            QString(), hist::editPage(20, "$board", "$e", 900000000), "t1", "@me:server");
        QCOMPARE(r1.outcome, hist::Outcome::FetchMore);
        QCOMPARE(r1.next.from, QString("t1"));
        QCOMPARE(r1.next.limit, bsfchat::client::kHistoryFollowPageLimit);
        QVERIFY(model.loadingHistory());
        // An open fill puts each page in as it lands, so that a room needing
        // three requests still shows its first rows after one. This page was
        // all edits of an unloaded board, so it has no rows to show — but the
        // model is no longer holding anything back.
        QCOMPARE(model.rowCount(), 0);

        // Page 2: more edits and 12 real messages — still short of 30.
        auto page2 = hist::editPage(40, "$board", "$f", 800000000);
        page2 += hist::messagePage(12, "$a", 700000000);
        auto r2 = model.absorbHistoryPage("t1", page2, "t2", "@me:server");
        QCOMPARE(r2.outcome, hist::Outcome::FetchMore);
        QCOMPARE(r2.next.from, QString("t2"));

        // Page 3: 20 more real messages — 32 visible, target met.
        auto r3 = model.absorbHistoryPage(
            "t2", hist::messagePage(20, "$b", 600000000), "t3", "@me:server");
        QCOMPARE(r3.outcome, hist::Outcome::Done);
        QCOMPARE(model.historyFill().pagesThisFill(), 3);
        QCOMPARE(model.historyFill().lastStop(), hist::Stop::Filled);
        QCOMPARE(model.rowCount(), 32);
        QVERIFY(!model.loadingHistory());
        // More history remains; the token is the last page's.
        QVERIFY(model.hasMoreHistory());
        QCOMPARE(model.prevBatchToken(), QString("t3"));
        // Chronological: the oldest page is on top.
        QCOMPARE(model.data(model.index(0), MessageModel::EventIdRole).toString(),
                 QString("$b0"));
        QCOMPARE(model.data(model.index(31), MessageModel::EventIdRole).toString(),
                 QString("$a11"));
        // No edit became a row, and the board's 60 edits collapsed to one
        // pending entry — the newest — waiting for the original.
        QCOMPARE(model.indexForEventId("$e0"), -1);
        QCOMPARE(model.pendingEditCount(), 1);
    }

    void testNormalRoomStillCostsOneRequest()
    {
        // A channel of ordinary messages: the first page fills the target and
        // nothing further is asked for.
        MessageModel model;
        QVERIFY(model.beginHistoryFill(hist::Kind::Open, 50).has_value());
        auto r = model.absorbHistoryPage(
            QString(), hist::messagePage(50, "$m", 1000), "t1", "@me:server");
        QCOMPARE(r.outcome, hist::Outcome::Done);
        QCOMPARE(model.historyFill().pagesThisFill(), 1);
        QCOMPARE(model.rowCount(), 50);
    }

    void testRoomOfOnlyEditsStopsAtPageCaps()
    {
        MessageModel model;
        QSignalSpy spent(&model, &MessageModel::historyAutoFillSpentChanged);
        auto req = model.beginHistoryFill(hist::Kind::Open, 50);
        QVERIFY(req.has_value());
        int requests = 1;
        int page = 0;
        auto feed = [&](const QString& from) {
            const QString end = QStringLiteral("t%1").arg(++page);
            return model.absorbHistoryPage(
                from, hist::editPage(100, "$board", "$p" + std::to_string(page) + "_",
                                     int64_t(page) * 100000000),
                end, "@me:server");
        };
        auto r = feed(req->from);
        while (r.outcome == hist::Outcome::FetchMore) {
            ++requests;
            r = feed(r.next.from);
        }
        // One open: exactly kHistoryOpenMaxPages requests, then it stops with
        // nothing to show rather than crawling the whole room. An open is
        // capped far below a gesture's fill because it is on the critical
        // path of a tap — see kHistoryOpenMaxPages for the production rooms
        // that forced the number down from ten.
        QCOMPARE(r.outcome, hist::Outcome::Done);
        QCOMPARE(requests, bsfchat::client::kHistoryOpenMaxPages);
        QCOMPARE(model.historyFill().lastStop(), hist::Stop::PageCap);
        QCOMPARE(model.rowCount(), 0);
        QVERIFY(model.hasMoreHistory());
        QVERIFY(!model.loadingHistory());
        QVERIFY(!model.historyAutoFillSpent());

        // The view is not scrollable (no rows), so MessageView asks again —
        // and keeps asking until the per-visit automatic budget is spent.
        int viewportRequests = 0;
        while (auto vr = model.beginHistoryFill(hist::Kind::Viewport,
                                                bsfchat::client::kHistoryFollowPageLimit)) {
            ++viewportRequests;
            auto rr = feed(vr->from);
            while (rr.outcome == hist::Outcome::FetchMore) {
                ++viewportRequests;
                rr = feed(rr.next.from);
            }
            QVERIFY2(viewportRequests <= bsfchat::client::kHistoryMaxAutoPagesPerOpen,
                     "the viewport trigger must not loop");
        }
        QCOMPARE(requests + viewportRequests,
                 bsfchat::client::kHistoryMaxAutoPagesPerOpen);
        QVERIFY(model.historyAutoFillSpent());
        QCOMPARE(spent.count(), 1);
        // Spent means the client stops asking on its own...
        QVERIFY(!model.beginHistoryFill(hist::Kind::Viewport, 100).has_value());
        QVERIFY(!model.beginHistoryFill(hist::Kind::Open, 50).has_value());
        // ...but the user still can (the "Load older messages" button), and
        // a user fill is capped per fill.
        auto g = model.beginHistoryFill(hist::Kind::Gesture, 50);
        QVERIFY(g.has_value());
        int gestureRequests = 1;
        auto gr = feed(g->from);
        while (gr.outcome == hist::Outcome::FetchMore) {
            ++gestureRequests;
            gr = feed(gr.next.from);
        }
        QCOMPARE(gestureRequests, bsfchat::client::kHistoryMaxPagesPerFill);
        QCOMPARE(model.historyFill().autoPagesThisOpen(),
                 bsfchat::client::kHistoryMaxAutoPagesPerOpen);

        // A room switch refills the budget.
        model.clear();
        QVERIFY(!model.historyAutoFillSpent());
        QCOMPARE(spent.count(), 2);
        QVERIFY(model.beginHistoryFill(hist::Kind::Open, 50).has_value());
    }

    void testFillStopsAtStartOfRoom()
    {
        MessageModel model;
        QVERIFY(model.beginHistoryFill(hist::Kind::Open, 50).has_value());
        auto page = hist::messagePage(3, "$m", 1000);
        page += hist::editPage(5, "$m0", "$e", 5000);
        page.append(hist::reaction("$r", "$m1"));
        // No end token: this is the whole room.
        auto r = model.absorbHistoryPage(QString(), page, QString(), "@me:server");
        QCOMPARE(r.outcome, hist::Outcome::Done);
        QCOMPARE(model.historyFill().lastStop(), hist::Stop::StartOfRoom);
        QCOMPARE(model.rowCount(), 3);
        QVERIFY(!model.hasMoreHistory());
        // Nothing left to ask for, whoever asks: this is what stops a short
        // room's non-scrollable view re-triggering after every settle.
        QVERIFY(!model.beginHistoryFill(hist::Kind::Viewport, 100).has_value());
        QVERIFY(!model.beginHistoryFill(hist::Kind::Gesture, 50).has_value());
        QVERIFY(!model.loadingHistory());
    }

    void testGestureFillCountsNewRowsAndIsNotBudgeted()
    {
        MessageModel model;
        QVERIFY(model.beginHistoryFill(hist::Kind::Open, 50).has_value());
        model.absorbHistoryPage(QString(), hist::messagePage(30, "$new", 900000),
                                "t1", "@me:server");
        QCOMPARE(model.rowCount(), 30);
        const int autoPages = model.historyFill().autoPagesThisOpen();

        auto g = model.beginHistoryFill(hist::Kind::Gesture, 50);
        QVERIFY(g.has_value());
        QCOMPARE(g->from, QString("t1"));
        QCOMPARE(g->limit, 50);
        // A page holding an ALREADY-loaded message, a duplicate within the
        // page and 100 edits adds one row, not 103.
        auto page = hist::editPage(100, "$board", "$e", 500000);
        page.append(hist::message("$new0", 900000));
        page.append(hist::message("$old0", 400000));
        page.append(hist::message("$old0", 400000));
        auto r1 = model.absorbHistoryPage("t1", page, "t2", "@me:server");
        QCOMPARE(r1.outcome, hist::Outcome::FetchMore);
        // 19 more makes 20 new rows: the scroll-up target.
        auto r2 = model.absorbHistoryPage(
            "t2", hist::messagePage(19, "$older", 100000), "t3", "@me:server");
        QCOMPARE(r2.outcome, hist::Outcome::Done);
        QCOMPARE(model.rowCount(), 50);
        QCOMPARE(model.historyFill().autoPagesThisOpen(), autoPages);
    }

    void testStaleOrForeignPageIsIgnored()
    {
        MessageModel model;
        // No fill running: a page is not ours.
        QCOMPARE(model.absorbHistoryPage(QString(), hist::messagePage(3, "$m", 1),
                                         "t1", "@me:server").outcome,
                 hist::Outcome::Ignored);
        QCOMPARE(model.rowCount(), 0);

        QVERIFY(model.beginHistoryFill(hist::Kind::Open, 50).has_value());
        // A second fill cannot start over a running one.
        QVERIFY(!model.beginHistoryFill(hist::Kind::Open, 50).has_value());
        QVERIFY(!model.beginHistoryFill(hist::Kind::Gesture, 50).has_value());
        auto r1 = model.absorbHistoryPage(
            QString(), hist::editPage(10, "$board", "$e", 1000), "t1", "@me:server");
        QCOMPARE(r1.outcome, hist::Outcome::FetchMore);
        // A late duplicate of the FIRST page (room re-opened before its first
        // answer landed) no longer matches and must not count as page two.
        QCOMPARE(model.absorbHistoryPage(QString(), hist::messagePage(40, "$x", 1),
                                         "t9", "@me:server").outcome,
                 hist::Outcome::Ignored);
        QCOMPARE(model.historyFill().pagesThisFill(), 1);
        QCOMPARE(model.prevBatchToken(), QString("t1"));
    }

    void testFailedPageKeepsWhatArrivedAndEndsTheFill()
    {
        MessageModel model;
        QVERIFY(model.beginHistoryFill(hist::Kind::Open, 50).has_value());
        auto page = hist::editPage(30, "$board", "$e", 900000);
        page += hist::messagePage(2, "$m", 800000);
        QCOMPARE(model.absorbHistoryPage(QString(), page, "t1", "@me:server").outcome,
                 hist::Outcome::FetchMore);
        // Some other request's failure is not this fill's.
        QVERIFY(!model.failHistoryFill("t7", "@me:server"));
        QVERIFY(model.loadingHistory());
        QVERIFY(model.failHistoryFill("t1", "@me:server"));
        QCOMPARE(model.historyFill().lastStop(), hist::Stop::Failed);
        QCOMPARE(model.rowCount(), 2);
        // Not stuck "loading": the next scroll-to-top is not refused.
        QVERIFY(!model.loadingHistory());
        QVERIFY(!model.failHistoryFill("t1", "@me:server"));
        QVERIFY(model.beginHistoryFill(hist::Kind::Gesture, 50).has_value());
    }

    // --- Edits whose original is not loaded -------------------------------

    void testEditBeforeOriginalAppliesWhenOriginalArrives()
    {
        // The board's original is far back; its edits keep arriving over
        // /sync. They used to be dropped, on the promise that the original
        // would come back already carrying them — which fails whenever an
        // edit lands after the server built the page holding the original.
        MessageModel model;
        model.appendEvent(hist::message("$live", 9000000), "@me:server");
        model.appendEvent(hist::edit("$e2", "$board", 6000, "v3"), "@me:server");
        model.appendEvent(hist::edit("$e1", "$board", 5000, "v2"), "@me:server");
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.pendingEditCount(), 1);

        // Backfill reaches the original, un-reconciled (built before $e1/$e2).
        model.prependEvents({hist::message("$board", 1000, "v1")}, "@me:server");
        const int row = model.indexForEventId("$board");
        QCOMPARE(row, 0);
        // The NEWEST edit won, although it arrived first.
        QCOMPARE(model.data(model.index(row), MessageModel::BodyRole).toString(),
                 QString("v3"));
        QCOMPARE(model.data(model.index(row), MessageModel::EditedRole).toBool(), true);
        QCOMPARE(model.pendingEditCount(), 0);
        const auto history = model.editHistory("$board");
        QCOMPARE(history.size(), 2);
        QCOMPARE(history.at(0).toMap().value("body").toString(), QString("v1"));
        QCOMPARE(history.at(1).toMap().value("body").toString(), QString("v3"));
    }

    void testPendingEditLosesToANewerReconciledOriginal()
    {
        // The usual case: the page carrying the original was built after the
        // stashed edit, so the original already shows something newer.
        MessageModel model;
        model.appendEvent(hist::message("$live", 9000000), "@me:server");
        model.appendEvent(hist::edit("$e1", "$board", 5000, "v2"), "@me:server");
        model.prependEvents({makeReconciledEvent("$board", "@bot:server", "v3", "v1",
                                                 "$e2", 1000, 6000)},
                            "@me:server");
        const int row = model.indexForEventId("$board");
        QCOMPARE(model.data(model.index(row), MessageModel::BodyRole).toString(),
                 QString("v3"));
        QCOMPARE(model.pendingEditCount(), 0);
    }

    void testLateOriginalReceivesLatestEditThroughAFill()
    {
        // End to end: the newest page is the board's edits, the original is
        // two pages back and comes back reconciled with the edit that was
        // current when ITS page was built — then a newer edit that arrived
        // over /sync while the fill ran is what ends up on screen.
        MessageModel model;
        QVERIFY(model.beginHistoryFill(hist::Kind::Open, 50).has_value());
        auto r1 = model.absorbHistoryPage(
            QString(), hist::editPage(50, "$board", "$e", 5000000), "t1", "@me:server");
        QCOMPARE(r1.outcome, hist::Outcome::FetchMore);
        // Live, mid-fill: the bot edits the board again.
        model.appendEvent(hist::edit("$live-edit", "$board", 99000000, "latest"),
                          "@me:server");
        auto page2 = hist::messagePage(29, "$m", 2000);
        page2.prepend(makeReconciledEvent("$board", "@bot:server", "board v49",
                                          "board v0", "$e49", 1000, 5000000 + 49 * 132000));
        auto r2 = model.absorbHistoryPage("t1", page2, "t2", "@me:server");
        QCOMPARE(r2.outcome, hist::Outcome::Done);
        const int row = model.indexForEventId("$board");
        QVERIFY(row >= 0);
        QCOMPARE(model.data(model.index(row), MessageModel::BodyRole).toString(),
                 QString("latest"));
        QCOMPARE(model.rowCount(), 30);
    }

    void testOlderEditNeverOverwritesTheReconciledBody()
    {
        // A window replayed oldest-first through appendEvent (a room open
        // whose first page holds both the original and its edits): the
        // original arrives carrying edit 3's text, then edits 1..3 follow.
        // Edit 1 overwrote the body, edit 2 followed, edit 3 was skipped as
        // "already applied" — so the message showed edit 2, forever.
        MessageModel model;
        model.appendEvent(makeReconciledEvent("$msg", "@alice:server", "v4", "v1",
                                              "$e3", 1000, 7000),
                          "@me:server");
        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        model.appendEvent(hist::edit("$e1", "$msg", 5000, "v2"), "@me:server");
        model.appendEvent(hist::edit("$e2", "$msg", 6000, "v3"), "@me:server");
        model.appendEvent(hist::edit("$e3", "$msg", 7000, "v4"), "@me:server");

        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.data(model.index(0), MessageModel::BodyRole).toString(),
                 QString("v4"));
        // Nothing the user can see changed, so nothing repainted.
        QCOMPARE(spy.count(), 0);
        // And the superseded versions slot into history in order.
        const auto history = model.editHistory("$msg");
        QCOMPARE(history.size(), 4);
        QCOMPARE(history.at(0).toMap().value("body").toString(), QString("v1"));
        QCOMPARE(history.at(1).toMap().value("body").toString(), QString("v2"));
        QCOMPARE(history.at(2).toMap().value("body").toString(), QString("v3"));
        QCOMPARE(history.at(3).toMap().value("body").toString(), QString("v4"));
        QCOMPARE(history.at(3).toMap().value("isCurrent").toBool(), true);

        // A genuinely newer edit still lands.
        model.appendEvent(hist::edit("$e4", "$msg", 8000, "v5"), "@me:server");
        QCOMPARE(model.data(model.index(0), MessageModel::BodyRole).toString(),
                 QString("v5"));
    }

    void testPendingEditsAreBounded()
    {
        MessageModel model;
        for (int i = 0; i < 1000; ++i)
            model.appendEvent(hist::edit("$e" + std::to_string(i),
                                         "$t" + std::to_string(i), 1000 + i, "x"),
                              "@me:server");
        QVERIFY(model.pendingEditCount() <= 256);
        QVERIFY(model.pendingEditCount() > 0);
        model.clear();
        QCOMPARE(model.pendingEditCount(), 0);
    }

    void testMalformedEditIsNotARow()
    {
        // An m.replace naming no target: prependEvents always dropped it, but
        // appendEvent turned it into a "* text" row — and rendersAsRow has to
        // be right for both paths or the visible count lies.
        MessageModel model;
        auto e = hist::edit("$bad", "", 1000, "x");
        model.appendEvent(e, "@me:server");
        QCOMPARE(model.rowCount(), 0);
        QVERIFY(!MessageModel::rendersAsRow(e));
    }

    // --- @mentions --------------------------------------------------------

    void testMentionTokenMatchesComposerForm()
    {
        // MessageInput.qml's _insertMention strips whitespace so the token is
        // a single word. Renderer and composer must agree or nothing matches.
        QCOMPARE(bsfchat::client::mentionToken("Josh Smith"), "@JoshSmith");
        QCOMPARE(bsfchat::client::mentionToken("Josh"), "@Josh");
    }

    void testMentionParsedAndRendered()
    {
        MessageModel model;
        QMap<QString, QString> cache;
        cache["@josh:server"] = "Josh Smith";
        cache["@carol:server"] = "Carol";
        model.setDisplayNameCache(&cache);

        model.appendEvent(makeMentionEvent("$m1", "@alice:server",
                                           "hey @JoshSmith and @Carol look",
                                           {"@josh:server", "@carol:server"}),
                          "@josh:server");

        auto idx = model.index(0);
        QCOMPARE(model.data(idx, MessageModel::MentionsMeRole).toBool(), true);
        QCOMPARE(model.data(idx, MessageModel::MentionsRoomRole).toBool(), false);

        const QString html = model.data(idx, MessageModel::FormattedBodyRole).toString();
        // Both mentions become profile links...
        QVERIFY(html.contains("bsfchat://user/%40josh%3Aserver"));
        QVERIFY(html.contains("bsfchat://user/%40carol%3Aserver"));
        QVERIFY(html.contains(">@JoshSmith</a>"));
        QVERIFY(html.contains(">@Carol</a>"));
        // ...and the local user's own mention is styled differently from
        // everybody else's, which is the whole point of the highlight.
        const int selfAt = html.indexOf("%40josh%3Aserver");
        const int otherAt = html.indexOf("%40carol%3Aserver");
        QVERIFY(selfAt >= 0 && otherAt >= 0);
        QVERIFY(html.mid(selfAt, otherAt - selfAt) != html.mid(otherAt));
        QVERIFY(html.contains("#ffd166")); // self
        QVERIFY(html.contains("#7aa2ff")); // other
        // Plain text around the mentions survives.
        QVERIFY(html.contains("hey "));
        QVERIFY(html.contains(" look"));
    }

    void testMentionOfSomeoneElseIsNotMineButStillRenders()
    {
        MessageModel model;
        QMap<QString, QString> cache;
        cache["@carol:server"] = "Carol";
        model.setDisplayNameCache(&cache);
        model.appendEvent(makeMentionEvent("$m1", "@alice:server", "ping @Carol",
                                           {"@carol:server"}),
                          "@josh:server");

        auto idx = model.index(0);
        QCOMPARE(model.data(idx, MessageModel::MentionsMeRole).toBool(), false);
        const QString html = model.data(idx, MessageModel::FormattedBodyRole).toString();
        QVERIFY(html.contains(">@Carol</a>"));
        QVERIFY(!html.contains("#ffd166")); // never the self style
    }

    void testRoomMentionRendersDistinctly()
    {
        MessageModel model;
        model.appendEvent(makeMentionEvent("$m1", "@alice:server",
                                           "@room server restart in 5", {}, true),
                          "@josh:server");

        auto idx = model.index(0);
        QCOMPARE(model.data(idx, MessageModel::MentionsRoomRole).toBool(), true);
        const QString html = model.data(idx, MessageModel::FormattedBodyRole).toString();
        QVERIFY(html.contains("#ff9f6e"));
        QVERIFY(html.contains(">@room</span>"));
        // @room is not a person: it must not become a profile link.
        QVERIFY(!html.contains("bsfchat://user/"));
    }

    void testMentionRenderingEscapesHostileDisplayName()
    {
        // A display name is set by its owner. It reaches the RichText engine,
        // so if the renderer interpolated it raw this would be stored XSS
        // against every reader of the channel.
        MessageModel model;
        QMap<QString, QString> cache;
        cache["@evil:server"] = "<img src=x onerror=alert(1)>";
        cache["@evil2:server"] = "Bob\" onmouseover=\"steal()";
        model.setDisplayNameCache(&cache);

        // The composer strips whitespace, so these are the tokens that would
        // actually appear in a body naming those users.
        const QString t1 = bsfchat::client::mentionToken("<img src=x onerror=alert(1)>");
        const QString t2 = bsfchat::client::mentionToken("Bob\" onmouseover=\"steal()");
        model.appendEvent(makeMentionEvent(
            "$m1", "@alice:server",
            ("look " + t1 + " " + t2).toStdString(),
            {"@evil:server", "@evil2:server"}),
            "@josh:server");

        const QString html = model.data(model.index(0),
                                        MessageModel::FormattedBodyRole).toString();
        // No tag from the display name survives as markup — the payload is
        // present, but only as escaped text.
        QVERIFY(!html.contains("<img"));
        QVERIFY(html.contains("&lt;img"));
        // ...and the quote in the second name can't break out of an
        // attribute, so no event handler is ever parsed.
        QVERIFY(!html.contains("onmouseover=\""));
        QVERIFY(html.contains("&quot;"));
        QCOMPARE(html.count("<a href=\""), html.count("</a>"));

        // The strong form of the claim: strip the markup this renderer is
        // allowed to emit, and NOTHING that looks like a tag may remain. Any
        // future change that lets a display name reach markup fails here even
        // if it uses a payload this test never thought of.
        QString residue = html;
        residue.remove(QRegularExpression(
            "<a href=\"bsfchat://user/[^\"]*\" style=\"[^\"]*\">"));
        residue.remove(QRegularExpression("<span style=\"[^\"]*\">"));
        residue.remove("</a>");
        residue.remove("</span>");
        residue.remove("<br>");
        QVERIFY2(!residue.contains(QLatin1Char('<')),
                 qPrintable("unexpected markup survived: " + residue));
    }

    void testSenderSuppliedMentionAnchorCannotImpersonate()
    {
        // formatted_body is attacker-controlled. A sender can anchor
        // bsfchat://user/<victim> and label it with somebody else's name, or
        // hand-roll attributes. The renderer re-emits the anchor from the
        // locally-known identity instead of trusting either.
        QVector<bsfchat::client::MentionTarget> targets{
            {"@carol:server", "Carol", false}
        };
        const QString hostile =
            "<a href=\"bsfchat://user/%40carol%3Aserver\" "
            "onclick=\"evil()\" style=\"color:red\">@Administrator</a>";
        const QString out = bsfchat::client::renderMentions(hostile, targets, false);

        QVERIFY(!out.contains("onclick"));
        QVERIFY(!out.contains("@Administrator"));
        QVERIFY(out.contains(">@Carol</a>"));
        QVERIFY(out.contains("bsfchat://user/%40carol%3Aserver"));
        // And no nesting: exactly one anchor came out.
        QCOMPARE(out.count("<a "), 1);
    }

    void testMentionRenderingLeavesCodeSpansAndAnchorsAlone()
    {
        QVector<bsfchat::client::MentionTarget> targets{
            {"@carol:server", "Carol", false}
        };
        // Inside <code> a mention is being quoted, not addressed.
        const QString code = "<code>@Carol</code> and @Carol";
        const QString out = bsfchat::client::renderMentions(code, targets, false);
        QCOMPARE(out.count("<a "), 1);
        QVERIFY(out.contains("<code>@Carol</code>"));

        // A token inside a longer word is not a mention.
        const QString email = "mail me at josh@Carol.example";
        QCOMPARE(bsfchat::client::renderMentions(email, targets, false), email);

        // ...nor is a prefix of a longer name.
        QVector<bsfchat::client::MentionTarget> two{
            {"@c:server", "Carol", false}, {"@c2:server", "CarolAnne", false}
        };
        const QString both = bsfchat::client::renderMentions("@CarolAnne", two, false);
        QVERIFY(both.contains(">@CarolAnne</a>"));
        QCOMPARE(both.count("<a "), 1);
    }

    void testRoleMentionRendersAsAPillAndSelfStyleWhenHeld()
    {
        QVector<bsfchat::client::MentionTarget> none;
        QVector<bsfchat::client::RoleMentionTarget> roles{
            {"mod", "Moderator", "#ff0000", /*includesMe=*/false}
        };
        const QString out =
            bsfchat::client::renderMentions("hey @Moderator", none, false, roles);
        // A span, not an anchor — a role has no profile to open.
        QVERIFY(out.contains("<span"));
        QCOMPARE(out.count("<a "), 0);
        QVERIFY(out.contains(">@Moderator</span>"));
        QVERIFY(out.contains("color:#ff0000"));

        // A role the reader holds takes the self-mention treatment, because
        // they were notified.
        roles[0].includesMe = true;
        const QString mine =
            bsfchat::client::renderMentions("hey @Moderator", none, false, roles);
        QVERIFY(mine.contains("#ffd166"));   // kSelfMentionStyle foreground
        QVERIFY(!mine.contains("color:#ff0000"));
    }

    void testANonMentionableRoleIsLeftAsPlainText()
    {
        // The resolver drops roles that did not notify, so the renderer simply
        // never hears about them. The token must SURVIVE as text — not be
        // stripped, not become an empty span. The sender typed those
        // characters; what they must not get is a pill implying a ping.
        QVector<bsfchat::client::MentionTarget> none;
        const QString body = "hey @Moderator";
        QCOMPARE(bsfchat::client::renderMentions(body, none, false, {}), body);
    }

    void testRoleNameAndColourCannotInjectMarkupOrCss()
    {
        // A role name takes MANAGE_ROLES to set, but that is a delegated
        // permission, not a trusted one — it gets the same treatment a display
        // name gets.
        QVector<bsfchat::client::MentionTarget> none;
        QVector<bsfchat::client::RoleMentionTarget> hostile{
            {"x", "<img src=x onerror=alert(1)>", "red; background:url(//evil)", false}
        };
        const QString out = bsfchat::client::renderMentions(
            QStringLiteral("@<img src=x onerror=alert(1)>").toHtmlEscaped(),
            none, false, hostile);

        // The payload is present as escaped TEXT — that is the point, it is
        // what the sender wrote — so asserting on the substring "onerror"
        // proves nothing. The property is that nothing became MARKUP: strip the
        // tags this renderer is allowed to emit and no '<' may remain. Same
        // shape of assertion as the display-name test above, and it catches
        // payloads this test never thought of.
        QVERIFY(out.contains("&lt;img"));
        QString residue = out;
        residue.remove(QRegularExpression("<span style=\"[^\"]*\">"));
        residue.remove("</span>");
        QVERIFY2(!residue.contains(QLatin1Char('<')),
                 qPrintable("unexpected markup survived: " + residue));

        // The colour is not a #RRGGBB literal, so it is discarded outright
        // rather than escaped into a style attribute — no CSS a role owner
        // chose reaches the document at all.
        QVERIFY(!out.contains("evil"));
        QVERIFY(!out.contains("background:url"));
    }

    void testARoleWinsATokenCollisionAgainstASelfChosenDisplayName()
    {
        // A user can rename themselves "Moderator"; naming a role takes
        // MANAGE_ROLES. If both are named in one message the token must resolve
        // to the role, or anyone can shadow a role pill by renaming themselves.
        QVector<bsfchat::client::MentionTarget> users{
            {"@mallory:server", "Moderator", false}
        };
        QVector<bsfchat::client::RoleMentionTarget> roles{
            {"mod", "Moderator", "", false}
        };
        const QString out =
            bsfchat::client::renderMentions("@Moderator", users, false, roles);
        QCOMPARE(out.count("<a "), 0);
        QVERIFY(out.contains("<span"));
    }

    void testRoleMentionsAreSkippedInsideCodeSpans()
    {
        QVector<bsfchat::client::MentionTarget> none;
        QVector<bsfchat::client::RoleMentionTarget> roles{
            {"mod", "Moderator", "", false}
        };
        const QString out = bsfchat::client::renderMentions(
            "<code>@Moderator</code> and @Moderator", none, false, roles);
        QCOMPARE(out.count("<span"), 1);
        QVERIFY(out.contains("<code>@Moderator</code>"));
    }

    void testMentionMarkupSurvivesAnEditWithoutWideningRepaint()
    {
        // Editing a message rebuilds its body, which throws away the baked
        // anchors — they have to be re-applied, and doing so must not turn a
        // one-row repaint into a model-wide one.
        MessageModel model;
        QMap<QString, QString> cache;
        cache["@josh:server"] = "Josh";
        model.setDisplayNameCache(&cache);
        for (int i = 0; i < 6; ++i) {
            model.appendEvent(makeMessageEvent("$ev" + std::to_string(i),
                                               "@alice:server", "m", 1000 + i * 1000),
                              "@josh:server");
        }

        QSignalSpy insertSpy(&model, &QAbstractItemModel::dataChanged);
        model.appendEvent(makeMentionEvent("$m1", "@alice:server", "yo @Josh",
                                           {"@josh:server"}, false, 9000),
                          "@josh:server");
        // Ingesting a mention is a plain insert: it must not repaint any
        // existing row.
        QCOMPARE(rowsTouched(insertSpy), 0);
        QCOMPARE(model.data(model.index(6), MessageModel::MentionsMeRole).toBool(), true);

        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        model.appendEvent(makeEditEvent("$edit", "@alice:server", "$m1",
                                        "yo @Josh again"),
                          "@josh:server");

        QCOMPARE(rowsTouched(spy), 1);
        QCOMPARE(spy.at(0).at(0).value<QModelIndex>().row(), 6);
        const QString html = model.data(model.index(6),
                                        MessageModel::FormattedBodyRole).toString();
        QVERIFY(html.contains(">@Josh</a>"));
        QVERIFY(html.contains("again"));
    }

    // ---- Edit-added mentions -------------------------------------------
    //
    // The server records NO mention row and fires NO push for an m.replace
    // (server/src/api/EventHandler.cpp, at the record_mentions call): a
    // replacement lands past everybody's read marker, so honouring its mentions
    // would let anyone edit a long-since-read message into a ping. Correct — but
    // it splits "what the message says" from "what was notified", and the client
    // renders the highlight. Editing "hi" into "hi @Josh" used to show Josh a
    // pill for a notification that was never sent, and only after a reload,
    // because the server folds the edit's content in as the event's content.
    //
    // These four pin the rule: the highlight comes from the mention set the
    // ORIGINAL SEND carried, which unsigned.bsfchat.original_content preserves.

    void testEditAddedMentionRendersNoHighlight()
    {
        MessageModel model;
        QMap<QString, QString> cache;
        cache["@josh:server"] = "Josh";
        model.setDisplayNameCache(&cache);
        for (int i = 0; i < 4; ++i) {
            model.appendEvent(makeMessageEvent("$ev" + std::to_string(i),
                                               "@alice:server", "m", 1000 + i * 1000),
                              "@josh:server");
        }

        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        // Sent as "hi", mentioning nobody; edited into "hi @Josh".
        model.appendEvent(makeReconciledMentionEvent("$m1", "@alice:server",
                                                     "hi @Josh", {"@josh:server"},
                                                     "hi", {}),
                          "@josh:server");

        auto idx = model.index(4);
        // The message still shows its post-edit text — this is about the
        // highlight, not about hiding the edit.
        QCOMPARE(model.data(idx, MessageModel::BodyRole).toString(),
                 QStringLiteral("hi @Josh"));
        QCOMPARE(model.data(idx, MessageModel::MentionsMeRole).toBool(), false);
        QVERIFY2(!model.data(idx, MessageModel::FormattedBodyRole)
                      .toString().contains("bsfchat://user/"),
                 "an edit-added mention rendered a pill for a notification the "
                 "server deliberately never sent");
        // Ingest is still a plain insert: no existing row repainted.
        QCOMPARE(rowsTouched(spy), 0);
    }

    void testMentionFromTheOriginalSendSurvivesAnEdit()
    {
        // The other direction, and the reason this cannot be fixed by simply
        // dropping mentions on edited events: a real ping that the sender later
        // fixed a typo in must keep its highlight.
        MessageModel model;
        QMap<QString, QString> cache;
        cache["@josh:server"] = "Josh";
        model.setDisplayNameCache(&cache);
        model.appendEvent(makeReconciledMentionEvent("$m1", "@alice:server",
                                                     "hey @Josh again", {"@josh:server"},
                                                     "hey @Josh", {"@josh:server"}),
                          "@josh:server");

        auto idx = model.index(0);
        QCOMPARE(model.data(idx, MessageModel::MentionsMeRole).toBool(), true);
        QVERIFY(model.data(idx, MessageModel::FormattedBodyRole)
                     .toString().contains(">@Josh</a>"));
    }

    void testEditThatDropsAMentionKeepsTheHighlight()
    {
        // The notification already happened and the server does not retract it
        // — record_mentions is skipped for the replacement, so the original's
        // mention row stays. Removing the pill here would show LESS than what
        // was notified, which is the same class of lie in the other direction.
        MessageModel model;
        QMap<QString, QString> cache;
        cache["@josh:server"] = "Josh";
        model.setDisplayNameCache(&cache);
        model.appendEvent(makeReconciledMentionEvent("$m1", "@alice:server",
                                                     "@Josh never mind", {},
                                                     "@Josh look at this",
                                                     {"@josh:server"}),
                          "@josh:server");

        QCOMPARE(model.data(model.index(0), MessageModel::MentionsMeRole).toBool(), true);
    }

    void testAnUneditedMessageStillUsesItsOwnMentions()
    {
        // The redirect keys off the m.replace RELATION, not off the mere
        // presence of original_content. Without that, an event carrying
        // original_content for any other reason would silently have its
        // mentions read from the wrong place — and every ordinary mention in
        // the room would stop highlighting.
        MessageModel model;
        QMap<QString, QString> cache;
        cache["@josh:server"] = "Josh";
        model.setDisplayNameCache(&cache);
        model.appendEvent(makeReconciledMentionEvent("$m1", "@alice:server",
                                                     "yo @Josh", {"@josh:server"},
                                                     "ignored", {},
                                                     /*includeReplaceRelation=*/false),
                          "@josh:server");

        auto idx = model.index(0);
        QCOMPARE(model.data(idx, MessageModel::MentionsMeRole).toBool(), true);
        QVERIFY(model.data(idx, MessageModel::FormattedBodyRole)
                     .toString().contains(">@Josh</a>"));
    }

    void testLiveEditCannotIntroduceAMention()
    {
        // The same rule on the OTHER path. A client watching the room applies
        // the replacement event directly instead of reloading the reconciled
        // form, so if that path read the edit's own m.mentions the highlight
        // would appear live and vanish on relaunch (or the reverse). Both paths
        // must agree, and they agree on the original's set.
        MessageModel model;
        QMap<QString, QString> cache;
        cache["@josh:server"] = "Josh";
        model.setDisplayNameCache(&cache);
        model.appendEvent(makeMessageEvent("$m1", "@alice:server", "hi", 1000),
                          "@josh:server");

        auto edit = makeEditEvent("$edit", "@alice:server", "$m1", "hi @Josh");
        edit.content.data["m.mentions"] = {{"user_ids", {"@josh:server"}}};
        edit.content.data["m.new_content"]["m.mentions"] = {{"user_ids", {"@josh:server"}}};

        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        model.appendEvent(edit, "@josh:server");

        auto idx = model.index(0);
        QCOMPARE(model.data(idx, MessageModel::BodyRole).toString(),
                 QStringLiteral("hi @Josh"));
        QCOMPARE(model.data(idx, MessageModel::MentionsMeRole).toBool(), false);
        QVERIFY(!model.data(idx, MessageModel::FormattedBodyRole)
                     .toString().contains("bsfchat://user/"));
        // Still exactly one row repainted — the edit did not widen scope.
        QCOMPARE(rowsTouched(spy), 1);
    }

    void testMentionsAreNotRenderedWithoutTheMentionsBlock()
    {
        // No m.mentions ⇒ nothing to trust, so a bare "@Josh" stays plain
        // text. Highlighting on text alone would let anyone fake a ping.
        MessageModel model;
        QMap<QString, QString> cache;
        cache["@josh:server"] = "Josh";
        model.setDisplayNameCache(&cache);
        model.appendEvent(makeMessageEvent("$m1", "@alice:server", "yo @Josh", 1000),
                          "@josh:server");

        auto idx = model.index(0);
        QCOMPARE(model.data(idx, MessageModel::MentionsMeRole).toBool(), false);
        QVERIFY(!model.data(idx, MessageModel::FormattedBodyRole)
                     .toString().contains("bsfchat://user/"));
    }

    void testThreadRepliesCarryMentionMarkupAndFlags()
    {
        // The thread drawer renders the same prose the timeline does, off
        // threadReplies() rather than the model roles. If that map drops the
        // rendered markup, a reply that pings you shows a bare "@JoshSmith"
        // in the drawer and a highlighted anchor in the channel behind it.
        MessageModel model;
        QMap<QString, QString> cache;
        cache["@josh:server"] = "Josh Smith";
        model.setDisplayNameCache(&cache);

        model.appendEvent(makeMessageEvent("$root", "@alice:server", "topic", 1000),
                          "@josh:server");

        auto pingsMe = makeMentionEvent("$t1", "@alice:server",
                                         "@JoshSmith take a look",
                                         {"@josh:server"}, false, 2000);
        pingsMe.content.data["m.relates_to"] = {
            {"rel_type", "m.thread"}, {"event_id", "$root"}
        };
        model.appendEvent(pingsMe, "@josh:server");

        auto pingsRoom = makeMentionEvent("$t2", "@carol:server",
                                           "@room heads up", {}, true, 3000);
        pingsRoom.content.data["m.relates_to"] = {
            {"rel_type", "m.thread"}, {"event_id", "$root"}
        };
        model.appendEvent(pingsRoom, "@josh:server");

        model.appendEvent(makeThreadReply("$t3", "@dave:server", "$root",
                                          "no ping here", 4000),
                          "@josh:server");

        const QVariantList replies = model.threadReplies("$root");
        QCOMPARE(replies.size(), 3);

        const QVariantMap mine = replies.at(0).toMap();
        QCOMPARE(mine.value("eventId").toString(), QStringLiteral("$t1"));
        QCOMPARE(mine.value("mentionsMe").toBool(), true);
        QCOMPARE(mine.value("mentionsRoom").toBool(), false);
        // Same rendered markup the timeline row shows, not the plain body.
        const QString mineHtml = mine.value("formattedBody").toString();
        QVERIFY(mineHtml.contains("bsfchat://user/%40josh%3Aserver"));
        QVERIFY(mineHtml.contains(">@JoshSmith</a>"));
        QVERIFY(mineHtml.contains("#ffd166")); // self-mention style
        QCOMPARE(mineHtml,
                 model.data(model.index(1), MessageModel::FormattedBodyRole)
                     .toString());
        // The plain body stays available for anything that wants it.
        QCOMPARE(mine.value("body").toString(),
                 QStringLiteral("@JoshSmith take a look"));

        const QVariantMap room = replies.at(1).toMap();
        QCOMPARE(room.value("mentionsMe").toBool(), false);
        QCOMPARE(room.value("mentionsRoom").toBool(), true);
        QVERIFY(room.value("formattedBody").toString().contains(">@room</span>"));

        // An ordinary reply is neither flagged nor markup-free — it still
        // carries its markdown-rendered body.
        const QVariantMap plain = replies.at(2).toMap();
        QCOMPARE(plain.value("mentionsMe").toBool(), false);
        QCOMPARE(plain.value("mentionsRoom").toBool(), false);
        QVERIFY(!plain.value("formattedBody").toString().contains("bsfchat://user/"));
        QVERIFY(plain.value("formattedBody").toString().contains("no ping here"));
    }

    // --- mention badges on the channel list -------------------------------

    void testRoomListMentionCountIsSeparateFromUnread()
    {
        RoomListModel model;
        model.ensureRoom("!room1:server");
        QCOMPARE(model.mentionCountFor("!room1:server"), 0);

        model.incrementUnreadCount("!room1:server", 3);
        model.incrementMentionCount("!room1:server", 1);
        model.incrementMentionCount("!room1:server", 1);
        QCOMPARE(model.mentionCountFor("!room1:server"), 2);
        QCOMPARE(model.totalMentionCount(), 2);
        QCOMPARE(model.data(model.index(0),
                            RoomListModel::MentionCountRole).toInt(), 2);

        // A server-reported unread total says nothing about whether the
        // mention has been seen, so it must not clear the badge.
        model.setUnreadCount("!room1:server", 7);
        QCOMPARE(model.mentionCountFor("!room1:server"), 2);

        // Opening the room does.
        model.resetUnreadCount("!room1:server");
        QCOMPARE(model.mentionCountFor("!room1:server"), 0);
        QCOMPARE(model.data(model.index(0),
                            RoomListModel::UnreadCountRole).toInt(), 0);

        QCOMPARE(model.mentionCountFor("!nope:server"), 0);
    }

    // ── unread_notifications.highlight_count ─────────────────────────────
    //
    // The server reports the mention count per joined room, computed against the
    // SERVER-side read marker. Before this the badge was incremented purely from
    // witnessed arrivals, which under-reports for any session that resumed from
    // a persisted sync token: it has no timeline events for anything older than
    // the token, so mentions from while it was offline were invisible.

    // Applies one sync batch's badge decision to the model, exactly as
    // ServerConnection::processSyncResponse does.
    static void applyBadge(RoomListModel& model, const QString& roomId,
                           bool isActiveRoom, std::optional<int> highlightCount,
                           int witnessedMentions)
    {
        using namespace bsfchat::client;
        const auto update = mentionBadgeUpdate(isActiveRoom, highlightCount,
                                               witnessedMentions);
        switch (update.action) {
        case MentionBadgeUpdate::Action::SetAbsolute:
            model.setMentionCount(roomId, update.value);
            break;
        case MentionBadgeUpdate::Action::Increment:
            model.incrementMentionCount(roomId, update.value);
            break;
        case MentionBadgeUpdate::Action::None:
            break;
        }
    }

    void testHighlightCountDrivesMentionBadge()
    {
        RoomListModel model;
        model.ensureRoom("!room1:server");

        // A server-reported count lands on the badge whole — including mentions
        // this client never witnessed arriving, which is the entire point.
        applyBadge(model, "!room1:server", false, 3, 0);
        QCOMPARE(model.mentionCountFor("!room1:server"), 3);
        QCOMPARE(model.data(model.index(0),
                            RoomListModel::MentionCountRole).toInt(), 3);

        // Absolute, so it can go DOWN — reading the mention on another device
        // advances the server's read marker and the count drops.
        applyBadge(model, "!room1:server", false, 1, 0);
        QCOMPARE(model.mentionCountFor("!room1:server"), 1);
        applyBadge(model, "!room1:server", false, 0, 0);
        QCOMPARE(model.mentionCountFor("!room1:server"), 0);

        // The active room is read by definition — forced to zero regardless of
        // what the server says, because the read marker we send alongside is
        // what makes the server agree on the next poll.
        applyBadge(model, "!room1:server", false, 5, 0);
        QCOMPARE(model.mentionCountFor("!room1:server"), 5);
        applyBadge(model, "!room1:server", /*isActiveRoom=*/true, 5, 0);
        QCOMPARE(model.mentionCountFor("!room1:server"), 0);

        // A negative count from a broken server must not produce a negative
        // badge.
        applyBadge(model, "!room1:server", false, -4, 0);
        QCOMPARE(model.mentionCountFor("!room1:server"), 0);
    }

    void testHighlightCountIsIdempotentAcrossResume()
    {
        // The launch sequence for a resumed session: hydrate from the local
        // snapshot (which does NOT persist highlight_count), then the catch-up
        // sync, then steady-state polls. The count must be right, not doubled.
        RoomListModel model;
        model.ensureRoom("!room1:server");

        // 1. Hydration replay. No highlight_count in the snapshot, and the
        //    witnessed-arrival counter is pinned at 0 by the
        //    m_hydratingFromCache gate — so hydration changes nothing.
        applyBadge(model, "!room1:server", false, std::nullopt, 0);
        QCOMPARE(model.mentionCountFor("!room1:server"), 0);

        // 2. Catch-up sync. Two mentions are visible in the batch, but the
        //    server knows about four — two predate the resume token, so this
        //    client can never witness them. The absolute count wins, and
        //    crucially is NOT added to the witnessed pair.
        applyBadge(model, "!room1:server", false, 4, 2);
        QCOMPARE(model.mentionCountFor("!room1:server"), 4);

        // 3. Steady state: the server keeps re-reporting the same count on
        //    every poll for as long as the mentions stay unread. Re-applying it
        //    must be a no-op, which is exactly what an increment would have got
        //    wrong (4 → 8 → 12 …).
        for (int i = 0; i < 5; ++i) {
            applyBadge(model, "!room1:server", false, 4, 0);
        }
        QCOMPARE(model.mentionCountFor("!room1:server"), 4);
    }

    void testHighlightCountAbsentFallsBackToWitnessedArrivals()
    {
        // A server that reports no highlight_count at all (pre-highlight_count
        // build) must still get a badge, via the legacy witnessed-arrival path —
        // dropping the badge entirely would be a regression for those servers.
        RoomListModel model;
        model.ensureRoom("!room1:server");

        applyBadge(model, "!room1:server", false, std::nullopt, 2);
        QCOMPARE(model.mentionCountFor("!room1:server"), 2);
        // Increments accumulate across batches, as they must when nothing
        // absolute is available.
        applyBadge(model, "!room1:server", false, std::nullopt, 1);
        QCOMPARE(model.mentionCountFor("!room1:server"), 3);

        // Nothing witnessed and nothing reported: leave the badge alone rather
        // than assuming zero. Assuming zero would let an ordinary sync for an
        // unrelated event silently clear a mention on an old server.
        applyBadge(model, "!room1:server", false, std::nullopt, 0);
        QCOMPARE(model.mentionCountFor("!room1:server"), 3);
    }

    void testHighlightCountRepaintScopeIsOneRowAndOnlyOnChange()
    {
        // Repaint scope. The server re-reports highlight_count on EVERY poll, so
        // a setter that emitted unconditionally would make sidebar repaint
        // traffic proportional to the sync rate rather than to actual changes.
        RoomListModel model;
        for (int i = 0; i < 5; ++i) {
            model.ensureRoom(QStringLiteral("!room%1:server").arg(i));
        }
        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);

        applyBadge(model, "!room2:server", false, 3, 0);
        QCOMPARE(spy.count(), 1);
        // Exactly the one row that changed — not a range, not the whole model.
        QCOMPARE(rowsTouched(spy), 1);
        QCOMPARE(spy.at(0).at(0).value<QModelIndex>().row(), 2);
        QCOMPARE(spy.at(0).at(2).value<QList<int>>(),
                 QList<int>{RoomListModel::MentionCountRole});

        // Re-applying the same count must be completely silent.
        spy.clear();
        for (int i = 0; i < 10; ++i) {
            applyBadge(model, "!room2:server", false, 3, 0);
        }
        QCOMPARE(spy.count(), 0);
        QCOMPARE(rowsTouched(spy), 0);

        // A change repaints one row again, and does not touch its neighbours.
        applyBadge(model, "!room2:server", false, 1, 0);
        QCOMPARE(rowsTouched(spy), 1);
        QCOMPARE(model.mentionCountFor("!room1:server"), 0);
        QCOMPARE(model.mentionCountFor("!room3:server"), 0);
    }

    void testMentionBadgeDecisionTable()
    {
        // The decision itself, independent of the model. Documents the
        // precedence: active room beats everything, an absolute server count
        // beats a witnessed guess, and a guess is used only when there is no
        // server count.
        using namespace bsfchat::client;
        using Action = MentionBadgeUpdate::Action;

        QCOMPARE(mentionBadgeUpdate(true, 7, 3).action, Action::SetAbsolute);
        QCOMPARE(mentionBadgeUpdate(true, 7, 3).value, 0);
        QCOMPARE(mentionBadgeUpdate(true, std::nullopt, 3).value, 0);

        QCOMPARE(mentionBadgeUpdate(false, 7, 3).action, Action::SetAbsolute);
        QCOMPARE(mentionBadgeUpdate(false, 7, 3).value, 7);
        QCOMPARE(mentionBadgeUpdate(false, 0, 3).action, Action::SetAbsolute);
        QCOMPARE(mentionBadgeUpdate(false, 0, 3).value, 0);

        QCOMPARE(mentionBadgeUpdate(false, std::nullopt, 3).action, Action::Increment);
        QCOMPARE(mentionBadgeUpdate(false, std::nullopt, 3).value, 3);
        QCOMPARE(mentionBadgeUpdate(false, std::nullopt, 0).action, Action::None);
    }

    // ── mention set preserved across an edit ─────────────────────────────
    void testMentionSetSurvivesForEditPayload()
    {
        // ServerConnection::editMessage unions this into the edit's m.mentions,
        // because the server folds an edit's m.new_content in as the event's
        // content — an edit that omitted m.mentions blanked the highlight for
        // anyone loading the room afterwards.
        MessageModel model;

        auto plain = makeMessageEvent("$plain", "@alice:server", "no pings", 1000);
        model.appendEvent(plain, "@josh:server");
        QVERIFY(model.mentionSetFor("$plain").isEmpty());

        auto pinged = makeMessageEvent("$pinged", "@alice:server",
                                       "@josh look at this", 2000);
        pinged.content.data["m.mentions"] = {
            {"user_ids", nlohmann::json::array({"@josh:server", "@carol:server"})}};
        model.appendEvent(pinged, "@josh:server");
        QCOMPARE(model.mentionSetFor("$pinged"),
                 QStringList({"@josh:server", "@carol:server"}));

        // An @room broadcast is a boolean on the wire; the send/edit paths speak
        // the "@room" sentinel, so it has to be flattened back into the list.
        auto broadcast = makeMessageEvent("$all", "@alice:server", "@room heads up",
                                          3000);
        broadcast.content.data["m.mentions"] = {{"room", true}};
        model.appendEvent(broadcast, "@josh:server");
        QCOMPARE(model.mentionSetFor("$all"), QStringList({"@room"}));

        auto both = makeMessageEvent("$both", "@alice:server", "@room and @josh",
                                      4000);
        both.content.data["m.mentions"] = {
            {"user_ids", nlohmann::json::array({"@josh:server"})}, {"room", true}};
        model.appendEvent(both, "@josh:server");
        QCOMPARE(model.mentionSetFor("$both"),
                 QStringList({"@josh:server", "@room"}));

        // Unknown event — no crash, no guess.
        QVERIFY(model.mentionSetFor("$nope").isEmpty());
        QVERIFY(model.mentionSetFor("").isEmpty());
    }

    // ── POST /_matrix/client/v3/search response parsing ──────────────────
    void testSearchResponseParsing()
    {
        using bsfchat::client::parseSearchResponse;

        const QByteArray body = R"({
          "search_categories": {
            "room_events": {
              "count": 2,
              "highlights": ["deploy", "friday"],
              "results": [
                {"rank": 1.5, "result": {
                  "event_id": "$one", "room_id": "!eng:server",
                  "sender": "@alice:server", "origin_server_ts": 1700000000000,
                  "content": {"msgtype": "m.text", "body": "deploy on friday"}}},
                {"rank": 0.5, "result": {
                  "event_id": "$two", "room_id": "!ops:server",
                  "sender": "@bob:server", "origin_server_ts": 1700000001000,
                  "content": {"msgtype": "m.text", "body": "no deploy"}}}
              ]
            }
          }
        })";

        auto r = parseSearchResponse(200, body);
        QVERIFY(r.ok);
        QVERIFY(r.errorMessage.isEmpty());
        QCOMPARE(r.count, 2);
        QCOMPARE(r.highlights, QStringList({"deploy", "friday"}));
        QCOMPARE(r.hits.size(), 2);
        QCOMPARE(r.hits[0].eventId, QStringLiteral("$one"));
        // roomId is load-bearing: a hit is usually not in the room on screen,
        // so the UI needs it to switch channel before scrolling.
        QCOMPARE(r.hits[0].roomId, QStringLiteral("!eng:server"));
        QCOMPARE(r.hits[0].sender, QStringLiteral("@alice:server"));
        QCOMPARE(r.hits[0].body, QStringLiteral("deploy on friday"));
        QCOMPARE(r.hits[0].timestamp, 1700000000000LL);
        QVERIFY(r.hits[0].rank > r.hits[1].rank);
        // No next_batch key means this was the last page.
        QVERIFY(r.nextBatch.isEmpty());
    }

    void testSearchResponsePagination()
    {
        using bsfchat::client::parseSearchResponse;
        const QByteArray body = R"({"search_categories":{"room_events":{
            "count": 99, "next_batch": "30", "highlights": [],
            "results": [{"rank": 1.0, "result": {"event_id":"$a",
              "room_id":"!r:s","sender":"@a:s","origin_server_ts":1,
              "content":{"body":"x"}}}]}}})";
        auto r = parseSearchResponse(200, body);
        QVERIFY(r.ok);
        QCOMPARE(r.nextBatch, QStringLiteral("30"));
        // The server's total exceeds what this page carries — the UI shows
        // "1 of 99" rather than claiming 1 match.
        QCOMPARE(r.count, 99);
        QCOMPARE(r.hits.size(), 1);
    }

    void testSearchResponseEmptyIsNotAnError()
    {
        using bsfchat::client::parseSearchResponse;
        // Punctuation-only input: the server tokenises FTS5 metacharacters away,
        // so typing `"` or `*` yields zero matches rather than a syntax error.
        // That must read as "no matches", never as a failure.
        const QByteArray body = R"({"search_categories":{"room_events":{
            "count":0,"results":[],"highlights":[]}}})";
        auto r = parseSearchResponse(200, body);
        QVERIFY(r.ok);
        QVERIFY(r.errorMessage.isEmpty());
        QCOMPARE(r.count, 0);
        QCOMPARE(r.hits.size(), 0);
    }

    void testSearchResponseErrorsAreReportedNotSwallowed()
    {
        using bsfchat::client::parseSearchResponse;

        // 400 with a Matrix error: prefer the server's own wording, which is
        // more specific than anything we could guess.
        auto bad = parseSearchResponse(400,
            R"({"errcode":"M_INVALID_PARAM","error":"Search term is not usable"})");
        QVERIFY(!bad.ok);
        QCOMPARE(bad.errorCode, QStringLiteral("M_INVALID_PARAM"));
        QCOMPARE(bad.errorMessage, QStringLiteral("Search term is not usable"));

        // 501: the server's SQLite has no FTS5 module. Distinct from "no
        // matches" and the user has to be told, or search looks broken-but-quiet.
        auto unsupported = parseSearchResponse(501,
            R"({"errcode":"M_UNRECOGNIZED","error":""})");
        QVERIFY(!unsupported.ok);
        QVERIFY(unsupported.errorMessage.contains("doesn't support"));

        // Error status with no usable body at all still yields a message.
        auto bodyless = parseSearchResponse(500, QByteArray());
        QVERIFY(!bodyless.ok);
        QVERIFY(!bodyless.errorMessage.isEmpty());

        // A 200 carrying an error object (misbehaving proxy) is still an error —
        // recognised by errcode, not by status.
        auto sneaky = parseSearchResponse(200,
            R"({"errcode":"M_FORBIDDEN","error":"nope"})");
        QVERIFY(!sneaky.ok);
        QCOMPARE(sneaky.errorMessage, QStringLiteral("nope"));

        // Garbage with a 200: the one thing we must not do is report "no
        // matches", which would be indistinguishable from a successful search.
        auto garbage = parseSearchResponse(200, QByteArray("<html>nope</html>"));
        QVERIFY(!garbage.ok);
        QVERIFY(!garbage.errorMessage.isEmpty());

        // 200, valid JSON, no room_events category: a well-formed answer about
        // nothing we asked for. Empty result, not an error.
        auto otherCategory = parseSearchResponse(200,
            R"({"search_categories":{"other":{}}})");
        QVERIFY(otherCategory.ok);
        QCOMPARE(otherCategory.hits.size(), 0);
    }

    void testSearchResponseDropsUnusableHits()
    {
        using bsfchat::client::parseSearchResponse;
        // A result with no event_id cannot be jumped to, which is the only thing
        // a search result is for — drop it rather than render a dead row. Same
        // for an entry with no `result` object at all.
        const QByteArray body = R"({"search_categories":{"room_events":{
            "count":3,"highlights":[],"results":[
              {"rank":1.0,"result":{"room_id":"!r:s","content":{"body":"no id"}}},
              {"rank":1.0},
              {"rank":1.0,"result":{"event_id":"$ok","room_id":"!r:s",
                "sender":"@a:s","origin_server_ts":5,"content":{"body":"keep"}}}
            ]}}})";
        auto r = parseSearchResponse(200, body);
        QVERIFY(r.ok);
        QCOMPARE(r.hits.size(), 1);
        QCOMPARE(r.hits[0].eventId, QStringLiteral("$ok"));
        QCOMPARE(r.hits[0].body, QStringLiteral("keep"));
        // `count` is the server's, and is deliberately NOT recomputed from the
        // rows we kept — it is the total match count, not the page size.
        QCOMPARE(r.count, 3);
    }

    void testRoomListEnsureRoomDoesNotShiftFields()
    {
        // ensureRoom used to positionally brace-init RoomEntry, so inserting a
        // field mid-struct silently slid every later field one slot over.
        RoomListModel model;
        model.ensureRoom("!room1:server");
        auto idx = model.index(0);
        QCOMPARE(model.data(idx, RoomListModel::RoomIdRole).toString(), "!room1:server");
        QCOMPARE(model.data(idx, RoomListModel::UnreadCountRole).toInt(), 0);
        QCOMPARE(model.data(idx, RoomListModel::MentionCountRole).toInt(), 0);
        QCOMPARE(model.data(idx, RoomListModel::IsVoiceRole).toBool(), false);
        QCOMPARE(model.data(idx, RoomListModel::VoiceMemberCountRole).toInt(), 0);
        QCOMPARE(model.data(idx, RoomListModel::SortOrderRole).toInt(), 0);
        QVERIFY(model.data(idx, RoomListModel::TopicRole).toString().isEmpty());
    }

    // ── Permission mirror (util/PermissionMath) ─────────────────────────────
    // These guard the client's copy of the server's permission algorithm. When
    // the two disagree the UI either offers actions the server refuses or, worse
    // for the owner, hides actions a role is genuinely entitled to.

    void testPermissionsRoleGrantConfersServerScopeCapability()
    {
        using namespace bsfchat::permmath;
        QVector<Role> roles{
            {QStringLiteral("everyone"), 0, kEveryoneDefault},
            {QStringLiteral("builder"),  5, kEveryoneDefault | kManageChannels},
        };
        const QStringList mine{QStringLiteral("everyone"), QStringLiteral("builder")};

        // Server scope (no overrides): the create-channel question.
        const Flags server = effectivePermissions(roles, mine, QStringLiteral("@bob:t"), nullptr);
        QVERIFY((server & kManageChannels) != 0);
        QVERIFY((server & kAdministrator) == 0);
        QVERIFY((server & kBanMembers) == 0);
    }

    void testPermissionsWithoutTheRoleHaveNoChannelManagement()
    {
        using namespace bsfchat::permmath;
        QVector<Role> roles{{QStringLiteral("everyone"), 0, kEveryoneDefault}};
        const Flags server = effectivePermissions(
            roles, {QStringLiteral("everyone")}, QStringLiteral("@mallory:t"), nullptr);
        QVERIFY((server & kSendMessages) != 0);
        QVERIFY((server & kManageChannels) == 0);
    }

    void testPermissionsChannelOverrideDoesNotLeakToServerScope()
    {
        using namespace bsfchat::permmath;
        QVector<Role> roles{{QStringLiteral("everyone"), 0, kEveryoneDefault}};
        const QStringList mine{QStringLiteral("everyone")};
        QVector<Override> overrides{
            {QStringLiteral("user:@mallory:t"), kManageChannels, 0}
        };

        // In that channel the override applies...
        const Flags inChannel = effectivePermissions(
            roles, mine, QStringLiteral("@mallory:t"), &overrides);
        QVERIFY((inChannel & kManageChannels) != 0);

        // ...but the server-scope answer must ignore it, or the client lights up
        // a "create channel" affordance that handle_create_room then 403s.
        const Flags serverScope = effectivePermissions(
            roles, mine, QStringLiteral("@mallory:t"), nullptr);
        QVERIFY((serverScope & kManageChannels) == 0);
    }

    // The client must agree with the server about the SCOPE of the moderation and
    // nickname flags, or it renders affordances the server then refuses. Kick, ban
    // and both nickname flags are server-wide only: a per-channel override that
    // allows them confers nothing.
    void testPermissionsModerationAndNicknameFlagsAreServerScopeOnly()
    {
        using namespace bsfchat::permmath;
        QVector<Role> roles{{QStringLiteral("everyone"), 0, kEveryoneDefault}};
        const QStringList mine{QStringLiteral("everyone")};
        const Flags serverOnly =
            kKickMembers | kBanMembers | kManageNicknames;
        QVector<Override> overrides{
            {QStringLiteral("user:@mallory:t"), serverOnly, 0}
        };

        const Flags inChannel = effectivePermissions(
            roles, mine, QStringLiteral("@mallory:t"), &overrides);
        QVERIFY((inChannel & serverOnly) == serverOnly);

        // The scope the UI must actually ask about for these four capabilities.
        const Flags serverScope = effectivePermissions(
            roles, mine, QStringLiteral("@mallory:t"), nullptr);
        QVERIFY((serverScope & kKickMembers) == 0);
        QVERIFY((serverScope & kBanMembers) == 0);
        QVERIFY((serverScope & kManageNicknames) == 0);
        // CHANGE_NICKNAME is in the @everyone default, so it IS present at server
        // scope — and that is the point: it is granted by the role, never by a
        // channel override.
        QVERIFY((serverScope & kChangeNickname) != 0);
    }

    void testPermissionsAdministratorShortCircuitsAndIgnoresDenies()
    {
        using namespace bsfchat::permmath;
        QVector<Role> roles{
            {QStringLiteral("everyone"), 0, kEveryoneDefault},
            {QStringLiteral("admin"), 100, kAllFlags},
        };
        QVector<Override> overrides{
            {QStringLiteral("role:everyone"), 0, kViewChannel | kManageChannels}
        };
        const Flags p = effectivePermissions(
            roles, {QStringLiteral("everyone"), QStringLiteral("admin")},
            QStringLiteral("@owner:t"), &overrides);
        QCOMPARE(p, kAllFlags);
        QVERIFY((p & kManageChannels) != 0);
    }

    void testPermissionsOverridePrecedenceIsPositionThenUser()
    {
        using namespace bsfchat::permmath;
        QVector<Role> roles{
            {QStringLiteral("everyone"), 0, kEveryoneDefault},
            {QStringLiteral("low"),      1, kEveryoneDefault},
            {QStringLiteral("high"),     9, kEveryoneDefault},
        };
        const QStringList mine{QStringLiteral("everyone"), QStringLiteral("high"),
                               QStringLiteral("low")};

        // Deliberately listed out of position order to prove the sort happens:
        // the lower-positioned role denies, the higher one allows, so allow wins.
        QVector<Override> overrides{
            {QStringLiteral("role:high"), kManageChannels, 0},
            {QStringLiteral("role:low"),  0, kManageChannels},
        };
        Flags p = effectivePermissions(roles, mine, QStringLiteral("@bob:t"), &overrides);
        QVERIFY((p & kManageChannels) != 0);

        // A user-specific override is applied last and beats every role.
        overrides.append({QStringLiteral("user:@bob:t"), 0, kManageChannels});
        p = effectivePermissions(roles, mine, QStringLiteral("@bob:t"), &overrides);
        QVERIFY((p & kManageChannels) == 0);
    }

    void testPermissionsUnsyncedClientFallsBackToEveryoneDefaults()
    {
        using namespace bsfchat::permmath;
        // Roles arrive over /sync, so there is a window where the client knows
        // none. The server answers this case with the @everyone defaults; if the
        // client answered 0 instead it would grey out the composer and claim the
        // user has no permission to speak.
        const Flags p = effectivePermissions({}, {}, QStringLiteral("@bob:t"), nullptr);
        QCOMPARE(p, kEveryoneDefault);
        QVERIFY((p & kSendMessages) != 0);
        QVERIFY((p & kManageChannels) == 0);
    }

    void testPermissionsEveryoneAppliesEvenWhenNotListed()
    {
        using namespace bsfchat::permmath;
        QVector<Role> roles{
            {QStringLiteral("everyone"), 0, kEveryoneDefault},
            {QStringLiteral("builder"),  5, kManageChannels},
        };
        // Assignment lists only "builder" — @everyone is implicit server-side.
        const Flags p = effectivePermissions(
            roles, {QStringLiteral("builder")}, QStringLiteral("@bob:t"), nullptr);
        QVERIFY((p & kManageChannels) != 0);
        QVERIFY((p & kSendMessages) != 0);
    }

    // ── The implicit @everyone role, and the account that does not get it ───
    //
    // A bot does NOT inherit @everyone. The rule is the server's
    // (permission::inherits_everyone_role in protocol/include/bsfchat/
    // Permissions.h, consumed by PermissionsEngine::compute and
    // resolve_user_roles); permmath::inheritsEveryoneRole is this mirror's copy
    // of it, and server/docs/bot-scoping.md §6.7 is the argument for fixing the
    // mirror.
    //
    // Every test below asserts BOTH directions against the SAME role table and
    // the SAME assignment, differing only in the shape of the user id. The
    // ordinary-member half is not padding: without it each bot assertion would
    // pass just as well on a mirror that had stopped applying @everyone to
    // ANYBODY — which is the same drift pointed the other way, and the more
    // visible bug of the two, since it greys out a member's composer and tells
    // them they may not speak in a channel the server would let them post in.

    void testPermissionsBotDoesNotInheritEveryoneButAMemberDoes()
    {
        using namespace bsfchat::permmath;
        QVector<Role> roles{
            {QStringLiteral("everyone"), 0, kEveryoneDefault},
            {QStringLiteral("builder"),  5, kManageChannels},
        };
        // One assignment, used for both accounts, naming only "builder".
        const QStringList mine{QStringLiteral("builder")};

        // The bot gets what it was assigned and nothing more.
        const Flags bot = effectivePermissions(
            roles, mine, QStringLiteral("@bot_deploy:t"), nullptr);
        QCOMPARE(bot, kManageChannels);
        QVERIFY((bot & kEveryoneDefault) == 0);
        QVERIFY((bot & kViewChannel) == 0);
        QVERIFY((bot & kSendMessages) == 0);

        // THE CONTROL. A member whose assignment is equally silent about
        // @everyone still receives it, implicitly, exactly as before.
        const Flags human = effectivePermissions(
            roles, mine, QStringLiteral("@bob:t"), nullptr);
        QCOMPARE(human, Flags(kEveryoneDefault | kManageChannels));
        QVERIFY((human & kSendMessages) != 0);
    }

    // The symptom §6.7 names, in the terms the client actually fails in: a
    // server whose operator put MENTION_EVERYONE on the @everyone role, which is
    // an ordinary arrangement on a small server. This is the question
    // ServerConnection::resolveRoleMentions asks about a SENDER before it draws
    // a pill, so the mirror answering "yes" for a bot is what rendered a bot's
    // literal "@everyone" as a live room ping the server had already refused to
    // deliver as one.
    void testPermissionsBotDoesNotPickUpMentionEveryoneFromTheDefaultRole()
    {
        using namespace bsfchat::permmath;
        QVector<Role> roles{
            {QStringLiteral("everyone"), 0, kEveryoneDefault | kMentionEveryone},
        };
        const QVector<Override> overrides; // channel scope; none configured

        const Flags bot = effectivePermissions(
            roles, {}, QStringLiteral("@bot_deploy:t"), &overrides);
        QVERIFY((bot & kMentionEveryone) == 0);

        // THE CONTROL: same roles, same empty assignment, a person.
        const Flags human = effectivePermissions(
            roles, {}, QStringLiteral("@bob:t"), &overrides);
        QVERIFY((human & kMentionEveryone) != 0);
    }

    // The un-bootstrapped fallback, which is the rule's most dangerous corner
    // rather than an exception to it: it hands out kEveryoneDefault with no
    // roles document to read it out of, and that is precisely the grant a scoped
    // bot was not given.
    void testPermissionsUnsyncedBotGetsNothingWhereAMemberGetsTheDefaults()
    {
        using namespace bsfchat::permmath;
        const Flags bot =
            effectivePermissions({}, {}, QStringLiteral("@bot_deploy:t"), nullptr);
        QCOMPARE(bot, Flags(0));

        // THE CONTROL, and the reason this cannot simply be folded into
        // testPermissionsUnsyncedClientFallsBackToEveryoneDefaults above: the
        // contrast is the assertion, so both halves belong in one test where
        // neither can be deleted without the other failing.
        const Flags human =
            effectivePermissions({}, {}, QStringLiteral("@bob:t"), nullptr);
        QCOMPARE(human, kEveryoneDefault);
    }

    // Withholding the implicit grant makes @everyone ORDINARY for a bot, not
    // forbidden. That is what makes the upgrade invisible for the bots already
    // on a running server: bootstrap_roles wrote them an assignment naming
    // @everyone at creation, so they resolve it through the ordinary loop and
    // come out identical to a member.
    void testPermissionsBotAssignedEveryoneExplicitlyResolvesItLikeAnyRole()
    {
        using namespace bsfchat::permmath;
        QVector<Role> roles{{QStringLiteral("everyone"), 0, kEveryoneDefault}};
        const Flags bot = effectivePermissions(
            roles, {QStringLiteral("everyone")}, QStringLiteral("@bot_deploy:t"),
            nullptr);
        QCOMPARE(bot, kEveryoneDefault);
    }

    // The @everyone channel OVERRIDE is a statement about the CHANNEL — "this
    // one is open to everybody" — not about who holds which role, so withholding
    // the implicit ROLE must not withhold it. compute() applies it
    // unconditionally and inherits_everyone_role calls the distinction out by
    // name; a mirror that gated it here would hide a channel from a bot that the
    // server lets it see.
    void testPermissionsEveryoneChannelOverrideStillAppliesToABot()
    {
        using namespace bsfchat::permmath;
        QVector<Role> roles{{QStringLiteral("everyone"), 0, kEveryoneDefault}};
        const QVector<Override> overrides{
            {QStringLiteral("role:everyone"), kViewChannel, 0}
        };
        const Flags bot = effectivePermissions(
            roles, {}, QStringLiteral("@bot_deploy:t"), &overrides);
        QVERIFY((bot & kViewChannel) != 0);   // from the override
        QVERIFY((bot & kSendMessages) == 0);  // and still nothing from the role
    }

    // The mirror's rule IS protocol's rule, pinned against it rather than
    // restated — the same arrangement tests/test_bots.cpp uses for the bit
    // values, and for the same reason. A test that wrote "bot_" down itself
    // would agree with the client on any prefix, including one the server has
    // never heard of, and would therefore prove nothing about the two being in
    // step. The ids below are the edges where a hand-rolled prefix check and
    // protocol's disagree.
    void testTheBotRuleIsProtocolsRuleOverEveryShapeOfId()
    {
        using namespace bsfchat::permmath;

        // The mirrored constant against its authority.
        QCOMPARE(QString::fromLatin1(kBotLocalpartPrefix),
                 QString::fromUtf8(bsfchat::bot::kLocalpartPrefix.data(),
                                   qsizetype(bsfchat::bot::kLocalpartPrefix.size())));

        const QStringList ids{
            QStringLiteral("@bot_deploy:example.com"), // a bot
            QStringLiteral("@bot_:example.com"),       // the prefix and nothing else
            QStringLiteral("@bob:example.com"),        // a person
            QStringLiteral("@robot_arm:example.com"),  // the prefix, but not at the start
            QStringLiteral("@Bot_deploy:example.com"), // wrong case: not the namespace
            QStringLiteral("bot_deploy:example.com"),  // a localpart, not a user id
            QStringLiteral("@oidc_jo:example.com"),    // the other reserved namespace
            QStringLiteral("@bot:example.com"),        // "bot" without the underscore
            QStringLiteral("@server:example.com"),     // the synthetic server actor
            QStringLiteral("@bot_"),                   // no domain at all
            QStringLiteral("@"),
            QString(),
        };

        for (const QString& id : ids) {
            const QByteArray utf8 = id.toUtf8();
            const bool authority = bsfchat::permission::inherits_everyone_role(
                std::string_view(utf8.constData(), std::size_t(utf8.size())));
            QVERIFY2(inheritsEveryoneRole(id) == authority,
                     qPrintable(QStringLiteral("mirror disagrees with protocol for \"%1\"")
                                    .arg(id)));
        }
    }

    // ---- Moderation scope (ban/unban vs kick) ---------------------------
    //
    // The client used to loop all three actions over every synced room, with a
    // comment conceding that unsynced rooms "fall through the cracks". Since
    // the server grew a real server-wide ban list (migration v15, enforced at
    // /join, auto-join, /sync, /invite and registration) that is false for ban
    // and unban: POST /rooms/{anyRoom}/ban is server-wide and projects the
    // membership itself, so the room id is audit context and one request is the
    // whole action. It is still true for kick, which is genuinely per-channel
    // server-side — see server/src/api/RoomHandler.cpp,
    // apply_membership_moderation, where ban/unban take the
    // project_membership_everywhere branch and kick does not.
    //
    // The asymmetry is the thing worth testing: collapsing kick would silently
    // stop kicking people out of most channels, and re-expanding ban would put
    // one audit row per channel behind a single moderator click.

    void testBanAndUnbanAreOneRequestWhileKickStillLoops()
    {
        using namespace bsfchat::client;
        const QMap<QString, QString> membership{
            {QStringLiteral("!a:t"), QStringLiteral("join")},
            {QStringLiteral("!b:t"), QStringLiteral("join")},
            {QStringLiteral("!c:t"), QStringLiteral("join")},
            {QStringLiteral("!d:t"), QStringLiteral("leave")},
        };

        // Kick: one request per channel the user is actually in.
        QCOMPARE(moderationRooms(ModerationAction::Kick, membership).size(), 3);
        QCOMPARE(moderationRooms(ModerationAction::Ban, membership).size(), 1);
        QCOMPARE(moderationRooms(ModerationAction::Unban, membership).size(), 1);
    }

    void testKickSkipsChannelsTheUserIsNotIn()
    {
        using namespace bsfchat::client;
        const QMap<QString, QString> membership{
            {QStringLiteral("!a:t"), QStringLiteral("join")},
            {QStringLiteral("!b:t"), QStringLiteral("invite")},
            {QStringLiteral("!c:t"), QStringLiteral("leave")},
            {QStringLiteral("!d:t"), QStringLiteral("ban")},
            {QStringLiteral("!e:t"), QString()},  // no member event at all
        };
        const QStringList rooms = moderationRooms(ModerationAction::Kick, membership);
        QCOMPARE(rooms, QStringList({QStringLiteral("!a:t"), QStringLiteral("!b:t")}));
    }

    void testBanNamesARoomTheTargetIsIn()
    {
        using namespace bsfchat::client;
        // "!a:t" sorts first, so naming the joined room proves a preference
        // rather than an accident of ordering. The audit record quotes this
        // room; naming one the user was never in reads as nonsense.
        const QMap<QString, QString> membership{
            {QStringLiteral("!a:t"), QStringLiteral("leave")},
            {QStringLiteral("!b:t"), QStringLiteral("join")},
        };
        QCOMPARE(moderationRooms(ModerationAction::Ban, membership),
                 QStringList({QStringLiteral("!b:t")}));
    }

    void testUnbanNamesARoomTheBanIsVisibleIn()
    {
        using namespace bsfchat::client;
        const QMap<QString, QString> membership{
            {QStringLiteral("!a:t"), QStringLiteral("leave")},
            {QStringLiteral("!b:t"), QStringLiteral("ban")},
        };
        QCOMPARE(moderationRooms(ModerationAction::Unban, membership),
                 QStringList({QStringLiteral("!b:t")}));
    }

    void testBanStillFiresForSomebodyWhoLeftEveryChannel()
    {
        using namespace bsfchat::client;
        // The case the old loop got wrong in the other direction: a user who
        // left everything must still be bannable, because the ban list — not
        // the membership rows — is what keeps them out. Exactly one request.
        const QMap<QString, QString> membership{
            {QStringLiteral("!a:t"), QStringLiteral("leave")},
            {QStringLiteral("!b:t"), QStringLiteral("leave")},
        };
        QCOMPARE(moderationRooms(ModerationAction::Ban, membership).size(), 1);
        QCOMPARE(moderationRooms(ModerationAction::Kick, membership).size(), 0);
    }

    void testModerationWithNoSyncedRoomsSendsNothing()
    {
        using namespace bsfchat::client;
        // No room id to name means no request can be formed. Sending to a
        // fabricated room id would 404 and log a moderation failure.
        const QMap<QString, QString> none;
        QVERIFY(moderationRooms(ModerationAction::Kick, none).isEmpty());
        QVERIFY(moderationRooms(ModerationAction::Ban, none).isEmpty());
        QVERIFY(moderationRooms(ModerationAction::Unban, none).isEmpty());
    }

    // ── Scroll position (util/ScrollAnchor.h + MessageModel) ─────────────
    //
    // The defect these cover: send enough messages to overflow a channel,
    // switch server, switch back, and the view sits short of the bottom.
    // The mechanism was never a missing scroll call — it was the unread
    // anchor. It is computed from a read-marker snapshot that is frozen for
    // the duration of a visit, the snapshot was only refreshed on
    // activeRoomIdChanged (which does not fire on a server switch), and the
    // scan behind it counted the user's OWN messages as unread. Re-entry
    // then anchored on the first message the user had just sent, and set
    // atBottom = false, which gates off every subsequent scroll-to-end.

    void testIsPinnedToEndBand()
    {
        using namespace bsfchat::client;
        // Exactly at the end.
        QVERIFY(isPinnedToEnd(1000, 800, 200, 80));
        // Inside the band, short of the end.
        QVERIFY(isPinnedToEnd(1000, 760, 200, 80));
        // Outside the band: the user has scrolled up and must be left there.
        QVERIFY(!isPinnedToEnd(1000, 700, 200, 80));
        // Content shorter than the viewport is always "at the end" — there
        // is nowhere else to be.
        QVERIFY(isPinnedToEnd(120, 0, 200, 80));
    }

    // ── The read marker's clock (the iOS "never marked as read" report) ──
    //
    // A local echo is stamped with THIS DEVICE's clock, because the bubble
    // has to show a time before any round trip has happened, and
    // confirmation deliberately never rewrites it (it is the sort key). The
    // read marker is compared against origin_server_ts. So the moment the
    // client grew a local echo, the newest row in a channel the user had
    // just posted in carried a number from the wrong clock — and the one
    // caller that matters, the at-bottom persist in MessageView, wrote it
    // straight into the marker.
    //
    // It is not even a skew problem: the send time is BEFORE the server
    // stamps origin_server_ts, always, by at least the round trip. So the
    // marker lands behind the room's own newest message, isUnread() says
    // true, and the channel's dot stays lit on the user's own words with no
    // way to clear it — every further persist writes the same send time
    // again. On a phone, where the pattern is "open, read, reply, swipe
    // away", the user is the last speaker nearly every time.
    void testLocalEchoClockNeverReachesTheReadMarker()
    {
        MessageModel model;
        const QString me = "@josh:server";
        model.appendEvent(makeMessageEvent("$theirs", "@alice:server", "hi",
                                           1'700'000'000'000), me);
        QCOMPARE(model.newestServerTimestampMs(), qint64(1'700'000'000'000));

        // The user sends. The echo is the newest ROW, and its timestamp is
        // this machine's clock — deliberately ahead here so a test that
        // simply read the last row would pass for the wrong reason.
        model.appendLocalEcho("local-1", "reply", QString(), me);
        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(model.newestServerTimestampMs(), qint64(1'700'000'000'000));
    }

    void testConfirmedEchoAdvancesTheMarkerOnlyOnTheServersTimestamp()
    {
        MessageModel model;
        const QString me = "@josh:server";
        model.appendEvent(makeMessageEvent("$theirs", "@alice:server", "hi",
                                           1'700'000'000'000), me);
        model.appendLocalEcho("local-1", "reply", QString(), me);

        // The PUT reply names the event. It does NOT date it — the response
        // is an event_id and nothing else — so the marker must not move yet.
        model.confirmLocalEcho("local-1", "$mine");
        QCOMPARE(model.newestServerTimestampMs(), qint64(1'700'000'000'000));

        // /sync replays the same event. The row is already on screen and the
        // copy is dropped, but this is the ONE time the server's timestamp
        // for the user's own message passes through the client, so it is
        // taken on the way past. Without that the marker could never get
        // past a message you sent yourself.
        model.appendEvent(makeMessageEvent("$mine", me.toStdString(), "reply",
                                           1'700'000'000'900), me);
        QCOMPARE(model.rowCount(), 2);                 // still deduped
        QCOMPARE(model.newestServerTimestampMs(), qint64(1'700'000'000'900));
    }

    void testEchoAdoptedFromSyncCarriesTheServersTimestamp()
    {
        // The other ordering: /sync beats the PUT reply, so the echo still
        // has no event id and is matched by sender+body instead. Same
        // requirement — the adopted row has to bring the server's clock with
        // it, or this path strands the marker where the other one does not.
        MessageModel model;
        const QString me = "@josh:server";
        model.appendEvent(makeMessageEvent("$theirs", "@alice:server", "hi",
                                           1'700'000'000'000), me);
        model.appendLocalEcho("local-1", "reply", QString(), me);

        model.appendEvent(makeMessageEvent("$mine", me.toStdString(), "reply",
                                           1'700'000'000'900), me);
        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(model.newestServerTimestampMs(), qint64(1'700'000'000'900));
    }

    void testUnsentEchoAloneLeavesNothingToMarkRead()
    {
        // A room whose only loaded row is an echo that has not landed. 0 is
        // the answer every caller already treats as "nothing to mark", which
        // is right: claiming to have read a message the server has never
        // heard of would move the marker on a timestamp no other client can
        // agree with.
        MessageModel model;
        model.appendLocalEcho("local-1", "first words", QString(),
                              QStringLiteral("@josh:server"));
        QCOMPARE(model.newestServerTimestampMs(), qint64(0));
    }

    // ── Send payloads (net/MessageContent.h) ─────────────────────────

    void testEditKeepsTheOriginalsMsgtype()
    {
        namespace mc = bsfchat::client::msgcontent;
        const auto c = mc::edit("$t", "m.emote", "waves", {}, {});
        QCOMPARE(QString::fromStdString(c["msgtype"].get<std::string>()), QString("m.emote"));
        QCOMPARE(QString::fromStdString(c["m.new_content"]["msgtype"].get<std::string>()),
                 QString("m.emote"));
        QCOMPARE(QString::fromStdString(c["m.new_content"]["body"].get<std::string>()),
                 QString("waves"));
        QCOMPARE(QString::fromStdString(c["body"].get<std::string>()), QString("* waves"));
        QCOMPARE(QString::fromStdString(c["m.relates_to"]["rel_type"].get<std::string>()),
                 QString("m.replace"));
    }

    void testEditRefusesMedia()
    {
        // An m.replace carries no url/info; the server folds m.new_content in
        // as the content, so editing an image used to destroy it.
        namespace mc = bsfchat::client::msgcontent;
        for (const char* t : {"m.image", "m.file", "m.audio", "m.video", "m.location"})
            QVERIFY2(mc::edit("$t", t, "x", {}, {}).is_null(), t);
        QVERIFY(mc::isEditableMsgtype("m.notice"));
        QVERIFY(!mc::isEditableMsgtype("m.image"));
    }

    void testThreadReplyCarriesFormattedBodyAndMentions()
    {
        namespace mc = bsfchat::client::msgcontent;
        const auto c = mc::threadReply("$root", "hi @Al", "hi <a>@Al</a>",
                                       {"@al:s", "@room"});
        QCOMPARE(QString::fromStdString(c["formatted_body"].get<std::string>()),
                 QString("hi <a>@Al</a>"));
        QCOMPARE(QString::fromStdString(c["format"].get<std::string>()),
                 QString("org.matrix.custom.html"));
        QCOMPARE(c["m.mentions"]["user_ids"].size(), std::size_t(1));
        QVERIFY(c["m.mentions"]["room"].get<bool>());
        QCOMPARE(QString::fromStdString(c["m.relates_to"]["rel_type"].get<std::string>()),
                 QString("m.thread"));
    }

    void testTxnIdsAreUniqueAcrossPrefixes()
    {
        namespace mc = bsfchat::client::msgcontent;
        QSet<QString> seen;
        for (int i = 0; i < 200; ++i) {
            // The counter is shared, so even the same prefix in the same
            // millisecond cannot repeat.
            QVERIFY(!seen.contains(mc::nextTxnId(u"m")));
            seen.insert(mc::nextTxnId(u"m"));
        }
    }

    void testForwardEscapesNamesAndAttributes()
    {
        namespace mc = bsfchat::client::msgcontent;
        const auto c = mc::forward("hello", {}, "#<b>chan</b>", "Eve</b><img src=x>",
                                   "https://s", "!r", "$e");
        const QString html = QString::fromStdString(c["formatted_body"].get<std::string>());
        QVERIFY(!html.contains("<img"));
        QVERIFY(html.contains("&lt;img src=x&gt;"));
        QVERIFY(html.contains("originally by @Eve&lt;/b&gt;"));
        QVERIFY(html.contains("bsfchat://message/"));
        const QString plain = QString::fromStdString(c["body"].get<std::string>());
        QVERIFY(plain.startsWith("Forwarded from #<b>chan</b> — originally by @"));
        QVERIFY(plain.endsWith("\n> hello"));
    }

    // ── Markdown rules stay out of code and links (review 2026-12, #7/#8) ──

    void testMarkdownLeavesCodeAlone()
    {
        const QString block = MarkdownParser::toHtml("```\n#include <x>\nint *a, *b;\n```");
        QVERIFY2(!block.contains("bsfchat://channel"), qPrintable(block));
        QVERIFY2(!block.contains("<i>"), qPrintable(block));
        QVERIFY(block.contains("#include &lt;x&gt;"));
        const QString span = MarkdownParser::toHtml("see `[x](http://y)` and `#general`");
        QVERIFY2(!span.contains("<a "), qPrintable(span));
        QVERIFY(span.contains("[x](http://y)"));
    }

    void testMarkdownLinkHrefIsNotReprocessed()
    {
        const QString a = MarkdownParser::toHtml("[docs](https://x.com/?#top)");
        QVERIFY2(a.contains("href=\"https://x.com/?#top\""), qPrintable(a));
        QCOMPARE(a.count("<a "), 1);
        const QString b = MarkdownParser::toHtml("[w](https://e.org/wiki/a*b*c_(d))");
        QVERIFY2(a.count("<i>") == 0 && !b.contains("<i>"), qPrintable(b));
        QVERIFY2(b.contains("href=\"https://e.org/wiki/a*b*c_(d)\""), qPrintable(b));
    }

    void testMarkdownAsterisksNeedFlanking()
    {
        for (const char* literal : {"use *.cpp and *.h", "2*3*4", "int *a, *b;"}) {
            const QString out = MarkdownParser::toHtml(QString::fromUtf8(literal));
            QVERIFY2(!out.contains("<i>"), qPrintable(out));
            QCOMPARE(out.count('*'), QString::fromUtf8(literal).count('*'));
        }
        QVERIFY(MarkdownParser::toHtml("an *italic* word").contains("<i>italic</i>"));
        QVERIFY(MarkdownParser::toHtml("~~gone~~").contains("<s>gone</s>"));
        QVERIFY(MarkdownParser::toHtml("__under__").contains("<u>under</u>"));
    }

    void testMarkdownChannelWordBoundary()
    {
        const QString nums = MarkdownParser::toHtml("issue #12 colour #fff and #5865f2");
        QVERIFY2(!nums.contains("bsfchat://channel"), qPrintable(nums));
        // Hex-letter words are channel names, not colours.
        for (const char* w : {"bad", "ace", "decade", "facade"}) {
            const QString out = MarkdownParser::toHtml(QStringLiteral("see #%1").arg(QLatin1String(w)));
            QVERIFY2(out.contains(QStringLiteral("bsfchat://channel/%1\"").arg(QLatin1String(w))),
                     qPrintable(out));
        }
        const QString fr = MarkdownParser::toHtml(QString::fromUtf8("see #général now"));
        QVERIFY2(fr.contains(QString::fromUtf8("bsfchat://channel/général\"")), qPrintable(fr));
        QVERIFY(MarkdownParser::toHtml("join #dev-chat").contains("bsfchat://channel/dev-chat\""));
    }

    void testBareUrlsAreLinked()
    {
        const QString out = MarkdownParser::toHtml("look: https://example.com/a_(b). ok");
        QVERIFY2(out.contains("<a href=\"https://example.com/a_(b)\""), qPrintable(out));
        QVERIFY(out.contains("</a>. ok"));
        const QString angle = MarkdownParser::toHtml("<https://example.com/x>");
        QVERIFY2(angle.contains("href=\"https://example.com/x\""), qPrintable(angle));
        // A notice keeps its asterisks but its link works.
        const QString notice = MarkdownParser::plainToLinkedHtml("*bot* says https://x.org");
        QVERIFY(notice.contains("*bot*"));
        QVERIFY(notice.contains("<a href=\"https://x.org\""));
        // And a plain message with a URL takes the rich path.
        MessageModel model;
        model.appendEvent(makeMessageEvent("$u", "@a:s", "see https://x.org"), "@me:s");
        QVERIFY(!model.data(model.index(0), MessageModel::PlainBodyRole).toBool());
        QVERIFY(model.data(model.index(0), MessageModel::FormattedBodyRole).toString()
                    .contains("href=\"https://x.org\""));
    }

    void testSpoilerSyntaxRendersASpoiler()
    {
        const QString out = MarkdownParser::toHtml("a ||secret|| b");
        QVERIFY2(out.contains("<span data-mx-spoiler>secret</span>"), qPrintable(out));
        QVERIFY(!MarkdownParser::toHtml("a || b || c").contains("data-mx-spoiler"));
    }

    // ── Scroll-back: reactions, tombstones, reply quotes (#1-#3) ────────

    void testReactionToScrolledBackMessageIsApplied()
    {
        MessageModel model;
        const QString me = "@me:s";
        model.appendEvent(makeMessageEvent("$new", "@a:s", "new", 5000), me);
        // The reaction (newer) arrives before its target (older page).
        model.appendEvent(makeReactionEvent("$r1", me.toStdString(), "$old", "👍"), me);
        model.ingestHistoryEvents({makeMessageEvent("$old", "@a:s", "old", 1000)}, me);
        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(model.data(model.index(0), MessageModel::EventIdRole).toString(), QString("$old"));
        const auto reactions = model.data(model.index(0), MessageModel::ReactionsRole).toList();
        QCOMPARE(reactions.size(), 1);
        QCOMPARE(model.ownReactionEventId("$old", "👍", me), QString("$r1"));
    }

    void testRedactedStashedReactionStaysGone()
    {
        MessageModel model;
        const QString me = "@me:s";
        model.appendEvent(makeMessageEvent("$new", "@a:s", "new", 5000), me);
        model.appendEvent(makeReactionEvent("$r1", "@b:s", "$old", "👍"), me);
        model.appendEvent(makeRedactionEvent("$x", "@b:s", "$r1"), me);
        // Scroll-back replays the reaction itself too.
        model.ingestHistoryEvents({makeMessageEvent("$old", "@a:s", "old", 1000),
                                   makeReactionEvent("$r1", "@b:s", "$old", "👍")}, me);
        QVERIFY(model.data(model.index(0), MessageModel::ReactionsRole).toList().isEmpty());
    }

    void testDeletedMessageDoesNotComeBackOnScrollBack()
    {
        MessageModel model;
        const QString me = "@me:s";
        model.appendEvent(makeMessageEvent("$new", "@a:s", "new", 5000), me);
        // The redaction is in a newer page than its target.
        model.appendEvent(makeRedactionEvent("$x", "@a:s", "$old"), me);
        auto tomb = makeMessageEvent("$old", "@a:s", "", 1000);
        tomb.content.data = nlohmann::json::object();
        auto stale = makeMessageEvent("$old2", "@a:s", "still here", 1100);
        model.appendEvent(makeRedactionEvent("$y", "@a:s", "$old2"), me);
        model.ingestHistoryEvents({tomb, stale}, me);
        QCOMPARE(model.rowCount(), 1);
        // A tombstone is not a row on any path.
        QVERIFY(!MessageModel::rendersAsRow(tomb));
        MessageModel live;
        live.appendEvent(tomb, me);
        QCOMPARE(live.rowCount(), 0);
    }

    void testReplyQuoteFillsWhenTargetArrivesLater()
    {
        MessageModel model;
        const QString me = "@me:s";
        auto reply = makeMessageEvent("$b", "@bob:s", "answer", 5000);
        reply.content.data["m.relates_to"] = {{"m.in_reply_to", {{"event_id", "$a"}}}};
        model.appendEvent(reply, me);
        QCOMPARE(model.data(model.index(0), MessageModel::ReplyPreviewRole).toString(), QString());
        QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
        model.ingestHistoryEvents({makeMessageEvent("$a", "@alice:s", "question", 1000)}, me);
        QCOMPARE(model.data(model.index(1), MessageModel::ReplyPreviewRole).toString(),
                 QString("question"));
        QCOMPARE(model.data(model.index(1), MessageModel::ReplyToSenderRole).toString(),
                 QString("alice"));
        QVERIFY(changed.count() > 0);

        // An edit of the target refreshes the quote; deleting it clears it.
        model.appendEvent(makeEditEvent("$e", "@alice:s", "$a", "better question"), me);
        QCOMPARE(model.data(model.index(1), MessageModel::ReplyPreviewRole).toString(),
                 QString("better question"));
        model.appendEvent(makeRedactionEvent("$x", "@alice:s", "$a"), me);
        QCOMPARE(model.data(model.index(0), MessageModel::ReplyPreviewRole).toString(), QString());
    }

    void testReplyQuoteResolvesWithinOnePage()
    {
        MessageModel model;
        const QString me = "@me:s";
        model.appendEvent(makeMessageEvent("$z", "@a:s", "latest", 9000), me);
        auto reply = makeMessageEvent("$b", "@bob:s", "answer", 5000);
        reply.content.data["m.relates_to"] = {{"m.in_reply_to", {{"event_id", "$a"}}}};
        model.ingestHistoryEvents({makeMessageEvent("$a", "@alice:s", "question", 1000), reply}, me);
        QCOMPARE(model.data(model.index(1), MessageModel::ReplyPreviewRole).toString(),
                 QString("question"));
        // Same through a cached window.
        MessageModel cached;
        cached.ingestCachedWindow({reply, makeMessageEvent("$a", "@alice:s", "question", 1000)}, me);
        const int row = cached.indexForEventId("$b");
        QCOMPARE(cached.data(cached.index(row), MessageModel::ReplyPreviewRole).toString(),
                 QString("question"));
    }

    // ── Spoilers never reach a plain-text preview (#14) ─────────────────

    void testSpoilerPreviewsHideTheText()
    {
        MessageModel model;
        const QString me = "@me:s";
        auto sp = makeMessageEvent("$s", "@a:s", "[spoiler] the butler", 1000);
        sp.content.data["format"] = "org.matrix.custom.html";
        sp.content.data["formatted_body"] = "<span data-mx-spoiler>the butler</span>";
        model.appendEvent(sp, me);
        auto reply = makeMessageEvent("$r", "@b:s", "no way", 2000);
        reply.content.data["m.relates_to"] = {{"m.in_reply_to", {{"event_id", "$s"}}}};
        model.appendEvent(reply, me);
        const QString quote = model.data(model.index(1), MessageModel::ReplyPreviewRole).toString();
        QVERIFY2(!quote.contains("butler") && quote.contains("[spoiler]"), qPrintable(quote));
        QVERIFY(!model.eventPreview("$s").value("body").toString().contains("butler"));
        QVERIFY(!model.data(model.index(0), MessageModel::PreviewBodyRole).toString()
                     .contains("butler"));
        QCOMPARE(model.data(model.index(1), MessageModel::PreviewBodyRole).toString(),
                 QString("no way"));
        QVERIFY(!model.searchMessages("butler").isEmpty()); // found by body…
        QVERIFY(!model.searchMessages("butler").first().toMap().value("body")
                     .toString().contains("butler")); // …but not shown
        // Editing it keeps it a spoiler.
        QCOMPARE(model.editableBody("$s"), QString("||the butler||"));
        QCOMPARE(model.editableBody("$r"), QString("no way"));
    }

    // ── Sender-written user anchors are canonicalised (#12) ─────────────

    void testUserAnchorRelabelledWithoutMentions()
    {
        MessageModel model;
        auto ev = makeMessageEvent("$m", "@mallory:s", "hi", 1000);
        ev.content.data["format"] = "org.matrix.custom.html";
        ev.content.data["formatted_body"] =
            "<a href=\"bsfchat://user/%40mallory%3As\">@Ad\nmin</a> says hi";
        model.appendEvent(ev, "@me:s");
        const QString html = model.data(model.index(0), MessageModel::FormattedBodyRole).toString();
        QVERIFY2(!html.contains("Ad"), qPrintable(html));
        QVERIFY2(html.contains("@mallory:s"), qPrintable(html));
    }

    // ── Repaint what moved (#13) ────────────────────────────────────────

    void testDiscardRepaintsTheRowThatMovesUp()
    {
        MessageModel model;
        const QString me = "@me:s";
        model.appendEvent(makeMessageEvent("$a", "@a:s", "one", 1000), me);
        model.appendLocalEcho("l1", "mine", QString(), me);
        model.appendEvent(makeMessageEvent("$b", "@a:s", "two", 2000), me);
        model.failLocalEcho("l1", "nope");
        QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
        QSignalSpy discarded(&model, &MessageModel::localEchoDiscarded);
        model.discardLocalEcho("l1");
        QCOMPARE(discarded.count(), 1);
        bool repainted = false;
        for (const auto& args : changed) {
            const auto roles = args.at(2).value<QList<int>>();
            if (args.at(0).toModelIndex().row() == 1 && roles.contains(MessageModel::ShowSenderRole))
                repainted = true;
        }
        QVERIFY(repainted);
    }

    void testEditRepaintsRevealedBody()
    {
        MessageModel model;
        const QString me = "@me:s";
        model.appendEvent(makeMessageEvent("$a", "@a:s", "one", 1000), me);
        QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
        model.appendEvent(makeEditEvent("$e", "@a:s", "$a", "two"), me);
        bool revealed = false;
        for (const auto& args : changed)
            revealed |= args.at(2).value<QList<int>>().contains(MessageModel::RevealedBodyRole);
        QVERIFY(revealed);
    }

    // ── Unsent messages: adoption and retry (#5/#6) ─────────────────────

    void testFailedEchoIsAdoptedBySyncCopy()
    {
        MessageModel model;
        const QString me = "@me:s";
        model.appendLocalEcho("l1", "hello", QString(), me);
        model.failLocalEcho("l1", "timeout");
        QSignalSpy reconciled(&model, &MessageModel::localEchoReconciled);
        model.appendEvent(makeMessageEvent("$h", me.toStdString(), "hello", 1000), me);
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.data(model.index(0), MessageModel::DeliveryStateRole).toInt(),
                 int(MessageModel::DeliveryConfirmed));
        QCOMPARE(reconciled.count(), 1);
        QCOMPARE(reconciled.first().first().toString(), QString("l1"));
    }

    void testSendingEchoWinsOverFailedOne()
    {
        MessageModel model;
        const QString me = "@me:s";
        model.appendLocalEcho("l1", "hi", QString(), me);
        model.failLocalEcho("l1", "refused");
        model.appendLocalEcho("l2", "hi", QString(), me);
        model.appendEvent(makeMessageEvent("$h", me.toStdString(), "hi", 1000), me);
        QCOMPARE(model.data(model.index(0), MessageModel::DeliveryStateRole).toInt(),
                 int(MessageModel::DeliveryFailed));
        QCOMPARE(model.data(model.index(1), MessageModel::EventIdRole).toString(), QString("$h"));
    }

    void testRequeueMovesEchoToTheEndAsSending()
    {
        MessageModel model;
        const QString me = "@me:s";
        model.appendLocalEcho("l1", "retry me", QString(), me);
        model.failLocalEcho("l1", "x");
        model.appendEvent(makeMessageEvent("$b", "@a:s", "after", 2000), me);
        QVERIFY(model.requeueLocalEcho("l1"));
        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(model.data(model.index(1), MessageModel::LocalIdRole).toString(), QString("l1"));
        QCOMPARE(model.data(model.index(1), MessageModel::DeliveryStateRole).toInt(),
                 int(MessageModel::DeliverySending));
        QVERIFY(model.data(model.index(1), MessageModel::FailureReasonRole).toString().isEmpty());
    }

    void testCachedWindowGoesAboveUnsentEchoes()
    {
        MessageModel model;
        const QString me = "@me:s";
        model.appendLocalEcho("l1", "unsent", QString(), me);
        model.failLocalEcho("l1", "x");
        model.appendLocalEcho("l2", "landed", QString(), me);
        model.ingestCachedWindow({makeMessageEvent("$a", "@a:s", "older", 1000),
                                  makeMessageEvent("$l", me.toStdString(), "landed", 1500)}, me);
        QCOMPARE(model.rowCount(), 3);
        QCOMPARE(model.data(model.index(0), MessageModel::EventIdRole).toString(), QString("$a"));
        QCOMPARE(model.data(model.index(1), MessageModel::LocalIdRole).toString(), QString("l1"));
        QCOMPARE(model.data(model.index(2), MessageModel::EventIdRole).toString(), QString("$l"));
    }

    // ── Local echo for every send kind ───────────────────────────────

    void testEchoRendersOwnMarkdownImmediately()
    {
        MessageModel model;
        const QString me = "@josh:server";
        model.appendLocalEcho("l1", "**bold**", QString(), me);
        const QString html = model.data(model.index(0), MessageModel::FormattedBodyRole).toString();
        QVERIFY2(html.contains("<b>bold</b>"), qPrintable(html));
        QVERIFY(!model.data(model.index(0), MessageModel::PlainBodyRole).toBool());
    }

    void testEmoteEchoKeepsItsMsgtype()
    {
        MessageModel model;
        model.appendLocalEcho("l1", "*waves*", QString(), "@josh:server", {}, {},
                              QStringLiteral("m.emote"));
        QCOMPARE(model.data(model.index(0), MessageModel::MsgtypeRole).toString(),
                 QString("m.emote"));
        // Not markdown: an /me keeps its asterisks.
        QVERIFY(!model.data(model.index(0), MessageModel::FormattedBodyRole)
                     .toString().contains("<i>"));
        const auto p = model.localEchoPayload("l1");
        QCOMPARE(p.value("msgtype").toString(), QString("m.emote"));
    }

    void testReplyEchoResolvesTheQuote()
    {
        MessageModel model;
        const QString me = "@josh:server";
        model.appendEvent(makeMessageEvent("$a", "@alice:server", "original"), me);
        model.appendLocalEcho("l1", "answer", QString(), me, "$a");
        QCOMPARE(model.data(model.index(1), MessageModel::ReplyToEventIdRole).toString(),
                 QString("$a"));
        QCOMPARE(model.data(model.index(1), MessageModel::ReplyPreviewRole).toString(),
                 QString("original"));
        QCOMPARE(model.localEchoPayload("l1").value("replyToEventId").toString(),
                 QString("$a"));
    }

    void testLocalEditShowsAtOnceAndRollsBackOnFailure()
    {
        MessageModel model;
        const QString me = "@josh:server";
        model.appendEvent(makeMessageEvent("$m", me.toStdString(), "teh"), me);
        QVERIFY(model.applyLocalEdit("e1", "$m", "the", QString()));
        QCOMPARE(model.data(model.index(0), MessageModel::BodyRole).toString(), QString("the"));
        QVERIFY(model.data(model.index(0), MessageModel::EditedRole).toBool());

        QString failed;
        QCOMPARE(model.failLocalEdit("e1", &failed), QString("$m"));
        QCOMPARE(failed, QString("the"));
        QCOMPARE(model.data(model.index(0), MessageModel::BodyRole).toString(), QString("teh"));
        QVERIFY(!model.data(model.index(0), MessageModel::EditedRole).toBool());
        QVERIFY(model.failLocalEdit("unknown").isEmpty());
    }

    void testLocalEditIsReplacedByTheServersCopy()
    {
        // The /sync copy lands on the server's version, so edit history lists
        // the real previous text once, not the echoed text.
        MessageModel model;
        const QString me = "@josh:server";
        model.appendEvent(makeMessageEvent("$m", me.toStdString(), "teh"), me);
        model.applyLocalEdit("e1", "$m", "the", QString());
        model.appendEvent(makeEditEvent("$edit", me.toStdString(), "$m", "the"), me);
        QCOMPARE(model.data(model.index(0), MessageModel::BodyRole).toString(), QString("the"));
        // A late failure report for the same txn finds nothing to roll back.
        QVERIFY(model.failLocalEdit("e1").isEmpty());
        QCOMPARE(model.data(model.index(0), MessageModel::BodyRole).toString(), QString("the"));
    }

    void testSpoilerIsHiddenUntilRevealed()
    {
        MessageModel model;
        auto ev = makeMessageEvent("$s", "@alice:server", "[spoiler] Snape");
        ev.content.data["format"] = "org.matrix.custom.html";
        ev.content.data["formatted_body"] = "<span data-mx-spoiler>Snape</span>";
        model.appendEvent(ev, "@josh:server");
        const QString shown = model.data(model.index(0), MessageModel::FormattedBodyRole).toString();
        QVERIFY2(!shown.contains("Snape"), qPrintable(shown));
        QVERIFY(shown.contains("bsfchat://spoiler"));
        QVERIFY(model.data(model.index(0), MessageModel::RevealedBodyRole).toString().contains("Snape"));
        QVERIFY(model.roleNames().value(MessageModel::RevealedBodyRole) == "revealedBody");
    }

    void testSearchQuerySplitsFromFilters()
    {
        using bsfchat::client::parseSearchQuery;
        auto q = parseSearchQuery("deploy from:@alice:s.example notes FROM:bob");
        QCOMPARE(q.term, QString("deploy notes"));
        QCOMPARE(q.fromTokens, QStringList({"@alice:s.example", "bob"}));
        // A bare "from:" is text, and a term-less query has an empty term.
        QCOMPARE(parseSearchQuery("from: x").term, QString("from: x"));
        QVERIFY(parseSearchQuery("from:bob").term.isEmpty());
        QVERIFY(parseSearchQuery("plain").fromTokens.isEmpty());
    }

    void testPinnedToEndIsMeasuredFromTheContentOrigin()
    {
        using bsfchat::client::isPinnedToEnd;
        // MessageView._jumpToEnd() assigns `originY + contentHeight - height`
        // — that IS the end of the content. So the pinned test has to be
        // handed `contentY - originY`, and the view now does.
        //
        // originY is 0 until a back-pagination prepends rows, at which point
        // Qt moves it by the height of everything it inserted. Feeding the
        // raw contentY then reports "not at the end" at the exact position
        // the jump just produced — and since the read marker rides on that
        // answer, a channel the user has scrolled back through stops being
        // marked read at all.
        const double contentHeight = 5000, viewport = 700, originY = -3200;
        const double atEnd = originY + contentHeight - viewport;
        QVERIFY(isPinnedToEnd(contentHeight, atEnd - originY, viewport, 160));
        QVERIFY(!isPinnedToEnd(contentHeight, atEnd, viewport, 160));
    }

    void testContentYPastTheEndIsNotPinned()
    {
        using bsfchat::client::isPinnedToEnd;
        // A contentY parked PAST the valid end is what layout churn
        // produces (an image resolves its size and contentHeight shrinks
        // under a contentY already at the old end). A one-sided test calls
        // that "at the bottom" and latches a position the view can never
        // reach, after which every auto-scroll agrees there is nothing to
        // do. Just inside the band is tolerated; well past it is not.
        QVERIFY(isPinnedToEnd(1000, 840, 200, 80));    // 40px past, tolerated
        QVERIFY(!isPinnedToEnd(1000, 1500, 200, 80));  // far past, rejected
    }

    void testChooseRestoreTargetFallsBackToEnd()
    {
        using namespace bsfchat::client;
        using Kind = RestoreTarget::Kind;
        // Empty model.
        QCOMPARE(chooseRestoreTarget(0, 3).kind, Kind::End);
        // No divider resolved.
        QCOMPARE(chooseRestoreTarget(10, -1).kind, Kind::End);
        // Row 0 is indistinguishable from "top of the loaded history".
        QCOMPARE(chooseRestoreTarget(10, 0).kind, Kind::End);
        // Stale anchor from a bigger model.
        QCOMPARE(chooseRestoreTarget(10, 10).kind, Kind::End);
        QCOMPARE(chooseRestoreTarget(10, 99).kind, Kind::End);
        // A real unread run does get honoured — the point of the divider.
        QCOMPARE(chooseRestoreTarget(10, 4), (RestoreTarget{Kind::Row, 4}));
    }

    void testPositionPolicyLeavesScrolledUpUserAlone()
    {
        using namespace bsfchat::client;
        // THE invariant: a user who scrolled away from the end is never
        // dragged back by content arriving.
        QCOMPARE(positionPolicyForModelChange(false, false, false, false),
                 PositionPolicy::Preserve);
        // Pinned to the end → follow it.
        QCOMPARE(positionPolicyForModelChange(false, false, true, false),
                 PositionPolicy::FollowEnd);
        // Just sent a message → follow even from a non-bottom position.
        QCOMPARE(positionPolicyForModelChange(false, false, false, true),
                 PositionPolicy::FollowEnd);
        // Fresh room context → run initial placement.
        QCOMPARE(positionPolicyForModelChange(true, false, false, false),
                 PositionPolicy::Reenter);
    }

    void testBackPaginationNeverMovesTheUser()
    {
        using namespace bsfchat::client;
        // Prepends win over every other reason to move. A user who scrolled
        // far enough up to trigger back-pagination must not be thrown to the
        // bottom by the batch they asked for — not by the pin, not by the
        // send latch, and not by an entry window that happens to still be
        // open when the page lands.
        QCOMPARE(positionPolicyForModelChange(false, true, true, true),
                 PositionPolicy::Preserve);
        QCOMPARE(positionPolicyForModelChange(true, true, true, true),
                 PositionPolicy::Preserve);
    }

    void testOwnMessagesAreNeverUnread()
    {
        MessageModel model;
        const QString me = "@josh:server";
        model.appendEvent(makeMessageEvent("$read", "@alice:server", "old", 1000),
                          me);
        model.appendEvent(makeMessageEvent("$mine1", "@josh:server", "hi", 2000),
                          me);
        model.appendEvent(makeMessageEvent("$mine2", "@josh:server", "there", 3000),
                          me);

        // The plain scan still reports the user's own message — that is what
        // it is for, and what the divider used to be built from.
        QCOMPARE(model.firstEventIdAfterTs(1000), QStringLiteral("$mine1"));
        // The unread scan skips it: you have read what you just typed. With
        // nothing else after the marker there is no divider at all, so
        // re-entry falls through to the newest message.
        QVERIFY(model.firstUnreadEventIdAfterTs(1000).isEmpty());
        QCOMPARE(model.restoreIndexForDivider(
                     model.firstUnreadEventIdAfterTs(1000)), -1);
    }

    void testOwnMessagesAreSkippedNotTerminal()
    {
        MessageModel model;
        const QString me = "@josh:server";
        model.appendEvent(makeMessageEvent("$read", "@alice:server", "old", 1000), me);
        model.appendEvent(makeMessageEvent("$mine", "@josh:server", "hi", 2000), me);
        model.appendEvent(makeMessageEvent("$theirs", "@alice:server", "yo", 3000), me);
        model.appendEvent(makeMessageEvent("$later", "@bob:server", "hey", 4000), me);

        // Somebody else's message that landed AFTER yours is still unread
        // and is what the divider belongs above — so own messages have to be
        // skipped over, not treated as the end of the scan.
        QCOMPARE(model.firstUnreadEventIdAfterTs(1000), QStringLiteral("$theirs"));
        QCOMPARE(model.restoreIndexForDivider(QStringLiteral("$theirs")), 2);
    }

    void testRestoreIndexRejectsForeignAndBoundaryAnchors()
    {
        MessageModel model;
        const QString me = "@josh:server";
        for (int i = 0; i < 4; ++i) {
            model.appendEvent(makeMessageEvent("$ev" + std::to_string(i),
                                                "@alice:server", "m",
                                                1000 + i * 10),
                              me);
        }
        // Empty anchor → scroll to the end.
        QCOMPARE(model.restoreIndexForDivider(QString()), -1);
        // An anchor left over from ANOTHER server's model isn't in this one.
        // This is the exact shape of the stale state a server switch used to
        // carry across, and -1 is what turns it back into "scroll to end".
        QCOMPARE(model.restoreIndexForDivider(QStringLiteral("$from-other-room")), -1);
        // Row 0 is not distinguishable from the top of loaded history.
        QCOMPARE(model.restoreIndexForDivider(QStringLiteral("$ev0")), -1);
        // A genuine mid-history anchor survives.
        QCOMPARE(model.restoreIndexForDivider(QStringLiteral("$ev2")), 2);
    }

    void testServerSwitchBackLandsAtEndAfterOwnMessages()
    {
        // The reported repro, at model level: a channel read to the end,
        // then a screenful of the user's own messages, then leave and come
        // back. Both the fresh marker and the stale one must resolve to
        // "no divider" so re-entry scrolls to the newest message.
        MessageModel model;
        const QString me = "@josh:server";
        const qint64 readTo = 1000;
        model.appendEvent(makeMessageEvent("$old", "@alice:server", "hi", readTo), me);
        for (int i = 0; i < 12; ++i) {
            model.appendEvent(makeMessageEvent("$mine" + std::to_string(i),
                                                "@josh:server", "spam",
                                                2000 + i * 10),
                              me);
        }

        // Fresh marker: the view rolled it forward while parked at the
        // bottom, so re-entry re-reads it and there is nothing after it.
        const qint64 fresh = model.newestServerTimestampMs();
        QCOMPARE(fresh, static_cast<qint64>(2110));
        QVERIFY(model.firstUnreadEventIdAfterTs(fresh).isEmpty());
        QCOMPARE(model.restoreIndexForDivider(
                     model.firstUnreadEventIdAfterTs(fresh)), -1);

        // STALE marker — the state the old code was actually in, because the
        // snapshot was frozen at first entry and a server switch never
        // refreshed it. It must STILL resolve to the end, because everything
        // past it is the user's own writing.
        QVERIFY(model.firstUnreadEventIdAfterTs(readTo).isEmpty());
        QCOMPARE(model.restoreIndexForDivider(
                     model.firstUnreadEventIdAfterTs(readTo)), -1);

        // And the policy for that entry is Reenter, which is what routes it
        // through restoreIndexForDivider in the first place.
        QCOMPARE(model.scrollPolicy(/*contextChanged=*/true, false, true, false),
                 static_cast<int>(bsfchat::client::PositionPolicy::Reenter));
    }

    void testGenuineUnreadFromOthersStillAnchorsTheDivider()
    {
        // The guard against "fixing" the bug by always scrolling to the end:
        // messages that arrived from other people while the user was away
        // must still park them at the first one.
        MessageModel model;
        const QString me = "@josh:server";
        model.appendEvent(makeMessageEvent("$a", "@alice:server", "1", 1000), me);
        model.appendEvent(makeMessageEvent("$b", "@josh:server", "2", 2000), me);
        model.appendEvent(makeMessageEvent("$c", "@alice:server", "3", 3000), me);
        model.appendEvent(makeMessageEvent("$d", "@alice:server", "4", 4000), me);

        const QString anchor = model.firstUnreadEventIdAfterTs(2000);
        QCOMPARE(anchor, QStringLiteral("$c"));
        QCOMPARE(model.restoreIndexForDivider(anchor), 2);
    }

    void testScrollGeometryAnswersAreModelIndependent()
    {
        // WHY THIS MATTERS, in one sentence: MessageView cannot ask these
        // questions through the ListView's own `model` property, because
        // that property read segfaults when it happens during
        // QQuickItemView::setModel() — so it asks through
        // ServerConnection's messageModel, which mid-switch may already be
        // the INCOMING server's model. Asking the "wrong" model is only
        // safe while the answer cannot depend on which model was asked.
        MessageModel empty;
        MessageModel populated;
        for (int i = 0; i < 40; ++i) {
            populated.appendEvent(makeMessageEvent("$p" + std::to_string(i),
                                                    "@alice:server", "m",
                                                    1000 + i * 10),
                                  "@josh:server");
        }
        QCOMPARE(empty.rowCount(), 0);
        QCOMPARE(populated.rowCount(), 40);

        const double geometry[][4] = {
            {1000, 800, 200, 80},   // exactly at the end
            {1000, 760, 200, 80},   // inside the band
            {1000, 700, 200, 80},   // scrolled up
            {1000, 1500, 200, 80},  // parked past the end
            {120, 0, 200, 80},      // shorter than the viewport
            {0, 0, 200, 80},        // nothing laid out yet
        };
        for (const auto& g : geometry) {
            QCOMPARE(empty.isPinnedToEnd(g[0], g[1], g[2], g[3]),
                     populated.isPinnedToEnd(g[0], g[1], g[2], g[3]));
        }

        // Whole truth table, both models.
        for (int bits = 0; bits < 16; ++bits) {
            const bool a = bits & 1, b = bits & 2, c = bits & 4, d = bits & 8;
            QCOMPARE(empty.scrollPolicy(a, b, c, d),
                     populated.scrollPolicy(a, b, c, d));
        }
        for (int bits = 0; bits < 8; ++bits) {
            const bool a = bits & 1, b = bits & 2, c = bits & 4;
            QCOMPARE(empty.followEndAfterContentYSample(a, b, c),
                     populated.followEndAfterContentYSample(a, b, c));
        }
        QCOMPARE(empty.geometryChangePolicy(true),
                 populated.geometryChangePolicy(true));
        QCOMPARE(empty.geometryChangePolicy(false),
                 populated.geometryChangePolicy(false));
    }

    // ── Content that resolves its size AFTER being positioned ────────────
    //
    // The mechanism behind all three scroll reports: the view is placed
    // correctly, and THEN a video card learns its real dimensions, an image
    // resolves, a link preview appears, or the window resizes and every text
    // delegate re-wraps. contentHeight grows under a contentY that was right
    // a frame ago. The position was never wrong when it was set — it went
    // stale — which is why a better-timed one-shot jump could never fix it.
    //
    // What made that unrecoverable was that the pin was re-derived from the
    // geometry on every contentY tick, including the ticks layout itself
    // produces from half-updated triples. One bad sample cleared the pin, and
    // with the model unchanged nothing ever set it back.

    void testLayoutDrivenScrollNeverRevokesFollowIntent()
    {
        using bsfchat::client::followEndAfterContentYSample;
        // A video card grows, contentHeight jumps, and the sample taken
        // mid-reflow says "not at the end". That is layout talking, not the
        // user, and it must not unpin the view.
        QCOMPARE(followEndAfterContentYSample(true, /*userDriven=*/false,
                                              /*liveAtEnd=*/false), true);
        // Same tick shape while the user is deliberately scrolled up: still
        // nothing to say, and in particular it must not RE-pin them.
        QCOMPARE(followEndAfterContentYSample(false, false, true), false);
    }

    void testUserScrollDoesRevokeFollowIntent()
    {
        using bsfchat::client::followEndAfterContentYSample;
        // The other direction, which matters just as much: when the input
        // really is the user's, the live geometry is the answer.
        QCOMPARE(followEndAfterContentYSample(true, /*userDriven=*/true,
                                              /*liveAtEnd=*/false), false);
        // And dragging back down to the end re-pins them.
        QCOMPARE(followEndAfterContentYSample(false, true, true), true);
    }

    void testViewportResizeFollowsIntentBothWays()
    {
        using namespace bsfchat::client;
        // Exiting fullscreen video resizes the window: the model does not
        // change, so no model-change path fires at all. Pinned before →
        // pinned after.
        QCOMPARE(positionPolicyForGeometryChange(true), PositionPolicy::FollowEnd);
        // Scrolled up before → a resize must not be an excuse to move them.
        QCOMPARE(positionPolicyForGeometryChange(false), PositionPolicy::Preserve);
    }

    void testFollowIntentSurvivesARunOfLateGrowth()
    {
        using namespace bsfchat::client;
        // The full repro as a sequence: placed at the end, then a video card
        // reports its real height in three steps. Each step produces a
        // layout-driven contentY tick whose live sample is "not at the end"
        // (the content grew beneath us), and each step asks the policy what
        // to do. The intent must survive every one of them, and the answer
        // must stay FollowEnd — otherwise the chase stops and the view is
        // left short of the bottom, which is exactly what the user saw.
        bool followEnd = true;
        const double viewport = 600.0;
        double contentHeight = 2000.0;
        double contentY = contentHeight - viewport;   // placed at the end

        for (const double growth : {180.0, 240.0, 90.0}) {
            contentHeight += growth;                  // card resolves bigger
            const bool live = isPinnedToEnd(contentHeight, contentY, viewport, 80);
            QVERIFY(!live);                           // genuinely short now
            followEnd = followEndAfterContentYSample(followEnd, false, live);
            QVERIFY2(followEnd, "layout-driven growth revoked the pin");
            QCOMPARE(positionPolicyForModelChange(false, false, followEnd, false),
                     PositionPolicy::FollowEnd);
            contentY = contentHeight - viewport;      // the chase re-pins
        }
        QVERIFY(isPinnedToEnd(contentHeight, contentY, viewport, 80));
    }

    void testDeliberatelyScrolledUpUserSurvivesTheSameRun()
    {
        using namespace bsfchat::client;
        // Mirror image, and the invariant that must never regress: the user
        // scrolled up, then the same video card grows. Nothing may move them.
        bool followEnd = false;                       // revoked by a real drag
        const double viewport = 600.0;
        double contentHeight = 2000.0;
        const double contentY = 400.0;                // well up the history

        for (const double growth : {180.0, 240.0, 90.0}) {
            contentHeight += growth;
            const bool live = isPinnedToEnd(contentHeight, contentY, viewport, 80);
            followEnd = followEndAfterContentYSample(followEnd, false, live);
            QVERIFY2(!followEnd, "layout-driven growth re-pinned a scrolled-up user");
            QCOMPARE(positionPolicyForModelChange(false, false, followEnd, false),
                     PositionPolicy::Preserve);
            QCOMPARE(positionPolicyForGeometryChange(followEnd),
                     PositionPolicy::Preserve);
        }
    }

    void testScrollQueriesDoNotRepaint()
    {
        // These run on every contentY change and every content-height
        // reflow. A repaint from a position query would relayout the very
        // delegates whose heights the query is about — feeding the layout
        // flap that made scroll position unstable in the first place.
        MessageModel model;
        const QString me = "@josh:server";
        for (int i = 0; i < 5; ++i) {
            model.appendEvent(makeMessageEvent("$s" + std::to_string(i),
                                                "@alice:server", "m",
                                                1000 + i * 10),
                              me);
        }
        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        model.isPinnedToEnd(1000, 800, 200, 80);
        model.scrollPolicy(false, false, true, false);
        model.restoreIndexForDivider(QStringLiteral("$s2"));
        model.firstUnreadEventIdAfterTs(1000);
        QCOMPARE(rowsTouched(spy), 0);
    }

    // ── Voice roster (util/VoiceRoster.h + RoomListModel) ────────────────
    //
    // The defect: join a voice channel from two machines, leave from one, and
    // the channel row kept showing its member badge — with no name ever shown
    // beside it. The server was right the whole time (the newest m.call.member
    // for the leaver said active:false).
    //
    // Two mechanisms, both client-side. The count came from
    // `members.size()` of whatever the 5 s /voice/members poll last returned,
    // stored as a standalone integer; and the sidebar reads a QVariantList
    // SNAPSHOT (ServerConnection::m_categorizedRooms) that was only rebuilt at
    // the end of a /sync pass, so an async poll reply could never reach it.
    // Leaving stopped the poll, so the last number written was the one from
    // while the user was still in the call, and it stuck.
    //
    // The fix makes the roster the only stored thing and derives the count from
    // it, so the two cannot disagree; and derives the roster from m.call.member
    // room state during sync, so it is published by the rebuild that already
    // runs there. These cover the rule itself.

private:
    static bsfchat::client::VoiceParticipant participant(const QString& uid,
                                                          qint64 joinedAt = 0)
    {
        bsfchat::client::VoiceParticipant p;
        p.userId = uid;
        p.joinedAt = joinedAt;
        return p;
    }
private slots:

    void testVoiceRosterMembershipIsTheActiveFlag()
    {
        using namespace bsfchat::client;
        VoiceRoster roster;
        QVERIFY(applyCallMember(roster, participant("@josh:t"), true));
        QCOMPARE(roster.size(), 1);
        // The SAME user going inactive is a removal, not a second row and not
        // a row that lingers with active=false. There is no tombstone state
        // for a count to accidentally include.
        QVERIFY(applyCallMember(roster, participant("@josh:t"), false));
        QCOMPARE(roster.size(), 0);
    }

    void testVoiceRosterEmptiesWhenTheLastParticipantLeaves()
    {
        using namespace bsfchat::client;
        // THE regression: the screenshot showed a "1" badge on a channel
        // nobody was in. An empty roster is the only representation of that
        // state, so the badge (sized from the roster) cannot survive it.
        VoiceRoster roster;
        applyCallMember(roster, participant("@josh:t", 100), true);
        applyCallMember(roster, participant("@ana:t", 200), true);
        QCOMPARE(roster.size(), 2);
        applyCallMember(roster, participant("@ana:t", 200), false);
        QCOMPARE(roster.size(), 1);
        applyCallMember(roster, participant("@josh:t", 100), false);
        QVERIFY(roster.isEmpty());
    }

    void testVoiceRosterRemoteLeaveRemovesOnlyThatUser()
    {
        using namespace bsfchat::client;
        // Explicitly the remote case: the owner called out that the count has
        // to be right when SOMEONE ELSE leaves, not just the local user. The
        // rule is per-user by construction — there is no "am I the local
        // user" branch anywhere in it.
        VoiceRoster roster;
        applyCallMember(roster, participant("@josh:t", 100), true);
        applyCallMember(roster, participant("@ana:t", 200), true);
        applyCallMember(roster, participant("@bo:t", 300), true);
        QVERIFY(applyCallMember(roster, participant("@ana:t", 200), false));
        QCOMPARE(roster.size(), 2);
        QCOMPARE(roster[0].userId, QStringLiteral("@josh:t"));
        QCOMPARE(roster[1].userId, QStringLiteral("@bo:t"));
    }

    void testVoiceRosterRepeatedStateReportsNoChange()
    {
        using namespace bsfchat::client;
        // The no-flicker property. The 5 s poll and re-delivered state events
        // re-assert the same membership constantly; each of those must report
        // "nothing changed" so the caller skips the repaint and the sidebar
        // snapshot rebuild. Without this the participant list would rebuild
        // (and visibly restart its animations) twelve times a minute.
        VoiceRoster roster;
        QVERIFY(applyCallMember(roster, participant("@josh:t", 100), true));
        QVERIFY(!applyCallMember(roster, participant("@josh:t", 100), true));
        QVERIFY(!applyCallMember(roster, participant("@josh:t", 100), true));
        // A leave for somebody who was never here is equally a no-op — the
        // server re-sends an inactive m.call.member on every reap sweep.
        QVERIFY(!applyCallMember(roster, participant("@ghost:t"), false));
        QCOMPARE(roster.size(), 1);
    }

    void testVoiceRosterReportsChangeWhenOnlyAFlagMoves()
    {
        using namespace bsfchat::client;
        // Counterpart to the above: muting is NOT a no-op, or the mic-off
        // glyph would never appear until somebody joined or left.
        VoiceRoster roster;
        applyCallMember(roster, participant("@josh:t", 100), true);
        auto muted = participant("@josh:t", 100);
        muted.muted = true;
        QVERIFY(applyCallMember(roster, muted, true));
        QCOMPARE(roster.size(), 1);
        QVERIFY(roster[0].muted);
    }

    void testVoiceRosterOrderIsStableAcrossPolls()
    {
        using namespace bsfchat::client;
        // Join order, ties by user id. Events arrive in whatever order the
        // sync batch happens to carry them, so an unsorted roster would
        // reshuffle the visible list on every update.
        VoiceRoster a;
        applyCallMember(a, participant("@bo:t", 300), true);
        applyCallMember(a, participant("@josh:t", 100), true);
        applyCallMember(a, participant("@ana:t", 200), true);

        VoiceRoster b;
        applyCallMember(b, participant("@ana:t", 200), true);
        applyCallMember(b, participant("@bo:t", 300), true);
        applyCallMember(b, participant("@josh:t", 100), true);

        QCOMPARE(a, b);
        QCOMPARE(a[0].userId, QStringLiteral("@josh:t"));
        QCOMPARE(a[1].userId, QStringLiteral("@ana:t"));
        QCOMPARE(a[2].userId, QStringLiteral("@bo:t"));
    }

    void testRoomListVoiceCountIsDerivedFromTheRoster()
    {
        using namespace bsfchat::client;
        // The model-level version of the same invariant: there is no setter
        // for the count, so no code path can leave it disagreeing with the
        // list. (There used to be — updateVoiceMemberCount — and that is
        // exactly what the poll wrote a stale number into.)
        RoomListModel model;
        const QString room = QStringLiteral("!voice:t");
        model.ensureRoom(room);
        model.updateVoiceState(room, true);

        QCOMPARE(model.voiceMemberCount(room), 0);
        model.applyCallMember(room, participant("@josh:t", 100), true);
        model.applyCallMember(room, participant("@ana:t", 200), true);
        QCOMPARE(model.voiceMemberCount(room), 2);
        QCOMPARE(model.voiceMembers(room).size(), 2);

        model.applyCallMember(room, participant("@ana:t", 200), false);
        model.applyCallMember(room, participant("@josh:t", 100), false);
        QCOMPARE(model.voiceMemberCount(room), 0);
        QVERIFY(model.voiceMembers(room).isEmpty());

        const int row = 0;
        QCOMPARE(model.data(model.index(row),
                            RoomListModel::VoiceMemberCountRole).toInt(), 0);
        QVERIFY(model.data(model.index(row),
                           RoomListModel::VoiceMembersRole).toList().isEmpty());
    }

    void testRoomListVoiceRosterRepaintsOnlyOnRealChange()
    {
        using namespace bsfchat::client;
        RoomListModel model;
        const QString room = QStringLiteral("!voice:t");
        model.ensureRoom(room);
        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);

        QVERIFY(model.applyCallMember(room, participant("@josh:t", 100), true));
        QCOMPARE(spy.count(), 1);
        // Re-delivery of identical state: no signal, no rebuild, no flicker.
        QVERIFY(!model.applyCallMember(room, participant("@josh:t", 100), true));
        QCOMPARE(spy.count(), 1);
        QVERIFY(model.applyCallMember(room, participant("@josh:t", 100), false));
        QCOMPARE(spy.count(), 2);
    }

    void testVoiceRosterReachesTheSidebarSnapshot()
    {
        using namespace bsfchat::client;
        // The sidebar does not read the model directly — it reads the
        // QVariantList this builds. A roster that updates the model but never
        // makes it into here is invisible, which is the half of the defect
        // that hid the participant NAMES.
        RoomListModel model;
        const QString room = QStringLiteral("!voice:t");
        model.ensureRoom(room);
        model.updateVoiceState(room, true);
        model.applyCallMember(room, participant("@ana:t", 200), true);

        auto groups = model.getCategoriesWithChannels();
        QCOMPARE(groups.size(), 1);
        auto channels = groups[0].toMap().value(QStringLiteral("channels")).toList();
        QCOMPARE(channels.size(), 1);
        auto ch = channels[0].toMap();
        QCOMPARE(ch.value(QStringLiteral("voiceMemberCount")).toInt(), 1);
        auto members = ch.value(QStringLiteral("voiceMembers")).toList();
        QCOMPARE(members.size(), 1);
        QCOMPARE(members[0].toMap().value(QStringLiteral("user_id")).toString(),
                 QStringLiteral("@ana:t"));

        // …and empties there too, not just in the model.
        model.applyCallMember(room, participant("@ana:t", 200), false);
        channels = model.getCategoriesWithChannels()[0].toMap()
                       .value(QStringLiteral("channels")).toList();
        ch = channels[0].toMap();
        QCOMPARE(ch.value(QStringLiteral("voiceMemberCount")).toInt(), 0);
        QVERIFY(ch.value(QStringLiteral("voiceMembers")).toList().isEmpty());
    }

    // Equal sortOrders: the sidebar order must be a total order (name, then
    // id), or std::sort's unstable path past 16 items reshuffles the list on
    // every rebuild.
    void testEqualSortOrdersSortByNameThenId()
    {
        RoomListModel model;
        const QString cat = QStringLiteral("!cat:t");
        model.ensureRoom(cat);
        model.updateRoomType(cat, QStringLiteral("category"));
        model.updateRoomName(cat, QStringLiteral("Cat"));
        QStringList expected;
        // Inserted in reverse so model order is not the answer.
        for (int i = 29; i >= 0; --i) {
            const QString id = QStringLiteral("!r%1:t").arg(i);
            const QString name = QStringLiteral("chan-%1").arg(i, 2, 10, QLatin1Char('0'));
            model.ensureRoom(id);
            model.updateRoomName(id, name);
            model.updateParentId(id, cat);
            model.updateSortOrder(id, 0);
        }
        // Same name, different ids: the id decides.
        model.ensureRoom(QStringLiteral("!zz:t"));
        model.updateRoomName(QStringLiteral("!zz:t"), QStringLiteral("chan-00"));
        model.updateParentId(QStringLiteral("!zz:t"), cat);
        for (int i = 0; i < 30; ++i) {
            const QString name = QStringLiteral("chan-%1").arg(i, 2, 10, QLatin1Char('0'));
            expected << name;
            if (i == 0) expected << name;
        }
        const auto groups = model.getCategoriesWithChannels();
        QCOMPARE(groups.size(), 1);
        const auto channels = groups[0].toMap().value(QStringLiteral("channels")).toList();
        QStringList names;
        for (const auto& c : channels) names << c.toMap().value("displayName").toString();
        QCOMPARE(names, expected);
        QCOMPARE(channels[0].toMap().value("roomId").toString(), QStringLiteral("!r0:t"));
        QCOMPARE(channels[1].toMap().value("roomId").toString(), QStringLiteral("!zz:t"));
    }

    // ── Last-opened channel per server (util/ChannelRestore.h) ───────────
    //
    // The defect: switching to a server showed "Pick a channel" instead of the
    // channel that server was last on. The memory existed and was even keyed
    // per server — but the only thing that ever READ it was a one-shot QML
    // hook on the room model's rowsInserted, which fires while a server's
    // channel list first populates and therefore never again. Nothing ran on
    // the server-SWITCH path at all, so only the server that happened to be
    // syncing at launch got restored.
    //
    // These cover the selection rule, including the two cases that make a
    // naive "just fall back to the first channel" fix wrong.

private:
    static QVector<bsfchat::client::ChannelRestoreCandidate> threeChannels()
    {
        return {
            {QStringLiteral("!general:t"), false, false},
            {QStringLiteral("!random:t"),  false, false},
            {QStringLiteral("!lounge:t"),  true,  false},
        };
    }
private slots:

    void testRestoresTheRememberedChannel()
    {
        using namespace bsfchat::client;
        using Outcome = ChannelRestoreChoice::Outcome;
        const auto c = chooseChannelToRestore(QStringLiteral("!random:t"),
                                              threeChannels(), true);
        QCOMPARE(c.outcome, Outcome::Remembered);
        QCOMPARE(c.roomId, QStringLiteral("!random:t"));
    }

    void testRestoreFallsBackWhenTheRememberedChannelIsGone()
    {
        using namespace bsfchat::client;
        using Outcome = ChannelRestoreChoice::Outcome;
        // Deleted, or we lost VIEW_CHANNEL on it — either way the room list
        // no longer contains it (pruneRoomsNotIn drops inaccessible rooms), so
        // both look the same from here, and both must land somewhere real
        // rather than on the empty state.
        const auto c = chooseChannelToRestore(QStringLiteral("!deleted:t"),
                                              threeChannels(), true);
        QCOMPARE(c.outcome, Outcome::Fallback);
        QCOMPARE(c.roomId, QStringLiteral("!general:t"));
    }

    void testRestoreWaitsRatherThanFallingBackBeforeSyncLands()
    {
        using namespace bsfchat::client;
        using Outcome = ChannelRestoreChoice::Outcome;
        // The trap in the obvious fix. Before the initial sync, "the
        // remembered channel isn't in the list" means "it hasn't arrived",
        // not "it's gone". Falling back here would open the wrong channel AND
        // — because opening a channel is what writes the memory — overwrite
        // the remembered one, losing it permanently.
        QCOMPARE(chooseChannelToRestore(QStringLiteral("!general:t"), {}, false).outcome,
                 Outcome::Wait);
        // Partial list that doesn't contain it yet: still wait.
        const QVector<ChannelRestoreCandidate> partial{
            {QStringLiteral("!random:t"), false, false}};
        QCOMPARE(chooseChannelToRestore(QStringLiteral("!general:t"), partial, false).outcome,
                 Outcome::Wait);
        // Once sync has landed, the same input is a real answer.
        QCOMPARE(chooseChannelToRestore(QStringLiteral("!general:t"), partial, true),
                 (ChannelRestoreChoice{Outcome::Fallback, QStringLiteral("!random:t")}));
    }

    void testRestoreNeverOpensAVoiceChannelOrACategory()
    {
        using namespace bsfchat::client;
        using Outcome = ChannelRestoreChoice::Outcome;
        // Restoring into voice would put the microphone on the network the
        // instant the app opens. A category is not a destination at all.
        const QVector<ChannelRestoreCandidate> channels{
            {QStringLiteral("!cat:t"),    false, true},
            {QStringLiteral("!lounge:t"), true,  false},
            {QStringLiteral("!general:t"), false, false},
        };
        QCOMPARE(chooseChannelToRestore(QString(), channels, true),
                 (ChannelRestoreChoice{Outcome::Fallback, QStringLiteral("!general:t")}));
        // A remembered channel that has since become a voice channel falls
        // back rather than dropping the user into a call.
        QCOMPARE(chooseChannelToRestore(QStringLiteral("!lounge:t"), channels, true),
                 (ChannelRestoreChoice{Outcome::Fallback, QStringLiteral("!general:t")}));
    }

    void testRestoreOpensNothingWhenThereIsNoTextChannel()
    {
        using namespace bsfchat::client;
        using Outcome = ChannelRestoreChoice::Outcome;
        const QVector<ChannelRestoreCandidate> voiceOnly{
            {QStringLiteral("!cat:t"),    false, true},
            {QStringLiteral("!lounge:t"), true,  false},
        };
        // Sync has landed and there is genuinely nowhere to go: the empty
        // state is correct here, and must be distinguishable from "wait".
        QCOMPARE(chooseChannelToRestore(QString(), voiceOnly, true).outcome,
                 Outcome::Nothing);
        QCOMPARE(chooseChannelToRestore(QString(), voiceOnly, false).outcome,
                 Outcome::Wait);
    }

    void testRoomListRestoreChoiceUsesDisplayOrderAndLosesInaccessibleRooms()
    {
        using namespace bsfchat::client;
        using Outcome = ChannelRestoreChoice::Outcome;
        RoomListModel model;
        // The container rows go FIRST, so "skip containers" is load-bearing
        // rather than an accident of ordering — a fallback that just took
        // row 0 would hand back a category here, and the user would land on
        // something that isn't a channel at all.
        model.updateRoomType(QStringLiteral("!cat:t"), QStringLiteral("category"));
        model.updateRoomType(QStringLiteral("!space:t"), QStringLiteral("m.space"));
        model.ensureRoom(QStringLiteral("!general:t"));
        model.ensureRoom(QStringLiteral("!secret:t"));

        // Remembered and present.
        QCOMPARE(model.restoreChoice(QStringLiteral("!secret:t"), true),
                 (ChannelRestoreChoice{Outcome::Remembered, QStringLiteral("!secret:t")}));

        // Losing VIEW_CHANNEL on it is expressed as the room leaving the
        // model — the same prune that runs on the first sync of a session.
        model.pruneRoomsNotIn({QStringLiteral("!general:t"),
                               QStringLiteral("!cat:t"),
                               QStringLiteral("!space:t")});
        QCOMPARE(model.restoreChoice(QStringLiteral("!secret:t"), true),
                 (ChannelRestoreChoice{Outcome::Fallback, QStringLiteral("!general:t")}));
    }

    // Audit 3: the fallback is the first text channel IN THE SIDEBAR, not
    // the first room the server happened to send.
    void testRoomListRestoreFallbackFollowsSidebarOrder()
    {
        using namespace bsfchat::client;
        using Outcome = ChannelRestoreChoice::Outcome;
        RoomListModel model;
        model.ensureRoom(QStringLiteral("!random:t"));
        model.ensureRoom(QStringLiteral("!welcome:t"));
        model.updateSortOrder(QStringLiteral("!random:t"), 5);
        model.updateSortOrder(QStringLiteral("!welcome:t"), 1);
        QCOMPARE(model.restoreChoice(QString(), true),
                 (ChannelRestoreChoice{Outcome::Fallback, QStringLiteral("!welcome:t")}));

        // Uncategorised channels are listed first, then each category's.
        model.updateRoomType(QStringLiteral("!cat:t"), QStringLiteral("category"));
        model.updateParentId(QStringLiteral("!welcome:t"), QStringLiteral("!cat:t"));
        QCOMPARE(model.restoreChoice(QString(), true),
                 (ChannelRestoreChoice{Outcome::Fallback, QStringLiteral("!random:t")}));
    }

    // ---- U-M16: the per-room member cache is bounded ------------------

    // The defect: m_roomMembers appended every m.room.member event forever, so
    // a room whose members change avatars all afternoon grew without limit
    // while every reader only ever wanted the current state.
    void testMemberCacheKeepsOnlyTheLatestEventPerUser()
    {
        QVector<bsfchat::RoomEvent> bucket;
        for (int i = 0; i < 50; ++i) {
            QCOMPARE(bsfchat::client::upsertMemberEvent(
                         bucket, makeMemberEvent("@alice:server",
                                                 "Alice " + std::to_string(i),
                                                 "join")),
                     i > 0);  // first is an append, the rest replace
        }
        QCOMPARE(bucket.size(), 1);
        QCOMPARE(QString::fromStdString(
                     bucket[0].content.data.value("displayname", "")),
                 QStringLiteral("Alice 49"));
    }

    // Bounded by the ROSTER, not by one entry: distinct users still each get a
    // slot, or the member list would show one person per room.
    void testMemberCacheKeepsOneEntryPerDistinctUser()
    {
        QVector<bsfchat::RoomEvent> bucket;
        bsfchat::client::upsertMemberEvent(
            bucket, makeMemberEvent("@alice:server", "Alice", "join"));
        bsfchat::client::upsertMemberEvent(
            bucket, makeMemberEvent("@bob:server", "Bob", "join"));
        bsfchat::client::upsertMemberEvent(
            bucket, makeMemberEvent("@alice:server", "Alice", "leave"));
        QCOMPARE(bucket.size(), 2);

        // The readers' rule — latest event per user — must survive the
        // collapse: alice's newest state is "leave", so she is not joined.
        QMap<QString, QString> membership;
        for (const auto& ev : bucket) {
            membership.insert(QString::fromStdString(*ev.state_key),
                              QString::fromStdString(
                                  ev.content.data.value("membership", "")));
        }
        QCOMPARE(membership.value(QStringLiteral("@alice:server")),
                 QStringLiteral("leave"));
        QCOMPARE(membership.value(QStringLiteral("@bob:server")),
                 QStringLiteral("join"));
    }

    // A member event without a state key names nobody. Storing it would be
    // pure growth: every reader keys on the state key and skips it.
    void testMemberCacheDropsEventsWithNoStateKey()
    {
        QVector<bsfchat::RoomEvent> bucket;
        bsfchat::RoomEvent anonymous;
        anonymous.type = std::string(bsfchat::event_type::kRoomMember);
        QCOMPARE(bsfchat::client::upsertMemberEvent(bucket, anonymous), false);
        QCOMPARE(bucket.size(), 0);
    }

    // ---- U-H2: the categorized-rooms snapshot compares by value ---------

    // rebuildCategorizedRooms() now returns early when the freshly built
    // QVariantList equals the one it last published, which is what stops the
    // whole sidebar delegate tree being destroyed and recreated once per sync.
    // That early return is only correct if QVariantList::operator== is a deep,
    // value-wise comparison of the nested maps and lists — an identity
    // comparison would never match two separately-built snapshots and the
    // guard would silently do nothing. Pin that assumption here.
    void testCategorizedRoomsSnapshotComparesByValue()
    {
        auto snapshot = [](const QString& voiceMemberName) {
            QVariantMap voiceRow{{QStringLiteral("user_id"), QStringLiteral("@alice:s")},
                                 {QStringLiteral("displayName"), voiceMemberName}};
            QVariantMap channel{{QStringLiteral("roomId"), QStringLiteral("!general:s")},
                                {QStringLiteral("lastMessageTime"), 1234},
                                {QStringLiteral("isVoice"), true},
                                {QStringLiteral("voiceMembers"), QVariantList{voiceRow}}};
            QVariantMap category{{QStringLiteral("categoryId"), QStringLiteral("!cat:s")},
                                 {QStringLiteral("channels"), QVariantList{channel}}};
            return QVariantList{category};
        };

        // Two independently built but structurally identical snapshots: this
        // is the sync-pass-that-changed-nothing case, and it must compare
        // equal all the way down through map → list → map.
        QVERIFY(snapshot(QStringLiteral("Alice")) == snapshot(QStringLiteral("Alice")));

        // A change buried three levels down — a voice participant's resolved
        // display name — must still register, or the sidebar would stop
        // repainting renames.
        QVERIFY(snapshot(QStringLiteral("Alice")) != snapshot(QStringLiteral("Alicia")));
    }

    // ---- U-M15: dataChanged carries the roles that moved ----------------

    // An empty role vector means "assume every role changed", which makes every
    // binding on the row re-evaluate. The update path only ever writes four
    // fields, so it must say so.
    void testMemberListUpdateNamesTheRolesItChanged()
    {
        MemberListModel model;
        model.processEvent(makeMemberEvent("@alice:server", "Alice", "join"));

        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        model.processEvent(makeMemberEvent("@alice:server", "Alicia", "join"));
        QCOMPARE(spy.count(), 1);

        const auto roles = spy.at(0).at(2).value<QList<int>>();
        QVERIFY(!roles.isEmpty());
        QVERIFY(roles.contains(MemberListModel::DisplayNameRole));
        QVERIFY(roles.contains(MemberListModel::AvatarUrlRole));
        QVERIFY(roles.contains(MemberListModel::MembershipRole));
        QVERIFY(roles.contains(MemberListModel::NicknameRole));
        // UserIdRole is the row's identity — it cannot change here, and
        // claiming it did would rebuild bindings keyed on it.
        QVERIFY(!roles.contains(MemberListModel::UserIdRole));
    }

    void testServerListUpdateNamesTheRolesItChanged()
    {
        ServerListModel model;
        model.addServer(QStringLiteral("Home"), QStringLiteral("https://a.example"));

        QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
        model.updateServer(0, QStringLiteral("Home 2"), QStringLiteral("https://b.example"));
        QCOMPARE(spy.count(), 1);

        const auto roles = spy.at(0).at(2).value<QList<int>>();
        QCOMPARE(roles.size(), 2);
        QVERIFY(roles.contains(ServerListModel::DisplayNameRole));
        QVERIFY(roles.contains(ServerListModel::ServerUrlRole));
        // The unread badge and the icon are not touched by a rename, so a
        // binding on either must not be torn down with it.
        QVERIFY(!roles.contains(ServerListModel::UnreadCountRole));
        QVERIFY(!roles.contains(ServerListModel::IconUrlRole));
    }
};

QTEST_MAIN(TestModels)
#include "test_models.moc"
