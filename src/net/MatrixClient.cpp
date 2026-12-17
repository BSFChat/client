#include "net/MatrixClient.h"
#include "net/VoiceErrorText.h"

#include "net/AuthError.h"
#include "net/IgnoredUsers.h"
#include "net/MessageContent.h"
#include "net/ReplyFields.h"
#include "net/ReportRequest.h"
#include "net/RequestTimeout.h"
#include "net/MatrixFailure.h"
#include "net/MessageSizeLimit.h"
#include "core/SharePolicy.h"
#include "util/MediaUrl.h"

#include <QDateTime>
#include <QDebug>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkRequest>
#include <QTimer>
#include <QUrlQuery>
#include <QUuid>

#include <bsfchat/Constants.h>
#include <nlohmann/json.hpp>

using json = nlohmann::json;

MatrixClient::MatrixClient(QObject* parent)
    : QObject(parent)
    , m_mediaTickets(this)
{
    // Every request made through this manager gives up after this long with
    // no bytes moving (audit C-6; see net/RequestTimeout.h). Requests that set
    // their own — /sync's long poll, media uploads — keep theirs.
    m_nam.setTransferTimeout(bsfchat::net::kRequestTimeoutMs);

    // The cache decides WHEN a ticket is needed; this class knows HOW to ask.
    // The signal is emitted from the event loop, never from inside the
    // urlFor() that decided — see MediaTicketCache::scheduleMint.
    connect(&m_mediaTickets, &bsfchat::client::MediaTicketCache::mintRequested,
            this, &MatrixClient::requestMediaTicket);
}

void MatrixClient::setHomeserver(const QString& url)
{
    m_homeserver = url;
    // Strip trailing slash
    while (m_homeserver.endsWith('/'))
        m_homeserver.chop(1);
    m_mediaTickets.setHomeserver(m_homeserver);
}

void MatrixClient::setAccessToken(const QString& token)
{
    const bool changed = (m_accessToken != token);
    m_accessToken = token;
    // A ticket names the user it was minted for. A new token means a new
    // session — possibly a different account — so every cached ticket is at
    // best useless and at worst a stale URL we would keep handing to an Image
    // until it expired. Includes logout, where the token goes empty.
    if (changed) m_mediaTickets.clear();
}

void MatrixClient::requestMediaTicket(const QString& mxcUri)
{
    if (m_accessToken.isEmpty() || m_homeserver.isEmpty()) {
        m_mediaTickets.mintFailed(mxcUri, QStringLiteral("not signed in"));
        return;
    }

    QJsonObject body;
    body["mxc_uri"] = mxcUri;
    auto* reply = makeRequest("POST",
                              QString::fromUtf8(bsfchat::client::kMediaTicketPath),
                              QJsonDocument(body).toJson(QJsonDocument::Compact));
    if (!reply) {
        m_mediaTickets.mintFailed(mxcUri, QStringLiteral("request not sent"));
        return;
    }

    connect(reply, &QNetworkReply::finished, this, [this, reply, mxcUri]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            // A 404 here is the ordinary answer for "you may not have this
            // object" — the mint endpoint deliberately gives the same reply for
            // that as for "no such object". MediaTicketCache backs off on it, so
            // an image in a channel the user cannot see does not become a
            // request per repaint.
            m_mediaTickets.mintFailed(mxcUri, reply->errorString());
            return;
        }
        const auto doc = QJsonDocument::fromJson(reply->readAll());
        if (!doc.isObject()) {
            m_mediaTickets.mintFailed(mxcUri, QStringLiteral("malformed ticket response"));
            return;
        }
        const auto obj = doc.object();
        const QString mt = obj.value("mt").toString();
        const qint64 exp = static_cast<qint64>(obj.value("exp").toDouble());
        const qint64 ttlMs = static_cast<qint64>(obj.value("ttl_ms").toDouble());
        if (mt.isEmpty() || ttlMs <= 0) {
            m_mediaTickets.mintFailed(mxcUri, QStringLiteral("incomplete ticket response"));
            return;
        }
        m_mediaTickets.storeTicket(mxcUri, mt, exp, ttlMs);
    });
}

QUrl MatrixClient::buildUrl(const QString& path) const
{
    return QUrl(m_homeserver + path);
}

QNetworkReply* MatrixClient::makeRequest(const QString& method, const QString& path,
                                          const QByteArray& body)
{
    QNetworkRequest request(buildUrl(path));
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");

    const bool authenticated = !m_accessToken.isEmpty();
    if (authenticated) {
        request.setRawHeader("Authorization", ("Bearer " + m_accessToken).toUtf8());
    }

    QNetworkReply* reply = nullptr;
    if (method == "GET") {
        reply = m_nam.get(request);
    } else if (method == "POST") {
        reply = m_nam.post(request, body);
    } else if (method == "PUT") {
        reply = m_nam.put(request, body);
    } else if (method == "DELETE") {
        reply = m_nam.deleteResource(request);
    }
    if (authenticated) watchForTokenRejection(reply);
    return reply;
}

void MatrixClient::watchForTokenRejection(QNetworkReply* reply)
{
    if (!reply) return;
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        if (reply->error() == QNetworkReply::NoError) return;
        const int status =
            reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status != 401) return;
        // A late answer for a token that has since been replaced (an upload
        // started before a re-login) says nothing about the session now in
        // use, and expiring it would sign the user out of a fresh session.
        if (reply->request().rawHeader("Authorization")
            != ("Bearer " + m_accessToken).toUtf8())
            return;
        // peek(), not readAll(): this slot is connected first and therefore
        // runs first, and draining the buffer here would hand every existing
        // call site an empty body. Matrix error objects are a few hundred
        // bytes; the cap is there so a misbehaving proxy cannot make us copy
        // a large page.
        const QString body = QString::fromUtf8(reply->peek(4096));
        if (!AuthError::indicatesDeadAccessToken(body)) return;
        emit accessTokenRejected(body);
    });
}

void MatrixClient::login(const QString& username, const QString& password)
{
    bsfchat::LoginRequest req;
    req.type = "m.login.password";
    req.identifier.type = "m.id.user";
    req.identifier.user = username.toStdString();
    req.password = password.toStdString();
    req.initial_device_display_name = "BSFChat Desktop";

    json j;
    bsfchat::to_json(j, req);
    QByteArray body = QByteArray::fromStdString(j.dump());

    auto* reply = makeRequest("POST", QString::fromUtf8(bsfchat::api_path::kLogin), body);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit loginError(bsfchat::net::replyFailureText(reply, data));
            return;
        }
        try {
            auto j = json::parse(data.toStdString());
            bsfchat::LoginResponse resp;
            bsfchat::from_json(j, resp);
            emit loginSuccess(resp);
        } catch (const std::exception& e) {
            emit loginError(QString::fromStdString(e.what()));
        }
    });
}

void MatrixClient::getLoginFlows()
{
    auto* reply = makeRequest("GET", QString::fromUtf8(bsfchat::api_path::kLogin));
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit loginError(bsfchat::net::replyFailureText(reply, data));
            return;
        }
        auto doc = QJsonDocument::fromJson(data);
        QJsonArray flows = doc.object().value("flows").toArray();
        emit loginFlowsResult(flows);
    });
}

void MatrixClient::loginWithToken(const QString& idToken)
{
    QJsonObject body;
    body["type"] = QString("m.login.token");
    body["token"] = idToken;
    QJsonObject identifier;
    identifier["type"] = QString("m.id.user");
    body["identifier"] = identifier;
    body["initial_device_display_name"] = QString("BSFChat Desktop");

    QByteArray bodyData = QJsonDocument(body).toJson(QJsonDocument::Compact);

    auto* reply = makeRequest("POST", QString::fromUtf8(bsfchat::api_path::kLogin), bodyData);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit loginError(bsfchat::net::replyFailureText(reply, data));
            return;
        }
        try {
            auto j = json::parse(data.toStdString());
            bsfchat::LoginResponse resp;
            bsfchat::from_json(j, resp);
            emit loginSuccess(resp);
        } catch (const std::exception& e) {
            emit loginError(QString::fromStdString(e.what()));
        }
    });
}

void MatrixClient::registerUser(const QString& username, const QString& password)
{
    bsfchat::RegisterRequest req;
    req.username = username.toStdString();
    req.password = password.toStdString();
    req.initial_device_display_name = "BSFChat Desktop";

    json j;
    bsfchat::to_json(j, req);
    QByteArray body = QByteArray::fromStdString(j.dump());

    auto* reply = makeRequest("POST", QString::fromUtf8(bsfchat::api_path::kRegister), body);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit registerError(bsfchat::net::replyFailureText(reply, data));
            return;
        }
        try {
            auto j = json::parse(data.toStdString());
            bsfchat::LoginResponse resp;
            bsfchat::from_json(j, resp);
            emit registerSuccess(resp);
        } catch (const std::exception& e) {
            emit registerError(QString::fromStdString(e.what()));
        }
    });
}

MatrixClient::~MatrixClient()
{
    // While the object is still whole. Left to ~QNetworkAccessManager, the
    // same teardown happens during member destruction instead, with the
    // finished handler running against members that have already gone.
    abortSync();
}

void MatrixClient::abortSync()
{
    if (!m_syncReply) return;
    QNetworkReply* reply = m_syncReply;
    // Belt as well as braces: the handler below already refuses to act for
    // a reply that is not the current one, but severing it means an
    // abandoned poll cannot run our code at all — including during
    // teardown, when "our code" would be touching a half-destroyed object.
    reply->disconnect(this);
    // Cleared FIRST. abort() delivers finished() synchronously on some
    // backends, and the handler's first act is to compare itself against
    // this member — it has to already read "not the current poll" by then,
    // or the cancellation is reported as a sync error and the loop answers
    // a deliberate abandonment with a backoff.
    m_syncReply = nullptr;
    reply->abort();
    reply->deleteLater();
}

void MatrixClient::sync(const QString& since, int timeout)
{
    // One poll per client. Without this, every caller that issued a sync
    // while one was already outstanding simply added a socket: the old
    // reply was still connected, still counted, and still scheduled its own
    // successor when it landed.
    abortSync();

    QString path = QString::fromUtf8(bsfchat::api_path::kSync);
    QUrlQuery query;
    query.addQueryItem("timeout", QString::number(timeout));
    if (!since.isEmpty()) {
        query.addQueryItem("since", since);
    }

    QUrl url = buildUrl(path);
    url.setQuery(query);

    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    if (!m_accessToken.isEmpty()) {
        request.setRawHeader("Authorization", ("Bearer " + m_accessToken).toUtf8());
    }
    // Long-poll timeout: give extra 30s for network
    request.setTransferTimeout((timeout + 30000));

    auto* reply = m_nam.get(request);
    m_syncReply = reply;
    watchForTokenRejection(reply);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        // A poll that is no longer the current one was abandoned on purpose
        // (abortSync, or a second sync() superseding it). It must not report
        // anything: neither an error for its own cancellation, nor a success
        // that would advance a stream position the live poll has moved past.
        if (m_syncReply != reply) return;
        m_syncReply = nullptr;
        auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit syncError(QString::fromUtf8(data));
            return;
        }
        try {
            auto j = json::parse(data.toStdString());
            bsfchat::SyncResponse resp;
            bsfchat::from_json(j, resp);
            // Stashed for exactly the emission below (parseSyncLeaves never
            // throws, and a stale list is cleared even if a handler does).
            m_currentSyncLeaves = bsfchat::client::parseSyncLeaves(j);
            struct ClearLeaves {
                QVector<bsfchat::client::SyncLeave>& v;
                ~ClearLeaves() { v.clear(); }
            } clearLeaves{m_currentSyncLeaves};
            emit syncSuccess(resp);
        } catch (const std::exception& e) {
            emit syncError(QString::fromStdString(e.what()));
        }
    });
}

void MatrixClient::createRoom(const QString& requestId, const QString& name,
                              const QString& topic, const QString& visibility)
{
    bsfchat::CreateRoomRequest req;
    if (!name.isEmpty()) req.name = name.toStdString();
    if (!topic.isEmpty()) req.topic = topic.toStdString();
    req.visibility = visibility.toStdString();

    json j;
    bsfchat::to_json(j, req);
    QByteArray body = QByteArray::fromStdString(j.dump());

    auto* reply = makeRequest("POST", QString::fromUtf8(bsfchat::api_path::kCreateRoom), body);
    connect(reply, &QNetworkReply::finished, this, [this, reply, requestId]() {
        reply->deleteLater();
        auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit createRoomError(requestId, bsfchat::net::replyFailureText(reply, data));
            return;
        }
        try {
            auto j = json::parse(data.toStdString());
            bsfchat::CreateRoomResponse resp;
            bsfchat::from_json(j, resp);
            emit createRoomSuccess(requestId, QString::fromStdString(resp.room_id));
        } catch (const std::exception& e) {
            emit createRoomError(requestId, QString::fromStdString(e.what()));
        }
    });
}

void MatrixClient::createDirectMessageRoom(const QString& requestId, const QString& targetUserId)
{
    bsfchat::CreateRoomRequest req;
    req.visibility = "private";
    req.preset = "trusted_private_chat";
    req.is_direct = true;
    req.invite.push_back(targetUserId.toStdString());

    json j;
    bsfchat::to_json(j, req);
    QByteArray body = QByteArray::fromStdString(j.dump());

    auto* reply = makeRequest("POST", QString::fromUtf8(bsfchat::api_path::kCreateRoom), body);
    connect(reply, &QNetworkReply::finished, this, [this, reply, requestId]() {
        reply->deleteLater();
        auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit createRoomError(requestId, bsfchat::net::replyFailureText(reply, data));
            return;
        }
        try {
            auto j = json::parse(data.toStdString());
            bsfchat::CreateRoomResponse resp;
            bsfchat::from_json(j, resp);
            emit createRoomSuccess(requestId, QString::fromStdString(resp.room_id));
        } catch (const std::exception& e) {
            emit createRoomError(requestId, QString::fromStdString(e.what()));
        }
    });
}

void MatrixClient::joinRoom(const QString& roomIdOrAlias)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kJoinByAlias)
                   + QUrl::toPercentEncoding(roomIdOrAlias);

    auto* reply = makeRequest("POST", path, "{}");
    connect(reply, &QNetworkReply::finished, this, [this, reply, roomIdOrAlias]() {
        reply->deleteLater();
        auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit joinRoomError(roomIdOrAlias, bsfchat::net::replyFailureText(reply, data));
            return;
        }
        try {
            auto j = json::parse(data.toStdString());
            QString roomId = QString::fromStdString(j.value("room_id", roomIdOrAlias.toStdString()));
            emit joinRoomSuccess(roomId);
        } catch (const std::exception& e) {
            emit joinRoomError(roomIdOrAlias, QString::fromStdString(e.what()));
        }
    });
}

void MatrixClient::logout()
{
    if (m_accessToken.isEmpty()) {
        emit logoutFinished(true);
        return;
    }
    auto* reply = makeRequest("POST", QString::fromUtf8(bsfchat::api_path::kLogout), "{}");
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        // 401: the token was already dead, which is the outcome we wanted.
        const bool ok = reply->error() == QNetworkReply::NoError || status == 401;
        if (!ok) {
            qWarning().noquote() << "[MatrixClient] /logout failed:" << reply->errorString();
        }
        emit logoutFinished(ok);
    });
}

void MatrixClient::deleteRoom(const QString& roomId)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId);
    auto* reply = makeRequest("DELETE", path);
    connect(reply, &QNetworkReply::finished, this, [this, reply, roomId]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const auto doc = QJsonDocument::fromJson(reply->readAll());
            const QString error = doc.isObject() ? doc.object().value("error").toString() : QString();
            emit deleteRoomError(roomId, status, error);
            return;
        }
        emit deleteRoomSuccess(roomId);
    });
}

void MatrixClient::leaveRoom(const QString& roomId)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId) + "/leave";

    auto* reply = makeRequest("POST", path, "{}");
    connect(reply, &QNetworkReply::finished, this, [this, reply, roomId]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            const QByteArray data = reply->readAll();
            emit leaveRoomError(roomId, bsfchat::net::replyFailureText(reply, data));
            return;
        }
        emit leaveRoomSuccess(roomId);
    });
}

void MatrixClient::getRoomMembers(const QString& roomId)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId) + "/members";
    auto* reply = makeRequest("GET", path);
    connect(reply, &QNetworkReply::finished, this, [this, reply, roomId]() {
        reply->deleteLater();
        auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit roomMembersError(roomId, bsfchat::net::replyFailureText(reply, data));
            return;
        }
        // QJsonDocument reports rather than throws, so a bad body is caught
        // here rather than by an exception handler. An absent or non-array
        // "chunk" is not emitted at all: ServerConnection folds the chunk into
        // the room's roster, and handing it an empty one would empty the
        // member list on a malformed reply.
        QJsonParseError parseError{};
        const auto doc = QJsonDocument::fromJson(data, &parseError);
        if (parseError.error != QJsonParseError::NoError) {
            qWarning().noquote() << "[getRoomMembers] malformed body for" << roomId
                                 << "-" << parseError.errorString();
            emit roomMembersError(roomId, QStringLiteral("malformed member list"));
            return;
        }
        if (!doc.isObject()) {
            qWarning().noquote() << "[getRoomMembers] body is not an object for"
                                 << roomId;
            emit roomMembersError(roomId, QStringLiteral("malformed member list"));
            return;
        }
        const QJsonValue chunk = doc.object().value("chunk");
        if (!chunk.isArray()) {
            qWarning().noquote() << "[getRoomMembers] no members array for" << roomId;
            emit roomMembersError(roomId, QStringLiteral("malformed member list"));
            return;
        }
        emit roomMembersResult(roomId, chunk.toArray());
    });
}

void MatrixClient::getJoinedRooms(const QString& requestId)
{
    auto* reply = makeRequest("GET", QString::fromUtf8(bsfchat::api_path::kJoinedRooms));
    connect(reply, &QNetworkReply::finished, this, [this, reply, requestId]() {
        reply->deleteLater();
        auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            return;
        }
        // Nothing is emitted for an unreadable body: unlike the profile
        // fetches, an empty room list is not a harmless "unknown" — it is
        // indistinguishable from "this account has left everything". A caller
        // that acted on it would tear the sidebar down. So the failure is
        // logged and the fetch simply does not answer.
        QStringList rooms;
        try {
            auto j = json::parse(data.toStdString());
            // An array or nothing. Iterating a scalar yields the scalar
            // itself, which would turn a garbled body into a one-room list.
            if (!j.at("joined_rooms").is_array()) {
                qWarning().noquote() << "[getJoinedRooms] joined_rooms is not an array";
                return;
            }
            for (const auto& rid : j.at("joined_rooms")) {
                rooms.append(QString::fromStdString(rid.get<std::string>()));
            }
        } catch (const json::exception& e) {
            qWarning().noquote() << "[getJoinedRooms] unusable body -" << e.what();
            return;
        }
        emit joinedRoomsResult(requestId, rooms);
    });
}

// Human text for a failed media request. The raw body is JSON, and a rate
// limit's wait is in a field nobody reads, so both are decoded here.
static QString mediaFailureText(const QNetworkReply* reply, const QByteArray& data)
{
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const auto failure = bsfchat::net::parseMatrixFailure(status, data, {}, reply->errorString());
    if (failure.isRateLimited() && failure.retrySeconds() > 0) {
        return failure.message + QStringLiteral(" Try again in %1 s.").arg(failure.retrySeconds());
    }
    return failure.message;
}

// The one PUT every m.room.message send goes through. Reports the outcome
// twice: anonymously (messageSent/sendMessageError, for the toast) and against
// the transaction id (messageSendAccepted/messageSendFailed, for the local
// echo). Every path now gets both — replies, /me, thread replies and edits used
// to have neither id nor echo, so a failed send simply lost the text.
//
// A message too long for a message is not refused. It is sent as a text file
// (see planSend), so a long paste still arrives, with its relations and
// mentions. Only what cannot be sent at all is refused, and it is refused with
// the reason in the failed row rather than dropped.
QString MatrixClient::putRoomMessage(const QString& roomId, const json& content,
                                     QStringView txnPrefix, const QString& reuseTxnId)
{
    const QString txnId = reuseTxnId.isEmpty()
        ? bsfchat::client::msgcontent::nextTxnId(txnPrefix) : reuseTxnId;
    const auto decision = bsfchat::net::msglimit::planSend(
        content, m_maxBodyBytes, m_maxFormattedBytes, m_maxUploadBytes);

    // Kept until the server accepts it, so a retry can re-send exactly this
    // content under exactly this transaction id (resendMessage).
    m_outgoing.insert(txnId, OutgoingMessage{roomId, content});

    const auto reportBoth = [this, txnId](const QString& why) {
        emit sendMessageError(why);
        emit messageSendFailed(txnId, why);
    };
    const auto reportAccepted = [this, txnId](const QString& eventId) {
        m_outgoing.remove(txnId);
        emit messageSent(eventId);
        emit messageSendAccepted(txnId, eventId);
    };

    switch (decision.plan) {
    case bsfchat::net::msglimit::SendPlan::Refuse:
        // Deferred to the next event-loop turn: the caller appends the local
        // echo only after this returns, and a synchronous failure would reach
        // the model before the row exists.
        QTimer::singleShot(0, this, [reportBoth, why = decision.reason]() { reportBoth(why); });
        return txnId;

    case bsfchat::net::msglimit::SendPlan::AsFile:
        sendTextAsFile(roomId, content, txnId, reportAccepted, reportBoth);
        return txnId;

    case bsfchat::net::msglimit::SendPlan::InlineWithoutFormatting: {
        json plain = content;
        plain.erase("format");
        plain.erase("formatted_body");
        putRoomEvent(roomId, QStringLiteral("m.room.message"), plain, txnId, reportAccepted,
                     reportBoth);
        return txnId;
    }

    case bsfchat::net::msglimit::SendPlan::Inline:
        break;
    }

    putRoomEvent(roomId, QStringLiteral("m.room.message"), content, txnId, reportAccepted,
                 reportBoth);
    return txnId;
}

// PUT one event with a transaction id, reporting the outcome to the caller.
// The only path a timeline event takes to the server, so the callbacks are the
// one place a send's result is known.
void MatrixClient::putRoomEvent(const QString& roomId, const QString& eventType,
                                const json& content, const QString& txnId,
                                std::function<void(const QString& eventId)> onAccepted,
                                std::function<void(const QString& reason)> onFailed)
{
    const QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                         + QUrl::toPercentEncoding(roomId)
                         + "/send/" + eventType + "/" + txnId;
    auto* reply = makeRequest("PUT", path, QByteArray::fromStdString(content.dump()));
    connect(reply, &QNetworkReply::finished, this,
            [reply, onAccepted = std::move(onAccepted), onFailed = std::move(onFailed)]() {
        reply->deleteLater();
        auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            onFailed(mediaFailureText(reply, data));
            return;
        }
        try {
            auto j = json::parse(data.toStdString());
            onAccepted(QString::fromStdString(j.value("event_id", "")));
        } catch (const std::exception& e) {
            onFailed(QString::fromStdString(e.what()));
        }
    });
}

// Upload `text` as a plain-text file and send it as an m.file in the same
// conversation. The event keeps the message's relations (reply, thread) and
// its m.mentions, so the message still lands where it was meant to and still
// pings the people it names. Any failure reaches onFailed, which the caller
// turns into a "Not sent" row with the reason on it.
void MatrixClient::sendTextAsFile(const QString& roomId, const json& content, const QString& txnId,
                                  std::function<void(const QString& eventId)> onAccepted,
                                  std::function<void(const QString& reason)> onFailed)
{
    const std::string text = content.value("body", std::string());
    const QByteArray bytes = QByteArray::fromStdString(text);
    const QString filename = QStringLiteral("message.txt");

    // Plain-text upload. Its own request rather than uploadMedia: that path
    // reports through uploadId signals shared with attachments, and this one
    // must answer exactly one caller, which it can only do with callbacks.
    QUrl url = buildUrl(QString::fromUtf8(bsfchat::api_path::kMediaUpload));
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("filename"), filename);
    url.setQuery(query);
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, QByteArrayLiteral("text/plain; charset=utf-8"));
    if (!m_accessToken.isEmpty())
        request.setRawHeader("Authorization", ("Bearer " + m_accessToken).toUtf8());
    request.setTransferTimeout(bsfchat::net::kMediaTransferTimeoutMs);

    auto* reply = m_nam.post(request, bytes);
    watchForTokenRejection(reply);
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, bytes, roomId, content, txnId, filename,
             onAccepted = std::move(onAccepted), onFailed = std::move(onFailed)]() {
        reply->deleteLater();
        const auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            onFailed(QStringLiteral("Couldn't send the long message as a file: ")
                     + mediaFailureText(reply, data));
            return;
        }
        const auto j = json::parse(data.toStdString(), nullptr, false);
        const QString contentUri = j.is_object()
            ? QString::fromStdString(j.value("content_uri", std::string()))
            : QString();
        if (contentUri.isEmpty()) {
            onFailed(QStringLiteral("Couldn't send the long message as a file: the server did not "
                                    "return a file address."));
            return;
        }

        json file = {
            {"msgtype", "m.file"},
            {"body", filename.toStdString()},
            {"filename", filename.toStdString()},
            {"url", contentUri.toStdString()},
            {"info", {{"mimetype", "text/plain"}, {"size", bytes.size()}}},
            {"bsfchat.long_message", true},
        };
        // Carry the message's own context over to the file event.
        for (const char* key : {"m.relates_to", "m.mentions"}) {
            if (content.contains(key)) file[key] = content[key];
        }
        putRoomEvent(roomId, QStringLiteral("m.room.message"), file, txnId, onAccepted,
                     [onFailed](const QString& why) {
                         onFailed(QStringLiteral("Couldn't send the long message: ") + why);
                     });
    });
}

// Send an event the caller tracks itself (media messages). Each outcome is
// reported exactly once, through the callbacks, and nothing is emitted for the
// local echo.
void MatrixClient::sendRoomEventChecked(const QString& roomId, const QString& eventType,
                                        const json& content,
                                        std::function<void(const QString& eventId)> onAccepted,
                                        std::function<void(const QString& reason)> onFailed)
{
    putRoomEvent(roomId, eventType, content,
                 bsfchat::client::msgcontent::nextTxnId(u"ev"),
                 std::move(onAccepted), std::move(onFailed));
}

QString MatrixClient::sendMessage(const QString& roomId, const QString& body)
{
    return putRoomMessage(roomId, bsfchat::client::msgcontent::prose(QStringLiteral("m.text"), body),
                          u"m");
}

// m.mentions is the modern Matrix mention signal (MSC3952); BSFChat's server
// treats it as the ONLY source of mentions. The builder lives in
// MessageContent.h so every send path shares the @room-sentinel handling.
void MatrixClient::applyMentions(json& content, const QStringList& mentionedUserIds)
{
    bsfchat::client::msgcontent::applyMentions(content, mentionedUserIds);
}

QString MatrixClient::sendRichMessage(const QString& roomId, const QString& body,
                                    const QString& formattedBody,
                                    const QStringList& mentionedUserIds)
{
    return putRoomMessage(roomId,
                          bsfchat::client::msgcontent::prose(QStringLiteral("m.text"), body,
                                                             formattedBody, mentionedUserIds),
                          u"m");
}

QString MatrixClient::editMessage(const QString& roomId, const QString& targetEventId,
                                  const QString& newBody, const QString& formattedBody,
                                  const QStringList& mentionedUserIds,
                                  const QString& msgtype)
{
    // Matrix edits: the top-level body is a "* " fallback for clients that
    // don't understand m.replace; m.new_content is authoritative, and keeps
    // the ORIGINAL's msgtype (an /me stays m.emote). m.mentions goes in both
    // copies: m.new_content because the server folds it in as the event's
    // content (dropping it blanked the highlight on reload), and the top level
    // because that is the copy the server validates — so an edit can't paint
    // an @room pill without MENTION_EVERYONE. The server records no mention
    // rows for an m.replace, so an edit never retro-pings anyone.
    //
    // A media msgtype is refused (empty return): the replacement carries no
    // url/info, and the server would fold it in over the attachment.
    const json content = bsfchat::client::msgcontent::edit(
        targetEventId, msgtype, newBody, formattedBody, mentionedUserIds);
    if (content.is_null()) return {};
    return putRoomMessage(roomId, content, u"e");
}

QString MatrixClient::replyToMessage(const QString& roomId, const QString& body,
                                    const QString& targetEventId,
                                    const QString& formattedBody,
                                    const QStringList& mentionedUserIds)
{
    // An ordinary m.room.message carrying an m.in_reply_to pointer, so the
    // full mention pipeline applies server-side (rows, badge, push).
    return putRoomMessage(roomId,
                          bsfchat::client::msgcontent::reply(targetEventId, body,
                                                             formattedBody, mentionedUserIds),
                          u"r");
}

QString MatrixClient::sendEmote(const QString& roomId, const QString& body)
{
    return putRoomMessage(roomId,
                          bsfchat::client::msgcontent::prose(QStringLiteral("m.emote"), body),
                          u"me");
}

QString MatrixClient::sendThreadReply(const QString& roomId, const QString& body,
                                      const QString& threadRootId,
                                      const QString& formattedBody,
                                      const QStringList& mentionedUserIds)
{
    return putRoomMessage(roomId,
                          bsfchat::client::msgcontent::threadReply(threadRootId, body,
                                                                   formattedBody,
                                                                   mentionedUserIds),
                          u"t");
}

QString MatrixClient::forwardMessage(const QString& destRoomId, const QString& body,
                                    const QString& sourceChannelName,
                                    const QString& sourceSenderName,
                                    const QString& sourceServerUrl,
                                    const QString& sourceRoomId,
                                    const QString& sourceEventId,
                                    const QString& sourceFormattedBody)
{
    const json content = bsfchat::client::msgcontent::forward(
        body, sourceFormattedBody, sourceChannelName, sourceSenderName,
        sourceServerUrl, sourceRoomId, sourceEventId);
    return putRoomMessage(destRoomId, content, u"f");
}

bool MatrixClient::resendMessage(const QString& txnId)
{
    const auto it = m_outgoing.constFind(txnId);
    if (it == m_outgoing.cend()) return false;
    const OutgoingMessage msg = it.value();
    // The SAME transaction id: if the first PUT reached the server after all
    // (a timeout, a lost reply), the server answers with the event it already
    // has instead of posting the message a second time.
    putRoomMessage(msg.roomId, msg.content, {}, txnId);
    return true;
}

void MatrixClient::forgetMessage(const QString& txnId)
{
    m_outgoing.remove(txnId);
}

void MatrixClient::sendRoomEvent(const QString& roomId, const QString& eventType, const QByteArray& content)
{
    const QString txnId = bsfchat::client::msgcontent::nextTxnId(u"ev");

    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId)
                   + "/send/" + eventType + "/" + txnId;

    auto* reply = makeRequest("PUT", path, content);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit sendMessageError(bsfchat::net::replyFailureText(reply, data));
            return;
        }
        try {
            auto j = json::parse(data.toStdString());
            emit messageSent(QString::fromStdString(j.value("event_id", "")));
        } catch (const std::exception& e) {
            emit sendMessageError(QString::fromStdString(e.what()));
        }
    });
}

void MatrixClient::sendCallEvent(const QString& roomId, const QString& eventType,
                                 const QByteArray& content, quint64 token)
{
    const QString txnId = bsfchat::client::msgcontent::nextTxnId(u"v");

    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId)
                   + "/send/" + eventType + "/" + txnId;

    auto* reply = makeRequest("PUT", path, content);
    connect(reply, &QNetworkReply::finished, this, [this, reply, token]() {
        reply->deleteLater();
        const auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit callEventSendResult(token, false, bsfchat::net::replyFailureText(reply, data));
            return;
        }
        emit callEventSendResult(token, true, QString());
    });
}

void MatrixClient::uploadMedia(const QString& uploadId, const QByteArray& data,
                               const QString& contentType, const QString& filename)
{
    startMediaUpload(uploadId, nullptr, data, contentType, filename);
}

void MatrixClient::uploadMedia(const QString& uploadId, QIODevice* device,
                               const QString& contentType, const QString& filename)
{
    startMediaUpload(uploadId, device, {}, contentType, filename);
}

void MatrixClient::startMediaUpload(const QString& uploadId, QIODevice* device,
                                    const QByteArray& bytes, const QString& contentType,
                                    const QString& filename)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kMediaUpload);
    QUrl url = buildUrl(path);
    QUrlQuery query;
    query.addQueryItem("filename", filename);
    url.setQuery(query);

    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, contentType.toUtf8());
    if (!m_accessToken.isEmpty()) {
        request.setRawHeader("Authorization", ("Bearer " + m_accessToken).toUtf8());
    }
    // An inactivity allowance, not a deadline: a large file that keeps
    // moving is never cut off. Longer than the API default for the
    // server-side work between the last byte and the reply.
    request.setTransferTimeout(bsfchat::net::kMediaTransferTimeoutMs);

    QNetworkReply* reply = nullptr;
    if (device) {
        // Streamed from the device rather than buffered whole; the reply
        // takes ownership so the source stays open exactly as long as needed.
        if (!device->isSequential())
            request.setHeader(QNetworkRequest::ContentLengthHeader, device->size());
        reply = m_nam.post(request, device);
        device->setParent(reply);
    } else {
        reply = m_nam.post(request, bytes);
    }
    watchForTokenRejection(reply);
    m_uploadReplies.insert(uploadId, reply);
    connect(reply, &QNetworkReply::uploadProgress, this,
        [this, filename, uploadId](qint64 sent, qint64 total) {
            if (total <= 0) return;
            emit mediaUploadProgress(filename,
                double(sent) / double(total));
            emit mediaUploadProgressById(uploadId, filename, double(sent) / double(total));
        });
    connect(reply, &QNetworkReply::finished, this, [this, reply, filename, uploadId]() {
        reply->deleteLater();
        m_uploadReplies.remove(uploadId);
        emit mediaUploadProgress(filename, 1.0);
        emit mediaUploadProgressById(uploadId, filename, 1.0);
        auto data = reply->readAll();
        if (reply->error() == QNetworkReply::OperationCanceledError) {
            emit mediaUploadError(uploadId, tr("Upload cancelled"));
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            emit mediaUploadError(uploadId, mediaFailureText(reply, data));
            return;
        }
        try {
            auto j = json::parse(data.toStdString());
            QString contentUri = QString::fromStdString(j.value("content_uri", ""));
            if (contentUri.isEmpty()) {
                emit mediaUploadError(uploadId, QStringLiteral("No content_uri in response"));
            } else {
                emit mediaUploaded(uploadId, contentUri);
            }
        } catch (const std::exception& e) {
            emit mediaUploadError(uploadId, QString::fromStdString(e.what()));
        }
    });
}

bool MatrixClient::cancelMediaUpload(const QString& uploadId)
{
    // abort() finishes the reply synchronously with OperationCanceledError,
    // which the handler above reports as mediaUploadError — so the caller's
    // failure path (and the composer's in-flight count) runs exactly once.
    const QPointer<QNetworkReply> reply = m_uploadReplies.value(uploadId);
    if (!reply) return false;
    reply->abort();
    return true;
}

void MatrixClient::getMediaConfig()
{
    // GET /_matrix/media/v3/config: the server's upload ceiling as
    // m.upload.size. A server that does not serve it (404, or no such key)
    // answers 0, which callers read as "unknown".
    auto* reply = makeRequest("GET", QStringLiteral("/_matrix/media/v3/config"));
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        const auto data = reply->readAll();
        qint64 bytes = 0;
        if (reply->error() == QNetworkReply::NoError) {
            const auto j = json::parse(data.toStdString(), nullptr, false);
            if (j.is_object() && j.contains("m.upload.size")
                && j["m.upload.size"].is_number_integer()) {
                bytes = std::max<qint64>(0, j["m.upload.size"].get<qint64>());
            }
        }
        // The limit a long message is checked against before it is uploaded
        // as a file. Unknown keeps the default, as the attachment path does.
        m_maxUploadBytes = bytes > 0 ? bytes : bsfchat::client::share::kDefaultMaxUploadBytes;
        emit mediaConfigResult(bytes);
    });
}

void MatrixClient::getServerLimits()
{
    // Unauthenticated, like the discovery probe: the limits are the same for
    // everyone and the composer needs them before anything else is asked.
    auto* reply = makeRequest("GET", QStringLiteral("/_matrix/client/versions"));
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        const auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) return;
        const auto j = json::parse(data.toStdString(), nullptr, false);
        if (j.is_object()) {
            bool privateChannels = false;
            const auto f = j.find("unstable_features");
            if (f != j.end() && f->is_object()) {
                const auto p = f->find("bsfchat.private_channels");
                privateChannels = p != f->end() && p->is_boolean() && p->get<bool>();
            }
            if (privateChannels != m_serverCreatesPrivateChannels) {
                m_serverCreatesPrivateChannels = privateChannels;
                emit serverFeaturesChanged();
            }
        }
        if (!j.is_object() || !j.contains("bsfchat.limits")) return;
        const auto& lim = j["bsfchat.limits"];

        // Each value falls back to the protocol default when the server does
        // not give a usable one, so an older server changes nothing.
        const int body = bsfchat::net::msglimit::readLimit(lim, "max_message_bytes", m_maxBodyBytes);
        const int formatted = bsfchat::net::msglimit::readLimit(
            lim, "max_formatted_body_bytes", m_maxFormattedBytes);
        if (body == m_maxBodyBytes && formatted == m_maxFormattedBytes) return;
        m_maxBodyBytes = body;
        m_maxFormattedBytes = formatted;
        emit serverLimitsChanged();
    });
}

QString MatrixClient::messageSizeProblem(const json& content) const
{
    return bsfchat::net::msglimit::messageSizeProblem(content, m_maxBodyBytes, m_maxFormattedBytes);
}

QString MatrixClient::mediaDownloadUrl(const QString& mxcUri) const
{
    // mxc://server/mediaId -> https://homeserver/_matrix/media/v3/download/server/mediaId?mt=…&exp=…
    // Empty until a ticket exists; the caller repaints on ticketReady.
    return m_mediaTickets.urlFor(mxcUri);
}

void MatrixClient::getProfile(const QString& userId)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kProfile)
                   + QUrl::toPercentEncoding(userId);

    auto* reply = makeRequest("GET", path);
    connect(reply, &QNetworkReply::finished, this, [this, reply, userId]() {
        reply->deleteLater();
        auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) return;
        // profileResult is emitted even when the body makes no sense, because
        // every consumer treats it as the one and only answer to this fetch:
        // ServerConnection only overwrites its caches on a non-empty name, and
        // the profile card renders an empty avatar URL as the member's initial
        // (see qml/js/ProfileCardAvatar.js). Staying silent instead leaves a
        // card wearing the previous member's photograph forever. The cost is
        // that our own cached avatar URL is cleared by a failed fetch; showing
        // an initial we can justify beats showing a picture we cannot.
        //
        // That applies with more force to the bot flag than to either string.
        // ServerConnection::recordBotFlag is driven off this signal and off
        // nothing else, and it is the answer to a probe that is spent whether
        // or not it is understood — so a handler that returned early here left
        // the account badged Unknown for the rest of the session. The earlier
        // `catch (...) {}` around this body did exactly that for a server
        // answering bare `null`, which is the default state of a fresh
        // registration.
        const auto fields = bsfchat::client::readStringFields(
            data.toStdString(), {"displayname", "avatar_url"});
        if (!fields.warning.isEmpty()) {
            qWarning().noquote() << "[getProfile] unusable body for" << userId
                                 << "-" << fields.warning;
        }

        // `bsfchat.bot` is absent entirely on a server that predates bot
        // accounts and on every human account. Read through QJsonDocument
        // rather than nlohmann so that it cannot throw: toBool(false) folds
        // absent, null and non-boolean together into false, which is the
        // contract the profileResult signal documents. This is the same idiom
        // whoami() uses for the same key. It costs a second parse of a body
        // that is two fields long; not returning early is worth more.
        const bool isBot = QJsonDocument::fromJson(data)
                               .object()
                               .value("bsfchat.bot")
                               .toBool(false);

        emit profileResult(userId, fields.values.at(0), fields.values.at(1),
                           isBot);
    });
}

namespace {

// Decode a Matrix error reply into (status, message), the same way setNickname
// and setRoomState do inline. Factored out here because the four bot calls
// would otherwise repeat it four times, and because there is one rule they all
// must follow that is easy to break by copy-paste: this reads ONLY the error
// fields, never the whole body. A create's SUCCESS body carries the bot's
// access token, and a helper that stringified an arbitrary body would be one
// mistaken call site away from putting it in front of a qWarning.
void decodeMatrixError(QNetworkReply* reply, int* status, QString* message)
{
    *status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QByteArray body = reply->readAll();
    QString msg;
    const auto doc = QJsonDocument::fromJson(body);
    if (doc.isObject()) {
        const auto o = doc.object();
        msg = o.value("error").toString();
        if (msg.isEmpty()) msg = o.value("errcode").toString();
    }
    if (msg.isEmpty()) msg = reply->errorString();
    *message = msg;
}

// The same reading, plus the two things decodeMatrixError throws away: the
// errcode itself and the wait a 429 asks for.
//
// Separate rather than a widening of decodeMatrixError because that function
// has eight call sites whose behaviour must not change, and because this one
// takes the Retry-After header too — a refusal written by something in FRONT of
// the server (a proxy, a load balancer) has that header and no Matrix body at
// all, and a caller that read only the body would report such a refusal as
// having asked for no wait.
//
// Same rule as decodeMatrixError about what it reads: error fields only, never
// the whole body.
bsfchat::net::MatrixFailure decodeMatrixFailure(QNetworkReply* reply)
{
    const int status =
        reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    return bsfchat::net::parseMatrixFailure(status, reply->readAll(),
                                            reply->rawHeader("Retry-After"),
                                            reply->errorString());
}

// The bot admin endpoints. Literal rather than a bsfchat::api_path constant
// because protocol/include/bsfchat/Constants.h is being edited concurrently
// for the MANAGE_BOTS flag; adding a constant there from here would collide.
constexpr QLatin1StringView kBotsPath{"/_matrix/client/v3/bsfchat/bots"};

// Account deactivation. Literal for the same reason as kBotsPath — and
// because this is a Matrix spec path, so a constant in the bsfchat protocol
// library would be filed under the wrong heading.
constexpr QLatin1StringView kDeactivatePath{"/_matrix/client/v3/account/deactivate"};

} // namespace

void MatrixClient::listBots()
{
    auto* reply = makeRequest("GET", QString(kBotsPath));
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            int status = 0;
            QString msg;
            decodeMatrixError(reply, &status, &msg);
            emit botRequestFailed(QStringLiteral("list"), status, msg);
            return;
        }
        const auto doc = QJsonDocument::fromJson(reply->readAll());
        emit botsListed(doc.object().value("bots").toArray());
    });
}

void MatrixClient::createBot(const QString& localpart, const QString& displayName,
                             const QString& description)
{
    QJsonObject body;
    body["localpart"] = localpart;
    // The server fills in a sensible default when either is omitted, so an
    // empty field is sent as an absent key rather than an empty string —
    // otherwise a bot created without a display name would be named "".
    if (!displayName.isEmpty()) body["display_name"] = displayName;
    if (!description.isEmpty()) body["description"] = description;

    auto* reply = makeRequest("POST", QString(kBotsPath),
                              QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            int status = 0;
            QString msg;
            decodeMatrixError(reply, &status, &msg);
            emit botRequestFailed(QStringLiteral("create"), status, msg);
            return;
        }
        // 201 body: {user_id, display_name, token}. This is the only moment
        // the token exists outside the server, so it is read straight into
        // the signal and this scope ends. No trace line, at any level —
        // see the header note on createBot.
        const auto o = QJsonDocument::fromJson(reply->readAll()).object();
        const QString userId = o.value("user_id").toString();
        const QString name = o.value("display_name").toString();
        const QString token = o.value("token").toString();
        if (userId.isEmpty()) {
            // A 201 we cannot read is worse than an error: the bot exists on
            // the server and its token has already been spent. Say so plainly
            // rather than reporting success against an empty id, so the
            // operator knows to look for it in the list and rotate.
            emit botRequestFailed(
                QStringLiteral("create"), 0,
                QStringLiteral("The server created the bot but the reply could "
                               "not be read. Find it in the list and rotate its "
                               "token."));
            return;
        }
        emit botCreated(userId, name, token);
    });
}

void MatrixClient::rotateBotToken(const QString& userId)
{
    const QString path = QString(kBotsPath) + "/"
                         + QString::fromUtf8(QUrl::toPercentEncoding(userId))
                         + "/token";
    // An empty body, not an absent one: POST with no Content-Length behaves
    // differently across proxies and the server expects a JSON request.
    auto* reply = makeRequest("POST", path, QByteArrayLiteral("{}"));
    connect(reply, &QNetworkReply::finished, this, [this, reply, userId]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            int status = 0;
            QString msg;
            decodeMatrixError(reply, &status, &msg);
            emit botRequestFailed(QStringLiteral("rotate"), status, msg);
            return;
        }
        const auto o = QJsonDocument::fromJson(reply->readAll()).object();
        const QString token = o.value("token").toString();
        if (token.isEmpty()) {
            // Same shape of trouble as an unreadable create, and worse in one
            // way: the OLD token has already been invalidated server-side, so
            // the bot is down until someone rotates again successfully.
            emit botRequestFailed(
                QStringLiteral("rotate"), 0,
                QStringLiteral("The server rotated the token but the reply "
                               "could not be read. The bot's old token no "
                               "longer works — rotate again."));
            return;
        }
        emit botTokenRotated(userId, token);
    });
}

void MatrixClient::deactivateBot(const QString& userId)
{
    const QString path = QString(kBotsPath) + "/"
                         + QString::fromUtf8(QUrl::toPercentEncoding(userId));
    auto* reply = makeRequest("DELETE", path);
    connect(reply, &QNetworkReply::finished, this, [this, reply, userId]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            int status = 0;
            QString msg;
            decodeMatrixError(reply, &status, &msg);
            emit botRequestFailed(QStringLiteral("deactivate"), status, msg);
            return;
        }
        emit botDeactivated(userId);
    });
}

namespace {

// Shared body of the two self-role calls: same path, same reply shape, same
// failure signal — only the verb differs. Kept as one function so the reply
// handling cannot drift between add and remove, which is precisely where a
// "the tick came back but the role did not" bug would live.
QString selfRolePath(const QString& roleId)
{
    return QString::fromUtf8(bsfchat::api_path::kSelfRoles) + "/"
           + QString::fromUtf8(QUrl::toPercentEncoding(roleId));
}

} // namespace

void MatrixClient::addSelfRole(const QString& roleId)
{
    // An empty JSON object rather than no body: the role id is in the path and
    // the server wants nothing else, but a PUT with no Content-Length is
    // handled inconsistently by proxies (see rotateBotToken).
    auto* reply = makeRequest("PUT", selfRolePath(roleId), QByteArrayLiteral("{}"));
    connect(reply, &QNetworkReply::finished, this, [this, reply, roleId]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            int status = 0;
            QString msg;
            decodeMatrixError(reply, &status, &msg);
            emit selfRoleFailed(roleId, status, msg);
            return;
        }
        const auto o = QJsonDocument::fromJson(reply->readAll()).object();
        QStringList ids;
        for (const auto& v : o.value(QStringLiteral("role_ids")).toArray()) {
            ids.append(v.toString());
        }
        emit selfRoleChanged(roleId, ids);
    });
}

void MatrixClient::removeSelfRole(const QString& roleId)
{
    auto* reply = makeRequest("DELETE", selfRolePath(roleId));
    connect(reply, &QNetworkReply::finished, this, [this, reply, roleId]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            int status = 0;
            QString msg;
            decodeMatrixError(reply, &status, &msg);
            emit selfRoleFailed(roleId, status, msg);
            return;
        }
        const auto o = QJsonDocument::fromJson(reply->readAll()).object();
        QStringList ids;
        for (const auto& v : o.value(QStringLiteral("role_ids")).toArray()) {
            ids.append(v.toString());
        }
        emit selfRoleChanged(roleId, ids);
    });
}

void MatrixClient::getAccountData(const QString& userId, const QString& type)
{
    auto* reply = makeRequest("GET", bsfchat::net::accountDataPath(userId, type));
    connect(reply, &QNetworkReply::finished, this, [this, reply, type]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            const auto failure = decodeMatrixFailure(reply);
            // 404 is the spec's "this account has never written one", not a
            // failure. Reported separately so a caller cannot draw an empty
            // list for a request that actually fell over — see the header.
            if (failure.status == 404) {
                emit accountDataAbsent(type);
                return;
            }
            emit accountDataError(type, failure);
            return;
        }
        const auto doc = QJsonDocument::fromJson(reply->readAll());
        if (!doc.isObject()) {
            // A 200 whose body is not an object is not a document we can build
            // the next full replacement from, and treating it as an empty one
            // would mean the next write silently cleared the list.
            emit accountDataError(
                type, bsfchat::net::parseMatrixFailure(
                          200, {}, {},
                          QStringLiteral("malformed account data response")));
            return;
        }
        emit accountDataResult(type, doc.object());
    });
}

void MatrixClient::putAccountData(const QString& requestId, const QString& userId,
                                  const QString& type, const QJsonObject& content)
{
    const QByteArray body =
        QJsonDocument(content).toJson(QJsonDocument::Compact);
    auto* reply = makeRequest("PUT", bsfchat::net::accountDataPath(userId, type), body);
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, requestId, type, content]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            emit accountDataStoreError(requestId, type, decodeMatrixFailure(reply));
            return;
        }
        // The server answers {} — it does not echo the document. What it
        // stored is what we sent, so that is what goes back to the caller;
        // inventing an empty object here would have every writer adopt an
        // empty list on every successful write.
        emit accountDataStored(requestId, type, content);
    });
}

// Shared body of the two report calls: same reply shape, same signals, only
// the path and the one extra field differ. Kept as one function so the reply
// handling cannot drift between them — a report that silently did nothing on
// one of the two paths is precisely the bug nobody would notice, because a
// filed report looks exactly like a lost one from the outside.
void MatrixClient::wireReportReply(QNetworkReply* reply, const QString& requestId)
{
    connect(reply, &QNetworkReply::finished, this, [this, reply, requestId]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            emit reportFailed(requestId, decodeMatrixFailure(reply));
            return;
        }
        emit reportFiled(requestId);
    });
}

void MatrixClient::reportEvent(const QString& requestId, const QString& roomId,
                               const QString& eventId, const QString& reason)
{
    const QByteArray body =
        QJsonDocument(bsfchat::net::reportEventBody(reason))
            .toJson(QJsonDocument::Compact);
    wireReportReply(makeRequest("POST",
                                bsfchat::net::reportEventPath(roomId, eventId), body),
                    requestId);
}

void MatrixClient::reportUser(const QString& requestId, const QString& userId,
                              const QString& reason)
{
    const QByteArray body =
        QJsonDocument(bsfchat::net::reportUserBody(reason))
            .toJson(QJsonDocument::Compact);
    wireReportReply(makeRequest("POST", bsfchat::net::reportUserPath(userId), body),
                    requestId);
}

void MatrixClient::deactivateAccount(const QJsonObject& auth)
{
    QJsonObject body;
    // Absent, not an empty object: an empty `auth` is a UIA attempt that
    // completes no stage, and the server would have to decide what that means.
    // Sending nothing is what the spec calls the first request.
    if (!auth.isEmpty()) body.insert(QStringLiteral("auth"), auth);

    auto* reply = makeRequest("POST", QString(kDeactivatePath),
                              QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        const int status =
            reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        // A request that never reached a server has no status and no body to
        // reason about. Reported apart from the status path so the flow cannot
        // read "status 0" as a refusal it should explain to the user.
        if (status == 0) {
            emit deactivateTransportFailure(reply->errorString());
            return;
        }
        // readAll() AFTER watchForTokenRejection has peeked: every status is
        // delivered, 401 included, because the 401 that is a UIA challenge and
        // the 401 that is a dead token are told apart by the BODY. See the
        // header, and net/DeactivateFlow.h for the decision itself.
        const auto doc = QJsonDocument::fromJson(reply->readAll());
        emit deactivateResponse(status, doc.isObject() ? doc.object() : QJsonObject());
    });
}

void MatrixClient::setDisplayName(const QString& userId, const QString& displayName)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kProfile)
                   + QUrl::toPercentEncoding(userId) + "/displayname";

    json body;
    body["displayname"] = displayName.toStdString();
    QByteArray reqBody = QByteArray::fromStdString(body.dump());

    auto* reply = makeRequest("PUT", path, reqBody);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        const QByteArray data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit displayNameUpdateFailed(bsfchat::net::replyFailureText(reply, data));
            return;
        }
        emit displayNameUpdated();
    });
}

void MatrixClient::getNickname(const QString& userId)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kProfile)
                   + QUrl::toPercentEncoding(userId) + "/nickname";

    auto* reply = makeRequest("GET", path);
    connect(reply, &QNetworkReply::finished, this, [this, reply, userId]() {
        reply->deleteLater();
        auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) return;
        // The key is absent when no nickname is set, which maps to an empty
        // QString — the same value the editor uses to mean "cleared". A body
        // that cannot be read at all maps there too and says so in the log:
        // an editor left with no signal cannot tell "loaded, none" from
        // "never answered", so it would sit disabled forever.
        const auto fields =
            bsfchat::client::readStringFields(data.toStdString(), {"nickname"});
        if (!fields.warning.isEmpty()) {
            qWarning().noquote() << "[getNickname] unusable body for" << userId
                                 << "-" << fields.warning;
        }
        emit nicknameResult(userId, fields.values.at(0));
    });
}

void MatrixClient::setNickname(const QString& userId, const QString& nickname)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kProfile)
                   + QUrl::toPercentEncoding(userId) + "/nickname";

    json body;
    // Explicit null rather than "" for a clear. The server accepts both, but null
    // is the documented spelling and keeps the intent readable on the wire; an
    // empty string is never a storable nickname.
    if (nickname.isEmpty()) body["nickname"] = nullptr;
    else body["nickname"] = nickname.toStdString();
    QByteArray reqBody = QByteArray::fromStdString(body.dump());

    auto* reply = makeRequest("PUT", path, reqBody);
    connect(reply, &QNetworkReply::finished, this, [this, reply, userId, nickname]() {
        reply->deleteLater();
        if (reply->error() == QNetworkReply::NoError) {
            emit nicknameUpdated(userId, nickname);
            return;
        }

        // Decode status + Matrix error body, same as setRoomState: this endpoint
        // is permission-gated, so a silent failure would render as a rename that
        // appeared to work until the next sync overwrote it.
        int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QByteArray respBody = reply->readAll();
        QString msg;
        auto doc = QJsonDocument::fromJson(respBody);
        if (doc.isObject()) {
            auto o = doc.object();
            msg = o.value("error").toString();
            if (msg.isEmpty()) msg = o.value("errcode").toString();
        }
        if (msg.isEmpty()) msg = reply->errorString();
        qWarning().noquote() << "[setNickname] FAIL" << status << userId << "-" << msg;
        emit nicknameError(userId, status, msg);
    });
}

void MatrixClient::putPresence(const QString& userId,
                                const QString& presence,
                                const QString& statusMessage)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kPresence)
                   + QUrl::toPercentEncoding(userId) + "/status";

    json body;
    body["presence"] = presence.toStdString();
    if (!statusMessage.isEmpty()) {
        body["status_msg"] = statusMessage.toStdString();
    }
    QByteArray reqBody = QByteArray::fromStdString(body.dump());

    auto* reply = makeRequest("PUT", path, reqBody);
    // Only ever sent for the user's own choice (status picker), so a refusal
    // is reported: the picker showed the new state while the server kept the
    // old one (audit 3).
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        const QByteArray data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError)
            emit presenceUpdateFailed(bsfchat::net::replyFailureText(reply, data));
    });
}

void MatrixClient::setAvatarUrl(const QString& userId, const QString& avatarUrl)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kProfile)
                   + QUrl::toPercentEncoding(userId) + "/avatar_url";

    json body;
    body["avatar_url"] = avatarUrl.toStdString();
    QByteArray reqBody = QByteArray::fromStdString(body.dump());

    auto* reply = makeRequest("PUT", path, reqBody);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        const QByteArray data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            // Was dropped: the upload succeeded, the profile write was
            // refused, and the user saw nothing at all.
            emit avatarUrlUpdateFailed(bsfchat::net::replyFailureText(reply, data));
            return;
        }
        emit avatarUrlUpdated();
    });
}

void MatrixClient::setTyping(const QString& roomId, const QString& userId,
                              bool typing, int timeout)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kTyping)
                   + QUrl::toPercentEncoding(roomId) + "/typing/"
                   + QUrl::toPercentEncoding(userId);

    json content;
    content["typing"] = typing;
    if (typing) {
        content["timeout"] = timeout;
    }
    QByteArray body = QByteArray::fromStdString(content.dump());

    auto* reply = makeRequest("PUT", path, body);
    connect(reply, &QNetworkReply::finished, this, [reply]() {
        reply->deleteLater();
        // Fire and forget — no response processing needed
    });
}

void MatrixClient::sendReadMarker(const QString& roomId, const QString& eventId,
                                  std::function<void(bool ok, bool transient)> done)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId) + "/read_marker";

    // A named event: the server moves the marker to THAT event (never back).
    // Empty body — server marks current max position as read for this user.
    QByteArray body = "{}";
    if (!eventId.isEmpty())
        body = QByteArray::fromStdString(
            json{{"m.fully_read", eventId.toStdString()}}.dump());
    auto* reply = makeRequest("POST", path, body);
    connect(reply, &QNetworkReply::finished, this, [reply, roomId, done]() {
        reply->deleteLater();
        if (done) {
            const int code =
                reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const bool ok = reply->error() == QNetworkReply::NoError;
            const bool transient = !ok
                && reply->error() != QNetworkReply::OperationCanceledError
                && (code == 0 || code == 429 || code >= 500);
            done(ok, transient);
        }
        // The result is not acted on — the server pushes the new count via
        // sync and there is nothing useful to retry here — but it IS logged.
        // This was previously a silent fire-and-forget, which meant a read
        // marker that the server refused (403 from the VIEW_CHANNEL check on
        // handle_read_marker) or that never left a suspending phone looked
        // exactly like one that worked, from both ends. "Unread never
        // clears" is then unfalsifiable from a log.
        if (reply->error() == QNetworkReply::NoError) return;
        const int status =
            reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        qWarning().noquote() << "[readMarker] FAIL" << status << roomId
                             << "-" << reply->errorString();
    });
}

void MatrixClient::searchMessages(const QString& searchTerm, int limit,
                                   const QString& nextBatch, const QStringList& senders)
{
    // No api_path constant for this yet — protocol/ is owned elsewhere, so the
    // path is spelled here rather than adding one.
    static constexpr QLatin1StringView kSearchPath{"/_matrix/client/v3/search"};

    json body;
    // The server requires search_categories.room_events; anything else is a
    // 400. `order_by` defaults to "rank" server-side, which is what a search box
    // wants — most relevant first, not most recent.
    json roomEvents;
    roomEvents["search_term"] = searchTerm.toStdString();
    roomEvents["filter"] = json{{"limit", limit}};
    if (!senders.isEmpty()) {
        json arr = json::array();
        for (const auto& u : senders) arr.push_back(u.toStdString());
        roomEvents["filter"]["senders"] = std::move(arr);
    }
    body["search_categories"] = json{{"room_events", std::move(roomEvents)}};
    if (!nextBatch.isEmpty()) body["next_batch"] = nextBatch.toStdString();

    auto* reply = makeRequest("POST", QString(kSearchPath),
                              QByteArray::fromStdString(body.dump()));
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, searchTerm, nextBatch]() {
        reply->deleteLater();
        const auto data = reply->readAll();
        const int status = reply->attribute(
            QNetworkRequest::HttpStatusCodeAttribute).toInt();

        // A protocol error still has a body worth parsing (Matrix puts errcode /
        // error in it), so only a genuinely bodyless transport failure — DNS,
        // connection refused, TLS — takes the searchFailed path.
        if (reply->error() != QNetworkReply::NoError && data.isEmpty()) {
            emit searchFailed(searchTerm, reply->errorString());
            return;
        }
        emit searchResult(searchTerm, nextBatch,
                          bsfchat::client::parseSearchResponse(status, data));
    });
}

// Path builder shared by the notify-level GET and PUT. No api_path constant
// exists for the bsfchat.* namespace and protocol/ is owned elsewhere.
static QString notifyLevelPath(const QString& roomId)
{
    return QStringLiteral("/_matrix/client/v3/bsfchat/rooms/")
           + QString::fromUtf8(QUrl::toPercentEncoding(roomId))
           + QStringLiteral("/notify_level");
}

void MatrixClient::getRoomNotifyLevel(const QString& roomId)
{
    if (roomId.isEmpty()) return;
    auto* reply = makeRequest("GET", notifyLevelPath(roomId));
    connect(reply, &QNetworkReply::finished, this, [this, reply, roomId]() {
        reply->deleteLater();
        const auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit roomNotifyLevelError(roomId, bsfchat::net::replyFailureText(reply, data));
            return;
        }
        try {
            auto j = json::parse(data.toStdString());
            emit roomNotifyLevelResult(roomId,
                QString::fromStdString(j.value("level", "")),
                j.value("is_default", true));
        } catch (const std::exception& e) {
            emit roomNotifyLevelError(roomId, QString::fromStdString(e.what()));
        }
    });
}

void MatrixClient::setRoomNotifyLevel(const QString& roomId, const QString& level)
{
    if (roomId.isEmpty() || level.isEmpty()) return;
    json body;
    body["level"] = level.toStdString();
    auto* reply = makeRequest("PUT", notifyLevelPath(roomId),
                              QByteArray::fromStdString(body.dump()));
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, roomId, level]() {
        reply->deleteLater();
        const auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit roomNotifyLevelError(roomId, bsfchat::net::replyFailureText(reply, data));
            return;
        }
        // Echo the accepted value back through the same signal the GET uses, so
        // a listener has one code path. is_default is false by construction —
        // an explicit PUT is exactly what stops it being the default.
        emit roomNotifyLevelResult(roomId, level, false);
    });
}

void MatrixClient::setPusher(const QByteArray& body,
                             std::function<void(int, const QByteArray&, bool)> done)
{
    auto* reply = makeRequest("POST", QStringLiteral("/_matrix/client/v3/pushers/set"), body);
    connect(reply, &QNetworkReply::finished, this, [reply, done = std::move(done)]() {
        reply->deleteLater();
        const QByteArray data = reply->readAll();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (done) done(status, data, status == 0 && reply->error() != QNetworkReply::NoError);
    });
}

QString MatrixClient::voiceJoinRefusalText(const QByteArray& body)
{
    const QJsonObject err = QJsonDocument::fromJson(body).object();
    if (err.value(QStringLiteral("bsfchat.errcode")).toString()
        != QLatin1String(kVoiceChannelFullCode)) {
        return QString();
    }
    return voice::channelFullText(err.value(QStringLiteral("max_participants")).toInt(0));
}

void MatrixClient::joinVoice(const QString& roomId, const QString& deviceId)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId) + "/voice/join";

    json body = json::object();
    if (!deviceId.isEmpty()) body["device_id"] = deviceId.toStdString();
    auto* reply = makeRequest("POST", path, QByteArray::fromStdString(body.dump()));
    connect(reply, &QNetworkReply::finished, this, [this, reply, roomId]() {
        reply->deleteLater();
        auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            // The participant cap gets a sentence, not a raw body.
            QString text = voiceJoinRefusalText(data);
            if (text.isEmpty()) text = bsfchat::net::replyFailureText(reply, data);
            emit voiceError(text);
            emit voiceJoinError(roomId, text);
            return;
        }
        try {
            auto doc = QJsonDocument::fromJson(data);
            const QJsonObject body = doc.object();
            QJsonArray members = body.value("members").toArray();
            emit voiceJoined(roomId, members);
            emit voiceJoinedSession(
                roomId, members, body.value("session_id").toString(),
                qint64(body.value("joined_at").toDouble(0)));
        } catch (...) {
            emit voiceError("Failed to parse voice join response");
            emit voiceJoinError(roomId,
                                QStringLiteral("Failed to parse voice join response"));
        }
    });
}

void MatrixClient::leaveVoice(const QString& roomId, const QString& sessionId)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId) + "/voice/leave";

    // Echoing the token lets the server ignore a leave that belongs to a
    // membership it has already replaced (it answers 200 with
    // {"changed":false,"reason":"stale_session"}), so a late leave cannot
    // cancel a fresh join. Omitted entirely against older servers.
    json body = json::object();
    if (!sessionId.isEmpty()) body["session_id"] = sessionId.toStdString();
    auto* reply = makeRequest("POST", path,
                              QByteArray::fromStdString(body.dump()));
    connect(reply, &QNetworkReply::finished, this, [this, reply, roomId]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            const QString body = QString::fromUtf8(reply->readAll());
            emit voiceError(body);
            emit voiceLeaveError(roomId, body);
            return;
        }
        emit voiceLeft(roomId);
    });
}

void MatrixClient::getVoiceMembers(const QString& roomId, quint64 seq)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId) + "/voice/members";

    auto* reply = makeRequest("GET", path);
    connect(reply, &QNetworkReply::finished, this, [this, reply, roomId, seq]() {
        reply->deleteLater();
        auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit voiceError(bsfchat::net::replyFailureText(reply, data));
            emit voiceMembersError(roomId, bsfchat::net::replyFailureText(reply, data));
            return;
        }
        auto doc = QJsonDocument::fromJson(data);
        QJsonArray members = doc.object().value("members").toArray();
        emit voiceMembersResult(roomId, members, seq);
    });
}

void MatrixClient::updateVoiceState(const QString& roomId, bool muted,
                                    bool deafened, const QString& sessionId)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId) + "/voice/state";

    json content;
    content["muted"] = muted;
    content["deafened"] = deafened;
    if (!sessionId.isEmpty()) content["session_id"] = sessionId.toStdString();
    QByteArray body = QByteArray::fromStdString(content.dump());

    auto* reply = makeRequest("PUT", path, body);
    connect(reply, &QNetworkReply::finished, this, [this, reply, roomId]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            const QString err = QString::fromUtf8(reply->readAll());
            const int status = reply->attribute(
                QNetworkRequest::HttpStatusCodeAttribute).toInt();
            emit voiceError(err);
            // 403 here is not "you may not mute" — the server returns it
            // when the row it holds has a newer session token than ours,
            // i.e. we were reaped or replaced. It never re-activates a
            // reaped row, so the caller must re-POST voice/join.
            if (status == 403) emit voiceStateSuperseded(roomId);
            // No status (network/timeout), 408, 429 and 5xx are worth a
            // retry; VoiceSession leaves the local toggle alone for them.
            const bool transient = status == 0 || status == 408
                || status == 429 || status >= 500;
            emit voiceStateError(roomId, err, transient);
            return;
        }
        emit voiceStateUpdated(roomId);
    });
}

void MatrixClient::updateVoiceMediaState(const QString& roomId,
                                         bool screenSharing, bool cameraOn,
                                         const QString& sessionId)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId) + "/voice/state";

    // Deliberately omits muted/deafened — the server treats omitted
    // keys as "unchanged", so this announcement can never reset a
    // mute state written by updateVoiceState().
    json content;
    content["screen_sharing"] = screenSharing;
    content["camera_on"] = cameraOn;
    if (!sessionId.isEmpty()) content["session_id"] = sessionId.toStdString();
    QByteArray body = QByteArray::fromStdString(content.dump());

    auto* reply = makeRequest("PUT", path, body);
    connect(reply, &QNetworkReply::finished, this, [this, reply, roomId]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            const QString err = QString::fromUtf8(reply->readAll());
            const int status = reply->attribute(
                QNetworkRequest::HttpStatusCodeAttribute).toInt();
            emit voiceError(err);
            // 403 here is not "you may not mute" — the server returns it
            // when the row it holds has a newer session token than ours,
            // i.e. we were reaped or replaced. It never re-activates a
            // reaped row, so the caller must re-POST voice/join.
            if (status == 403) emit voiceStateSuperseded(roomId);
            emit voiceMediaStateError(roomId, err);
            return;
        }
        emit voiceMediaStateUpdated(roomId);
    });
}

void MatrixClient::createVoiceChannel(const QString& name)
{
    json content;
    content["name"] = name.toStdString();
    content["voice"] = true;
    content["visibility"] = "private";
    QByteArray body = QByteArray::fromStdString(content.dump());

    auto* reply = makeRequest("POST", QString::fromUtf8(bsfchat::api_path::kCreateRoom), body);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit voiceError(bsfchat::net::replyFailureText(reply, data));
            return;
        }
        try {
            auto j = json::parse(data.toStdString());
            bsfchat::CreateRoomResponse resp;
            bsfchat::from_json(j, resp);
            emit voiceChannelCreated(QString::fromStdString(resp.room_id));
        } catch (const std::exception& e) {
            emit voiceError(QString::fromStdString(e.what()));
        }
    });
}

void MatrixClient::getRoomMessages(const QString& roomId, const QString& from,
                                    const QString& dir, int limit)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId) + "/messages";

    QUrl url = buildUrl(path);
    QUrlQuery query;
    query.addQueryItem("dir", dir);
    query.addQueryItem("limit", QString::number(limit));
    if (!from.isEmpty()) {
        query.addQueryItem("from", from);
    }
    url.setQuery(query);

    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    if (!m_accessToken.isEmpty()) {
        request.setRawHeader("Authorization", ("Bearer " + m_accessToken).toUtf8());
    }

    auto* reply = m_nam.get(request);
    watchForTokenRejection(reply);
    connect(reply, &QNetworkReply::finished, this, [this, reply, roomId, from]() {
        reply->deleteLater();
        auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit messagesError(roomId, from, bsfchat::net::replyFailureText(reply, data));
            return;
        }
        try {
            auto j = json::parse(data.toStdString());
            bsfchat::MessagesResponse resp;
            bsfchat::from_json(j, resp);
            emit messagesResult(roomId, from, resp);
        } catch (const std::exception& e) {
            emit messagesError(roomId, from, QString::fromStdString(e.what()));
        }
    });
}

void MatrixClient::whoami()
{
    auto* reply = makeRequest("GET", "/_matrix/client/v3/account/whoami");
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) return;
        auto doc = QJsonDocument::fromJson(reply->readAll());
        const auto o = doc.object();
        const QString userId = o.value("user_id").toString();
        // Absent on a server without bot support, and on every human account.
        // toBool(false) collapses absent/null/false, which is what we want —
        // see the note on the whoamiResult signal.
        const bool isBot = o.value("bsfchat.bot").toBool(false);
        if (!userId.isEmpty()) emit whoamiResult(userId, isBot);
    });
}

void MatrixClient::getTurnConfig()
{
    auto* reply = makeRequest("GET", "/_matrix/client/v3/voip/turnServer");
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit voiceError(bsfchat::net::replyFailureText(reply, data));
            emit turnConfigError(bsfchat::net::replyFailureText(reply, data));
            return;
        }
        auto doc = QJsonDocument::fromJson(data);
        emit turnConfigResult(doc.object());
    });
}

void MatrixClient::createCategoryRoom(const QString& name)
{
    json content;
    content["name"] = name.toStdString();
    content["is_category"] = true;
    content["visibility"] = "private";
    QByteArray body = QByteArray::fromStdString(content.dump());

    auto* reply = makeRequest("POST", QString::fromUtf8(bsfchat::api_path::kCreateRoom), body);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        auto data = reply->readAll();
        // Category creation answers on its own categoryRoomCreated signal, so
        // it needs no token; its failures still ride createRoomError, with an
        // empty token that no awaitTokenedReply handler will claim.
        if (reply->error() != QNetworkReply::NoError) {
            emit createRoomError(QString(), bsfchat::net::replyFailureText(reply, data));
            return;
        }
        try {
            auto j = json::parse(data.toStdString());
            bsfchat::CreateRoomResponse resp;
            bsfchat::from_json(j, resp);
            emit categoryRoomCreated(QString::fromStdString(resp.room_id));
        } catch (const std::exception& e) {
            emit createRoomError(QString(), QString::fromStdString(e.what()));
        }
    });
}

void MatrixClient::createChannelInCategory(const QString& requestId, const QString& name,
                                           const QString& categoryId, bool isVoice,
                                           bool makePrivate)
{
    json content;
    content["name"] = name.toStdString();
    // Public = auto-joined by every user. Channel-level visibility is
    // enforced by VIEW_CHANNEL overrides, not by Matrix invite-only semantics.
    content["visibility"] = "public";
    if (!categoryId.isEmpty()) {
        content["parent_id"] = categoryId.toStdString();
    }
    if (isVoice) {
        content["voice"] = true;
    }
    if (makePrivate) {
        content["bsfchat.private"] = true;
    }
    QByteArray body = QByteArray::fromStdString(content.dump());

    auto* reply = makeRequest("POST", QString::fromUtf8(bsfchat::api_path::kCreateRoom), body);
    connect(reply, &QNetworkReply::finished, this, [this, reply, requestId]() {
        reply->deleteLater();
        auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit createRoomError(requestId, bsfchat::net::replyFailureText(reply, data));
            return;
        }
        try {
            auto j = json::parse(data.toStdString());
            bsfchat::CreateRoomResponse resp;
            bsfchat::from_json(j, resp);
            if (j.is_object()) {
                const auto p = j.find("bsfchat.private");
                if (p != j.end() && p->is_boolean() && p->get<bool>())
                    emit createRoomMadePrivate(requestId);
            }
            emit createRoomSuccess(requestId, QString::fromStdString(resp.room_id));
        } catch (const std::exception& e) {
            emit createRoomError(requestId, QString::fromStdString(e.what()));
        }
    });
}

void MatrixClient::moveChannel(const QString& roomId, const QString& categoryId)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId) + "/category";

    json content;
    content["parent_id"] = categoryId.toStdString();
    QByteArray body = QByteArray::fromStdString(content.dump());

    auto* reply = makeRequest("PUT", path, body);
    connect(reply, &QNetworkReply::finished, this, [this, reply, roomId]() {
        reply->deleteLater();
        const QByteArray data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit channelMoveFailed(roomId, bsfchat::net::replyFailureText(reply, data));
            return;
        }
        emit channelMoved();
    });
}

void MatrixClient::setChannelOrder(const QString& roomId, int order)
{
    // PUT /rooms/{id}/order, not a raw bsfchat.room.category state write: the
    // state event holds parent_id AND order, and writing {"order":N} on its
    // own un-filed every dragged channel from its category (audit 3, #7). The
    // server's endpoint keeps the stored parent_id and replaces only the order.
    json content;
    content["order"] = order;
    QByteArray body = QByteArray::fromStdString(content.dump());

    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId) + "/order";

    auto* reply = makeRequest("PUT", path, body);
    connect(reply, &QNetworkReply::finished, this, [this, reply, roomId]() {
        reply->deleteLater();
        const QByteArray data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit channelOrderFailed(roomId, bsfchat::net::replyFailureText(reply, data));
            return;
        }
        emit channelOrderSet();
    });
}

void MatrixClient::setRoomState(const QString& roomId, const QString& eventType,
                                 const QString& stateKey, const QByteArray& content)
{
    // Encode every user-supplied path segment. state_key in particular can
    // be a user ID (@user:host) or "role:<id>" / "user:<mxid>" — the ":" and
    // "@" need to survive the trip through Qt's URL parser and httplib's
    // server-side route regex without being interpreted as URL syntax.
    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId) + "/state/"
                   + QUrl::toPercentEncoding(eventType) + "/"
                   + QUrl::toPercentEncoding(stateKey);

    auto* reply = makeRequest("PUT", path, content);
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, roomId, eventType, stateKey]() {
        reply->deleteLater();
        if (reply->error() == QNetworkReply::NoError) {
            emit stateEventSent(roomId, eventType, stateKey);
            return;
        }

        // Decode the HTTP status + Matrix error body so the caller can show
        // a toast instead of silently swallowing a 403/500. Without this,
        // "Save assignments" in ServerSettings looked successful even when
        // the server rejected the state write for permission reasons.
        int status = reply->attribute(
            QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QByteArray body = reply->readAll();
        QString msg;
        auto doc = QJsonDocument::fromJson(body);
        if (doc.isObject()) {
            auto o = doc.object();
            msg = o.value("error").toString();
            if (msg.isEmpty()) msg = o.value("errcode").toString();
        }
        if (msg.isEmpty()) msg = reply->errorString();
        qWarning().noquote() << "[setRoomState] FAIL" << status
                             << eventType << stateKey
                             << "-" << msg;
        emit stateEventError(roomId, eventType, stateKey, status, msg);
    });
}

void MatrixClient::getRoomState(const QString& roomId, const QString& eventType,
                                 const QString& stateKey)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId) + "/state/"
                   + eventType + "/" + stateKey;

    auto* reply = makeRequest("GET", path);
    connect(reply, &QNetworkReply::finished, this, [this, reply, roomId, eventType]() {
        reply->deleteLater();
        auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            return;
        }
        auto doc = QJsonDocument::fromJson(data);
        emit roomStateResult(roomId, eventType, doc.object());
    });
}

void MatrixClient::setMemberRoles(const QString& roomId, const QString& userId,
                                   const QStringList& roleIds)
{
    QJsonArray arr;
    for (const auto& id : roleIds) arr.append(id);
    QJsonObject body{{"role_ids", arr}};
    QByteArray payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
    setRoomState(roomId, QString::fromUtf8(bsfchat::event_type::kMemberRoles), userId, payload);
}

void MatrixClient::setChannelPermission(const QString& roomId, const QString& targetKey,
                                         quint64 allow, quint64 deny)
{
    QString hexAllow = QStringLiteral("0x") + QString::number(allow, 16);
    QString hexDeny = QStringLiteral("0x") + QString::number(deny, 16);
    QJsonObject body{{"allow", hexAllow}, {"deny", hexDeny}};
    QByteArray payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
    setRoomState(roomId, QString::fromUtf8(bsfchat::event_type::kChannelPermissions),
                 targetKey, payload);
}

void MatrixClient::setChannelSlowmode(const QString& roomId, int seconds)
{
    QJsonObject body{{"slowmode_seconds", seconds}};
    QByteArray payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
    setRoomState(roomId, QString::fromUtf8(bsfchat::event_type::kChannelSettings),
                 QString(), payload);
}

void MatrixClient::redactEvent(const QString& requestId, const QString& roomId,
                               const QString& eventId, const QString& reason)
{
    QString txn = QUuid::createUuid().toString(QUuid::WithoutBraces);
    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId) + "/redact/"
                   + QUrl::toPercentEncoding(eventId) + "/" + txn;

    QJsonObject body;
    if (!reason.isEmpty()) body["reason"] = reason;
    QByteArray payload = QJsonDocument(body).toJson(QJsonDocument::Compact);

    auto* reply = makeRequest("PUT", path, payload);
    connect(reply, &QNetworkReply::finished, this, [this, reply, requestId, eventId]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            emit redactFailed(requestId, QString::fromUtf8(reply->readAll()));
            return;
        }
        emit redactSucceeded(requestId, eventId);
    });
}

void MatrixClient::sendReaction(const QString& roomId, const QString& targetEventId,
                                  const QString& emoji)
{
    const QString txnId = bsfchat::client::msgcontent::nextTxnId(u"rx");

    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId)
                   + "/send/m.reaction/" + txnId;

    json content;
    content["m.relates_to"] = {
        {"rel_type", "m.annotation"},
        {"event_id", targetEventId.toStdString()},
        {"key", emoji.toStdString()},
    };

    QByteArray reqBody = QByteArray::fromStdString(content.dump());
    auto* reply = makeRequest("PUT", path, reqBody);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            emit sendMessageError(QString::fromUtf8(reply->readAll()));
        }
    });
}

void MatrixClient::redactReaction(const QString& roomId, const QString& reactionEventId)
{
    // Reuse redactEvent — same server route for any event id. No request id:
    // nothing is waiting on the answer for a reaction toggle.
    redactEvent(QString(), roomId, reactionEventId, QString());
}

void MatrixClient::inviteUser(const QString& roomId, const QString& userId)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId) + "/invite";
    QJsonObject body{{"user_id", userId}};
    QByteArray payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
    auto* reply = makeRequest("POST", path, payload);
    connect(reply, &QNetworkReply::finished, this, [this, reply, roomId, userId]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            int status = 0;
            QString msg;
            decodeMatrixError(reply, &status, &msg);
            emit inviteFailed(roomId, userId, status, msg);
            return;
        }
        // The body is `{}` in every success case and carries nothing worth
        // reading — see inviteSucceeded for why there is no bot/human flag
        // in it to look for.
        emit inviteSucceeded(roomId, userId);
    });
}

void MatrixClient::kickUser(const QString& roomId, const QString& userId, const QString& reason,
                        const QString& requestId)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId) + "/kick";
    QJsonObject body{{"user_id", userId}};
    if (!reason.isEmpty()) body["reason"] = reason;
    QByteArray payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
    auto* reply = makeRequest("POST", path, payload);
    connectModerationReply(reply, requestId, roomId);
}

void MatrixClient::banUser(const QString& roomId, const QString& userId, const QString& reason,
                        const QString& requestId)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId) + "/ban";
    QJsonObject body{{"user_id", userId}};
    if (!reason.isEmpty()) body["reason"] = reason;
    QByteArray payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
    auto* reply = makeRequest("POST", path, payload);
    connectModerationReply(reply, requestId, roomId);
}

void MatrixClient::unbanUser(const QString& roomId, const QString& userId,
                             const QString& requestId)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kRoomPrefix)
                   + QUrl::toPercentEncoding(roomId) + "/unban";
    QJsonObject body{{"user_id", userId}};
    QByteArray payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
    auto* reply = makeRequest("POST", path, payload);
    connectModerationReply(reply, requestId, roomId);
}

void MatrixClient::getServerBans(const QString& after)
{
    QString path = QString::fromUtf8(bsfchat::api_path::kServerBans)
                   + QStringLiteral("?limit=")
                   + QString::number(bsfchat::limits::kMaxServerBanLimit);
    if (!after.isEmpty()) path += QStringLiteral("&after=") + QUrl::toPercentEncoding(after);
    auto* reply = makeRequest("GET", path);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        const QByteArray data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit serverBansFailed(
                reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(),
                bsfchat::net::replyFailureText(reply, data));
            return;
        }
        const QJsonObject o = QJsonDocument::fromJson(data).object();
        emit serverBansPage(o.value(QStringLiteral("bans")).toArray(),
                            o.value(QStringLiteral("next_from")).toString());
    });
}

void MatrixClient::connectModerationReply(QNetworkReply* reply, const QString& requestId,
                                          const QString& roomId)
{
    connect(reply, &QNetworkReply::finished, this, [this, reply, requestId, roomId]() {
        reply->deleteLater();
        const QByteArray data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) {
            emit moderationReplied(requestId, roomId, false,
                                   bsfchat::net::replyFailureText(reply, data));
            return;
        }
        emit moderationReplied(requestId, roomId, true, QString());
    });
}

void MatrixClient::previewUrl(const QString& url)
{
    // Standard Matrix media endpoint. Authenticated: the server rate-limits
    // and logs per user, and an anonymous preview fetcher is an open proxy.
    const QString path = QStringLiteral("/_matrix/media/v3/preview_url?url=")
                         + QString::fromLatin1(QUrl::toPercentEncoding(url));
    auto* reply = makeRequest("GET", path);
    if (!reply) {
        emit linkPreviewFailed(url, bsfchat::net::parseMatrixFailure(
                                        0, {}, {}, QStringLiteral("request not sent")));
        return;
    }
    connect(reply, &QNetworkReply::finished, this, [this, reply, url]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            emit linkPreviewFailed(url, decodeMatrixFailure(reply));
            return;
        }
        // A handful of short strings. Anything much bigger is not a preview,
        // whatever the server thinks it is.
        constexpr qint64 kMaxBodyBytes = 64 * 1024;
        const QByteArray data = reply->read(kMaxBodyBytes + 1);
        const auto doc = data.size() > kMaxBodyBytes ? QJsonDocument()
                                                     : QJsonDocument::fromJson(data);
        if (!doc.isObject()) {
            emit linkPreviewFailed(url, bsfchat::net::parseMatrixFailure(
                                            200, {}, {},
                                            QStringLiteral("malformed preview response")));
            return;
        }
        emit linkPreviewResult(url, doc.object());
    });
}
