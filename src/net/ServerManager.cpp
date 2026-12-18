#include "net/ServerManager.h"
#include "core/InviteLink.h"
#include "net/PttKeyFilter.h"
#include "util/ExternalBrowser.h"
#include "net/HttpFetch.h"
#include "net/VoiceQuit.h"
#include "net/ServerConnection.h"
#include "net/ServerDedup.h"
#include "net/SessionAuth.h"
#include "net/MatrixClient.h"
#include "model/RoomListModel.h"
#include "model/ServerListModel.h"
#include "core/Settings.h"
#include "identity/IdentityClient.h"
#include "identity/IdentityApiClient.h"
#include "identity/IdentitySession.h"
#include "identity/OidcRequest.h"
#include "identity/PendingOidcRequest.h"

#include <QClipboard>
#include <QPointer>
#include <QTimer>
#include <QDebug>
#include <QDateTime>
#include <QDir>
#include <QImage>
#include <QKeySequence>
#include <QMimeData>
#include <QStandardPaths>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QUrl>

#include <memory>

ServerManager::ServerManager(Settings* settings, QObject* parent)
    : QObject(parent)
    , m_settings(settings)
    , m_serverListModel(new ServerListModel(this))
{
    m_pttKeys = new PttKeyFilter(this);
    // Every input of hasIdentityAccount(): the session, the provider URL set
    // by a sign-in, and the active server's provider.
    connect(this, &ServerManager::identityAccountChanged,
            this, &ServerManager::identityAccountKnownChanged);
    connect(this, &ServerManager::activeServerChanged,
            this, &ServerManager::identityAccountKnownChanged);
    connect(this, &ServerManager::identityLoginComplete,
            this, &ServerManager::identityAccountKnownChanged);
    m_pttKeys->install();
    connect(m_pttKeys, &PttKeyFilter::pressedChanged, this, [this](bool held) {
        m_pttKeyHeld = held;
        applyPtt();
    });
    connect(this, &ServerManager::serverRemoved,
            this, &ServerManager::voiceServerChanged);
    connect(this, &ServerManager::serverRemoved,
            this, &ServerManager::callServerChanged);
    connect(this, &ServerManager::callServerChanged,
            this, &ServerManager::voiceTargetChanged);
    connect(this, &ServerManager::activeServerChanged,
            this, &ServerManager::voiceTargetChanged);
    // Sign-ins finished after process death (Android; M2-5). Wired before
    // anything can deliver a launch intent.
    connect(IdentityClient::recovery(), &IdentityRecovery::loginRecovered,
            this, &ServerManager::onInterruptedLoginRecovered);
    connect(IdentityClient::recovery(), &IdentityRecovery::recoveryFailed,
            this, &ServerManager::identityLoginFailed);
    // Everything the roster is not allowed to know about: the sidebar
    // model, QSettings, this object's signals, and ServerConnection's
    // teardown. The roster decides the *order*; these do the work.
    m_roster.hooks.rowRemoved = [this](int index) {
        m_serverListModel->removeServer(index);
    };
    // Saved rows are addressed by savedRow(), never by roster index: a
    // sign-in still in progress is in the roster but not saved, so the two
    // lists only line up when nothing is pending.
    m_roster.hooks.savedRowRemoved = [this](int row) {
        m_settings->removeServer(row);
    };
    m_roster.hooks.persistIndex = [this](int index) {
        // Read back at launch against the saved rows, so store the saved
        // row. An active server still signing in has none: keep the last.
        if (index < 0) { m_settings->setActiveServerIndex(-1); return; }
        const int row = m_roster.savedRow(index);
        if (row >= 0) m_settings->setActiveServerIndex(row);
    };
    m_roster.hooks.activeChanged = [this]() {
        // Before anything hears about the change: only the server on screen
        // may treat its open room as read (ServerConnection::isViewingRoom).
        for (auto* c : m_roster.connections())
            if (c) c->setForegroundServer(c == m_roster.active());
        emit activeServerChanged();
        // Open the channel the user last had open on the server they just
        // switched to. Without this the only thing that ever restored a
        // channel was the QML shells' one-shot hook on the roomListModel's
        // rowsInserted, which fires while a server's list is first
        // populating and therefore never again — so every server except the
        // one that happened to be syncing at launch landed on the "Pick a
        // channel" empty state. No-op when that server already has a channel
        // open, and defers itself if its channel list hasn't arrived yet.
        if (m_roster.active() && !m_switchingForRoom) m_roster.active()->restoreLastTextRoom();
    };
    m_roster.hooks.serverRemoved = [this](int index) {
        emit serverRemoved(index);
    };
    m_roster.hooks.retire = [](ServerConnection* conn) {
        if (!conn) return;
        conn->disconnectFromServer();
        conn->deleteLater();
    };

    // Discovery owns a QNetworkAccessManager parented to this object, so
    // it cannot be built in the initialiser list before QObject is up.
    m_discovery = bsfchat::ServerDiscovery(
        bsfchat::networkFetch(this, bsfchat::kDiscoveryTimeoutMs));

    // Restore saved servers.
    //
    // Duplicates are dropped here rather than merely skipped, because a
    // settings file that already contains two rows for one account keeps
    // producing two sync loops on every launch until something rewrites it.
    // See net/ServerDedup.h for how they got written in the first place.
    // Highest index first, so each removal leaves the earlier ones' indices
    // — and activeServerIndex, which points into this same list — intact.
    auto saved = m_settings->savedServers();
    // Probe the secure store now, at startup, rather than from inside the
    // first login handler that asks (the probe runs a short local loop).
    (void)m_settings->credentialsPersist();
    {
        QList<bsfchat::client::ServerIdentity> ids;
        ids.reserve(saved.size());
        for (const auto& e : saved) ids.append({e.url, e.userId});
        const QList<int> dupes = bsfchat::client::duplicateServerRows(ids);
        for (int i = dupes.size() - 1; i >= 0; --i) {
            const int row = dupes[i];
            qWarning() << "servers: dropping duplicate saved entry" << row
                       << "for" << saved[row].url << saved[row].userId
                       << "— it would have started a second sync loop for an "
                          "account already restored";
            m_settings->removeServer(row);
            saved.removeAt(row);
        }
        // removeServer() renumbers the array but does not know about
        // activeServerIndex, which is a separate key holding an index INTO
        // that array. Left alone, dropping a row before the active one
        // silently moves the user to a different server on launch.
        if (!dupes.isEmpty()) {
            const int active = m_settings->activeServerIndex();
            if (active >= 0) {
                int shift = 0;
                for (int row : dupes) if (row < active) ++shift;
                // An active index that WAS one of the duplicates now points
                // at the survivor it duplicated, which is the same account.
                m_settings->setActiveServerIndex(
                    qBound(0, active - shift, qMax(0, saved.size() - 1)));
            }
        }
    }
    for (const auto& entry : saved) {
        auto* conn = new ServerConnection(entry.url, this);
        conn->setCredentials(entry.userId, entry.accessToken, entry.deviceId, entry.displayName);
        // Nothing in this process will run the OIDC flow for a restored
        // connection, so the "Manage Account" link has no live provider to
        // read. Hand it the one this entry was saved with.
        conn->setIdentityProviderUrl(entry.identityProviderUrl);
        m_roster.append(conn, /*persisted=*/true);
        QUrl url(entry.url);
        QString serverName = url.host().isEmpty() ? entry.displayName : url.host();
        m_serverListModel->addServer(serverName, entry.url);
        wireConnection(conn);
    }

    // Saved servers that came back without a token on a system with no
    // keychain: say why once, after the UI is up to hear it.
    {
        bool anyMissing = false;
        for (const auto& entry : saved) anyMissing |= entry.accessToken.isEmpty();
        if (anyMissing && !saved.isEmpty())
            QTimer::singleShot(0, this, [this]() { noteIfNotPersisted(); });
    }

    int savedIndex = m_settings->activeServerIndex();
    if (savedIndex >= 0 && savedIndex < m_roster.count()) {
        setActiveServer(savedIndex);
    }

    // Auth first: the BSFChat ID session (refresh token in the OS keychain).
    m_identitySession = new IdentitySession(this);
    connect(m_identitySession, &IdentitySession::signedOut, this, [this](const QString& reason) {
        // Expired, revoked, or replayed elsewhere. The chat servers already
        // joined stay signed in (they hold their own sessions); only new
        // joins need the browser again.
        m_settings->clearIdentityRecord();
        m_identityAccessToken.clear();
        m_identityAccount = {};
        emit identityAccountChanged();
        emit identitySessionEnded(reason);
    });
    restoreIdentitySession();
}

ServerManager::~ServerManager() = default;

void ServerManager::addServer(const QString& url, const QString& username, const QString& password)
{
    m_discovery.resolve(url, [this, url, username, password](const bsfchat::Resolution& r) {
        if (!r.valid()) {
            emit loginError(url, tr("\"%1\" is not a server address.").arg(url));
            return;
        }
        addServerResolved(r.homeserver, username, password);
    });
}

// Index of the roster entry that would be duplicated by connecting to
// `url` as `userId` (empty userId = "we do not know yet"), or -1.
int ServerManager::existingServerIndex(const QString& url, const QString& userId) const
{
    QList<bsfchat::client::ServerIdentity> ids;
    ids.reserve(m_roster.count());
    for (auto* conn : m_roster.connections()) {
        ids.append({conn ? conn->serverUrl() : QString(),
                    conn ? conn->userId() : QString()});
    }
    return bsfchat::client::indexOfExistingServer(ids, {url, userId});
}

// The add paths' shared answer to "we are already on this server".
//
// Adding a homeserver the user is already connected to used to append a
// whole second connection — second MatrixClient, second SyncLoop, second
// 30-second long poll on the same account, and a second saved row that made
// it permanent across restarts. Re-adding a server is not a rare mistake
// either: "sign out and add it again" was the documented way out of a stale
// session, so the recovery path built the fault.
//
// What the user wants in that situation is this server, signed in. So give
// them that: select it, and re-authenticate it if its session is not
// healthy. Returns true when the request was absorbed and the caller must
// not create anything.
bool ServerManager::adoptExistingServer(int index)
{
    auto* conn = m_roster.at(index);
    if (!conn) return false;

    qWarning() << "servers: already connected to" << conn->serverUrl()
               << "— selecting it instead of adding a second connection";
    setActiveServer(index);

    // Only nudge a session that is actually broken. Re-authenticating a
    // working connection would throw the user into a browser for no reason.
    switch (conn->reconnectAction()) {
    case bsfchat::client::ReconnectAction::Ignore:
        break;                                   // a login is already running
    case bsfchat::client::ReconnectAction::Reauthenticate:
        conn->beginReauth();
        break;
    case bsfchat::client::ReconnectAction::RetryWithToken:
        break;                                   // the token is still good
    }
    emit loginSuccess(conn->serverUrl());
    return true;
}

void ServerManager::addServerResolved(const QString& rawUrl, const QString& username,
                                      const QString& password)
{
    const QString url = bsfchat::normaliseServerUrl(rawUrl);
    if (url.isEmpty()) {
        emit loginError(rawUrl, tr("\"%1\" is not a server address.").arg(rawUrl));
        return;
    }

    if (const int existing = existingServerIndex(url, QString()); existing >= 0) {
        if (adoptExistingServer(existing)) return;
    }

    auto* conn = new ServerConnection(url, this);
    m_roster.append(conn);
    m_serverListModel->addServer(url, url); // Temporary name until login
    wireConnection(conn);

    int index = m_roster.count() - 1;

    connect(conn, &ServerConnection::loginSucceeded, this, [this, conn, index]() {
        onLoginSuccess(conn);
    });
    connect(conn, &ServerConnection::loginFailed, this, [this, conn](const QString& error) {
        onLoginFailed(conn, error);
    });

    conn->login(username, password);
    emit serverAdded(index);

    // Auto-select if first server
    if (m_roster.count() == 1) {
        setActiveServer(0);
    }
}

void ServerManager::registerServer(const QString& url, const QString& username, const QString& password)
{
    m_discovery.resolve(url, [this, url, username, password](const bsfchat::Resolution& r) {
        if (!r.valid()) {
            emit loginError(url, tr("\"%1\" is not a server address.").arg(url));
            return;
        }
        registerServerResolved(r.homeserver, username, password);
    });
}

void ServerManager::registerServerResolved(const QString& rawUrl, const QString& username,
                                           const QString& password)
{
    const QString url = bsfchat::normaliseServerUrl(rawUrl);
    if (url.isEmpty()) {
        emit loginError(rawUrl, tr("\"%1\" is not a server address.").arg(rawUrl));
        return;
    }

    if (const int existing = existingServerIndex(url, QString()); existing >= 0) {
        if (adoptExistingServer(existing)) return;
    }

    auto* conn = new ServerConnection(url, this);
    m_roster.append(conn);
    m_serverListModel->addServer(url, url);
    wireConnection(conn);

    int index = m_roster.count() - 1;

    connect(conn, &ServerConnection::registerSucceeded, this, [this, conn, index]() {
        onLoginSuccess(conn);
    });
    connect(conn, &ServerConnection::registerFailed, this, [this, conn](const QString& error) {
        onLoginFailed(conn, error);
    });

    conn->registerUser(username, password);
    emit serverAdded(index);

    if (m_roster.count() == 1) {
        setActiveServer(0);
    }
}

void ServerManager::checkLoginFlows(const QString& url)
{
    // This used to probe <what the user typed>/_matrix/client/v3/login
    // directly and answer *every* failure with
    // `loginFlowsChecked(url, false, QString(), true)` — "assume
    // password-only". A URL that was not a BSFChat server at all therefore
    // produced a password/register form, which is exactly what happened to
    // someone who typed `bsfchat.com` (the product domain) instead of
    // `chat.bsfchat.com` (the homeserver): the landing site answers that
    // path with an nginx 404 page, the dialog offered to register them on
    // it, and registration failed with the 404 as its error text.
    //
    // Now discovery runs first (so `bsfchat.com` reaches `chat.bsfchat.com`
    // via .well-known when the file is published) and the outcome is
    // reported for what it is.
    m_discovery.resolveAndProbe(url, [this, url](const bsfchat::Discovery& d) {
        const QString resolved = d.resolution.valid() ? d.resolution.homeserver : url;

        // Legacy shape, unchanged arity so existing QML keeps binding. The
        // difference is that passwordAvailable is now the truth.
        emit loginFlowsChecked(resolved, d.probe.oidc(), d.probe.identityProvider,
                               d.probe.password());
        emit serverProbed(url, resolved, bsfchat::loginFlowKindName(d.probe.kind),
                          d.probe.identityProvider, d.resolution.redirected(),
                          d.resolution.note);
    });
}

QString ServerManager::serverUrlKey(const QString& url) const
{
    const QString normalised = bsfchat::normaliseServerUrl(url);
    if (normalised.isEmpty()) return {};
    return bsfchat::client::serverComparisonKey(normalised);
}

void ServerManager::addServerWithOidc(const QString& url)
{
    m_discovery.resolve(url, [this, url](const bsfchat::Resolution& r) {
        if (!r.valid()) {
            emit loginError(url, tr("\"%1\" is not a server address.").arg(url));
            return;
        }
        addServerWithOidcResolved(r.homeserver);
    });
}

void ServerManager::addServerWithOidcResolved(const QString& rawUrl, bool allowBrowser)
{
    const QString url = bsfchat::normaliseServerUrl(rawUrl);
    if (url.isEmpty()) {
        emit loginError(rawUrl, tr("\"%1\" is not a server address.").arg(rawUrl));
        return;
    }

    if (const int existing = existingServerIndex(url, QString()); existing >= 0) {
        if (adoptExistingServer(existing)) return;
    }

    auto* conn = new ServerConnection(url, this);
    m_roster.append(conn);
    m_serverListModel->addServer(url, url);
    wireConnection(conn);

    int index = m_roster.count() - 1;

    connect(conn, &ServerConnection::loginSucceeded, this, [this, conn]() {
        onLoginSuccess(conn);
    });
    connect(conn, &ServerConnection::loginFailed, this, [this, conn](const QString& error) {
        onLoginFailed(conn, error);
    });
    // The launch-time restore (allowBrowser = false) must stay invisible: a
    // server it cannot join silently is dropped from this device again with
    // a log line, not a toast — the user did nothing to be told about.
    auto fail = [this, conn, allowBrowser](const QString& error) {
        if (allowBrowser) {
            onLoginFailed(conn, error);
            return;
        }
        qInfo().noquote() << "[identity] not restoring" << conn->serverUrl() << ":" << error;
        const int i = m_roster.indexOf(conn);
        if (i >= 0) removeServer(i);
    };

    // Query login flows to get the identity_provider URL, then start OIDC
    auto* tempClient = new MatrixClient(this);
    tempClient->setHomeserver(url);
    tempClient->getLoginFlows();

    // Single-shot, both of them. A second loginFlowsResult — a retry inside
    // MatrixClient, or the reply arriving after deleteLater() was queued but
    // before it ran — would call loginWithOidc a second time and open a
    // second browser page for one server.
    connect(tempClient, &MatrixClient::loginFlowsResult, this,
            [this, conn, tempClient, allowBrowser, fail](const QJsonArray& flows) {
        QString providerUrl;
        for (const auto& flowVal : flows) {
            QJsonObject flow = flowVal.toObject();
            if (flow.value("type").toString() == "m.login.token") {
                providerUrl = flow.value("identity_provider").toString();
                break;
            }
        }
        tempClient->deleteLater();

        if (providerUrl.isEmpty()) {
            // Through onLoginFailed, like every other way this add can fail:
            // emitting loginError alone left the half-added connection in
            // the sidebar with no credential and no sign-in running — a
            // server entry that could only ever say it was not signed in.
            fail(tr("This server does not offer BSFChat ID sign-in."));
            return;
        }
        if (allowBrowser) {
            signInWithSessionOrBrowser(conn, providerUrl);
            return;
        }
        // Silent or not at all. After the provider started asking for
        // consent per server (invalid_target), a restore that fell back to
        // the browser would open one page per server on the account's list
        // at every launch.
        if (!m_identitySession->servesProvider(providerUrl)) {
            fail(tr("this server uses another identity provider"));
            return;
        }
        QPointer<ServerConnection> guard(conn);
        m_identitySession->requestServerToken(conn->signInResource(),
            [guard, fail](const QString& idToken, const QString& error) {
                if (!guard) return;
                if (!idToken.isEmpty()) guard->loginWithIdToken(idToken);
                else fail(error);
            });
    }, Qt::SingleShotConnection);

    connect(tempClient, &MatrixClient::loginError, this, [tempClient, fail](const QString& error) {
        tempClient->deleteLater();
        fail("Failed to query login flows: " + error);
    }, Qt::SingleShotConnection);

    emit serverAdded(index);

    if (m_roster.count() == 1) {
        setActiveServer(0);
    }
}

void ServerManager::resyncAll()
{
    for (auto* conn : m_roster.connections()) {
        if (conn) conn->resyncNow();
    }
}

void ServerManager::markActiveRoomsRead()
{
    for (auto* conn : m_roster.connections()) {
        if (conn) conn->markActiveRoomRead();
    }
}

void ServerManager::removeServer(int index)
{
    // Leaves nothing behind (C-4): the server is asked to delete the token
    // (POST /logout — a token merely forgotten here stayed valid on the
    // server until it expired), the account's LocalCache file goes, and the
    // keychain entry goes with the settings row (Settings::writeServers).
    if (ServerConnection* conn = m_roster.at(index)) {
        revokeOnServer(conn->homeserverUrl(), conn->accessToken(),
                       m_pusherDeletions ? m_pusherDeletions(conn) : QList<QByteArray>());
        conn->forgetLocalData();
    }
    // All of the ordering — clear the active pointer before anything can
    // observe it, emit activeServerChanged when the pointer *or* the index
    // moves, retire the connection last — lives in ServerRoster::remove so
    // it can be tested without a network (see tests/test_server_roster.cpp).
    m_roster.remove(index);
}

void ServerManager::revokeOnServer(const QString& homeserver, const QString& accessToken,
                                   const QList<QByteArray>& pusherDeletions)
{
    if (homeserver.isEmpty() || accessToken.isEmpty()) return;
    // Its own client, parented here: the connection is retired right after
    // this and would abort a request of its own on the way out.
    auto* client = new MatrixClient(this);
    client->setHomeserver(homeserver);
    client->setAccessToken(accessToken);
    connect(client, &MatrixClient::logoutFinished, client, &QObject::deleteLater);
    if (pusherDeletions.isEmpty()) {
        client->logout();
        return;
    }
    // Delete this device's pushers first, then log out — whatever the
    // deletions answer. The server also drops a session's pushers at logout;
    // this is the explicit half, and it covers a server that does not.
    auto remaining = std::make_shared<int>(int(pusherDeletions.size()));
    for (const QByteArray& body : pusherDeletions) {
        client->setPusher(body, [client, remaining](int, const QByteArray&, bool) {
            if (--*remaining == 0) client->logout();
        });
    }
    // The revocation must not hang on a deletion that never answers.
    QTimer::singleShot(10000, client, [client, remaining]() {
        if (*remaining <= 0) return;
        *remaining = -1;
        client->logout();
    });
}

void ServerManager::leaveServer(int index)
{
    if (index < 0 || index >= m_roster.count()) return;
    ServerConnection* conn = m_roster.at(index);
    const QString url = conn ? conn->serverUrl() : QString();
    // Both spellings: the identity service records the canonical audience
    // form for sign-ins it saw, and the raw URL for ones the app registered.
    const QString canonical = conn ? conn->signInResource() : QString();
    removeServer(index);
    if (url.isEmpty() || !m_identitySession->isSignedIn()) return;
    m_identitySession->requestAccessToken(
        [this, url, canonical](const QString& accessToken, const QString& error) {
            if (accessToken.isEmpty()) {
                qWarning().noquote() << "[identity] could not take" << url
                                     << "off the server list:" << error;
                return;
            }
            auto* api = new IdentityApiClient(m_identityUrl, accessToken, this);
            api->unregisterServer(url);
            if (!canonical.isEmpty() && canonical != url) api->unregisterServer(canonical);
            // Two fire-and-forget requests on one client; it outlives both.
            QTimer::singleShot(30000, api, &QObject::deleteLater);
        });
}

void ServerManager::updateServerUrl(int index, const QString& newUrl)
{
    if (index < 0 || index >= m_roster.count()) return;

    QString url = newUrl.trimmed();
    if (url.isEmpty()) return;
    // Accept a bare host[:port] — default to https, matching the
    // add-server flow. Trailing slashes break path concatenation in
    // MatrixClient, so strip them.
    if (!url.contains(QStringLiteral("://")))
        url = QStringLiteral("https://") + url;
    while (url.endsWith(QLatin1Char('/'))) url.chop(1);

    if (url == m_roster.connections()[index]->serverUrl()) return;

    // Persist first — the saved-servers array is index-aligned with
    // m_connections, and rebuildConnection reads nothing from it, so
    // order doesn't matter beyond crash-safety.
    auto saved = m_settings->savedServers();
    if (const int row = m_roster.savedRow(index); row >= 0 && row < saved.size()) {
        auto entry = saved[row];
        entry.url = url;
        m_settings->updateServer(row, entry);
    }

    // Sidebar tile: show the new host until the server-name state
    // event comes back over sync and pushName overwrites it.
    QUrl parsed(url);
    QString name = parsed.host().isEmpty() ? url : parsed.host();
    m_serverListModel->updateServer(index, name, url);

    rebuildConnection(index, url);
}

void ServerManager::reconnectServer(int index)
{
    auto* conn = m_roster.at(index);
    if (!conn) return;

    // The decision itself lives in SessionAuth (net/SessionAuth.h) so the
    // rule that matters — a token the homeserver has already rejected can
    // never be retried into working — is pinned by tests/test_session_auth.cpp
    // instead of being re-derived here.
    switch (conn->reconnectAction()) {
    case bsfchat::client::ReconnectAction::Ignore:
        return;                                  // a login is already running
    case bsfchat::client::ReconnectAction::Reauthenticate:
        conn->beginReauth();
        return;
    case bsfchat::client::ReconnectAction::RetryWithToken:
        rebuildConnection(index, conn->serverUrl());
        return;
    }
}

void ServerManager::reauthenticateServer(int index)
{
    if (auto* conn = m_roster.at(index)) conn->beginReauth();
}

void ServerManager::rebuildConnection(int index, const QString& url, bool freshSession)
{
    auto* old = m_roster.connections()[index];

    // A voice session can't survive its connection — leave cleanly so
    // peers get hangups instead of waiting out the dead-peer grace.
    if (old->inVoiceChannel()) old->leaveVoiceChannel();

    // Credentials come off the live object rather than settings so a
    // rebuild works even for a connection whose login predates this
    // process (restored) or whose settings row is missing.
    auto* conn = new ServerConnection(url, this);
    if (freshSession) conn->requireFullSync();
    conn->setCredentials(old->userId(), old->accessToken(),
                         old->deviceId(), old->displayName());
    // Same source as the credentials, and for the same reason: the live
    // object's answer already folds in whatever the restore path seeded,
    // so this carries the provider across a rebuild either way.
    conn->setIdentityProviderUrl(old->identityProviderUrl());
    wireConnection(conn);

    // Swaps the slot and emits activeServerChanged if this was the active
    // one — still before `old` is retired, below.
    m_roster.replace(index, conn);

    old->disconnectFromServer();
    old->deleteLater();

    // NotificationManager and the screen/camera controllers subscribe
    // per-connection; removed+added for the same index makes them drop
    // the dead object and wire the replacement.
    emit serverRemoved(index);
    emit serverAdded(index);
}

void ServerManager::setActiveServer(int index)
{
    // Persists the index, emits activeServerChanged and restores the last
    // open channel via the hooks installed in the constructor.
    m_roster.setActive(index);
}

ServerConnection* ServerManager::voiceServer() const
{
    // Normally at most one connection is in voice; if the user manages
    // to be in voice on two servers, the first (oldest) wins — the
    // controllers can only broadcast into one mesh anyway.
    for (auto* conn : m_roster.connections()) {
        if (conn && conn->inVoiceChannel()) return conn;
    }
    return nullptr;
}

ServerConnection* ServerManager::callServer() const
{
    if (auto* vs = voiceServer()) return vs;
    for (auto* conn : m_roster.connections()) {
        if (conn && conn->voiceConnecting()) return conn;
    }
    return nullptr;
}

void ServerManager::showCall()
{
    ServerConnection* conn = callServer();
    if (!conn) return;
    const int index = m_roster.indexOf(conn);
    if (index < 0) return;
    if (m_viewingDms) setViewingDms(false);
    if (index != activeServerIndex()) setActiveServer(index);
    conn->showVoiceRoom();
}

void ServerManager::configurePushToTalk(bool enabled, const QString& sequence)
{
    m_pttKeys->configure(enabled, sequence);
}

QString ServerManager::pttSequenceFor(int key, int modifiers) const
{
    return PttKeyFilter::sequenceFor(key, Qt::KeyboardModifiers(modifiers));
}

QString ServerManager::pttKeyProblem(const QString& sequence) const
{
    return PttKeyFilter::problem(sequence);
}

QString ServerManager::pttKeyDisplay(const QString& sequence) const
{
    return QKeySequence(sequence, QKeySequence::PortableText)
        .toString(QKeySequence::NativeText);
}

void ServerManager::setPttCapturing(bool capturing)
{
    m_pttKeys->setSuspended(capturing);
}

void ServerManager::setPttPressed(bool pressed)
{
    m_pttButtonHeld = pressed;
    applyPtt();
}

void ServerManager::applyPtt()
{
    const bool pressed = m_pttKeyHeld || m_pttButtonHeld;
    auto* vs = voiceServer();
    if (vs) vs->setPttPressed(pressed);
    // A release reaches every connection, so a key held across a server
    // switch or a leave can never leave some session's PTT stuck open.
    if (!pressed) {
        for (auto* conn : m_roster.connections())
            if (conn && conn != vs) conn->setPttPressed(false);
    }
}

void ServerManager::setViewingDms(bool v)
{
    if (m_viewingDms == v) return;
    m_viewingDms = v;
    emit viewingDmsChanged();
    // Leaving the @ view while a DM is open: the server view shows that
    // server's channel, not the DM highlighted in its sidebar.
    if (!v && m_roster.active()) m_roster.active()->showChannelInsteadOfDirectRoom();
}

void ServerManager::openRoom(int serverIndex, const QString& roomId)
{
    if (serverIndex < 0 || serverIndex >= m_roster.count() || roomId.isEmpty()) return;
    // The switch must not restore (and history-fill) that server's last
    // channel first, only to leave it again for `roomId` (audit 3).
    m_switchingForRoom = true;
    setActiveServer(serverIndex);
    m_switchingForRoom = false;
    if (auto* conn = m_roster.active()) conn->setActiveRoom(roomId);
}

// Called on every wired connection's activeRoomIdChanged — keeps
// `viewingDms` true whenever the user is reading a DM, so the
// sidebar's @ chip stays highlighted even if they got there via a
// message-link deep-link or last-channel-restore that never went
// through the DM list.
static void syncViewingDmsForConnection(ServerManager* mgr,
                                         ServerConnection* conn)
{
    if (!mgr || !conn) return;
    if (conn != mgr->activeServer()) return;  // only care about the
                                              // foreground server
    QString rid = conn->activeRoomId();
    if (rid.isEmpty()) return;
    if (conn->isDirectRoom(rid)) {
        mgr->setViewingDms(true);
    }
}

QVariantList ServerManager::allDirectRooms() const
{
    QVariantList out;
    for (int i = 0; i < m_roster.count(); ++i) {
        ServerConnection* conn = m_roster.connections()[i];
        if (!conn) continue;
        QVariantList rooms = conn->directRooms();
        for (const QVariant& v : rooms) {
            QVariantMap m = v.toMap();
            m[QStringLiteral("serverUrl")] = conn->serverUrl();
            m[QStringLiteral("serverName")] = conn->serverName();
            m[QStringLiteral("serverIndex")] = i;

            // Unread pull: we don't currently expose per-room
            // unread count as a simple scalar on ServerConnection,
            // but the channel-list model tracks it. Look it up via
            // RoomListModel for this room id.
            int unread = 0;
            if (auto* rlm = conn->roomListModel()) {
                QString roomId = m.value("roomId").toString();
                for (int r = 0; r < rlm->rowCount(); ++r) {
                    auto rid = rlm->data(rlm->index(r),
                        RoomListModel::RoomIdRole).toString();
                    if (rid == roomId) {
                        unread = rlm->data(rlm->index(r),
                            RoomListModel::UnreadCountRole).toInt();
                        break;
                    }
                }
            }
            m[QStringLiteral("unreadCount")] = unread;

            out.append(m);
        }
    }
    std::sort(out.begin(), out.end(),
        [](const QVariant& a, const QVariant& b) {
            return a.toMap().value("lastMessageTime").toLongLong()
                 > b.toMap().value("lastMessageTime").toLongLong();
        });
    return out;
}

void ServerManager::recomputeDirectUnread()
{
    int total = 0;
    for (auto* conn : m_roster.connections())
        if (conn) total += conn->directUnreadCount() + conn->directInviteCount();
    if (total == m_directUnreadCount) return;
    m_directUnreadCount = total;
    emit directUnreadCountChanged();
}

QVariantList ServerManager::allDirectInvites() const
{
    QVariantList out;
    for (int i = 0; i < m_roster.count(); ++i) {
        ServerConnection* conn = m_roster.connections()[i];
        if (!conn) continue;
        for (const QVariant& v : conn->pendingInvites()) {
            QVariantMap m = v.toMap();
            if (!m.value(QStringLiteral("isDirect")).toBool()) continue;
            m[QStringLiteral("serverUrl")] = conn->serverUrl();
            m[QStringLiteral("serverName")] = conn->serverName();
            m[QStringLiteral("serverIndex")] = i;
            out.append(m);
        }
    }
    return out;
}

QVariantList ServerManager::searchKnownUsers(const QString& query,
                                               int limit) const
{
    if (limit <= 0) limit = 12;
    QVariantList out;
    // Per-connection fetch (they're cheap — bounded by members seen
    // in recent /sync) then merge-and-trim. We don't try to de-dup
    // across servers: the same MXID on two different servers is two
    // distinct chat identities, and a user might want to DM either.
    for (int i = 0; i < m_roster.count(); ++i) {
        ServerConnection* conn = m_roster.connections()[i];
        if (!conn) continue;
        auto hits = conn->searchKnownUsers(query, limit);
        for (QVariant& v : hits) {
            QVariantMap m = v.toMap();
            m[QStringLiteral("serverUrl")] = conn->serverUrl();
            m[QStringLiteral("serverName")] = conn->serverName();
            m[QStringLiteral("serverIndex")] = i;
            out.append(m);
            if (int(out.size()) >= limit) return out;
        }
    }
    return out;
}

void ServerManager::wireConnection(ServerConnection* conn)
{
    // Keep the sidebar's per-server unread dot in sync with this
    // connection's hasUnread. The index can shift as servers are added or
    // removed, so resolve it at signal-emission time.
    // Real counts now, not 0/1: the rail's screen-reader name reads them
    // ("3 unread"), and mentions get their own badge (audit 3).
    auto pushUnread = [this, conn]() {
        int idx = m_roster.indexOf(conn);
        if (idx < 0) return;
        m_serverListModel->setUnreadCount(idx, conn->unreadCount());
        m_serverListModel->setMentionCount(idx, conn->mentionCount());
        recomputeDirectUnread();
    };
    connect(conn, &ServerConnection::hasUnreadChanged, this, pushUnread);
    pushUnread();

    connect(conn, &ServerConnection::activeVoiceRoomIdChanged,
            this, &ServerManager::voiceServerChanged);
    connect(conn, &ServerConnection::activeVoiceRoomIdChanged,
            this, &ServerManager::callServerChanged);
    connect(conn, &ServerConnection::voiceConnectingChanged,
            this, &ServerManager::callServerChanged);
    connect(conn, &ServerConnection::voiceErrorChanged, this, [this, conn]() {
        const QString message = conn->voiceError();
        if (!message.isEmpty()) emit voiceErrorRaised(conn->serverName(), message);
    });

    // One call at a time, app-wide (V2-4). Joining voice on server B used
    // to leave server A's call running: two VoiceEngines, two microphones
    // and, on macOS, two VoiceProcessingIO units fighting over the same
    // hardware. Direct connection, so A's local teardown (which is now
    // synchronous and cheap) is done before B's join is even queued.
    connect(conn, &ServerConnection::aboutToJoinVoice, this, [this, conn]() {
        for (auto* other : m_roster.connections()) {
            // leaveVoiceChannel() is a no-op on a connection with nothing
            // held, queued or in flight.
            if (other && other != conn) other->leaveVoiceChannel();
        }
    }, Qt::DirectConnection);

    // whoami reconciliation found a stale/corrupt persisted user id and
    // fixed it in memory — rewrite the stored entry so the correction
    // sticks across restarts. Only the identity fields change; tokens
    // stay as persisted.
    connect(conn, &ServerConnection::identityCorrected, this, [this, conn]() {
        const int row = m_roster.savedRow(m_roster.indexOf(conn));
        if (row < 0) return;
        auto servers = m_settings->savedServers();
        if (row >= servers.size()) return;
        auto entry = servers[row];
        entry.userId = conn->userId();
        entry.displayName = conn->displayName();
        m_settings->updateServer(row, entry);
    });

    // Keep the sidebar's label and tooltip in sync with the server-wide
    // name. serverName() falls back to hostname when no name is set.
    auto pushName = [this, conn]() {
        int idx = m_roster.indexOf(conn);
        if (idx < 0) return;
        m_serverListModel->updateServer(idx, conn->serverName(), conn->serverUrl());
    };
    connect(conn, &ServerConnection::serverNameChanged, this, pushName);

    // Same pattern for the server icon — push the resolved HTTP URL
    // into the list model's IconUrlRole whenever it changes.
    auto pushIcon = [this, conn]() {
        int idx = m_roster.indexOf(conn);
        if (idx < 0) return;
        m_serverListModel->setIconUrl(idx, conn->serverAvatarUrl());
    };
    connect(conn, &ServerConnection::serverAvatarUrlChanged, this, pushIcon);
    pushIcon();

    // When the active room becomes a DM (from any code path — user
    // click, notification deep-link, last-room-restore), flip into
    // DM view so the sidebar highlighting reflects reality.
    connect(conn, &ServerConnection::activeRoomIdChanged, this,
        [this, conn]() { syncViewingDmsForConnection(this, conn); });

    // Persist credentials on every successful authentication, whoever
    // started it: the add-server flow, a registration, or a
    // re-authentication on a connection restored from settings. Wired here
    // rather than in the add-server path because the restore path has no
    // add-server path to wire.
    connect(conn, &ServerConnection::loginSucceeded, this,
            [this, conn]() { persistCredentials(conn); });

    // Re-authentication through the BSFChat ID session when the server
    // trusts it: no browser for a token that merely expired. Falls back to
    // the browser exactly as a join does (consent missing, session ended).
    {
        QPointer<ServerConnection> guard(conn);
        conn->setOidcSignIn([this, guard](const QString& providerUrl) {
            if (guard) signInWithSessionOrBrowser(guard, providerUrl);
        });
        conn->setIdentityGrantHooks(
            [this](const QString& providerUrl) {
                return m_identitySession->heldRefreshTokenFor(providerUrl);
            },
            [this](const QString& providerUrl, const QString& refreshToken, bool spentHeld) {
                adoptBrowserGrant(providerUrl, refreshToken, spentHeld);
            });
    }
    connect(conn, &ServerConnection::registerSucceeded, this,
            [this, conn]() { persistCredentials(conn); });

    // The homeserver has rejected this connection's token. Blank the stored
    // copy so a relaunch cannot quietly redial with a credential we already
    // know is dead — which is what made the expired state survive restarts
    // and leave "remove and re-add the server" as the only way out.
    connect(conn, &ServerConnection::sessionExpired, this,
        [this, conn](const QString&) {
            const int row = m_roster.savedRow(m_roster.indexOf(conn));
            if (row < 0) return;
            auto saved = m_settings->savedServers();
            if (row >= saved.size()) return;
            if (saved[row].accessToken.isEmpty()) return;
            auto entry = saved[row];
            entry.accessToken.clear();
            m_settings->updateServer(row, entry);
        });

    // The account this connection was for no longer exists. Nothing is left to
    // reconnect to, so the entry goes — credential and all. Wired here rather
    // than left to the dialog because a sidebar entry for a deleted account is
    // a login prompt that can never be satisfied, and because the CONNECTION
    // does not know its own index.
    connect(conn, &ServerConnection::accountDeactivated, this,
        [this, conn](const QString&) {
            const int idx = m_roster.indexOf(conn);
            if (idx < 0) return;
            // remove() retires the connection, so nothing below may touch
            // `conn`. m_roster.remove is also what clears the persisted entry
            // (see ServerRoster::remove and its hooks) — the same path the
            // user's own "remove server" takes, which is what this now is.
            m_roster.remove(idx);
        });

    // Re-auth needs a sidebar index to be actionable from QML; the
    // connection does not know its own.
    connect(conn, &ServerConnection::reauthPasswordRequired, this,
        [this, conn](const QString& serverUrl, const QString& userId) {
            const int idx = m_roster.indexOf(conn);
            if (idx < 0) return;
            emit reauthPasswordRequired(idx, serverUrl, userId);
        });
    connect(conn, &ServerConnection::reauthFailed, this,
        [this, conn](const QString& error) {
            const int idx = m_roster.indexOf(conn);
            if (idx < 0) return;
            emit reauthFailed(idx, conn->serverUrl(), error);
        });
    // No index needed: the link is the whole message, and it is the same
    // message wherever the sign-in was started from.
    connect(conn, &ServerConnection::browserOpenFailed, this,
            &ServerManager::browserOpenFailed);

    // A re-auth came back as a different account (C-8). The credentials are
    // already persisted (loginSucceeded fired first, above); what has to go
    // is every piece of state the old account left on this object. A fresh
    // ServerConnection is exactly what a brand-new login gets — empty
    // timelines, room and member lists, unread state, and a LocalCache
    // bound to the new account — so build one rather than try to empty this
    // one field by field. Queued: this fires from inside the old object's
    // login handler, which should finish before the object is retired.
    connect(conn, &ServerConnection::accountSwitched, this,
        [this, conn](const QString&, const QString&) {
            const int idx = m_roster.indexOf(conn);
            if (idx < 0) return;
            rebuildConnection(idx, conn->serverUrl(), /*freshSession=*/true);
        }, Qt::QueuedConnection);

    connect(conn, &ServerConnection::pendingInvitesChanged, this,
            [this]() { recomputeDirectUnread(); });
    connect(conn, &ServerConnection::destroyed, this,
            [this]() { QMetaObject::invokeMethod(this, [this]() { recomputeDirectUnread(); },
                                                 Qt::QueuedConnection); });

    connect(conn, &ServerConnection::inviteReceived, this,
        [this, conn](const QString& roomId, const QString& roomName,
                     const QString& inviterName, bool isDirect) {
            const int idx = m_roster.indexOf(conn);
            if (idx < 0) return;
            emit inviteReceived(idx, roomId, roomName, inviterName, isDirect);
        });

    // Settings plumbed in so the mic gate can read voiceMode / PTT.
    conn->setSettings(m_settings);
}

void ServerManager::loginWithIdentity(const QString& identityUrl) {
    // Open the identity portal in the browser — the user logs in there,
    // and can see their server list. Future: auto-fetch the list and
    // connect each server programmatically.
    QString url = identityUrl.isEmpty() ? QStringLiteral("https://id.bsfchat.com") : identityUrl;
    bsfchat::openExternalUrl(QUrl(url + "/profile.html"));
}

void ServerManager::registerServerMembership(const QString& identityUrl,
                                              const QString& serverUrl,
                                              const QString& serverName) {
    // Fire-and-forget POST to register this server with the identity provider.
    // Uses the identity session cookie (HttpOnly, set during OIDC).
    // In practice, QNetworkAccessManager doesn't share cookies with the
    // browser session, so this POST won't have the session. For a proper
    // implementation, the client would need its own identity access token.
    // Deferred to a follow-up — for now the identity portal's UI is the
    // source of truth for server membership.
    Q_UNUSED(identityUrl);
    Q_UNUSED(serverUrl);
    Q_UNUSED(serverName);
}

void ServerManager::onLoginSuccess(ServerConnection* conn)
{
    int index = m_roster.indexOf(conn);
    if (index < 0) return;

    // Use the server hostname as display name for the sidebar icon
    QUrl url(conn->serverUrl());
    QString serverDisplayName = url.host();
    if (serverDisplayName.isEmpty()) serverDisplayName = conn->serverUrl();
    m_serverListModel->updateServer(index, serverDisplayName, conn->serverUrl());
    emit loginSuccess(conn->serverUrl());

    // The credentials themselves are written by persistCredentials(), wired
    // in wireConnection() so EVERY connection's login is persisted — not just
    // the ones added in this process. The version that lived here ran only
    // for freshly-added servers and only ever appended, so a restored
    // connection that re-authenticated saved nothing at all.

    // If we have a live identity session, push this server to the user's
    // membership list so next launch auto-restores it. Fire and forget — if
    // the token has expired or the identity service is unreachable, it's
    // not worth failing the whole login over.
    if (m_identityApi && !m_identityAccessToken.isEmpty()) {
        m_identityApi->registerServer(conn->serverUrl(), serverDisplayName);
    }
}

void ServerManager::noteIfNotPersisted()
{
    if (m_warnedNotPersisted || m_settings->credentialsPersist()) return;
    m_warnedNotPersisted = true;
    emit credentialsNotPersisted(
        tr("This system has no secure credential store (keychain), so BSFChat "
           "does not save your sign-in. You will need to sign in again the next "
           "time BSFChat starts."));
}

void ServerManager::persistCredentials(ServerConnection* conn)
{
    const int index = m_roster.indexOf(conn);
    if (index < 0) return;
    noteIfNotPersisted();

    Settings::ServerEntry entry;
    entry.url = conn->serverUrl();
    entry.userId = conn->userId();
    entry.accessToken = conn->accessToken();
    entry.deviceId = conn->deviceId();
    entry.displayName = conn->displayName();
    // The provider this connection actually signed in against, falling back
    // to the identity-first flow's URL. It used to be m_identityUrl
    // unconditionally, which is empty for every entry created by a password
    // login or a per-server OIDC add.
    //
    // Read this before concluding an empty value here explains an auth
    // failure — it does not, and the shape of the field invites exactly that
    // inference. NOTHING READS THE PERSISTED FIELD. Its only would-be
    // consumer is the "Manage Account" link (ChannelList.qml), which calls
    // ServerConnection::identityProviderUrl() — the LIVE IdentityClient, not
    // this row — and hard-codes id.bsfchat.com when that is empty. And
    // beginReauth() deliberately re-reads the flows from the server on every
    // attempt, because a provider stored once at first login goes stale the
    // moment a deployment changes IdP. A wrong or empty value here cannot
    // strand anybody. (Wiring it up for the Manage Account link, so a
    // self-hosted IdP survives a restart, is a separate change.)
    const QString provider = conn->identityProviderUrl();
    entry.identityProviderUrl = provider.isEmpty() ? m_identityUrl : provider;

    // By saved row, not roster index: sign-ins still pending sit in the
    // roster without a row, and two can finish in either order.
    if (const int row = m_roster.savedRow(index); row >= 0) {
        // In place. Appending would leave the live token in a duplicate row
        // while the restore path kept reading the dead one from this row.
        m_settings->updateServer(row, entry);
    } else {
        m_settings->insertServer(m_roster.markPersisted(index), entry);
        // The insert shifts the rows below it, and an active server that
        // was this one could not be saved while it had no row.
        if (const int active = m_roster.savedRow(m_roster.activeIndex()); active >= 0)
            m_settings->setActiveServerIndex(active);
    }
}

void ServerManager::onLoginFailed(ServerConnection* conn, const QString& error)
{
    int index = m_roster.indexOf(conn);
    emit loginError(conn->serverUrl(), error);

    // Remove the failed connection
    if (index >= 0) {
        removeServer(index);
    }
}

void ServerManager::forgetIdentitySession()
{
    // Signing out of BSFChat ID on this device removes the refresh token
    // from the keychain too; otherwise the next launch would quietly sign
    // straight back in.
    m_identitySession->signOut();
    m_settings->clearIdentityRecord();
    m_identityAccessToken.clear();
    m_identityAccount = {};
    if (m_identityApi) {
        m_identityApi->deleteLater();
        m_identityApi = nullptr;
    }
    // The browser flow object is kept: it owns a listening socket and a
    // PKCE verifier for an attempt that may still be in the air, and
    // tearing it down from here is how you get a second flow racing the
    // first. loginWithIdentityAndSync already disconnects it before reuse.
    emit identityAccountChanged();
}

// Fetch the account's server list with the current identity access token and
// join every server not already in the roster. With a signed-in session each
// join is silent (addServerWithOidcResolved -> IdentitySession); that is what
// makes a new device fill itself in after one sign-in. `interactive` is false
// for the restore at launch, which must not pop errors or close dialogs.
// Join without the browser when we can. A server that trusts the BSFChat ID
// this device is signed in to gets an id_token straight from the identity
// session (one refresh, no page, no consent click: choosing the server in
// the app IS the consent). Anything else — another identity provider, no
// session, or a session the provider has ended — falls back to the browser
// sign-in, exactly as before.
void ServerManager::signInWithSessionOrBrowser(ServerConnection* conn, const QString& providerUrl)
{
    if (!m_identitySession->servesProvider(providerUrl)) {
        conn->loginWithOidc(providerUrl);
        return;
    }
    const QString resource = conn->signInResource();
    QPointer<ServerConnection> guard(conn);
    m_identitySession->requestServerToken(resource,
        [this, guard, providerUrl](const QString& idToken, const QString& error) {
            if (!guard) return; // removed while we waited
            if (!idToken.isEmpty()) {
                guard->loginWithIdToken(idToken);
                return;
            }
            qInfo().noquote() << "[identity] silent join failed, using the browser:" << error;
            guard->loginWithOidc(providerUrl);
        });
}

// A per-server browser sign-in that was handed our refresh token (I2-2):
// the provider moved the old grant's consents into the new grant, plus the
// consent just given, and ended the old one. The session follows it, or the
// next silent join to this server would hit invalid_target and open the
// browser again, forever. A sign-in that was not handed our token leaves
// the session alone.
void ServerManager::adoptBrowserGrant(const QString& providerUrl, const QString& refreshToken,
                                      bool spentHeld)
{
    if (!spentHeld) return;
    if (refreshToken.isEmpty()) {
        m_identitySession->forgetSpent();
        return;
    }
    m_identitySession->adopt(providerUrl, refreshToken);
    if (!m_identitySession->isPersisted()) noteIfNotPersisted();
}

bool ServerManager::usesSignedInIdentity(const QString& providerUrl) const
{
    return m_identitySession->servesProvider(providerUrl);
}

bool ServerManager::identitySignedIn() const
{
    return m_identitySession->isSignedIn();
}

bool ServerManager::identityRemembered() const
{
    return m_identitySession->isPersisted();
}

// At launch: pick the BSFChat ID session back up from the keychain, renew it,
// and join any server on the account's list this device does not have yet.
// Silent throughout — nothing here may pop a dialog or open a browser.
void ServerManager::restoreIdentitySession()
{
    const auto record = m_settings->identityRecord();
    if (record.providerUrl.isEmpty()) return;
    if (!m_identitySession->restore(record.providerUrl)) {
        // The keychain no longer has it (removed, another machine's
        // settings copied over, or no keychain this run): signed out.
        m_settings->clearIdentityRecord();
        return;
    }
    m_identityUrl = m_identitySession->providerUrl();
    m_identityAccount.name = record.accountName;
    m_identityAccount.subject = record.accountId;
    emit identityAccountChanged();
    m_identitySession->requestAccessToken(
        [this](const QString& accessToken, const QString& error) {
            if (accessToken.isEmpty()) {
                qWarning().noquote() << "[identity] could not renew the session at launch:" << error;
                return;
            }
            m_identityAccessToken = accessToken;
            fetchIdentityServers(/*interactive=*/false);
        });
}

void ServerManager::fetchIdentityServers(bool interactive)
{
    // (Re)build the API client bound to this fresh token.
    if (m_identityApi) {
        // disconnect BEFORE deleteLater: the old object outlives this
        // statement by an event-loop turn, and a /api/servers reply
        // still in flight on it would deliver a second serversFetched
        // into the handler below — which adds servers, which starts
        // sign-ins. Once was the design; twice is the fan-out.
        m_identityApi->disconnect(this);
        m_identityApi->deleteLater();
        m_identityApi = nullptr;
    }
    m_identityApi = new IdentityApiClient(m_identityUrl, m_identityAccessToken, this);

    connect(m_identityApi, &IdentityApiClient::serversFetched, this,
        [this, interactive](const QJsonArray& servers) {
            QStringList addedUrls;
            for (const auto& v : servers) {
                QJsonObject obj = v.toObject();
                QString serverUrl = obj.value("server_url").toString();
                if (serverUrl.isEmpty()) continue;

                // Skip servers we're already connected to — the user
                // might re-run the sync while connections exist.
                //
                // Through the shared comparison, not a raw string
                // ==. This check DID exist and could still miss: it
                // compared the URL the identity service returned
                // against the normalised one already in the roster,
                // so a trailing slash, a difference in case or an
                // explicit :443 was enough to add a second
                // connection to a homeserver already open. See
                // net/ServerDedup.h.
                if (existingServerIndex(serverUrl, QString()) >= 0) continue;

                addedUrls.append(serverUrl);
                // Already a canonical homeserver URL from the
                // identity service — normalise it, but don't spend
                // a .well-known round trip per server re-deriving
                // what it just told us.
                addServerWithOidcResolved(serverUrl, /*allowBrowser=*/interactive);
            }

            // D-M8: an identity account that belongs to NO server used
            // to reach here with an empty list, and identityLoginComplete
            // closes the login dialog — so the sign-in appeared to
            // succeed, the dialog vanished, and the user was left
            // looking at an empty app with nothing said. Report it on
            // the error channel instead, which the dialog already
            // surfaces inline while staying open, so the "add a server
            // by URL" path is still in front of them.
            //
            // Note the condition is on the SERVER LIST, not on
            // addedUrls: adding nothing because every server is already
            // connected is an ordinary success (the user re-ran the
            // sync), and must not be reported as a failure.
            if (!interactive) return; // a silent restore at launch says nothing
            if (servers.isEmpty()) {
                emit identityHasNoServers();
                return;
            }

            emit identityLoginComplete(addedUrls);
        }, Qt::SingleShotConnection);

    connect(m_identityApi, &IdentityApiClient::fetchFailed, this,
        [this, interactive](const QString& error) {
            if (interactive) emit identityLoginFailed(error);
            else qWarning().noquote() << "[identity] server list sync failed:" << error;
        });

    m_identityApi->fetchServers();
}

void ServerManager::completeIdentityLogin(const QString& idToken,
                                          const QString& accessToken,
                                          const QString& refreshToken)
{
    m_identityAccessToken = accessToken;

    // Name the account before anything else happens. The browser
    // may have completed this whole flow from an existing session
    // without showing the user a thing, so this is the only
    // opportunity to say who is being signed in — and the only one
    // at all for an account with no servers, which never produces
    // a ServerConnection to ask afterwards. Read-only; the token
    // was already checked for audience and nonce upstream.
    m_identityAccount = bsfchat::idTokenAccount(idToken);

    // Auth first: keep the session. The refresh token goes to the OS
    // keychain only (IdentitySession / SecretStore), and is what lets
    // every later join, and the next launch, skip the browser. Adopted
    // BEFORE the server list is fetched, so the joins that fetch
    // starts already go through it rather than opening the browser
    // once per server.
    // The exchange carried our old refresh token (I2-2) and the provider has
    // ended that grant; never present it again.
    if (refreshToken.isEmpty() && m_identityClient->spentHeldRefreshToken())
        m_identitySession->forgetSpent();
    if (!refreshToken.isEmpty()) {
        m_identitySession->adopt(m_identityUrl, refreshToken);
        if (!m_identitySession->isPersisted()) noteIfNotPersisted();
        m_settings->setIdentityRecord(
            {m_identityUrl, m_identityAccount.name, m_identityAccount.subject});
    }
    emit identityAccountChanged();

    fetchIdentityServers(/*interactive=*/true);
}

void ServerManager::onInterruptedLoginRecovered(const QString& providerUrl,
                                                const QString& resource,
                                                const QString& idToken,
                                                const QString& accessToken,
                                                const QString& refreshToken)
{
    // A sign-in the OS killed us in the middle of, finished from the
    // persisted request (IdentityClient::resumeInterruptedSignIn, M2-5).
    if (resource.isEmpty()) {
        // The account-level sign-in: exactly what loginWithIdentityAndSync's
        // completion does, against the provider the attempt was made at.
        m_identityUrl = providerUrl;
        completeIdentityLogin(idToken, accessToken, refreshToken);
        return;
    }
    // A chat server's sign-in. It can only land on a connection that was
    // restored at launch (a re-authentication); a server that was still
    // being ADDED died with the process and has to be added again.
    for (auto* conn : m_roster.connections()) {
        if (conn && oidc::resourceForHomeserver(conn->homeserverUrl()) == resource) {
            conn->loginWithIdToken(idToken);
            return;
        }
    }
    emit identityLoginFailed(oidc::interruptedSignInMessage());
}

bool ServerManager::hasIdentityAccount() const
{
    if (!m_identityUrl.isEmpty() || !m_settings->identityRecord().providerUrl.isEmpty())
        return true;
    auto* active = activeServer();
    return active && !active->identityProviderUrl().isEmpty();
}

QString ServerManager::identityAccountDeletionUrl() const
{
    QString issuer = m_identityUrl;
    if (issuer.isEmpty()) issuer = m_settings->identityRecord().providerUrl;
    if (issuer.isEmpty() && activeServer()) issuer = activeServer()->identityProviderUrl();
    if (issuer.isEmpty()) issuer = QStringLiteral("https://id.bsfchat.com");
    while (issuer.endsWith('/')) issuer.chop(1);
    QUrl url(issuer + QStringLiteral("/profile.html"));
    // The provider's account page, where "Delete Account" sits on the first
    // tab. The fragment is for a section anchor the page does not have yet
    // (identity/web/profile.html); without it the page still opens on the
    // right tab, so it is harmless either way.
    url.setFragment(QStringLiteral("delete"));
    if (!url.isValid() || url.scheme() != QLatin1String("https")) return QString();
    return url.toString(QUrl::FullyEncoded);
}

bool ServerManager::openIdentityAccountDeletion()
{
    const QString url = identityAccountDeletionUrl();
    if (url.isEmpty()) return false;
    return IdentityClient::openProviderPage(QUrl(url));
}

void ServerManager::loginWithIdentityAndSync(const QString& identityUrl)
{
    // Normalise the identity URL. Empty means "default to the hosted
    // BSFChat identity service".
    QString normalized = identityUrl.trimmed();
    if (normalized.isEmpty()) {
        normalized = QStringLiteral("https://id.bsfchat.com");
    }
    while (normalized.endsWith('/'))
        normalized.chop(1);
    m_identityUrl = normalized;

    // Reuse the existing OIDC PKCE browser flow. The identity service's
    // /authorize, /token etc. are the same endpoints IdentityClient already
    // talks to, so we can point it at the identity URL itself — the access
    // token we get back is just a session ID in the identity's session
    // table, which its /api/servers handlers accept as Bearer auth.
    if (!m_identityClient) {
        m_identityClient = new IdentityClient(this);
    } else {
        // Disconnect any stale signal connections from a previous attempt.
        m_identityClient->disconnect(this);
    }

    m_identityClient->setHeldRefreshTokenSource([this](const QString& provider) {
        return m_identitySession->heldRefreshTokenFor(provider);
    });
    connect(m_identityClient, &IdentityClient::loginCompleted, this,
            &ServerManager::completeIdentityLogin);

    connect(m_identityClient, &IdentityClient::loginFailed, this,
        [this](const QString& error) {
            emit identityLoginFailed(error);
        });

    // Deliberately not identityLoginFailed: that one closes the dialog's
    // spinner and reads as "this is over", and this attempt is not over —
    // the loopback listener is up and waiting for the link the user is
    // about to open themselves.
    connect(m_identityClient, &IdentityClient::browserOpenFailed, this,
            &ServerManager::browserOpenFailed);

    m_identityClient->startLogin(m_identityUrl);
}

void ServerManager::leaveAllVoice()
{
    QList<VoiceSession*> sessions;
    for (auto* conn : m_roster.connections()) {
        if (!conn) continue;
        // leaveVoiceChannel() no-ops when there is no session, so this is
        // safe to fire on every connection even if only one is in voice.
        const bool wasInVoice = conn->isLeavingVoice();
        conn->leaveVoiceChannel();
        if (wasInVoice) sessions.append(conn->voiceSession());
    }
    if (sessions.isEmpty()) return;

    // V-H3. This runs from aboutToQuit: without the wait the POST is
    // queued on QNetworkAccessManager and the process exits before the
    // socket is written, so the leave never leaves the machine and the
    // user lingers in the channel until the server's ghost reaper
    // catches up 30–40 s later. Bounded, because a hung server must not
    // stop somebody quitting.
    if (!voice::waitForSessionsToSettle(sessions, kQuitLeaveTimeoutMs)) {
        qWarning("[voice] quit: voice leave did not complete within %d ms — "
                 "the server will reap the membership instead",
                 kQuitLeaveTimeoutMs);
    }
}

QStringList ServerManager::clipboardFileUrls() const
{
    QStringList out;
    auto* cb = QGuiApplication::clipboard();
    if (!cb) return out;
    const QMimeData* mime = cb->mimeData();
    if (!mime) return out;

    if (mime->hasUrls()) {
        const auto urls = mime->urls();
        for (const QUrl& u : urls) {
            // Remote URLs would need a fetch-and-reupload path we do not
            // have; the media upload reads bytes off disk.
            if (u.isLocalFile()) out.append(u.toString());
        }
        if (!out.isEmpty()) return out;
    }

    if (mime->hasImage()) {
        const QImage img = qvariant_cast<QImage>(mime->imageData());
        if (!img.isNull()) {
            const QString path =
                QDir(QStandardPaths::writableLocation(QStandardPaths::TempLocation))
                    .filePath(QStringLiteral("bsfchat-paste-%1.png")
                                  .arg(QDateTime::currentMSecsSinceEpoch()));
            if (img.save(path, "PNG"))
                out.append(QUrl::fromLocalFile(path).toString());
        }
    }
    return out;
}

void ServerManager::copyToClipboard(const QString& text)
{
    if (auto* cb = QGuiApplication::clipboard())
        cb->setText(text);
}

ServerConnection* ServerManager::connectionForRoom(const QString& roomId) const
{
    if (roomId.isEmpty()) return nullptr;
    for (auto* conn : m_roster.connections()) {
        if (conn && conn->roomListModel() && conn->roomListModel()->hasRoom(roomId))
            return conn;
    }
    // Room ids are !opaque:server_name, user ids @local:server_name.
    const QString domain = roomId.section(QLatin1Char(':'), 1);
    if (!domain.isEmpty()) {
        for (auto* conn : m_roster.connections()) {
            if (conn && conn->userId().section(QLatin1Char(':'), 1) == domain) return conn;
        }
    }
    return m_roster.count() == 1 ? m_roster.connections().first() : nullptr;
}

void ServerManager::openPushTarget(const QString& roomId, const QString& eventId, int attempt)
{
    ServerConnection* conn = nullptr;
    for (auto* c : m_roster.connections()) {
        if (c && c->roomListModel() && c->roomListModel()->hasRoom(roomId)) { conn = c; break; }
    }
    // Until the room lists are in (a cold start from the tap), only an exact
    // match is trusted; after that, the best guess.
    constexpr int kAttempts = 20;   // × 500 ms
    if (!conn && attempt < kAttempts) {
        QTimer::singleShot(500, this, [this, roomId, eventId, attempt]() {
            openPushTarget(roomId, eventId, attempt + 1);
        });
        return;
    }
    if (!conn) conn = connectionForRoom(roomId);
    if (!conn) {
        qWarning() << "push: no connection for tapped room" << roomId;
        return;
    }
    const int index = m_roster.indexOf(conn);
    if (index != m_roster.activeIndex()) setActiveServer(index);
    QPointer<ServerConnection> guard(conn);
    QMetaObject::invokeMethod(conn, [guard, roomId, eventId]() {
        if (!guard) return;
        // Unconditionally: for the room already active it only leaves the
        // voice room's view, which is exactly what a tap on its message needs.
        guard->setActiveRoom(roomId);
        if (eventId.isEmpty()) return;
        QMetaObject::invokeMethod(guard, [guard, eventId]() {
            if (guard) emit guard->scrollToEventRequested(eventId);
        }, Qt::QueuedConnection);
    }, Qt::QueuedConnection);
}

bool ServerManager::openMessageLink(const QString& link)
{
    // bsfchat://invite/<server> — "join this server" (core/InviteLink.h).
    // Already a member: switch to it. Otherwise the shells open Add server
    // with the address filled in; nothing is contacted until the user taps
    // Join there.
    if (bsfchat::invite::isInviteLink(link)) {
        const QString server = bsfchat::invite::serverFromLink(link);
        if (server.isEmpty()) {
            qWarning() << "[invite] ignored an invite link that names no usable server";
            return false;
        }
        const QUrl wanted(server.contains(QLatin1String("://"))
                              ? server : QStringLiteral("https://") + server);
        for (int i = 0; i < m_roster.count(); ++i) {
            const QUrl have(m_roster.connections()[i]->serverUrl());
            if (have.host().compare(wanted.host(), Qt::CaseInsensitive) == 0
                && have.port(443) == wanted.port(443)) {
                if (i != m_roster.activeIndex()) setActiveServer(i);
                return true;
            }
        }
        emit inviteLinkOpened(server);
        return true;
    }

    // bsfchat://push/<roomId>/<eventId> — from a push notification, which
    // knows the room but not the server (PushBridge.java, PushManager).
    const QString pushPrefix = QStringLiteral("bsfchat://push/");
    if (link.startsWith(pushPrefix)) {
        const QString rest = link.mid(pushPrefix.size());
        const QString roomId = QUrl::fromPercentEncoding(rest.section(QLatin1Char('/'), 0, 0).toUtf8());
        const QString eventId = QUrl::fromPercentEncoding(rest.section(QLatin1Char('/'), 1, 1).toUtf8());
        if (roomId.isEmpty()) return false;
        openPushTarget(roomId, eventId, 0);
        return true;
    }

    // Expected: bsfchat://message/<percent-encoded server URL>/<roomId>/<eventId>
    const QString prefix = QStringLiteral("bsfchat://message/");
    if (!link.startsWith(prefix)) return false;
    const QString rest = link.mid(prefix.size());
    // Split on '/' from the right so the server URL (which itself may
    // contain encoded slashes) stays intact as the first segment.
    const int lastSlash = rest.lastIndexOf('/');
    if (lastSlash <= 0) return false;
    const int midSlash = rest.lastIndexOf('/', lastSlash - 1);
    if (midSlash <= 0) return false;
    const QString serverUrlEnc = rest.left(midSlash);
    const QString roomId = QUrl::fromPercentEncoding(
        rest.mid(midSlash + 1, lastSlash - midSlash - 1).toUtf8());
    const QString eventId = QUrl::fromPercentEncoding(
        rest.mid(lastSlash + 1).toUtf8());
    const QString serverUrl = QUrl::fromPercentEncoding(serverUrlEnc.toUtf8());

    // Find the matching connection by URL.
    int foundIdx = -1;
    for (int i = 0; i < m_roster.count(); ++i) {
        if (m_roster.connections()[i]->serverUrl() == serverUrl) {
            foundIdx = i;
            break;
        }
    }
    if (foundIdx < 0) return false;

    if (foundIdx != m_roster.activeIndex())
        setActiveServer(foundIdx);
    // Delegate navigation to the connection (which owns the MessageModel).
    auto* conn = m_roster.connections()[foundIdx];
    if (conn) {
        // Deferred so MessageView can receive the scroll signal after any
        // room-switch signals have propagated.
        QMetaObject::invokeMethod(conn, [conn, roomId, eventId]() {
            // Unconditionally, as in openPushTarget: same room, it only
            // leaves the voice view the link was clicked from.
            conn->setActiveRoom(roomId);
            QMetaObject::invokeMethod(conn, [conn, eventId]() {
                emit conn->scrollToEventRequested(eventId);
            }, Qt::QueuedConnection);
        }, Qt::QueuedConnection);
    }
    return true;
}
