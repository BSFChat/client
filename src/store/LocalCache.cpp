#include "store/LocalCache.h"
#include "store/RoomTimelineCache.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QRegularExpression>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QStandardPaths>
#include <QUrl>

#include <nlohmann/json.hpp>

namespace {

// Meta keys. `owner_*` exist so a file that somehow ends up describing a
// different account (hash collision, a hand-copied profile directory) is
// wiped instead of silently resumed against the wrong server.
constexpr auto kMetaOwnerUser = "owner_user_id";
constexpr auto kMetaOwnerHost = "owner_homeserver";
constexpr auto kMetaSyncToken = "sync_token";
constexpr auto kMetaSyncTokenAt = "sync_token_at";

// One database file per (user, homeserver). The host prefix keeps the
// directory browsable; the digest carries the actual identity, including the
// user id, which is not filesystem-safe on its own (`@josh:host` has a colon,
// which Windows rejects outright).
QString cacheFileName(const QString& userId, const QString& homeserver)
{
    QString host = QUrl(homeserver).host();
    if (host.isEmpty()) host = homeserver;
    static const QRegularExpression unsafe(QStringLiteral("[^A-Za-z0-9._-]"));
    host.replace(unsafe, QStringLiteral("_"));
    host.truncate(48);

    const QByteArray digest = QCryptographicHash::hash(
        (homeserver + QChar(0x1f) + userId).toUtf8(),
        QCryptographicHash::Sha256).toHex().left(16);

    return host + QLatin1Char('-') + QString::fromLatin1(digest)
         + QStringLiteral(".sqlite");
}

} // namespace

LocalCache::LocalCache(QObject* parent)
    : QObject(parent)
{
    // Connection names are global to QSqlDatabase, so derive one per
    // instance: several ServerConnections (one per server) each own a cache
    // and would otherwise collide on a shared name.
    m_connectionName = QStringLiteral("bsfchat-localcache-0x%1")
                           .arg(reinterpret_cast<quintptr>(this), 0, 16);
}

LocalCache::~LocalCache()
{
    close();
}

bool LocalCache::isValidSyncToken(const QString& token)
{
    // TWO SPELLINGS, both accepted.
    //
    // This used to admit only "s" + decimal digits. The server now mints an
    // OPAQUE token ("t_" + 32 hex) so that next_batch stops being a server-wide
    // volume-and-timing oracle — the old form revealed the global stream head
    // to anyone who could call /sync.
    //
    // A validator that knows only the old spelling does not fail loudly here;
    // it fails silently and expensively. This guards both the write
    // (recordSync) and the read (open), so against a new server the token is
    // simply never persisted: a client holding an old s<N> resumes from that
    // ancient position on every launch, replaying an ever-widening window, and
    // a fresh client does a full initial sync every launch. Nothing errors, and
    // in-session polling keeps working because SyncLoop holds the token in
    // memory — so this is invisible until someone wonders why startup is slow.
    //
    // This widening is backward-compatible on its own and MUST ship before or
    // with the server change, never after it.
    //
    // Both arms are EXACT, and deliberately so. The token is compared as a
    // string — by the server, and by SyncBackoff's no-progress guard here —
    // so anything that re-spells it rather than rejecting it reads downstream
    // as forward progress. Hence: no trimming, no case folding, no accepting
    // a near-miss length. A token that does not match a shape we mint is not
    // repaired, it is refused.

    // Opaque form: "t_" + exactly 32 lowercase hex digits (34 total).
    // Validated by SHAPE ONLY — the client cannot and must not interpret the
    // contents.
    static constexpr int kOpaqueHexDigits = 32;
    if (token.startsWith(QLatin1String("t_"))) {
        if (token.size() != 2 + kOpaqueHexDigits) return false;
        for (int i = 2; i < token.size(); ++i) {
            const QChar c = token.at(i);
            const bool hex = (c >= QLatin1Char('0') && c <= QLatin1Char('9'))
                          || (c >= QLatin1Char('a') && c <= QLatin1Char('f'));
            if (!hex) return false;
        }
        return true;
    }

    // Legacy form: "s" + 1..19 decimal digits. The server still accepts this
    // on the way in for one release and never mints it any more, so this arm
    // exists only to carry a token persisted before the upgrade. 19 digits is
    // what an unsigned 64-bit stream position needs; the cap's job is to stop
    // a pathological stored value being handed back to the server.
    static constexpr int kMaxLegacyDigits = 19;
    if (token.size() >= 2 && token.size() <= 1 + kMaxLegacyDigits
        && token.at(0) == QLatin1Char('s')) {
        for (int i = 1; i < token.size(); ++i) {
            // Not QChar::isDigit(): that is Unicode-aware and would admit
            // e.g. Arabic-Indic digits from a corrupted cache file, which the
            // server would not parse as the position we think we are at.
            const QChar c = token.at(i);
            if (c < QLatin1Char('0') || c > QLatin1Char('9')) return false;
        }
        return true;
    }

    return false;
}

bool LocalCache::open(const QString& userId, const QString& homeserver)
{
    close();
    if (userId.isEmpty() || homeserver.isEmpty()) return false;

    const QString dir = QStandardPaths::writableLocation(
                            QStandardPaths::AppDataLocation)
                      + QStringLiteral("/cache");
    if (dir.isEmpty()) return false;
    if (!QDir().mkpath(dir)) {
        qWarning() << "LocalCache: cannot create" << dir << "— running without a cache";
        return false;
    }

    m_userId = userId;
    m_homeserver = homeserver;
    const QString path = dir + QLatin1Char('/') + cacheFileName(userId, homeserver);

    if (openAt(path)) return true;

    // A file we cannot open or whose schema we cannot establish is almost
    // always a truncated or malformed SQLite image (killed mid-write, full
    // disk, synced by a file-sharing tool). It holds nothing we can't
    // rebuild, so delete it and try once more before giving up.
    qWarning() << "LocalCache: unusable cache at" << path << "— recreating";
    close();
    QFile::remove(path);
    // The WAL and its index belong to the image just deleted; replayed
    // against a fresh file they would be at best ignored, at worst applied.
    QFile::remove(path + QStringLiteral("-wal"));
    QFile::remove(path + QStringLiteral("-shm"));
    if (openAt(path)) return true;

    qWarning() << "LocalCache: cache unavailable — falling back to full sync";
    close();
    return false;
}

bool LocalCache::openAt(const QString& path)
{
    auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName);
    db.setDatabaseName(path);
    if (!db.open()) {
        qWarning() << "LocalCache: open failed:" << db.lastError().text();
        return false;
    }
    m_path = path;
    configureConnection();
    if (!ensureSchema()) return false;

    m_open = true;

    // Guard against a file that describes a different identity. Cheap, and
    // the failure it prevents (resuming another account's token) is one of
    // the nastiest available.
    const QString owner = meta(QString::fromLatin1(kMetaOwnerUser));
    const QString host = meta(QString::fromLatin1(kMetaOwnerHost));
    if ((!owner.isEmpty() && owner != m_userId)
        || (!host.isEmpty() && host != m_homeserver)) {
        qWarning() << "LocalCache: cache belongs to" << owner << "@" << host
                   << "— discarding";
        clearAll();
    }
    setMeta(QString::fromLatin1(kMetaOwnerUser), m_userId);
    setMeta(QString::fromLatin1(kMetaOwnerHost), m_homeserver);

    m_syncToken = meta(QString::fromLatin1(kMetaSyncToken));
    m_syncTokenAt = meta(QString::fromLatin1(kMetaSyncTokenAt)).toLongLong();
    // A token we can't hand back safely is worse than none at all: the
    // server would answer position-0 incremental and the client would come
    // up with no room state. Drop it here, once, rather than making every
    // caller remember to check.
    if (!m_syncToken.isEmpty() && !isValidSyncToken(m_syncToken)) {
        qWarning() << "LocalCache: discarding malformed sync token";
        clearSyncToken();
    }
    return true;
}

void LocalCache::configureConnection()
{
    // Every write here runs on the GUI thread — recordSync after nearly every
    // /sync, recordTimeline at the start of a channel switch — and SQLite's
    // defaults (rollback journal, synchronous=FULL) put several fsyncs on
    // each commit. WAL with synchronous=NORMAL commits with no fsync at all
    // (the log is synced at checkpoints), and stays crash-safe: a power cut
    // can lose the last commits, never corrupt the file. For a cache that the
    // server can always rebuild — and whose sync token is written in the same
    // transaction as the state it belongs to — that is the right trade.
    //
    // Failures are not fatal: a file these cannot be applied to is either
    // fine on the defaults or unusable, and ensureSchema() decides which.
    QSqlQuery q(QSqlDatabase::database(m_connectionName, false));
    if (!q.exec(QStringLiteral("PRAGMA journal_mode=WAL")))
        qWarning() << "LocalCache: WAL unavailable:" << q.lastError().text();
    q.finish();
    if (!q.exec(QStringLiteral("PRAGMA synchronous=NORMAL")))
        qWarning() << "LocalCache: synchronous=NORMAL refused:" << q.lastError().text();
    // Only this process writes the file, one connection per cache, so a lock
    // can only be another instance of the app on the same profile. Wait a
    // little rather than failing the write outright.
    if (!q.exec(QStringLiteral("PRAGMA busy_timeout=2000")))
        qWarning() << "LocalCache: busy_timeout refused:" << q.lastError().text();
    q.finish();
}

bool LocalCache::ensureSchema()
{
    QSqlDatabase db = QSqlDatabase::database(m_connectionName, false);
    QSqlQuery q(db);

    if (!q.exec(QStringLiteral("PRAGMA user_version"))) {
        qWarning() << "LocalCache: user_version read failed:" << q.lastError().text();
        return false;
    }
    const int version = q.next() ? q.value(0).toInt() : -1;

    if (version != kSchemaVersion) {
        // Wipe rather than migrate. This is a cache: the server is always
        // able to rebuild it, and a migration bug here would corrupt the
        // one thing the resume path trusts.
        for (const auto& stmt : {
                 QStringLiteral("DROP TABLE IF EXISTS room_state"),
                 QStringLiteral("DROP TABLE IF EXISTS rooms"),
                 QStringLiteral("DROP TABLE IF EXISTS meta") }) {
            if (!q.exec(stmt)) {
                qWarning() << "LocalCache: schema reset failed:" << q.lastError().text();
                return false;
            }
        }
    }

    for (const auto& stmt : {
             QStringLiteral("CREATE TABLE IF NOT EXISTS meta ("
                            "  key TEXT PRIMARY KEY,"
                            "  value TEXT NOT NULL)"),
             QStringLiteral("CREATE TABLE IF NOT EXISTS rooms ("
                            "  room_id TEXT PRIMARY KEY,"
                            "  unread_count INTEGER NOT NULL DEFAULT 0)"),
             // state_key is NOT NULL with "" for the common no-key case:
             // SQLite treats NULLs as distinct in a primary key, so a
             // nullable column would let duplicate rows accumulate for
             // every m.room.name update instead of replacing.
             QStringLiteral("CREATE TABLE IF NOT EXISTS room_state ("
                            "  room_id TEXT NOT NULL,"
                            "  type TEXT NOT NULL,"
                            "  state_key TEXT NOT NULL DEFAULT '',"
                            "  json TEXT NOT NULL,"
                            "  PRIMARY KEY (room_id, type, state_key))"),
             // The newest slice of each room's TIMELINE, so a phone that is
             // killed every time it goes to the background does not come
             // back with every channel cold. `ordinal` is position within
             // the stored window, 0 = oldest, and it is what makes the
             // window come back in the order it went in — event ids carry
             // no order and origin_server_ts is a clock we do not control.
             QStringLiteral("CREATE TABLE IF NOT EXISTS timeline ("
                            "  room_id TEXT NOT NULL,"
                            "  ordinal INTEGER NOT NULL,"
                            "  json TEXT NOT NULL,"
                            "  PRIMARY KEY (room_id, ordinal))") }) {
        if (!q.exec(stmt)) {
            qWarning() << "LocalCache: schema create failed:" << q.lastError().text();
            return false;
        }
    }

    if (version != kSchemaVersion
        && !q.exec(QStringLiteral("PRAGMA user_version = %1").arg(kSchemaVersion))) {
        qWarning() << "LocalCache: user_version write failed:" << q.lastError().text();
        return false;
    }
    return true;
}

bool LocalCache::removeFilesFor(const QString& userId, const QString& homeserver)
{
    if (userId.isEmpty() || homeserver.isEmpty()) return true;
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
                      + QStringLiteral("/cache");
    const QString path = dir + QLatin1Char('/') + cacheFileName(userId, homeserver);
    bool ok = true;
    for (const QString& f : {path, path + QStringLiteral("-wal"), path + QStringLiteral("-shm")}) {
        if (QFile::exists(f) && !QFile::remove(f)) {
            qWarning() << "LocalCache: could not delete" << f;
            ok = false;
        }
    }
    return ok;
}

void LocalCache::close()
{
    m_open = false;
    m_path.clear();
    m_syncToken.clear();
    m_syncTokenAt = 0;
    if (QSqlDatabase::contains(m_connectionName)) {
        // The QSqlDatabase copy must go out of scope before
        // removeDatabase(), or Qt warns and leaks the connection.
        {
            auto db = QSqlDatabase::database(m_connectionName, false);
            if (db.isOpen()) db.close();
        }
        QSqlDatabase::removeDatabase(m_connectionName);
    }
}

void LocalCache::setMeta(const QString& key, const QString& value)
{
    if (!m_open) return;
    QSqlQuery q(QSqlDatabase::database(m_connectionName, false));
    q.prepare(QStringLiteral(
        "INSERT INTO meta (key, value) VALUES (?, ?) "
        "ON CONFLICT(key) DO UPDATE SET value = excluded.value"));
    q.addBindValue(key);
    q.addBindValue(value);
    if (!q.exec()) qWarning() << "LocalCache: meta write failed:" << q.lastError().text();
}

QString LocalCache::meta(const QString& key) const
{
    if (!m_open) return {};
    QSqlQuery q(QSqlDatabase::database(m_connectionName, false));
    q.prepare(QStringLiteral("SELECT value FROM meta WHERE key = ?"));
    q.addBindValue(key);
    if (!q.exec() || !q.next()) return {};
    return q.value(0).toString();
}

void LocalCache::cacheSyncToken(const QString& token)
{
    if (!m_open) return;
    if (!isValidSyncToken(token)) {
        // Never persist something we would refuse to read back.
        if (!token.isEmpty())
            qWarning() << "LocalCache: refusing to cache malformed sync token";
        return;
    }
    if (token == m_syncToken) return;
    m_syncToken = token;
    m_syncTokenAt = QDateTime::currentMSecsSinceEpoch();
    setMeta(QString::fromLatin1(kMetaSyncToken), m_syncToken);
    setMeta(QString::fromLatin1(kMetaSyncTokenAt), QString::number(m_syncTokenAt));
}

QString LocalCache::syncToken() const
{
    return m_syncToken;
}

qint64 LocalCache::syncTokenAgeMs() const
{
    if (m_syncToken.isEmpty() || m_syncTokenAt <= 0) return -1;
    return qMax<qint64>(0, QDateTime::currentMSecsSinceEpoch() - m_syncTokenAt);
}

void LocalCache::clearSyncToken()
{
    m_syncToken.clear();
    m_syncTokenAt = 0;
    if (!m_open) return;
    QSqlQuery q(QSqlDatabase::database(m_connectionName, false));
    q.prepare(QStringLiteral("DELETE FROM meta WHERE key IN (?, ?)"));
    q.addBindValue(QString::fromLatin1(kMetaSyncToken));
    q.addBindValue(QString::fromLatin1(kMetaSyncTokenAt));
    q.exec();
}

void LocalCache::clearAll()
{
    m_syncToken.clear();
    m_syncTokenAt = 0;
    if (!m_open) return;
    QSqlQuery q(QSqlDatabase::database(m_connectionName, false));
    for (const auto& stmt : { QStringLiteral("DELETE FROM room_state"),
                              QStringLiteral("DELETE FROM rooms"),
                              QStringLiteral("DELETE FROM timeline"),
                              QStringLiteral("DELETE FROM meta") }) {
        if (!q.exec(stmt)) qWarning() << "LocalCache: clear failed:" << q.lastError().text();
    }
}

void LocalCache::recordSync(const bsfchat::SyncResponse& response)
{
    if (!m_open) return;

    const QString nextBatch = QString::fromStdString(response.next_batch);
    // Nothing to do at all — don't open a transaction for it.
    if (response.rooms.join.empty() && nextBatch == m_syncToken) return;

    auto db = QSqlDatabase::database(m_connectionName, false);
    const bool inTransaction = db.transaction();

    QSqlQuery state(db);
    state.prepare(QStringLiteral(
        "INSERT INTO room_state (room_id, type, state_key, json) VALUES (?, ?, ?, ?) "
        "ON CONFLICT(room_id, type, state_key) DO UPDATE SET json = excluded.json"));
    QSqlQuery room(db);
    room.prepare(QStringLiteral(
        "INSERT INTO rooms (room_id, unread_count) VALUES (?, ?) "
        "ON CONFLICT(room_id) DO UPDATE SET unread_count = excluded.unread_count"));
    // Absent unread_count means "unchanged", not zero — an incremental sync
    // omits it for rooms it doesn't mention, and overwriting with 0 would
    // silently clear badges the user hasn't looked at yet.
    QSqlQuery roomSeen(db);
    roomSeen.prepare(QStringLiteral(
        "INSERT INTO rooms (room_id, unread_count) VALUES (?, 0) "
        "ON CONFLICT(room_id) DO NOTHING"));
    // A stored timeline window is written only when its room is left, but
    // the token moves on every sync. Once this batch has events the stored
    // window lacks, resuming from the new token would put them after a hole
    // that the first sync then vouches for (store/RoomTimelineCache.h). So
    // the window goes, in the same transaction as the token; the next room
    // switch writes a complete one again.
    QSqlQuery dropWindow(db);
    dropWindow.prepare(QStringLiteral("DELETE FROM timeline WHERE room_id = ?"));

    bool ok = true;
    for (const auto& [roomIdStr, joined] : response.rooms.join) {
        const QString roomId = QString::fromStdString(roomIdStr);
        if (roomId.isEmpty()) continue;

        if (joined.unread_count.has_value()) {
            room.bindValue(0, roomId);
            room.bindValue(1, *joined.unread_count);
            if (!room.exec()) { ok = false; break; }
        } else {
            roomSeen.bindValue(0, roomId);
            if (!roomSeen.exec()) { ok = false; break; }
        }

        for (const auto& ev : joined.timeline.events) {
            if (!bsfchat::client::RoomTimelineCache::cacheable(ev)) continue;
            dropWindow.bindValue(0, roomId);
            if (!dropWindow.exec()) ok = false;
            break;
        }
        if (!ok) break;

        // Only state events are snapshotted. Timeline events are the
        // server's job to replay from the token, and caching them would
        // make the hydration replay indistinguishable from live traffic.
        for (const auto& ev : joined.state.events) {
            if (!ev.state_key.has_value()) continue;
            nlohmann::json j;
            try {
                bsfchat::to_json(j, ev);
            } catch (const std::exception& e) {
                qWarning() << "LocalCache: skipping unserialisable state event:" << e.what();
                continue;
            }
            state.bindValue(0, roomId);
            state.bindValue(1, QString::fromStdString(ev.type));
            state.bindValue(2, QString::fromStdString(*ev.state_key));
            state.bindValue(3, QString::fromStdString(j.dump()));
            if (!state.exec()) { ok = false; break; }
        }
        if (!ok) break;
    }

    if (!ok) {
        qWarning() << "LocalCache: snapshot write failed:" << state.lastError().text();
        if (inTransaction) db.rollback();
        // Leave the token alone. A token newer than the state it belongs to
        // is the one combination that produces a wrong resume, so on a
        // partial write we keep the older, consistent pair.
        return;
    }

    // Token last, inside the same transaction, for exactly that reason.
    if (isValidSyncToken(nextBatch) && nextBatch != m_syncToken) {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        QSqlQuery m(db);
        m.prepare(QStringLiteral(
            "INSERT INTO meta (key, value) VALUES (?, ?) "
            "ON CONFLICT(key) DO UPDATE SET value = excluded.value"));
        for (const auto& kv : { qMakePair(QString::fromLatin1(kMetaSyncToken), nextBatch),
                                qMakePair(QString::fromLatin1(kMetaSyncTokenAt),
                                          QString::number(now)) }) {
            m.bindValue(0, kv.first);
            m.bindValue(1, kv.second);
            if (!m.exec()) {
                qWarning() << "LocalCache: token write failed:" << m.lastError().text();
                if (inTransaction) db.rollback();
                return;
            }
        }
        m_syncToken = nextBatch;
        m_syncTokenAt = now;
    }

    if (inTransaction && !db.commit()) {
        qWarning() << "LocalCache: commit failed:" << db.lastError().text();
        db.rollback();
    }
}

QStringList LocalCache::cachedRoomIds() const
{
    QStringList out;
    if (!m_open) return out;
    QSqlQuery q(QSqlDatabase::database(m_connectionName, false));
    if (!q.exec(QStringLiteral("SELECT room_id FROM rooms ORDER BY room_id"))) return out;
    while (q.next()) out.append(q.value(0).toString());
    return out;
}

bool LocalCache::buildHydrationSync(bsfchat::SyncResponse& out) const
{
    if (!m_open) return false;

    auto db = QSqlDatabase::database(m_connectionName, false);
    QSqlQuery q(db);
    if (!q.exec(QStringLiteral("SELECT room_id, json FROM room_state"))) {
        qWarning() << "LocalCache: snapshot read failed:" << q.lastError().text();
        return false;
    }

    int recovered = 0;
    int skipped = 0;
    while (q.next()) {
        const QString roomId = q.value(0).toString();
        if (roomId.isEmpty()) continue;
        bsfchat::RoomEvent ev;
        try {
            auto j = nlohmann::json::parse(q.value(1).toString().toStdString());
            bsfchat::from_json(j, ev);
        } catch (const std::exception&) {
            // One bad row must not cost us the whole snapshot.
            ++skipped;
            continue;
        }
        out.rooms.join[roomId.toStdString()].state.events.push_back(std::move(ev));
        ++recovered;
    }
    if (skipped > 0)
        qWarning() << "LocalCache:" << skipped << "unreadable state rows skipped";

    // Rooms recorded with no cached state still belong in the sidebar.
    QSqlQuery r(db);
    if (r.exec(QStringLiteral("SELECT room_id, unread_count FROM rooms"))) {
        while (r.next()) {
            const QString roomId = r.value(0).toString();
            if (roomId.isEmpty()) continue;
            auto& joined = out.rooms.join[roomId.toStdString()];
            joined.unread_count = r.value(1).toInt();
        }
    }

    // An empty snapshot is indistinguishable from a first run. Say so, so
    // the caller doesn't "resume" into a blank sidebar.
    if (out.rooms.join.empty() || recovered == 0) {
        out = bsfchat::SyncResponse{};
        return false;
    }

    // Deliberately left blank: the caller must not treat a replay as having
    // advanced the sync position.
    out.next_batch.clear();
    return true;
}

void LocalCache::recordTimeline(const QString& roomId,
                                const QVector<bsfchat::RoomEvent>& chronological)
{
    if (!m_open || roomId.isEmpty()) return;

    auto db = QSqlDatabase::database(m_connectionName, false);
    const bool inTransaction = db.transaction();

    QSqlQuery del(db);
    del.prepare(QStringLiteral("DELETE FROM timeline WHERE room_id = ?"));
    del.addBindValue(roomId);
    if (!del.exec()) {
        qWarning() << "LocalCache: timeline clear failed:" << del.lastError().text();
        if (inTransaction) db.rollback();
        return;
    }

    // Whole-window replace rather than an upsert per event. A window is a
    // contiguous slice and its ordinals shift every time the front is
    // trimmed, so merging into the old rows would leave a mixture of two
    // slices under one numbering — which is exactly the reordering the
    // ordinal exists to prevent.
    QSqlQuery ins(db);
    ins.prepare(QStringLiteral(
        "INSERT INTO timeline (room_id, ordinal, json) VALUES (?, ?, ?)"));

    // The tail of the window, not all of it: this runs on a room switch, and
    // the point is a fast repaint on the next launch, not a full archive.
    const int total = static_cast<int>(chronological.size());
    const int from = total > kPersistedEventsPerRoom ? total - kPersistedEventsPerRoom : 0;
    int ordinal = 0;
    bool ok = true;
    for (int i = from; i < total; ++i) {
        nlohmann::json j;
        try {
            bsfchat::to_json(j, chronological[i]);
        } catch (const std::exception& e) {
            // One unserialisable event must not cost the whole window; skip
            // it and keep the rest in order.
            qWarning() << "LocalCache: skipping unserialisable timeline event:" << e.what();
            continue;
        }
        ins.bindValue(0, roomId);
        ins.bindValue(1, ordinal++);
        ins.bindValue(2, QString::fromStdString(j.dump()));
        if (!ins.exec()) { ok = false; break; }
    }

    if (!ok) {
        qWarning() << "LocalCache: timeline write failed:" << ins.lastError().text();
        if (inTransaction) db.rollback();
        return;
    }
    if (inTransaction && !db.commit()) {
        qWarning() << "LocalCache: timeline commit failed:" << db.lastError().text();
        db.rollback();
    }
}

QHash<QString, QVector<bsfchat::RoomEvent>> LocalCache::timelines() const
{
    QHash<QString, QVector<bsfchat::RoomEvent>> out;
    if (!m_open) return out;

    QSqlQuery q(QSqlDatabase::database(m_connectionName, false));
    if (!q.exec(QStringLiteral(
            "SELECT room_id, json FROM timeline ORDER BY room_id, ordinal"))) {
        qWarning() << "LocalCache: timeline read failed:" << q.lastError().text();
        return out;
    }
    while (q.next()) {
        bsfchat::RoomEvent ev;
        try {
            auto j = nlohmann::json::parse(q.value(1).toString().toStdString());
            bsfchat::from_json(j, ev);
        } catch (const std::exception&) {
            // Fail soft, one row at a time: a corrupt event costs a gap in
            // one room's warm start, not the cache.
            continue;
        }
        out[q.value(0).toString()].append(ev);
    }
    return out;
}

void LocalCache::forgetRoom(const QString& roomId)
{
    if (!m_open || roomId.isEmpty()) return;

    auto db = QSqlDatabase::database(m_connectionName, false);
    const bool inTransaction = db.transaction();
    QSqlQuery q(db);
    for (const auto& stmt : { QStringLiteral("DELETE FROM room_state WHERE room_id = ?"),
                              QStringLiteral("DELETE FROM rooms WHERE room_id = ?"),
                              QStringLiteral("DELETE FROM timeline WHERE room_id = ?") }) {
        q.prepare(stmt);
        q.addBindValue(roomId);
        if (!q.exec()) {
            qWarning() << "LocalCache: forgetting room failed:" << q.lastError().text();
            if (inTransaction) db.rollback();
            return;
        }
    }
    if (inTransaction && !db.commit()) {
        qWarning() << "LocalCache: forget commit failed:" << db.lastError().text();
        db.rollback();
    }
}
