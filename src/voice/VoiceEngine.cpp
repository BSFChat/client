#include "voice/VoiceEngine.h"
#include "voice/AudioEngine.h"
#include "voice/CallSignalCodec.h"
#include "util/JsonSafe.h"
#include "voice/VoiceStartPolicy.h"
#include "voice/TurnCredentials.h"
#include "voice/NetworkChangeFilter.h"
#include "voice/VoiceRosterReconcile.h"
#include "voice/VoiceRosterGate.h"
#include "voice/PeerCaps.h"
#include "voice/video/VideoCodecSelect.h"
#include "voice/PeerConnectionManager.h"
#include "voice/video/VideoDecodeHealth.h"
#include "voice/video/VideoDecoder.h"
#include "voice/video/VideoEncoder.h"
#include "voice/video/VideoReceivePipeline.h"
#include "net/MatrixClient.h"

#include <bsfchat/Constants.h>

#include <QDateTime>
#include <QNetworkInformation>
#include <QLoggingCategory>
#include <QRandomGenerator>
#include <QDebug>

VoiceEngine::VoiceEngine(MatrixClient* client, QObject* parent)
    : IVoiceTransport(parent)
    , m_client(client)
{
    m_candidateBatchTimer.setInterval(500);
    m_candidateBatchTimer.setSingleShot(false);
    connect(&m_candidateBatchTimer, &QTimer::timeout, this, &VoiceEngine::flushCandidateBatch);

    m_heldInviteTimer.setSingleShot(true);
    connect(&m_heldInviteTimer, &QTimer::timeout, this, &VoiceEngine::expireHeldInvites);

    m_rrTimer.setInterval(500);
    connect(&m_rrTimer, &QTimer::timeout, this, &VoiceEngine::sendReceiverReports);

    m_staleRebuildTimer.setSingleShot(true);
    connect(&m_staleRebuildTimer, &QTimer::timeout,
            this, &VoiceEngine::rebuildNextStalePeer);

    // Network change: a burst of reachability/transport notifications
    // (Wi-Fi drop, roam, VPN up) collapses into one rebuild.
    m_networkChangeDebounce.setSingleShot(true);
    m_networkChangeDebounce.setInterval(kNetworkChangeDebounceMs);
    connect(&m_networkChangeDebounce, &QTimer::timeout, this,
            [this]() { handleNetworkChange("network changed"); });
    m_reconnectTimeout.setSingleShot(true);
    m_reconnectTimeout.setInterval(kReconnectTimeoutMs);
    connect(&m_reconnectTimeout, &QTimer::timeout, this,
            [this]() { setReconnecting(false); });
    m_staleCheckTimer.setSingleShot(true);
    connect(&m_staleCheckTimer, &QTimer::timeout, this, &VoiceEngine::queueStaleRebuilds);
    if (QNetworkInformation::loadDefaultBackend()) {
        if (auto* ni = QNetworkInformation::instance()) {
            // The state the call starts on. A notification that only
            // repeats it (or is the backend's first, settling report) is
            // not a path change.
            m_netReach = int(ni->reachability());
            m_netMedium = int(ni->transportMedium());
            connect(ni, &QNetworkInformation::reachabilityChanged,
                    this, &VoiceEngine::onNetworkInformationChanged);
            connect(ni, &QNetworkInformation::transportMediumChanged,
                    this, &VoiceEngine::onNetworkInformationChanged);
        }
    }
    // Wake from sleep: the monotonic clock stops while suspended and the
    // wall clock does not, so a gap between them is a sleep. NAT bindings
    // and TURN allocations do not survive one.
    m_mono.start();
    m_wakeProbe.setInterval(kWakeProbeMs);
    connect(&m_wakeProbe, &QTimer::timeout, this, &VoiceEngine::checkWallClockJump);

    // V-M2: per-event send outcomes, so a lost invite/answer/candidate
    // batch is retried rather than costing a 30 s watchdog cycle.
    connect(m_client, &MatrixClient::callEventSendResult,
            this, &VoiceEngine::onCallEventSendResult);

    // V-8 roster gate source: ServerConnection calls setVoiceRoster from
    // every sync-side m.call.member fold and from every GET /voice/members
    // reply that is not stale (it tracks which poll predates which fold;
    // this class cannot, so it no longer listens to the poll directly).
}

VoiceEngine::~VoiceEngine() {
    stop();
}

// Voice diagnostics live under a single QLoggingCategory so they
// default off in release builds and can be opted into via
//   QT_LOGGING_RULES="bsfchat.voice.debug=true"
// or Settings → Advanced → "Verbose voice logging". Replaces the
// earlier `qInfo` calls that would spam every user's logcat.
Q_LOGGING_CATEGORY(logVoice, "bsfchat.voice",
                   QtWarningMsg)  // warnings on, info/debug off

bool VoiceEngine::start(const QString& roomId, const QJsonArray& members, const QJsonObject& turnConfig) {
    if (m_running) stop();

    qCInfo(logVoice, "start room=%s members=%lld turn=%s p2p=%s",
          qPrintable(roomId),
          static_cast<long long>(members.size()),
          turnConfig.contains("uris") ? "yes" : "no",
          turnConfig.value("allow_p2p").toBool(false) ? "yes" : "no");

    m_roomId = roomId;
    m_turnConfig = turnConfig;
    ++m_turnGeneration;
    m_turnExpiresAtMs = voice::turn::expiresAtMs(
        turnConfig, QDateTime::currentMSecsSinceEpoch());
    m_turnRefreshAsked = false;
    // V-8 seed: the member list the join was started with; the next
    // /voice/members reply replaces it.
    m_voiceRoster.clear();
    m_rosterFromState = false;
    for (const auto& v : members) {
        const QJsonObject row = v.toObject();
        const QString uid = row.value(QStringLiteral("user_id")).toString();
        if (uid.isEmpty() || uid == m_localUserId) continue;
        if (!row.value(QStringLiteral("active")).toBool(true)) continue;
        m_voiceRoster.insert(uid);
    }
    m_allowP2P = turnConfig.value("allow_p2p").toBool(false);

    // Relay-only with no relay to use is a guaranteed, silent, total
    // failure: iceTransportPolicy = Relay makes libdatachannel discard
    // host and srflx candidates, so with an empty (or STUN-only) server
    // list it gathers NOTHING, every peer sits in Connecting until the
    // 30 s watchdog reaps it, and the user is told nothing. Refuse the
    // join up front and say why. Checked against the built configuration
    // rather than the raw JSON so it reflects what libdatachannel would
    // actually receive (bad URI schemes are filtered out there).
    // Relay-only with no relay to use is a guaranteed, silent, total failure
    // whoever asked for it — the server (allow_p2p = false), the user's "Hide
    // my IP address" setting, or a share that asked to hide the address. Refuse
    // the join and say which of the three it was, because the fix is in a
    // different place for each.
    //
    // Never a quiet fall back to peer-to-peer. For the server case that would
    // disobey policy; for the two local cases it would publish the exact
    // address the user just asked to hide, while the UI carried on saying the
    // setting was on. A call that does not start is recoverable; an address
    // that has been sent is not.
    {
        const auto decision = icePolicy();
        if (decision.refused()) {
            qCWarning(logVoice, "refusing join: relay-only policy (source=%d) but "
                     "no TURN server in the config",
                     int(decision.source));
            emit error(voice::relayRefusalMessage(decision.source));
            m_roomId.clear();
            m_turnConfig = QJsonObject();
            return false;
        }
        qCInfo(logVoice, "ICE policy: %s (source=%d)",
              decision.relayOnly() ? "relay-only" : "all",
              int(decision.source));
    }

    m_running = true;

    // Start audio engine
    m_audioEngine = new AudioEngine(this);
    connect(m_audioEngine, &AudioEngine::micLevelChanged,
            this, [this](float level) {
        m_micLevel = level;
        emit micLevelChanged(level);
    });
    connect(m_audioEngine, &AudioEngine::peerLevelChanged,
            this, &VoiceEngine::peerLevelChanged);
    connect(m_audioEngine, &AudioEngine::captureStalledChanged,
            this, &VoiceEngine::micCaptureStalled);
    // The playback side of the same: a speaker or headset that would not
    // open was silent and said nothing (the retry keeps trying meanwhile).
    connect(m_audioEngine, &AudioEngine::playbackFailedChanged,
            this, [this](bool failed) {
        if (failed) {
            emit error(QStringLiteral(
                "Your speakers or headphones couldn't be opened, so you "
                "can't hear the call"));
        }
    });
    // Opened WITHOUT blocking the GUI thread. On macOS opening the devices
    // (VoiceProcessingIO, a Bluetooth headset changing profile) takes one
    // to three seconds, and the blocking start() froze the whole window
    // for that long on every join. The peer connections below are set up
    // meanwhile; audio arriving before the devices open waits in the
    // bounded packet queue and the jitter buffer sheds the backlog.
    //
    // V-H4 still holds: if the devices cannot be opened the session must
    // not carry on deaf and mute behind a live heartbeat. The verdict now
    // arrives later, so instead of start() returning false the engine
    // reports audioStartFailed and the owner leaves the channel, which
    // drops the server-side membership the same way.
    connect(m_audioEngine, &AudioEngine::startFinished, this, [this](bool ok) {
        if (ok) {
            qCInfo(logVoice, "AudioEngine started OK");
            emit audioStarted();
            return;
        }
        qCWarning(logVoice) << "AudioEngine failed to open the audio devices — "
                               "leaving the voice session";
        emit error(voice::refusalMessage(voice::StartRefusal::AudioUnavailable));
        emit audioStartFailed();
    });
    m_audioEngine->startAsync();

    m_candidateBatchTimer.start();
    m_rrTimer.start();
    m_wakeProbeWallMs = QDateTime::currentMSecsSinceEpoch();
    m_wakeProbeMonoMs = m_mono.elapsed();
    m_wakeProbe.start();

    // Initiate connections to existing members.
    //
    // OFFER DIRECTION — one rule, used here AND by the 5 s mesh
    // reconciler in ServerConnection: we offer to `uid` only when
    // `uid > m_localUserId`; otherwise we wait for THEM to offer to us.
    // User ids are unique and totally ordered, so for any pair exactly
    // one side offers — no glare, ever, in any join ordering:
    //
    //   * joiner N, sitting member E, E > N  → N offers immediately at
    //     start(); E's reconciler never offers to N (N < E).
    //   * joiner N, sitting member E, E < N  → N stays quiet; E's next
    //     member poll sees N, N > E, and E offers (≤ 5 s).
    //   * simultaneous join of A and B → each evaluates the same
    //     comparison, so only the lesser id ends up offering.
    //
    // The previous code offered to EVERY member here while the
    // reconciler used the `uid > m_userId` rule, so half of all pairs
    // manufactured glare on the very first exchange. (It also offered to
    // ourselves whenever the member list included us — the comparison
    // rules that out for free.)
    int offered = 0;
    for (const auto& memberVal : members) {
        auto member = memberVal.toObject();
        QString userId = member.value("user_id").toString();
        if (userId.isEmpty() || userId == m_localUserId) continue;
        if (userId <= m_localUserId) {
            qCInfo(logVoice, "not offering to %s — lower id, they offer to us",
                  qPrintable(userId));
            continue;
        }
        qCInfo(logVoice, "offering to peer %s", qPrintable(userId));
        addPeer(userId, true); // We are the offerer (we just joined)
        ++offered;
    }
    if (members.isEmpty()) {
        qCInfo(logVoice, "no existing members — waiting for invites");
    } else if (offered == 0) {
        qCInfo(logVoice, "all %lld existing members outrank us — awaiting "
              "their invites", static_cast<long long>(members.size()));
    }
    return true;
}

void VoiceEngine::stop() {
    if (!m_running || m_stopping) return;
    // The hangups below are enqueued into the outbox and flushed through
    // the same gate as every other signalling event, and that gate
    // refuses a session that is not running. Clearing m_running first
    // therefore meant the hangups were queued, refused, and then dropped
    // by the m_outbox.clear() at the end of this function — nobody was
    // ever told we left. voice::mayFlushCallEvents() lets a STOPPING
    // session drain what stop() itself queued; this flag is the input.
    m_stopping = true;
    m_running = false;

    m_candidateBatchTimer.stop();
    m_staleRebuildTimer.stop();
    m_staleRebuildQueue.clear();
    m_staleCheckTimer.stop();
    m_peerTurnGeneration.clear();
    m_peerTurnExpiry.clear();
    m_networkChangeDebounce.stop();
    m_wakeProbe.stop();
    m_reconnectTimeout.stop();
    m_reconnectWaiting.clear();
    m_reconnecting = false;   // no signal: the session is ending

    // Send hangup to all peers. The id comes from the peer object for
    // the same reason the descriptions do (V-C3) — a hangup carrying an
    // empty call id is discarded by the far side, which then holds the
    // connection open until its own watchdog reaps it.
    for (auto it = m_peers.begin(); it != m_peers.end(); ++it) {
        if (!it.value()) continue;
        sendCallEvent(QString::fromUtf8(bsfchat::event_type::kCallHangup),
                      voice::buildHangup(it.value()->callId(), it.key(),
                                         "user_hangup"));
    }

    // Clean up peers
    qDeleteAll(m_peers);
    m_peers.clear();
    m_callIds.clear();
    m_pendingCandidates.clear();
    m_inboundCandidates.clear();
    m_gaveUpPeers.clear();
    m_heldInvites.clear();
    m_heldInviteTimer.stop();
    m_voiceRoster.clear();
    m_rosterFromState = false;
    // Nothing queued is worth sending into a call that no longer exists —
    // except the hangups just enqueued above, which went out immediately.
    m_outbox.clear();
    // A stopped engine has announced nothing; a later engine must re-announce
    // any live stream to its (new) peers rather than believe it already did.
    for (auto& a : m_streamAnnounced) a = false;
    qDeleteAll(m_disconnectTimers);
    m_disconnectTimers.clear();
    qDeleteAll(m_connectWatchdogs);
    m_connectWatchdogs.clear();
    // Retired, never deleted here: deleting a pipeline joins its decode
    // thread, and doing that per stream, serially, on the GUI thread was
    // the bulk of the "leave freezes the app" complaint. Each one now
    // destroys its decoder on its own thread and deletes itself after.
    for (auto* p : std::as_const(m_recvPipelines))
        if (p) p->retire();
    m_recvPipelines.clear();
    m_videoSendActive = false;
    m_rrTimer.stop();
    m_rrSnapshots.clear();

    // Stop audio
    if (m_audioEngine) {
        m_audioEngine->stop();
        delete m_audioEngine;
        m_audioEngine = nullptr;
    }

    // Drop the mic indicator so listeners don't see a stale "transmitting"
    // state after the call ends.
    if (m_micLevel != 0.0f) {
        m_micLevel = 0.0f;
        emit micLevelChanged(0.0f);
    }

    m_stopping = false;
}

void VoiceEngine::addPeer(const QString& userId, bool isOfferer) {
    if (m_peers.contains(userId)) return;

    QString callId = generateCallId();
    m_callIds[userId] = callId;

    auto config = buildRtcConfig();
    auto* peer = new PeerConnectionManager(userId, callId, config, this);
    m_peers[userId] = peer;
    wirePeer(peer, userId);

    // Anything already parked for this exact call id (a rapid re-invite
    // whose candidates outran the peer object) belongs to this peer.
    replayInboundCandidates(userId, callId);

    if (isOfferer) {
        peer->createOffer();
    }
}

void VoiceEngine::dropPeer(const QString& userId) {
    // They are off the roster: not a failure, and nothing will render
    // a state for them any more.
    m_gaveUpPeers.remove(userId);
    if (!m_peers.contains(userId)) return;
    qCInfo(logVoice, "reconcile: %s left the roster — dropping peer",
          qPrintable(userId));
    removePeer(userId);
}

void VoiceEngine::setVoiceRoster(const QStringList& userIds) {
    QSet<QString> next;
    for (const QString& uid : userIds)
        if (!uid.isEmpty() && uid != m_localUserId) next.insert(uid);
    // The start() seed is not a roster transition; only updates are.
    const QSet<QString> previous = m_rosterFromState ? m_voiceRoster : QSet<QString>{};
    const auto plan = voice::applyRosterUpdate(previous, next, m_peers.keys(),
                                               m_heldInvites.keys());
    m_voiceRoster = next;
    m_rosterFromState = true;
    if (!m_running) return;

    for (const QString& uid : plan.toDrop) {
        qCInfo(logVoice, "roster: %s left the voice channel — dropping peer",
              qPrintable(uid));
        dropPeer(uid);
    }
    for (const QString& uid : plan.toAdmit) {
        auto it = m_heldInvites.find(uid);
        if (it == m_heldInvites.end()) continue;
        const HeldInvite inv = it.value();
        m_heldInvites.erase(it);
        qCInfo(logVoice, "roster: %s joined — answering held invite",
              qPrintable(uid));
        handleCallInvite(uid, inv.callId, inv.sdp, inv.caps);
    }
}

void VoiceEngine::expireHeldInvites() {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    qint64 nextDue = -1;
    for (auto it = m_heldInvites.begin(); it != m_heldInvites.end();) {
        const auto gate = voice::gateInvite(m_voiceRoster, it.key(),
                                            it->firstHeldMs, now);
        if (gate == voice::InviteGate::Reject) {
            qCWarning(logVoice, "rejecting call invite from %s — not in the "
                     "voice channel", qPrintable(it.key()));
            it = m_heldInvites.erase(it);
            continue;
        }
        const qint64 due = it->firstHeldMs + voice::kInviteRosterGraceMs;
        if (nextDue < 0 || due < nextDue) nextDue = due;
        ++it;
    }
    if (nextDue >= 0)
        m_heldInviteTimer.start(int(qBound<qint64>(1, nextDue - now,
                                                   voice::kInviteRosterGraceMs)));
}

void VoiceEngine::updateTurnConfig(const QJsonObject& turnConfig) {
    if (turnConfig.isEmpty()) return;
    m_turnConfig = turnConfig;
    ++m_turnGeneration;
    m_turnExpiresAtMs = voice::turn::expiresAtMs(
        turnConfig, QDateTime::currentMSecsSinceEpoch());
    m_turnRefreshAsked = false;
    // allow_p2p is server policy, not a credential; it can legitimately
    // change between fetches, and buildRtcConfig reads m_allowP2P.
    const bool wasRelay = icePolicy().relayOnly();
    m_allowP2P = turnConfig.value("allow_p2p").toBool(m_allowP2P);
    qCInfo(logVoice, "TURN credentials refreshed");
    // A server that flips allow_p2p mid-session has changed policy, and the
    // peers already built are still on the old one. Rebuild them for the same
    // reason a local switch does: a connection that outlives the policy it was
    // created under is a policy that is not being enforced.
    if (icePolicy().relayOnly() != wasRelay) {
        reestablishAllPeers("the server changed its peer-to-peer policy");
        return;
    }
    queueStaleRebuilds();
}

void VoiceEngine::queueStaleRebuilds() {
    if (!m_running) return;
    // V2-6. A peer whose OWN relay allocation was made with older
    // credentials loses it when the TURN server refuses the allocation
    // refresh after they expire (coturn checks the REST timestamp), and
    // one still being set up may be allocating with them right now. Both
    // are rebuilt with the new credentials, one at a time. Peers on a
    // direct path or relaying only on the far side are unaffected.
    //
    // Only once THEIR credentials are near expiry (audit 3): a refresh
    // after a wake or network change, with hours left on the old ones,
    // used to rebuild every relayed peer for nothing, and compounded.
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    qint64 nextDue = 0;
    m_staleRebuildQueue.clear();
    for (auto it = m_peers.constBegin(); it != m_peers.constEnd(); ++it) {
        auto* peer = it.value();
        if (!peer) continue;
        if (m_peerTurnGeneration.value(it.key(), 0) >= m_turnGeneration) continue;
        const auto path = peer->selectedPath();
        const bool connected =
            peer->peerState() == PeerConnectionManager::PeerState::Connected;
        if (!((path.known && path.localRelayed) || !connected)) continue;
        const qint64 expiry = m_peerTurnExpiry.value(it.key(), 0);
        if (!voice::turn::dueForRebuild(expiry, now)) {
            const qint64 due = expiry - voice::turn::kRebuildLeadMs;
            if (nextDue == 0 || due < nextDue) nextDue = due;
            continue;
        }
        m_staleRebuildQueue.append(it.key());
    }
    if (!m_staleRebuildQueue.isEmpty()) {
        qCInfo(logVoice, "TURN refreshed — rebuilding %lld relayed/unsettled "
               "peer(s) one at a time",
               static_cast<long long>(m_staleRebuildQueue.size()));
        m_staleRebuildTimer.start(0);
    }
    if (nextDue > 0) {
        m_staleCheckTimer.start(int(qBound<qint64>(1000, nextDue - now, qint64(kStaleCheckMaxMs))));
    } else {
        m_staleCheckTimer.stop();
    }
}

void VoiceEngine::rebuildNextStalePeer() {
    if (!m_running) return;
    while (!m_staleRebuildQueue.isEmpty()) {
        const QString uid = m_staleRebuildQueue.takeFirst();
        // Rebuilt since (reconnect, network change) or gone: skip.
        if (!m_peers.contains(uid)) continue;
        if (m_peerTurnGeneration.value(uid, 0) >= m_turnGeneration) continue;
        reestablishPeer(uid, "TURN credentials refreshed");
        if (!m_staleRebuildQueue.isEmpty())
            m_staleRebuildTimer.start(kPeerRebuildSpacingMs);
        return;
    }
}

void VoiceEngine::reestablishPeer(const QString& userId, const char* why) {
    auto* peer = m_peers.value(userId);
    if (!peer) return;
    qCInfo(logVoice, "re-establishing peer %s: %s", qPrintable(userId), why);
    sendCallEvent(QString::fromUtf8(bsfchat::event_type::kCallHangup),
                  voice::buildHangup(peer->callId(), userId, "ice_restart"));
    removePeer(userId);
    addPeer(userId, /*isOfferer=*/true);
}

void VoiceEngine::onNetworkInformationChanged() {
    auto* ni = QNetworkInformation::instance();
    if (!ni) return;
    using namespace voice::netchange;
    auto reach = [](QNetworkInformation::Reachability r) {
        switch (r) {
        case QNetworkInformation::Reachability::Disconnected: return Reach::Disconnected;
        case QNetworkInformation::Reachability::Local: return Reach::Local;
        case QNetworkInformation::Reachability::Site: return Reach::Site;
        case QNetworkInformation::Reachability::Online: return Reach::Online;
        case QNetworkInformation::Reachability::Unknown: break;
        }
        return Reach::Unknown;
    };
    State prev;
    prev.reach = Reach(m_netReach);
    prev.medium = m_netMedium;
    State cur;
    cur.reach = reach(ni->reachability());
    cur.medium = int(ni->transportMedium());
    m_netReach = int(cur.reach);
    m_netMedium = cur.medium;
    if (!m_running) return;
    switch (classify(prev, cur)) {
    case Action::Ignore:
        return;
    case Action::Offline:
        // Nothing to rebuild onto; the rebuild happens once, on return.
        qCInfo(logVoice, "network went away — waiting for it to return");
        m_networkChangeDebounce.stop();
        return;
    case Action::Rebuild:
        m_networkChangeDebounce.start();
        return;
    }
}

void VoiceEngine::checkWallClockJump() {
    if (!m_running) return;
    const qint64 wall = QDateTime::currentMSecsSinceEpoch();
    const qint64 mono = m_mono.elapsed();
    const qint64 gap = (wall - m_wakeProbeWallMs) - (mono - m_wakeProbeMonoMs);
    m_wakeProbeWallMs = wall;
    m_wakeProbeMonoMs = mono;
    if (gap > kWakeJumpMs) {
        qCWarning(logVoice, "woke from ~%lld s of sleep — reconnecting",
                  static_cast<long long>(gap / 1000));
        handleNetworkChange("woke from sleep");
    }
}

void VoiceEngine::handleNetworkChange(const char* why) {
    if (!m_running) return;
    m_networkChangeDebounce.stop();
    // Credentials first (the owner refetches if they may have expired);
    // the rebuild below must not wait for that round trip — a refresh
    // that lands later rebuilds whatever was built with stale ones.
    emit networkPathChanged();
    if (m_peers.isEmpty()) return;
    // Every path we had was through the old network: the ICE pairs are
    // dead and ICE will not notice for 30-45 s. Rebuild them now, which
    // is an ICE restart in all but name, and say so in the UI until media
    // flows again.
    setReconnecting(true);
    m_staleRebuildQueue.clear();
    m_staleRebuildTimer.stop();
    reestablishAllPeers(why);
    // After the rebuild (which removes and re-adds every peer): these are
    // the connections the call is waiting on.
    m_reconnectWaiting = QSet<QString>(m_peers.keyBegin(), m_peers.keyEnd());
}

void VoiceEngine::setReconnecting(bool on) {
    if (on) m_reconnectTimeout.start();
    else m_reconnectTimeout.stop();
    if (!on) m_reconnectWaiting.clear();
    if (m_reconnecting == on) return;
    m_reconnecting = on;
    emit reconnectingChanged(on);
}

void VoiceEngine::ensurePeer(const QString& userId) {
    if (!m_running || userId.isEmpty()) return;
    if (m_peers.contains(userId)) return;
    qCInfo(logVoice, "reconcile: no peer for %s — offering",
          qPrintable(userId));
    addPeer(userId, true);
}

bool VoiceEngine::hasOpenPeers() const {
    for (auto* peer : m_peers) {
        if (peer && peer->isChannelOpen()) return true;
    }
    return false;
}

void VoiceEngine::wirePeer(PeerConnectionManager* peer, const QString& userId) {
    // Every path that creates a peer comes through here (addPeer and
    // handleCallInvite), so this is where "we gave up on them" stops
    // being true: there is a live connection attempt again.
    m_gaveUpPeers.remove(userId);
    // V2-6: which credentials this peer is built with, and a refetch if
    // they are already past their useful life.
    m_peerTurnGeneration[userId] = m_turnGeneration;
    m_peerTurnExpiry[userId] = m_turnExpiresAtMs;
    if (!m_turnRefreshAsked
        && voice::turn::unusableForNewPeer(m_turnExpiresAtMs,
                                           QDateTime::currentMSecsSinceEpoch())) {
        m_turnRefreshAsked = true;
        qCWarning(logVoice, "building a peer with expiring TURN credentials — "
                  "asking for fresh ones");
        emit turnRefreshWanted();
    }
    // V-7: take lossless frames only from peers we advertised "av1-dc" to
    // (localCapsJson() gates the advertisement on the same probe).
    peer->setAcceptLossless(
        VideoEncoder::queryCaps(VideoCodecKind::Av1Lossless).losslessSupported);

    // Signaling
    connect(peer, &PeerConnectionManager::localDescriptionReady,
            this, [this, userId](const std::string& type, const std::string& sdp) {
                onLocalDescription(userId, type, sdp);
            });

    connect(peer, &PeerConnectionManager::localCandidateReady,
            this, [this, userId](const std::string& candidate, const std::string& mid) {
                onLocalCandidate(userId, candidate, mid);
            });

    // Audio
    if (m_audioEngine) {
        connect(peer, &PeerConnectionManager::audioFrameReceived,
                this, [this, userId](const QByteArray& frame) {
                    if (m_audioEngine) m_audioEngine->receivePeerAudio(userId, frame);
                });

        connect(m_audioEngine, &AudioEngine::audioFrameReady,
                peer, &PeerConnectionManager::sendAudioFrame);
    }
    // Control channel (caps refresh, keyframe requests, receiver
    // reports) — new-client peers only; legacy peers never send 0x04.
    connect(peer, &PeerConnectionManager::controlMessageReceived,
            this, [this, userId](const QByteArray& json) {
                onControlMessage(userId, json);
            });

    // RTP video receive: reassembled access units → per-peer decoder.
    connect(peer, &PeerConnectionManager::videoFrameReceived,
            this, [this, userId](int streamId, const QByteArray& au, bool loss,
                                 int codec, qint64 mediaTimeUs) {
                // S-18: the codec comes from the payload type the AU
                // arrived under. recvPipeline() rebuilds the decoder
                // when it changes, so a sender switching H.264 ↔ H.265
                // mid-stream needs nothing else here.
                recvPipeline(userId, streamId, VideoCodecKind(codec))
                    ->submitAccessUnit(au, /*keyframeHint=*/false,
                                       /*lossSuspected=*/loss, mediaTimeUs);
            });
    // Lossless tier: AV1 temporal units off the reliable channel.
    connect(peer, &PeerConnectionManager::losslessFrameReceived,
            this, [this, userId](int streamId, const QByteArray& tu, bool kf,
                                 qint64 mediaTimeUs) {
                recvPipeline(userId, streamId, VideoCodecKind::Av1Lossless)
                    ->submitAccessUnit(tu, kf, /*lossSuspected=*/false,
                                       mediaTimeUs);
            });
    // Peer PLI'd our send stream, or its track just opened — either
    // way the next frame we send must be an IDR (a late joiner can't
    // decode anything until one arrives).
    connect(peer, &PeerConnectionManager::keyframeRequestedByPeer,
            this, &VoiceEngine::videoKeyframeRequested);
    connect(peer, &PeerConnectionManager::videoTrackOpen,
            this, &VoiceEngine::videoKeyframeRequested);

    // Route screen-share frames up to the UI.
    connect(peer, &PeerConnectionManager::screenFrameReceived,
            this, [this, userId](const QByteArray& jpeg) {
                emit peerScreenFrameReceived(userId, jpeg);
            });
    connect(peer, &PeerConnectionManager::cameraFrameReceived,
            this, [this, userId](const QByteArray& jpeg) {
                emit peerCameraFrameReceived(userId, jpeg);
            });

    connect(peer, &PeerConnectionManager::connected,
            this, [this, userId]() { emit peerConnected(userId); });

    connect(peer, &PeerConnectionManager::losslessSendStalled,
            this, &VoiceEngine::losslessSendUnavailable);

    connect(peer, &PeerConnectionManager::peerStateChanged,
            this, [this, userId](PeerConnectionManager::PeerState s) {
        static const char* names[] = {"new","connecting","connected","disconnected","failed"};
        emit peerStateChanged(userId, QString::fromLatin1(names[int(s)]));
        // Dead-peer cleanup. Failed covers Closed too (PeerConnectionManager
        // maps both to PeerState::Failed) — tear down immediately so the
        // mesh reconciler can re-offer. Disconnected is often a transient
        // ICE blip, so give it a grace period before giving up.
        if (s == PeerConnectionManager::PeerState::Failed) {
            // removePeer() emits peerDisconnected itself.
            m_gaveUpPeers.insert(userId);
            removePeer(userId);
        } else if (s == PeerConnectionManager::PeerState::Disconnected) {
            startDisconnectGrace(userId);
        } else if (s == PeerConnectionManager::PeerState::Connected) {
            cancelDisconnectGrace(userId);
            cancelConnectWatchdog(userId);
            // Media flows again after a network change — once every peer
            // rebuilt for it is back (or has gone), not at the first.
            if (m_reconnecting) {
                m_reconnectWaiting.remove(userId);
                for (auto it = m_reconnectWaiting.begin(); it != m_reconnectWaiting.end();) {
                    if (!m_peers.contains(*it)) it = m_reconnectWaiting.erase(it);
                    else ++it;
                }
                if (m_reconnectWaiting.isEmpty()) setReconnecting(false);
            }
        }
    });

    startConnectWatchdog(userId);
}

void VoiceEngine::startDisconnectGrace(const QString& userId) {
    if (m_disconnectTimers.contains(userId)) return;
    auto* timer = new QTimer(this);
    timer->setSingleShot(true);
    timer->setInterval(10000);
    connect(timer, &QTimer::timeout, this, [this, userId]() {
        cancelDisconnectGrace(userId);
        auto* peer = m_peers.value(userId);
        if (!peer) return;
        if (peer->peerState() == PeerConnectionManager::PeerState::Connected) return;
        qCInfo(logVoice, "peer %s did not recover from disconnect — removing",
              qPrintable(userId));
        m_gaveUpPeers.insert(userId);
        removePeer(userId);
    });
    m_disconnectTimers[userId] = timer;
    timer->start();
}

void VoiceEngine::cancelDisconnectGrace(const QString& userId) {
    if (auto* timer = m_disconnectTimers.take(userId)) {
        timer->stop();
        timer->deleteLater();
    }
}

void VoiceEngine::startConnectWatchdog(const QString& userId) {
    cancelConnectWatchdog(userId);
    auto* timer = new QTimer(this);
    timer->setSingleShot(true);
    // Generous: covers TURN allocation plus an answer arriving via
    // long-poll sync. Anything slower is effectively dead, and the
    // mesh reconciler re-offers after teardown if the member is still
    // listed.
    timer->setInterval(30000);
    connect(timer, &QTimer::timeout, this, [this, userId]() {
        cancelConnectWatchdog(userId);
        auto* peer = m_peers.value(userId);
        if (!peer) return;
        if (peer->peerState() == PeerConnectionManager::PeerState::Connected) return;
        qCWarning(logVoice, "peer %s never reached connected — tearing down",
                 qPrintable(userId));
        m_gaveUpPeers.insert(userId);
        removePeer(userId);
    });
    m_connectWatchdogs[userId] = timer;
    timer->start();
}

void VoiceEngine::cancelConnectWatchdog(const QString& userId) {
    if (auto* timer = m_connectWatchdogs.take(userId)) {
        timer->stop();
        timer->deleteLater();
    }
}

QVariantMap VoiceEngine::videoReceiveStats(const QString& userId,
                                           int streamId) const {
    auto* pipeline = m_recvPipelines.value({userId, streamId});
    if (!pipeline) return {};
    QVariantMap out;
    out["rxFrames"] = quint64(pipeline->rxFrames());
    out["rxBytes"] = quint64(pipeline->rxBytes());
    out["decodedFrames"] = quint64(pipeline->decodedFrames());
    out["droppedAus"] = quint64(pipeline->droppedAus());
    out["width"] = pipeline->frameWidth();
    out["height"] = pipeline->frameHeight();
    // The overlay names the codec the DECODER is actually running, not
    // the one we think the sender picked.
    out["codec"] = QString::fromLatin1(videoCodecName(pipeline->codec()));
    // Playout smoothing, for the overlay: the ceiling in force, how long
    // the last picture was actually held, the measured arrival jitter,
    // and pictures skipped because a newer one was already due.
    out["smoothingMaxMs"] = pipeline->playoutMaxDelayMs();
    out["smoothingHeldMs"] = pipeline->playoutHeldMs();
    out["jitterMs"] = pipeline->playoutJitterMs();
    out["smoothingSkipped"] = quint64(pipeline->playoutSkipped());
    return out;
}

QMap<QString, QString> VoiceEngine::peerStates() const {
    QMap<QString, QString> out;
    static const char* names[] = {"new","connecting","connected","disconnected","failed"};
    for (auto it = m_peers.begin(); it != m_peers.end(); ++it) {
        // Null-guarded like every other walk over m_peers in this file;
        // this one was the exception.
        if (!it.value()) continue;
        out[it.key()] = voice::peerDisplayState(
            QString::fromLatin1(names[int(it.value()->peerState())]),
            /*gaveUp=*/false);
    }
    // Peers we tore down BECAUSE they failed keep saying so. Without
    // this the roster reports "new" for them — see peerDisplayState.
    for (const QString& userId : m_gaveUpPeers) {
        if (!out.contains(userId))
            out[userId] = voice::peerDisplayState(QString(), /*gaveUp=*/true);
    }
    return out;
}

QMap<QString, QString> VoiceEngine::peerPaths() const {
    QMap<QString, QString> out;
    for (auto it = m_peers.begin(); it != m_peers.end(); ++it) {
        if (!it.value()) continue;
        const auto path = it.value()->selectedPath();
        // Absent, not "direct", while ICE is still choosing. A peer that has
        // not settled has no route to report, and filling one in would be the
        // overlay inventing a fact.
        if (!path.known) continue;
        out[it.key()] = voice::peerPathName(
            (path.localRelayed || path.remoteRelayed) ? voice::PeerPath::Relayed
                                                      : voice::PeerPath::Direct);
    }
    return out;
}

// How many peer connections have confirmed that OUR end of the selected pair is
// a relay candidate. This — not the policy, and not the peer's end — is what
// the "IP hidden" claim is allowed to rest on.
int VoiceEngine::peersWithLocalRelay() const {
    int n = 0;
    for (auto it = m_peers.begin(); it != m_peers.end(); ++it) {
        if (!it.value()) continue;
        const auto path = it.value()->selectedPath();
        if (path.known && path.localRelayed) ++n;
    }
    return n;
}

void VoiceEngine::removePeer(const QString& userId) {
    cancelDisconnectGrace(userId);
    cancelConnectWatchdog(userId);
    const bool held = m_peers.contains(userId);
    if (auto* peer = m_peers.take(userId)) {
        // Cut it off before anything else. Its queued events (state, SDP,
        // candidates, media) would otherwise still be delivered until the
        // deferred delete runs, and every handler looks the peer up by
        // USER id: a late Failed tore down the replacement built in the
        // same turn, and late media rebuilt a jitter buffer or decoder for
        // somebody who had left.
        peer->disconnect(this);
        if (m_audioEngine) {
            disconnect(m_audioEngine, nullptr, peer, nullptr);
            m_audioEngine->removePeer(userId);
        }
        peer->deleteLater();
    }
    // Only the buffer for the call we're actually dropping. The replace
    // paths (glare loss / dead peer / new call id) call removePeer and
    // then immediately build a peer for a DIFFERENT call id, whose
    // candidates may already be parked — those must survive.
    const QString goneCallId = m_callIds.value(userId);
    if (!goneCallId.isEmpty()) dropInboundCandidates(userId, goneCallId);
    m_callIds.remove(userId);
    m_pendingCandidates.remove(userId);
    m_peerTurnGeneration.remove(userId);
    m_peerTurnExpiry.remove(userId);
    dropRecvPipelines(userId);
    for (int s = 0; s < kVideoStreamCount; ++s)
        m_rrSnapshots.remove({userId, s});

    // ONE exit point for "this peer connection is gone". It used to be
    // the caller's job to follow removePeer() with peerDisconnected(),
    // and two of the five call sites did not: the roster prune
    // (dropPeer, V-M5) and the three replace paths in handleCallInvite
    // (dead peer / glare loss / new call id).
    //
    // That signal is not cosmetic — ServerConnection answers it by
    // dropping the peer's entry from VideoStreamRegistry and its level
    // meter. Without it the departed (or restarted) peer keeps its LAST
    // DECODED FRAME on screen: a member who crashed and was pruned from
    // the roster leaves a frozen video tile behind, and a peer that
    // restarted its session shows the dead session's final frame until
    // the new stream's first IDR lands — which is exactly the "frozen
    // share" symptom the explicit stream on/off work (S-7) set out to
    // remove, arriving by a different door.
    //
    // Emitting from here makes it structurally impossible to add a
    // sixth call site that forgets.
    if (held) emit peerDisconnected(userId);
}

nlohmann::json VoiceEngine::localCapsJson() {
    PeerCaps caps;
    caps.videoRtp = true;
    // We both open and understand the reliable control channel (S-2).
    caps.controlDc = true;
    // Probe the codec backends compiled into this build. A platform
    // with no encoder still advertises its decode side so it can
    // receive video it can't send.
    caps.h264ProfilesEncode = VideoEncoder::h264EncodeProfiles();
    caps.h264ProfilesDecode = VideoDecoder::h264DecodeProfiles();
    if (!caps.h264ProfilesEncode.isEmpty() || !caps.h264ProfilesDecode.isEmpty())
        caps.videoCodecs << videoCodecIdH264();
    // S-18: advertise h265 on the DECODE side only. Whether we can
    // encode it is nobody else's business — a peer uses this list to
    // decide what to send US. Runtime-probed (VideoToolbox media
    // engine / a registered Media Foundation MFT), so two builds of the
    // same binary on different machines can legitimately disagree.
    //
    // videohealth overrides the probe: once a decoder has actually
    // refused to come up, the probe is known to have been wrong and
    // this list must stop claiming h265 — for the rest of this process
    // and for every later call in it, not just the one that failed.
    if (VideoDecoder::h265DecodeSupported() && !videohealth::h265DecodeBroken())
        caps.videoCodecs << videoCodecIdH265();
    if (VideoEncoder::queryCaps(VideoCodecKind::Av1Lossless).losslessSupported)
        caps.lossless << QStringLiteral("av1-dc");
    return caps.toJson();
}

void VoiceEngine::announceLocalCaps() {
    if (!m_running) return;
    // Same shape onControlMessage's `t == "caps"` branch parses, and
    // the same payload the invite/answer carries — a peer cannot tell
    // (and must not care) which door our caps arrived through.
    const nlohmann::json msg = {{"t", "caps"}, {"caps", localCapsJson()}};
    const QByteArray wire = QByteArray::fromStdString(msg.dump());
    int sent = 0;
    for (auto* peer : m_peers) {
        if (!peer) continue;
        // sendControl gates on the peer's own caps and buffers until a
        // reliable channel opens, so a peer still mid-handshake is not
        // missed — and one that never speaks the control channel never
        // sent us H.265 in the first place.
        peer->sendControl(wire);
        ++sent;
    }
    qCInfo(logVoice, "re-announced local caps to %d peer(s): %s", sent,
          msg.at("caps").dump().c_str());
}

void VoiceEngine::onDecoderUnavailable(const QString& userId, int streamId,
                                       int codec) {
    const VideoCodecKind kind = VideoCodecKind(codec);
    qCWarning(logVoice, "no %s decoder for %s stream %d",
             videoCodecName(kind), qPrintable(userId), streamId);
    // H.265 is the only codec with somewhere to fall back TO: the mesh
    // always has H.264, and dropping h265 from our caps is what makes
    // every sender re-select it. Retracting h264 or av1-dc would just
    // turn a broken stream into no stream.
    if (kind != VideoCodecKind::H265) return;
    // THE rate limit. Latching is process-wide and returns true exactly
    // once, so a flood of undecodable access units — across both
    // streams and every peer in the mesh — produces one announcement.
    if (!videohealth::markH265DecodeBroken()) return;
    announceLocalCaps();
}

void VoiceEngine::onControlMessage(const QString& userId, const QByteArray& json) {
    const auto doc = nlohmann::json::parse(json.constData(),
                                           json.constData() + json.size(),
                                           nullptr, /*allow_exceptions=*/false);
    if (doc.is_discarded() || !doc.is_object()) {
        qCWarning(logVoice, "malformed control message from %s (%d bytes)",
                 qPrintable(userId), int(json.size()));
        return;
    }
    // Every read below is type-checked: the peer's build, not ours, wrote this
    // message, and a throwing value<>() here escapes a libdatachannel
    // callback and takes the app down (V-3).
    namespace js = bsfchat::jsonsafe;
    const std::string t = js::str(doc, "t");
    if (t == "caps") {
        // Mid-call capability refresh — including the RETRACTION a peer
        // sends when a codec it advertised turns out to be undecodable
        // on its machine (announceLocalCaps / onDecoderUnavailable).
        //
        // Nothing further is needed to act on it, and that is load
        // bearing rather than an omission:
        //   * PeerConnectionManager::sendVideoFrame's per-peer backstop
        //     reads m_remoteCaps directly, so from this instant H.265
        //     frames toward this peer are dropped rather than sent into
        //     a decoder that cannot take them;
        //   * ScreenShareController / CameraController ask
        //     negotiatedVideoCodec() on EVERY capture tick, so the next
        //     captured frame re-runs videocodec::select over the new
        //     caps, gets H.264, and hands VideoSendPipeline a config
        //     that is not sameSessionAs the running H.265 session — the
        //     encoder is rebuilt and the first frame out of it is an
        //     IDR, which is exactly what the recovering viewer needs.
        //     sendVideoFrame then flips the payload type to 96 with no
        //     renegotiation, and the viewer's VoiceEngine builds a
        //     fresh H.264 receive pipeline for the new PT.
        // Recovery is therefore one capture tick, not one keyframe
        // interval. (A share of a perfectly static screen produces no
        // capture tick and so waits for the next pixel to change —
        // the same pre-existing property as the H.264 profile flip.)
        if (auto* peer = m_peers.value(userId)) {
            peer->setRemoteCaps(PeerCaps::fromJson(js::object(doc, "caps")));
            maybeSetupVideoFor(userId);
        }
    } else if (t == "kf") {
        // App-level keyframe request — the guaranteed cross-version
        // recovery path (RTCP PLI also feeds videoKeyframeRequested).
        const int stream = js::int32(doc, "stream");
        if (stream >= 0 && stream < kVideoStreamCount)
            emit videoKeyframeRequested(stream);
    } else if (t == "stream") {
        // S-7: explicit stream lifecycle. Before this existed a stopped
        // share left the viewer on a frozen frame until the 4 s
        // liveness timeout, and then on "Starting share…" until the
        // roster poll cleared the announced flag — up to ~9 s of lying
        // UI after the sender stopped.
        const int stream = js::int32(doc, "stream");
        if (stream < 0 || stream >= kVideoStreamCount) return;
        // "on" may arrive as a bool or a 0/1 number depending on the
        // sender's json library; anything else reads as the default.
        const bool on = js::boolean(doc, "on", true);
        if (!on) {
            // Drop the decode worker too: whatever restarts the stream
            // starts at a keyframe, so nothing about the old session is
            // worth keeping, and its queued AUs would decode into the
            // cleared tile.
            if (auto* p = m_recvPipelines.take({userId, stream}))
                retireRecvPipeline(p);
        }
        qCInfo(logVoice, "peer %s stream %d %s", qPrintable(userId), stream,
              on ? "started" : "stopped");
        emit peerVideoStreamState(userId, stream, on);
    } else if (t == "rr") {
        // Receiver report for OUR outgoing stream toward `userId`:
        // cumulative received bytes plus (S-17) cumulative expected /
        // lost RTP packets. Packets are what the rate controller is
        // graded on; bytes survive only as a goodput cross-check.
        const int stream = js::int32(doc, "stream");
        if (stream < 0 || stream >= kVideoStreamCount) return;
        if (!m_peers.contains(userId)) return;
        const quint64 rxBytes = js::count(doc, "b");
        // A peer on a build that predates the packet counters sends
        // neither field. That must read as "no opinion" — not as total
        // loss, which would collapse the share for everyone else.
        const auto* e = js::member(doc, "e");
        const auto* l = js::member(doc, "l");
        const bool hasLoss = e && l && e->is_number() && l->is_number();
        const quint64 expected = hasLoss ? js::count(doc, "e") : 0;
        const quint64 lost = hasLoss ? js::count(doc, "l") : 0;
        const VideoDeliveryReport report =
            m_rrSnapshots[{userId, stream}].update(
                rxBytes, expected, lost, hasLoss,
                QDateTime::currentMSecsSinceEpoch());
        emit videoDeliveryReport(userId, stream, report);
    } else {
        qCDebug(logVoice, "unhandled control '%s' from %s",
               t.c_str(), qPrintable(userId));
    }
}

void VoiceEngine::sendReceiverReports() {
    for (auto it = m_recvPipelines.constBegin();
         it != m_recvPipelines.constEnd(); ++it) {
        auto* peer = m_peers.value(it.key().first);
        if (!peer) continue;
        // "e"/"l" are cumulative RTP packets expected and confirmed
        // lost (S-17). Cumulative rather than per-window so a dropped
        // report costs accuracy for one interval instead of inventing
        // a loss spike, and so the sender owns the windowing.
        const VideoStreamId sid = VideoStreamId(it.key().second);
        nlohmann::json rr = {
            {"t", "rr"},
            {"stream", it.key().second},
            {"f", it.value()->rxFrames()},
            {"b", it.value()->rxBytes()},
            {"e", peer->videoRxPackets(sid) + peer->videoLostPackets(sid)},
            {"l", peer->videoLostPackets(sid)},
        };
        peer->sendControl(QByteArray::fromStdString(rr.dump()));
    }
}

namespace {
QByteArray streamControlJson(int stream, bool on) {
    return QByteArrayLiteral("{\"t\":\"stream\",\"stream\":")
        + QByteArray::number(stream) + QByteArrayLiteral(",\"on\":")
        + (on ? "1" : "0") + "}";
}
} // namespace

void VoiceEngine::announceVideoStreamState(VideoStreamId stream, bool on) {
    const int idx = int(stream);
    if (idx < 0 || idx >= kVideoStreamCount) return;
    m_streamAnnounced[idx] = on;
    if (!m_running) return;
    const QByteArray json = streamControlJson(idx, on);
    for (auto* peer : m_peers) {
        if (peer) peer->sendControl(json);
    }
}

void VoiceEngine::setVideoSendCeiling(VideoStreamId stream, int maxKbps) {
    const int idx = int(stream);
    if (idx < 0 || idx >= kVideoStreamCount) return;
    if (m_pacerCeilingKbps[idx] == maxKbps) return;
    m_pacerCeilingKbps[idx] = maxKbps;
    for (auto* peer : m_peers) {
        if (peer) peer->setVideoPacingCeilingKbps(stream, maxKbps);
    }
}

// Brings one peer up to date with everything about our send side that
// it missed by connecting late: the pacer ceiling, and which streams are
// already running. Safe to call more than once — the announcements are
// idempotent on the receiving end.
void VoiceEngine::catchUpVideoState(PeerConnectionManager* peer) {
    if (!peer || !peer->remoteSupportsVideoRtp()) return;
    for (int s = 0; s < kVideoStreamCount; ++s) {
        if (m_pacerCeilingKbps[s] > 0)
            peer->setVideoPacingCeilingKbps(VideoStreamId(s), m_pacerCeilingKbps[s]);
        if (m_streamAnnounced[s])
            peer->sendControl(streamControlJson(s, true));
    }
}

void VoiceEngine::maybeSetupVideoFor(const QString& userId) {
    auto* peer = m_peers.value(userId);
    if (!peer || !peer->remoteSupportsVideoRtp()) return;
    // The catch-up must NOT sit behind m_videoSendActive. That flag is
    // only set once ScreenShareController sees a video-capable peer, so
    // for the exact case this replay exists for — a share started while
    // nobody capable was connected — it is still false at the moment
    // the first such peer's caps arrive, and the whole replay was
    // skipped. The viewer then heard about a camera started after it
    // connected and never about the share that was already running
    // (rc.15). What we have announced is a fact about us; it does not
    // depend on whether the RTP tracks exist yet.
    catchUpVideoState(peer);
    if (!m_videoSendActive) return;
    peer->ensureVideoTracks();
}

void VoiceEngine::prepareVideoSend() {
    if (!m_running) return;
    const bool firstActivation = !m_videoSendActive;
    m_videoSendActive = true;
    for (auto it = m_peers.begin(); it != m_peers.end(); ++it) {
        if (!it.value() || !it.value()->remoteSupportsVideoRtp()) continue;
        it.value()->ensureVideoTracks();
        // The other half of the same ordering hole: peers that were
        // already connected when the send side latched on never got the
        // replay either, because maybeSetupVideoFor ran (and bailed)
        // before this point and is not called again.
        if (firstActivation) catchUpVideoState(it.value());
    }
}

void VoiceEngine::broadcastEncodedVideo(VideoStreamId stream, const EncodedFrame& frame) {
    if (!m_running) return;
    for (auto* peer : m_peers) {
        // S-1: decode capability, not track state. A peer whose caps
        // carry no h264 gets the JPEG fan-out instead — pushing RTP at
        // it burns uplink to paint nothing.
        if (peer && peer->remoteCanReceiveRtpVideo())
            peer->sendVideoFrame(stream, frame);
    }
}

void VoiceEngine::broadcastLosslessVideo(VideoStreamId stream, const EncodedFrame& frame) {
    if (!m_running) return;
    static const QString kAv1Dc = QStringLiteral("av1-dc");
    for (auto* peer : m_peers) {
        if (peer && peer->remoteCaps().lossless.contains(kAv1Dc))
            peer->sendLosslessFrame(stream, frame);
    }
}

bool VoiceEngine::allPeersSupportLossless() const {
    static const QString kAv1Dc = QStringLiteral("av1-dc");
    bool any = false;
    for (auto* peer : m_peers) {
        // Same capability predicate as every other fan-out decision
        // (S-1): a peer that cannot decode our video is not a viewer
        // whose opinion on lossless matters.
        if (!peer || !peer->remoteCanReceiveRtpVideo()) continue;
        if (!peer->remoteCaps().lossless.contains(kAv1Dc)) return false;
        any = true;
    }
    return any;
}

bool VoiceEngine::losslessBackpressure(qint64 budgetBytes) const {
    for (auto* peer : m_peers) {
        if (peer && peer->losslessBufferedAmount() > budgetBytes) return true;
    }
    return false;
}

bool VoiceEngine::hasLegacyOpenPeers(VideoStreamId stream) const {
    // "Needs the JPEG path" (S-1): an open data channel plus either no
    // advertised h264 decode at all (legacy client, Android without a
    // decoder) or a capable peer whose track is still renegotiating
    // (the broadcast transition-gap rule).
    for (auto* peer : m_peers) {
        if (peer && peer->isChannelOpen() && peer->needsLegacyJpeg(stream))
            return true;
    }
    return false;
}

bool VoiceEngine::hasVideoCapablePeers() const {
    for (auto* peer : m_peers) {
        if (peer && peer->remoteCanReceiveRtpVideo()) return true;
    }
    return false;
}

H264Profile VoiceEngine::negotiatedH264Profile() const {
    static const QString kHigh = QStringLiteral("high");
    if (!VideoEncoder::h264EncodeProfiles().contains(kHigh))
        return H264Profile::ConstrainedBaseline;
    for (auto* peer : m_peers) {
        if (!peer || !peer->remoteCanReceiveRtpVideo()) continue;
        if (!peer->remoteCaps().h264ProfilesDecode.contains(kHigh))
            return H264Profile::ConstrainedBaseline;
    }
    return H264Profile::High;
}

VideoCodecKind VoiceEngine::negotiatedVideoCodec(
    videocodec::Preference preference) const {
    QList<videocodec::Viewer> viewers;
    viewers.reserve(m_peers.size());
    for (auto* peer : m_peers) {
        if (!peer) continue;
        viewers.append({peer->remoteCaps(), peer->remoteCapsKnown()});
    }
    return videocodec::select(preference, VideoEncoder::h265EncodeSupported(),
                              viewers);
}

VideoReceivePipeline* VoiceEngine::recvPipeline(const QString& userId, int streamId,
                                                VideoCodecKind codec) {
    const QPair<QString, int> key{userId, streamId};
    if (auto* existing = m_recvPipelines.value(key)) {
        if (existing->codec() == codec) return existing;
        // Sender switched codec mid-call (lossless toggle, or the
        // H.264 ↔ H.265 renegotiation-free switch) — rebuild.
        m_recvPipelines.remove(key);
        // deleteLater() would still run the joining destructor, just one
        // event-loop turn later — on the GUI thread all the same.
        existing->retire();
    }
    auto* pipeline = new VideoReceivePipeline(userId, VideoStreamId(streamId),
                                              codec, this);
    pipeline->setPlayoutMaxDelayMs(m_videoSmoothingMs);
    m_recvPipelines[key] = pipeline;
    connect(pipeline, &VideoReceivePipeline::frameDecoded,
            this, &VoiceEngine::peerVideoFrameDecoded);
    // Decode hiccup (loss/backlog) — ask THAT sender for an IDR.
    connect(pipeline, &VideoReceivePipeline::keyframeNeeded,
            this, [this](const QString& uid, int stream) {
        if (auto* peer = m_peers.value(uid))
            peer->requestPeerKeyframe(VideoStreamId(stream));
    });
    // The codec this machine advertised turned out to be undecodable
    // here — correct our caps and tell everyone (queued: the pipeline
    // emits this from its decode worker thread).
    connect(pipeline, &VideoReceivePipeline::decoderUnavailable,
            this, &VoiceEngine::onDecoderUnavailable);
    return pipeline;
}

void VoiceEngine::dropRecvPipelines(const QString& userId) {
    for (int s = 0; s < kVideoStreamCount; ++s) {
        if (auto* p = m_recvPipelines.take({userId, s})) retireRecvPipeline(p);
    }
}

void VoiceEngine::retireRecvPipeline(VideoReceivePipeline* p) {
    // With playout smoothing on, a pipeline holds up to a ceiling's worth
    // of decoded pictures and releases them from a GUI-thread timer — and
    // deleteLater() is not immediate, so that timer can still fire. Its
    // frames would land in a tile the stream's stop has just blanked and
    // mark it live again for the registry's 4 s timeout. Cut the output
    // first; nothing a retired pipeline shows is wanted.
    // retire() cuts every output itself and never joins the decode
    // thread on this one.
    p->retire();
}

void VoiceEngine::setVideoSmoothingMs(int ms) {
    m_videoSmoothingMs = qMax(0, ms);
    for (auto* p : std::as_const(m_recvPipelines))
        if (p) p->setPlayoutMaxDelayMs(m_videoSmoothingMs);
}

void VoiceEngine::handleCallInvite(const QString& sender, const QString& callId,
                                   const std::string& sdp, const nlohmann::json& caps) {
    if (!m_running) {
        qCInfo(logVoice, "ignore invite from %s — engine not running",
              qPrintable(sender));
        return;
    }
    qCInfo(logVoice, "recv invite from %s callId=%s sdp_bytes=%zu",
          qPrintable(sender), qPrintable(callId), sdp.size());

    // V-8: answering wires our mic to the sender, so only voice-channel
    // members get an answer. Not on the roster yet (their m.call.member
    // may still be in flight): hold the invite for the grace period.
    {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        auto held = m_heldInvites.find(sender);
        const qint64 first = held != m_heldInvites.end() ? held->firstHeldMs : now;
        switch (voice::gateInvite(m_voiceRoster, sender, first, now)) {
        case voice::InviteGate::Accept:
            m_heldInvites.remove(sender);
            break;
        case voice::InviteGate::Hold:
            if (held == m_heldInvites.end()
                && m_heldInvites.size() >= kMaxHeldInvites) {
                qCWarning(logVoice, "rejecting call invite from %s — not in the "
                         "voice channel (%d invites already held)",
                         qPrintable(sender), int(m_heldInvites.size()));
                return;
            }
            m_heldInvites[sender] = HeldInvite{callId, sdp, caps, first};
            if (!m_heldInviteTimer.isActive())
                m_heldInviteTimer.start(int(voice::kInviteRosterGraceMs - (now - first)));
            qCInfo(logVoice, "holding invite from %s until they join the voice "
                  "channel", qPrintable(sender));
            return;
        case voice::InviteGate::Reject:
            m_heldInvites.remove(sender);
            qCWarning(logVoice, "rejecting call invite from %s — not in the "
                     "voice channel", qPrintable(sender));
            return;
        }
    }

    if (auto* existing = m_peers.value(sender)) {
        const auto state = existing->peerState();
        if (state == PeerConnectionManager::PeerState::Failed
            || state == PeerConnectionManager::PeerState::Disconnected) {
            // Dead connection — the remote is retrying. Replace it.
            qCInfo(logVoice, "invite from %s replaces dead peer",
                  qPrintable(sender));
            removePeer(sender);
        } else if (existing->isOfferer()
                   && state != PeerConnectionManager::PeerState::Connected) {
            // Glare: both sides offered simultaneously. Deterministic
            // tie-break — the lexicographically LESSER user id's offer
            // wins; both sides apply the same rule so exactly one
            // connection survives.
            if (sender < m_localUserId) {
                qCInfo(logVoice, "glare with %s — remote wins, answering",
                      qPrintable(sender));
                removePeer(sender);
            } else {
                qCInfo(logVoice, "glare with %s — we win, ignoring invite",
                      qPrintable(sender));
                return;
            }
        } else if (callId != m_callIds.value(sender)) {
            // New call_id from a peer we already hold — they restarted
            // their session; our existing connection is stale.
            qCInfo(logVoice, "invite from %s carries new callId — replacing peer",
                  qPrintable(sender));
            removePeer(sender);
        } else {
            qCInfo(logVoice, "ignore duplicate invite from %s",
                  qPrintable(sender));
            return;
        }
    }

    // V-C3. An invite with no call id used to be stored as-is, and from
    // then on every event of that call — our own answer included — went
    // out unidentified, which the far side discards. Mint one instead:
    // our half of the exchange is then always identifiable, and the
    // peer's unidentified events still match (matchCallId).
    QString effectiveCallId = callId;
    if (effectiveCallId.isEmpty()) {
        effectiveCallId = generateCallId();
        qCWarning(logVoice, "invite from %s carries no callId — using %s for "
                 "our half of the call", qPrintable(sender),
                 qPrintable(effectiveCallId));
    }
    m_callIds[sender] = effectiveCallId;

    auto config = buildRtcConfig();
    auto* peer = new PeerConnectionManager(sender, effectiveCallId, config, this);
    m_peers[sender] = peer;
    wirePeer(peer, sender);
    peer->setRemoteCaps(PeerCaps::fromJson(caps));

    peer->applyOffer(sdp);
    // Their candidates are sent ONCE and commonly beat (or race) this
    // invite through the timeline — replay whatever we parked for this
    // call id now that a peer exists to take them. Keyed on the id the
    // peer object actually holds (identical to the invite's, except for
    // the minted-id case above, where nothing can have been parked).
    replayInboundCandidates(sender, effectiveCallId);
    // If we're mid-share, upgrade this newcomer to video right after
    // the initial exchange (ensureVideoTracks queues the renegotiation
    // until signaling is stable again).
    maybeSetupVideoFor(sender);
}

void VoiceEngine::handleCallAnswer(const QString& sender, const QString& callId,
                                   const std::string& sdp, const nlohmann::json& caps) {
    qCInfo(logVoice, "recv answer from %s callId=%s sdp_bytes=%zu",
          qPrintable(sender), qPrintable(callId), sdp.size());
    const QString held = m_callIds.value(sender);
    switch (voice::matchCallId(callId, held)) {
    case voice::CallIdMatch::Reject:
        qCInfo(logVoice, "ignore answer from %s — callId mismatch (ours %s)",
              qPrintable(sender), qPrintable(held));
        return;
    case voice::CallIdMatch::AcceptUnidentified:
        // V-C3. The peer answered without echoing a call id, which means
        // it never learned ours. Its answer can still only be about the
        // one call we have with it, and rejecting it strands the call
        // for good, so take it and say so.
        qCWarning(logVoice, "answer from %s carries no callId — accepting it "
                 "for call %s", qPrintable(sender), qPrintable(held));
        break;
    case voice::CallIdMatch::Accept:
        break;
    }
    if (auto* peer = m_peers.value(sender)) {
        peer->setRemoteCaps(PeerCaps::fromJson(caps));
        peer->applyAnswer(sdp);
        // The remote description is set now, so anything parked for
        // this call can finally be handed to libdatachannel. Parked
        // candidates are keyed by the id WE minted, which is what an
        // unidentified answer resolves to.
        replayInboundCandidates(sender, held);
        maybeSetupVideoFor(sender);
    } else {
        qCWarning(logVoice, "answer from unknown peer %s",
                 qPrintable(sender));
    }
}

void VoiceEngine::handleCallNegotiate(const QString& sender, const QString& callId,
                                      const std::string& type, const std::string& sdp) {
    // V-C3: an unidentified negotiate (no call id at all) belongs to the
    // one call we hold with this peer; only a MISMATCHING id is stale.
    if (voice::matchCallId(callId, m_callIds.value(sender))
        == voice::CallIdMatch::Reject) {
        qCInfo(logVoice, "ignore negotiate from %s — callId mismatch",
              qPrintable(sender));
        return;
    }
    auto* peer = m_peers.value(sender);
    if (!peer) {
        qCWarning(logVoice, "negotiate from unknown peer %s", qPrintable(sender));
        return;
    }
    if (!peer->initialNegotiationDone()) {
        // A negotiate event can't legitimately precede the initial
        // offer/answer round-trip — likely a stale timeline replay.
        qCInfo(logVoice, "ignore premature negotiate from %s", qPrintable(sender));
        return;
    }

    if (type == "offer") {
        if (peer->hasPendingLocalReoffer()) {
            // Renegotiation glare: both sides re-offered at once. Same
            // deterministic tie-break as the invite path — the
            // lexicographically LESSER id is impolite and its offer
            // wins; the polite side rolls back and answers.
            if (sender < m_localUserId) {
                qCInfo(logVoice, "negotiate glare with %s — remote wins, rolling back",
                      qPrintable(sender));
                peer->rollbackLocalReoffer();
            } else {
                qCInfo(logVoice, "negotiate glare with %s — we win, ignoring offer",
                      qPrintable(sender));
                return;
            }
        }
        peer->applyNegotiateOffer(sdp);
    } else if (type == "answer") {
        peer->applyNegotiateAnswer(sdp);
    } else {
        qCWarning(logVoice, "negotiate from %s with unknown type '%s'",
                 qPrintable(sender), type.c_str());
    }
}

void VoiceEngine::handleCallCandidates(const QString& sender, const QString& callId,
                                        const std::vector<std::pair<std::string, std::string>>& candidates) {
    if (candidates.empty()) return;
    auto* peer = m_peers.value(sender);
    // V-C3: as for answers — no id means "the call we have with you",
    // a different id means a call that is not this one.
    if (peer && voice::matchCallId(callId, m_callIds.value(sender))
                    != voice::CallIdMatch::Reject) {
        for (const auto& [cand, mid] : candidates) {
            peer->addRemoteCandidate(cand, mid);
        }
        return;
    }
    // No peer yet, or the peer we hold belongs to an older call id and
    // the matching invite is still in flight. Candidates are sent
    // exactly once, so dropping them here (the old behaviour) meant
    // permanently losing the remote's transport addresses — ICE then
    // never completed and the connect watchdog reaped the peer 30 s
    // later. Park them instead.
    bufferInboundCandidates(sender, callId, candidates);
}

void VoiceEngine::bufferInboundCandidates(
    const QString& sender, const QString& callId,
    const std::vector<std::pair<std::string, std::string>>& candidates) {
    if (sender.isEmpty() || callId.isEmpty()) return;
    pruneInboundCandidates();
    const QPair<QString, QString> key{sender, callId};
    if (!m_inboundCandidates.contains(key)
        && m_inboundCandidates.size() >= kMaxInboundCandidateCalls) {
        qCWarning(logVoice, "inbound candidate buffer full (%d calls) — "
                 "dropping candidates for %s/%s",
                 int(m_inboundCandidates.size()), qPrintable(sender),
                 qPrintable(callId));
        return;
    }
    auto& bucket = m_inboundCandidates[key];
    if (bucket.firstSeenMs == 0)
        bucket.firstSeenMs = QDateTime::currentMSecsSinceEpoch();
    for (const auto& c : candidates) {
        if (int(bucket.items.size()) >= kMaxInboundCandidatesPerCall) break;
        bucket.items.push_back(c);
    }
    qCInfo(logVoice, "parked %d ICE candidate(s) from %s for call %s "
          "(%d held)", int(candidates.size()), qPrintable(sender),
          qPrintable(callId), int(bucket.items.size()));
}

void VoiceEngine::replayInboundCandidates(const QString& sender,
                                          const QString& callId) {
    // Check the peer BEFORE taking: a mismatched call id must leave the
    // bucket parked for whichever peer eventually claims it.
    auto* peer = m_peers.value(sender);
    if (!peer || peer->callId() != callId) return;
    const auto bucket = m_inboundCandidates.take({sender, callId});
    if (bucket.items.empty()) return;
    qCInfo(logVoice, "replaying %d parked ICE candidate(s) for %s/%s",
          int(bucket.items.size()), qPrintable(sender), qPrintable(callId));
    for (const auto& [cand, mid] : bucket.items) {
        peer->addRemoteCandidate(cand, mid);
    }
}

void VoiceEngine::dropInboundCandidates(const QString& sender,
                                        const QString& callId) {
    m_inboundCandidates.remove({sender, callId});
}

void VoiceEngine::pruneInboundCandidates() {
    if (m_inboundCandidates.isEmpty()) return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (auto it = m_inboundCandidates.begin(); it != m_inboundCandidates.end(); ) {
        if (now - it.value().firstSeenMs > kInboundCandidateTtlMs) {
            qCInfo(logVoice, "expiring parked ICE candidates for %s/%s",
                  qPrintable(it.key().first), qPrintable(it.key().second));
            it = m_inboundCandidates.erase(it);
        } else {
            ++it;
        }
    }
}

void VoiceEngine::handleCallHangup(const QString& sender, const QString& callId) {
    // Only honour a hangup for the call we actually hold — a late
    // hangup from a session the peer already replaced must not kill
    // the live connection. Empty stored id = no peer = no-op.
    const QString stored = m_callIds.value(sender);
    if (stored.isEmpty() || callId != stored) {
        // Still drop anything parked for the call being hung up: that
        // peer is never going to materialise.
        dropInboundCandidates(sender, callId);
        return;
    }
    // A hangup is a clean departure, not a failure.
    m_gaveUpPeers.remove(sender);
    // Drops this call's parked candidates and emits peerDisconnected.
    removePeer(sender);
}

void VoiceEngine::setMuted(bool muted) {
    if (m_audioEngine) m_audioEngine->setMuted(muted);
}

void VoiceEngine::setDeafened(bool deafened) {
    if (m_audioEngine) m_audioEngine->setDeafened(deafened);
}

void VoiceEngine::onLocalDescription(const QString& peerId, const std::string& type, const std::string& sdp) {
    // V-C3. The call id comes from the PEER OBJECT, not from m_callIds.
    //
    // The two are meant to agree, but m_callIds is a side table this
    // class edits on its own schedule while the peer that will emit the
    // description lives on: removePeer() erases the map entry and only
    // deleteLater()s the peer, so every description and candidate batch
    // that peer emits before the delete actually runs — a queued local
    // description is exactly that — looked the id up in a map that no
    // longer had it and went out with `"call_id": ""`.
    //
    // An empty id on the wire is not a no-op. The receiving client
    // stores whatever the invite carried (VoiceEngine::handleCallInvite:
    // `m_callIds[sender] = callId`) and echoes it back on its answer, so
    // ONE such invite poisons the whole call: every answer, candidate
    // batch and negotiate for it then fails our own equality check,
    // there is no audio, nothing errors, and the 30 s setup watchdog
    // re-offers into the same wall until somebody leaves the channel.
    //
    // PeerConnectionManager::callId() is set in its constructor and is
    // const for the peer's life, so it cannot go missing while there is
    // a peer to emit anything at all.
    auto* peer = m_peers.value(peerId);
    if (!peer) {
        // Nothing to identify the call with, and nothing to connect:
        // this description belongs to a peer we have already dropped.
        qCInfo(logVoice, "dropping local %s for %s — peer already gone",
              type.c_str(), qPrintable(peerId));
        return;
    }
    const QString callId = peer->callId();

    // After the initial offer/answer round-trip, descriptions are
    // renegotiations (adding video m-lines etc.) and take the
    // bsfchat.call.negotiate path — legacy clients never receive them
    // because renegotiation is only ever triggered toward peers whose
    // caps advertise video_rtp.
    if (peer->initialNegotiationDone()) {
        sendCallEvent(QString::fromUtf8(bsfchat::event_type::kCallNegotiate),
                      voice::buildNegotiate(callId, peerId, type, sdp));
        return;
    }

    if (type == "offer") {
        sendCallEvent(QString::fromUtf8(bsfchat::event_type::kCallInvite),
                      voice::buildInvite(callId, peerId, sdp, localCapsJson()));
    } else if (type == "answer") {
        sendCallEvent(QString::fromUtf8(bsfchat::event_type::kCallAnswer),
                      voice::buildAnswer(callId, peerId, sdp, localCapsJson()));
    }
}

void VoiceEngine::onLocalCandidate(const QString& peerId, const std::string& candidate, const std::string& mid) {
    m_pendingCandidates[peerId].emplace_back(candidate, mid);
}

void VoiceEngine::flushCandidateBatch() {
    // Cheap piggy-back: this ticks every 500 ms for the whole call, so
    // it is the natural place to age out parked inbound candidates and to
    // drive the outbound retry schedule (V-M2) — no second timer.
    pruneInboundCandidates();
    flushOutbox();

    for (auto it = m_pendingCandidates.begin(); it != m_pendingCandidates.end(); ) {
        if (it.value().empty()) {
            it = m_pendingCandidates.erase(it);
            continue;
        }

        // V-C3: the peer owns the call id — see onLocalDescription. A
        // batch for a peer we no longer hold is dropped rather than sent
        // unidentified; there is no connection left for it to help.
        auto* peer = m_peers.value(it.key());
        if (!peer) {
            it = m_pendingCandidates.erase(it);
            continue;
        }
        const nlohmann::json content =
            voice::buildCandidates(peer->callId(), it.key(), it.value());
        // V-M2: the batch is handed to the outbox, which keeps it until
        // the server has actually taken it and re-sends it on backoff if
        // not. Candidates are sent exactly ONCE on this path, so before
        // the outbox a single failed PUT lost them permanently and the
        // peer never learned a route — a 30 s stall ending in the setup
        // watchdog. Clearing the local batch here is safe precisely
        // because the outbox now owns a copy.
        sendCallEvent(QString::fromUtf8(bsfchat::event_type::kCallCandidates),
                      content);
        it.value().clear();
        ++it;
    }
}

void VoiceEngine::sendCallEvent(const QString& eventType, const nlohmann::json& content) {
    // V-M2: queued rather than fired and forgotten. A lost invite/answer/
    // hangup used to cost a full 30 s — the peer sat in Connecting until
    // the setup watchdog reaped it.
    const quint64 token = m_outbox.add(
        eventType, QByteArray::fromStdString(content.dump()),
        QDateTime::currentMSecsSinceEpoch());
    Q_UNUSED(token);
    flushOutbox();
}

void VoiceEngine::flushOutbox() {
    if (!voice::mayFlushCallEvents(m_running, m_stopping, !m_roomId.isEmpty()))
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (const auto& entry : m_outbox.due(now)) {
        m_client->sendCallEvent(m_roomId, entry.type, entry.payload, entry.token);
    }
}

void VoiceEngine::onCallEventSendResult(quint64 token, bool ok,
                                        const QString& error) {
    if (ok) { m_outbox.onSent(token); return; }
    const bool willRetry =
        m_outbox.onFailed(token, QDateTime::currentMSecsSinceEpoch());
    if (willRetry) {
        qCInfo(logVoice, "call event send failed (%s) — retrying",
              qPrintable(error));
    } else {
        qCWarning(logVoice, "call event dropped after %d attempts: %s",
                 voice::CallEventOutbox::kMaxAttempts, qPrintable(error));
    }
}

rtc::Configuration VoiceEngine::buildRtcConfig() const {
    rtc::Configuration config;

    const auto user = m_turnConfig.value("username").toString();
    const auto pass = m_turnConfig.value("password").toString();

    // The server may return several turn: URIs (udp + tcp transport
    // variants) plus stun: URIs — feed them all to libdatachannel.
    // Credentials are assigned via the IceServer struct fields, NOT
    // embedded in the URL: the ephemeral TURN passwords are base64
    // HMAC values that can contain '+'/'/' and would corrupt a
    // turn:user:pass@host string.
    for (const auto& uriVal : m_turnConfig.value("uris").toArray()) {
        QString u = uriVal.toString();
        if (u.startsWith("turn:") || u.startsWith("turns:")) {
            rtc::IceServer turn(u.toStdString());
            turn.username = user.toStdString();
            turn.password = pass.toStdString();
            config.iceServers.push_back(std::move(turn));
        } else if (u.startsWith("stun:")) {
            rtc::IceServer stun(u.toStdString());
            config.iceServers.push_back(std::move(stun));
        }
    }

    // No default STUN/TURN — server admin must configure their own.
    // On LAN with P2P enabled, direct connections work without STUN.

    // Relay means libdatachannel gathers relay candidates ONLY: no host
    // candidate carrying the LAN address, no server-reflexive one carrying the
    // public IP, so neither is ever put into an m.call.* event and neither the
    // peer nor the room ever sees one. That is the whole mechanism — there is
    // no separate "don't send my candidates" step to forget.
    //
    // Unilateral by construction: it constrains what WE gather. A peer who has
    // left the setting off still sends their own candidates and we still use
    // them, so the call works normally with a mixed pair. Their address is
    // theirs to expose.
    if (icePolicy().relayOnly()) {
        config.iceTransportPolicy = rtc::TransportPolicy::Relay;
    }

    return config;
}

voice::IcePolicyDecision VoiceEngine::icePolicy() const {
    voice::IcePolicyInputs in;
    in.userMode = m_relayMode;
    in.serverAllowsP2P = m_allowP2P;
    for (int s = 0; s < kVideoStreamCount; ++s)
        in.shareHidesIp = in.shareHidesIp || m_streamHidesIp[s];

    // Answered against the ICE servers as BUILT, not against the raw JSON: a
    // `uris` array full of entries with an unrecognised scheme is dropped
    // silently on the way into the configuration, and counting those as a relay
    // would let the join proceed into a gathering phase that produces nothing.
    //
    // Note the recursion this does NOT have: buildRtcConfig() calls icePolicy()
    // only to set the transport policy, and this walks the server list only.
    // Building the list is independent of the policy, so the helper below
    // duplicates that half rather than calling back into buildRtcConfig().
    const auto user = m_turnConfig.value("username").toString();
    const auto pass = m_turnConfig.value("password").toString();
    Q_UNUSED(user); Q_UNUSED(pass);
    for (const auto& uriVal : m_turnConfig.value("uris").toArray()) {
        const QString u = uriVal.toString();
        if (u.startsWith("turn:") || u.startsWith("turns:")) { in.hasTurn = true; break; }
    }

    return voice::decideIcePolicy(in);
}

bool VoiceEngine::relayOnly() const { return icePolicy().relayOnly(); }
bool VoiceEngine::relayIsLocalChoice() const { return icePolicy().localChoice(); }

void VoiceEngine::setRelayMode(voice::RelayMode mode) {
    if (m_relayMode == mode) return;
    // "Hide my IP" switched on DURING a call on a server with no relay:
    // the same refusal a join gets, not a rebuild into peers that gather
    // nothing (which ended the call silently, audit 3). The setting stays
    // as chosen; it is the next join that will be refused with it.
    if (m_running && mode == voice::RelayMode::RelayOnly && !canHideIpAddress()) {
        qCWarning(logVoice, "refusing \"Hide my IP address\" mid-call: no TURN server");
        emit error(voice::relayRefusalMessage(voice::RelaySource::UserSetting));
        return;
    }
    const bool wasRelay = icePolicy().relayOnly();
    m_relayMode = mode;
    if (icePolicy().relayOnly() != wasRelay)
        reestablishAllPeers("the \"Hide my IP address\" setting changed");
}

bool VoiceEngine::canHideIpAddress() const {
    voice::IcePolicyInputs probe;
    probe.userMode = voice::RelayMode::RelayOnly;   // ask the question directly
    probe.serverAllowsP2P = m_allowP2P;
    for (const auto& uriVal : m_turnConfig.value("uris").toArray()) {
        const QString u = uriVal.toString();
        if (u.startsWith("turn:") || u.startsWith("turns:")) { probe.hasTurn = true; break; }
    }
    return !voice::decideIcePolicy(probe).refused();
}

void VoiceEngine::setStreamIpPrivacy(VideoStreamId stream, bool hideIp) {
    const int idx = int(stream);
    if (idx < 0 || idx >= kVideoStreamCount) return;
    if (m_streamHidesIp[idx] == hideIp) return;

    // Refuse rather than accept-and-fail. Setting the flag with no TURN server
    // would make every rebuilt peer connection gather nothing at all: the share
    // would appear to start, nobody would receive it, and the shield would sit
    // on "Hiding IP…" forever with the address it was supposed to hide never
    // having been the reason. The caller checks canHideIpAddress() first, so
    // this is the belt to that braces — but it is the one that is impossible to
    // route around.
    if (hideIp && !canHideIpAddress()) {
        qCWarning(logVoice, "refusing per-share IP privacy: no TURN server");
        emit error(voice::relayRefusalMessage(voice::RelaySource::ShareOption));
        return;
    }
    const bool wasRelay = icePolicy().relayOnly();
    m_streamHidesIp[idx] = hideIp;
    if (icePolicy().relayOnly() != wasRelay)
        reestablishAllPeers(hideIp ? "a share asked to hide the IP address"
                                   : "the share that was hiding the IP ended");
}

void VoiceEngine::reestablishAllPeers(const char* why) {
    if (!m_running) return;   // nothing built yet; start() will use the new policy
    if (m_peers.isEmpty()) return;

    const auto peerIds = m_peers.keys();
    qCInfo(logVoice, "re-establishing %lld peer connection(s): %s",
          static_cast<long long>(peerIds.size()), why);

    for (const QString& userId : peerIds) {
        auto* peer = m_peers.value(userId);
        if (!peer) continue;
        // Tell them first, with the call id THEY know. Without a hangup the far
        // side keeps the dead connection, its mixer row and its video tile
        // until its own watchdog reaps it — tens of seconds of a frozen tile
        // for somebody who is about to reappear in under two.
        sendCallEvent(QString::fromUtf8(bsfchat::event_type::kCallHangup),
                      voice::buildHangup(peer->callId(), userId, "ice_policy_change"));
    }

    for (const QString& userId : peerIds) {
        // removePeer() also clears this peer's receiver-report snapshots, which
        // is what keeps the loss-based rate controller honest across the
        // switch: the new connection seeds a fresh estimator and its first
        // report is a seed rather than a delta against counters from a
        // connection that no longer exists. Without that the estimator would
        // read the reset sequence numbers as catastrophic loss and collapse the
        // bitrate on a link that is merely different.
        removePeer(userId);
    }

    // Offer to everyone, ignoring the `uid > m_localUserId` rule that normally
    // decides direction. That rule exists to stop two sides offering at once;
    // here only one side is switching policy and it has just told the other to
    // forget the connection, so there is no competing offer to collide with.
    // Deferring to the far side's 5 s roster reconciler instead would leave
    // half of all pairs silent for five times as long as the other half.
    for (const QString& userId : peerIds) {
        addPeer(userId, /*isOfferer=*/true);
    }
}

QString VoiceEngine::generateCallId() const {
    return QString("call-%1-%2")
        .arg(QDateTime::currentMSecsSinceEpoch())
        .arg(QRandomGenerator::global()->generate(), 8, 16, QChar('0'));
}

void VoiceEngine::broadcastScreenFrame(const QByteArray& jpegData) {
    if (!m_running) return;
    static int s_bc = 0;
    if (++s_bc % 25 == 1) {
        qCDebug(logVoice, "broadcastScreenFrame: %d peers, %d bytes",
              int(m_peers.size()), int(jpegData.size()));
    }
    for (auto* peer : m_peers) {
        if (!peer) continue;
        // Peers that can decode our RTP video AND have an open track
        // get real video instead; the JPEG keeps flowing to peers with
        // no h264 decode at all AND to capable peers whose track is
        // still renegotiating (long-poll signaling can take seconds),
        // so nobody stares at a placeholder in between (S-1).
        if (!peer->needsLegacyJpeg(VideoStreamId::Screen)) continue;
        peer->sendScreenFrame(jpegData);
    }
}

void VoiceEngine::broadcastCameraFrame(const QByteArray& jpegData) {
    if (!m_running) return;
    static int s_cc = 0;
    if (++s_cc % 25 == 1) {
        qCDebug(logVoice, "broadcastCameraFrame: %d peers, %d bytes",
              int(m_peers.size()), int(jpegData.size()));
    }
    for (auto* peer : m_peers) {
        if (!peer) continue;
        // Same rule as the screen stream: JPEG flows until the peer
        // both advertises h264 decode and has its camera track open,
        // then RTP takes over (S-1).
        if (!peer->needsLegacyJpeg(VideoStreamId::Camera)) continue;
        peer->sendCameraFrame(jpegData);
    }
}
