#include "net/ServerConnection.h"
#include "net/VoiceErrorText.h"

#include <utility>
#include "net/MatrixClient.h"
#include "net/SyncLoop.h"
#include "net/SyncBackoff.h"
#include "net/AuthError.h"
#include "net/TokenedReply.h"
#include "net/SnapshotGate.h"
#include "net/IgnoredUsers.h"
#include "net/LinkPreviewCache.h"
#include "net/MemberJson.h"
#include "net/MessageContent.h"
#include "net/RoomRemoval.h"
#include "model/RoomListModel.h"
#include "model/MessageModel.h"
#include "model/MemberListModel.h"
#include "model/BlockedUsersModel.h"
#include "model/BotAdminModel.h"
#include "model/ChannelInviteModel.h"
#include "model/SelfRoleModel.h"
#include "util/EventGuard.h"
#include "util/JsonSafe.h"
#include "util/MarkdownParser.h"
#include "util/MediaUrl.h"
#include "util/MemberCache.h"
#include "util/MentionBadge.h"
#include "util/TypingExpiry.h"
#include "util/ModerationScope.h"
#include "util/PermissionMath.h"
#include "util/SedEdit.h"
#include "util/TimelineTrace.h"
#include "identity/IdentityClient.h"
#include "identity/OidcRequest.h"
#include "core/AttachmentPolicy.h"
#include "core/SharePolicy.h"
#include "core/MediaDownloader.h"
#include "core/Settings.h"
#include "core/ReadState.h"
#include "store/LocalCache.h"
#include "store/RoomTimelineCache.h"
#include "voice/CallSignalCodec.h"
#include "voice/VoiceRosterReconcile.h"
#include "voice/VoiceTransportSelector.h"
#ifdef BSFCHAT_VOICE_ENABLED
#include "voice/VoiceEngine.h"
#include "voice/AudioEngine.h"
#include "voice/NotificationSounds.h"
#include "voice/video/VideoStreamRegistry.h"
#endif

#include <QFile>
#include <QSettings>
#include <QUrl>
#include <QDateTime>
#include <algorithm>
#include <cmath>
#include <memory>
#include <limits>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QFileInfo>
#include <QMimeDatabase>
#include <QUrl>

#include <bsfchat/Constants.h>
#include <bsfchat/Permissions.h>
#include <nlohmann/json.hpp>

// Every read of event content goes through these (util/JsonSafe.h): the
// content is the sender's, and a throwing nlohmann read is a remote crash.
namespace js = bsfchat::jsonsafe;

// V-H4's other half: on macOS/iOS (and Android) the FIRST QAudioSource
// open is what triggers the OS microphone prompt, and until the user
// answers it the device produces silence. Asking BEFORE voice/join means
// the answer is in by the time AudioEngine::start runs, so a denial fails
// the start (and unwinds the join) instead of joining the user in
// silently. QPermission is Qt 6.5+; older Qt just skips this.
#if QT_CONFIG(permissions)
#include <QCoreApplication>
#include <QGuiApplication>
#include <QPointer>
#include <QPermissions>
#endif

// How long read-marker advances are gathered before the one POST that carries
// them (ServerConnection::m_pendingReadMarkers). Long enough to cover the
// burst a room entry produces, short enough that another device sees the
// channel read effectively at once.
static constexpr int kReadMarkerCoalesceMs = 750;
// Network/server failures of one read marker retried this many times.
static constexpr int kReadMarkerMaxRetries = 3;

// HistoryFillStop as a word, for the channel-switch trace. Not a QMetaEnum:
// util/HistoryFill.h is header-only and Qt-Core-free on purpose, so that its
// rules can be tested without a model, a network or an event loop, and giving
// it a Q_ENUM would end that.
static const char* historyStopName(bsfchat::client::HistoryFillStop stop)
{
    using bsfchat::client::HistoryFillStop;
    switch (stop) {
    case HistoryFillStop::None:        return "None";
    case HistoryFillStop::Filled:      return "Filled";
    case HistoryFillStop::StartOfRoom: return "StartOfRoom";
    case HistoryFillStop::PageCap:     return "PageCap";
    case HistoryFillStop::Failed:      return "Failed";
    }
    return "?";
}

// @localpart:host → localpart. Anything that is not an mxid comes back
// unchanged, so this is safe on a string that is already a name.
static QString localpartOf(const QString& mxid)
{
    if (mxid.startsWith('@')) {
        const int colon = mxid.indexOf(':');
        if (colon > 1) return mxid.mid(1, colon - 1);
    }
    return mxid;
}

ServerConnection::ServerConnection(const QString& serverUrl, QObject* parent)
    : QObject(parent)
    , m_client(new MatrixClient(this))
    , m_syncLoop(new SyncLoop(m_client, this))
    , m_cache(new LocalCache(this))
#ifdef BSFCHAT_VOICE_ENABLED
    , m_sounds(new NotificationSounds(this))
#endif
    , m_roomListModel(new RoomListModel(this))
    , m_messageModel(new MessageModel(this))
    , m_memberListModel(new MemberListModel(this))
    , m_serverUrl(serverUrl)
{
#ifdef BSFCHAT_VOICE_ENABLED
    // Outlives individual voice sessions so QML attachments survive
    // rejoining a call. Live-state flips re-use the existing
    // peer*FrameChanged notify graph.
    m_videoRegistry = new VideoStreamRegistry(this);
    connect(m_videoRegistry, &VideoStreamRegistry::liveVideoChanged,
            this, [this](const QString& userId, int streamId) {
        if (streamId == int(VideoStreamId::Screen))
            emit peerScreenFrameChanged(userId);
        else
            emit peerCameraFrameChanged(userId);
    });
#endif
    m_client->setHomeserver(serverUrl);
    m_messageModel->setHomeserver(serverUrl);
    // Bubble message-send errors up to QML as a friendly toast.
    // Distinguishes rate-limit (server advertising retry_after)
    // from generic failures; unknown errors fall through with the
    // raw body.
    connect(m_client, &MatrixClient::sendMessageError, this,
        [this](const QString& raw) {
            QString kind = QStringLiteral("error");
            QString msg = raw;
            // Matrix error bodies are JSON — try to pick them apart
            // for the two error codes we want to surface nicely.
            try {
                auto j = nlohmann::json::parse(raw.toStdString());
                std::string code = j.value("errcode", "");
                std::string human = j.value("error", "");
                if (code == "M_LIMIT_EXCEEDED") {
                    long long retry = j.value("retry_after_ms", 0LL);
                    msg = retry > 0
                        ? QStringLiteral("Slow down — retry in %1s")
                              .arg(int((retry + 999) / 1000))
                        : QStringLiteral("Sending too fast — try again");
                    kind = QStringLiteral("warning");
                } else if (code == "M_FORBIDDEN") {
                    msg = human.empty()
                        ? QStringLiteral("You don't have permission "
                                         "to send here")
                        : QString::fromStdString(human);
                } else if (!human.empty()) {
                    msg = QString::fromStdString(human);
                }
            } catch (...) {
                // Leave msg = raw; already user-readable-ish.
            }
            // The expired-session check that used to sit here now lives in
            // emitFeedback(), so it covers every caller of this toast rather
            // than only the composer.
            emitFeedback(msg, kind);
        });

    // Reconcile the local echo with whatever the server said about it.
    //
    // Accepted: the row adopts the server's event id, which also registers
    // it in the model's dedupe index — so the copy that arrives over /sync a
    // moment later is dropped instead of rendering the message twice.
    connect(m_client, &MatrixClient::messageSendAccepted, this,
        [this](const QString& localId, const QString& eventId) {
            m_messageModel->confirmLocalEcho(localId, eventId);
            // Accepted, wherever the user is now: it comes back with the
            // room's history, so the outbox has nothing left to keep.
            dropFromOutbox(localId, false);
            // A forward has no echo (it lands in another room): confirm it.
            const auto fwd = m_pendingForwards.constFind(localId);
            if (fwd != m_pendingForwards.cend()) {
                emitFeedback(tr("Forwarded to %1").arg(*fwd), QStringLiteral("success"));
                m_pendingForwards.erase(fwd);
            }
        });
    // Failed: the row stays, marked failed. Previously a failed send left a
    // toast and an empty composer — the text was gone and the user could not
    // see WHICH message had not made it.
    connect(m_client, &MatrixClient::messageSendFailed, this,
        [this](const QString& localId, const QString& error) {
            // The reason rides on the row, so "Not sent" says why rather than
            // leaving the person to guess from a toast that has already gone.
            m_messageModel->failLocalEcho(localId, error);
            m_pendingForwards.remove(localId);
            // Kept for Retry when it is an echo (even of a room no longer
            // open: it is re-shown, failed, when the user goes back); the
            // client's copy of anything else — an edit, a forward — is not
            // retried from here, so it is let go.
            bool echo = false;
            for (auto& e : m_outbox) {
                if (e.localId != localId) continue;
                e.failed = true;
                e.failureReason = error;
                echo = true;
                break;
            }
            if (!echo) m_client->forgetMessage(localId);
            // An edit's echo is the target row itself: put it back, and hand
            // the text to the composer so it is not lost.
            QString failedBody;
            const QString target = m_messageModel->failLocalEdit(localId, &failedBody);
            if (!target.isEmpty()) emit editSendFailed(target, failedBody);
        });

    connect(m_client, &MatrixClient::mediaUploadProgress,
            this, &ServerConnection::mediaUploadProgress);
    connect(m_client, &MatrixClient::mediaUploadProgressById,
            this, &ServerConnection::mediaUploadProgressed);
    // The server's real upload ceiling when it says; otherwise its default.
    connect(m_client, &MatrixClient::serverLimitsChanged,
            this, &ServerConnection::maxMessageBytesChanged);
    // Feeds canCreatePrivateChannel, read through permissionsGeneration.
    connect(m_client, &MatrixClient::serverFeaturesChanged, this, [this]() {
        ++m_permissionsGeneration;
        emit permissionsChanged();
    });
    connect(m_client, &MatrixClient::mediaConfigResult, this, [this](qint64 bytes) {
        const qint64 next = bytes > 0 ? bytes : bsfchat::client::share::kDefaultMaxUploadBytes;
        if (next == m_maxUploadBytes) return;
        m_maxUploadBytes = next;
        emit maxUploadBytesChanged();
    });

    // The DM map is hydrated per ACCOUNT once the user id is known
    // (loadDirectRoomsForAccount), not here: the server address alone does
    // not say whose conversations they are (audit 3, #11).
    m_messageModel->setDisplayNameCache(&m_userDisplayNames);
    // An echo that found its server copy (a PUT that timed out but landed),
    // or that the user dismissed, leaves the outbox.
    connect(m_messageModel, &MessageModel::localEchoReconciled, this,
            [this](const QString& localId) { dropFromOutbox(localId, true); });
    connect(m_messageModel, &MessageModel::localEchoDiscarded, this,
            [this](const QString& localId) { dropFromOutbox(localId, true); });
    m_memberListModel->setDisplayNameCache(&m_userDisplayNames);
    m_messageModel->setAccessTokenSource(&m_accessToken);
    m_messageModel->setBotUserCache(&m_botUserIds);
    // `this` outlives the model (it owns it), so the capture is safe for the
    // model's whole lifetime.
    m_messageModel->setRoleMentionResolver(
        [this](const QStringList& roleIds, const QString& sender, const QString& roomId) {
            return resolveRoleMentions(roleIds, sender, roomId);
        });

    // One ticket cache per connection, shared by the two things that resolve
    // media: the message model (which bakes a URL into each row) and QML's
    // avatar bindings (which call resolveMediaUrl on demand). Sharing it means
    // one mint per object rather than one per consumer.
    m_messageModel->setMediaTicketCache(m_client->mediaTickets());
    connect(m_client->mediaTickets(), &bsfchat::client::MediaTicketCache::ticketReady,
            this, [this](const QString& mxcUri, const QString& url) {
                // The avatar bindings are the reason for the epoch: QML cannot
                // re-evaluate a binding over a Q_INVOKABLE on its own.
                ++m_mediaTicketEpoch;
                emit mediaTicketEpochChanged();
                if (!m_serverAvatarMxc.isEmpty() && mxcUri == m_serverAvatarMxc
                    && url != m_serverAvatarUrl) {
                    m_serverAvatarUrl = url;
                    emit serverAvatarUrlChanged();
                }
            });

    // Server-side link previews (audit Q-S4). The cache owns the policy and
    // asks for fetches; MatrixClient owns the HTTP.
    m_linkPreviews = new bsfchat::client::LinkPreviewCache(this);
    connect(m_linkPreviews, &bsfchat::client::LinkPreviewCache::fetchRequested,
            m_client, &MatrixClient::previewUrl);
    connect(m_client, &MatrixClient::linkPreviewResult,
            m_linkPreviews, &bsfchat::client::LinkPreviewCache::fetchSucceeded);
    connect(m_client, &MatrixClient::linkPreviewFailed,
            m_linkPreviews, &bsfchat::client::LinkPreviewCache::fetchFailed);
    connect(m_linkPreviews, &bsfchat::client::LinkPreviewCache::resolved,
            this, &ServerConnection::linkPreviewResolved);
    connect(m_linkPreviews, &bsfchat::client::LinkPreviewCache::supportedChanged,
            this, &ServerConnection::linkPreviewsSupportedChanged);
    connect(m_linkPreviews, &bsfchat::client::LinkPreviewCache::enabledChanged,
            this, &ServerConnection::linkPreviewsEnabledChanged);

    m_botAdminModel = new BotAdminModel(this);
    m_botAdminModel->hooks.listBots = [this]() { m_client->listBots(); };
    m_botAdminModel->hooks.createBot = [this](const QString& localpart,
                                              const QString& displayName,
                                              const QString& description) {
        m_client->createBot(localpart, displayName, description);
    };
    m_botAdminModel->hooks.rotateToken = [this](const QString& userId) {
        m_client->rotateBotToken(userId);
    };
    m_botAdminModel->hooks.deactivateBot = [this](const QString& userId) {
        m_client->deactivateBot(userId);
    };

    connect(m_client, &MatrixClient::botsListed, m_botAdminModel,
            &BotAdminModel::onBotsListed);
    connect(m_client, &MatrixClient::botCreated, m_botAdminModel,
            &BotAdminModel::onBotCreated);
    connect(m_client, &MatrixClient::botTokenRotated, m_botAdminModel,
            &BotAdminModel::onTokenRotated);
    connect(m_client, &MatrixClient::botDeactivated, m_botAdminModel,
            &BotAdminModel::onBotDeactivated);
    connect(m_client, &MatrixClient::botRequestFailed, this,
            [this](const QString& operation, int status, const QString& error) {
        // `status` is dropped on purpose rather than shown: the dialog's error
        // line is read by a server owner, not a developer, and "403" next to
        // "you do not have permission" is noise. It exists on the signal
        // because a future caller may want to branch on it.
        Q_UNUSED(status);
        // Defect 3 in net/SessionAuth.h: once the session is known dead, a
        // subsystem's own 401 is noise about a cause already named on screen.
        // The bot pane is a subsystem that landed AFTER that state machine, so
        // it did not pick the guard up by being written alongside it — the
        // sendFeedback handler above is the same check, and any surface added
        // later that shows a server error wants it too. Say it once, in the
        // words the banner uses, instead of a Matrix error object underneath it.
        if (m_auth.shouldSuppressSubsystemError()) {
            m_botAdminModel->onFailed(
                operation,
                tr("Your session has expired. Sign in again to reconnect."));
            return;
        }
        m_botAdminModel->onFailed(operation, error);
    });

    // A newly created bot has no member event anywhere yet — it joins nothing
    // on creation — so this is the one moment the admin pane knows something
    // the roster does not. Folding it in costs a set insert and means a bot
    // invited to a channel seconds later is badged from its first frame.
    //
    // Nothing else is derived from the bot list: the list is gated on
    // MANAGE_BOTS, and badging must work for members who hold nothing.
    connect(m_botAdminModel, &BotAdminModel::botSetChanged, this, [this]() {
        bool moved = false;
        for (const QString& id : m_botAdminModel->listedBotUserIds()) {
            if (!m_botUserIds.contains(id)) { m_botUserIds.insert(id); moved = true; }
        }
        if (moved) {
            m_messageModel->refreshBotFlags();
            ++m_botFlagsGeneration;
            emit botFlagsChanged();
        }
    });

    // ── the self-assignable role picker ───────────────────────────────────
    m_selfRoleModel = new SelfRoleModel(this);
    m_selfRoleModel->hooks.addSelfRole = [this](const QString& roleId) {
        m_client->addSelfRole(roleId);
    };
    m_selfRoleModel->hooks.removeSelfRole = [this](const QString& roleId) {
        m_client->removeSelfRole(roleId);
    };
    connect(m_client, &MatrixClient::selfRoleChanged, this,
            [this](const QString& roleId, const QStringList& roleIds) {
        // The endpoint's reply is authoritative for our own assignment, and it
        // arrives before the sync echo does. Writing it into m_memberRoles
        // here — not just into the picker — is what keeps the rest of the UI
        // (role chips, the permission maths, hoisting) in step during the gap;
        // otherwise a member who ticked a role would hold it in the picker and
        // nowhere else until the next sync came round.
        if (!m_userId.isEmpty()) {
            m_memberRoles[m_userId] = roleIds;
            ++m_permissionsGeneration;
            emit permissionsChanged();
        }
        m_selfRoleModel->onSelfRoleResult(roleId, roleIds);
        emit serverRolesChanged();
    });
    connect(m_client, &MatrixClient::selfRoleFailed, this,
            [this](const QString& roleId, int status, const QString& error) {
        // Routed to the picker's inline error line rather than through
        // stateWriteFailed: this is not a state-event write, there is no
        // m_pendingStateUndo entry to pop, and the refusal belongs next to the
        // checkbox that sprang back rather than in a toast that outlives the
        // popup. A dead session is still worth saying plainly, though — the
        // same suppression every other subsystem honours.
        if (m_auth.shouldSuppressSubsystemError()) {
            m_selfRoleModel->onSelfRoleFailed(
                roleId, status,
                tr("Your session has expired. Sign in again to reconnect."));
            return;
        }
        m_selfRoleModel->onSelfRoleFailed(roleId, status, error);
    });
    // Every path that changes the role document or an assignment emits this.
    connect(this, &ServerConnection::serverRolesChanged, this,
            &ServerConnection::refreshSelfRoles);

    // ── adding a member to a channel ──────────────────────────────────────
    m_channelInviteModel = new ChannelInviteModel(this);
    m_channelInviteModel->hooks.invite = [this](const QString& roomId,
                                                const QString& userId) {
        m_client->inviteUser(roomId, userId);
    };
    m_channelInviteModel->hooks.membershipOf = [this](const QString& roomId,
                                                      const QString& userId) {
        return membershipInRoom(roomId, userId);
    };
    m_channelInviteModel->hooks.isKnownBot = [this](const QString& userId) {
        return isBot(userId);
    };
    m_channelInviteModel->hooks.displayNameOf = [this](const QString& userId) {
        // displayNameForSender falls back to the user id; the model wants an
        // empty string for "no name known" so it can make that choice itself.
        const QString dn = m_userDisplayNames.value(userId);
        return dn == userId ? QString() : dn;
    };

    connect(m_client, &MatrixClient::inviteSucceeded, this,
            [this](const QString& roomId, const QString& userId) {
        m_channelInviteModel->onInvited(userId, roomNameFor(roomId));
    });
    connect(m_client, &MatrixClient::inviteFailed, this,
            [this](const QString& roomId, const QString& userId, int status,
                   const QString& error) {
        // The same suppression the bot pane and the self-role picker honour
        // (defect 3 in net/SessionAuth.h): once the session is known dead,
        // this subsystem's own 401 is noise about a cause already named on
        // screen, and "you need Manage Channels" would be an outright wrong
        // diagnosis of an expired token.
        if (m_auth.shouldSuppressSubsystemError()) {
            m_channelInviteModel->onFailed(
                userId, roomNameFor(roomId), status,
                tr("Your session has expired. Sign in again to reconnect."));
            return;
        }
        m_channelInviteModel->onFailed(userId, roomNameFor(roomId), status, error);
    });
    // A bot invited into a channel has JOINED it, and the server emits a real
    // join event for it — so the roster corrects itself on the next sync tick
    // without anything here. What does not arrive on its own is the bot FLAG
    // for a bot this client has never seen in any channel: the badge is read
    // off member events, and until one lands the new arrival renders as a
    // person. Folding the id in on success is the same trick the bot admin
    // pane already plays for a freshly created bot, and for the same reason.
    connect(m_channelInviteModel, &ChannelInviteModel::memberAdded, this,
            [this](const QString& roomId, const QString& userId) {
        Q_UNUSED(roomId);
        if (m_botAdminModel->listedBotUserIds().contains(userId)
            && !m_botUserIds.contains(userId)) {
            m_botUserIds.insert(userId);
            m_messageModel->refreshBotFlags();
            ++m_botFlagsGeneration;
            emit botFlagsChanged();
        }
    });

    // ── blocking ──────────────────────────────────────────────────────────
    //
    // The block list is a single account-data document. Everything about the
    // round trip — building the full replacement, adopting what came back,
    // rolling a refusal back — lives in the model; this wires it to the wire.
    m_blockedUsersModel = new BlockedUsersModel(this);
    m_blockedUsersModel->hooks.fetch = [this]() {
        if (m_userId.isEmpty()) return;
        m_client->getAccountData(m_userId,
                                 QString(bsfchat::net::kIgnoredUserListType));
    };
    m_blockedUsersModel->hooks.store = [this](const QString& requestId,
                                              const QJsonObject& document) {
        if (m_userId.isEmpty()) return;
        m_client->putAccountData(requestId, m_userId,
                                 QString(bsfchat::net::kIgnoredUserListType),
                                 document);
    };
    m_blockedUsersModel->setDisplayNameResolver([this](const QString& userId) {
        // Empty for "nothing known", which is the common case here: the server
        // filters a blocked account out of sync, so the name this client last
        // saw may be months stale and the id is the honest thing to render.
        const QString dn = m_userDisplayNames.value(userId);
        return dn == userId ? QString() : dn;
    });

    connect(m_client, &MatrixClient::accountDataResult, this,
            [this](const QString& type, const QJsonObject& content) {
        if (type != bsfchat::net::kIgnoredUserListType) return;
        m_blockedUsersModel->onDocument(content);
    });
    connect(m_client, &MatrixClient::accountDataAbsent, this,
            [this](const QString& type) {
        if (type != bsfchat::net::kIgnoredUserListType) return;
        m_blockedUsersModel->onDocumentAbsent();
    });
    connect(m_client, &MatrixClient::accountDataError, this,
            [this](const QString& type, const bsfchat::net::MatrixFailure& failure) {
        if (type != bsfchat::net::kIgnoredUserListType) return;
        m_blockedUsersModel->onFetchFailed(failure);
    });
    connect(m_client, &MatrixClient::accountDataStored, this,
            [this](const QString& requestId, const QString& type,
                   const QJsonObject& content) {
        if (type != bsfchat::net::kIgnoredUserListType) return;
        m_blockedUsersModel->onWriteStored(requestId, content);
    });
    connect(m_client, &MatrixClient::accountDataStoreError, this,
            [this](const QString& requestId, const QString& type,
                   const bsfchat::net::MatrixFailure& failure) {
        if (type != bsfchat::net::kIgnoredUserListType) return;
        m_blockedUsersModel->onWriteFailed(requestId, failure);
    });
    connect(m_blockedUsersModel, &BlockedUsersModel::blockChanged, this,
            [this](const QString& userId, bool blocked) {
        const QString name = displayNameForSender(userId);
        emitFeedback(blocked
                         ? tr("Blocked %1. You will not see their messages.").arg(name)
                         : tr("Unblocked %1.").arg(name),
                     QStringLiteral("success"));
        // The server stops delivering a blocked account's events, but it does
        // not retract the ones already in this client's models — an unblock
        // likewise brings nothing back on its own. A full re-sync is far too
        // blunt a hammer for a menu click, so the timeline is left alone and
        // the toast says only what is true right now. The next initial sync
        // (relaunch, or a switch away and back) is what reconciles it.
    });

    // ── reporting ─────────────────────────────────────────────────────────
    connect(m_client, &MatrixClient::reportFiled, this,
            &ServerConnection::reportFiled);
    connect(m_client, &MatrixClient::reportFailed, this,
            [this](const QString& requestId,
                   const bsfchat::net::MatrixFailure& failure) {
        // The 429 is the ordinary refusal on this endpoint, not an exception:
        // it is per-account and it is what stops reporting being turned into a
        // way to flood an administrator. It has to say the wait, or the user
        // simply presses the button again and is refused again.
        QString msg;
        if (failure.isRateLimited()) {
            msg = failure.retrySeconds() > 0
                      ? tr("You have sent several reports just now — you can "
                           "send another in %n second(s).", nullptr,
                           failure.retrySeconds())
                      : tr("You have sent several reports just now — try again "
                           "shortly.");
        } else if (m_auth.shouldSuppressSubsystemError()) {
            msg = tr("Your session has expired. Sign in again to reconnect.");
        } else {
            msg = failure.message;
        }
        emit reportRejected(requestId, msg);
    });

    // ── account deletion ──────────────────────────────────────────────────
    connect(m_client, &MatrixClient::deactivateResponse, this,
            &ServerConnection::onDeactivateResponse);
    connect(m_client, &MatrixClient::deactivateTransportFailure, this,
            [this](const QString& error) {
        m_deactivatePassword.clear();
        m_deactivate.onTransportFailure(error);
        emit accountDeletionChanged();
    });

    // Connect sync signals
    // onLiveSync, not processSyncResponse directly: a live reply also
    // carries rooms.leave, and earns the session's /joined_rooms reconcile.
    connect(m_syncLoop, &SyncLoop::syncCompleted, this, &ServerConnection::onLiveSync);
    // A since token abandoned mid-session (the server now answers a token it
    // does not know with 400 M_INVALID_PARAM) means the next reply is a full
    // initial sync: catch-up, not live traffic, so it must not notify for
    // every unread message on the server.
    connect(m_syncLoop, &SyncLoop::sinceTokenAbandoned, this,
            &ServerConnection::beginSyncEpoch);
    connect(m_client, &MatrixClient::joinedRoomsResult, this,
            &ServerConnection::onJoinedRoomsResult);

    // Track sync errors for UI
    connect(m_syncLoop, &SyncLoop::syncError, this, [this](const QString& error) {
        // A dead access token is not a network problem and retrying it can
        // never succeed. Tokens expire after 90 days and are revoked on
        // logout/ban/device removal, so this is a state real users reach.
        if (AuthError::indicatesDeadAccessToken(error)) {
            onAccessTokenRejected(error);
            return;
        }
        // A reconnect banner must never paint over the sign-in prompt: the
        // sync loop is stopped while the session is expired, but a request
        // that was already in flight can still land here afterwards.
        if (m_auth.needsReauth()) return;
        m_syncErrorMessage = error;
        // Still connecting: a client that has not synced once this run has
        // nothing to RE-connect to. The common launch case is SyncLoop
        // burning its resume attempts on a cached `since` the server no
        // longer accepts before it falls back to a full sync — seconds of
        // failures on a server that is perfectly up. Bounded, though: past
        // the resume attempts plus a couple of full-sync tries the server
        // really is unreachable, and saying so beats spinning forever.
        if (m_connectionStatus == 4
            && ++m_connectingFailures <= SyncBackoff::kMaxResumeAttempts + 2) {
            // still connecting
        } else {
            m_connectionStatus = 2; // reconnecting
            emit connectionStatusChanged();
        }
        emit syncErrorMessageChanged();
    });

    // The same verdict from anywhere else. /sync is not the only request
    // carrying the bearer token, and in the 2026-09-19 purge the first thing
    // the user saw was a raw {"errcode":"M_UNKNOWN_TOKEN",...} toast from the
    // voice join path — a subsystem still driving a credential the client
    // already knew was dead.
    connect(m_client, &MatrixClient::accessTokenRejected, this,
            &ServerConnection::onAccessTokenRejected);

    // Surface state-event write failures. Each write path that optimistically
    // updates local caches stashes an undo closure in m_pendingStateUndo;
    // this handler pops and runs the matching one, then tells QML.
    // The Pin/Unpin label's dependency: isEventPinned is an invokable, so a
    // binding on it alone never re-ran (a lazily built menu kept the label
    // it was first opened with).
    connect(this, &ServerConnection::roomPinnedEventsChanged, this, [this]() {
        ++m_pinnedGeneration;
        emit pinnedGenerationChanged();
    });
    connect(m_client, &MatrixClient::stateEventError, this,
            [this](const QString& roomId, const QString& eventType,
                   const QString& stateKey, int status, const QString& error) {
        // The old-server half of a private channel create: the channel exists
        // and is public, and the override that would hide it was refused.
        // Leaving it up is how a "private" channel ended up visible to all,
        // so it goes, and the user is told in one message why.
        if (eventType == QString::fromUtf8(bsfchat::event_type::kChannelPermissions)
            && stateKey == QStringLiteral("role:everyone")
            && m_privateChannelFallbacks.remove(roomId)) {
            deleteChannel(roomId);
            emitFeedback(tr("Couldn't make the channel private (%1), so it was deleted "
                            "rather than left visible to everyone. Making a private "
                            "channel on this server needs Manage Roles.")
                             .arg(status == 403 ? tr("not allowed")
                                                : (error.isEmpty() ? tr("HTTP %1").arg(status) : error)),
                         QStringLiteral("error"));
            return;
        }
        QString key = eventType + QStringLiteral("|") + stateKey;
        if (auto it = m_pendingStateUndo.find(key); it != m_pendingStateUndo.end()) {
            auto undo = std::move(it.value());
            m_pendingStateUndo.erase(it);
            if (undo) undo();
        }
        finishPendingWrite(pendingWriteKey(eventType, stateKey, roomId), false);
        // Short tag for the toast — lets QML switch on it to tailor wording.
        QString kind;
        if (eventType == QStringLiteral("bsfchat.member.roles")) kind = "role-assign";
        else if (eventType == QStringLiteral("bsfchat.server.info")) kind = "server-name";
        else if (eventType == QStringLiteral("bsfchat.channel.permissions")) kind = "channel-override";
        else if (eventType == QStringLiteral("bsfchat.channel.settings")) kind = "channel-settings";
        else if (eventType == QStringLiteral("bsfchat.server.roles")) kind = "server-roles";
        else if (eventType == QString::fromUtf8(bsfchat::event_type::kServerScreenShare)) kind = "screen-share";
        else if (eventType == QString::fromUtf8(bsfchat::event_type::kRoomPinnedEvents)) kind = "pin";
        else kind = eventType;
        // Only the third argument is a candidate for replacement. `kind` is
        // what both receivers switch on to word the toast ("Couldn't save
        // role assignments", "Couldn't update server name") and `status` is
        // what they branch on for the 403 phrasing, so substituting the whole
        // message — or dropping the signal — would cost the user the one part
        // of the sentence that says WHICH save failed. The server's `error`
        // is the only part that is worthless once the session is dead: on a
        // 401 it is the raw {"errcode":"M_UNKNOWN_TOKEN",...} object, and the
        // receivers append it verbatim after an em dash.
        //
        // The signal itself is never dropped: the undo closure above has
        // already run and both receivers treat this as the end of the write,
        // so a swallowed failure would leave the settings pane looking as if
        // the save were still in flight.
        if (m_auth.shouldSuppressSubsystemError()) {
            emit stateWriteFailed(kind, status,
                                  tr("Your session has expired. Sign in "
                                     "again to reconnect."));
            return;
        }
        emit stateWriteFailed(kind, status, error);
    });
    connect(m_client, &MatrixClient::stateEventSent, this,
            [this](const QString& roomId, const QString& eventType, const QString& stateKey) {
        if (eventType == QString::fromUtf8(bsfchat::event_type::kChannelPermissions)
            && stateKey == QStringLiteral("role:everyone"))
            m_privateChannelFallbacks.remove(roomId);
        finishPendingWrite(pendingWriteKey(eventType, stateKey, roomId), true);
    });

    // Connect room members response
    // The list's loading / error state (U-4). A failure with rows already
    // on screen (from the sync cache) is not worth a word — what is shown
    // is still right — but it is forgotten, so the next open asks again.
    connect(m_client, &MatrixClient::roomMembersError, this,
            [this](const QString& roomId, const QString& error) {
        qWarning().noquote() << "[ServerConnection] /members failed for" << roomId << ":" << error;
        m_membersFetchedAt.remove(roomId);
        if (roomId != m_activeRoomId) return;
        setMembersStatus(m_memberListModel->rowCount() == 0 ? 2 : 0);
    });
    connect(m_client, &MatrixClient::roomMembersResult, this, [this](const QString& roomId, const QJsonArray& members) {
        if (roomId != m_activeRoomId) return;
        setMembersStatus(0);
        if (m_membersTimer.isValid()) {
            qCInfo(logTimeline).nospace()
                << "/members rt=" << m_membersTimer.elapsed() << "ms n=" << members.size()
                << " sinceOpen=" << sinceRoomOpenMs() << "ms";
            m_membersTimer.invalidate();
        }
        m_memberListModel->clear();
        // The reply is Qt JSON, so each row has to be rebuilt into a
        // RoomEvent rather than parsed like every other member path. Which
        // content fields survive that rebuild is net/MemberJson.h's job and
        // nobody else's — it used to be inline here, and two of the fields
        // processEvent reads (`bsfchat.nickname`, `avatar_url`) had been
        // missing since the initial commit.
        for (const auto& memberVal : members) {
            auto ev = bsfchat::client::joinedMemberEventFromJson(memberVal.toObject());
            if (!ev) continue;
            recordBotFlag(QString::fromStdString(*ev->state_key),
                          bsfchat::client::memberEventIsBot(*ev));
            m_memberListModel->processEvent(*ev);
        }
    });

    // Connect message history results.
    //
    // Every /messages request belongs to a history FILL (util/HistoryFill.h):
    // the model counts the renderable rows each page adds and answers
    // whether another page is needed, so a window full of edits — invisible,
    // they fold into their target — no longer displays as an empty channel
    // (#notifications, 2026-09-22: 786 of 832 events were edits of one bot
    // board). The model buffers the pages and puts them in on the last one,
    // so the view still sees one prepend and one olderMessagesLoaded per
    // request it made.
    //
    // The roomId filter is the cure for an observed race on cold start:
    // setActiveRoom("A") fires getRoomMessages(A); user (or QML restore)
    // switches to B before A's response lands; without the filter, A's
    // chunk got appended to model B and the user saw a stale snapshot
    // until they switched away and back. The model's own `from` match
    // covers the A -> B -> A case, where the room id alone cannot tell the
    // first visit's answer from the second's.
    connect(m_client, &MatrixClient::messagesResult, this,
            [this](const QString& roomId, const QString& requestedFrom,
                   const bsfchat::MessagesResponse& resp) {
        if (roomId != m_activeRoomId) return;
        auto events = resp.chunk;
        // Server returns dir=b newest-first; reverse to chronological.
        std::reverse(events.begin(), events.end());
        QVector<bsfchat::RoomEvent> vec;
        vec.reserve(static_cast<int>(events.size()));
        for (auto& e : events) vec.push_back(std::move(e));
        // The token this page was requested with, as sent. Not `resp.start`:
        // the server answers a from-less open with "s<N>" as its start, which
        // never matched the fill's "" and dropped the first page, leaving the
        // history spinner up (see MessageModel::absorbHistoryPage).
        const QString& from = requestedFrom;
        // No `end` means the start of the room's history.
        const QString end = resp.end ? QString::fromStdString(*resp.end) : QString();

        // Closed BEFORE the model is touched, so `rt` is the network's alone
        // and `insert` below is the ingest's alone.
        const qint64 pageRt = m_historyPageTimer.isValid() ? m_historyPageTimer.elapsed() : -1;
        const int rowsBefore = m_messageModel->rowCount();
        QElapsedTimer ingest;
        ingest.start();
        const auto result = m_messageModel->absorbHistoryPage(from, vec, end, m_userId);
        const qint64 ingestMs = ingest.elapsed();

        if (result.outcome != MessageModel::HistoryPageOutcome::Ignored) {
            // Pages arrive newest-first across a fill, so each goes in front
            // of the last. Keeping them is what lets the NEXT visit to this
            // channel skip the fetch entirely.
            m_timelines.prependHistory(roomId, vec);
            m_fillRawEvents += vec.size();
            if (pageRt >= 0) m_fillNetMs += pageRt;
            qCInfo(logTimeline).nospace()
                << "/messages page=" << m_messageModel->historyFill().pagesThisFill()
                << " from=" << (from.isEmpty() ? QStringLiteral("newest") : from)
                << " rt=" << pageRt << "ms events=" << vec.size()
                << " more=" << (end.isEmpty() ? "no" : "yes")
                << " sinceOpen=" << sinceRoomOpenMs() << "ms";
        }

        switch (result.outcome) {
        case MessageModel::HistoryPageOutcome::Ignored:
            return;
        case MessageModel::HistoryPageOutcome::FetchMore:
            // Serial by construction: the next page cannot be asked for until
            // this one has been counted. So a fill costs the SUM of its round
            // trips, and for all of them the timeline shows nothing — the
            // model buffers the pages and inserts them on the last one, and
            // the view's spinner is bound 1:1 to loadingHistory. If this line
            // appears more than once for one switch, the answer to "why is it
            // slow" is round trips, not rendering.
            m_historyPageTimer.restart();
            m_client->getRoomMessages(roomId, result.next.from, QStringLiteral("b"),
                                      result.next.limit);
            return;
        case MessageModel::HistoryPageOutcome::Done:
            m_historyPageTimer.invalidate();
            qCInfo(logTimeline).nospace()
                << "fill stop=" << historyStopName(m_messageModel->historyFill().lastStop())
                << " pages=" << m_messageModel->historyFill().pagesThisFill()
                << " rawEvents=" << m_fillRawEvents
                << " rows=" << m_messageModel->rowCount()
                << " (+" << (m_messageModel->rowCount() - rowsBefore) << ")"
                << " net=" << m_fillNetMs << "ms insert=" << ingestMs << "ms"
                << " sinceOpen=" << sinceRoomOpenMs() << "ms";
            // MessageView listens: the pagination anchor, paginate-until-
            // found reply jumps, and the "view still not full" re-check.
            emit olderMessagesLoaded();
            return;
        }
    });
    // A failed page ends its fill with what had arrived, and reports
    // completion like any other ending — otherwise loadingHistory stayed true
    // and every later scroll-to-top was refused as "already loading" until
    // the user switched rooms. The failed request counts against the fill's
    // budget, so a server answering errors is not re-asked indefinitely.
    connect(m_client, &MatrixClient::messagesError, this,
            [this](const QString& roomId, const QString& from, const QString& error) {
        qWarning() << "[ServerConnection] /messages failed for" << roomId << ":" << error;
        // 403/404 on history is how a room deleted or revoked elsewhere shows
        // up on a server that sends no rooms.leave. Ask the server which
        // rooms we are still in; that answer, not this error, decides.
        if (bsfchat::client::messagesErrorSuggestsRoomGone(error))
            requestJoinedRoomsReconcile();
        if (roomId != m_activeRoomId) return;
        if (m_messageModel->failHistoryFill(from, m_userId)) {
            qCInfo(logTimeline).nospace()
                << "fill stop=Failed pages=" << m_messageModel->historyFill().pagesThisFill()
                << " rawEvents=" << m_fillRawEvents
                << " rows=" << m_messageModel->rowCount()
                << " sinceOpen=" << sinceRoomOpenMs() << "ms";
            m_historyPageTimer.invalidate();
            emit olderMessagesLoaded();
        }
    });

    // ── Server-backed message search ──────────────────────────────────────
    connect(m_client, &MatrixClient::searchResult, this,
            [this](const QString& term, const QString& requestedNextBatch,
                   const bsfchat::client::SearchResponse& resp) {
        // Drop stale replies. One request goes out per keystroke and they can
        // complete out of order, so without this a slow response for "ali" can
        // land after the fast one for "alice" and overwrite it.
        if (term != m_searchTerm) return;
        if (!resp.ok) {
            emitSearchError(resp.errorMessage);
            return;
        }
        QVariantList rows;
        rows.reserve(resp.hits.size());
        int dropped = 0;
        for (const auto& hit : resp.hits) {
            // A from: name we couldn't resolve to a user: filter here.
            if (!m_searchSenderNames.isEmpty()) {
                const QString name = displayNameForSender(hit.sender);
                const bool any = std::any_of(m_searchSenderNames.cbegin(),
                                             m_searchSenderNames.cend(),
                                             [&](const QString& n) {
                    return name.contains(n, Qt::CaseInsensitive)
                        || hit.sender.contains(n, Qt::CaseInsensitive);
                });
                if (!any) { ++dropped; continue; }
            }
            QVariantMap row;
            row[QStringLiteral("eventId")] = hit.eventId;
            row[QStringLiteral("roomId")] = hit.roomId;
            // Resolved here rather than in the parser: the channel name lives in
            // RoomListModel, and search spans every channel the user can see, so
            // a result frequently isn't in the room currently on screen.
            row[QStringLiteral("roomName")] =
                m_roomListModel->roomDisplayName(hit.roomId);
            // A DM is named after the person; the view drops the "#".
            row[QStringLiteral("isDirect")] = isDirectRoom(hit.roomId);
            row[QStringLiteral("sender")] = displayNameForSender(hit.sender);
            row[QStringLiteral("senderId")] = hit.sender;
            row[QStringLiteral("body")] = hit.body;
            row[QStringLiteral("msgtype")] = hit.msgtype;
            row[QStringLiteral("timestamp")] = hit.timestamp;
            rows.append(row);
        }
        emit searchResultsReady(rows, std::max(0, resp.count - dropped), resp.highlights,
                                resp.nextBatch,
                                /*appended=*/!requestedNextBatch.isEmpty());
    });
    connect(m_client, &MatrixClient::searchFailed, this,
            [this](const QString& term, const QString& error) {
        if (term != m_searchTerm) return;
        // The transport's own errorString() ("Host … not found", "Connection
        // refused") meant nothing to anyone; it goes to the log instead.
        qWarning().noquote() << "[search] transport failure:" << error;
        emitSearchError(tr("Couldn't reach the server. Check your connection and try again."));
    });

    // ── Per-room notify level ─────────────────────────────────────────────
    connect(m_client, &MatrixClient::roomNotifyLevelResult, this,
            [this](const QString& roomId, const QString& level, bool isDefault) {
        m_pendingNotifyLevelRollback.remove(roomId);
        if (level.isEmpty()) return;
        if (!m_settings) return;
        // An `is_default` answer is the server saying "no explicit choice
        // recorded". It used to be stored as one, so merely opening the room
        // menu turned the default into a pinned choice that no longer
        // followed the default (audit 3). Now it clears any local choice and
        // the room falls back to the same default the server applies
        // (core/NotifyLevel.h).
        const QString before = m_settings->roomNotificationMode(roomId, isDirectRoom(roomId));
        m_settings->setRoomNotificationMode(roomId, isDefault ? QString() : level);
        const QString after = m_settings->roomNotificationMode(roomId, isDirectRoom(roomId));
        if (after != before) emit notifyLevelChanged(roomId, after);
    });
    connect(m_client, &MatrixClient::roomNotifyLevelError, this,
            [this](const QString& roomId, const QString& error) {
        // Roll the local value back so the UI can't keep showing a preference
        // the server never accepted.
        auto it = m_pendingNotifyLevelRollback.find(roomId);
        if (it != m_pendingNotifyLevelRollback.end()) {
            // *it is the previous CHOICE, "" for "was following the default".
            if (m_settings) m_settings->setRoomNotificationMode(roomId, *it);
            const QString restored = m_settings
                ? m_settings->roomNotificationMode(roomId, isDirectRoom(roomId)) : *it;
            m_pendingNotifyLevelRollback.erase(it);
            emit notifyLevelChanged(roomId, restored);
            // The rollback above is half the message and it used to be all of
            // it: this signal had no receiver anywhere — no QML handler, no
            // C++ slot, no test — so the `error` string reached no screen on
            // any code path, which is why it was left unguarded.
            //
            // It has one now, in main.qml, because the rollback on its own is
            // not a message the user can read. The level is picked from a
            // context menu that closes on the click, so the checkmark the
            // rollback corrects is inside a menu nobody is looking at; what
            // is left on screen is the channel row's mute indicator silently
            // returning to where it was, if the user happens to be watching
            // that row. Nothing says the server refused, and the obvious
            // reading — the click missed — is wrong. Every other write in
            // main.qml's Connections block toasts when the server refuses it;
            // this was the one that did so silently.
            //
            // With a receiver comes the guard, as promised here: the text now
            // lands in a toast, so it is guarded like the other toasts.
            emitNotifyLevelFailed(roomId, error);
            return;
        }
        // A failed GET is not worth a user-facing error — the local cache stays
        // as it is and the next open retries.
    });

    // Typing timers
    // Debounce timer: prevents sending typing=true more than once per 4 seconds
    m_typingTimer = new QTimer(this);
    m_typingTimer->setSingleShot(true);
    m_typingTimer->setInterval(4000);

    // Read-marker coalescing — see m_pendingReadMarkers. Not restarted by
    // later calls, so a marker is never held back for longer than this.
    m_readMarkerTimer = new QTimer(this);
    m_readMarkerTimer->setSingleShot(true);
    m_readMarkerTimer->setInterval(kReadMarkerCoalesceMs);
    connect(m_readMarkerTimer, &QTimer::timeout, this,
            &ServerConnection::flushReadMarkers);

    // Typing expiry: drops anyone not re-reported for kTypingExpiryMs, for
    // servers that never send the empty list (util/TypingExpiry.h). Runs only
    // while somebody is typing somewhere.
    m_typingExpiryTimer = new QTimer(this);
    m_typingExpiryTimer->setInterval(5000);
    connect(m_typingExpiryTimer, &QTimer::timeout, this, [this]() {
        if (bsfchat::client::expireTyping(m_roomTyping, m_roomTypingSeenMs,
                                          QDateTime::currentMSecsSinceEpoch())) {
            ++m_typingGeneration;
            emit roomTypingChanged();
            refreshTypingDisplay();
        }
        if (m_roomTyping.isEmpty()) m_typingExpiryTimer->stop();
    });

    // Stop timer: sends typing=false after 5 seconds of no typing activity
    m_typingStopTimer = new QTimer(this);
    m_typingStopTimer->setSingleShot(true);
    m_typingStopTimer->setInterval(5000);
    connect(m_typingStopTimer, &QTimer::timeout, this, [this]() {
        if (!m_activeRoomId.isEmpty() && !m_userId.isEmpty()) {
            m_client->setTyping(m_activeRoomId, m_userId, false);
        }
    });

    // A re-auth step that neither succeeds nor fails — every request now
    // times out, but a step can also simply be abandoned — must not hold
    // Reauthenticating forever (audit C-6). Same bound SessionAuth applies.
    m_reauthWatchdog.setSingleShot(true);
    m_reauthWatchdog.setInterval(int(bsfchat::client::SessionAuth::kReauthStaleMs));
    connect(&m_reauthWatchdog, &QTimer::timeout, this, [this]() {
        if (!m_auth.isReauthenticating()) return;
        qWarning().noquote() << "[ServerConnection] re-authentication for"
                             << m_serverUrl << "did not finish; giving up on it";
        failReauth(tr("Signing in didn't finish. Try again."));
    });

    // Voice poll timer
    m_voicePollTimer = new QTimer(this);
    m_voicePollTimer->setInterval(5000);
    connect(m_voicePollTimer, &QTimer::timeout, this, [this]() {
        if (!m_activeVoiceRoomId.isEmpty()) {
            m_client->getVoiceMembers(m_activeVoiceRoomId, m_voiceRosterEpoch);
        }
    });

    // Voice error auto-clear. Errors surface via the voiceError
    // property/toast and vanish on their own after 8 s (or sooner,
    // on the next successful join).
    m_voiceErrorTimer = new QTimer(this);
    m_voiceErrorTimer->setSingleShot(true);
    m_voiceErrorTimer->setInterval(8000);
    connect(m_voiceErrorTimer, &QTimer::timeout,
            this, &ServerConnection::clearVoiceError);

    // Voice lifecycle.
    //
    // The join/leave state machine itself lives in VoiceSession — read
    // src/net/VoiceSession.h for why it is not inline here any more. What
    // remains below is wiring: MatrixClient's replies go IN, requests come
    // OUT, and the QML-facing mirrors (activeVoiceRoomId, voiceMuted,
    // voiceDeafened) follow the session rather than being written by six
    // different handlers.
    m_voiceSession = new VoiceSession(this);
    setupVoiceSession();

    connect(m_client, &MatrixClient::voiceLeft, this, [](const QString& roomId) {
        // voiceLeft is only ever the HTTP reply to a leave WE initiated
        // (there is no server-push path for it), and every initiator —
        // leaveVoiceChannel() and the switch branch of joinVoiceChannel()
        // — tears the session down synchronously before sending the
        // request. Acting on the reply here would race a quick rejoin
        // of the SAME room: the late reply's roomId matches the fresh
        // session and would tear it down. Deliberately a no-op.
        Q_UNUSED(roomId);
    });

    connect(m_client, &MatrixClient::voiceMembersResult, this,
            [this](const QString& roomId, const QJsonArray& members, quint64 seq) {
        // Issued before the latest sync-side m.call.member fold for this
        // room: the roster it describes is older than the one we hold, and
        // acting on it would drop a peer who has just joined (or re-offer
        // to one who has just left). A fresh poll is already on its way.
        if (roomId == m_activeVoiceRoomId && seq < m_voiceRosterEpoch) {
            qInfo("[voice] ignoring stale member poll (seq %llu < %llu)",
                  static_cast<unsigned long long>(seq),
                  static_cast<unsigned long long>(m_voiceRosterEpoch));
            return;
        }
        m_voiceSession->onMembersPolled(roomId, members);
        if (roomId == m_activeVoiceRoomId) {
            m_voiceMembers = members;
            reconcileAnnouncedMedia();
            emitVoiceMembersIfChanged();
#ifdef BSFCHAT_VOICE_ENABLED
            // Mesh reconciliation: any polled member we hold no peer
            // for (their invite got lost, or their peer was reaped by
            // dead-peer cleanup) gets a fresh offer — but only from
            // the deterministic side. Matching the glare tie-break
            // (lesser user id's offer wins), we only offer to members
            // whose id is greater than ours, so both sides can't
            // re-offer into a fresh glare.
            if (m_voiceEngine) {
                // V-8 invite gate, from the same (fresh) reply.
                QStringList ids;
                for (const auto& v : members) {
                    const QJsonObject row = v.toObject();
                    if (!row.value(QStringLiteral("active")).toBool(true)) continue;
                    ids.append(row.value(QStringLiteral("user_id")).toString());
                }
                m_voiceEngine->setVoiceRoster(ids);
                // Both directions of the comparison, computed together in
                // voice::reconcileRoster: offer to roster members we hold
                // no peer for (and whose id outranks ours, so only one
                // side of each pair offers), and DROP peers the roster no
                // longer lists. The drop side is V-M5 — without it a peer
                // that crashed or was reaped kept rendering as connected
                // until ICE timed out on its own.
                const auto plan = voice::reconcileRoster(
                    members, m_voiceEngine->connectedPeerIds(), m_userId);
                for (const auto& uid : plan.toOffer) m_voiceEngine->ensurePeer(uid);
                for (const auto& uid : plan.toDrop) {
                    qWarning("[voice] peer %s is no longer on the roster — "
                             "dropping", qPrintable(uid));
                    m_voiceEngine->dropPeer(uid);
                }
            }
#endif
        }
        // Deliberately does NOT touch the sidebar's per-room roster. That is
        // derived from m.call.member room state in processSyncResponse, which
        // covers every voice channel rather than only the one we're in, and
        // cannot be raced by a poll reply that was already in flight when
        // somebody left. This reply exists for mesh reconciliation and for the
        // server-side liveness heartbeat; it is not a source of truth for the
        // UI.
    });

    connect(m_client, &MatrixClient::voiceChannelCreated, this, [this](const QString& /*roomId*/) {
        // Room will appear via sync; nothing extra needed
    });

    // Profile signal connections
    connect(m_client, &MatrixClient::displayNameUpdated, this, [this]() {
        // Re-fetch our own profile to update local state
        m_client->getProfile(m_userId);
    });

    connect(m_client, &MatrixClient::avatarUrlUpdated, this, [this]() {
        m_client->getProfile(m_userId);
    });

    connect(m_client, &MatrixClient::profileResult, this, [this](const QString& userId, const QString& displayName, const QString& avatarUrl, bool isBot) {
        // The bot flag first, and unconditionally: this reply is the answer to
        // a probe whether or not the display name moved, and if it is not
        // recorded here the user stays Unknown forever — the registry has
        // already spent their one probe.
        recordBotFlag(userId, isBot);

        // If this is our own profile, update local state
        if (userId == m_userId) {
            if (!displayName.isEmpty() && displayName != m_displayName) {
                m_displayName = displayName;
                emit displayNameChanged();
            }
            if (avatarUrl != m_avatarUrl) {
                m_avatarUrl = avatarUrl;
                emit avatarUrlChanged();
            }
        }
        // Always push into the global display-name cache so MessageModel
        // and MemberListModel can resolve it. This covers the case where
        // the server hasn't been updated to broadcastMemberUpdate yet —
        // at minimum the user's own messages render with their chosen
        // name immediately.
        if (!displayName.isEmpty() && m_userDisplayNames.value(userId) != displayName) {
            m_userDisplayNames[userId] = displayName;
            m_messageModel->refreshDisplayNames();
            m_memberListModel->refreshDisplayNames();
            emitVoiceMembersIfChanged();
            // Sidebar voice rows carry a stamped display name, so they only
            // rename when the snapshot is rebuilt. Same for DM rows and the
            // settings member lists.
            rebuildCategorizedRooms();
            refreshDirectRooms();
            m_memberSnapshotsDirty = true;
            refreshMemberSnapshots();
        }
        emit profileFetched(userId, displayName, avatarUrl);
    });

    connect(m_client, &MatrixClient::nicknameResult, this,
            [this](const QString& userId, const QString& nickname) {
        emit nicknameFetched(userId, nickname);
    });

    connect(m_client, &MatrixClient::nicknameUpdated, this,
            [this](const QString& userId, const QString& nickname) {
        // Push a SET nickname straight into the display-name cache so the member
        // list and message authors rename immediately rather than at the next
        // sync. A CLEAR is deliberately not applied optimistically: the name to
        // fall back to is the user's global display name, which this client may
        // never have fetched, so guessing would blank the name until sync
        // corrected it. The server's member-event broadcast is the authority in
        // both cases; this only shortens the visible lag in the common one.
        if (!nickname.isEmpty() && m_userDisplayNames.value(userId) != nickname) {
            m_userDisplayNames[userId] = nickname;
            m_messageModel->refreshDisplayNames();
            m_memberListModel->refreshDisplayNames();
            emitVoiceMembersIfChanged();
            rebuildCategorizedRooms();
            refreshDirectRooms();
            m_memberSnapshotsDirty = true;
            refreshMemberSnapshots();
        }
        emit nicknameChanged(userId, nickname);
    });

    connect(m_client, &MatrixClient::nicknameError, this,
            [this](const QString& userId, int status, const QString& error) {
        // Route to the shared toast surface. A 403 here is the expected outcome
        // for a role without the flag, so it has to say something a human can act
        // on rather than being logged and dropped.
        Q_UNUSED(userId);
        QString text = error.isEmpty()
            ? tr("Could not change nickname.")
            : error;
        if (status == 403) text = tr("Not allowed: %1").arg(text);
        emitFeedback(text, QStringLiteral("error"));
    });

    // deleteChannel already dropped the room (and its cache rows) through
    // dropRoomsGoneForMe; a refusal must still reach the user.
    connect(m_client, &MatrixClient::deleteRoomError, this,
            [this](const QString& roomId, int status, const QString& error) {
        Q_UNUSED(roomId);
        // The sidebar removed the room optimistically; the next full sync puts
        // a room that still exists back. What must not happen is silence.
        QString text = error.isEmpty() ? tr("Could not delete the channel.") : error;
        if (status == 403) text = tr("Not allowed: %1").arg(text);
        emitFeedback(text, QStringLiteral("error"));
    });

    // A refused reorder leaves the sidebar in the dragged order until the
    // next sync restates the server's; say why rather than snap back silently.
    connect(m_client, &MatrixClient::displayNameUpdateFailed, this,
            [this](const QString& error) {
        emitFeedback(error.isEmpty() ? tr("Could not change your display name.")
                                     : tr("Could not change your display name: %1").arg(error),
                     QStringLiteral("error"));
    });
    connect(m_client, &MatrixClient::moderationReplied, this,
            &ServerConnection::onModerationReplied);
    connect(m_client, &MatrixClient::serverBansPage, this, &ServerConnection::onServerBansPage);
    connect(m_client, &MatrixClient::serverBansFailed, this,
            &ServerConnection::onServerBansFailed);
    connect(m_client, &MatrixClient::channelMoveFailed, this,
            [this](const QString&, const QString& error) {
        emitFeedback(error.isEmpty() ? tr("Could not move the channel.")
                                     : tr("Could not move the channel: %1").arg(error),
                     QStringLiteral("error"));
    });
    connect(m_client, &MatrixClient::avatarUrlUpdateFailed, this,
            [this](const QString& error) {
        emitFeedback(error.isEmpty() ? tr("Could not change your avatar.")
                                     : tr("Could not change your avatar: %1").arg(error),
                     QStringLiteral("error"));
    });
    connect(m_client, &MatrixClient::presenceUpdateFailed, this,
            [this](const QString& error) {
        emitFeedback(error.isEmpty() ? tr("Could not update your status.")
                                     : tr("Could not update your status: %1").arg(error),
                     QStringLiteral("error"));
    });
    connect(m_client, &MatrixClient::channelOrderFailed, this,
            [this](const QString&, const QString& error) {
        emitFeedback(error.isEmpty() ? tr("Could not reorder the channel.")
                                     : tr("Could not reorder the channel: %1").arg(error),
                     QStringLiteral("error"));
    });

    // Handle leave room success. Also the end of a declined invite: the
    // room was never in the sidebar, so only the invite list changes.
    connect(m_client, &MatrixClient::leaveRoomSuccess, this, [this](const QString& roomId) {
        if (m_inviteAnswersInFlight.remove(roomId)) {
            m_pendingInviteIds.remove(roomId);
            m_pendingInvites.erase(
                std::remove_if(m_pendingInvites.begin(), m_pendingInvites.end(),
                               [&](const auto& inv) { return inv.roomId == roomId; }),
                m_pendingInvites.end());
            emit pendingInvitesChanged();
        }
        dropRoomsGoneForMe({roomId}, RoomGoneCause::OwnAction);
    });
    // A refused leave used to vanish: the room simply stayed with no word.
    connect(m_client, &MatrixClient::leaveRoomError, this,
            [this](const QString& roomId, const QString& error) {
        const bool wasInvite = m_inviteAnswersInFlight.remove(roomId);
        if (wasInvite) emit pendingInvitesChanged();
        const QString what = wasInvite ? tr("Could not decline the invite.")
                                       : tr("Could not leave.");
        emitFeedback(error.isEmpty() ? what : what + QLatin1Char(' ') + error,
                     QStringLiteral("error"));
    });
    // Accepted: the joined room arrives in the next sync, which opens it
    // (onLiveSync). The invite entry stays hidden until the server stops
    // restating it.
    connect(m_client, &MatrixClient::joinRoomSuccess, this, [this](const QString& roomId) {
        if (!m_inviteAnswersInFlight.contains(roomId)) return;
        m_openAfterJoin = roomId;
        if (m_roomListModel->hasRoom(roomId)) {
            m_openAfterJoin.clear();
            setActiveRoom(roomId);
        }
    });
    connect(m_client, &MatrixClient::joinRoomError, this,
            [this](const QString& roomId, const QString& error) {
        const bool wasInvite = m_inviteAnswersInFlight.remove(roomId);
        if (wasInvite) emit pendingInvitesChanged();
        const QString what = wasInvite ? tr("Could not accept the invite.")
                                       : tr("Could not join.");
        emitFeedback(error.isEmpty() ? what : what + QLatin1Char(' ') + error,
                     QStringLiteral("error"));
    });
}

ServerConnection::~ServerConnection()
{
    disconnectFromServer();
}

void ServerConnection::setCredentials(const QString& userId, const QString& accessToken,
                                       const QString& deviceId, const QString& displayName)
{
    m_userId = userId;
    m_accessToken = accessToken;
    m_deviceId = deviceId;
    m_displayName = displayName;
    m_client->setAccessToken(accessToken);
    loadDirectRoomsForAccount();

    // A restored entry with no token is one whose token the homeserver
    // already rejected — ServerManager blanks the stored copy on expiry so a
    // relaunch cannot quietly redial with a credential we know is dead.
    // Firing /sync anyway would just buy a second 401 behind a
    // "Reconnecting…" banner, which is the shape of the bug this whole
    // change exists to remove. Go straight to the state the user can act on.
    if (accessToken.isEmpty()) {
        m_auth.noteTokenRejected();
        m_connected = false;
        m_connectionStatus = 3;
        m_syncErrorMessage =
            tr("Your session has expired. Sign in again to reconnect.");
        emit connectedChanged();
        emit connectionStatusChanged();
        emit syncErrorMessageChanged();
        emit sessionAuthChanged();
        emit sessionExpired(m_serverUrl);
        return;
    }

    m_connected = true;
    // Connecting until the first /sync answers (processSyncResponse). It
    // used to be an optimistic 1, which the first failed poll turned into
    // "Reconnecting" — a launch that read as a lost connection. Emitted
    // because a rebuilt connection must not sit showing whatever the dead
    // one last said until the first reply landed.
    m_connectionStatus = 4;
    m_connectingFailures = 0;
    emit connectedChanged();
    emit connectionStatusChanged();
    startSync();

    // The block list, once, here. /sync carries account data now, so a block
    // made on another device WILL arrive on its own — but only as a delta,
    // above the token this session starts from, and a session that was not
    // running for the write has nothing to replay it from. This is the read
    // that establishes what the list currently is; the pushes keep it that
    // way. Cheap: one GET of a document that is usually empty, on a path the
    // session has just authenticated.
    refreshBlockedUsers();

    // Persisted ids can be stale or corrupt (a doubled "@" once shipped
    // via a registration bug), and every self-identity comparison —
    // sync self-event filtering, voice mesh reconciliation, the member
    // list's "that's me" row — is a strict string match on m_userId. A
    // wrong id makes the client stop recognizing itself, up to offering
    // WebRTC connections to its own user. Reconcile against the
    // server's canonical answer; old servers without the endpoint just
    // never reply.
    connect(m_client, &MatrixClient::whoamiResult, this,
        [this](const QString& canonicalId, bool isBot) {
            // Free answer for our own identity — /whoami reports it and this
            // runs on every session, so the one user whose badge appears in
            // their own messages never costs a profile probe. Recorded before
            // the early return below, which fires in the ordinary case where
            // the stored id was already right.
            recordBotFlag(canonicalId, isBot);
            if (canonicalId == m_userId) return;
            qWarning() << "stored user id" << m_userId
                       << "differs from server canonical" << canonicalId
                       << "— correcting";
            // "Never told a name", in both spellings it reaches us in: the
            // sentinel applyLoginResponse writes, and the localpart that
            // displayName() answers with — which is what ServerManager
            // persisted, so it is what a restored entry hands back. Either
            // way it was derived from the id we are about to replace, so it
            // has to be re-derived rather than left describing the old one.
            const bool displayNameWasId = (m_displayName == m_userId
                                           || m_displayName == localpartOf(m_userId));
            m_userId = canonicalId;
            loadDirectRoomsForAccount();
            if (displayNameWasId) {
                m_displayName = canonicalId;
                emit displayNameChanged();
            }
            // V-L1: the glare window. setLocalUserId was already handed
            // the stored id — to the session (offer-direction tie-break)
            // and, if a call is somehow already up, to the engine. A
            // stale id there makes this client stop recognising itself,
            // up to offering a WebRTC connection to its own user.
            if (m_voiceSession) m_voiceSession->setLocalUserId(canonicalId);
#ifdef BSFCHAT_VOICE_ENABLED
            if (m_voiceEngine) m_voiceEngine->setLocalUserId(canonicalId);
#endif
            emit userIdChanged();
            // Every permission answer is "for m_userId", so they all just
            // changed with it (U-7).
            ++m_permissionsGeneration;
            emit permissionsChanged();
            emit identityCorrected();
            // The block list is stored per user id and the GET above went out
            // with the stale one, which the server answers 403 (account data
            // is readable only by its owner). Ask again now that we know who
            // we are, or this session shows an empty block list for the whole
            // of its life.
            refreshBlockedUsers();
        }, Qt::SingleShotConnection);
    m_client->whoami();
}

void ServerConnection::awaitLoginReply()
{
    // Qt::SingleShotConnection disconnects a slot AFTER it fires, so the arm
    // that did not fire stays connected: a failed attempt leaves a live
    // loginSuccess handler behind, a successful one leaves a live loginError
    // handler. Adding a second login to the life of one connection — which
    // is exactly what re-authentication is — therefore double-reported.
    // Drop both arms before re-arming.
    disconnect(m_client, &MatrixClient::loginSuccess, this, nullptr);
    disconnect(m_client, &MatrixClient::loginError, this, nullptr);

    QObject::connect(m_client, &MatrixClient::loginSuccess, this,
        [this](const bsfchat::LoginResponse& resp) { applyLoginResponse(resp); },
        Qt::SingleShotConnection);
    // Deliberately NOT routed through emitFeedback and deliberately not
    // gated on shouldSuppressSubsystemError: this is the recovery path, not a
    // subsystem driving a dead token. The session IS expired while a re-auth
    // runs, so the guard would suppress precisely the message that says why
    // signing in just failed — and an unclearable error state with no stated
    // cause is defect 2 in net/SessionAuth.h, the thing that made the
    // 2026-09-19 incident survive restarts. A future sweep tidying up the
    // remaining unguarded error surfaces must leave this one alone.
    QObject::connect(m_client, &MatrixClient::loginError, this,
        [this](const QString& error) { onLoginAttemptFailed(error); },
        Qt::SingleShotConnection);
}

void ServerConnection::applyLoginResponse(const bsfchat::LoginResponse& resp)
{
    // A re-auth may come back as somebody else: the browser held another
    // account's session, or a different username went into the password
    // prompt. Everything this object has cached is the previous account's,
    // and carrying it over would show one person another's rooms and
    // messages (audit C-8). Same account: unchanged behaviour below.
    const QString previousUserId = m_userId;
    const QString newUserId = QString::fromStdString(resp.user_id);
    const bool switchedAccount = !previousUserId.isEmpty() && newUserId != previousUserId;

    m_userId = newUserId;
    loadDirectRoomsForAccount();
    m_accessToken = QString::fromStdString(resp.access_token);
    m_deviceId = QString::fromStdString(resp.device_id);
    // Only on a first login. Overwriting it on re-auth would replace a real
    // profile name with the MXID every time a session is renewed — but the
    // old account's name is not this account's, so a switch resets it.
    if (m_displayName.isEmpty() || switchedAccount) m_displayName = m_userId;
    m_client->setAccessToken(m_accessToken);

    m_reauthWatchdog.stop();
    m_auth.noteAuthenticated();
    m_connected = true;
    m_connectionStatus = 1;
    m_syncErrorMessage.clear();

    // The stream position belonged to the session the server just replaced.
    // SyncLoop would eventually abandon a rejected `since` on its own, but
    // paying for one full sync at sign-in is cheaper and deterministic than
    // three failed polls and a backoff on the way out of an outage.
    m_forceFullSync = true;
    m_syncLoop->setSince(QString());
    if (m_cacheWired) m_cache->clearSyncToken();
    // Everything else a broken sync chain needs, exactly as for a token the
    // server abandoned: no notification burst for the catch-up, no cached
    // window replayed across the gap.
    if (m_firstSyncProcessed) beginSyncEpoch();

    emit userIdChanged();
    emit displayNameChanged();
    emit connectedChanged();
    emit connectionStatusChanged();
    emit syncErrorMessageChanged();
    emit sessionAuthChanged();
    emit loginSucceeded();
    if (switchedAccount) {
        qWarning().noquote() << "[ServerConnection] re-authentication on" << m_serverUrl
                             << "signed in as a different account; starting a new session";
        // No sync on this object: ServerManager replaces it with a fresh
        // connection for the new account, which runs the initial sync the
        // way a brand-new login does. Syncing here first would merge the
        // new account's rooms into the old account's state.
        emit accountSwitched(previousUserId, newUserId);
        return;
    }
    startSync();
}

void ServerConnection::onLoginAttemptFailed(const QString& error)
{
    // needsReauth, not isReauthenticating: an attempt can end in Expired
    // before its reply lands — the prompt dismissed mid-request, the
    // watchdog, a late 401 — and a failure arriving then is still a
    // re-auth's. Routing it to loginFailed would have ServerManager remove a
    // server the user only meant to sign back in to. A server being ADDED
    // never leaves Authenticated before its first login, so it is unaffected.
    if (m_auth.needsReauth()) {
        // Deliberately NOT loginFailed: ServerManager answers that by
        // removing the connection, which is correct for a server being added
        // and destroys a server the user has been on for months.
        failReauth(error);
        return;
    }
    emit loginFailed(error);
}

void ServerConnection::login(const QString& username, const QString& password)
{
    awaitLoginReply();
    m_client->login(username, password);
}

void ServerConnection::registerUser(const QString& username, const QString& password)
{
    QObject::connect(m_client, &MatrixClient::registerSuccess, this,
        [this](const bsfchat::LoginResponse& resp) {
            m_userId = QString::fromStdString(resp.user_id);
            m_accessToken = QString::fromStdString(resp.access_token);
            m_deviceId = QString::fromStdString(resp.device_id);
            m_displayName = m_userId;
            loadDirectRoomsForAccount();
            m_client->setAccessToken(m_accessToken);
            m_connected = true;
            m_connectionStatus = 1;
            emit userIdChanged();
            emit displayNameChanged();
            emit connectedChanged();
            emit connectionStatusChanged();
            emit registerSucceeded();
            startSync();
        }, Qt::SingleShotConnection);

    // Unguarded for the same reason as loginError above: registering is how
    // you get a live credential, so suppressing its failure on the grounds
    // that the session is dead hides the only message that can unstick the
    // user. See the note at the loginError connect in beginPasswordLogin.
    QObject::connect(m_client, &MatrixClient::registerError, this,
        [this](const QString& error) {
            emit registerFailed(error);
        }, Qt::SingleShotConnection);

    m_client->registerUser(username, password);
}

QString ServerConnection::identityProviderUrl() const
{
    if (m_identityClient)
        return m_identityClient->providerUrl();
    // No OIDC flow ran in this process — the usual case after a restart.
    // Fall back to what the saved server entry was restored with, so a
    // self-hosted identity provider survives relaunching the client.
    return m_storedIdentityProviderUrl;
}

void ServerConnection::setIdentityProviderUrl(const QString& url)
{
    m_storedIdentityProviderUrl = url;
}

QString ServerConnection::homeserverUrl() const
{
    return m_client->homeserver();
}

void ServerConnection::forgetLocalData()
{
    m_syncLoop->stop();
    m_timelines.clear();
    m_persistedTimelineGen.clear();
    m_cache->close();
    m_cacheWired = false;
    LocalCache::removeFilesFor(m_userId, m_serverUrl);
    // And this account's DM list (audit 3, #11): it outlived sign-out and was
    // shown to whoever signed in next.
    const QString dmGroup = bsfchat::net::directRoomsSettingsGroup(m_serverUrl, m_userId);
    if (!dmGroup.isEmpty()) QSettings().remove(dmGroup);
    m_directRooms.clear();
    m_directRoomsGroup.clear();
    // And the media it served: downloaded attachments and videos are cached
    // per server origin (C2-7). Both the saved address and the homeserver
    // .well-known pointed at, since media URLs are built from either.
    MediaDownloader::removeCacheForServer(m_serverUrl);
    const QString homeserver = homeserverUrl();
    if (!homeserver.isEmpty()
        && MediaDownloader::cacheBucketFor(homeserver) != MediaDownloader::cacheBucketFor(m_serverUrl))
        MediaDownloader::removeCacheForServer(homeserver);
}

QString ServerConnection::signInResource() const
{
    return oidc::resourceForHomeserver(m_client->homeserver());
}

void ServerConnection::loginWithIdToken(const QString& idToken)
{
    awaitLoginReply();
    m_client->loginWithToken(idToken);
}

void ServerConnection::loginWithOidc(const QString& providerUrl)
{
    // "Fail loudly" — startLogin("") opens no browser, makes no request and
    // reports nothing, so a caller holding an empty provider URL produced a
    // button that visibly did nothing. beginReauth() re-reads the provider
    // from the server precisely so this cannot happen, but the guard belongs
    // here too: this method is Q_INVOKABLE and ServerManager calls it with a
    // value parsed out of a login-flows reply.
    if (providerUrl.isEmpty()) {
        onLoginAttemptFailed(
            tr("This server did not say where to sign in "
               "(no identity provider in its login flows)."));
        return;
    }

    // The server this token is for is the one it will be POSTED to —
    // m_client's homeserver, where m.login.token goes — and nothing else.
    // Not the address the user typed (well-known may have moved us), and
    // never anything this server advertised: that is what keeps a hostile
    // server from getting us to request a token audienced to another one
    // (identity audit 2026-09, C1; see identity/OidcRequest.h).
    const QString resource = oidc::resourceForHomeserver(m_client->homeserver());
    if (resource.isEmpty()) {
        onLoginAttemptFailed(
            tr("This server's address (%1) cannot be used for BSFChat ID sign-in.")
                .arg(m_client->homeserver()));
        return;
    }

    if (!m_identityClient) {
        m_identityClient = new IdentityClient(this);
    } else {
        // One browser flow per connection, the same rule beginReauth() has
        // always applied — but this path never consulted it. beginReauth()
        // guards re-authentication through SessionAuth; the FIRST sign-in
        // does not go through SessionAuth at all (a new ServerConnection is
        // in the Authenticated phase until something rejects a token it does
        // not have), so nothing stopped a second loginWithOidc from landing
        // on a connection whose browser flow was still open. startLogin()
        // begins with cancel(), so what that did was silently abandon the
        // page the user was looking at and open another — the client half of
        // the superseded-consent 403.
        if (m_identityClient->isActive()) {
            qWarning().noquote()
                << "[ServerConnection] a BSFChat ID sign-in for" << serverUrl()
                << "is already in flight; not starting a second one";
            return;
        }
        // Same asymmetry as awaitLoginReply(): the SingleShotConnection that
        // did not fire is still attached, so a second OIDC attempt on one
        // connection — i.e. every re-authentication — would report twice.
        m_identityClient->disconnect(this);
    }

    m_identityClient->setHeldRefreshTokenSource(m_heldRefreshToken);
    connect(m_identityClient, &IdentityClient::loginCompleted, this,
        [this, providerUrl](const QString& idToken, const QString& /*accessToken*/,
                            const QString& refreshToken) {
            // The consent just given lives in the grant this exchange made;
            // the session must move to it (I2-2).
            if (m_browserGrant)
                m_browserGrant(providerUrl, refreshToken,
                               m_identityClient->spentHeldRefreshToken());
            // Use the id_token to authenticate with the Matrix server.
            awaitLoginReply();
            m_client->loginWithToken(idToken);
        }, Qt::SingleShotConnection);

    connect(m_identityClient, &IdentityClient::loginFailed, this,
        [this](const QString& error) {
            onLoginAttemptFailed(error);
        }, Qt::SingleShotConnection);

    // NOT SingleShotConnection and NOT routed through onLoginAttemptFailed:
    // the attempt is still running, and the only thing that has gone wrong
    // is that the user has to open the link themselves.
    connect(m_identityClient, &IdentityClient::browserOpenFailed, this,
        &ServerConnection::browserOpenFailed, Qt::UniqueConnection);

    m_identityClient->startLogin(providerUrl, resource);
}

void ServerConnection::onAccessTokenRejected(const QString& errorBody)
{
    Q_UNUSED(errorBody);
    // Ten requests in flight all 401 at once; one banner between them.
    if (!m_auth.noteTokenRejected()) return;

    m_syncLoop->stop();
    m_voicePollTimer->stop();

    // Drop the credential here, not just in the UI. Everything downstream
    // that used to keep the session wedged read it back out: rebuildConnection
    // copied old->accessToken() onto the replacement object, and settings kept
    // it across relaunches. A token the server has rejected is not a
    // credential, and nothing should be able to find one here to retry.
    m_accessToken.clear();
    m_client->setAccessToken(QString());

    m_connected = false;
    m_connectionStatus = 3; // session expired
    m_syncErrorMessage =
        tr("Your session has expired. Sign in again to reconnect.");
    clearVoiceError();

    emit connectedChanged();
    emit connectionStatusChanged();
    emit syncErrorMessageChanged();
    emit sessionAuthChanged();
    emit sessionExpired(m_serverUrl);
}

void ServerConnection::failReauth(const QString& error)
{
    returnToExpired();
    emit reauthFailed(error);
}

void ServerConnection::cancelReauth()
{
    if (!m_auth.isReauthenticating()) return;
    returnToExpired();
}

void ServerConnection::returnToExpired()
{
    // Back to Expired, never to a terminal state: the button has to work
    // again. The version this replaced could only be cleared by removing the
    // server from the sidebar and adding it back.
    m_reauthWatchdog.stop();
    m_auth.noteReauthFailed();
    m_connected = false;
    m_connectionStatus = 3;
    m_syncErrorMessage =
        tr("Your session has expired. Sign in again to reconnect.");
    emit connectedChanged();
    emit connectionStatusChanged();
    emit syncErrorMessageChanged();
    emit sessionAuthChanged();
}

void ServerConnection::beginReauth()
{
    // One browser flow at a time — unless the one running has gone stale
    // (SessionAuth::kReauthStaleMs), which is what stops a hung step from
    // refusing every later click.
    if (!m_auth.beginReauth(QDateTime::currentMSecsSinceEpoch())) return;
    m_reauthWatchdog.start();

    // Anything still holding the old credential goes quiet first.
    m_syncLoop->stop();
    m_voicePollTimer->stop();
    if (inVoiceChannel()) leaveVoiceChannel();
    m_accessToken.clear();
    m_client->setAccessToken(QString());
    m_connected = false;
    m_connectionStatus = 3;
    m_syncErrorMessage = tr("Signing in…");
    clearVoiceError();
    emit connectedChanged();
    emit connectionStatusChanged();
    emit syncErrorMessageChanged();
    emit sessionAuthChanged();

    // Ask the server how to sign in, every time, instead of trusting a value
    // stored at first login. The persisted identityProviderUrl is written
    // from the identity-first flow's URL and is empty for any entry created
    // by a password login; a server that switches IdP, or switches from
    // passwords to OIDC, invalidates every stored copy at once. The answer
    // is one cheap unauthenticated GET away and is always current.
    auto* probe = new MatrixClient(this);
    probe->setHomeserver(m_serverUrl);

    connect(probe, &MatrixClient::loginFlowsResult, this,
        [this, probe](const QJsonArray& flows) {
            probe->deleteLater();
            QString providerUrl;
            bool passwordFlow = false;
            for (const auto& v : flows) {
                const QJsonObject flow = v.toObject();
                const QString type = flow.value(QStringLiteral("type")).toString();
                if (type == QLatin1String("m.login.token")) {
                    const QString p =
                        flow.value(QStringLiteral("identity_provider")).toString();
                    if (!p.isEmpty()) providerUrl = p;
                } else if (type == QLatin1String("m.login.password")) {
                    passwordFlow = true;
                }
            }
            if (!providerUrl.isEmpty()) {
                if (m_oidcSignIn) m_oidcSignIn(providerUrl);
                else loginWithOidc(providerUrl);
                return;
            }
            if (passwordFlow) {
                // The wait from here is the user's, not the network's; the
                // prompt's Cancel (cancelReauth) is what ends it.
                m_reauthWatchdog.stop();
                emit reauthPasswordRequired(m_serverUrl, m_userId);
                return;
            }
            failReauth(tr("This server doesn't offer a sign-in method this "
                          "client supports."));
        }, Qt::SingleShotConnection);

    connect(probe, &MatrixClient::loginError, this,
        [this, probe](const QString& error) {
            probe->deleteLater();
            failReauth(tr("Couldn't ask %1 how to sign in: %2")
                           .arg(m_serverUrl, error));
        }, Qt::SingleShotConnection);

    probe->getLoginFlows();
}

void ServerConnection::reauthWithPassword(const QString& username,
                                           const QString& password)
{
    // Only reachable as the answer to reauthPasswordRequired. Outside that
    // window this would be a silent second login on a healthy connection.
    //
    // An Expired session is not healthy, though: a prompt left open past the
    // stale bound, or answered after a late 401 knocked the phase back, must
    // still be able to sign in rather than leave its button spinning forever.
    if (!m_auth.isReauthenticating()) {
        if (!m_auth.needsReauth()) return;
        if (!m_auth.beginReauth(QDateTime::currentMSecsSinceEpoch())) return;
        emit sessionAuthChanged();
    }
    m_reauthWatchdog.start();
    awaitLoginReply();
    m_client->login(username, password);
}

void ServerConnection::disconnectFromServer()
{
    m_syncLoop->stop();
    resetRoomReconcile();
    // The bot set is a fact about THIS server's users; a reconnect may be as
    // a different account against a server whose bot set has moved. The
    // member list rebuilds itself from fresh member events, so only the
    // message model's stamped copies need re-resolving.
    m_botUserIds.clear();
    m_botAdminModel->reset();
    m_selfRoleModel->reset();
    // A block list belongs to one account on one server. A reconnect may be as
    // a different account, and carrying the old list over would show one
    // person's blocks under another person's name.
    m_blockedUsersModel->reset();
    m_messageModel->refreshBotFlags();
    // Cached timelines are facts about THIS account on THIS server, and the
    // comment above is the reason: a reconnect may be as a different user.
    // Dropped rather than marked stale, because stale windows are still
    // replayed once the next sync vouches for them, and one account must
    // never be shown another's messages. The cost of being wrong about this
    // is a privacy incident; the cost of clearing is one round trip per
    // channel. The member fetch times go with them for the same reason.
    m_timelines.clear();
    m_persistedTimelineGen.clear();
    m_membersFetchedAt.clear();
    // Unsent messages belong to the account that wrote them, for the same
    // reason: never re-shown (or retried) under another one.
    for (const auto& e : std::as_const(m_outbox)) m_client->forgetMessage(e.localId);
    m_outbox.clear();
    // Queued read markers belong to the session being torn down; sending
    // them after it would go out with whatever token comes next, or none.
    // Forget that they were "sent" too, so the next advance after a
    // reconnect is not deduplicated against a POST that never happened.
    m_readMarkerTimer->stop();
    for (const QString& roomId : std::as_const(m_pendingReadMarkers))
        m_sentReadMarkerTs.remove(roomId);
    m_pendingReadMarkers.clear();
    m_readMarkerRetries.clear();

    m_connected = false;
    m_connectionStatus = 0;
    emit connectedChanged();
    emit connectionStatusChanged();
}

int ServerConnection::maxMessageBytes() const
{
    return m_client->maxMessageBodyBytes();
}

void ServerConnection::startSync()
{
    m_client->getMediaConfig();
    m_client->getServerLimits();
    // A new session: no earlier /joined_rooms answer may act on it.
    resetRoomReconcile();
    // Resume where the last session left off when we can. An initial /sync
    // is the most expensive request the server serves — full state plus a
    // VIEW_CHANNEL check for every joined room — and the client used to pay
    // for one on every launch because LocalCache was a stub.
    //
    // Every condition below is a reason to fall back to the old behaviour,
    // because a wrong resume is far worse than a slow one: an incremental
    // sync carries only state that *changed*, so a client that resumes
    // without a matching snapshot comes up with an empty sidebar.
    //
    // A login has just replaced the credential, so the cached `since`
    // belongs to the session the server retired. Skip the RESUME, not the
    // cache: the snapshot store still has to be opened and wired, or this
    // process would persist nothing for the next launch.
    const bool mayResume = !m_forceFullSync;
    m_forceFullSync = false;
    if (!m_cacheWired && !m_userId.isEmpty()
        && qEnvironmentVariableIntValue("BSFCHAT_NO_SYNC_CACHE") == 0
        && m_cache->open(m_userId, m_serverUrl)) {
        m_cacheWired = true;
        // Warm the in-memory windows from disk. They come up STALE — see the
        // freshness rule in store/RoomTimelineCache.h — so nothing is
        // replayed into a timeline until the first sync response has vouched
        // for them, which lands a few hundred milliseconds from now, long
        // before a user has picked a channel. What this buys is that the
        // first open of each channel after a launch is instant too, which on
        // a phone is nearly every open: iOS kills the app on most
        // backgroundings.
        const auto persisted = m_cache->timelines();
        for (auto it = persisted.constBegin(); it != persisted.constEnd(); ++it) {
            m_timelines.adopt(it.key(), it.value());
            // What was just read IS what is on disk.
            m_persistedTimelineGen.insert(it.key(), m_timelines.generation(it.key()));
        }
        if (!persisted.isEmpty()) {
            qCInfo(logTimeline).nospace()
                << "cache loaded rooms=" << persisted.size() << " from disk";
        }
        const QString token = m_cache->syncToken();
        const qint64 ageMs = m_cache->syncTokenAgeMs();
        // Snapshots go stale in ways an incremental sync will never correct:
        // a room we lost VIEW_CHANNEL on, or were removed from, simply stops
        // appearing rather than arriving as a delta. Bound the exposure.
        constexpr qint64 kMaxSnapshotAgeMs = 7LL * 24 * 60 * 60 * 1000;
        bsfchat::SyncResponse hydrated;
        if (mayResume
            && LocalCache::isValidSyncToken(token)
            && ageMs >= 0 && ageMs < kMaxSnapshotAgeMs
            && m_cache->buildHydrationSync(hydrated)) {
            m_hydratingFromCache = true;
            // Replayed through the normal path on purpose: the state-event
            // ingestion in processSyncResponse is long and grows, and a
            // second copy of it here would drift within a release.
            processSyncResponse(hydrated);
            m_hydratingFromCache = false;
            m_resumedFromCache = true;
            m_syncLoop->setSince(token);
        }
        // If the loop ends up rejecting that token, drop it so the next
        // launch doesn't retry it, and let the resulting full sync prune
        // rooms again.
        connect(m_syncLoop, &SyncLoop::sinceTokenAbandoned, this, [this] {
            m_cache->clearSyncToken();
        });
    }
    m_syncLoop->start();
}

void ServerConnection::beginSyncEpoch()
{
    // The next reply is a full initial sync: catch-up, not live traffic, so
    // it must not notify for every unread message on the server.
    m_catchUpSyncPending = true;
    m_resumedFromCache = false;
    // The chain of syncs that guaranteed head-currency is broken, so no
    // window may be replayed until a full sync has re-established it. Stale,
    // not dropped: the full sync restarts each window it cannot join up to
    // (`limited`, in processSyncResponse) and keeps the rest.
    m_timelines.markStale();
}

qint64 ServerConnection::sinceRoomOpenMs() const
{
    return m_roomOpenTimer.isValid() ? m_roomOpenTimer.elapsed() : -1;
}

void ServerConnection::noteTimelineVisible(int rows)
{
    if (!m_roomOpenTimer.isValid() || m_timelineVisibleLogged) return;
    // Latched, not invalidated: a fill can still be running when the first
    // rows appear (a /sync-populated room, or a page that landed before the
    // last one), and those later lines must keep stamping against the same
    // t=0. What must not happen is a second "visible" from a late relayout of
    // the same room — the latch is cleared by the next setActiveRoom().
    m_timelineVisibleLogged = true;
    qCInfo(logTimeline).nospace()
        << "visible rows=" << rows << " sinceOpen=" << m_roomOpenTimer.elapsed() << "ms";
}

void ServerConnection::loadMembersForRoom(const QString& roomId)
{
    // First, load from our cache (events we've seen in sync)
    //
    // Replay cached member events to build current state
    // We need to build the final state, not just replay — a user might have
    // joined then left. Process all events in order, keeping latest per-user.
    // Then hand the model the result as one reset rather than one insertion
    // per member.
    QVector<bsfchat::RoomEvent> latest;
    if (const auto it = m_roomMembers.constFind(roomId); it != m_roomMembers.constEnd()) {
        QMap<QString, bsfchat::RoomEvent> latestByUser;
        for (const auto& ev : it.value()) {
            if (ev.state_key.has_value()) {
                latestByUser[QString::fromStdString(*ev.state_key)] = ev;
            }
        }
        latest.reserve(latestByUser.size());
        for (const auto& ev : std::as_const(latestByUser)) latest.append(ev);
    }
    m_memberListModel->resetFromEvents(latest);

    // Then fetch from the server — but not on every single switch.
    //
    // This was unconditional, so every channel switch spent a round trip
    // (~190 ms measured against production, for a nine-member server)
    // re-fetching a list the client had just rebuilt from cache, competing
    // with the /messages fill for the same connection pool.
    //
    // What the fetch is actually for is members from before our sync window,
    // and the cache covers that in the normal case: a full sync carries every
    // room's complete m.room.member state, and store/LocalCache.h snapshots
    // it, so a client that has synced once already has the list. The fetch is
    // therefore a repair, not the source — so it runs when there is nothing
    // cached, and otherwise at most once per room per refresh interval.
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 last = m_membersFetchedAt.value(roomId, 0);
    const bool haveCached = !m_roomMembers.value(roomId).isEmpty();
    bool fetching = false;
    if (!haveCached || last == 0 || now - last >= kMembersRefetchMs) {
        m_membersFetchedAt.insert(roomId, now);
        m_membersTimer.restart();
        m_client->getRoomMembers(roomId);
        fetching = true;
    }
    // "Loading" only when there is nothing to show meanwhile; a refetch
    // behind a cached list is invisible, as it always was.
    setMembersStatus(fetching && m_memberListModel->rowCount() == 0 ? 1 : 0);
}

void ServerConnection::setMembersStatus(int status)
{
    if (m_membersStatus == status) return;
    m_membersStatus = status;
    emit membersStatusChanged();
}

void ServerConnection::retryMembers()
{
    if (m_activeRoomId.isEmpty()) return;
    m_membersFetchedAt.remove(m_activeRoomId);
    loadMembersForRoom(m_activeRoomId);
}

void ServerConnection::setActiveRoom(const QString& roomId)
{
    // Always flip back to the text view when a text channel is selected,
    // even if the room id didn't change — otherwise clicking the current
    // text channel while the VoiceRoom is showing wouldn't return you to
    // text reading.
    if (m_viewingVoiceRoom) {
        m_viewingVoiceRoom = false;
        emit viewingVoiceRoomChanged();
    }
    if (m_activeRoomId == roomId) return;

    // Persist the newest-seen timestamp for the room we're leaving
    // BEFORE we wipe its model — otherwise the QML-side persist hook
    // races the clear and writes a 0, and the next time the user
    // opens this room the unread-divider lookup treats every loaded
    // event as "newer than nothing" and lands them at the top of
    // the channel. Centralising the persist on the C++ side closes
    // that race and is a no-op if no Settings is wired (e.g. tests).
    //
    // Gated on the view's last at-bottom sample (U-M3): writing the
    // newest LOADED timestamp for somebody who was reading halfway up
    // marks everything below it read and destroys the unread divider
    // they would have come back to.
    if (!m_activeRoomId.isEmpty() && m_messageModel && m_settings
        && m_timelineAtBottom) {
        qint64 newestTs = m_messageModel->newestServerTimestampMs();
        if (newestTs > 0) {
            m_settings->setLastReadTs(m_activeRoomId, newestTs);
        }
    }
    // Persist the window of the room being LEFT. A switch is the natural
    // write point: it is rare, the window is complete, and it is the only
    // moment at which the user has demonstrably finished with the room.
    // Best-effort — a failed write costs the next launch one round trip.
    //
    // Only when the window has changed since it was last written (or read
    // back from disk). The write is a DELETE plus up to 150 INSERTs and a
    // commit on the GUI thread, at the start of every switch — and flicking
    // back and forth between two quiet channels used to rewrite both,
    // unchanged, every time.
    if (!m_activeRoomId.isEmpty() && m_cacheWired) {
        const quint64 gen = m_timelines.generation(m_activeRoomId);
        if (const auto* window = m_timelines.window(m_activeRoomId);
            window && m_persistedTimelineGen.value(m_activeRoomId, 0) != gen) {
            m_cache->recordTimeline(m_activeRoomId, *window);
            m_persistedTimelineGen.insert(m_activeRoomId, gen);
        }
    }

    // The incoming room has its own scroll position; assume nothing about
    // it until the view says otherwise.
    m_timelineAtBottom = false;

    m_activeRoomId = roomId;
    // t=0 for the whole switch (util/TimelineTrace.h). Started here rather
    // than at the top of the function so the early return for "same room"
    // does not re-arm it.
    m_roomOpenTimer.restart();
    m_timelineVisibleLogged = false;
    m_fillRawEvents = 0;
    m_fillNetMs = 0;
    // `discarding` is the row count of the room being LEFT — this runs just
    // before m_messageModel->clear(). It is in the trace because it is the
    // shape of the problem: there is ONE MessageModel for the whole
    // connection and a switch throws its contents away, so re-opening a
    // channel you were reading a second ago costs exactly as much as opening
    // it for the first time. Nothing caches timeline events, in memory or on
    // disk (store/LocalCache.h stores state events only, never timeline).
    qCInfo(logTimeline).nospace()
        << "open room=" << roomId << " \"" << m_roomListModel->roomDisplayName(roomId)
        << "\" discarding=" << m_messageModel->rowCount() << " rows";

    // Remember this channel for the next time this server comes to the
    // foreground — a server switch, or the next launch. Keyed per server, so
    // switching between servers restores each one's own channel rather than
    // dropping the user on an empty state.
    //
    // Lives here rather than in the QML shells because both shells had to
    // duplicate it and neither could see the server-switch path at all. Voice
    // rooms are excluded: restoring one on launch would put the microphone on
    // the network without the user asking. A restore is not a no-op guard —
    // setActiveRoom is only reached for a channel the user (or a restore)
    // actually opened, and rewriting the same value is harmless.
    // DMs are excluded too (audit 3): the memory is "which of this server's
    // channels", and a DM written here replaced it, so the server reopened
    // on the fallback channel after every DM.
    if (m_settings && !roomId.isEmpty() && !m_roomListModel->isVoiceRoom(roomId)
        && !isDirectRoom(roomId))
        m_settings->setLastTextRoomFor(m_serverUrl, roomId);

    m_messageModel->clear();
    m_memberListModel->clear();

    // Clear typing state when switching rooms
    if (!m_typingDisplay.isEmpty()) {
        m_typingDisplay.clear();
        m_typingUsers.clear();
        emit typingDisplayChanged();
    }
    m_typingTimer->stop();
    m_typingStopTimer->stop();

    // Get room name and topic from the room list model
    m_activeRoomName = m_roomListModel->roomDisplayName(roomId);
    m_activeRoomTopic = m_roomListModel->roomTopic(roomId);

    // NO unread reset and NO read marker here any more (U-M3). Opening a
    // channel is not reading it: this used to tell the server everything
    // was read the instant the room came on screen, so a user who opened
    // a busy channel and switched away had no way back to what they had
    // missed. markRoomRead() does it when the view reports the user is
    // actually at the end of the timeline.

    emit activeRoomIdChanged();
    emit activeRoomNameChanged();
    emit activeRoomTopicChanged();

    // Load members and messages for this room
    if (!roomId.isEmpty()) {
        // The cached window first, and synchronously: these rows are in the
        // model before this function returns, so a channel the client has
        // already seen paints in the same frame as the tap instead of after
        // a round trip. Only when the window is head-current — see the
        // freshness rule in store/RoomTimelineCache.h, and note that
        // ingestHistoryEvents PREPENDS the fill's first page under whatever
        // is loaded, which is only correct if nothing newer is missing.
        // Unsent messages of this room first: the timeline below slots in
        // above them, and a cached or fetched copy of one that did land
        // adopts its row rather than duplicating it.
        restoreOutbox(roomId);
        int cachedRows = 0;
        if (m_timelines.isFresh()) {
            if (const auto* window = m_timelines.window(roomId)) {
                const int before = m_messageModel->rowCount();
                m_messageModel->ingestCachedWindow(*window, m_userId);
                cachedRows = m_messageModel->rowCount() - before;
            }
        }
        if (cachedRows > 0) {
            qCInfo(logTimeline).nospace()
                << "cache hit rows=" << cachedRows
                << " events=" << m_timelines.eventCount(roomId)
                << " sinceOpen=" << sinceRoomOpenMs() << "ms";
        }
        loadMembersForRoom(roomId);
        // Still fetched, even on a hit. Not for the rows — for the
        // pagination cursor: MessageModel refuses a Gesture or Viewport fill
        // with no prev-batch token, so a channel served purely from cache
        // could not be scrolled back. The difference is that this request is
        // no longer on the critical path; the user is already reading.
        requestHistoryFill(bsfchat::client::HistoryFillKind::Open,
                           bsfchat::client::kHistoryFirstPageLimit);
    }

    refreshUnreadState();
}

// Rebuild the active-room typing display string. We resolve user ids ->
// display names lazily here (instead of in each per-room update) because only
// the active room needs the rendered string; the sidebar just cares whether a
// set is non-empty.
void ServerConnection::refreshTypingDisplay()
{
    QString display;
    {
        const QStringList& typingIds = m_roomTyping.value(m_activeRoomId);
        QStringList names;
        for (const auto& uid : typingIds) {
            QString dn = m_memberListModel ? m_memberListModel->displayNameForUser(uid) : QString();
            if (dn.isEmpty()) {
                dn = uid;
                if (dn.startsWith('@')) {
                    int colon = dn.indexOf(':');
                    if (colon > 0) dn = dn.mid(1, colon - 1);
                }
            }
            names.append(dn);
        }
        if (names.size() == 1) {
            display = names[0] + " is typing...";
        } else if (names.size() == 2) {
            display = names[0] + " and " + names[1] + " are typing...";
        } else if (names.size() > 2) {
            display = "Several people are typing...";
        }
    }
    if (display != m_typingDisplay) {
        m_typingDisplay = display;
        m_typingUsers = m_roomTyping.value(m_activeRoomId);
        emit typingDisplayChanged();
    }
}

void ServerConnection::setTimelineAtBottom(bool atBottom)
{
    m_timelineAtBottom = atBottom;
}

void ServerConnection::setForegroundServer(bool foreground)
{
    m_foregroundServer = foreground;
}

bool ServerConnection::isViewingRoom(const QString& roomId) const
{
    if (roomId.isEmpty() || roomId != m_activeRoomId) return false;
    if (!m_foregroundServer || !m_timelineAtBottom) return false;
    // Application state, not window focus: a phone has no focused window,
    // but it does report ApplicationActive while it is in front. No GUI
    // application at all (unit tests) has nothing to be behind.
    if (!qobject_cast<QGuiApplication*>(QCoreApplication::instance())) return true;
    return QGuiApplication::applicationState() == Qt::ApplicationActive;
}

void ServerConnection::markRoomRead(const QString& roomId, qint64 tsMs)
{
    if (roomId.isEmpty()) return;
    if (m_settings && tsMs > 0) m_settings->setLastReadTs(roomId, tsMs);
    if (m_roomListModel) m_roomListModel->resetUnreadCount(roomId);

    // One POST per advance, not one per inbound message: this is called
    // from the view on every count change while the user sits at the
    // bottom of a busy channel. And not one per advance either while those
    // advances come in a burst — entering a room moves the marker several
    // times in the first second — so the POST itself is coalesced.
    if (tsMs > 0 && m_sentReadMarkerTs.value(roomId, 0) >= tsMs) return;
    if (tsMs > 0) m_sentReadMarkerTs.insert(roomId, tsMs);
    m_pendingReadMarkers.insert(roomId);
    if (!m_readMarkerTimer->isActive()) m_readMarkerTimer->start();

    refreshUnreadState();
}

void ServerConnection::markActiveRoomRead()
{
    // Whatever happens below, anything already queued goes now: this is the
    // app leaving the foreground, and a suspended process runs no timers.
    // Only the server on screen: every other connection's "active room" is
    // just the one it would reopen, and nobody is looking at it.
    if (m_activeRoomId.isEmpty() || !m_foregroundServer || !m_timelineAtBottom
        || !m_messageModel) {
        flushReadMarkers();
        return;
    }
    const qint64 ts = m_messageModel->newestServerTimestampMs();
    if (ts > 0) markRoomRead(m_activeRoomId, ts);
    flushReadMarkers();
}

void ServerConnection::flushReadMarkers()
{
    m_readMarkerTimer->stop();
    if (m_pendingReadMarkers.isEmpty()) return;
    const QSet<QString> rooms = std::exchange(m_pendingReadMarkers, {});
    for (const QString& roomId : rooms) {
        // Name the event the marker goes to. An empty body means "up to the
        // room's newest", which also covers whatever arrived after the user
        // last saw the room. Falls back to that when the event is not in the
        // held window (old servers ignore the name either way).
        const qint64 ts = m_sentReadMarkerTs.value(roomId, 0);
        QString eventId;
        if (ts > 0) {
            if (const auto* window = m_timelines.window(roomId)) {
                for (auto it = window->crbegin(); it != window->crend(); ++it) {
                    if (static_cast<qint64>(it->origin_server_ts) <= ts) {
                        eventId = QString::fromStdString(it->event_id);
                        break;
                    }
                }
            }
        }
        QPointer<ServerConnection> self(this);
        m_client->sendReadMarker(roomId, eventId,
            [self, roomId, ts](bool ok, bool transient) {
                if (!self) return;
                self->onReadMarkerResult(roomId, ts, ok, transient);
            });
    }
}

void ServerConnection::onReadMarkerResult(const QString& roomId, qint64 ts, bool ok,
                                          bool transient)
{
    if (ok) {
        m_readMarkerRetries.remove(roomId);
        return;
    }
    // The dedupe recorded this advance as sent before it went out. Forget
    // that, or every later markRoomRead for the same position is swallowed
    // and the marker never reaches the server.
    if (m_sentReadMarkerTs.value(roomId, 0) == ts) m_sentReadMarkerTs.remove(roomId);
    // Retry a network or server failure a few times; a refusal (403) will
    // not change by asking again.
    const int tries = m_readMarkerRetries.value(roomId, 0);
    if (!transient || tries >= kReadMarkerMaxRetries) {
        m_readMarkerRetries.remove(roomId);
        return;
    }
    m_readMarkerRetries.insert(roomId, tries + 1);
    if (ts > 0 && m_sentReadMarkerTs.value(roomId, 0) < ts) m_sentReadMarkerTs.insert(roomId, ts);
    m_pendingReadMarkers.insert(roomId);
    if (!m_readMarkerTimer->isActive()) m_readMarkerTimer->start();
}

void ServerConnection::resyncNow()
{
    if (m_syncLoop && m_syncLoop->isRunning()) m_syncLoop->refreshNow();
}

void ServerConnection::sendMessage(const QString& body)
{
    if (m_activeRoomId.isEmpty() || body.trimmed().isEmpty()) return;

    // Stop typing indicator when sending a message
    m_typingTimer->stop();
    m_typingStopTimer->stop();
    m_client->setTyping(m_activeRoomId, m_userId, false);

    // Local echo FIRST, then the request. The row has to exist before the
    // network is touched, because the whole point of it is that the user
    // sees their message the moment they send it rather than one PUT plus
    // one /sync round trip later. See MessageModel::DeliveryState.
    const QString localId = m_client->sendMessage(m_activeRoomId, body);
    m_messageModel->appendLocalEcho(localId, body, QString(), m_userId);
    addToOutbox(localId, body, {}, QStringLiteral("m.text"), {}, {});
}

void ServerConnection::sendEmote(const QString& body)
{
    if (m_activeRoomId.isEmpty() || body.trimmed().isEmpty()) return;
    m_typingTimer->stop();
    m_typingStopTimer->stop();
    m_client->setTyping(m_activeRoomId, m_userId, false);
    // Echoed like a plain send, so a failed /me keeps its text (Retry).
    const QString localId = m_client->sendEmote(m_activeRoomId, body);
    m_messageModel->appendLocalEcho(localId, body, QString(), m_userId, {}, {},
                                    QStringLiteral("m.emote"));
    addToOutbox(localId, body, {}, QStringLiteral("m.emote"), {}, {});
}

void ServerConnection::sendThreadReply(const QString& rootEventId, const QString& body,
                                       const QString& formattedBody,
                                       const QStringList& mentionedUserIds)
{
    if (m_activeRoomId.isEmpty() || rootEventId.isEmpty()
        || body.trimmed().isEmpty()) return;
    m_typingTimer->stop();
    m_typingStopTimer->stop();
    m_client->setTyping(m_activeRoomId, m_userId, false);
    const QString localId = m_client->sendThreadReply(m_activeRoomId, body, rootEventId,
                                                      formattedBody, mentionedUserIds);
    m_messageModel->appendLocalEcho(localId, body, formattedBody, m_userId, {}, rootEventId);
    addToOutbox(localId, body, formattedBody, QStringLiteral("m.text"), {}, rootEventId);
}

void ServerConnection::sendRichMessage(const QString& body,
                                        const QString& formattedBody,
                                        const QStringList& mentionedUserIds)
{
    if (m_activeRoomId.isEmpty() || body.trimmed().isEmpty()) return;
    m_typingTimer->stop();
    m_typingStopTimer->stop();
    m_client->setTyping(m_activeRoomId, m_userId, false);
    const QString localId =
        m_client->sendRichMessage(m_activeRoomId, body, formattedBody, mentionedUserIds);
    m_messageModel->appendLocalEcho(localId, body, formattedBody, m_userId);
    addToOutbox(localId, body, formattedBody, QStringLiteral("m.text"), {}, {});
}

void ServerConnection::editMessage(const QString& eventId, const QString& newBody,
                                    const QString& formattedBody,
                                    const QStringList& mentionedUserIds)
{
    if (m_activeRoomId.isEmpty() || eventId.isEmpty() || newBody.trimmed().isEmpty()) return;

    // Carry the ORIGINAL message's mention set forward, unioned with whatever
    // the composer tracked during this edit.
    //
    // Necessary because the server folds an edit's m.new_content in as the
    // event's content: a payload with no m.mentions makes the message's
    // highlight disappear for anyone who loads the room fresh afterwards, even
    // though the mention rows (and hence the badge) are untouched. The composer
    // only tracks mentions picked from autocomplete in THIS editing session, so
    // without this an ordinary typo fix would blank the highlight.
    //
    // Union rather than replace, because that is what the server will actually
    // honour: it refuses to narrow a mention set on edit (an absent block can't
    // be told apart from a deliberately-cleared one), so a client that dropped
    // entries would only ever be lying about the state the server holds.
    QStringList mentions = mentionedUserIds;
    if (m_messageModel) {
        for (const auto& uid : m_messageModel->mentionSetFor(eventId)) {
            if (!mentions.contains(uid)) mentions.append(uid);
        }
    }

    // The ORIGINAL's msgtype, so an /me edit stays m.emote — and nothing at
    // all for media, which an m.replace would replace with its file name.
    if (!canEditMessage(eventId)) return;
    const QString msgtype = m_messageModel->data(
        m_messageModel->index(m_messageModel->indexForEventId(eventId)),
        MessageModel::MsgtypeRole).toString();
    const QString localId = m_client->editMessage(m_activeRoomId, eventId, newBody,
                                                  formattedBody, mentions, msgtype);
    if (!localId.isEmpty())
        m_messageModel->applyLocalEdit(localId, eventId, newBody, formattedBody);
}

bool ServerConnection::canEditMessage(const QString& eventId) const
{
    if (!m_messageModel || eventId.isEmpty()) return false;
    const int row = m_messageModel->indexForEventId(eventId);
    if (row < 0) return false;
    const QModelIndex mi = m_messageModel->index(row);
    if (!m_messageModel->data(mi, MessageModel::IsOwnMessageRole).toBool()) return false;
    if (m_messageModel->data(mi, MessageModel::DeliveryStateRole).toInt()
        != MessageModel::DeliveryConfirmed) return false;
    return bsfchat::client::msgcontent::isEditableMsgtype(
        m_messageModel->data(mi, MessageModel::MsgtypeRole).toString());
}

QVariantMap ServerConnection::editLastMessageWithSed(const QString& text)
{
    namespace sed = bsfchat::client::sed;
    const sed::ParseResult parsed = sed::parse(text);
    if (parsed.status == sed::ParseStatus::NotSed) return {{QStringLiteral("isSed"), false}};
    auto fail = [](const QString& why) {
        return QVariantMap{{QStringLiteral("isSed"), true},
                           {QStringLiteral("ok"), false},
                           {QStringLiteral("error"), why}};
    };
    if (parsed.status == sed::ParseStatus::Invalid) return fail(parsed.error);
    if (m_activeRoomId.isEmpty() || !m_messageModel || m_userId.isEmpty())
        return fail(QStringLiteral("Open a channel first."));

    // The newest row of ours in the main timeline. Thread replies are skipped:
    // the composer that typed this is the channel's, not the thread's.
    int row = -1;
    for (int i = m_messageModel->rowCount() - 1; i >= 0; --i) {
        const QModelIndex mi = m_messageModel->index(i);
        if (!m_messageModel->data(mi, MessageModel::IsOwnMessageRole).toBool()) continue;
        const QString id = m_messageModel->data(mi, MessageModel::EventIdRole).toString();
        const QString root = m_messageModel->data(mi, MessageModel::ThreadRootIdRole).toString();
        if (!root.isEmpty() && root != id) continue;
        row = i;
        break;
    }
    if (row < 0) return fail(QStringLiteral("You have no recent message here to edit."));

    const QModelIndex mi = m_messageModel->index(row);
    if (m_messageModel->data(mi, MessageModel::DeliveryStateRole).toInt()
        != MessageModel::DeliveryConfirmed)
        return fail(QStringLiteral("Your last message hasn't been sent yet."));
    const QString msgtype = m_messageModel->data(mi, MessageModel::MsgtypeRole).toString();
    if (msgtype != QLatin1String("m.text"))
        return fail(QStringLiteral("Your last message isn't text, so it can't be edited that way."));

    const QString eventId = m_messageModel->data(mi, MessageModel::EventIdRole).toString();
    const QString body = m_messageModel->data(mi, MessageModel::BodyRole).toString();
    QString sedError;
    const auto edited = sed::apply(parsed.command, body, &sedError);
    if (!edited && !sedError.isEmpty()) return fail(sedError);
    if (!edited) return fail(QStringLiteral("Nothing in your last message matches that."));
    if (*edited == body) return fail(QStringLiteral("That wouldn't change your last message."));
    if (edited->trimmed().isEmpty())
        return fail(QStringLiteral("That would leave your last message empty."));

    // Plain body only: the original's HTML can't be rewritten with a regex
    // safely, and editMessage carries the mention set forward on its own.
    editMessage(eventId, *edited);
    return {{QStringLiteral("isSed"), true}, {QStringLiteral("ok"), true}};
}

void ServerConnection::replyToMessage(const QString& targetEventId, const QString& body,
                                       const QString& formattedBody,
                                       const QStringList& mentionedUserIds)
{
    if (m_activeRoomId.isEmpty() || targetEventId.isEmpty()
        || body.trimmed().isEmpty()) return;

    // Stop typing indicator like sendMessage() does.
    m_typingTimer->stop();
    m_typingStopTimer->stop();
    m_client->setTyping(m_activeRoomId, m_userId, false);

    const QString localId = m_client->replyToMessage(m_activeRoomId, body, targetEventId,
                                                     formattedBody, mentionedUserIds);
    m_messageModel->appendLocalEcho(localId, body, formattedBody, m_userId, targetEventId);
    addToOutbox(localId, body, formattedBody, QStringLiteral("m.text"), targetEventId, {});
}

void ServerConnection::addToOutbox(const QString& localId, const QString& body,
                                   const QString& formattedBody, const QString& msgtype,
                                   const QString& replyToEventId,
                                   const QString& threadRootId)
{
    if (localId.isEmpty()) return;
    OutboxEntry e;
    e.localId = localId;
    e.roomId = m_activeRoomId;
    e.body = body;
    e.formattedBody = formattedBody;
    e.msgtype = msgtype;
    e.replyToEventId = replyToEventId;
    e.threadRootId = threadRootId;
    m_outbox.append(std::move(e));
}

void ServerConnection::dropFromOutbox(const QString& localId, bool forgetContent)
{
    for (int i = 0; i < m_outbox.size(); ++i) {
        if (m_outbox[i].localId != localId) continue;
        m_outbox.removeAt(i);
        break;
    }
    if (forgetContent) m_client->forgetMessage(localId);
}

void ServerConnection::restoreOutbox(const QString& roomId)
{
    for (const auto& e : std::as_const(m_outbox)) {
        if (e.roomId != roomId) continue;
        m_messageModel->appendLocalEcho(e.localId, e.body, e.formattedBody, m_userId,
                                        e.replyToEventId, e.threadRootId, e.msgtype);
        if (e.failed) m_messageModel->failLocalEcho(e.localId, e.failureReason);
    }
}

QString ServerConnection::composerHtml(const QString& text) const
{
    const QString html = MarkdownParser::toHtml(text);
    return html == MarkdownParser::plainToHtml(text) ? QString() : html;
}

void ServerConnection::retryLocalEcho(const QString& localId)
{
    if (!m_messageModel || m_activeRoomId.isEmpty()) return;
    // The content as first sent, under the same transaction id. The row moves
    // to the end as Sending and the outbox entry is live again.
    if (m_messageModel->requeueLocalEcho(localId)) {
        for (auto& e : m_outbox) {
            if (e.localId != localId) continue;
            e.failed = false;
            e.failureReason.clear();
            break;
        }
        if (m_client->resendMessage(localId)) return;
        // The client no longer holds it (it cannot normally happen): fall back
        // to rebuilding the send from the row, below.
    }
    const QVariantMap p = m_messageModel->localEchoPayload(localId);
    if (p.isEmpty()) return;
    const QString body = p.value(QStringLiteral("body")).toString();
    const QString msgtype = p.value(QStringLiteral("msgtype")).toString();
    const QString replyTo = p.value(QStringLiteral("replyToEventId")).toString();
    const QString root = p.value(QStringLiteral("threadRootId")).toString();
    // The row's formatted body is display markup, not what was sent; re-send
    // the plain body and let the receivers render it, as for a plain send.
    m_messageModel->discardLocalEcho(localId);
    dropFromOutbox(localId, true);
    if (msgtype == QLatin1String("m.emote")) sendEmote(body);
    else if (!root.isEmpty()) sendThreadReply(root, body);
    else if (!replyTo.isEmpty()) replyToMessage(replyTo, body);
    else sendMessage(body);
}

void ServerConnection::forwardMessage(const QString& sourceEventId, const QString& destRoomId)
{
    if (sourceEventId.isEmpty() || destRoomId.isEmpty()) return;

    // Resolve the source message from the active room's MessageModel.
    // If the caller is forwarding a message from another server, we'd
    // need to hop through ServerManager; MVP is current-server only, so
    // we assume the source is in m_messageModel.
    int idx = m_messageModel->indexForEventId(sourceEventId);
    if (idx < 0) return;

    QModelIndex mi = m_messageModel->index(idx);
    QString body = m_messageModel->data(mi, MessageModel::BodyRole).toString();
    QString sender = m_messageModel->data(mi, MessageModel::SenderDisplayNameRole).toString();
    const QString formatted =
        m_messageModel->data(mi, MessageModel::RawFormattedBodyRole).toString();
    // "#general" for a channel; a DM is named after the person, no "#".
    QString sourceLabel = m_roomListModel->roomDisplayName(m_activeRoomId);
    if (!isDirectRoom(m_activeRoomId)) sourceLabel.prepend(QLatin1Char('#'));

    // Pass the source location so the header links back to the original.
    const QString localId = m_client->forwardMessage(destRoomId, body, sourceLabel, sender,
                                                     m_serverUrl, m_activeRoomId,
                                                     sourceEventId, formatted);
    if (!localId.isEmpty()) {
        QString dest = m_roomListModel->roomDisplayName(destRoomId);
        if (!isDirectRoom(destRoomId)) dest.prepend(QLatin1Char('#'));
        m_pendingForwards.insert(localId, dest);
    }
}

void ServerConnection::toggleReaction(const QString& targetEventId, const QString& emoji)
{
    if (m_activeRoomId.isEmpty() || targetEventId.isEmpty() || emoji.isEmpty()) return;
    // If we already have a reaction of this emoji, redact it; otherwise add.
    QString existing = m_messageModel->ownReactionEventId(targetEventId, emoji, m_userId);
    if (!existing.isEmpty()) {
        m_client->redactReaction(m_activeRoomId, existing);
    } else {
        m_client->sendReaction(m_activeRoomId, targetEventId, emoji);
    }
}

void ServerConnection::addReaction(const QString& targetEventId, const QString& emoji)
{
    if (m_activeRoomId.isEmpty() || targetEventId.isEmpty() || emoji.isEmpty()) return;
    if (!m_messageModel->ownReactionEventId(targetEventId, emoji, m_userId).isEmpty()) return;
    m_client->sendReaction(m_activeRoomId, targetEventId, emoji);
}

void ServerConnection::loadOlderMessages(int limit)
{
    // The model refuses at the start of history and while a fill is running
    // (the de-dupe for rapid scroll-to-top triggers).
    requestHistoryFill(bsfchat::client::HistoryFillKind::Gesture, limit);
}

void ServerConnection::fillHistoryForViewport()
{
    // Refused by the model once this visit's automatic budget is spent, at
    // the start of history, or while a fill is running — the three things
    // that stop MessageView's "not scrollable yet" check from looping.
    requestHistoryFill(bsfchat::client::HistoryFillKind::Viewport,
                       bsfchat::client::kHistoryFollowPageLimit);
}

void ServerConnection::requestHistoryFill(bsfchat::client::HistoryFillKind kind,
                                          int firstPageLimit)
{
    if (m_activeRoomId.isEmpty()) return;
    const auto request = m_messageModel->beginHistoryFill(kind, firstPageLimit);
    if (!request) return;
    m_historyPageTimer.restart();
    m_client->getRoomMessages(m_activeRoomId, request->from, QStringLiteral("b"),
                              request->limit);
}

void ServerConnection::activateRoomByName(const QString& name)
{
    if (!m_roomListModel) return;
    const QString roomId = m_roomListModel->roomIdForName(name);
    if (roomId.isEmpty()) return;
    setActiveRoom(roomId);
}

QString ServerConnection::messageLink(const QString& eventId) const
{
    if (eventId.isEmpty() || m_activeRoomId.isEmpty()) return {};
    // Percent-encode each segment individually. QUrl::toPercentEncoding by
    // default leaves '/' alone, which would collide with our path separator;
    // pass it as an "exclude" byte to force encoding.
    const QByteArray enc = QUrl::toPercentEncoding(m_serverUrl, "", "/");
    const QByteArray roomEnc = QUrl::toPercentEncoding(m_activeRoomId);
    const QByteArray eventEnc = QUrl::toPercentEncoding(eventId);
    return QStringLiteral("bsfchat://message/%1/%2/%3")
        .arg(QString::fromUtf8(enc), QString::fromUtf8(roomEnc),
             QString::fromUtf8(eventEnc));
}

QString ServerConnection::sendMediaMessage(const QString& fileUrl, const QString& displayNameHint)
{
    if (m_activeRoomId.isEmpty()) {
        // Raw on purpose — see emitMediaSendFailed. This fires before any
        // request goes out, so it is never a 401 wearing a local error's
        // clothes, and "your session has expired" would be a wrong answer to
        // "which room were you going to put this in?".
        //
        // Deferred, though, like the other pre-flight check below: see
        // emitPreflightMediaFailure.
        emitPreflightMediaFailure(QStringLiteral("No active room"));
        return {};
    }

    // Convert QML URL to something QFile can open. On desktop this is
    // the local POSIX path (file:///… → /…). On Android the SAF file
    // picker returns content:// URIs; Qt's AndroidContentFileEngine
    // lets QFile open those directly as long as we pass the URL
    // through verbatim rather than strip the scheme.
    QUrl url(fileUrl);
    QString openPath;
    QString displayName;
    if (url.isLocalFile()) {
        openPath = url.toLocalFile();
        displayName = QFileInfo(openPath).fileName();
    } else if (url.scheme() == "content" || url.scheme() == "android.resource") {
        // Keep full URI — QFile routes content:// through the
        // AndroidContentFileEngine. QFileInfo on a content URI can't
        // extract a useful filename, so fall back to the query's
        // display-name hints or the URI tail.
        openPath = fileUrl;
        displayName = url.fileName();
        if (displayName.isEmpty())
            displayName = url.path().section('/', -1);
        if (displayName.isEmpty())
            displayName = QStringLiteral("attachment");
    } else {
        openPath = fileUrl;
        displayName = QFileInfo(fileUrl).fileName();
    }
    // A name the caller already knows beats one guessed from the URL — a
    // content:// URI's tail is an opaque id like "image:1000012345".
    if (!displayNameHint.trimmed().isEmpty())
        displayName = QFileInfo(displayNameHint.trimmed()).fileName();

    auto* file = new QFile(openPath);
    if (!file->open(QIODevice::ReadOnly)) {
        // User-facing toast: strip the raw URI so we don't bleed
        // /data/… or content://com.android.providers… into the UI.
        QString friendly = displayName.isEmpty() ? "file" : displayName;
        // Also raw, and for the same reason: a file we cannot open is a local
        // fact that stays true after the user signs back in. Also deferred,
        // for emitPreflightMediaFailure's reason.
        emitPreflightMediaFailure(QStringLiteral("Couldn't read the selected ")
                                  + friendly + QStringLiteral(" — ")
                                  + file->errorString());
        delete file;
        return {};
    }

    // Size cap before anything is read (M-4): the server's m.upload.size
    // when it serves /media/v3/config, else its default. The server still
    // enforces its configured one and answers 413 above it.
    const qint64 maxBytes = m_maxUploadBytes;
    const auto tooLarge = [&]() {
        emitPreflightMediaFailure(QStringLiteral("%1 is too large to upload (the limit is %2 MB).")
                                      .arg(displayName.isEmpty() ? QStringLiteral("That file")
                                                                 : displayName)
                                      .arg(maxBytes / (1024 * 1024)));
    };

    // Streamed when the device knows its size, which local files and
    // content:// URIs normally do; otherwise read, but never past the cap.
    QByteArray fileData;
    qint64 fileSize = file->isSequential() ? 0 : file->size();
    const bool stream = fileSize > 0;
    if (stream) {
        if (fileSize > maxBytes) {
            tooLarge();
            delete file;
            return {};
        }
    } else {
        fileData = file->read(maxBytes + 1);
        if (fileData.size() > maxBytes) {
            tooLarge();
            delete file;
            return {};
        }
        fileSize = fileData.size();
    }

    QString fileName = displayName;

    // Determine MIME type. For content:// URIs we can't sniff from
    // the path — sniff the content (peeked, so a streamed device is not
    // consumed).
    QMimeDatabase mimeDb;
    QString mimeType;
    if (url.isLocalFile()) {
        mimeType = mimeDb.mimeTypeForFile(openPath).name();
    }
    if (mimeType.isEmpty() || mimeType == "application/octet-stream") {
        mimeType = stream ? mimeDb.mimeTypeForData(file).name()
                          : mimeDb.mimeTypeForData(fileData).name();
    }
    if (!stream) {
        file->close();
        delete file;
        file = nullptr;
    }

    // Determine msgtype based on MIME
    QString msgtype = "m.file";
    if (mimeType.startsWith("image/")) {
        msgtype = "m.image";
    } else if (mimeType.startsWith("audio/")) {
        msgtype = "m.audio";
    } else if (mimeType.startsWith("video/")) {
        msgtype = "m.video";
    }

    // Capture state for the lambda chain
    QString roomId = m_activeRoomId;

    // Upload then send. The token is what keeps this attachment's reply
    // apart from a concurrent avatar upload's — see net/TokenedReply.h for
    // what went wrong without it.
    const QString uploadId = bsfchat::net::newRequestToken();
    bsfchat::net::awaitTokenedReply(
        m_client, this, uploadId,
        &MatrixClient::mediaUploaded, &MatrixClient::mediaUploadError,
        [this, roomId, fileName, fileSize, mimeType, msgtype](const QString& contentUri) {
            // Build the message event content
            nlohmann::json content;
            content["msgtype"] = msgtype.toStdString();
            content["body"] = fileName.toStdString();
            content["url"] = contentUri.toStdString();
            content["info"] = {
                {"mimetype", mimeType.toStdString()},
                {"size", fileSize}
            };

            // Completed only when the server has the event. The composer's
            // in-flight count hangs on exactly one of mediaSendCompleted or
            // mediaSendFailed, so a refused event must come back as the failure;
            // a silent refusal used to leave the attachment looking sent.
            m_client->sendRoomEventChecked(
                roomId, QStringLiteral("m.room.message"), content,
                [this](const QString&) { emit mediaSendCompleted(); },
                [this](const QString& why) { emitMediaSendFailed(why); });
        },
        [this](const QString& error) {
            emitMediaSendFailed(error);
        });

    if (file)
        m_client->uploadMedia(uploadId, file, mimeType, fileName);  // takes ownership
    else
        m_client->uploadMedia(uploadId, fileData, mimeType, fileName);
    return uploadId;
}

void ServerConnection::cancelMediaUpload(const QString& uploadId)
{
    if (!uploadId.isEmpty()) m_client->cancelMediaUpload(uploadId);
}

void ServerConnection::sendSharedMediaMessage(const QString& uri, const QString& displayName)
{
    // Belt and braces for M-4: UrlHandler already refused everything but
    // another app's content:// URI, and the user has confirmed. A share must
    // never reach the file:// branch of sendMediaMessage, which would read a
    // path with OUR permissions.
    if (QUrl(uri).scheme().compare(QLatin1String("content"), Qt::CaseInsensitive) != 0) {
        qWarning() << "[share] refused a non-content:// shared upload";
        emitPreflightMediaFailure(QStringLiteral("That shared file can't be uploaded."));
        return;
    }
    sendMediaMessage(uri, displayName);
}

void ServerConnection::createRoom(const QString& name, const QString& topic)
{
    // Nothing waits on the reply here, but the signal now carries a token.
    m_client->createRoom(bsfchat::net::newRequestToken(), name, topic);
}

void ServerConnection::joinRoom(const QString& roomIdOrAlias)
{
    m_client->joinRoom(roomIdOrAlias);
}

void ServerConnection::leaveRoom(const QString& roomId)
{
    if (roomId.isEmpty()) return;
    m_client->leaveRoom(roomId);
}

void ServerConnection::acceptInvite(const QString& roomId)
{
    if (roomId.isEmpty() || !m_pendingInviteIds.contains(roomId)) return;
    if (m_inviteAnswersInFlight.contains(roomId)) return;
    // A DM invite is classified before the room arrives, so it lands in the
    // @ view and never flashes up among the channels.
    for (const auto& inv : m_pendingInvites) {
        if (inv.roomId == roomId && inv.isDirect) recordDirectRoom(roomId, inv.inviterId);
    }
    m_inviteAnswersInFlight.insert(roomId);
    emit pendingInvitesChanged();
    m_client->joinRoom(roomId);
}

void ServerConnection::declineInvite(const QString& roomId)
{
    if (roomId.isEmpty() || !m_pendingInviteIds.contains(roomId)) return;
    if (m_inviteAnswersInFlight.contains(roomId)) return;
    m_inviteAnswersInFlight.insert(roomId);
    emit pendingInvitesChanged();
    m_client->leaveRoom(roomId);
}

void ServerConnection::showChannelInsteadOfDirectRoom()
{
    if (m_activeRoomId.isEmpty() || !isDirectRoom(m_activeRoomId)) return;
    clearActiveRoomView();
    restoreLastTextRoom();
}

int ServerConnection::directInviteCount() const
{
    int n = 0;
    for (const auto& inv : m_pendingInvites)
        if (inv.isDirect && !m_inviteAnswersInFlight.contains(inv.roomId)) ++n;
    return n;
}

QVariantList ServerConnection::pendingInvites() const
{
    QVariantList out;
    for (const auto& inv : m_pendingInvites) {
        if (m_inviteAnswersInFlight.contains(inv.roomId)) continue;
        QVariantMap m;
        m[QStringLiteral("roomId")] = inv.roomId;
        m[QStringLiteral("roomName")] = inv.roomName;
        m[QStringLiteral("roomType")] = inv.roomType;
        m[QStringLiteral("inviterId")] = inv.inviterId;
        m[QStringLiteral("inviterName")] = inv.inviterName.isEmpty()
            ? m_userDisplayNames.value(inv.inviterId, inv.inviterId)
            : inv.inviterName;
        m[QStringLiteral("isDirect")] = inv.isDirect;
        out.append(m);
    }
    return out;
}

void ServerConnection::deleteChannel(const QString& roomId)
{
    // Optimistically clear the UI state for this room so the sidebar pops it
    // immediately; server-side filtering on the next sync will keep it gone.
    // Without clearing the per-room models the main pane kept rendering the
    // last message list from the deleted room which made the UI look frozen
    // until the long-poll sync came back.
    dropRoomsGoneForMe({roomId}, RoomGoneCause::OwnAction);
    m_client->deleteRoom(roomId);
}

void ServerConnection::refreshUnreadState()
{
    if (!m_roomListModel) return;
    // Muted channels neither light the rail nor count; mentions do (a
    // mention outranks a mute). DMs are counted apart, for the @ chip.
    const QSet<QString> muted = m_settings ? m_settings->mutedRooms() : QSet<QString>();
    const int unread = m_roomListModel->totalUnreadCount(muted);
    const int mentions = m_roomListModel->totalMentionCount();
    const int direct = m_roomListModel->totalDirectUnreadCount(muted);
    const bool has = unread > 0 || mentions > 0;
    if (unread == m_unreadCount && mentions == m_mentionCount
        && direct == m_directUnreadCount && has == m_hasUnread)
        return;
    m_unreadCount = unread;
    m_mentionCount = mentions;
    m_directUnreadCount = direct;
    m_hasUnread = has;
    emit hasUnreadChanged();
}

void ServerConnection::resetUnreadForRoom(const QString& roomId)
{
    m_roomListModel->resetUnreadCount(roomId);
    refreshUnreadState();
}

voice::MicPermission ServerConnection::microphonePermission() const
{
#if QT_CONFIG(permissions)
    switch (qApp->checkPermission(QMicrophonePermission{})) {
    case Qt::PermissionStatus::Undetermined: return voice::MicPermission::Undetermined;
    case Qt::PermissionStatus::Denied:       return voice::MicPermission::Denied;
    case Qt::PermissionStatus::Granted:      return voice::MicPermission::Granted;
    }
    return voice::MicPermission::Unsupported;
#else
    return voice::MicPermission::Unsupported;
#endif
}

bool ServerConnection::microphonePermissionAllowsJoin()
{
    const auto action = voice::micPermissionAction(microphonePermission());
    switch (action) {
    case voice::MicPermissionAction::Refuse:
        // V-H4, second half. This used to be a warning and a join: the
        // user landed in the channel with a microphone that records
        // silence, their member row was kept alive by the poll, and
        // nothing told them why nobody could hear them. The OS will not
        // prompt again once it has said no, so there is nothing to wait
        // for — refuse it here, the same way a missing audio device is
        // refused, and point at the switch that fixes it.
        qWarning("[voice] microphone permission is denied — refusing the join");
        setVoiceError(voice::refusalMessage(voice::StartRefusal::MicrophoneDenied));
        return false;
    case voice::MicPermissionAction::RequestThenProceed:
#if QT_CONFIG(permissions)
        // Asynchronous by construction — the prompt is modal to the OS,
        // not to us. The join continues; if the user denies it,
        // AudioEngine::start fails and VoiceSession unwinds the join.
        qApp->requestPermission(QMicrophonePermission{}, this,
            [this](const QPermission& granted) {
                if (granted.status() == Qt::PermissionStatus::Granted) return;
                qWarning("[voice] microphone permission denied at the prompt");
                setVoiceError(voice::refusalMessage(
                    voice::StartRefusal::MicrophoneDenied));
            });
#endif
        return true;
    case voice::MicPermissionAction::Proceed:
        break;
    }
    return true;
}

void ServerConnection::joinVoiceChannel(const QString& roomId)
{
    // V-L4: the mesh/SFU refusal rule existed, was tested, and was never
    // called from here — so a mesh client would happily join a channel
    // full of SFU participants and simply be deaf to them, with nothing
    // erroring. `clientSupportsLiveKit` is false because there is no
    // client LiveKit transport yet (BSFCHAT_HAVE_LIVEKIT only vendors the
    // SDK); when one lands, flip it there and this stays correct.
    voice::TransportInputs transportInputs;
#ifdef BSFCHAT_CLIENT_HAS_LIVEKIT_TRANSPORT
    transportInputs.clientSupportsLiveKit = true;
#else
    transportInputs.clientSupportsLiveKit = false;
#endif
    // No token probe on this path yet: without a client transport the
    // answer cannot change the outcome for us, only the wording of a
    // refusal.
    transportInputs.serverOfferedLiveKitToken = false;
    transportInputs.localUserId = m_userId;
    // The best roster we have for a channel we are not in yet: the
    // sidebar's, folded from m.call.member room state. Rows carry no
    // `transport` field today (the server does not write one yet), which
    // classifyRoster treats as mesh — the correct answer for every client
    // that currently exists, and the reason this call changes no
    // behaviour until both halves land.
    if (m_roomListModel) {
        QJsonArray rows;
        for (const auto& p : m_roomListModel->voiceMembers(roomId)) {
            QJsonObject row;
            row["user_id"] = p.userId;
            row["active"] = true;
            rows.append(row);
        }
        transportInputs.voiceMembers = rows;
    }
    const auto decision = voice::chooseTransport(transportInputs);
    if (decision.refused()) {
        setVoiceError(decision.refusalReason);
        return;
    }

    // A denied microphone is a refusal, not a warning (V-H4): joining
    // with one produces a member nobody can hear and who is told
    // nothing. setVoiceError has already said where the switch is.
    if (!microphonePermissionAllowsJoin()) return;

    // Refreshed here rather than once at construction: m_userId is filled
    // in by whichever of the four login paths ran (password, register,
    // OIDC, restored credentials) long after the session object exists,
    // and a stale one would make the session mistake a peer's signalling
    // for its own echo.
    m_voiceSession->setLocalUserId(m_userId);

    // One call at a time across every server (V2-4).
    emit aboutToJoinVoice();

    // Acknowledge the click now: the server round trip, the TURN fetch and
    // opening the audio devices can together take a couple of seconds.
    setVoiceConnecting(roomId);
    // Everything about ordering (leave-before-join on a switch, a join
    // queued behind an in-flight leave) lives in the session.
    m_voiceSession->requestJoin(roomId);

    // Clicking a voice channel always flips the main area to the
    // VoiceRoom view — even if the join request is still in flight.
    if (!m_viewingVoiceRoom) {
        m_viewingVoiceRoom = true;
        emit viewingVoiceRoomChanged();
    }
}

void ServerConnection::setVoiceReconnecting(bool on)
{
    if (m_voiceReconnecting == on) return;
    m_voiceReconnecting = on;
    // Until a dedicated indicator exists everywhere, the existing
    // "Connecting…" affordance carries it: same room, same meaning to the
    // user — audio is not flowing yet.
    if (on && !m_activeVoiceRoomId.isEmpty()) setVoiceConnecting(m_activeVoiceRoomId);
    else if (!on && m_voiceConnectingRoomId == m_activeVoiceRoomId)
        setVoiceConnecting(QString());
    emit voiceReconnectingChanged();
}

void ServerConnection::setVoiceConnecting(const QString& roomId)
{
    if (m_voiceConnectingRoomId == roomId) return;
    m_voiceConnectingRoomId = roomId;
    emit voiceConnectingChanged();
}

void ServerConnection::showVoiceRoom()
{
    // No-op if the user isn't actually in a voice call — there's nothing
    // to render. Caller should gate this on inVoiceChannel too, but
    // guarding here makes the method safe from any context.
    if (m_activeVoiceRoomId.isEmpty()) return;
    if (m_viewingVoiceRoom) return;
    m_viewingVoiceRoom = true;
    emit viewingVoiceRoomChanged();
}

void ServerConnection::showTextView()
{
    if (!m_viewingVoiceRoom) return;
    m_viewingVoiceRoom = false;
    emit viewingVoiceRoomChanged();
}

QString ServerConnection::displayNameForSender(const QString& userId) const
{
    auto it = m_userDisplayNames.find(userId);
    if (it != m_userDisplayNames.end() && !it->isEmpty()) return *it;
    // Fall back to the localpart rather than showing a raw mxid — the same
    // rule displayName() applies to our own account.
    return localpartOf(userId);
}

void ServerConnection::searchMessages(const QString& searchTerm, int limit,
                                       const QString& nextBatch)
{
    // `from:` tokens become the server's filter.senders when they name a
    // user we can resolve; a name we can't resolve filters the hits here
    // by display name instead. They used to be searched as words.
    const auto q = bsfchat::client::parseSearchQuery(searchTerm.trimmed());
    const QString term = q.term;
    QStringList senders;
    QStringList unresolved;
    for (const QString& who : q.fromTokens) {
        if (who.startsWith(QLatin1Char('@')) && who.contains(QLatin1Char(':'))) {
            senders.append(who);
            continue;
        }
        const QString bare = who.startsWith(QLatin1Char('@')) ? who.mid(1) : who;
        QString match;
        for (const QVariant& v : searchKnownUsers(bare, 20)) {
            const QVariantMap u = v.toMap();
            const QString uid = u.value(QStringLiteral("userId")).toString();
            const QString dn = u.value(QStringLiteral("displayName")).toString();
            const QString local = uid.mid(1).section(QLatin1Char(':'), 0, 0);
            if (dn.compare(bare, Qt::CaseInsensitive) == 0
                || local.compare(bare, Qt::CaseInsensitive) == 0) {
                match = uid;
                break;
            }
        }
        if (!match.isEmpty()) senders.append(match);
        else unresolved.append(bare);
    }
    // Record the term BEFORE issuing, so the result handler can recognise its
    // own reply and discard anything belonging to an abandoned query.
    m_searchTerm = term;
    m_searchSenderNames = unresolved;
    if (term.isEmpty()) {
        // Clearing the box (or only a from:) is not a query — reset to empty
        // rather than asking the server about "".
        emit searchResultsReady({}, 0, {}, QString(), false);
        return;
    }
    m_client->searchMessages(term, limit, nextBatch, senders);
}

void ServerConnection::jumpToRoomEvent(const QString& roomId, const QString& eventId)
{
    if (eventId.isEmpty()) return;
    // Deferred exactly as the message-link path in ServerManager does it: the
    // room switch clears and repopulates the MessageModel, and MessageView has
    // to have processed those signals before the scroll request means anything.
    //
    // Called for the room already active too: setActiveRoom is a no-op for
    // the room itself then, but it is what leaves the voice room's view, and
    // a jump made from there (search, a link) otherwise scrolled a timeline
    // nobody could see.
    if (!roomId.isEmpty()) setActiveRoom(roomId);
    QMetaObject::invokeMethod(this, [this, eventId]() {
        emit scrollToEventRequested(eventId);
    }, Qt::QueuedConnection);
}

void ServerConnection::setRoomNotifyLevel(const QString& roomId, const QString& level)
{
    if (roomId.isEmpty()) return;
    if (level != QStringLiteral("all") && level != QStringLiteral("mentions")
        && level != QStringLiteral("none")) {
        return;
    }
    // Write locally first so the menu checkmark flips immediately;
    // NotificationManager reads the local copy synchronously on every inbound
    // message and can't wait for a round trip. Remember the previous value so a
    // rejected PUT can be rolled back rather than leaving the two disagreeing.
    // Note we PUT even when the local value already matches: "already correct
    // locally" says nothing about the server having it, and this setting was
    // local-only until now, so every existing user's first interaction is
    // exactly that case.
    QString previous = level;
    if (m_settings) {
        previous = m_settings->roomNotificationChoice(roomId);
        m_settings->setRoomNotificationMode(roomId, level);
    }
    m_pendingNotifyLevelRollback.insert(roomId, previous);
    emit notifyLevelChanged(roomId, level);
    m_client->setRoomNotifyLevel(roomId, level);
}

void ServerConnection::refreshRoomNotifyLevel(const QString& roomId)
{
    if (roomId.isEmpty()) return;
    m_client->getRoomNotifyLevel(roomId);
}

QJsonArray ServerConnection::voiceMembers() const
{
    return buildVoiceMembers();
}

// U-M9: the 5 s roster poll re-emitted voiceMembersChanged unconditionally,
// which rebuilt every voice tile mid-call. Compare the snapshot we are about
// to publish against the last one we published and stay quiet when they are
// equal. `force` is for the join/leave transitions, where the UI has to be
// told even if the roster happens to look the same as the previous room's.
void ServerConnection::emitVoiceMembersIfChanged(bool force)
{
    QJsonArray next = buildVoiceMembers();
    if (!force && next == m_lastEmittedVoiceMembers) return;
    m_lastEmittedVoiceMembers = next;
    emit voiceMembersChanged();
}

QJsonArray ServerConnection::buildVoiceMembers() const
{
    // Resolve @localpart:host → displayname for rendering. Falls back to
    // localpart if we don't have a cached name yet.
    auto displayFor = [this](const QString& uid) -> QString {
        auto it = m_userDisplayNames.find(uid);
        if (it != m_userDisplayNames.end() && !it->isEmpty()) return *it;
        if (uid.startsWith('@')) {
            int colon = uid.indexOf(':');
            if (colon > 1) return uid.mid(1, colon - 1);
        }
        return uid;
    };

    // Camel-cased media-flag role keys for QML (raw snake_case keys
    // from the server stay on the row too). Announced flags let the
    // member list / tiles mark who's sharing without waiting for
    // frame data.
    auto stampMediaFlags = [](QJsonObject& obj) {
        obj["screenSharing"] = obj.value("screen_sharing").toBool();
        obj["cameraOn"] = obj.value("camera_on").toBool();
    };

    auto augment = [&](const QJsonArray& src) {
        QJsonArray out;
        for (const auto& v : src) {
            auto obj = v.toObject();
            QString uid = obj.value("user_id").toString();
            obj["displayName"] = displayFor(uid);
            stampMediaFlags(obj);
            out.append(obj);
        }
        return out;
    };

#ifdef BSFCHAT_VOICE_ENABLED
    if (m_voiceEngine) {
        auto states = m_voiceEngine->peerStates();
        // "direct" / "relayed", from the SELECTED candidate pair. Absent while
        // ICE is still choosing, and left absent here rather than defaulted:
        // the overlay renders nothing for a route it does not know, which is
        // the only honest thing to show for the seconds a relayed connection
        // spends allocating on the TURN server. See voice/IpPrivacy.h.
        auto paths = m_voiceEngine->peerPaths();
        QJsonArray out;
        for (const auto& v : m_voiceMembers) {
            auto obj = v.toObject();
            QString uid = obj.value("user_id").toString();
            obj["displayName"] = displayFor(uid);
            stampMediaFlags(obj);
            if (uid == m_userId) {
                obj["peerState"] = QStringLiteral("connected");
                obj["connectionPath"] = QString();
            } else {
                obj["peerState"] = states.value(uid, QStringLiteral("new"));
                obj["connectionPath"] = paths.value(uid, QString());
            }
            out.append(obj);
        }
        return out;
    }
#endif
    return augment(m_voiceMembers);
}

QVariantMap ServerConnection::videoReceiveStats(const QString& userId,
                                                int streamId) const
{
#ifdef BSFCHAT_VOICE_ENABLED
    if (m_voiceEngine)
        return m_voiceEngine->videoReceiveStats(userId, streamId);
#else
    Q_UNUSED(userId);
    Q_UNUSED(streamId);
#endif
    return {};
}

void ServerConnection::leaveVoiceChannel()
{
    if (!m_voiceSession) return;
    // Idle is "nothing to leave" only when no join is queued either (the
    // gap in a channel switch is Idle with the next join still pending).
    if (m_voiceSession->state() == VoiceSession::State::Idle
        && m_voiceSession->headingTo().isEmpty())
        return;
    // Once the user leaves voice the VoiceRoom view has nothing to
    // show — flip back to text so they land on the active channel.
    if (m_viewingVoiceRoom) {
        m_viewingVoiceRoom = false;
        emit viewingVoiceRoomChanged();
    }
    // Local teardown still precedes the wire — the session does it when
    // it ISSUES the leave, so a lost reply cannot leave the mic live.
    m_voiceSession->requestLeave();
}

bool ServerConnection::isLeavingVoice() const
{
    return m_voiceSession && m_voiceSession->state() != VoiceSession::State::Idle;
}

void ServerConnection::applyCallMemberEvent(const QString& roomId,
                                            const bsfchat::RoomEvent& event)
{
    if (!event.state_key.has_value()) return;

    bsfchat::client::VoiceParticipant p;
    p.userId = QString::fromStdString(*event.state_key);
    p.muted = js::boolean(event.content.data, "muted", false);
    p.deafened = js::boolean(event.content.data, "deafened", false);
    p.cameraOn = js::boolean(event.content.data, "camera_on", false);
    p.screenSharing = js::boolean(event.content.data, "screen_sharing", false);
    p.joinedAt = static_cast<qint64>(js::integer(event.content.data, "joined_at"));
    const bool active = js::boolean(event.content.data, "active", false);

    // A room only carries m.call.member if it is a voice channel, and the
    // m.room.voice marker may sit later in the same state batch — mark it now
    // so the sidebar can render the roster on the first pass rather than the
    // second.
    if (active) m_roomListModel->updateVoiceState(roomId, true);

    if (!m_roomListModel->applyCallMember(roomId, p, active)) return;

    // Our OWN row is authoritative about whether we are still in the call
    // (V-H2). The ghost reaper after a sleep, a moderator, or the V-H1
    // join/leave race can all set it inactive; the old client ignored that
    // entirely and kept the engine, the mic and the poll running forever.
    if (p.userId == m_userId && m_voiceSession) {
        // The server names the session each retraction refers to, so a
        // join over an active row (which emits active=false for the OLD
        // membership, then active=true) cannot be mistaken for our
        // current one being reaped.
        const std::string sid = js::str(event.content.data, "session_id");
        const std::string dev = js::str(event.content.data, "device_id");
        m_voiceSession->onSelfMembership(roomId, active,
                                         QString::fromStdString(sid),
                                         QString::fromStdString(dev));
    }

    // Only the room we're actually in needs the HTTP round trip: its reply
    // drives mesh peer reconciliation and doubles as our liveness heartbeat.
    // Every other channel's occupancy is fully described by the state event we
    // just folded in, so it costs nothing to display.
    if (roomId == m_activeVoiceRoomId) {
        // Feed the sync-side roster to the engine's invite gate (V-8) right
        // away instead of one /voice/members round trip later, so a member
        // who just left can no longer be answered and one who just joined is.
#ifdef BSFCHAT_VOICE_ENABLED
        if (m_voiceEngine) {
            QStringList ids;
            for (const auto& member : m_roomListModel->voiceMembers(roomId))
                ids << member.userId;
            m_voiceEngine->setVoiceRoster(ids);
        }
#endif
        // Newer than any poll already on the wire: a reply to one of those
        // must not undo what this event just told us (a stale poll used to
        // drop a peer who had just joined).
        ++m_voiceRosterEpoch;
        m_client->getVoiceMembers(roomId, m_voiceRosterEpoch);
    }
}

void ServerConnection::restoreLastTextRoom()
{
    if (!m_activeRoomId.isEmpty()) { m_pendingRoomRestore = false; return; }
    if (!m_roomListModel) return;

    const QString remembered = m_settings
        ? m_settings->lastTextRoomFor(m_serverUrl) : QString();
    const auto choice = m_roomListModel->restoreChoice(remembered,
                                                       m_firstSyncProcessed);
    using Outcome = bsfchat::client::ChannelRestoreChoice::Outcome;
    if (choice.outcome == Outcome::Wait) {
        m_pendingRoomRestore = true;
        return;
    }
    m_pendingRoomRestore = false;
    if (choice.roomId.isEmpty()) return;
    setActiveRoom(choice.roomId);
}

void ServerConnection::setupVoiceSession()
{
    auto* vs = m_voiceSession;
    vs->setLocalUserId(m_userId);

    // ---- outbound: session → server -------------------------------
    connect(vs, &VoiceSession::joinRequested, m_client,
            [this](const QString& roomId) {
                // The device id lands in our m.call.member row, which is how
                // another device of ours taking the seat is recognised.
                m_voiceSession->setLocalDeviceId(m_deviceId);
                m_client->joinVoice(roomId, m_deviceId);
            });
    connect(vs, &VoiceSession::leaveRequested, m_client,
            [this](const QString& roomId, const QString& sessionId) {
                m_client->leaveVoice(roomId, sessionId);
            });
    connect(vs, &VoiceSession::turnConfigRequested,
            m_client, &MatrixClient::getTurnConfig);
    connect(vs, &VoiceSession::stateUpdateRequested, m_client,
            [this](const QString& roomId, bool muted, bool deafened,
                   const QString& sessionId) {
                m_client->updateVoiceState(roomId, muted, deafened, sessionId);
            });
    connect(vs, &VoiceSession::mediaStateUpdateRequested, m_client,
            [this](const QString& roomId, bool screen, bool camera,
                   const QString& sessionId) {
                m_client->updateVoiceMediaState(roomId, screen, camera, sessionId);
            });

    // ---- inbound: server → session --------------------------------
    connect(m_client, &MatrixClient::voiceJoinedSession, this,
        [this](const QString& roomId, const QJsonArray& members,
               const QString& sessionId, qint64 joinedAt) {
            Q_UNUSED(joinedAt);
            // Join responses carry the members' screen_sharing/camera_on
            // flags, so seed the announced-sharer sets right away: a share
            // that started before we joined is then visible immediately.
            m_voiceMembers = members;
            reconcileAnnouncedMedia();
            emitVoiceMembersIfChanged(/*force=*/true);
            m_voiceSession->onJoinSucceeded(roomId, members, sessionId);
        });
    // The join was refused because the channel is at its participant cap
    // (or for any other reason): VoiceSession reports it via errorOccurred
    // with the sentence MatrixClient::voiceJoinRefusalText produced.
    connect(m_client, &MatrixClient::voiceJoinError, m_voiceSession,
            &VoiceSession::onJoinFailed);
    connect(m_client, &MatrixClient::voiceLeft, m_voiceSession,
            &VoiceSession::onLeaveSucceeded);
    connect(m_client, &MatrixClient::voiceLeaveError, m_voiceSession,
            &VoiceSession::onLeaveFailed);
    connect(m_client, &MatrixClient::turnConfigResult, m_voiceSession,
            &VoiceSession::onTurnConfig);
    connect(m_client, &MatrixClient::turnConfigError, m_voiceSession,
            &VoiceSession::onTurnConfigFailed);
    connect(m_client, &MatrixClient::voiceStateUpdated, m_voiceSession,
            &VoiceSession::onStateUpdateSucceeded);
    connect(m_client, &MatrixClient::voiceStateError, m_voiceSession,
            &VoiceSession::onStateUpdateFailed);
    connect(m_client, &MatrixClient::voiceStateSuperseded, m_voiceSession,
            &VoiceSession::onStateSuperseded);
    // V-L2: a five-second poll against a server we have already lost
    // toasts every five seconds for the whole outage. The reconnect
    // banner is already saying it.
    connect(m_client, &MatrixClient::voiceMembersError, this,
        [this](const QString& roomId, const QString& error) {
            Q_UNUSED(roomId);
            if (m_connectionStatus == 2) return;  // reconnecting
            qWarning("[voice] member poll failed: %s", qPrintable(error));
        });

    // ---- transport hooks ------------------------------------------
    vs->setEngineStarter([this](const QString& roomId, const QJsonArray& members,
                                const QJsonObject& turnConfig) {
        return startVoiceEngine(roomId, members, turnConfig);
    });
    vs->setEngineStopper([this]() { teardownVoiceSession(); });
    vs->setSignalSink([this](const CallSignal& signal) {
        dispatchCallSignal(signal);
    });
    vs->setTurnUpdater([this](const QJsonObject& config) {
#ifdef BSFCHAT_VOICE_ENABLED
        // V-M3: peer connections built from here on (the mesh reconciler
        // re-offers for the whole life of the call) get live credentials.
        if (m_voiceEngine) m_voiceEngine->updateTurnConfig(config);
#else
        Q_UNUSED(config);
#endif
    });
    vs->setMicGate([this](bool effectiveMuted) {
#ifdef BSFCHAT_VOICE_ENABLED
        if (m_voiceEngine) m_voiceEngine->setMuted(effectiveMuted);
#else
        Q_UNUSED(effectiveMuted);
#endif
    });
    // The deafen half of the same seam. It used to reach the engine only
    // from the deafenedChanged handler below, which cannot fire when the
    // value has not changed — so joining (or switching channel) while
    // already deafened built a fresh engine at the undeafened default and
    // the user heard everybody, with the UI still showing them deafened.
    // VoiceSession re-applies through this hook every time it starts an
    // engine.
    vs->setDeafenGate([this](bool deafened) {
#ifdef BSFCHAT_VOICE_ENABLED
        if (m_voiceEngine) m_voiceEngine->setDeafened(deafened);
#else
        Q_UNUSED(deafened);
#endif
    });

    // A re-join keeps the room and the engine, so stateChanged below
    // never fires for it — but the membership behind us is new and its
    // media flags are back to the server's defaults. Forward the edge.
    connect(vs, &VoiceSession::membershipRenewed, this,
            [this](const QString&) { emit voiceMembershipRenewed(); });

    // ---- QML-facing mirrors ---------------------------------------
    connect(vs, &VoiceSession::stateChanged, this, [this]() {
        using State = VoiceSession::State;
        const State st = m_voiceSession->state();
        // activeVoiceRoomId flips exactly where it used to: when the
        // server has accepted the join, not when the user clicked.
        const QString room =
            (st == State::FetchingTurn || st == State::Active)
                ? m_voiceSession->roomId() : QString();
        if (room != m_activeVoiceRoomId) {
            const bool joined = m_activeVoiceRoomId.isEmpty() && !room.isEmpty();
            m_activeVoiceRoomId = room;
            if (joined) {
                m_voicePollTimer->start();
                clearVoiceError();
#ifdef BSFCHAT_VOICE_ENABLED
                // Not now: the server has accepted the join, which is the
                // moment the audio thread starts opening the devices. On
                // macOS that reconfigures the output hardware, and a
                // QSoundEffect opening its own stream on the GUI thread at
                // the same instant both stalls on CoreAudio and glitches.
                // Played on audioStarted instead, through the settled device.
                m_joinChimePending = true;
#endif
            } else if (room.isEmpty()) {
                m_voicePollTimer->stop();
            }
            emit activeVoiceRoomIdChanged();
        }
        // A join that never landed leaves the optimistically-flipped
        // VoiceRoom view pointing at nothing — flip back to text.
        // The attempt is over without audio starting (refused, failed,
        // left). With voice compiled out, Active is as far as it goes.
        // Not when Idle is only the gap in a switch (A left, B's join
        // still queued): the user is still on their way into B.
        // Leaving counts too: a leave now ends the local call at once,
        // even while a cancelled join is still on the wire.
        if ((st == State::Idle || st == State::Leaving)
            && m_voiceSession->headingTo().isEmpty())
            setVoiceConnecting(QString());
#ifndef BSFCHAT_VOICE_ENABLED
        if (st == State::Active) setVoiceConnecting(QString());
#endif
        // Same guard as above: the Idle between leaving A and joining B is
        // not the end of the call, so the user stays on the VoiceRoom view.
        if (st == State::Idle && m_viewingVoiceRoom
            && m_voiceSession->headingTo().isEmpty()) {
            m_viewingVoiceRoom = false;
            emit viewingVoiceRoomChanged();
        }
    });
    connect(vs, &VoiceSession::mutedChanged, this, [this]() {
        m_voiceMirror.syncFrom(*m_voiceSession);
        emit voiceMutedChanged();
    });
    connect(vs, &VoiceSession::deafenedChanged, this, [this]() {
        m_voiceMirror.syncFrom(*m_voiceSession);
        // The engine is driven by setDeafenGate above — one path, which
        // also covers the join/switch case this handler could not see.
        emit voiceDeafenedChanged();
    });
    connect(vs, &VoiceSession::errorOccurred, this,
            [this](const QString& message) { setVoiceError(message); });
}

bool ServerConnection::startVoiceEngine(const QString& roomId,
                                        const QJsonArray& members,
                                        const QJsonObject& config)
{
#ifdef BSFCHAT_VOICE_ENABLED
    // VoiceEngine::start() is one-shot per instance — a stale engine from
    // a previous session must never be reused.
    if (m_voiceEngine) {
        m_voiceEngine->stop();
        delete m_voiceEngine;
        m_voiceEngine = nullptr;
    }
    m_voiceEngine = new VoiceEngine(m_client, this);
    m_voiceEngine->setLocalUserId(m_userId);
    if (m_settings)
        m_voiceEngine->setVideoSmoothingMs(m_settings->videoSmoothingMs());

    // All remote video — decoded RTP frames and legacy JPEG stills —
    // lands on the registry's per-peer sinks; QML VideoOutputs attach to
    // those. (The old path re-bound an Image to a fresh base64 data URL
    // per frame, which loads asynchronously and blanked the tile between
    // frames — the screen-share flicker bug.)
    connect(m_voiceEngine, &VoiceEngine::peerVideoFrameDecoded,
            m_videoRegistry, &VideoStreamRegistry::deliverFrame);
    connect(m_voiceEngine, &VoiceEngine::peerScreenFrameReceived,
        this, [this](const QString& userId, const QByteArray& jpeg) {
            QImage img;
            if (img.loadFromData(jpeg, "JPEG"))
                m_videoRegistry->deliverImage(
                    userId, int(VideoStreamId::Screen), img);
        });
    connect(m_voiceEngine, &VoiceEngine::peerCameraFrameReceived,
        this, [this](const QString& userId, const QByteArray& jpeg) {
            QImage img;
            if (img.loadFromData(jpeg, "JPEG"))
                m_videoRegistry->deliverImage(
                    userId, int(VideoStreamId::Camera), img);
        });
    connect(m_voiceEngine, &VoiceEngine::peerLevelChanged, this,
        [this](const QString& userId, float level) {
            m_peerLevels[userId] = level;
            emit peerLevelChanged(userId);
            // Same number, second consumer: the member list needs to be able
            // to say who is talking (a screen-reader user has no speaking
            // ring to look at). The model thresholds and debounces it — see
            // MemberListModel's voice block — so this stays a raw forward of
            // the one level signal rather than a parallel notion of speech.
            m_memberListModel->setVoiceLevel(userId, level);
        });

    // Mic level → transmit indicator + silence detection.
    m_zeroLevelFrames = 0;
    m_micSilent = false;
    connect(m_voiceEngine, &VoiceEngine::micLevelChanged, this, [this](float level) {
        // BEFORE the jitter gate below, deliberately. That gate exists to
        // stop a 50 Hz property notification for a meter that cannot show
        // the difference; the member list needs the opposite guarantee — a
        // steady, loud level that happens not to move by 0.005 between
        // frames must keep re-arming the speaking hold, or our own row
        // would blink off mid-sentence.
        m_memberListModel->setVoiceLevel(m_userId, level);
        if (qAbs(level - m_micLevel) < 0.005f) return;
        m_micLevel = level;
        emit micLevelChanged();
        // Sustained silence = ~3 seconds of near-zero signal (150 frames × 20ms).
        if (level < 0.005f) {
            if (++m_zeroLevelFrames >= 150 && !m_micSilent) {
                m_micSilent = true;
                emit micSilentChanged();
                qWarning("[voice] Mic appears silent — device may not be "
                         "capturing or permission not granted");
            }
        } else {
            m_zeroLevelFrames = 0;
            if (m_micSilent) {
                m_micSilent = false;
                emit micSilentChanged();
            }
        }
    });

    // When any peer's connection state changes, re-emit
    // voiceMembersChanged so the UI refreshes the per-peer dot.
    connect(m_voiceEngine, &VoiceEngine::peerStateChanged,
            this, [this]() {
        emitVoiceMembersIfChanged();
        // A peer reaching Connected is exactly when ICE has selected its pair,
        // so this is the edge on which "Hiding IP…" is able to become "IP
        // hidden". Without it the shield would sit on the unproven wording
        // until the next 5 s roster poll happened along.
        emit voiceIpPrivacyChanged();
    });

    // Dead peer — blank their video surfaces so the UI doesn't keep
    // rendering a frozen last frame.
    connect(m_voiceEngine, &VoiceEngine::peerDisconnected,
            this, [this](const QString& userId) {
        m_videoRegistry->dropUser(userId);
        if (m_peerLevels.remove(userId))
            emit peerLevelChanged(userId);
        // Don't make a departed peer wait out the speaking hold — they are
        // gone, not pausing between words.
        m_memberListModel->clearVoiceLevel(userId);
        emitVoiceMembersIfChanged();
        // Losing a peer can move the claim in either direction — it can be the
        // last unconfirmed one (so "hidden" becomes provable) or the last one
        // at all (so there is nothing left to prove).
        emit voiceIpPrivacyChanged();
    });

    connect(m_voiceEngine, &VoiceEngine::error,
            this, [this](const QString& message) { setVoiceError(message); });
    // Network change / wake: TURN may need refetching (VoiceSession
    // decides from the credentials' expiry), and the UI says
    // "Reconnecting…" until a peer is connected again.
    connect(m_voiceEngine, &VoiceEngine::networkPathChanged, this, [this]() {
        if (m_voiceSession) m_voiceSession->onWakeOrNetworkChange();
    });
    connect(m_voiceEngine, &VoiceEngine::turnRefreshWanted, this, [this]() {
        if (m_voiceSession) m_voiceSession->onWakeOrNetworkChange();
    });
    connect(m_voiceEngine, &VoiceEngine::reconnectingChanged, this,
            [this](bool on) { setVoiceReconnecting(on); });
    // V2-5: a microphone that delivers nothing at all (dead stream, OS
    // privacy switch, no input device) used to be silent in both senses.
    connect(m_voiceEngine, &VoiceEngine::micCaptureStalled,
            this, [this](bool stalled) {
        if (stalled) {
            setVoiceError(QStringLiteral("Your microphone isn't sending audio"));
        }
        if (m_micSilent != stalled) {
            m_micSilent = stalled;
            emit micSilentChanged();
        }
    });
    // The async half of start()'s refusal: the devices failed to open
    // after the join went ahead. Leave, which unwinds the server-side
    // membership exactly as a refused start used to.
    connect(m_voiceEngine, &VoiceEngine::audioStarted, this, [this]() {
        // In the call: audio is flowing. This is the "completed" moment.
        setVoiceConnecting(QString());
        if (!m_joinChimePending) return;
        m_joinChimePending = false;
        m_sounds->playJoin();
    });
    connect(m_voiceEngine, &VoiceEngine::audioStartFailed, this, [this]() {
        setVoiceConnecting(QString());
        m_joinChimePending = false;
        if (m_voiceSession) m_voiceSession->requestLeave();
    });

    // start() refuses sessions that cannot possibly connect (relay-only
    // policy with no TURN server; no usable audio device — V-H4). It has
    // already emitted a human-readable error() → setVoiceError, and
    // started nothing. Returning false here makes VoiceSession unwind the
    // join and drop the server-side membership, so the user is not left a
    // ghost in the channel with no engine behind them.
    // BEFORE start(). start() is where relay-only-with-no-TURN is refused, and
    // it has to be able to see the user's setting to refuse for the right
    // reason — or at all. Setting it afterwards would let a join that should
    // have been refused proceed, gather nothing, and fail silently thirty
    // seconds later with the UI still claiming the address was hidden.
    if (m_settings) {
        m_voiceEngine->setRelayMode(
            voice::relayModeFromString(m_settings->voiceRelayMode()));
    }

    if (!m_voiceEngine->start(roomId, members, config)) {
        m_voiceEngine->deleteLater();
        m_voiceEngine = nullptr;
        return false;
    }

    // The transport is up — only now does the UI get to say how this call
    // is protected. Derived from the transport that actually started
    // rather than assumed, so the LiveKit branch (when it lands here)
    // cannot inherit the mesh label: it must call setVoiceProtection with
    // protectionForSession(SessionTransport::Sfu, joinConfig.hasKey()), or
    // MediaProtection::Failed if encryption was expected and could not be
    // set up.
    setVoiceProtection(voice::protectionForSession(
        m_voiceEngine->kind() == IVoiceTransport::Kind::LiveKit
            ? voice::SessionTransport::Sfu
            : voice::SessionTransport::Mesh,
        /*sfuHasSharedKey=*/false));
    emit voiceIpPrivacyChanged();
    return true;
#else
    Q_UNUSED(roomId);
    Q_UNUSED(members);
    Q_UNUSED(config);
    // Without a voice build there is no transport to start, but the
    // session must still reach Active so the roster and the member poll
    // behave — exactly as before this refactor.
    return true;
#endif
}

void ServerConnection::dispatchCallSignal(const CallSignal& signal)
{
#ifdef BSFCHAT_VOICE_ENABLED
    if (!m_voiceEngine) return;
    // V-C3: one codec for both ends of the wire. VoiceEngine builds
    // these events with voice::build*(); this reads them back with the
    // same header, so the key set cannot drift between the two files
    // (see src/voice/CallSignalCodec.h — an unreadable `call_id` is a
    // silent, permanent call failure).
    const voice::InboundCall call = voice::parseCallContent(signal.payload);
    if (!call.valid) {
        qWarning("[voice] unparseable %s from %s", qPrintable(signal.type),
                 qPrintable(signal.sender));
        return;
    }

    // Call signalling rides the shared room timeline, so every
    // participant sees every other participant's invites/answers/
    // candidates. Dispatching on `sender` alone made C apply an offer A
    // addressed to B; since each peer gets its own call id, the mismatch
    // then looked like "peer restarted" and tore down a healthy
    // connection — voice worked 1:1 and fell apart at 3+.
    //
    // Newer clients stamp the recipient in "to". Absent (older client) we
    // keep the old sender-only behaviour rather than dropping the event,
    // so a mixed fleet still connects.
    if (!voice::addressedToUs(call.to, m_userId)) return;

    const QString& sender = signal.sender;
    const QString& type = signal.type;
    if (type == QString::fromUtf8(bsfchat::event_type::kCallInvite)) {
        m_voiceEngine->handleCallInvite(sender, call.callId, call.sdp,
                                        call.caps);
    } else if (type == QString::fromUtf8(bsfchat::event_type::kCallAnswer)) {
        m_voiceEngine->handleCallAnswer(sender, call.callId, call.sdp,
                                        call.caps);
    } else if (type == QString::fromUtf8(bsfchat::event_type::kCallNegotiate)) {
        m_voiceEngine->handleCallNegotiate(sender, call.callId, call.sdpType,
                                           call.sdp);
    } else if (type == QString::fromUtf8(bsfchat::event_type::kCallCandidates)) {
        m_voiceEngine->handleCallCandidates(sender, call.callId,
                                            call.candidates);
    } else if (type == QString::fromUtf8(bsfchat::event_type::kCallHangup)) {
        m_voiceEngine->handleCallHangup(sender, call.callId);
    }
#else
    Q_UNUSED(signal);
#endif
}

void ServerConnection::teardownVoiceSession()
{
    setVoiceReconnecting(false);
    // First thing, and outside the voice #ifdef: the badge must not
    // survive the session by even one event loop turn. Every leave /
    // switch / kick / failed-start path funnels through here.
    clearVoiceProtection();
#ifdef BSFCHAT_VOICE_ENABLED
    const bool leavingACall = !m_activeVoiceRoomId.isEmpty();
    if (m_voiceEngine) {
        m_voiceEngine->stop();
        delete m_voiceEngine;
        m_voiceEngine = nullptr;
        // AFTER the engine is gone, not only before. The IP-privacy getters
        // read the engine rather than a cached flag, so the emit inside
        // clearVoiceProtection() above still saw the live session's answer —
        // and the shield would have sat on the departed call's wording until
        // something unrelated happened to re-evaluate it.
        emit voiceIpPrivacyChanged();
    }
    // Blank every remote video surface from the session (fires
    // liveVideoChanged → peerScreen/CameraFrameChanged for QML).
    if (m_videoRegistry) m_videoRegistry->clear();
    // The leave beep waits for the audio devices to finish closing. It used
    // to play first, and on macOS the VoiceProcessingIO teardown that
    // follows reconfigures the output hardware underneath it: a glitched
    // beep on every disconnect. A fraction of a second later, but clean.
    if (leavingACall) {
        AudioEngine::afterRetired(this, [this]() { m_sounds->playLeave(); });
    }
#endif
    // Announced share/camera flags die with the session too (the
    // server resets them on leave) — otherwise peersCurrentlySharing()
    // / peerHasCamera() would ghost stale sharers into the next join.
    if (!m_announcedScreenSharers.isEmpty()) {
        const auto uids = m_announcedScreenSharers;
        m_announcedScreenSharers.clear();
        for (const auto& uid : uids) emit peerScreenFrameChanged(uid);
    }
    if (!m_announcedCameraUsers.isEmpty()) {
        const auto uids = m_announcedCameraUsers;
        m_announcedCameraUsers.clear();
        for (const auto& uid : uids) emit peerCameraFrameChanged(uid);
    }
    m_voicePollTimer->stop();
    m_activeVoiceRoomId.clear();
    m_voiceMembers = QJsonArray();
    emit activeVoiceRoomIdChanged();
    emitVoiceMembersIfChanged(/*force=*/true);
    // Mute/deafen are NOT reset here: VoiceSession keeps the user's choice
    // across a leave or switch (V-M7), and the next engine is gated by it.
    // Resetting only the mirror showed "live" over a shut mic (audit 3 #8).
    if (m_voiceSession) m_voiceMirror.syncFrom(*m_voiceSession);
    emit voiceMutedChanged();
    emit voiceDeafenedChanged();
    // Ensure UI drops the transmit indicator immediately, bypassing the
    // jitter threshold in the micLevelChanged forwarder.
    if (m_micLevel != 0.0f) {
        m_micLevel = 0.0f;
        emit micLevelChanged();
    }
    // Same immediacy for the member rows: leaving the call ends everybody's
    // turn at once, rather than 400 ms of holds draining one by one.
    m_memberListModel->clearVoiceLevels();
}

QObject* ServerConnection::videoRegistryObject() const
{
#ifdef BSFCHAT_VOICE_ENABLED
    return m_videoRegistry;
#else
    return nullptr;
#endif
}

QStringList ServerConnection::peersCurrentlySharing() const
{
    QSet<QString> uids = m_announcedScreenSharers;
#ifdef BSFCHAT_VOICE_ENABLED
    if (m_videoRegistry) {
        const auto live = m_videoRegistry->liveUsers(int(VideoStreamId::Screen));
        for (const auto& uid : live) uids.insert(uid);
    }
#endif
    QStringList out(uids.constBegin(), uids.constEnd());
    out.sort(); // stable tile order across re-evaluations
    return out;
}

bool ServerConnection::peerHasCamera(const QString& userId) const
{
    if (m_announcedCameraUsers.contains(userId)) return true;
#ifdef BSFCHAT_VOICE_ENABLED
    return m_videoRegistry
        && m_videoRegistry->hasLiveVideo(userId, int(VideoStreamId::Camera));
#else
    return false;
#endif
}

void ServerConnection::reconcileAnnouncedMedia()
{
    // Rebuild the announced-sharer sets from the current member rows.
    // Self is excluded: the local share/camera render through the
    // controllers' preview sinks, never through the remote-peer tile
    // paths these sets feed — including ourselves would conjure a
    // frameless "remote" tile for our own share.
    QSet<QString> screen, cam;
    for (const auto& v : m_voiceMembers) {
        const auto obj = v.toObject();
        const QString uid = obj.value("user_id").toString();
        if (uid.isEmpty() || uid == m_userId) continue;
        if (obj.value("screen_sharing").toBool()) screen.insert(uid);
        if (obj.value("camera_on").toBool()) cam.insert(uid);
    }
    if (screen == m_announcedScreenSharers && cam == m_announcedCameraUsers)
        return;

    const QSet<QString> oldScreen = m_announcedScreenSharers;
    const QSet<QString> oldCam = m_announcedCameraUsers;
    m_announcedScreenSharers = screen;
    m_announcedCameraUsers = cam;

    for (const QString& uid : oldScreen) {
        if (screen.contains(uid)) continue;
        // Flag dropped (or the member left/went inactive) — blank the
        // surface so the UI can't keep a frozen share alive via the
        // live-frame fallback.
#ifdef BSFCHAT_VOICE_ENABLED
        if (m_videoRegistry)
            m_videoRegistry->dropStream(uid, int(VideoStreamId::Screen));
#endif
        emit peerScreenFrameChanged(uid);
    }
    for (const QString& uid : screen) {
        // Newly-announced sharer — poke QML so the tile appears (as a
        // placeholder) before the first frame lands.
        if (!oldScreen.contains(uid)) emit peerScreenFrameChanged(uid);
    }
    for (const QString& uid : oldCam) {
        if (cam.contains(uid)) continue;
#ifdef BSFCHAT_VOICE_ENABLED
        if (m_videoRegistry)
            m_videoRegistry->dropStream(uid, int(VideoStreamId::Camera));
#endif
        emit peerCameraFrameChanged(uid);
    }
    for (const QString& uid : cam) {
        if (!oldCam.contains(uid)) emit peerCameraFrameChanged(uid);
    }
}

void ServerConnection::setLocalMediaState(bool screenSharing, bool cameraOn)
{
    if (m_activeVoiceRoomId.isEmpty()) return;
    m_client->updateVoiceMediaState(m_activeVoiceRoomId, screenSharing, cameraOn,
                                    m_voiceSession ? m_voiceSession->sessionId()
                                                   : QString());
}

void ServerConnection::setVoiceError(const QString& message)
{
    if (message.isEmpty()) return;
    // Every voice REST call carries the same bearer token /sync does, so a
    // purged session fails them all — and the join path reports its failure
    // by putting the server's raw error body in a toast. That is how the
    // 2026-09-19 incident actually presented: a wall of
    // {"errcode":"M_UNKNOWN_TOKEN",...} rather than a prompt to sign in.
    // The banner is already saying the true thing.
    if (m_auth.shouldSuppressSubsystemError()) return;
    // Never the raw body: every voice path's message comes through here.
    m_voiceError = voice::readableVoiceError(message);
    if (m_voiceError.isEmpty()) return;
    emit voiceErrorChanged();
    m_voiceErrorTimer->start();
}

void ServerConnection::emitFeedback(const QString& text, const QString& kind)
{
    // Defect 3 in net/SessionAuth.h. Once the session is known dead every
    // authenticated request fails for one reason, and that reason is already
    // on screen in the banner; the server's error object adds nothing a user
    // can act on and buries the thing they can.
    //
    // The text is replaced rather than the signal dropped, deliberately and
    // for the same reason the bot pane's handler replaces it: a caller may be
    // holding in-flight state that only its failure path clears (the DM
    // create guard in startDirectMessage is the live example — swallow its
    // failure and that peer is locked out until restart). A chokepoint that
    // silently ate signals would turn a cosmetic problem into a stuck one.
    if (m_auth.shouldSuppressSubsystemError()) {
        emit sendFeedback(tr("Your session has expired. Sign in again to "
                             "reconnect."),
                          QStringLiteral("error"));
        return;
    }
    emit sendFeedback(text, kind);
}

// The search pane's own failure line. Second chokepoint, same rule as
// emitFeedback, different sentence — and the difference is the point.
//
// This is not a toast. It replaces the results list inside an open popup,
// under a search box the user is still typing in, and it sits on screen until
// the next query rather than fading after five seconds. The banner's "Your
// session has expired. Sign in again to reconnect." is the right sentence for
// a toast and the wrong one here: it reads as an answer to the search
// ("expired… what, my query?") and repeats, word for word, a line already
// visible a few hundred pixels away. What the user needs told in this
// particular hole is why there are no results and that retyping will not
// help.
//
// The signal is emitted, never dropped, and for a harder reason than
// emitFeedback's: SearchPopup's `searching` / `loadingMore` flags are cleared
// by exactly two handlers, onSearchResultsReady and onSearchErrored. Swallow
// this and the popup spins on a query that will never land, with no way back
// short of closing and reopening it.
void ServerConnection::emitSearchError(const QString& message)
{
    if (m_auth.shouldSuppressSubsystemError()) {
        emit searchErrored(tr("Search is unavailable until you sign in "
                              "again."));
        return;
    }
    emit searchErrored(message);
}

// The upload surface. Guarded here rather than at the signal, because the five
// call sites that can report a failed upload — two pre-flight checks in
// sendMediaMessage, its reply handler, and the avatar and server-icon reply
// handlers — are not the same kind of failure, and as of this split are not
// even all on the same signal.
//
// The one that routes through THIS helper is the reply handler for a composer
// attachment that was actually attempted — the one that can carry a 401 body.
// The other two in sendMediaMessage keep their own words and go through
// emitPreflightMediaFailure instead: they decide before any request leaves the
// process, so their text describes a local fact that a fresh sign-in would not
// change, and overwriting it with the session sentence would be a confidently
// wrong diagnosis. What they need from a chokepoint is the TIMING, not the
// wording — see that helper below.
//
// The avatar and server-icon reply handlers do want this helper's exact 401
// guard, and used to get it by calling it. They no longer do, and the reason
// is not the wording either: see emitAvatarUploadFailed, two helpers down.
// Between them, those two are the whole reason this surface has three
// chokepoints for what looks like one kind of failure. The text is the thing
// they agree on; whose upload it is and when it is allowed to arrive are the
// things they do not.
//
// Not dropped, for the emitFeedback reason exactly: MessageInput decrements
// _inFlightUploads on mediaSendCompleted or mediaSendFailed and on nothing
// else, and while that count is above zero the composer is disabled and reads
// "Uploading…". A swallowed failure there locks the user out of typing in the
// channel until the app restarts.
void ServerConnection::emitMediaSendFailed(const QString& error)
{
    if (m_auth.shouldSuppressSubsystemError()) {
        emit mediaSendFailed(tr("Your session has expired. Sign in again to "
                                "reconnect."));
        return;
    }
    emit mediaSendFailed(error);
}

// The notification-level surface. A toast, like sendFeedback's, and the
// shortest of these helpers because the decisions are all made elsewhere: the
// rollback at the emit site is what actually restores the UI, so nothing here
// holds in-flight state and the signal could in principle be dropped on a
// dead session — but every guarded surface substitutes rather than drops, and
// a toast that says why the mute did not take is worth having even when the
// reason is the session. The banner's sentence verbatim: this lands in the
// same kind of hole the composer's feedback does, not in an inline pane.
void ServerConnection::emitNotifyLevelFailed(const QString& roomId,
                                             const QString& error)
{
    if (m_auth.shouldSuppressSubsystemError()) {
        emit notifyLevelFailed(roomId,
                               tr("Your session has expired. Sign in again to "
                                  "reconnect."));
        return;
    }
    emit notifyLevelFailed(roomId, error);
}

// The other half of the upload surface: not WHAT the two pre-flight checks
// say, but WHEN they say it.
//
// Both of them decide before a byte goes on the wire, so left alone they
// report synchronously, inside sendMediaMessage, while the caller is still on
// the line that called it. Every other failure on this surface arrives in a
// reply handler, some round trip later. That difference is invisible from
// QML and it broke the composer.
//
// MessageInput.qml starts an upload as
//
//     serverManager.activeServer.sendMediaMessage(url);
//     inputRoot.noteUploadStarted();
//
// which is the obvious order — you do not count an upload you have not
// started — and it is what all three call sites do (the attach dialog, paste,
// and MessageView's drop area, which is worse still: it sends every file in
// the drop and only then increments once per file). A synchronous failure
// lands BETWEEN those two lines, on a count of zero. `_noteUploadFinished`
// clamps at zero, so the decrement is dropped; the increment on the next line
// then sticks forever. The composer is left disabled, reading "Uploading…",
// with nothing in flight, until a room change calls `_resetUploads`. Choosing
// an unreadable file out of the attach dialog was enough to lock a channel's
// message box for as long as the user stayed in it.
//
// Fixed here rather than by having the three call sites increment first, for
// the reason the emitFeedback block gives: a rule every caller must remember
// is a rule the next caller will not. Reordering the QML fixes today's three
// sites and leaves the trap armed for the fourth, and for whoever adds a
// third pre-flight check (a size cap, a MIME blocklist) to this function. The
// invariant is cheaper to hold in one place:
//
//     sendMediaMessage NEVER emits mediaSendFailed before it returns.
//
// A zero-delay singleShot bound to `this` is all that takes: it lands in this
// object's event loop the moment the caller unwinds — before any user input,
// so no room change can slip in between — and it disconnects itself if the
// connection dies first. tests/test_composer_upload_lock.cpp holds the
// invariant and the composer behaviour that depends on it.
//
// Not routed through emitMediaSendFailed, deliberately: these two keep their
// own words on a dead session (see above), and only the timing is shared.
void ServerConnection::emitPreflightMediaFailure(const QString& error)
{
    QTimer::singleShot(0, this, [this, error] { emit mediaSendFailed(error); });
}

// The same guard as emitMediaSendFailed, on a signal the composer does not
// listen to.
//
// mediaSendFailed is a bare signal: it says an upload failed and nothing about
// WHICH one. MessageInput's Connections block therefore decrements
// _inFlightUploads on every one it sees, because it has no way to tell a
// stranger's failure from its own. While the avatar and server-icon handlers
// shared that signal, failing to set an avatar during an attachment upload
// decremented a count those uploads had never incremented — the composer
// unlocked and stopped reading "Uploading…" with the attachment still on the
// wire. That is U-H6's symptom reached from the other end, and it was
// invisible because the QML clamped the count at zero without a word.
//
// Note which direction bled and which did not. Neither avatar path emits
// mediaSendCompleted — success continues into setRoomState / updateAvatarUrl
// — so the borrowing was one-way, and a shared signal that only ever fires
// half a lifecycle cannot be one the other half is counted from.
//
// Separate signals rather than an upload id threaded through mediaSendFailed:
// the id would have to come back out of sendMediaMessage (it is minted inside,
// see the token comment there) and every receiver would then have to hold a
// set of ids to filter against, to express something the type system can say
// for free. The toast in main.qml is all these two surfaces ever wanted from
// mediaSendFailed, and it now has a handler of its own.
void ServerConnection::emitAvatarUploadFailed(const QString& error)
{
    if (m_auth.shouldSuppressSubsystemError()) {
        emit avatarUploadFailed(tr("Your session has expired. Sign in again to "
                                   "reconnect."));
        return;
    }
    emit avatarUploadFailed(error);
}

// WHAT IS AND IS NOT GUARDED, now that the chokepoints above have been
// decided. (This header used to carry a count of them. It was wrong twice
// over before either upload fix landed, so it no longer carries one.)
//
// Guarded, each by replacing text and never by dropping a signal:
//
//   * sendFeedback, via emitFeedback (the composer, nickname editor, channel
//     and DM creation, message deletion).
//   * voiceError, via setVoiceError.
//   * stateWriteFailed — `kind` and `status` pass through untouched so the
//     receivers can still say WHICH save failed; only the server's `error`
//     string, the part that is a raw Matrix object on a 401, is replaced.
//   * searchErrored, via emitSearchError, with a sentence written for an
//     inline pane rather than a toast.
//   * mediaSendFailed, via emitMediaSendFailed, on the ONE call site that
//     reports a failed composer-attachment REQUEST. The two pre-flight checks
//     in sendMediaMessage keep their text verbatim and go out deferred, via
//     emitPreflightMediaFailure — the timing turned out to be part of this
//     surface's contract too.
//   * avatarUploadFailed, via emitAvatarUploadFailed, on the avatar and
//     server-icon reply handlers. Same sentence mediaSendFailed gets, and that
//     is the point: this one is not about the text either. It is about who is
//     allowed to COUNT the signal — MessageInput decrements its in-flight
//     count on mediaSendFailed and cannot tell whose upload a bare signal
//     describes, so an upload the composer did not start must not arrive on
//     it at all. The reasoning is at emitAvatarUploadFailed.
//   * notifyLevelFailed, via emitNotifyLevelFailed. It lands in a toast, so
//     it gets the banner's sentence verbatim, like sendFeedback does.
//
// Not guarded, on purpose:
//
//   * loginError / registerError — the recovery path. Suppressing the reason
//     a sign-in failed is what makes the expired state unclearable, which is
//     defect 2 in net/SessionAuth.h. Their call sites carry the same note.
//
// The rule, for the next surface somebody adds: ask whether the caller holds
// in-flight state that only its failure path clears. If it does — and the DM
// create guard in startDirectMessage is the worked example, where swallowing
// a failure locks that peer out until restart — replace the text and never
// drop the signal. Ask second where the text lands: a toast, an inline pane
// and a settings dialog do not want the same sentence.
//
// Ask third — and this is the question both upload bugs were hiding behind —
// whether any receiver COUNTS the signal rather than just reading it. A
// receiver keeping a tally is not merely displaying your text, it is balancing
// your signal against its own bookkeeping, and two more things have to be true
// that no amount of reviewing the sentence will tell you:
//
//   * WHOSE operation the signal describes. A bare QString cannot say, so a
//     counting receiver credits every one it sees to itself. That is the
//     avatar split, above: two surfaces that merely want the same toast can
//     share a signal forever, but the moment one of them is also a lifecycle
//     event somebody is balancing, it needs its own.
//   * WHEN it fires, relative to the call that started the operation. A
//     caller that counts on the line after the call has not counted yet while
//     that call is still on the stack. That is emitPreflightMediaFailure.
//
// Both of those shipped on this one surface, and from the user's chair they
// were the same defect: a composer that stopped saying "Uploading…" when it
// should not have. The text and the surface were already right in both cases,
// which is exactly why neither was caught by reading the error strings.

void ServerConnection::clearVoiceError()
{
    m_voiceErrorTimer->stop();
    if (m_voiceError.isEmpty()) return;
    m_voiceError.clear();
    emit voiceErrorChanged();
}

// ---------------------------------------------------------------------
// Media-protection state — what the VoiceRoom badge is allowed to say
// ---------------------------------------------------------------------
// Every string these produce comes from voice/VoiceEncryption.cpp. None
// is written here, and none may be written in QML. See the header of
// that file before changing anything in this section.

QString ServerConnection::voiceProtectionBadge() const
{
#ifdef BSFCHAT_VOICE_ENABLED
    if (m_voiceProtectionActive) return voice::protectionBadge(m_voiceProtection);
#endif
    // No live transport → no claim. QML hides the badge on empty.
    return QString();
}

QString ServerConnection::voiceProtectionDetail() const
{
#ifdef BSFCHAT_VOICE_ENABLED
    if (m_voiceProtectionActive) return voice::protectionDetail(m_voiceProtection);
#endif
    return QString();
}

// ---------------------------------------------------------------------
// "Hide my IP address" — what the shield is allowed to say
// ---------------------------------------------------------------------
// Same rule as the block above, for the same reason. The claim rests on TWO
// facts that are true at different moments: the local transport policy (a
// request) and the selected candidate pair (an outcome). voice::ipExposure()
// combines them; nothing here or in QML is allowed to shortcut it.

QString ServerConnection::voiceIpPrivacyBadge() const
{
#ifdef BSFCHAT_VOICE_ENABLED
    if (m_voiceEngine) {
        return voice::ipPrivacyBadge(voice::ipExposure(
            m_voiceEngine->relayOnly(), m_voiceEngine->peerCount(),
            m_voiceEngine->peersWithLocalRelay()));
    }
#endif
    // No live transport → no claim, and the dock shows no shield.
    return QString();
}

QString ServerConnection::voiceIpPrivacyDetail() const
{
#ifdef BSFCHAT_VOICE_ENABLED
    if (m_voiceEngine) {
        return voice::ipPrivacyDetail(voice::ipExposure(
            m_voiceEngine->relayOnly(), m_voiceEngine->peerCount(),
            m_voiceEngine->peersWithLocalRelay()));
    }
#endif
    return QString();
}

void ServerConnection::applyVoiceRelayMode()
{
#ifdef BSFCHAT_VOICE_ENABLED
    if (!m_voiceEngine || !m_settings) return;
    // Pushed rather than pulled, so turning the setting on during a call takes
    // effect on THAT call. The engine decides for itself whether the change
    // alters the effective policy and, if it does, re-establishes its peers.
    m_voiceEngine->setRelayMode(
        voice::relayModeFromString(m_settings->voiceRelayMode()));
    emit voiceIpPrivacyChanged();
#endif
}

void ServerConnection::setShareIpPrivacy(int stream, bool hideIp)
{
#ifdef BSFCHAT_VOICE_ENABLED
    if (!m_voiceEngine) return;
    if (stream < 0 || stream >= kVideoStreamCount) return;
    m_voiceEngine->setStreamIpPrivacy(VideoStreamId(stream), hideIp);
    emit voiceIpPrivacyChanged();
#else
    Q_UNUSED(stream);
    Q_UNUSED(hideIp);
#endif
}

void ServerConnection::setVoiceProtection(voice::MediaProtection p)
{
    if (m_voiceProtectionActive && m_voiceProtection == p) return;
    m_voiceProtectionActive = true;
    m_voiceProtection = p;
    emit voiceProtectionChanged();
}

void ServerConnection::clearVoiceProtection()
{
    // Unconditional, unlike the guard below, and deliberately paired with a
    // second emit in teardownVoiceSession after the engine is deleted. The
    // IP-privacy getters read the ENGINE rather than a cached flag, so this
    // one covers the paths that clear protection without an engine to delete,
    // and that one covers the moment the answer actually changes.
    emit voiceIpPrivacyChanged();
    if (!m_voiceProtectionActive) return;
    m_voiceProtectionActive = false;
    emit voiceProtectionChanged();
}

void ServerConnection::setSettings(Settings* settings)
{
    m_settings = settings;
    if (settings) {
        // "Show link previews" off means no preview_url request at all, not
        // merely no card.
        m_linkPreviews->setEnabled(settings->showLinkPreviews());
        connect(settings, &Settings::showLinkPreviewsChanged, this, [this]() {
            if (m_settings) m_linkPreviews->setEnabled(m_settings->showLinkPreviews());
        });
        // Muting a channel takes it off the rail at once.
        connect(settings, &Settings::mutedRoomsChanged,
                this, &ServerConnection::refreshUnreadState);
        refreshUnreadState();
        // Refresh the mic gate whenever voice mode flips so a user
        // switching Open-mic → PTT immediately goes silent (and vv).
        connect(settings, &Settings::voiceModeChanged,
                this, &ServerConnection::applyMicGate);
        // "Hide my IP address" applies to the call in progress, not only to
        // the next one. A privacy switch that needs a rejoin to take effect is
        // one people will believe they have turned on while it is not.
        connect(settings, &Settings::voiceRelayModeChanged,
                this, &ServerConnection::applyVoiceRelayMode);
#ifdef BSFCHAT_VOICE_ENABLED
        // Video smoothing applies to streams already playing: the user
        // drags the slider while watching and judges the result.
        connect(settings, &Settings::videoSmoothingMsChanged, this, [this]() {
            if (m_voiceEngine && m_settings)
                m_voiceEngine->setVideoSmoothingMs(m_settings->videoSmoothingMs());
        });
#endif
    }
}

void ServerConnection::applyMicGate()
{
    // The gate itself (manual mute OR PTT-not-held) and its announcement
    // live in VoiceSession — V-M7: the old code applied the gate locally
    // but told the roster `muted=false`, so a PTT user showed as unmuted
    // while being inaudible.
    if (!m_voiceSession) return;
    const bool pttMode =
        m_settings && m_settings->voiceMode() == QStringLiteral("ptt");
    m_voiceSession->setPttMode(pttMode);
}

void ServerConnection::setPttPressed(bool pressed)
{
    if (m_pttPressed == pressed) return;
    m_pttPressed = pressed;
    if (m_voiceSession) m_voiceSession->setPttPressed(pressed);
    emit pttPressedChanged();
}

void ServerConnection::toggleMute()
{
#ifdef BSFCHAT_VOICE_ENABLED
    m_sounds->playMute();
#endif
    // The mirror (m_voiceMirror) and the state PUT both follow from the
    // session's mutedChanged.
    m_voiceSession->toggleMute();
}

void ServerConnection::toggleDeafen()
{
    m_voiceSession->toggleDeafen();
}

void ServerConnection::createVoiceChannel(const QString& name)
{
    m_client->createVoiceChannel(name);
}

void ServerConnection::sendTypingNotification()
{
    if (m_activeRoomId.isEmpty() || m_userId.isEmpty()) return;

    // Debounce: only send typing=true if the timer is not already running
    if (!m_typingTimer->isActive()) {
        m_client->setTyping(m_activeRoomId, m_userId, true, 5000);
        m_typingTimer->start();
    }

    // Reset the stop timer — user is still typing
    m_typingStopTimer->start();
}

void ServerConnection::createCategory(const QString& name)
{
    m_client->createCategoryRoom(name);
}

void ServerConnection::createChannelInCategory(const QString& name, const QString& categoryId, bool isVoice, bool makePrivate)
{
    const QString requestId = bsfchat::net::newRequestToken();
    if (!makePrivate) {
        m_client->createChannelInCategory(requestId, name, categoryId, isVoice);
        return;
    }
    // Asked of the server in the create itself ("bsfchat.private"): a current
    // server writes the @everyone DENY VIEW_CHANNEL override before anyone
    // but us can see the room, and says so in its reply.
    //
    // An older server ignores the key and creates the channel public, so the
    // override is applied here as a second request — which needs
    // MANAGE_ROLES, and used to leave the channel public when it failed. If
    // it fails now the channel is deleted and the user is told why
    // (m_privateChannelFallbacks, handled in the stateEventError hook).
    //
    // The hook is tied to THIS request's token, not "the next
    // createRoomSuccess": that once applied the deny to the next public
    // channel after a failed create, or to a DM started meanwhile.
    const auto serverMadePrivate = std::make_shared<bool>(false);
    auto madePrivate = connect(m_client, &MatrixClient::createRoomMadePrivate, this,
                               [requestId, serverMadePrivate](const QString& id) {
        if (id == requestId) *serverMadePrivate = true;
    });
    bsfchat::net::awaitTokenedReply(
        m_client, this, requestId,
        &MatrixClient::createRoomSuccess, &MatrixClient::createRoomError,
        [this, madePrivate, serverMadePrivate](const QString& roomId) {
            disconnect(madePrivate);
            if (*serverMadePrivate) return;
            m_privateChannelFallbacks.insert(roomId);
            m_client->setChannelPermission(roomId, "role:everyone",
                /*allow=*/0, /*deny=*/0x0001 /*VIEW_CHANNEL*/);
        },
        [this, madePrivate](const QString& error) {
            disconnect(madePrivate);
            emitFeedback(error, QStringLiteral("error"));
        });
    m_client->createChannelInCategory(requestId, name, categoryId, isVoice, true);
}

void ServerConnection::moveChannelToCategory(const QString& roomId, const QString& categoryId)
{
    m_client->moveChannel(roomId, categoryId);
}

void ServerConnection::setChannelOrder(const QString& roomId, int order)
{
    m_client->setChannelOrder(roomId, order);
}

void ServerConnection::updateUserPowerLevel(const QString& roomId, const QString& userId, int level)
{
    // Fetch current power_levels, modify, PUT back
    auto* conn = new QMetaObject::Connection;
    *conn = connect(m_client, &MatrixClient::roomStateResult, this,
        [this, conn, roomId, userId, level](const QString& rId, const QString& evType, const QJsonObject& content) {
            if (rId != roomId || evType != QStringLiteral("m.room.power_levels")) return;
            disconnect(*conn);
            delete conn;

            QJsonObject modified = content;
            QJsonObject users = modified.value("users").toObject();
            users[userId] = level;
            modified["users"] = users;

            QByteArray body = QJsonDocument(modified).toJson(QJsonDocument::Compact);
            m_client->setRoomState(roomId, QStringLiteral("m.room.power_levels"), QString(), body);
        });

    m_client->getRoomState(roomId, QStringLiteral("m.room.power_levels"), QString());
}

void ServerConnection::updateServerRoles(const QJsonArray& rolesJson)
{
    // Find the first joined room to use as the "server room" for storing roles
    // Use the active room or fall back to any room
    QString targetRoom = m_activeRoomId;
    if (targetRoom.isEmpty() && m_roomListModel->rowCount() > 0) {
        targetRoom = m_roomListModel->data(m_roomListModel->index(0), RoomListModel::RoomIdRole).toString();
    }
    if (targetRoom.isEmpty()) return;

    QJsonObject content;
    content[QStringLiteral("roles")] = rolesJson;

    // Applied locally at once, so the next edit (a second move, a save right
    // after an add) builds on this one — see PendingWrite in the header.
    const QString eventType = QString::fromUtf8(bsfchat::event_type::kServerRoles);
    beginPendingWrite(pendingWriteKey(eventType, QString(), targetRoom),
                      QJsonObject{{QStringLiteral("roles"), m_serverRoles}}, m_serverRolesTs,
                      [this](const QJsonObject& c, qint64 ts) {
                          m_serverRolesTs = 0;
                          applyServerRolesEvent(c, ts, true);
                      });
    applyServerRolesEvent(content, 0, true);

    QByteArray body = QJsonDocument(content).toJson(QJsonDocument::Compact);
    m_client->setRoomState(targetRoom, eventType, QString(), body);
}

void ServerConnection::rebuildCategorizedRooms()
{
    // Pull the full category tree, then strip out any rooms we've
    // flagged as DMs — those live in their own "Direct Messages"
    // channel-list section and shouldn't double-appear as channels.
    auto groups = m_roomListModel->getCategoriesWithChannels();

    // Resolve voice participants' @mxid → display name. Done here rather than
    // in RoomListModel because the name cache lives on the connection, and as
    // a stamped value rather than a QML-side lookup because a function call
    // from a delegate is not a reactive dependency: a name that arrives after
    // the row was built would never repaint. Every path that learns a new name
    // rebuilds, so the sidebar renames in step with the member list.
    //
    // The same pass takes OUT the three fields that move on almost every
    // sync: unreadCount, mentionCount and lastMessageTime. This snapshot
    // drives ChannelList's nested Repeaters, and a Repeater handed a new
    // array destroys and recreates every row — so while it carried unread
    // state, one message in any channel rebuilt the whole sidebar, and so
    // did opening a channel (its count resets, the next sync republishes).
    // Rows read those values live from RoomListModel (unreadCountFor,
    // mentionCountFor, lastMessageTimeFor, gated on activityGeneration), so
    // this list now changes only when the set, order, names or voice
    // rosters of channels do.
    static const QString kUnread = QStringLiteral("unreadCount");
    static const QString kMention = QStringLiteral("mentionCount");
    static const QString kLastTs = QStringLiteral("lastMessageTime");
    for (auto& g : groups) {
        QVariantMap cat = g.toMap();
        QVariantList channels = cat.value(QStringLiteral("channels")).toList();
        for (auto& c : channels) {
            QVariantMap ch = c.toMap();
            ch.remove(kUnread);
            ch.remove(kMention);
            ch.remove(kLastTs);
            QVariantList members = ch.value(QStringLiteral("voiceMembers")).toList();
            if (!members.isEmpty()) {
                for (auto& m : members) {
                    QVariantMap row = m.toMap();
                    row[QStringLiteral("displayName")] = displayNameForSender(
                        row.value(QStringLiteral("user_id")).toString());
                    m = row;
                }
                ch[QStringLiteral("voiceMembers")] = members;
            }
            c = ch;
        }
        cat[QStringLiteral("channels")] = channels;
        g = cat;
    }

    if (!m_directRooms.peers().isEmpty()) {
        QVariantList filtered;
        for (const auto& g : groups) {
            QVariantMap cat = g.toMap();
            QVariantList ch = cat.value("channels").toList();
            QVariantList kept;
            for (const auto& c : ch) {
                auto rid = c.toMap().value("roomId").toString();
                if (!m_directRooms.contains(rid)) kept.append(c);
            }
            cat["channels"] = kept;
            // Drop empty categories that existed only because of the DMs
            // we just removed. Uncategorized (empty id) stays either way.
            if (!kept.isEmpty() || cat.value("categoryId").toString().isEmpty())
                filtered.append(cat);
        }
        groups = filtered;
    }
    // U-H2: the sidebar delegate tree is destroyed and rebuilt on every
    // categorizedRoomsChanged, so a sync pass that changed nothing outside
    // this snapshot must not emit. QVariantList compares element-wise, and
    // every leaf here is a string/number/bool/list/map, so operator== is a
    // true value comparison rather than an identity one.
    if (groups == m_categorizedRooms) return;
    m_categorizedRooms = groups;
    emit categorizedRoomsChanged();
}

void ServerConnection::updateDisplayName(const QString& name)
{
    if (m_userId.isEmpty()) return;
    m_client->setDisplayName(m_userId, name);
}

void ServerConnection::setNickname(const QString& userId, const QString& nickname)
{
    if (userId.isEmpty()) return;
    m_client->setNickname(userId, nickname);
}

void ServerConnection::fetchNickname(const QString& userId)
{
    if (userId.isEmpty()) return;
    m_client->getNickname(userId);
}

QString ServerConnection::displayName() const
{
    // m_displayName is seeded with the mxid itself when nothing has told us a
    // name yet (applyLoginResponse), and that sentinel must not reach a view.
    // Every surface that prints this prints it SHORT — the sidebar footer
    // elides it in a 240px column, the "signed in as" block sets it beside
    // the full id — and a truncated mxid is precisely the string that cannot
    // answer "which of my two accounts is this?", which is the only question
    // those surfaces exist to answer. @oidc_a5cdbefe-… and @oidc_76ea6af7-…
    // are one character apart at the width a name line gets.
    //
    // The localpart is not a name either, but it is the identifying half of
    // the id rather than the shared "@" and homeserver, so it says something
    // at any width. Resolved here rather than at each call site because there
    // are five of them (the menu block, the footer line, its tooltip, the
    // avatar initial, and ServerManager's persisted entry) and the one that
    // forgot is how this shipped.
    if (!m_displayName.isEmpty() && m_displayName != m_userId) return m_displayName;
    return localpartOf(m_userId);
}

QString ServerConnection::serverName() const {
    if (!m_serverName.isEmpty()) return m_serverName;
    // Fall back to the server's hostname so the UI has something to show
    // before the first server.info state event arrives (or if one was never
    // set).
    QUrl url(m_serverUrl);
    QString host = url.host();
    return host.isEmpty() ? m_serverUrl : host;
}

void ServerConnection::updateServerName(const QString& name)
{
    // bsfchat.server.info lives on the same room we write other server-wide
    // state into — reuse the active room as a canonical-enough location.
    // The server reads the latest event by stream_position globally.
    QString targetRoom = m_activeRoomId;
    if (targetRoom.isEmpty() && m_roomListModel->rowCount() > 0) {
        targetRoom = m_roomListModel->data(
            m_roomListModel->index(0), RoomListModel::RoomIdRole).toString();
    }
    if (targetRoom.isEmpty()) return;

    QJsonObject content{{"name", name}};
    // Preserve the existing avatar so a name update doesn't wipe the icon.
    if (!m_serverAvatarMxc.isEmpty()) content["avatar"] = m_serverAvatarMxc;
    writeServerInfo(targetRoom, content);
}

void ServerConnection::writeServerInfo(const QString& targetRoom, const QJsonObject& content)
{
    // Applied locally at once (PendingWrite): a rename followed quickly by an
    // icon change builds on the new name instead of writing the old one back.
    const QString eventType = QString::fromUtf8(bsfchat::event_type::kServerInfo);
    QJsonObject current{{"name", m_serverName}};
    if (!m_serverAvatarMxc.isEmpty()) current["avatar"] = m_serverAvatarMxc;
    beginPendingWrite(pendingWriteKey(eventType, QString(), targetRoom), current, m_serverInfoTs,
                      [this](const QJsonObject& c, qint64 ts) {
                          m_serverInfoTs = 0;
                          applyServerInfoEvent(c, ts);
                      });
    applyServerInfoEvent(content, 0);
    QByteArray body = QJsonDocument(content).toJson(QJsonDocument::Compact);
    m_client->setRoomState(targetRoom, eventType, QString(), body);
}

void ServerConnection::setMaxScreenShareQuality(int level)
{
    // Legacy preset entry-point — keep for old admin UI that
    // didn't know about the per-axis knobs. Forwarded to the
    // unified setter so the same room-state event carries every
    // axis the server understands.
    setScreenSharePolicy(m_maxScreenShareFps,
                         m_maxScreenShareWidth,
                         m_maxScreenShareJpeg,
                         m_maxScreenShareBitrate,
                         m_allowLossless);
    Q_UNUSED(level);
}

void ServerConnection::setScreenSharePolicy(int maxFps, int maxWidth,
                                             int maxJpeg, int maxBitrateKbps,
                                             bool allowLossless)
{
    QString targetRoom = m_activeRoomId;
    if (targetRoom.isEmpty() && m_roomListModel->rowCount() > 0) {
        targetRoom = m_roomListModel->data(
            m_roomListModel->index(0), RoomListModel::RoomIdRole).toString();
    }
    if (targetRoom.isEmpty()) return;

    // Optimistic: applied locally at once so the UI reflects the change and
    // the next axis edited builds on it. A refused write is rolled back
    // through PendingWrite, which also keeps a sync echo of an earlier write
    // from briefly reinstating what a later one replaced.
    const QJsonObject content = screenShareContent(maxFps, maxWidth, maxJpeg,
                                                   maxBitrateKbps, allowLossless);
    const QString eventType = QString::fromUtf8(bsfchat::event_type::kServerScreenShare);
    beginPendingWrite(pendingWriteKey(eventType, QString(), targetRoom),
                      screenShareContent(m_maxScreenShareFps, m_maxScreenShareWidth,
                                         m_maxScreenShareJpeg, m_maxScreenShareBitrate,
                                         m_allowLossless),
                      m_screenShareTs,
                      [this](const QJsonObject& c, qint64 ts) {
                          m_screenShareTs = 0;
                          applyScreenShareEvent(c, ts);
                      });
    applyScreenShareEvent(content, 0);

    QByteArray body = QJsonDocument(content).toJson(QJsonDocument::Compact);
    m_client->setRoomState(targetRoom, eventType, QString(), body);
}

QJsonObject ServerConnection::screenShareContent(int maxFps, int maxWidth, int maxJpeg,
                                                 int maxBitrateKbps, bool allowLossless)
{
    // Build the wire event. -1 sentinels are dropped from the
    // payload so they read as "absent / no cap" on older clients.
    QJsonObject content;
    if (maxFps >= 0)   content["max_fps"] = maxFps;
    if (maxWidth >= 0) content["max_width"] = maxWidth;
    if (maxJpeg >= 0)  content["max_jpeg_quality"] = maxJpeg;
    if (maxBitrateKbps >= 0) content["max_bitrate_kbps"] = maxBitrateKbps;
    if (!allowLossless) content["allow_lossless"] = false;
    // Keep the legacy preset field aligned so old clients see a
    // sensible cap (largest preset that fits inside the new caps).
    int legacyPreset = 3;  // assume Ultra unless an axis caps lower
    if (maxFps >= 0   && maxFps   < 15) legacyPreset = std::min(legacyPreset, maxFps   < 5 ? 0 : maxFps   < 10 ? 1 : 2);
    if (maxWidth >= 0 && maxWidth < 1920) legacyPreset = std::min(legacyPreset, maxWidth < 1280 ? 0 : maxWidth < 1600 ? 1 : 2);
    if (maxJpeg >= 0  && maxJpeg  < 85) legacyPreset = std::min(legacyPreset, maxJpeg  < 60 ? 0 : maxJpeg  < 75 ? 1 : 2);
    content["max_quality"] = legacyPreset;
    return content;
}

void ServerConnection::uploadServerAvatar(const QString& fileUrl)
{
    QUrl url(fileUrl);
    QString filePath = url.isLocalFile() ? url.toLocalFile() : fileUrl;
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) return;
    QByteArray fileData = file.readAll();
    file.close();

    QMimeDatabase mimeDb;
    QString mimeType = mimeDb.mimeTypeForFile(filePath).name();
    QFileInfo fileInfo(filePath);

    const QString uploadId = bsfchat::net::newRequestToken();
    bsfchat::net::awaitTokenedReply(
        m_client, this, uploadId,
        &MatrixClient::mediaUploaded, &MatrixClient::mediaUploadError,
        [this](const QString& contentUri) {
            // Write the new avatar, preserving the current name. Pick the
            // same target-room heuristic as updateServerName — the server
            // reads server-info globally by latest stream position.
            QString targetRoom = m_activeRoomId;
            if (targetRoom.isEmpty() && m_roomListModel->rowCount() > 0) {
                targetRoom = m_roomListModel->data(
                    m_roomListModel->index(0), RoomListModel::RoomIdRole).toString();
            }
            if (targetRoom.isEmpty()) return;
            writeServerInfo(targetRoom, QJsonObject{{"name", m_serverName}, {"avatar", contentUri}});
        },
        // NOT emitMediaSendFailed: this upload is not the composer's, and the
        // composer decrements its in-flight count on every mediaSendFailed it
        // sees. See emitAvatarUploadFailed.
        [this](const QString& error) { emitAvatarUploadFailed(error); });

    m_client->uploadMedia(uploadId, fileData, mimeType, fileInfo.fileName());
}

void ServerConnection::updateAvatarUrl(const QString& url)
{
    if (m_userId.isEmpty()) return;
    m_client->setAvatarUrl(m_userId, url);
}

void ServerConnection::uploadAvatar(const QString& fileUrl)
{
    if (m_userId.isEmpty()) return;

    // Mirror sendMediaMessage's SAF-aware open path: Android's
    // document picker returns `content://…` URIs which aren't
    // local files but ARE readable via QFile through the
    // AndroidContentFileEngine. Without this branch, avatar upload
    // on Android was silently failing at the `open()` call.
    QUrl url(fileUrl);
    QString openPath = url.isLocalFile()
        ? url.toLocalFile()
        : ((url.scheme() == "content" || url.scheme() == "android.resource")
            ? fileUrl : fileUrl);

    QFile file(openPath);
    if (!file.open(QIODevice::ReadOnly)) return;

    QByteArray fileData = file.readAll();
    file.close();

    // MIME sniffing: local path can use the filename, content://
    // URIs force us to sniff from the bytes we just read.
    QMimeDatabase mimeDb;
    QString mimeType;
    if (url.isLocalFile()) {
        mimeType = mimeDb.mimeTypeForFile(openPath).name();
    }
    if (mimeType.isEmpty() || mimeType == "application/octet-stream") {
        mimeType = mimeDb.mimeTypeForData(fileData).name();
    }
    QFileInfo fileInfo(openPath);

    const QString uploadId = bsfchat::net::newRequestToken();
    bsfchat::net::awaitTokenedReply(
        m_client, this, uploadId,
        &MatrixClient::mediaUploaded, &MatrixClient::mediaUploadError,
        [this](const QString& contentUri) { updateAvatarUrl(contentUri); },
        // Same reason as uploadServerAvatar above.
        [this](const QString& error) { emitAvatarUploadFailed(error); });

    m_client->uploadMedia(uploadId, fileData, mimeType, fileInfo.fileName());
}

void ServerConnection::fetchProfile(const QString& userId)
{
    m_client->getProfile(userId);
}

QString ServerConnection::resolveMediaUrl(const QString& mxcUri) const
{
    return m_client->mediaDownloadUrl(mxcUri);
}

bool ServerConnection::requestLinkPreview(const QString& url)
{
    return m_linkPreviews->request(url);
}

QVariantMap ServerConnection::linkPreview(const QString& url) const
{
    using Cache = bsfchat::client::LinkPreviewCache;
    QVariantMap out;
    switch (m_linkPreviews->state(url)) {
    case Cache::State::Pending: out[QStringLiteral("state")] = QStringLiteral("pending"); break;
    case Cache::State::Empty:   out[QStringLiteral("state")] = QStringLiteral("none"); break;
    case Cache::State::Unknown: out[QStringLiteral("state")] = QStringLiteral("unknown"); break;
    case Cache::State::Ready: {
        const Cache::Preview p = m_linkPreviews->preview(url);
        out[QStringLiteral("state")] = QStringLiteral("ready");
        out[QStringLiteral("title")] = p.title;
        out[QStringLiteral("description")] = p.description;
        out[QStringLiteral("siteName")] = p.siteName;
        out[QStringLiteral("image")] = p.imageMxc;
        out[QStringLiteral("imageWidth")] = p.imageWidth;
        out[QStringLiteral("imageHeight")] = p.imageHeight;
        break;
    }
    }
    return out;
}

bool ServerConnection::linkPreviewsSupported() const
{
    return m_linkPreviews->supported();
}

bool ServerConnection::linkPreviewsEnabled() const
{
    return m_linkPreviews->enabled();
}

void ServerConnection::openMediaExternally(const QString& mxcUri, bool confirmed,
                                           const QString& eventId)
{
    namespace attachment = bsfchat::client::attachment;
    // The bare object URL: no ticket, no token, no query string at all. The
    // credential goes in a header below, which is the whole difference between
    // this path and the Qt.openUrlExternally it replaced.
    const QString remote = bsfchat::client::buildMediaDownloadUrl(m_serverUrl, mxcUri);
    if (remote.isEmpty()) {
        emit mediaOpenFailed(QStringLiteral("Not a media link"));
        return;
    }
    // What the sender says the file is. Looked up here rather than passed in
    // from QML so every call site gets the same judgement (M-1).
    QString fileName, mimeType;
    if (m_messageModel) m_messageModel->mediaInfoForMxc(mxcUri, eventId, &fileName, &mimeType);
    switch (attachment::classify(fileName, mimeType)) {
    case attachment::Kind::Blocked:
        qWarning() << "[media] refused to open a program/script attachment" << fileName
                   << mimeType;
        emit mediaOpenFailed(QStringLiteral("\u201c%1\u201d is a program or script. "
                                            "BSFChat never opens those for you.")
                                 .arg(fileName.isEmpty() ? QStringLiteral("This file")
                                                         : attachment::displayName(fileName)));
        return;
    case attachment::Kind::Document:
        if (!confirmed) {
            emit mediaOpenConfirmationRequested(mxcUri, attachment::displayName(fileName),
                                                attachment::cacheExtension(fileName, mimeType),
                                                eventId);
            return;
        }
        break;
    case attachment::Kind::Media:
        break;
    }
    if (!m_mediaOpener) {
        m_mediaOpener = new MediaDownloader(this);
        connect(m_mediaOpener, &MediaDownloader::failed, this,
                [this](const QString&, const QString& error) {
                    emit mediaOpenFailed(error);
                });
        connect(m_mediaOpener, &MediaDownloader::openFailed, this,
                [this](const QString&, const QString& error) {
                    emit mediaOpenFailed(error);
                });
    }
    m_mediaOpener->setAuthToken(m_accessToken);
    m_mediaOpener->openDownloaded(remote, attachment::cacheExtension(fileName, mimeType));
}

void ServerConnection::processSyncResponse(const bsfchat::SyncResponse& response)
{
    // U-H8: the per-message presence heuristic below used to emit
    // presenceChanged once per timeline message, so the member list rebound
    // N x M times on the first sync. Collect the intent here and emit once,
    // at the end of the pass, and only when a value actually moved.
    bool presenceDirty = false;

    // Clear sync error on successful sync
    if (m_connectionStatus != 1) {
        m_connectionStatus = 1;
        m_syncErrorMessage.clear();
        emit connectionStatusChanged();
        emit syncErrorMessageChanged();
    }
    // A reply the server authenticated is the strongest possible evidence
    // the credential is live, whichever way we came by it. Cheap to assert
    // every sync; the guard keeps it from spamming QML.
    if (m_auth.needsReauth()) {
        m_auth.noteAuthenticated();
        emit sessionAuthChanged();
    }
    if (!m_connected) {
        m_connected = true;
        emit connectedChanged();
    }

    // Top-level presence block — fold each m.presence event into
    // our per-user maps. Emits presenceChanged once per delta so
    // QML rebinds (member list, DM list, profile cards).
    if (response.presence) {
        bool anyChanged = false;
        for (const auto& ev : response.presence->events) {
            // One malformed event is skipped and logged, not the rest of the
            // batch (util/EventGuard.h). Body deliberately not re-indented.
            try {
            QString uid = QString::fromStdString(ev.sender);
            if (uid.isEmpty()) continue;
            QString state, msg;
            if (ev.content.data.contains("presence")) {
                state = js::qstr(ev.content.data, "presence");
            }
            if (ev.content.data.contains("status_msg")) {
                msg = js::qstr(ev.content.data, "status_msg");
            }
            QString prevState = m_userPresenceFromSync.value(uid);
            QString prevMsg = m_userStatusMessage.value(uid);
            if (!state.isEmpty() && state != prevState) {
                m_userPresenceFromSync[uid] = state;
                anyChanged = true;
            }
            if (msg != prevMsg) {
                if (msg.isEmpty()) m_userStatusMessage.remove(uid);
                else m_userStatusMessage[uid] = msg;
                anyChanged = true;
            }
            // If this presence is for us, mirror into the self
            // copies so the picker reflects what the server now
            // believes.
            if (uid == m_userId) {
                if (!state.isEmpty()) m_selfPresence = state;
                m_selfStatusMessage = msg;
            }
            } catch (const std::exception& e) {
                bsfchat::client::logSkippedEvent(ev, "sync presence", e.what());
            } catch (...) {
                bsfchat::client::logSkippedEvent(ev, "sync presence");
            }
        }
        if (anyChanged) presenceDirty = true;
    }

    // m.direct — the server's list of our DM rooms. For a DM the OTHER person
    // opened this is the only signal there is: we are simply joined to a
    // nameless private room, and without this it was filed under channels and
    // every "message this user" entry point opened a second room with them.
    // Folded in before the room loop so the category rebuild at the end of
    // this pass already leaves the room out of the channel tree.
    if (response.direct_rooms) {
        for (const auto& rid : m_directRooms.merge(*response.direct_rooms, m_userId)) {
            persistDirectRoom(rid);
            m_roomListModel->markDirect(rid);
        }
    }

    // GLOBAL account data. This account's own documents, as some device of
    // ours last wrote them — a delta, so an empty section means nothing
    // changed rather than "no account data" (see the protocol header).
    //
    // Today one type is acted on. m.direct arrives here too and is handled
    // above, from direct_rooms, which is where every existing reader of it
    // looks.
    for (const auto& doc : response.account_data) {
        const QString type = QString::fromStdString(doc.type);
        if (type != bsfchat::net::kIgnoredUserListType) continue;
        // The block list, written on another device. onDocumentFromSync
        // declines it while we have a write of our own outstanding — see
        // BlockedUsersModel — because the document /sync built may predate it.
        const QJsonObject content =
            QJsonDocument::fromJson(QByteArray::fromStdString(doc.content.dump())).object();
        if (m_blockedUsersModel) m_blockedUsersModel->onDocumentFromSync(content);
    }

    for (const auto& [roomIdStr, joinedRoom] : response.rooms.join) {
        QString roomId = QString::fromStdString(roomIdStr);

        // ROOM account data: m.fully_read, how far THIS ACCOUNT has read the
        // room — which is to say, how far it read on whichever device last
        // said so. This is the whole of cross-device read state on the
        // receiving end.
        //
        // AHEAD of the timeline loop below, deliberately, and this is the part
        // that is easy to get subtly wrong. The loop gates notifications and
        // mention badges on `eventTs > lastReadTs`. Applying the marker first
        // means a catch-up batch of messages the user already read on their
        // phone arrives here silently, which is exactly what it should do;
        // applying it afterwards would toast every one of them first and clear
        // the dot second.
        //
        // setLastReadTs is FORWARD-ONLY (core/ReadState.h), which is what
        // makes this safe in the other direction: this device may be the one
        // that is ahead — it has been reading while the phone was in a pocket
        // — and a marker from a server that has not heard from it yet must not
        // drag its own cursor back.
        for (const auto& doc : joinedRoom.account_data) {
            if (doc.type != bsfchat::event_type::kFullyRead) continue;
            const QJsonObject content =
                QJsonDocument::fromJson(QByteArray::fromStdString(doc.content.dump())).object();
            const qint64 serverTs = bsfchat::client::serverReadMarkerTs(content);
            if (serverTs > 0 && m_settings) m_settings->setLastReadTs(roomId, serverTs);
        }

        // Process state events (room name, topic, members)
        for (const auto& event : joinedRoom.state.events) {
            // One malformed event is skipped and logged, not the rest of the
            // batch (util/EventGuard.h). Body deliberately not re-indented.
            try {
            QString type = QString::fromStdString(event.type);
            if (type == QString::fromUtf8(bsfchat::event_type::kRoomName)) {
                QString name = js::qstr(event.content.data, "name");
                m_roomListModel->updateRoomName(roomId, name);
            } else if (type == QString::fromUtf8(bsfchat::event_type::kRoomTopic)) {
                QString topic = js::qstr(event.content.data, "topic");
                m_roomListModel->updateRoomTopic(roomId, topic);
            } else if (type == QString::fromUtf8(bsfchat::event_type::kServerScreenShare)) {
                QByteArray data = QByteArray::fromStdString(event.content.data.dump());
                applyScreenShareEvent(QJsonDocument::fromJson(data).object(),
                                      static_cast<qint64>(event.origin_server_ts));
            } else if (type == QString::fromUtf8(bsfchat::event_type::kRoomPinnedEvents)) {
                // Matrix canonical pinned list is a JSON array under "pinned".
                QStringList ids;
                if (event.content.data.contains("pinned")
                    && event.content.data["pinned"].is_array()) {
                    for (const auto& v : event.content.data["pinned"]) {
                        if (v.is_string()) ids.append(QString::fromStdString(v.get<std::string>()));
                    }
                }
                m_roomPinnedEvents[roomId] = ids;
                emit roomPinnedEventsChanged(roomId);
            } else if (type == QString::fromUtf8(bsfchat::event_type::kRoomMember)) {
                // Cache member events for all rooms + populate global
                // display-name map that MessageModel reads from.
                bsfchat::client::upsertMemberEvent(m_roomMembers[roomId], event);
                m_memberSnapshotsDirty = true;
                noteDirectMembership(roomId, event);
                if (event.state_key.has_value()) {
                    QString uid = QString::fromStdString(*event.state_key);
                    QString dn = js::qstr(event.content.data, "displayname");
                    // The bot flag rides on the member event itself, so this
                    // is the same fold as the display name beside it — every
                    // path that can teach us a name can teach us this too,
                    // including a LEAVE, which is what keeps a departed bot's
                    // messages badged.
                    recordBotFlag(uid, js::boolean(event.content.data, "bsfchat.bot", false));
                    // Our OWN name is learned here, like everybody else's.
                    //
                    // It used to be learned only from a /profile reply, and
                    // nothing asks /profile for our own account at startup —
                    // the two getProfile(m_userId) calls above it are both
                    // reactions to US changing the name in this process. So a
                    // launch left m_displayName on whatever the stored entry
                    // held (the mxid, for any account that had never edited
                    // its profile in this client) while this map — which the
                    // member list, the message authors and the voice panel all
                    // resolve through — held the real name from the very first
                    // sync. The roster said "josh" and the identity block said
                    // "@oidc_a5cdbefe-9003-4f0…", from the same event, in the
                    // same window. Same fold, one answer.
                    //
                    // Outside the cache guard below on purpose: the map can
                    // already hold the name (a nickname push, a profile reply
                    // for a bot probe) while m_displayName is still the
                    // sentinel, and that is exactly the case that must heal.
                    if (uid == m_userId && !dn.isEmpty() && dn != m_displayName) {
                        m_displayName = dn;
                        emit displayNameChanged();
                    }
                    if (!dn.isEmpty() && m_userDisplayNames.value(uid) != dn) {
                        m_userDisplayNames[uid] = dn;
                        // Push the new name into any views that have
                        // cached it: the message timeline, the member
                        // list, and (via voiceMembersChanged) the voice
                        // panel.
                        m_messageModel->refreshDisplayNames();
                        m_memberListModel->refreshDisplayNames();
                        emitVoiceMembersIfChanged();
                    }
                }
                if (roomId == m_activeRoomId) {
                    m_memberListModel->processEvent(event);
                }
            } else if (type == QString::fromUtf8(bsfchat::event_type::kRoomVoice)) {
                m_roomListModel->updateVoiceState(roomId, true);
            } else if (type == QString::fromUtf8(bsfchat::event_type::kCallMember)) {
                applyCallMemberEvent(roomId, event);
            } else if (type == QString::fromUtf8(bsfchat::event_type::kRoomType)) {
                QString rtype = js::qstr(event.content.data, "type");
                m_roomListModel->updateRoomType(roomId, rtype);
            } else if (type == QString::fromUtf8(bsfchat::event_type::kRoomCategory)) {
                QString parentId = js::qstr(event.content.data, "parent_id");
                m_roomListModel->updateParentId(roomId, parentId);
                int order = 0;
                if (event.content.data.contains("order")) {
                    order = js::int32(event.content.data, "order");
                }
                m_roomListModel->updateSortOrder(roomId, order);
            } else if (type == QString::fromUtf8(bsfchat::event_type::kServerInfo)) {
                QByteArray data = QByteArray::fromStdString(event.content.data.dump());
                applyServerInfoEvent(QJsonDocument::fromJson(data).object(),
                                     static_cast<qint64>(event.origin_server_ts));
            } else if (type == QString::fromUtf8(bsfchat::event_type::kServerRoles)) {
                QByteArray data = QByteArray::fromStdString(event.content.data.dump());
                applyServerRolesEvent(QJsonDocument::fromJson(data).object(),
                                      static_cast<qint64>(event.origin_server_ts));
            } else if (type == QString::fromUtf8(bsfchat::event_type::kMemberRoles)) {
                if (event.state_key.has_value()) {
                    QString targetUser = QString::fromStdString(*event.state_key);
                    QByteArray data = QByteArray::fromStdString(event.content.data.dump());
                    applyMemberRolesEvent(targetUser, QJsonDocument::fromJson(data).object(),
                                          static_cast<qint64>(event.origin_server_ts));
                }
            } else if (type == QString::fromUtf8(bsfchat::event_type::kChannelSettings)) {
                QByteArray data = QByteArray::fromStdString(event.content.data.dump());
                applyChannelSettingsEvent(roomId, QJsonDocument::fromJson(data).object(),
                                          static_cast<qint64>(event.origin_server_ts));
            } else if (type == QString::fromUtf8(bsfchat::event_type::kChannelPermissions)) {
                if (event.state_key.has_value()) {
                    QString key = QString::fromStdString(*event.state_key);
                    QByteArray data = QByteArray::fromStdString(event.content.data.dump());
                    applyChannelPermissionsEvent(roomId, key, QJsonDocument::fromJson(data).object(),
                                                 static_cast<qint64>(event.origin_server_ts));
                }
            } else if (type == QStringLiteral("m.room.power_levels")) {
                // Legacy: ignored for enforcement but kept for UI compat.
            }
            } catch (const std::exception& e) {
                bsfchat::client::logSkippedEvent(event, "sync state", e.what());
            } catch (...) {
                bsfchat::client::logSkippedEvent(event, "sync state");
            }
        }

        // Ensure room exists in the list
        m_roomListModel->ensureRoom(roomId);

        // Track whether any new message events arrived for the active room,
        // so we can bump the server's read marker forward without waiting for
        // the next time the user clicks the channel.
        bool activeRoomHadNewMessage = false;
        // Highest origin_server_ts among message events for the active room
        // in this sync batch. Used to advance the client-side lastReadTs in
        // step with the server-side read marker, so the cold-start
        // notification suppression below doesn't fire for events the
        // user has already seen in the live session.
        qint64 activeRoomNewestMsgTs = 0;
        // Highest message origin_server_ts in this batch from ANY sender, for
        // seeding a first-seen room's read marker after the loop.
        qint64 batchNewestMsgTs = 0;
        // Mentions of us seen arriving in THIS batch. Only used when the server
        // reports no highlight_count for the room — see the apply site below.
        int witnessedMentions = 0;

        // A `limited` timeline (a full sync: first launch, a since token the
        // server rejected, a re-login) starts after a gap. Appending it to
        // the held window would leave that gap inside a window the end of
        // this pass vouches for, so the batch starts the window over. If the
        // room is open on screen its rows have the same gap — and a stale
        // pagination cursor — so it is re-opened from the network instead.
        bool reloadActiveRoom = false;
        if (!m_hydratingFromCache && joinedRoom.timeline.limited) {
            m_timelines.forget(roomId);
            reloadActiveRoom = m_firstSyncProcessed && roomId == m_activeRoomId;
        }

        // Process timeline events
        for (const auto& event : joinedRoom.timeline.events) {
            // One malformed event is skipped and logged, not the rest of the
            // batch (util/EventGuard.h). Body deliberately not re-indented.
            try {
            QString type = QString::fromStdString(event.type);

            // State events in timeline
            if (type == QString::fromUtf8(bsfchat::event_type::kRoomName)) {
                QString name = js::qstr(event.content.data, "name");
                m_roomListModel->updateRoomName(roomId, name);
            } else if (type == QString::fromUtf8(bsfchat::event_type::kRoomMember)) {
                bsfchat::client::upsertMemberEvent(m_roomMembers[roomId], event);
                m_memberSnapshotsDirty = true;
                noteDirectMembership(roomId, event);
                if (roomId == m_activeRoomId) {
                    m_memberListModel->processEvent(event);
                }
            } else if (type == QString::fromUtf8(bsfchat::event_type::kRoomVoice)) {
                m_roomListModel->updateVoiceState(roomId, true);
            } else if (type == QString::fromUtf8(bsfchat::event_type::kCallMember)) {
                applyCallMemberEvent(roomId, event);
            } else if (type == QString::fromUtf8(bsfchat::event_type::kRoomType)) {
                QString rtype = js::qstr(event.content.data, "type");
                m_roomListModel->updateRoomType(roomId, rtype);
            } else if (type == QString::fromUtf8(bsfchat::event_type::kRoomCategory)) {
                QString parentId = js::qstr(event.content.data, "parent_id");
                m_roomListModel->updateParentId(roomId, parentId);
                int order = 0;
                if (event.content.data.contains("order")) {
                    order = js::int32(event.content.data, "order");
                }
                m_roomListModel->updateSortOrder(roomId, order);
            } else if (type == QString::fromUtf8(bsfchat::event_type::kServerInfo)) {
                QByteArray data = QByteArray::fromStdString(event.content.data.dump());
                applyServerInfoEvent(QJsonDocument::fromJson(data).object(),
                                     static_cast<qint64>(event.origin_server_ts));
            } else if (type == QString::fromUtf8(bsfchat::event_type::kServerRoles)) {
                QByteArray data = QByteArray::fromStdString(event.content.data.dump());
                applyServerRolesEvent(QJsonDocument::fromJson(data).object(),
                                      static_cast<qint64>(event.origin_server_ts));
            } else if (type == QString::fromUtf8(bsfchat::event_type::kMemberRoles)) {
                if (event.state_key.has_value()) {
                    QString targetUser = QString::fromStdString(*event.state_key);
                    QByteArray data = QByteArray::fromStdString(event.content.data.dump());
                    applyMemberRolesEvent(targetUser, QJsonDocument::fromJson(data).object(),
                                          static_cast<qint64>(event.origin_server_ts));
                }
            } else if (type == QString::fromUtf8(bsfchat::event_type::kChannelSettings)) {
                QByteArray data = QByteArray::fromStdString(event.content.data.dump());
                applyChannelSettingsEvent(roomId, QJsonDocument::fromJson(data).object(),
                                          static_cast<qint64>(event.origin_server_ts));
            } else if (type == QString::fromUtf8(bsfchat::event_type::kChannelPermissions)) {
                if (event.state_key.has_value()) {
                    QString key = QString::fromStdString(*event.state_key);
                    QByteArray data = QByteArray::fromStdString(event.content.data.dump());
                    applyChannelPermissionsEvent(roomId, key, QJsonDocument::fromJson(data).object(),
                                                 static_cast<qint64>(event.origin_server_ts));
                }
            } else if (type == QString::fromUtf8(bsfchat::event_type::kServerScreenShare)) {
                // A cap changed while we were connected arrives here, not in
                // the state section, and used to be ignored until a restart.
                QByteArray data = QByteArray::fromStdString(event.content.data.dump());
                applyScreenShareEvent(QJsonDocument::fromJson(data).object(),
                                      static_cast<qint64>(event.origin_server_ts));
            } else if (type == QStringLiteral("m.room.power_levels")) {
                // Legacy: ignored for enforcement.
            }

            // Update last message for room list
            if (type == QString::fromUtf8(bsfchat::event_type::kRoomMessage)) {
                QString body = js::qstr(event.content.data, "body");
                m_roomListModel->updateLastMessage(roomId, body, event.origin_server_ts);
                batchNewestMsgTs = std::max(batchNewestMsgTs,
                                            static_cast<qint64>(event.origin_server_ts));

                QString sender = QString::fromStdString(event.sender);
                // Presence heuristic: any message means the sender was
                // online at origin_server_ts. Later lookups compare
                // against now() vs the window.
                if (!sender.isEmpty()) {
                    // Only a value that actually moved counts as dirty: a
                    // re-delivered or out-of-order event whose timestamp is
                    // no newer than what we hold changes nothing visible.
                    const qint64 ts = static_cast<qint64>(event.origin_server_ts);
                    if (m_userLastActivityMs.value(sender, 0) != ts) {
                        m_userLastActivityMs[sender] = ts;
                        presenceDirty = true;
                    }
                }
                if (roomId == m_activeRoomId && sender != m_userId) {
                    activeRoomHadNewMessage = true;
                    const qint64 ts = static_cast<qint64>(event.origin_server_ts);
                    if (ts > activeRoomNewestMsgTs) activeRoomNewestMsgTs = ts;
                }

                // Fire messageReceived for notification-worthy inbound
                // messages: not from us, not an edit (m.replace), not a
                // reaction (kReaction is a different type entirely, so it
                // never reaches this branch — but we still guard the
                // replace case which *does* come through as m.room.message).
                bool isEdit = false;
                if (event.content.data.contains("m.relates_to")
                    && event.content.data["m.relates_to"].is_object()) {
                    const auto& rel = event.content.data["m.relates_to"];
                    if (js::str(rel, "rel_type") == "m.replace") {
                        isEdit = true;
                    }
                }
                if (sender != m_userId && !isEdit) {
                    // Prefer the cached global display name so the
                    // notification matches what the user sees in chat;
                    // fall back to the localpart of the mxid.
                    QString displayName = m_userDisplayNames.value(sender);
                    if (displayName.isEmpty()) {
                        displayName = sender;
                        if (displayName.startsWith('@')) {
                            int colon = displayName.indexOf(':');
                            if (colon > 0) displayName = displayName.mid(1, colon - 1);
                        }
                    }
                    QString eventId = QString::fromStdString(event.event_id);
                    // Check m.mentions.user_ids for an explicit @-mention
                    // targeting the current user. NotificationManager uses
                    // this to bypass the "skip if focused" rule — if you
                    // were mentioned, you want to know even if the window
                    // is in the foreground.
                    //
                    // Read through MessageModel::notifiedMentions, not off the
                    // content: a catch-up /sync or a backfill hands us the
                    // server-reconciled form of an edited message, whose
                    // content is the EDIT's. The server files no mention row
                    // and no push for an m.replace, so counting those would
                    // badge and toast for a ping that was never sent — and
                    // would do it on relaunch only, which is the worst kind of
                    // inconsistency to debug. Same rule as the highlight.
                    bool mentionsMe = false;
                    {
                        const auto& m = MessageModel::notifiedMentions(event);
                        if (m.contains("user_ids") && m["user_ids"].is_array()) {
                            for (const auto& u : m["user_ids"]) {
                                if (u.is_string()
                                    && QString::fromStdString(u.get<std::string>())
                                       == m_userId) {
                                    mentionsMe = true;
                                    break;
                                }
                            }
                        }
                        // m.mentions.room — an @room broadcast names everyone
                        // in the channel, so it counts as a mention of us.
                        if (m.contains("room") && m["room"].is_boolean()
                            && m["room"].get<bool>()) {
                            mentionsMe = true;
                        }
                        // A role mention names every holder, so it is a mention
                        // of us if we hold one of them. Same resolver the
                        // timeline highlight uses, so the toast and the pill
                        // can never disagree about the same message — and it
                        // applies the mentionable / MENTION_EVERYONE rule, so a
                        // locked role does not toast.
                        const std::string kRoleKey(bsfchat::mention::kRoleIdsKey);
                        if (!mentionsMe && m.contains(kRoleKey)
                            && m[kRoleKey].is_array()) {
                            QStringList roleIds;
                            for (const auto& r : m[kRoleKey]) {
                                if (r.is_string()) {
                                    roleIds.append(
                                        QString::fromStdString(r.get<std::string>()));
                                }
                            }
                            const auto roomId = QString::fromStdString(event.room_id);
                            for (const auto& role :
                                 resolveRoleMentions(roleIds, sender, roomId)) {
                                if (role.includesMe) { mentionsMe = true; break; }
                            }
                        }
                    }
                    // Suppress notifications for events the user has
                    // already read in this room. Without this guard,
                    // cold-start /sync (which catches us up since the
                    // persisted next_batch token) fires a notification
                    // for every event in the catch-up batch — including
                    // ones the user already read in a previous session
                    // or on another device. lastReadTs is advanced both
                    // on room-switch (setActiveRoom) and below when
                    // sync sees new events for the currently-active
                    // room, so the live-message path stays unaffected.
                    //
                    // The lastReadTs check alone is NOT enough: it only
                    // advances for rooms the user has opened, so every
                    // never-visited channel sits at readTs=0 and the
                    // whole catch-up batch toasts on every launch — a
                    // notification per historical message per channel.
                    // Gate on m_firstSyncProcessed too: the first sync
                    // of a session is catch-up by definition, and what
                    // the user missed is already conveyed by unread
                    // badges. Toasts are for messages that arrive live.
                    const qint64 eventTs = static_cast<qint64>(event.origin_server_ts);
                    const qint64 readTs = m_settings ? m_settings->lastReadTs(roomId) : 0;
                    if (m_firstSyncProcessed && !m_catchUpSyncPending && eventTs > readTs) {
                        emit messageReceived(roomId, displayName, body, eventId,
                                             mentionsMe);
                    }
                    // Mention badge — LEGACY FALLBACK ONLY. Applied below, and
                    // only when this sync carried no
                    // unread_notifications.highlight_count for the room (old
                    // server, or a cache-hydration replay). Counting witnessed
                    // arrivals can only ever under-report: a session that
                    // resumed from a persisted sync token cannot see mentions
                    // older than its resume token.
                    //
                    // Deliberately NOT gated on m_firstSyncProcessed: a badge is
                    // a persistent "there is something here for you" marker, so
                    // a mention the user missed while offline should still be
                    // flagged — unlike a toast, which is only ever for live
                    // traffic.
                    //
                    // It IS gated on m_hydratingFromCache: the cached snapshot
                    // and the catch-up sync that follows it both carry the same
                    // events, and counting a mention on each pass would double
                    // the badge on every launch.
                    if (mentionsMe && !m_hydratingFromCache && eventTs > readTs
                        && roomId != m_activeRoomId) {
                        ++witnessedMentions;
                    }
                }
            }

            // Inbound call signalling. It goes to the SESSION, not
            // straight to the engine: for the whole TURN round trip of a
            // join there is no engine yet, and the old
            // `m_voiceEngine != nullptr` gate here silently dropped
            // everything that arrived in that window — V-C1, ~35 s of
            // silence for every pair where the joiner has the greater
            // user id. The session buffers those and replays them the
            // moment the engine exists, drops invites older than the
            // session (V-M1), and passes everything else straight
            // through.
            if (m_voiceSession && roomId == m_voiceSession->roomId()) {
                const QString sender = QString::fromStdString(event.sender);
                const bool isSignalling =
                    type.startsWith(QLatin1String("m.call."))
                    || type == QString::fromUtf8(bsfchat::event_type::kCallNegotiate);
                if (sender != m_userId && isSignalling) {
                    CallSignal signal;
                    signal.type = type;
                    signal.sender = sender;
                    signal.roomId = roomId;
                    signal.originServerTs = static_cast<qint64>(event.origin_server_ts);
                    signal.payload = QByteArray::fromStdString(event.content.data.dump());
                    m_voiceSession->routeInboundSignal(signal);
                }
            }

            // Keep the newest slice of EVERY room, not just the open one:
            // that is what makes the next channel switch instant instead of
            // a round trip (store/RoomTimelineCache.h). Skipped while
            // replaying the on-disk snapshot, which carries state only.
            if (!m_hydratingFromCache) m_timelines.appendLive(roomId, event);

            // Add messages to active room's message model
            if (roomId == m_activeRoomId && !reloadActiveRoom) {
                m_messageModel->appendEvent(event, m_userId);
            }
            } catch (const std::exception& e) {
                bsfchat::client::logSkippedEvent(event, "sync timeline", e.what());
            } catch (...) {
                bsfchat::client::logSkippedEvent(event, "sync timeline");
            }
        }

        if (reloadActiveRoom) {
            m_messageModel->clear();
            requestHistoryFill(bsfchat::client::HistoryFillKind::Open,
                               bsfchat::client::kHistoryFirstPageLimit);
        }

        // First sight of this room: give it a read marker, or the channel
        // list's unread dot can never light for it (the dot needs something
        // to compare against, and the marker was otherwise only ever written
        // by opening the room). What "first sight" is worth depends on the
        // batch — see core/ReadState.h. A resumed session's first sync is
        // incremental, so a room that first appears there is new to us, not
        // history. Deliberately AFTER the timeline loop: the notification and
        // mention gates above must still see this batch against the marker
        // as it stood before.
        if (m_settings) {
            const bool baselineBatch = m_hydratingFromCache
                || (!m_firstSyncProcessed && !m_resumedFromCache);
            m_settings->seedLastReadTs(
                roomId, bsfchat::client::readSeedFor(baselineBatch, batchNewestMsgTs));
        }

        // Apply server-authoritative unread count. The server already accounts
        // for the read marker, sender-is-self filtering, and backfill — so we
        // just mirror whatever it tells us. Except for the room actually on
        // screen (isViewingRoom), which is read as it arrives, and a batch the
        // view has already marked read while it landed (MessageView marks rows
        // read as they arrive at the end of the list) — the count in this
        // response predates that marker. See core/ReadState.h.
        const bool viewingRoom = isViewingRoom(roomId);
        const bool readLocally = roomId == m_activeRoomId && activeRoomHadNewMessage
            && activeRoomNewestMsgTs > 0
            && m_sentReadMarkerTs.value(roomId, 0) >= activeRoomNewestMsgTs;
        const auto unread = bsfchat::client::syncUnreadUpdate(
            viewingRoom, readLocally, joinedRoom.unread_count);
        switch (unread.action) {
        case bsfchat::client::SyncUnreadUpdate::Action::MarkRead:
            m_roomListModel->setUnreadCount(roomId, 0);
            // Through markRoomRead, so the server marker, the local cursor
            // the notification filter reads, and the dedupe advance together.
            if (activeRoomHadNewMessage && activeRoomNewestMsgTs > 0)
                markRoomRead(roomId, activeRoomNewestMsgTs);
            break;
        case bsfchat::client::SyncUnreadUpdate::Action::Set:
            m_roomListModel->setUnreadCount(roomId, unread.value);
            break;
        case bsfchat::client::SyncUnreadUpdate::Action::Keep:
            break;
        }

        // Mention badge, from unread_notifications.highlight_count.
        //
        // The server counts mention rows past the SERVER-side read marker, so it
        // sees mentions this client never witnessed arriving — which is exactly
        // the gap the old witnessed-arrivals counter had: a session resuming
        // from a persisted sync token gets no timeline events for anything older
        // than its token, so it under-reported every mention from while it was
        // offline.
        //
        // Because the value is ABSOLUTE it needs no m_hydratingFromCache gate:
        // re-applying the same count is a no-op, unlike an increment. (The cache
        // snapshot doesn't persist highlight_count anyway, so a hydration replay
        // falls through to the Increment branch with witnessedMentions pinned at
        // 0 by the gate in the loop above — i.e. hydration changes nothing and
        // the first real sync sets the true count.)
        //
        // The three-way choice lives in mentionBadgeUpdate() so it can be tested
        // without a server; see util/MentionBadge.h.
        const auto badge = bsfchat::client::mentionBadgeUpdate(
            viewingRoom || readLocally, joinedRoom.highlight_count, witnessedMentions);
        switch (badge.action) {
        case bsfchat::client::MentionBadgeUpdate::Action::SetAbsolute:
            m_roomListModel->setMentionCount(roomId, badge.value);
            break;
        case bsfchat::client::MentionBadgeUpdate::Action::Increment:
            m_roomListModel->incrementMentionCount(roomId, badge.value);
            break;
        case bsfchat::client::MentionBadgeUpdate::Action::None:
            break;
        }

        // Process ephemeral typing events for EVERY joined room so the
        // sidebar can show a typing indicator on non-active channels.
        // Each typing event is an authoritative snapshot — empty
        // user_ids means "everyone stopped." We only record and emit
        // the set here; the display string for the active-room bar
        // is rebuilt below from m_roomTyping[m_activeRoomId].
        if (joinedRoom.ephemeral.has_value()) {
            for (const auto& event : joinedRoom.ephemeral->events) {
                try {
                if (event.type != std::string(bsfchat::event_type::kTyping)) continue;
                QStringList users;
                for (const auto& uid : js::array(event.content.data, "user_ids")) {
                    if (!uid.is_string()) continue;
                    QString usrId = QString::fromStdString(uid.get<std::string>());
                    if (usrId != m_userId) users.append(usrId);
                }
                if (bsfchat::client::noteTyping(m_roomTyping, m_roomTypingSeenMs, roomId,
                                                users, QDateTime::currentMSecsSinceEpoch())) {
                    ++m_typingGeneration;
                    emit roomTypingChanged();
                }
                } catch (const std::exception& e) {
                    bsfchat::client::logSkippedEvent(event, "sync ephemeral", e.what());
                } catch (...) {
                    bsfchat::client::logSkippedEvent(event, "sync ephemeral");
                }
            }
        }
    }

    // Servers that never send an empty typing list (see util/TypingExpiry.h)
    // are covered by expiring entries here.
    if (!m_roomTyping.isEmpty() && !m_typingExpiryTimer->isActive())
        m_typingExpiryTimer->start();
    refreshTypingDisplay();

    // Update active room name/topic after processing
    if (!m_activeRoomId.isEmpty()) {
        QString newName = m_roomListModel->roomDisplayName(m_activeRoomId);
        if (newName != m_activeRoomName) {
            m_activeRoomName = newName;
            emit activeRoomNameChanged();
        }
        QString newTopic = m_roomListModel->roomTopic(m_activeRoomId);
        if (newTopic != m_activeRoomTopic) {
            m_activeRoomTopic = newTopic;
            emit activeRoomTopicChanged();
        }
    }

    // Rebuild categorized rooms after sync processing. This is what publishes
    // the voice rosters folded in above — m_categorizedRooms is a snapshot,
    // so anything that mutates RoomListModel outside a sync pass has to
    // rebuild it or the sidebar keeps rendering the previous batch's numbers.
    rebuildCategorizedRooms();

    // One presence tick for the whole sync pass (U-H8).
    if (presenceDirty) emit presenceChanged();

    // Republish the other snapshot lists, each only if it actually moved.
    // The DM section's order, typing dots and presence all ride on
    // directRoomsChanged, and nothing but a sync pass knows they changed.
    refreshDirectRooms();
    refreshMemberSnapshots();

    // Recalculate global hasUnread flag from the authoritative per-room counts.
    refreshUnreadState();

    // First sync of a session. Replaying the local snapshot doesn't count:
    // m_firstSyncProcessed is also what suppresses notifications for the
    // catch-up batch, and letting a replay consume it would make the first
    // real sync look like live traffic and toast every message the user
    // missed — the exact wall of toasts caae92d removed.
    if (!m_firstSyncProcessed && !m_hydratingFromCache) {
        // On a genuine initial sync the server returns every room we can
        // see, so anything locally cached and absent here is a room we lost
        // VIEW_CHANNEL on (or were removed from) while offline.
        //
        // An incremental sync's room set is a *delta*, not the world, so the
        // same reasoning applied to a resumed session would delete every
        // room that merely had no new events. Rooms we lost access to
        // instead linger until the snapshot ages out and we full-sync again.
        if (!m_resumedFromCache) {
            QSet<QString> visible;
            for (const auto& [roomIdStr, _unused] : response.rooms.join) {
                visible.insert(QString::fromStdString(roomIdStr));
            }
            QStringList gone;
            for (const QString& id : sidebarRoomIds())
                if (!visible.contains(id)) gone.append(id);
            if (!gone.isEmpty()) dropRoomsGoneForMe(gone, RoomGoneCause::Server);
        }
        m_firstSyncProcessed = true;
        // Tells QML the empty room list is now an ANSWER rather than the
        // absence of one. See the property's comment in the header.
        emit initialSyncCompleteChanged();
    }

    if (!m_hydratingFromCache) m_catchUpSyncPending = false;

    // A restore that had to wait for the channel list gets another go now that
    // this batch (and, on the first pass, the prune above) has been folded in.
    // Deliberately AFTER m_firstSyncProcessed flips: that flag is what lets
    // restoreLastTextRoom tell "the remembered channel is gone" from "it
    // hasn't arrived yet", and running before it would cost an extra sync
    // round trip on every launch whose remembered channel was deleted.
    // Self-disarming — the no-op guard clears the flag once a channel is open.
    if (m_pendingRoomRestore) restoreLastTextRoom();

    // Every held window is now current at the head of its room — see the
    // freshness rule in store/RoomTimelineCache.h. This is the ONLY thing
    // that makes a cached window safe to replay, so it stays at the very end
    // of the pass, after the batch has actually been folded in.
    if (!m_hydratingFromCache) m_timelines.markFresh();

    // Snapshot this sync for the next launch. Skipped while replaying, both
    // because it would be a no-op write and because the replay carries no
    // next_batch to record.
    if (!m_hydratingFromCache) {
        m_cache->recordSync(response);
        // recordSync dropped the stored window of every room this batch added
        // to; make sure the next switch away from it writes one again.
        for (const auto& [roomIdStr, joinedRoom] : response.rooms.join) {
            for (const auto& event : joinedRoom.timeline.events) {
                if (!bsfchat::client::RoomTimelineCache::cacheable(event)) continue;
                m_persistedTimelineGen.remove(QString::fromStdString(roomIdStr));
                break;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Permissions / roles: typed caches + Q_INVOKABLE queries
// ---------------------------------------------------------------------------

namespace {
quint64 parseHexFlags(const QString& s) {
    QString v = s;
    if (v.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)) v = v.mid(2);
    bool ok = false;
    quint64 out = v.toULongLong(&ok, 16);
    return ok ? out : 0;
}
quint64 parseFlagsValue(const QJsonValue& v) {
    if (v.isString()) return parseHexFlags(v.toString());
    if (v.isDouble()) return static_cast<quint64>(v.toDouble());
    return 0;
}
} // namespace

void ServerConnection::applyServerRolesEvent(const QJsonObject& content, qint64 originMs,
                                             bool force)
{
    // Our own write is in flight: record, do not show (PendingWrite).
    if (!force && deferToPendingWrite(
            pendingWriteKey(QString::fromUtf8(bsfchat::event_type::kServerRoles), QString(),
                            QString()),
            content, originMs))
        return;
    // Stale-event guard — see header comment. A sync reply can return
    // multiple server.roles events across rooms; only the newest (by
    // origin_server_ts, which the server assigns monotonically) wins.
    if (originMs > 0 && originMs < m_serverRolesTs) return;

    auto rolesArr = content.value("roles").toArray();

    // Parse into a temporary vector first so we can decide whether to adopt
    // it. Legacy server.roles events (written by old room-creation code on
    // category rooms) have {name, level, color} shape with no permissions
    // field — they parse fine but every role comes out with permissions=0.
    // If we naively let those overwrite m_roles whenever sync happens to
    // return them after the real event, every user loses every permission.
    QVector<RoleInfo> parsed;
    parsed.reserve(rolesArr.size());
    bool any_perms = false;
    bool any_id = false;
    for (const auto& v : rolesArr) {
        auto o = v.toObject();
        RoleInfo r;
        r.id = o.value("id").toString();
        if (r.id.isEmpty()) r.id = o.value("name").toString();
        r.name = o.value("name").toString();
        r.color = o.value("color").toString();
        r.position = o.value("position").toInt(0);
        r.permissions = parseFlagsValue(o.value("permissions"));
        r.mentionable = o.value("mentionable").toBool(false);
        r.hoist = o.value("hoist").toBool(false);
        r.selfAssignable = o.value("self_assignable").toBool(false);
        if (r.permissions != 0) any_perms = true;
        if (o.contains("id")) any_id = true;
        parsed.append(r);
    }

    // A "real" (new-schema) event has at least one non-zero permission
    // bitfield or at least one role carrying an explicit "id" field. Legacy
    // events (just {name, level, color}) have neither. If we already hold a
    // real set of roles, refuse to be clobbered by a legacy one — sync
    // returns events in whatever order the map iterates, and losing that
    // race means every user effectively loses every permission.
    const bool incoming_is_real = any_perms || any_id;
    bool current_is_real = false;
    for (const auto& r : m_roles) {
        if (r.permissions != 0) { current_is_real = true; break; }
    }
    if (current_is_real && !incoming_is_real && !force) {
        return;
    }

    m_roles = std::move(parsed);
    m_serverRoles = rolesArr;
    if (originMs > 0) m_serverRolesTs = originMs;
    emit serverRolesChanged();
    ++m_permissionsGeneration;
    emit permissionsChanged();
}

void ServerConnection::applyMemberRolesEvent(const QString& userId, const QJsonObject& content,
                                              qint64 originMs)
{
    QStringList ids;
    auto arr = content.value("role_ids").toArray();
    for (const auto& v : arr) ids.append(v.toString());

    // Latest-wins guard. Without this, a sync that returns member.roles
    // events for `userId` from multiple rooms (e.g. historical assignments
    // in different channels) landed in whatever order the outer loop
    // iterated rooms — which meant a fresh "admin" write could be silently
    // clobbered by a stale "@everyone-only" event from another room.
    if (originMs > 0 && originMs < m_memberRolesTs.value(userId, 0)) return;

    m_memberRoles[userId] = ids;
    if (originMs > 0) m_memberRolesTs[userId] = originMs;

    // A successful round-trip invalidates any pending optimistic undo for
    // this user — the server has accepted the write and this is its echo.
    m_pendingStateUndo.remove(QStringLiteral("bsfchat.member.roles|") + userId);
    emit serverRolesChanged();
    ++m_permissionsGeneration;
    emit permissionsChanged();
}

void ServerConnection::applyChannelPermissionsEvent(const QString& roomId, const QString& stateKey,
                                                    const QJsonObject& content, qint64 originMs)
{
    if (originMs > 0
        && deferToPendingWrite(
               pendingWriteKey(QString::fromUtf8(bsfchat::event_type::kChannelPermissions),
                               stateKey, roomId),
               content, originMs))
        return;
    auto key = qMakePair(roomId, stateKey);
    if (originMs > 0 && originMs < m_channelOverrideTs.value(key, 0)) return;

    Override ov;
    ov.targetKey = stateKey;
    ov.allow = parseFlagsValue(content.value("allow"));
    ov.deny = parseFlagsValue(content.value("deny"));
    if (originMs > 0) m_channelOverrideTs[key] = originMs;

    auto& list = m_channelOverrides[roomId];
    // Replace any existing entry with the same target key. Falls through to
    // the notify below rather than returning: editing or clearing an
    // override used to change permissions without permissionsChanged, so
    // nothing bound to them updated until the next channel switch (U-7).
    bool replaced = false;
    for (int i = 0; i < list.size(); ++i) {
        if (list[i].targetKey == stateKey) {
            if (ov.allow == 0 && ov.deny == 0) {
                list.removeAt(i);
            } else {
                list[i] = ov;
            }
            replaced = true;
            break;
        }
    }
    if (!replaced && (ov.allow != 0 || ov.deny != 0)) list.append(ov);
    emit serverRolesChanged();
    ++m_permissionsGeneration;
    emit permissionsChanged();
}

void ServerConnection::applyChannelSettingsEvent(const QString& roomId, const QJsonObject& content,
                                                  qint64 originMs)
{
    if (originMs > 0 && originMs < m_channelSettingsTs.value(roomId, 0)) return;
    m_channelSlowmode[roomId] = content.value("slowmode_seconds").toInt(0);
    if (originMs > 0) m_channelSettingsTs[roomId] = originMs;
    emit serverRolesChanged();
    ++m_permissionsGeneration;
    emit permissionsChanged();
}

// Server identity and screen-share caps are server-wide documents, so the
// same rule as server roles: the newest copy wins whichever room carried it
// (an older copy in another room, or a replay after a restart, used to
// overwrite a newer one depending on iteration order).
void ServerConnection::applyServerInfoEvent(const QJsonObject& content, qint64 originMs)
{
    if (originMs > 0
        && deferToPendingWrite(pendingWriteKey(QString::fromUtf8(bsfchat::event_type::kServerInfo),
                                               QString(), QString()),
                               content, originMs))
        return;
    if (originMs > 0 && originMs < m_serverInfoTs) return;
    if (originMs > 0) m_serverInfoTs = originMs;
    const QString name = content.value(QStringLiteral("name")).toString();
    if (name != m_serverName) {
        m_serverName = name;
        emit serverNameChanged();
    }
    const QString mxc = content.value(QStringLiteral("avatar")).toString();
    if (mxc != m_serverAvatarMxc) {
        m_serverAvatarMxc = mxc;
        m_serverAvatarUrl = mxc.isEmpty() ? QString()
            : m_messageModel->resolveMediaUrl(mxc);
        emit serverAvatarUrlChanged();
    }
}

void ServerConnection::applyScreenShareEvent(const QJsonObject& content, qint64 originMs)
{
    if (originMs > 0
        && deferToPendingWrite(
               pendingWriteKey(QString::fromUtf8(bsfchat::event_type::kServerScreenShare),
                               QString(), QString()),
               content, originMs))
        return;
    if (originMs > 0 && originMs < m_screenShareTs) return;
    if (originMs > 0) m_screenShareTs = originMs;
    auto intOr = [&](const char* k, int dflt) {
        // Same reading as js::int32: any number, truncated and clamped.
        const QJsonValue v = content.value(QLatin1String(k));
        if (!v.isDouble() || std::isnan(v.toDouble())) return dflt;
        return static_cast<int>(std::clamp(v.toDouble(),
                                           double(std::numeric_limits<int>::min()),
                                           double(std::numeric_limits<int>::max())));
    };
    const int q = std::clamp(intOr("max_quality", 3), 0, 3);
    if (q != m_maxScreenShareQuality) {
        m_maxScreenShareQuality = q;
        emit maxScreenShareQualityChanged();
    }
    // New explicit policy fields. Sentinel values (-1) mean "no cap"; the
    // client applies them as INT_MAX-equivalents during clamping.
    const int maxFps = intOr("max_fps", -1);
    const int maxWidth = intOr("max_width", -1);
    const int maxJpeg = intOr("max_jpeg_quality", -1);
    const int maxKbps = intOr("max_bitrate_kbps", -1);
    const QJsonValue lossless = content.value(QStringLiteral("allow_lossless"));
    const bool allowLossless = lossless.isBool() ? lossless.toBool()
                             : lossless.isDouble() ? lossless.toDouble() != 0.0 : true;
    if (maxFps != m_maxScreenShareFps
        || maxWidth != m_maxScreenShareWidth
        || maxJpeg != m_maxScreenShareJpeg
        || maxKbps != m_maxScreenShareBitrate
        || allowLossless != m_allowLossless) {
        m_maxScreenShareFps = maxFps;
        m_maxScreenShareWidth = maxWidth;
        m_maxScreenShareJpeg = maxJpeg;
        m_maxScreenShareBitrate = maxKbps;
        m_allowLossless = allowLossless;
        emit maxScreenSharePolicyChanged();
    }
}

namespace permmath = bsfchat::permmath;

quint64 ServerConnection::permissionsFor(const QString& userId,
                                         const QString& roomId) const
{
    // The algorithm itself lives in util/PermissionMath so it can be unit
    // tested; this function only adapts our stored shapes to it. See
    // server/src/auth/Permissions.cpp for the authority it mirrors.
    QVector<permmath::Role> roles;
    roles.reserve(m_roles.size());
    for (const auto& r : m_roles) {
        roles.append(permmath::Role{r.id, r.position, r.permissions});
    }

    QVector<permmath::Override> overrides;
    auto it = m_channelOverrides.find(roomId);
    if (it != m_channelOverrides.end()) {
        overrides.reserve(it.value().size());
        for (const auto& ov : it.value()) {
            overrides.append(permmath::Override{ov.targetKey, ov.allow, ov.deny});
        }
    }

    // An empty roomId is a SERVER-SCOPE question — "may I create a channel?" —
    // and must be answered without channel overrides, matching the server.
    const QVector<permmath::Override>* scope =
        roomId.isEmpty() ? nullptr : &overrides;

    return permmath::effectivePermissions(roles, m_memberRoles.value(userId),
                                          userId, scope);
}

quint64 ServerConnection::myPermissions(const QString& roomId) const
{
    return permissionsFor(m_userId, roomId);
}

// Which of the roles an event named actually notified somebody.
//
// This re-derives the server's rule, which is normally the wrong thing for a
// client to do. It is right here for one reason: the alternative is worse. The
// server records role mentions as a single opaque sentinel row and does not
// echo the decision back on the event, so the only ways for the client to know
// are to re-derive it from state it already holds (this) or to have the server
// annotate every timeline event with a per-event mention join (a query per
// event on every sync, to change how a span is coloured). The inputs here —
// the role table, the sender's assignment, the channel overrides — are the same
// state events the server computed from, and every one of them is already
// cached for the permission gating the UI does anyway.
//
// It is also safe to be wrong in one direction and only one. Getting this
// wrong cannot notify anybody or fail to notify anybody: the badge, the unread
// highlight and the push all come from the server. The blast radius is whether
// a span is a pill or plain text. So where the client lacks state — most often
// a sender whose bsfchat.member.roles has not arrived — it falls through to
// "not permitted" and renders plain text, which understates rather than
// inventing a ping.
QVector<bsfchat::client::RoleMentionTarget> ServerConnection::resolveRoleMentions(
    const QStringList& roleIds, const QString& sender, const QString& roomId) const
{
    QVector<bsfchat::client::RoleMentionTarget> out;
    if (roleIds.isEmpty()) return out;

    // The override half of the rule. Evaluated once, for the SENDER — not for
    // the reader, who has no say in what the sender was allowed to do.
    const bool senderMayMentionAny =
        (permissionsFor(sender, roomId) & permmath::kMentionEveryone) != 0;

    const QStringList myRoles = m_memberRoles.value(m_userId);

    for (const QString& roleId : roleIds) {
        // @everyone is never a role mention — the server refuses to record one,
        // so rendering a pill for it would promise a ping that did not happen.
        if (roleId == QLatin1String(permmath::kEveryoneRoleId)) continue;

        const RoleInfo* def = nullptr;
        for (const auto& r : m_roles) {
            if (r.id == roleId) { def = &r; break; }
        }
        if (!def) continue;                                      // no such role
        if (!def->mentionable && !senderMayMentionAny) continue; // the gate

        out.append({def->id, def->name, def->color, myRoles.contains(roleId)});
    }
    return out;
}

// Whether this user may create channels and categories. The server evaluates
// MANAGE_CHANNELS at SERVER scope for creation (RoomHandler::handle_create_room)
// precisely so a per-channel grant cannot be used to add channels, so the
// affordance has to ask the same question — passing a room id here would light
// up "+ Add channel" for someone the server then refuses.
bool ServerConnection::canCreateChannels() const {
    return (myPermissions(QString()) & permmath::kManageChannels) != 0;
}

bool ServerConnection::canSend(const QString& roomId) const {
    return (myPermissions(roomId) & 0x2ULL) != 0; // SEND_MESSAGES
}
bool ServerConnection::canAttach(const QString& roomId) const {
    return (myPermissions(roomId) & 0x4ULL) != 0; // ATTACH_FILES
}
bool ServerConnection::canEmbed(const QString& roomId) const {
    return (myPermissions(roomId) & 0x8ULL) != 0; // EMBED_LINKS
}
bool ServerConnection::canManageChannel(const QString& roomId) const {
    return (myPermissions(roomId) & 0x20ULL) != 0; // MANAGE_CHANNELS
}
bool ServerConnection::canManageRoles(const QString& roomId) const {
    return (myPermissions(roomId) & 0x40ULL) != 0; // MANAGE_ROLES
}
bool ServerConnection::canCreatePrivateChannel() const {
    // A server that hides the channel itself needs nothing beyond what
    // creating it needs. An older one (or one that does not say) takes a
    // second write, the @everyone override, which needs MANAGE_ROLES — and a
    // refused one deletes the channel again, so do not offer it.
    if (m_client->serverCreatesPrivateChannels()) return true;
    return canManageRoles(QString());
}
bool ServerConnection::canAssignRole(const QString& roleId) const {
    if ((myPermissions(QString()) & bsfchat::permission::kAdministrator) != 0) return true;
    int mine = 0;
    for (const QString& id : m_memberRoles.value(m_userId)) {
        for (const auto& r : m_roles)
            if (r.id == id && !r.selfAssignable && r.position > mine) mine = r.position;
    }
    for (const auto& r : m_roles)
        if (r.id == roleId) return r.position < mine;
    return false;
}
// Kicking and banning are SERVER-wide capabilities, like channel creation: the
// server evaluates both at server scope (RoomHandler::handle_kick / handle_ban /
// handle_unban) so a per-channel override cannot hand out or take away
// moderation power. The `roomId` parameter is therefore deliberately ignored —
// it is kept so the QML call sites and the other can* predicates stay uniform.
// Honouring it would let a stray channel override disagree with the server in
// both directions: hiding the moderation UI in a channel where the kick would
// have succeeded, or offering it where the server will answer 403.
bool ServerConnection::canKick(const QString&) const {
    return (myPermissions(QString()) & 0x80ULL) != 0; // KICK_MEMBERS
}
bool ServerConnection::canBan(const QString&) const {
    return (myPermissions(QString()) & 0x100ULL) != 0; // BAN_MEMBERS
}
bool ServerConnection::canManageMessages(const QString& roomId) const {
    return (myPermissions(roomId) & 0x10ULL) != 0; // MANAGE_MESSAGES
}
// Both nickname questions are asked at SERVER scope (empty room id) because a
// nickname is one value for the whole server — see ProfileHandler, which
// evaluates them with no room for the same reason.
bool ServerConnection::canChangeNickname() const {
    return (myPermissions(QString()) & permmath::kChangeNickname) != 0;
}
bool ServerConnection::canManageNicknames() const {
    return (myPermissions(QString()) & permmath::kManageNicknames) != 0;
}
// Also SERVER scope, for the same reason. myPermissions() already folds in the
// ADMINISTRATOR short-circuit, so an admin needs no separate check here and
// the dialog does not have to ask two questions.
bool ServerConnection::canManageBots() const {
    return (myPermissions(QString()) & permmath::kManageBots) != 0;
}
bool ServerConnection::canManageServer() const {
    return (myPermissions(QString()) & permmath::kManageServer) != 0;
}
// Server scope, deliberately: every page in that modal is server-wide, so
// asking with a channel's overrides folded in would open a dialog whose every
// write the server then refuses — the same trap the bot and nickname
// accessors above are commented for.
bool ServerConnection::canOpenServerSettings() const {
    return permmath::opensServerSettings(myPermissions(QString()));
}

// ── Bot identity ──────────────────────────────────────────────────────────

bool ServerConnection::isBot(const QString& userId) const {
    return m_botUserIds.contains(userId);
}

void ServerConnection::recordBotFlag(const QString& userId, bool isBot)
{
    // ADDITIVE ONLY. A false is not a retraction and is deliberately dropped
    // on the floor rather than removing an entry.
    //
    // The server derives the flag from the user id, so an id that is a bot's
    // is a bot's for as long as it exists — there is no event that means "no
    // longer a bot", and deactivating a bot does not make it one (its old
    // messages were still written by a bot and keep their badge). Against
    // that, a removal branch would turn any single path that forgot to carry
    // the key into a bot silently losing its badge everywhere, from one
    // stray event. The upside is hypothetical; the downside is a whole class
    // of bug. A reconnect clears the set outright, which covers the only
    // case where a stale entry could actually be wrong.
    if (userId.isEmpty() || !isBot) return;
    if (!m_botUserIds.contains(userId)) {
        m_botUserIds.insert(userId);
        // MessageModel stamps the flag onto its rows, so it needs telling.
        // The member list does not: the member event that brought this fact
        // is the same one that built or repainted its row.
        m_messageModel->refreshBotFlags();
        ++m_botFlagsGeneration;
        emit botFlagsChanged();
    }
}

int ServerConnection::channelSlowmode(const QString& roomId) const {
    return m_channelSlowmode.value(roomId, 0);
}

void ServerConnection::setMemberRoles(const QString& userId, const QStringList& roleIds) {
    // Write to the first room we have sync'd state for. The server's
    // member.roles lookup is keyed on state_key (= userId) and reads the
    // latest-by-stream-position across every room, so the destination room
    // only needs to be one we're a member of with MANAGE_ROLES — it doesn't
    // have to "own" the user.
    QString targetRoom;
    for (int i = 0; i < m_roomListModel->rowCount(); ++i) {
        targetRoom = m_roomListModel->data(m_roomListModel->index(i),
            RoomListModel::RoomIdRole).toString();
        if (!targetRoom.isEmpty()) break;
    }
    if (targetRoom.isEmpty()) return;

    // Optimistic update — the UI should reflect the change immediately so
    // the role checkboxes and "assigned roles" chips don't look like they
    // silently failed while we wait for the sync round-trip. If the server
    // rejects the write, the stateEventError handler pops m_pendingStateUndo
    // and restores the prior value.
    const QString undoKey = QStringLiteral("bsfchat.member.roles|") + userId;
    QStringList previous = m_memberRoles.value(userId);
    m_memberRoles[userId] = roleIds;
    ++m_permissionsGeneration;
    emit permissionsChanged();
    emit serverRolesChanged();

    m_pendingStateUndo[undoKey] = [this, userId, previous]() {
        if (previous.isEmpty()) m_memberRoles.remove(userId);
        else m_memberRoles[userId] = previous;
        ++m_permissionsGeneration;
        emit permissionsChanged();
        emit serverRolesChanged();
    };

    m_client->setMemberRoles(targetRoom, userId, roleIds);
}

QStringList ServerConnection::memberRoles(const QString& userId) const {
    return m_memberRoles.value(userId);
}

void ServerConnection::refreshSelfRoles() {
    if (!m_selfRoleModel) return;
    // m_serverRoles is the raw role document as it came off the wire, which is
    // what the picker wants: it needs `self_assignable` and the permission
    // bitfield, and RoleInfo drops neither but is not exposed to QML. The held
    // list is our own and only our own — there is no "view somebody else's
    // opt-ins" here, by design.
    m_selfRoleModel->setServerState(m_serverRoles, m_memberRoles.value(m_userId));
}

QVariantList ServerConnection::channelOverrides(const QString& roomId) const {
    QVariantList out;
    const auto& list = m_channelOverrides.value(roomId);
    for (const auto& ov : list) {
        QVariantMap m;
        m[QStringLiteral("target")] = ov.targetKey;
        m[QStringLiteral("allow")] = QString::number(ov.allow, 16);
        m[QStringLiteral("deny")] = QString::number(ov.deny, 16);
        m[QStringLiteral("allowFlags")] = static_cast<qulonglong>(ov.allow);
        m[QStringLiteral("denyFlags")] = static_cast<qulonglong>(ov.deny);
        out.append(m);
    }
    return out;
}

void ServerConnection::setChannelOverride(const QString& roomId, const QString& targetKey,
                                           quint64 allow, quint64 deny) {
    // Applied locally at once (PendingWrite): toggling two permissions for
    // one role in quick succession used to send the second built on the
    // stale synced override, undoing the first.
    const QString eventType = QString::fromUtf8(bsfchat::event_type::kChannelPermissions);
    quint64 curAllow = 0, curDeny = 0;
    for (const auto& ov : m_channelOverrides.value(roomId)) {
        if (ov.targetKey == targetKey) { curAllow = ov.allow; curDeny = ov.deny; break; }
    }
    auto hex = [](quint64 v) { return QStringLiteral("0x") + QString::number(v, 16); };
    const auto tsKey = qMakePair(roomId, targetKey);
    beginPendingWrite(pendingWriteKey(eventType, targetKey, roomId),
                      QJsonObject{{"allow", hex(curAllow)}, {"deny", hex(curDeny)}},
                      m_channelOverrideTs.value(tsKey, 0),
                      [this, roomId, targetKey, tsKey](const QJsonObject& c, qint64 ts) {
                          m_channelOverrideTs.remove(tsKey);
                          applyChannelPermissionsEvent(roomId, targetKey, c, ts);
                      });
    applyChannelPermissionsEvent(roomId, targetKey,
                                 QJsonObject{{"allow", hex(allow)}, {"deny", hex(deny)}}, 0);
    m_client->setChannelPermission(roomId, targetKey, allow, deny);
}

QString ServerConnection::pendingWriteKey(const QString& eventType, const QString& stateKey,
                                          const QString& roomId)
{
    // Server-wide documents are one document whichever room carries the
    // write; a channel override is per room.
    if (eventType == QString::fromUtf8(bsfchat::event_type::kChannelPermissions))
        return eventType + QLatin1Char('|') + stateKey + QLatin1Char('|') + roomId;
    return eventType + QLatin1Char('|') + stateKey;
}

namespace {
// A write whose reply never came (the client was torn down under it) must not
// hold synced copies back for ever.
constexpr qint64 kPendingWriteStaleMs = 60 * 1000;
}

void ServerConnection::beginPendingWrite(const QString& key, const QJsonObject& current,
                                         qint64 currentTs,
                                         std::function<void(const QJsonObject&, qint64)> restore)
{
    auto& pw = m_pendingWrites[key];
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (pw.inFlight > 0 && now - pw.lastWriteMs > kPendingWriteStaleMs) pw = PendingWrite{};
    if (pw.inFlight == 0) {
        // First write of a burst: what is on screen now is the server's copy.
        pw.confirmed = current;
        pw.confirmedTs = currentTs;
    }
    ++pw.inFlight;
    pw.lastWriteMs = now;
    pw.restore = std::move(restore);
}

bool ServerConnection::deferToPendingWrite(const QString& key, const QJsonObject& content,
                                           qint64 originMs)
{
    auto it = m_pendingWrites.find(key);
    if (it == m_pendingWrites.end()) return false;
    if (QDateTime::currentMSecsSinceEpoch() - it->lastWriteMs > kPendingWriteStaleMs) {
        m_pendingWrites.erase(it);
        return false;
    }
    if (originMs <= 0 || originMs >= it->confirmedTs) {
        it->confirmed = content;
        it->confirmedTs = originMs;
    }
    return true;
}

void ServerConnection::finishPendingWrite(const QString& key, bool ok)
{
    auto it = m_pendingWrites.find(key);
    if (it == m_pendingWrites.end()) return;
    if (--it->inFlight > 0) return;
    PendingWrite pw = std::move(it.value());
    m_pendingWrites.erase(it);
    // Accepted: the local copy is what the server now holds, and its echo
    // (if not already recorded) applies normally from here on. Refused: put
    // back the newest copy the server has actually sent.
    if (!ok && pw.restore) pw.restore(pw.confirmed, pw.confirmedTs);
}

void ServerConnection::setChannelSlowmode(const QString& roomId, int seconds) {
    m_client->setChannelSlowmode(roomId, seconds);
}

void ServerConnection::setRoomName(const QString& roomId, const QString& name) {
    QJsonObject body{{"name", name}};
    QByteArray payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
    m_client->setRoomState(roomId,
        QString::fromUtf8(bsfchat::event_type::kRoomName),
        QString(), payload);
}

void ServerConnection::setRoomTopic(const QString& roomId, const QString& topic) {
    QJsonObject body{{"topic", topic}};
    QByteArray payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
    m_client->setRoomState(roomId,
        QString::fromUtf8(bsfchat::event_type::kRoomTopic),
        QString(), payload);
}

void ServerConnection::redactEvent(const QString& roomId, const QString& eventId,
                                    const QString& reason) {
    // Remove the row when the server says the redaction landed, not when we
    // ask. The removal used to happen up front and MatrixClient::redactEvent
    // reported nothing at all — the reply was deleteLater'd and dropped — so
    // a delete the server REFUSED (403 after the user's power level dropped,
    // or an offline client) looked exactly like one it accepted: the message
    // vanished, no error, no rollback, and it silently came back on the next
    // backfill or restart. The user had every reason to believe it was gone.
    //
    // Waiting for the PUT to answer still beats waiting for the redaction to
    // come back around over sync, which is what the original optimism was
    // avoiding. removeMessage is a no-op for anything that isn't a loaded
    // message row — notably the reaction event ids this same method redacts
    // when a chip is toggled off — and is idempotent against the sync-side
    // removal that follows.
    const QString requestId = bsfchat::net::newRequestToken();
    bsfchat::net::awaitTokenedReply(
        m_client, this, requestId,
        &MatrixClient::redactSucceeded, &MatrixClient::redactFailed,
        [this, roomId](const QString& redactedId) {
            // Scoped to the active room because m_messageModel only ever
            // holds it; a room switch mid-flight makes this a no-op and sync
            // does the removal instead.
            if (roomId == m_activeRoomId && m_messageModel)
                m_messageModel->removeMessage(redactedId);
        },
        [this](const QString& error) {
            emitFeedback(error.isEmpty()
                             ? tr("Couldn't delete that message.")
                             : error,
                         QStringLiteral("error"));
        });
    m_client->redactEvent(requestId, roomId, eventId, reason);
}

QStringList ServerConnection::pinnedEventIds(const QString& roomId) const
{
    return m_roomPinnedEvents.value(roomId);
}

// ── Presence ─────────────────────────────────────────────────────
// Pure client-side heuristic: a user is "online" if we've observed
// a message from them in the last 5 minutes. No server m.presence
// plumbing yet, so power users / lurkers who read but never post
// will look offline — acceptable tradeoff for "works today without
// server support".
static constexpr qint64 kPresenceOnlineWindowMs = 5 * 60 * 1000;

QString ServerConnection::presenceFor(const QString& userId) const
{
    if (userId == m_userId) return m_selfPresence;
    // Server-relayed presence wins over the legacy heuristic — when
    // the user has actively set a state via PUT /presence we know
    // it's right. Heuristic only kicks in when we've never received
    // a presence event for them.
    auto sit = m_userPresenceFromSync.constFind(userId);
    if (sit != m_userPresenceFromSync.constEnd()) return *sit;

    auto it = m_userLastActivityMs.constFind(userId);
    if (it == m_userLastActivityMs.constEnd()) return QStringLiteral("offline");
    qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - *it <= kPresenceOnlineWindowMs) return QStringLiteral("online");
    return QStringLiteral("offline");
}

QString ServerConnection::statusMessageFor(const QString& userId) const
{
    if (userId == m_userId) return m_selfStatusMessage;
    return m_userStatusMessage.value(userId);
}

void ServerConnection::setSelfPresence(const QString& state)
{
    if (state == m_selfPresence) return;
    m_selfPresence = state;
    if (m_client && !m_userId.isEmpty()) {
        m_client->putPresence(m_userId, state, m_selfStatusMessage);
    }
    emit presenceChanged();
}

void ServerConnection::setSelfStatusMessage(const QString& msg)
{
    if (msg == m_selfStatusMessage) return;
    m_selfStatusMessage = msg;
    if (m_client && !m_userId.isEmpty()) {
        m_client->putPresence(m_userId, m_selfPresence, msg);
    }
    emit presenceChanged();
}

// ── Direct messages ──────────────────────────────────────────────
// Which rooms are DMs comes from the server's m.direct (processSyncResponse)
// and from our own creates, and is mirrored into a QSettings group so every
// reload has its DM list before the first sync answers — and at all, against
// a server that predates m.direct. One group per account
// (directRoomsSettingsGroup).
void ServerConnection::persistDirectRoom(const QString& roomId)
{
    const QString group = bsfchat::net::directRoomsSettingsGroup(m_serverUrl, m_userId);
    if (group.isEmpty()) return;
    QSettings s;
    s.beginGroup(group);
    s.setValue(roomId, m_directRooms.peerOf(roomId));
    s.endGroup();
}

void ServerConnection::forgetDirectRoom(const QString& roomId)
{
    if (!m_directRooms.remove(roomId)) return;
    const QString group = bsfchat::net::directRoomsSettingsGroup(m_serverUrl, m_userId);
    if (group.isEmpty()) return;
    QSettings s;
    s.beginGroup(group);
    s.remove(roomId);
    s.endGroup();
}

void ServerConnection::loadDirectRoomsForAccount()
{
    const QString group = bsfchat::net::directRoomsSettingsGroup(m_serverUrl, m_userId);
    if (group == m_directRoomsGroup) return;
    // A different account (or none): nothing of the previous one's list may
    // be shown to this one.
    m_directRooms.clear();
    m_directRoomsGroup = group;
    QSettings s;
    // The pre-account group ("dm/<host>") was shared by every account on the
    // host; it cannot be attributed, and m.direct / is_direct rebuild it.
    s.remove(QStringLiteral("dm/") + QUrl(m_serverUrl).host());
    if (!group.isEmpty()) {
        s.beginGroup(group);
        for (const auto& rid : s.childKeys()) {
            if (m_directRooms.record(rid, s.value(rid).toString())) {
                // Flag it in the model too, so a DM restored from the cached
                // room snapshot is out of the channel tree from the first
                // frame rather than from the first sync.
                m_roomListModel->markDirect(rid);
            }
        }
        s.endGroup();
    }
    refreshDirectRooms();
}

void ServerConnection::recordDirectRoom(const QString& roomId, const QString& peer)
{
    if (roomId.isEmpty()) return;
    // The model is told FIRST and unconditionally. It is what keeps the room
    // out of this server's channels, and that must not wait on knowing who the
    // conversation is with: a DM whose peer we cannot name yet is still a DM,
    // and the failure mode of getting this order wrong is somebody's private
    // conversation sitting in the sidebar.
    m_roomListModel->markDirect(roomId);
    if (peer.isEmpty() || peer == m_userId) return;
    if (!m_directRooms.record(roomId, peer)) return;
    persistDirectRoom(roomId);
}

void ServerConnection::noteDirectMembership(const QString& roomId,
                                            const bsfchat::RoomEvent& event)
{
    // `is_direct` on an m.room.member event is the room saying what it is, and
    // it is written for BOTH participants. m.direct — the account-data map this
    // also folds in — is the same fact delivered a different way, but it rides
    // in one /sync response: a client that has never seen that response (fresh
    // profile, cleared settings, a sync that errored at the wrong moment) has
    // nothing else to go on and files the DM under channels. Room state comes
    // down on every initial sync, so this one cannot go stale.
    const bool isDirect = js::boolean(event.content.data, "is_direct", false);
    if (!isDirect) return;
    recordDirectRoom(
        roomId,
        bsfchat::net::directPeerFromMember(
            isDirect,
            event.state_key ? QString::fromStdString(*event.state_key) : QString(),
            QString::fromStdString(event.sender), m_userId));
}

void ServerConnection::createDirectMessage(const QString& rawTargetUserId)
{
    // "bob:example.org" is "@bob:example.org". Some entry points fix the
    // sigil up and some don't; without it here the same person is two
    // different peers to the lookup below.
    QString targetUserId = rawTargetUserId.trimmed();
    if (!targetUserId.startsWith(QLatin1Char('@')) && targetUserId.indexOf(QLatin1Char(':')) > 0)
        targetUserId.prepend(QLatin1Char('@'));

    if (targetUserId.isEmpty()) return;
    if (targetUserId == m_userId) return;

    // Already have one: go there. Once a real sync has told us which rooms
    // exist, an entry for a room we are no longer in (left, deleted, pruned)
    // does not count — jumping to it would open an empty pane. Before that
    // first sync the room list proves nothing, so the stored entry is trusted.
    const QString existing = m_directRooms.roomWith(targetUserId, [this](const QString& rid) {
        return !m_firstSyncProcessed || m_roomListModel->hasRoom(rid);
    });
    if (!existing.isEmpty()) {
        setActiveRoom(existing);
        return;
    }

    // One on its way: the DM map only learns about a room when /createRoom
    // answers, so without this a second click during a slow create finds
    // nothing above and makes a twin. The outstanding reply will take the
    // user into the room; there is nothing more for this call to do.
    if (!m_directRooms.beginCreate(targetUserId)) return;

    // Stash the peer now; the reply only carries the new room id, not the
    // target. The token is what keeps DMs to two DIFFERENT people started
    // back to back apart: Qt::SingleShotConnection disconnects a slot after
    // it runs, but one emit still invokes every connected slot, so the first
    // room id used to be written to BOTH handlers — Alice's room recorded as
    // a DM with Bob, and Bob's room never recorded as a DM at all.
    const QString requestId = bsfchat::net::newRequestToken();
    const QString peer = targetUserId;
    bsfchat::net::awaitTokenedReply(
        m_client, this, requestId,
        &MatrixClient::createRoomSuccess, &MatrixClient::createRoomError,
        [this, peer](const QString& roomId) {
            m_directRooms.endCreate(peer);
            // The server hands back the existing room when the pair already
            // has one, and sync may have reported this room before the reply
            // arrived, so "nothing changed" is a normal outcome here — but the
            // room may still be sitting in the channel tree from that sync, so
            // the classification is applied either way.
            recordDirectRoom(roomId, peer);
            // Both are gated publishes: they emit only if the snapshot moved.
            rebuildCategorizedRooms();  // pull the DM out of the category tree
            refreshDirectRooms();
            // Jump to the DM room so the user lands straight in it.
            setActiveRoom(roomId);
        },
        [this, peer](const QString& error) {
            // Release the guard, or one failed create locks this peer out
            // until restart.
            m_directRooms.endCreate(peer);
            emitFeedback(error, QStringLiteral("error"));
        });

    m_client->createDirectMessageRoom(requestId, targetUserId);
}

bool ServerConnection::isDirectRoom(const QString& roomId) const
{
    // Either source counts. The map is keyed by peer and so only holds a room
    // once we know who the conversation is with; the model is told the moment
    // the room says it is direct, peer or no peer. The two disagreeing for a
    // sync is exactly how a DM ends up shown as a channel, so this answers
    // yes if either does.
    return m_directRooms.contains(roomId) || m_roomListModel->isDirect(roomId);
}

QString ServerConnection::directRoomPeer(const QString& roomId) const
{
    return m_directRooms.peerOf(roomId);
}

void ServerConnection::refreshDirectRooms()
{
    if (bsfchat::client::publishIfChanged(m_publishedDirectRooms, directRooms()))
        emit directRoomsChanged();
}

void ServerConnection::refreshMemberSnapshots()
{
    if (!m_memberSnapshotsDirty) return;
    m_memberSnapshotsDirty = false;
    if (bsfchat::client::publishIfChanged(m_serverMembers, buildServerMembers()))
        emit serverMembersChanged();
    if (bsfchat::client::publishIfChanged(m_bannedMembers, buildBannedMembers()))
        emit bannedMembersChanged();
}

QVariantList ServerConnection::directRooms() const
{
    QVariantList out;
    const auto& peers = m_directRooms.peers();
    for (auto it = peers.constBegin(); it != peers.constEnd(); ++it) {
        QVariantMap m;
        m[QStringLiteral("roomId")] = it.key();
        m[QStringLiteral("peerId")] = it.value();
        m[QStringLiteral("peerDisplayName")] =
            m_userDisplayNames.value(it.value(), it.value());
        m[QStringLiteral("peerPresence")] = presenceFor(it.value());
        m[QStringLiteral("peerStatusMessage")] = statusMessageFor(it.value());
        // Peer-typing hint. `roomHasTyping` already knows per-room;
        // we forward the single-boolean so the UI can swap the
        // last-activity timestamp for animated dots.
        m[QStringLiteral("peerTyping")] = roomHasTyping(it.key());
        // Pull last message time out of RoomListModel for sort.
        qint64 lastMs = 0;
        if (m_roomListModel) {
            int idx = -1;
            for (int i = 0; i < m_roomListModel->rowCount(); ++i) {
                auto rid = m_roomListModel->data(
                    m_roomListModel->index(i), RoomListModel::RoomIdRole).toString();
                if (rid == it.key()) { idx = i; break; }
            }
            if (idx >= 0) {
                lastMs = m_roomListModel->data(
                    m_roomListModel->index(idx),
                    RoomListModel::LastMessageTimeRole).toLongLong();
            }
        }
        m[QStringLiteral("lastMessageTime")] = lastMs;
        out.append(m);
    }
    // Sort newest-activity first.
    std::sort(out.begin(), out.end(), [](const QVariant& a, const QVariant& b) {
        return a.toMap().value("lastMessageTime").toLongLong()
             > b.toMap().value("lastMessageTime").toLongLong();
    });
    return out;
}

QVariantList ServerConnection::searchKnownUsers(const QString& query,
                                                  int limit) const
{
    QVariantList out;
    if (limit <= 0) limit = 8;
    QString q = query.trimmed().toLower();

    // Score: exact-prefix on displayName > substring in displayName
    // > substring in MXID. Stable ordering among equal scores by
    // display name for UI predictability.
    struct Hit { int score; QString userId; QString displayName; };
    QList<Hit> hits;
    hits.reserve(m_userDisplayNames.size());

    for (auto it = m_userDisplayNames.constBegin();
         it != m_userDisplayNames.constEnd(); ++it) {
        const QString& uid = it.key();
        const QString& name = it.value();
        if (uid == m_userId) continue;          // don't suggest self
        if (q.isEmpty()) {
            hits.append({0, uid, name});
            continue;
        }
        QString lowerName = name.toLower();
        QString lowerUid = uid.toLower();
        int score = -1;
        if (lowerName.startsWith(q))        score = 100;
        else if (lowerUid.startsWith(q)
                 || lowerUid.startsWith("@" + q)) score = 90;
        else if (lowerName.contains(q))     score = 50;
        else if (lowerUid.contains(q))      score = 40;
        if (score < 0) continue;
        hits.append({score, uid, name});
    }

    std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
        if (a.score != b.score) return a.score > b.score;
        return a.displayName.compare(b.displayName,
                                      Qt::CaseInsensitive) < 0;
    });

    for (int i = 0; i < hits.size() && int(out.size()) < limit; ++i) {
        QVariantMap m;
        m[QStringLiteral("userId")] = hits[i].userId;
        m[QStringLiteral("displayName")] = hits[i].displayName;
        out.append(m);
    }
    return out;
}

bool ServerConnection::isEventPinned(const QString& roomId, const QString& eventId) const
{
    return m_roomPinnedEvents.value(roomId).contains(eventId);
}

void ServerConnection::togglePinnedEvent(const QString& roomId, const QString& eventId)
{
    if (roomId.isEmpty() || eventId.isEmpty()) return;
    const QStringList previous = m_roomPinnedEvents.value(roomId);
    QStringList list = previous;
    if (list.contains(eventId)) list.removeAll(eventId);
    else list.append(eventId);
    // Optimistic: update the cache immediately so the UI reflects the
    // change without waiting for the sync echo. Server state wins on
    // the next m.room.pinned_events event.
    m_roomPinnedEvents[roomId] = list;
    emit roomPinnedEventsChanged(roomId);
    // A refused write (no permission, or a stale list) used to leave the
    // optimistic state on screen until the next sync contradicted it. Put it
    // back; stateEventError's toast ("pin" kind) says why.
    m_pendingStateUndo[QString::fromUtf8(bsfchat::event_type::kRoomPinnedEvents)
                       + QStringLiteral("|")] = [this, roomId, previous]() {
        m_roomPinnedEvents[roomId] = previous;
        emit roomPinnedEventsChanged(roomId);
    };

    QJsonArray arr;
    for (const auto& id : list) arr.append(id);
    QJsonObject body{{"pinned", arr}};
    QByteArray payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
    m_client->setRoomState(roomId,
        QString::fromUtf8(bsfchat::event_type::kRoomPinnedEvents),
        QString(), payload);
}

void ServerConnection::kickMember(const QString& roomId, const QString& userId,
                                   const QString& reason) {
    sendModeration(ModerationKind::Kick, userId, {roomId}, reason);
}

void ServerConnection::banMember(const QString& roomId, const QString& userId,
                                  const QString& reason) {
    sendModeration(ModerationKind::Ban, userId, {roomId}, reason);
}

void ServerConnection::unbanMember(const QString& roomId, const QString& userId) {
    sendModeration(ModerationKind::Unban, userId, {roomId}, QString());
}

// One kick/ban/unban as the moderator asked for it, however many requests it
// takes, reported once when the last reply is in. These used to be
// fire-and-forget: a refused ban looked exactly like one that worked.
void ServerConnection::sendModeration(ModerationKind kind, const QString& userId,
                                      const QStringList& rooms, const QString& reason)
{
    const QString who = displayNameForSender(userId);
    if (rooms.isEmpty()) {
        const QString text =
            kind == ModerationKind::Kick ? tr("Couldn't kick %1: they are not in any channel you can see.")
          : kind == ModerationKind::Ban  ? tr("Couldn't ban %1: no channel to send the ban through.")
                                         : tr("Couldn't unban %1: no channel to send the unban through.");
        emitFeedback(text.arg(who), QStringLiteral("error"));
        return;
    }
    const QString requestId = bsfchat::net::newRequestToken();
    ModerationBatch batch;
    batch.kind = kind;
    batch.userId = userId;
    batch.total = static_cast<int>(rooms.size());
    batch.remaining = batch.total;
    m_moderationBatches.insert(requestId, batch);
    for (const QString& roomId : rooms) {
        switch (kind) {
        case ModerationKind::Kick:  m_client->kickUser(roomId, userId, reason, requestId); break;
        case ModerationKind::Ban:   m_client->banUser(roomId, userId, reason, requestId); break;
        case ModerationKind::Unban: m_client->unbanUser(roomId, userId, requestId); break;
        }
    }
}

void ServerConnection::onModerationReplied(const QString& requestId, const QString& roomId,
                                           bool ok, const QString& error)
{
    Q_UNUSED(roomId);
    auto it = m_moderationBatches.find(requestId);
    if (it == m_moderationBatches.end()) return;
    if (!ok) {
        ++it->failed;
        if (it->firstError.isEmpty()) it->firstError = error;
    }
    if (--it->remaining > 0) return;
    const ModerationBatch b = it.value();
    m_moderationBatches.erase(it);

    const QString who = displayNameForSender(b.userId);
    if (b.failed == 0) {
        const QString text = b.kind == ModerationKind::Kick ? tr("Kicked %1.")
                           : b.kind == ModerationKind::Ban  ? tr("Banned %1.")
                                                            : tr("Unbanned %1.");
        emitFeedback(text.arg(who), QStringLiteral("success"));
        // The Bans tab reads the server's list where it has one; a change
        // to it is worth a re-read rather than waiting for the next open.
        if (b.kind != ModerationKind::Kick) refreshServerBans();
        return;
    }
    if (b.failed == b.total) {
        const QString text = b.kind == ModerationKind::Kick ? tr("Couldn't kick %1: %2")
                           : b.kind == ModerationKind::Ban  ? tr("Couldn't ban %1: %2")
                                                            : tr("Couldn't unban %1: %2");
        emitFeedback(text.arg(who, b.firstError), QStringLiteral("error"));
        return;
    }
    // Only a kick fans out, so only a kick can half-succeed.
    emitFeedback(tr("Kicked %1 from %2 of %3 channels; the rest failed: %4")
                     .arg(who).arg(b.total - b.failed).arg(b.total).arg(b.firstError),
                 QStringLiteral("error"));
}

// Server-wide moderation helpers.
//
// All three route through bsfchat::client::moderationRooms(), which is where
// the per-action rule and the reasoning behind it live — read that header
// before changing any of this. The short version, because the asymmetry below
// is otherwise easy to mistake for an oversight:
//
//   ban / unban  — ONE request. The server has a real server-wide ban list and
//                  projects the membership itself, across rooms this client has
//                  never synced. The room id is audit context only.
//   kick         — N requests, one per synced channel the user is in, because a
//                  kick genuinely is per-channel server-side (matches Discord).
//                  This is the one action a channel the client has not synced
//                  still slips out of, and that is a channel the user remains
//                  in rather than a hole in an enforcement boundary.
//
// So do not "fix" the kick loop into a single call, and do not reintroduce a
// loop for ban or unban: each would be wrong in the other's direction.

QMap<QString, QString> ServerConnection::membershipByRoom(const QString& userId) const {
    QMap<QString, QString> out;
    for (auto it = m_roomMembers.constBegin(); it != m_roomMembers.constEnd(); ++it) {
        QString latest;
        for (const auto& ev : it.value()) {
            if (ev.state_key.has_value()
                && QString::fromStdString(*ev.state_key) == userId) {
                latest = js::qstr(ev.content.data, "membership");
            }
        }
        out.insert(it.key(), latest);
    }
    return out;
}

QString ServerConnection::membershipInRoom(const QString& roomId,
                                           const QString& userId) const {
    const auto it = m_roomMembers.constFind(roomId);
    if (it == m_roomMembers.constEnd()) return {};
    // Last write wins, matching membershipByRoom: the bucket is append-ordered
    // and upsertMemberEvent keeps it that way, so the latest event for a user
    // is the one furthest along.
    QString latest;
    for (const auto& ev : it.value()) {
        if (ev.state_key.has_value()
            && QString::fromStdString(*ev.state_key) == userId) {
            latest = js::qstr(ev.content.data, "membership");
        }
    }
    return latest;
}

QString ServerConnection::roomNameFor(const QString& roomId) const {
    if (roomId.isEmpty() || !m_roomListModel) return {};
    return m_roomListModel->roomDisplayName(roomId);
}

// ── Blocking ─────────────────────────────────────────────────────────────

bool ServerConnection::isUserBlocked(const QString& userId) const
{
    return m_blockedUsersModel && m_blockedUsersModel->isBlocked(userId);
}

void ServerConnection::blockUser(const QString& userId)
{
    if (!m_blockedUsersModel) return;
    // Re-stated on every call rather than once: whoami can correct our id
    // after the connection is up, and a self-block check against the old one
    // would be checking the wrong name.
    m_blockedUsersModel->setSelfUserId(m_userId);
    // The cold-start case — a block before the list has been read — is the
    // model's to handle, and it defers rather than sends: a full-replacement
    // PUT built from a list nobody has read would erase every block this
    // account already had. See BlockedUsersModel::block.
    m_blockedUsersModel->block(userId);
}

void ServerConnection::unblockUser(const QString& userId)
{
    if (!m_blockedUsersModel) return;
    // No cold-start dance here: an unblock is only ever offered for a row the
    // pane is already showing, so the list is loaded by construction.
    m_blockedUsersModel->unblock(userId);
}

void ServerConnection::refreshBlockedUsers()
{
    if (!m_blockedUsersModel) return;
    if (m_userId.isEmpty()) return;
    m_blockedUsersModel->setSelfUserId(m_userId);
    m_blockedUsersModel->refresh();
}

// ── Reporting ────────────────────────────────────────────────────────────

void ServerConnection::reportMessage(const QString& requestId, const QString& roomId,
                                     const QString& eventId, const QString& reason)
{
    if (roomId.isEmpty() || eventId.isEmpty()) {
        emit reportRejected(requestId, tr("That message is no longer available."));
        return;
    }
    m_client->reportEvent(requestId, roomId, eventId, reason);
}

void ServerConnection::reportUser(const QString& requestId, const QString& userId,
                                  const QString& reason)
{
    if (userId.isEmpty()) {
        emit reportRejected(requestId, tr("No account was named."));
        return;
    }
    m_client->reportUser(requestId, userId, reason);
}

// ── Account deletion ─────────────────────────────────────────────────────

void ServerConnection::beginAccountDeletion()
{
    // The caller has already confirmed. For an identity-provider account this
    // request IS the deletion — there is no second gate. See the header.
    if (!m_deactivate.begin()) return;
    emit accountDeletionChanged();
    m_client->deactivateAccount(QJsonObject());
}

void ServerConnection::submitAccountDeletionPassword(const QString& password)
{
    if (!m_deactivate.submitPassword()) return;
    m_deactivatePassword = password;
    emit accountDeletionChanged();
    m_client->deactivateAccount(m_deactivate.authObject(password));
}

void ServerConnection::cancelAccountDeletion()
{
    m_deactivatePassword.clear();
    m_deactivate.reset();
    emit accountDeletionChanged();
}

void ServerConnection::onDeactivateResponse(int status, const QJsonObject& body)
{
    const auto outcome = m_deactivate.onReply(status, body);
    switch (outcome) {
    case bsfchat::net::DeactivateOutcome::Ignored:
        return;

    case bsfchat::net::DeactivateOutcome::PasswordRequired:
        emit accountDeletionChanged();
        emit accountDeletionPasswordRequired();
        return;

    case bsfchat::net::DeactivateOutcome::PasswordRejected:
    case bsfchat::net::DeactivateOutcome::Failed:
        // The credential does not outlive the request it was typed for, on
        // either branch. A rejected password is still a password.
        m_deactivatePassword.clear();
        emit accountDeletionChanged();
        return;

    case bsfchat::net::DeactivateOutcome::Succeeded:
        break;
    }

    m_deactivatePassword.clear();

    // The account no longer exists, so every one of these is now pointing at
    // nothing: the token has been revoked server-side, sync would 401 on its
    // next poll, and the models describe rooms this account has been removed
    // from. Torn down HERE rather than left to ServerManager's removal so a
    // slow removal cannot leave a poll in flight against a dead account.
    disconnectFromServer();
    // And what the account left on this device — cache, media, DM list —
    // exactly as removing the server does. Deactivation skipped it (audit 3,
    // #12), so a deleted account's messages stayed on disk.
    forgetLocalData();
    m_accessToken.clear();
    m_client->setAccessToken(QString());

    emit accountDeletionChanged();
    emit accountDeactivated(m_serverUrl);
}

void ServerConnection::refreshServerBans()
{
    // Old servers answer 404 once; after that the cache-built list is all
    // there is and asking again on every tab open is noise.
    if (m_serverBansUnsupported) return;
    // A change landed while a read was out: read again when it answers.
    if (m_serverBansInFlight) { m_serverBansAgain = true; return; }
    m_serverBansInFlight = true;
    m_serverBansAgain = false;
    m_serverBansAccum = QJsonArray();
    m_serverBansPages = 0;
    m_client->getServerBans();
}

void ServerConnection::onServerBansPage(const QJsonArray& bans, const QString& nextFrom)
{
    if (!m_serverBansInFlight) return;
    for (const auto& b : bans) m_serverBansAccum.append(b);
    // Bounded: a cursor that never ends must not page for ever.
    if (!nextFrom.isEmpty() && ++m_serverBansPages < 50) {
        m_client->getServerBans(nextFrom);
        return;
    }
    m_serverBansInFlight = false;
    m_serverBans = m_serverBansAccum;
    m_serverBansAccum = QJsonArray();
    m_memberSnapshotsDirty = true;
    refreshMemberSnapshots();
    if (m_serverBansAgain) refreshServerBans();
}

void ServerConnection::onServerBansFailed(int status, const QString& error)
{
    m_serverBansInFlight = false;
    m_serverBansAccum = QJsonArray();
    m_serverBansAgain = false;
    if (status == 404) m_serverBansUnsupported = true;
    // A 403 (no BAN_MEMBERS) or a network failure leaves the cache-built list
    // on screen, which is what the tab showed before the endpoint existed.
    qWarning().noquote() << "[ServerConnection] server_bans failed:" << status << error;
}

void ServerConnection::kickFromServer(const QString& userId, const QString& reason) {
    const auto rooms = bsfchat::client::moderationRooms(
        bsfchat::client::ModerationAction::Kick, membershipByRoom(userId));
    sendModeration(ModerationKind::Kick, userId, rooms, reason);
}

void ServerConnection::banFromServer(const QString& userId, const QString& reason) {
    const auto rooms = bsfchat::client::moderationRooms(
        bsfchat::client::ModerationAction::Ban, membershipByRoom(userId));
    sendModeration(ModerationKind::Ban, userId, rooms, reason);
}

void ServerConnection::unbanFromServer(const QString& userId) {
    const auto rooms = bsfchat::client::moderationRooms(
        bsfchat::client::ModerationAction::Unban, membershipByRoom(userId));
    sendModeration(ModerationKind::Unban, userId, rooms, QString());
}

QVariantList ServerConnection::buildServerMembers() const {
    // Walk m_roomMembers, keeping only the latest event per (room, user),
    // then union users whose latest state in any room is "join". We pull
    // display name + avatar from the cached global map when available —
    // the ban-event pattern (where displayname is blank) doesn't apply
    // here but using the canonical cache keeps names consistent with
    // MessageView / MemberList.
    struct Agg {
        QString displayName;
        QString avatarUrl;
        QStringList rooms;
    };
    QMap<QString, Agg> byUser;

    for (auto it = m_roomMembers.constBegin(); it != m_roomMembers.constEnd(); ++it) {
        const QString& roomId = it.key();
        QMap<QString, bsfchat::RoomEvent> latestByUser;
        for (const auto& ev : it.value()) {
            if (ev.state_key.has_value()) {
                latestByUser[QString::fromStdString(*ev.state_key)] = ev;
            }
        }
        for (auto uit = latestByUser.constBegin(); uit != latestByUser.constEnd(); ++uit) {
            const bsfchat::RoomEvent& ev = uit.value();
            QString membership = js::qstr(ev.content.data, "membership");
            if (membership != QStringLiteral("join")) continue;

            const QString& uid = uit.key();
            Agg& a = byUser[uid];
            a.rooms.append(roomId);
            QString dn = m_userDisplayNames.value(uid);
            if (dn.isEmpty()) {
                dn = js::qstr(ev.content.data, "displayname");
            }
            if (!dn.isEmpty()) a.displayName = dn;
            if (a.avatarUrl.isEmpty()) {
                a.avatarUrl = js::qstr(ev.content.data, "avatar_url");
            }
        }
    }

    QVariantList out;
    for (auto it = byUser.constBegin(); it != byUser.constEnd(); ++it) {
        QVariantMap row;
        row.insert(QStringLiteral("userId"), it.key());
        row.insert(QStringLiteral("displayName"),
                   it.value().displayName.isEmpty() ? it.key() : it.value().displayName);
        row.insert(QStringLiteral("avatarUrl"), it.value().avatarUrl);
        row.insert(QStringLiteral("rooms"), it.value().rooms);
        out.append(row);
    }
    return out;
}

QVariantList ServerConnection::buildBannedMembers() const {
    // The server's own list (GET bsfchat/server_bans, fetched by
    // refreshServerBans when the Bans tab opens) is merged with the ban rows
    // this client's sync has cached. The server list is what makes a user
    // banned while holding no membership row in any synced room visible — and
    // so unbannable — here; the cache keeps legacy per-room bans (which the
    // server still lets us lift) and is all there is on a server that predates
    // the endpoint or for a moderator it refuses.
    //
    // Walk the per-room member cache, keeping the latest membership event
    // per (roomId, userId). Collect entries whose latest state is "ban" and
    // dedupe into a per-user aggregate with the list of rooms + a reason
    // (first non-empty one we encounter, since Matrix stores reasons per
    // ban event and we don't try to prefer one).
    struct Agg {
        QString displayName;
        QStringList rooms;
        QString reason;
    };
    QMap<QString, Agg> byUser;

    for (auto it = m_roomMembers.constBegin(); it != m_roomMembers.constEnd(); ++it) {
        const QString& roomId = it.key();
        // latest event per user in this room
        QMap<QString, bsfchat::RoomEvent> latestByUser;
        for (const auto& ev : it.value()) {
            if (ev.state_key.has_value()) {
                latestByUser[QString::fromStdString(*ev.state_key)] = ev;
            }
        }
        for (auto uit = latestByUser.constBegin(); uit != latestByUser.constEnd(); ++uit) {
            const bsfchat::RoomEvent& ev = uit.value();
            QString membership = js::qstr(ev.content.data, "membership");
            if (membership != QStringLiteral("ban")) continue;

            const QString& uid = uit.key();
            Agg& a = byUser[uid];
            a.rooms.append(roomId);
            // Prefer a cached displayname (from prior join) over the one on
            // the ban event, which is often blank.
            QString dn = m_userDisplayNames.value(uid);
            if (dn.isEmpty()) {
                dn = js::qstr(ev.content.data, "displayname");
            }
            if (!dn.isEmpty()) a.displayName = dn;
            if (a.reason.isEmpty()) {
                a.reason = js::qstr(ev.content.data, "reason");
            }
        }
    }

    for (const auto& v : m_serverBans) {
        const QJsonObject b = v.toObject();
        const QString uid = b.value(QStringLiteral("user_id")).toString();
        if (uid.isEmpty()) continue;
        Agg& a = byUser[uid];
        if (a.displayName.isEmpty()) {
            a.displayName = m_userDisplayNames.value(uid);
            if (a.displayName.isEmpty())
                a.displayName = b.value(QStringLiteral("display_name")).toString();
        }
        if (a.reason.isEmpty()) a.reason = b.value(QStringLiteral("reason")).toString();
    }

    QVariantList out;
    for (auto it = byUser.constBegin(); it != byUser.constEnd(); ++it) {
        QVariantMap row;
        row.insert(QStringLiteral("userId"), it.key());
        row.insert(QStringLiteral("displayName"),
                   it.value().displayName.isEmpty() ? it.key() : it.value().displayName);
        row.insert(QStringLiteral("rooms"), it.value().rooms);
        row.insert(QStringLiteral("reason"), it.value().reason);
        out.append(row);
    }
    return out;
}
