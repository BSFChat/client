#pragma once

// Who is typing where, with a client-side expiry.
//
// The server sends each room's typing list as a snapshot, and the client used
// to clear a room only when a snapshot came with an empty list. Servers before
// the empty-list fix never sent one (a room drops out of the response once
// nobody in it is typing), so "X is typing..." stayed up until something else
// replaced it. A typer's client re-sends every few seconds while typing and
// the server re-attaches the list to every response, so a user nobody has
// reported for kTypingExpiryMs has stopped.
//
// Header-only, Qt-Core-only, so the rule can be tested without a connection.

#include <QHash>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QtGlobal>

namespace bsfchat::client {

inline constexpr qint64 kTypingExpiryMs = 30000;

using TypingSets = QMap<QString, QStringList>;            // room -> users
using TypingSeen = QHash<QString, QHash<QString, qint64>>; // room -> user -> ms

// Apply one snapshot for `roomId`. Returns whether the room's set changed.
inline bool noteTyping(TypingSets& typing, TypingSeen& seen, const QString& roomId,
                       const QStringList& users, qint64 nowMs)
{
    if (users.isEmpty()) {
        seen.remove(roomId);
        return typing.remove(roomId) > 0;
    }
    QHash<QString, qint64> stamps;
    for (const QString& u : users) stamps.insert(u, nowMs);
    seen.insert(roomId, stamps);
    if (typing.value(roomId) == users) return false;
    typing.insert(roomId, users);
    return true;
}

// Drop everybody not re-reported within ttlMs. Returns whether anything changed.
inline bool expireTyping(TypingSets& typing, TypingSeen& seen, qint64 nowMs,
                         qint64 ttlMs = kTypingExpiryMs)
{
    bool changed = false;
    for (auto it = typing.begin(); it != typing.end();) {
        const QHash<QString, qint64> stamps = seen.value(it.key());
        QStringList kept;
        for (const QString& u : std::as_const(it.value())) {
            if (nowMs - stamps.value(u, 0) < ttlMs) kept.append(u);
        }
        if (kept.size() != it.value().size()) {
            changed = true;
            if (kept.isEmpty()) {
                seen.remove(it.key());
                it = typing.erase(it);
                continue;
            }
            it.value() = kept;
        }
        ++it;
    }
    return changed;
}

} // namespace bsfchat::client
