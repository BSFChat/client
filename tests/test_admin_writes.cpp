// Admin writes that are sent WHOLE from the local copy: the server role list,
// a channel override, the server's name/icon and its screen-share caps.
//
// Each used to be built from the last SYNCED copy, so a second edit made
// before the first one's sync echo silently undid the first (two quick
// "move down" clicks moved a role one step). They now apply locally at once
// (ServerConnection::beginPendingWrite), keep synced copies back while a write
// is in flight, and put the newest server copy back if the write is refused.
// The server-wide documents also follow latest-wins by origin_server_ts, like
// server roles always did.
//
// No server: MatrixClient's reply signals are public and emitted by hand, and
// sync responses go through the connection's real SyncLoop signal. Nothing
// here spins the event loop, so the PUTs the connection queues against the
// refused port never answer.

#include <QtTest/QtTest>
#include <QSignalSpy>
#include <QStandardPaths>

#include <bsfchat/Constants.h>
#include <bsfchat/MatrixTypes.h>
#include "model/BotAdminModel.h"  // ServerConnection exposes a BotAdminModel*
                                   // Q_PROPERTY; moc needs the complete type.
#include "net/MatrixClient.h"
#include "net/ServerConnection.h"
#include "net/SyncLoop.h"

namespace {
const auto kServer = QStringLiteral("http://127.0.0.1:1");
const auto kRoomA = QStringLiteral("!a:example.org");
const auto kRoomB = QStringLiteral("!b:example.org");
const auto kRoles = QString::fromUtf8(bsfchat::event_type::kServerRoles);
const auto kInfo = QString::fromUtf8(bsfchat::event_type::kServerInfo);
const auto kShare = QString::fromUtf8(bsfchat::event_type::kServerScreenShare);
const auto kPerms = QString::fromUtf8(bsfchat::event_type::kChannelPermissions);

bsfchat::RoomEvent stateEvent(const QString& type, const QString& stateKey,
                              const nlohmann::json& content, qint64 ts)
{
    bsfchat::RoomEvent ev;
    ev.type = type.toStdString();
    ev.state_key = stateKey.toStdString();
    ev.sender = "@admin:example.org";
    ev.content.data = content;
    ev.origin_server_ts = ts;
    return ev;
}

void deliver(ServerConnection& conn, const QString& room, const bsfchat::RoomEvent& ev,
             bool timeline = false)
{
    bsfchat::SyncResponse resp;
    resp.next_batch = "s1";
    auto& joined = resp.rooms.join[room.toStdString()];
    if (timeline) joined.timeline.events.push_back(ev);
    else joined.state.events.push_back(ev);
    auto* loop = conn.findChild<SyncLoop*>();
    QVERIFY2(loop, "the connection has no SyncLoop to deliver through");
    emit loop->syncCompleted(resp);
}

nlohmann::json role(const char* id, int position)
{
    return {{"id", id}, {"name", id}, {"color", "#36d6c7"}, {"position", position},
            {"permissions", "0x480f"}};
}

nlohmann::json rolesDoc(const std::vector<nlohmann::json>& roles)
{
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& r : roles) arr.push_back(r);
    nlohmann::json doc = nlohmann::json::object();
    doc["roles"] = arr;
    return doc;
}

QJsonArray toArray(const nlohmann::json& doc)
{
    return QJsonDocument::fromJson(QByteArray::fromStdString(doc.dump()))
        .object().value(QStringLiteral("roles")).toArray();
}

QStringList roleOrder(const ServerConnection& conn)
{
    QStringList out;
    for (const auto& v : conn.serverRoles()) out << v.toObject().value("id").toString();
    return out;
}

quint64 overrideAllow(const ServerConnection& conn, const QString& room, const QString& key)
{
    for (const auto& v : conn.channelOverrides(room)) {
        const auto m = v.toMap();
        if (m.value("target").toString() == key) return m.value("allowFlags").toULongLong();
    }
    return 0;
}
} // namespace

class TestAdminWrites : public QObject {
    Q_OBJECT

private slots:
    void initTestCase()
    {
        QStandardPaths::setTestModeEnabled(true);
        QCoreApplication::setOrganizationName(QStringLiteral("BSFChatTest"));
        QCoreApplication::setApplicationName(QStringLiteral("test_admin_writes"));
    }

    // The reported defect: the second edit is built from what the first one
    // wrote, not from the synced copy it replaced.
    void aSecondRoleEditBuildsOnTheFirst()
    {
        ServerConnection conn(kServer);
        deliver(conn, kRoomA, stateEvent(kRoles, {}, rolesDoc({role("a", 1), role("b", 2), role("c", 3)}), 100));
        QCOMPARE(roleOrder(conn), (QStringList{"a", "b", "c"}));

        conn.updateServerRoles(toArray(rolesDoc({role("b", 1), role("a", 2), role("c", 3)})));
        // Shown at once, so the next move starts from here.
        QCOMPARE(roleOrder(conn), (QStringList{"b", "a", "c"}));

        // The synced copy from before the write turns up again (another room's
        // copy, a slow sync): it must not put the old order back on screen.
        deliver(conn, kRoomB, stateEvent(kRoles, {}, rolesDoc({role("a", 1), role("b", 2), role("c", 3)}), 150));
        QCOMPARE(roleOrder(conn), (QStringList{"b", "a", "c"}));

        conn.updateServerRoles(toArray(rolesDoc({role("b", 1), role("c", 2), role("a", 3)})));
        QCOMPARE(roleOrder(conn), (QStringList{"b", "c", "a"}));

        emit conn.client()->stateEventSent(kRoomA, kRoles, QString());
        emit conn.client()->stateEventSent(kRoomA, kRoles, QString());
        QCOMPARE(roleOrder(conn), (QStringList{"b", "c", "a"}));

        // With nothing in flight, the echo applies normally again.
        deliver(conn, kRoomA, stateEvent(kRoles, {}, rolesDoc({role("b", 1), role("c", 2), role("a", 3), role("d", 4)}), 300));
        QCOMPARE(roleOrder(conn), (QStringList{"b", "c", "a", "d"}));
    }

    // Refused: back to what the server holds — and only once the LAST write in
    // flight has answered, because a later one carries the earlier edit too.
    void aRefusedRoleWriteRollsBackToTheServersCopy()
    {
        ServerConnection conn(kServer);
        deliver(conn, kRoomA, stateEvent(kRoles, {}, rolesDoc({role("a", 1), role("b", 2)}), 100));
        QSignalSpy failed(&conn, &ServerConnection::stateWriteFailed);

        conn.updateServerRoles(toArray(rolesDoc({role("a", 1), role("b", 2), role("new", 3)})));
        conn.updateServerRoles(toArray(rolesDoc({role("b", 1), role("a", 2), role("new", 3)})));

        emit conn.client()->stateEventError(kRoomA, kRoles, QString(), 403, QStringLiteral("no"));
        QCOMPARE(roleOrder(conn), (QStringList{"b", "a", "new"}));
        emit conn.client()->stateEventError(kRoomA, kRoles, QString(), 403, QStringLiteral("no"));
        QCOMPARE(roleOrder(conn), (QStringList{"a", "b"}));
        QCOMPARE(failed.count(), 2);
    }

    // A copy the server sent while the write was in flight is newer than the
    // one we started from; a refusal restores that one.
    void aRefusalRestoresTheNewestCopySeenWhileInFlight()
    {
        ServerConnection conn(kServer);
        deliver(conn, kRoomA, stateEvent(kRoles, {}, rolesDoc({role("a", 1)}), 100));
        conn.updateServerRoles(toArray(rolesDoc({role("a", 1), role("mine", 2)})));
        deliver(conn, kRoomA, stateEvent(kRoles, {}, rolesDoc({role("a", 1), role("theirs", 2)}), 200));
        QCOMPARE(roleOrder(conn), (QStringList{"a", "mine"}));
        emit conn.client()->stateEventError(kRoomA, kRoles, QString(), 409, QStringLiteral("conflict"));
        QCOMPARE(roleOrder(conn), (QStringList{"a", "theirs"}));
    }

    // Channel overrides: two toggles for one role keep both.
    void twoQuickOverrideTogglesKeepBoth()
    {
        ServerConnection conn(kServer);
        const auto key = QStringLiteral("role:mod");
        deliver(conn, kRoomA, stateEvent(kPerms, key, {{"allow", "0x0"}, {"deny", "0x0"}}, 100));

        // What ChannelSettings' apply() does: read the current override, set
        // one bit, write the whole override.
        conn.setChannelOverride(kRoomA, key, overrideAllow(conn, kRoomA, key) | 0x2, 0);
        conn.setChannelOverride(kRoomA, key, overrideAllow(conn, kRoomA, key) | 0x4, 0);
        QCOMPARE(overrideAllow(conn, kRoomA, key), quint64(0x6));

        // The first write's echo is held back while the second is in flight.
        deliver(conn, kRoomA, stateEvent(kPerms, key, {{"allow", "0x2"}, {"deny", "0x0"}}, 200));
        QCOMPARE(overrideAllow(conn, kRoomA, key), quint64(0x6));

        // Second refused, first accepted: what the server holds comes back.
        emit conn.client()->stateEventSent(kRoomA, kPerms, key);
        emit conn.client()->stateEventError(kRoomA, kPerms, key, 403, QStringLiteral("no"));
        QCOMPARE(overrideAllow(conn, kRoomA, key), quint64(0x2));
    }

    // The same override in another channel is a different document.
    void overridesInOtherChannelsAreNotHeldBack()
    {
        ServerConnection conn(kServer);
        const auto key = QStringLiteral("role:mod");
        conn.setChannelOverride(kRoomA, key, 0x2, 0);
        deliver(conn, kRoomB, stateEvent(kPerms, key, {{"allow", "0x8"}, {"deny", "0x0"}}, 100));
        QCOMPARE(overrideAllow(conn, kRoomB, key), quint64(0x8));
    }

    // Finding 6: a refused cap used to stay on screen as if it had saved.
    void aRefusedScreenShareCapIsRolledBack()
    {
        ServerConnection conn(kServer);
        deliver(conn, kRoomA, stateEvent(kShare, {}, {{"max_fps", 30}, {"max_quality", 3}}, 100));
        QCOMPARE(conn.maxScreenShareFps(), 30);
        QSignalSpy failed(&conn, &ServerConnection::stateWriteFailed);

        conn.setScreenSharePolicy(10, -1, -1, -1, true);
        QCOMPARE(conn.maxScreenShareFps(), 10);
        emit conn.client()->stateEventError(kRoomA, kShare, QString(), 403, QStringLiteral("no"));
        QCOMPARE(conn.maxScreenShareFps(), 30);
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.first().at(0).toString(), QStringLiteral("screen-share"));
    }

    // Latest-wins for the server-wide documents, whichever room carries them.
    void anOlderServerInfoCopyDoesNotWin()
    {
        ServerConnection conn(kServer);
        deliver(conn, kRoomA, stateEvent(kInfo, {}, {{"name", "New name"}}, 200));
        deliver(conn, kRoomB, stateEvent(kInfo, {}, {{"name", "Old name"}}, 100));
        QCOMPARE(conn.serverName(), QStringLiteral("New name"));
        deliver(conn, kRoomB, stateEvent(kInfo, {}, {{"name", "Newer"}}, 300));
        QCOMPARE(conn.serverName(), QStringLiteral("Newer"));
    }

    void anOlderScreenShareCopyDoesNotWin()
    {
        ServerConnection conn(kServer);
        deliver(conn, kRoomA, stateEvent(kShare, {}, {{"max_fps", 15}}, 200));
        deliver(conn, kRoomB, stateEvent(kShare, {}, {{"max_fps", 60}}, 100));
        QCOMPARE(conn.maxScreenShareFps(), 15);
    }

    // A cap changed while connected arrives in the timeline section; it used
    // to be read only from the state section, i.e. not until a restart.
    void aScreenShareChangeInTheTimelineApplies()
    {
        ServerConnection conn(kServer);
        deliver(conn, kRoomA, stateEvent(kShare, {}, {{"max_fps", 15}}, 100), true);
        QCOMPARE(conn.maxScreenShareFps(), 15);
    }

    // A rename shows at once and a refused one goes back.
    void aRefusedRenameIsRolledBack()
    {
        ServerConnection conn(kServer);
        deliver(conn, kRoomA, stateEvent(kInfo, {}, {{"name", "Ours"}}, 100));
        conn.updateServerName(QStringLiteral("Renamed"));
        QCOMPARE(conn.serverName(), QStringLiteral("Renamed"));
        emit conn.client()->stateEventError(kRoomA, kInfo, QString(), 403, QStringLiteral("no"));
        QCOMPARE(conn.serverName(), QStringLiteral("Ours"));
    }

    // Finding 7: a refused avatar change emitted nothing.
    void aRefusedAvatarChangeIsReported()
    {
        ServerConnection conn(kServer);
        QSignalSpy feedback(&conn, &ServerConnection::sendFeedback);
        emit conn.client()->avatarUrlUpdateFailed(QStringLiteral("too big"));
        QCOMPARE(feedback.count(), 1);
        QVERIFY(feedback.first().at(0).toString().contains(QStringLiteral("too big")));
        QCOMPARE(feedback.first().at(1).toString(), QStringLiteral("error"));
    }

    // Finding 8: the Bans tab shows the server's own list, so a user banned
    // while in no room this client synced is there to be unbanned.
    void theServersBanListIsMergedIntoTheBansTab()
    {
        ServerConnection conn(kServer);
        conn.refreshServerBans();
        QJsonArray page;
        page.append(QJsonObject{{"user_id", "@ghost:example.org"},
                                {"display_name", "Ghost"}, {"reason", "spam"}});
        emit conn.client()->serverBansPage(page, QString());
        const auto rows = conn.bannedMembers();
        QCOMPARE(rows.size(), 1);
        const auto row = rows.first().toMap();
        QCOMPARE(row.value("userId").toString(), QStringLiteral("@ghost:example.org"));
        QCOMPARE(row.value("displayName").toString(), QStringLiteral("Ghost"));
        QCOMPARE(row.value("reason").toString(), QStringLiteral("spam"));
    }

    // An old server answers 404 once and is not asked again.
    void anOldServerIsAskedForBansOnce()
    {
        ServerConnection conn(kServer);
        conn.refreshServerBans();
        emit conn.client()->serverBansFailed(404, QStringLiteral("not found"));
        conn.refreshServerBans();
        QJsonArray page;
        page.append(QJsonObject{{"user_id", "@ghost:example.org"}});
        emit conn.client()->serverBansPage(page, QString());  // not asked for
        QVERIFY(conn.bannedMembers().isEmpty());
    }

    // Finding 13: kick/ban/unban answered nothing. The real request goes to
    // the refused port, so the reply is a genuine failure.
    void aFailedKickIsReported()
    {
        ServerConnection conn(kServer);
        QSignalSpy feedback(&conn, &ServerConnection::sendFeedback);
        conn.kickMember(kRoomA, QStringLiteral("@bob:example.org"));
        QTRY_COMPARE_WITH_TIMEOUT(feedback.count(), 1, 10000);
        QVERIFY(feedback.first().at(0).toString().startsWith(QStringLiteral("Couldn't kick")));
        QCOMPARE(feedback.first().at(1).toString(), QStringLiteral("error"));
    }

    void aBanWithNowhereToSendItSaysSo()
    {
        ServerConnection conn(kServer);
        QSignalSpy feedback(&conn, &ServerConnection::sendFeedback);
        conn.banFromServer(QStringLiteral("@bob:example.org"));
        QCOMPARE(feedback.count(), 1);
        QVERIFY(feedback.first().at(0).toString().startsWith(QStringLiteral("Couldn't ban")));
    }

    void aFailedChannelMoveIsReported()
    {
        ServerConnection conn(kServer);
        QSignalSpy feedback(&conn, &ServerConnection::sendFeedback);
        conn.moveChannelToCategory(kRoomA, kRoomB);
        QTRY_COMPARE_WITH_TIMEOUT(feedback.count(), 1, 10000);
        QVERIFY(feedback.first().at(0).toString().startsWith(QStringLiteral("Could not move")));
    }
};

QTEST_GUILESS_MAIN(TestAdminWrites)
#include "test_admin_writes.moc"
