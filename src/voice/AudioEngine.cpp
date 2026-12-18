#include "voice/AudioEngine.h"

#include <QTimer>
#include <vector>
#include <functional>
#include <QDeadlineTimer>
#include <QElapsedTimer>
#include <QPointer>
#include <QSet>
#include "voice/AudioPacketQueue.h"
#include "voice/AudioWorker.h"
#include "core/AudioDeviceStatus.h"
#include "core/AudioGainSettings.h"
#include "voice/IosAudioSession.h"

#include <QAudioDevice>
#include <QMediaDevices>
#include <QThread>

using bsfchat::voice::AudioPacketQueue;
using bsfchat::voice::VoiceAudioAction;

namespace {
// The one engine that currently owns the platform audio session.
// IosAudioSession's handler is a plain function pointer with no context
// argument, and there is never more than one voice session in this
// process, so a file-static is the honest representation rather than a
// shortcut. Written and read on the GUI thread only: start() and
// teardownThread() both run there, and the AVAudioSession observers are
// registered against [NSOperationQueue mainQueue].
AudioEngine* g_lifecycleOwner = nullptr;
} // namespace

namespace {
// Audio threads still shutting down after stop(): their devices are being
// closed on their own thread while the GUI carries on. A new start waits
// for this set to empty before it opens anything, because on macOS a
// second VoiceProcessingIO unit initialised while the previous one is
// still being torn down fights it for the same hardware.
QSet<QThread*>& retiringThreads()
{
    static QSet<QThread*> threads;
    return threads;
}
std::vector<std::function<void()>>& retireWaiters()
{
    static std::vector<std::function<void()>> waiters;
    return waiters;
}
} // namespace

static void releaseRetireWaitersIfIdle()
{
    if (!retiringThreads().isEmpty()) return;
    auto waiters = std::move(retireWaiters());
    retireWaiters().clear();
    for (auto& w : waiters) w();
}

bool AudioEngine::retiringInProgress()
{
    return !retiringThreads().isEmpty();
}

void AudioEngine::afterRetired(QObject* context, std::function<void()> fn)
{
    // Next event-loop turn at the earliest, either way, so callers see the
    // same ordering whether or not anything happened to be retiring.
    QPointer<QObject> guard(context);
    auto run = [guard, fn = std::move(fn)]() {
        if (guard) fn();
    };
    if (!retiringInProgress()) {
        QMetaObject::invokeMethod(context, run, Qt::QueuedConnection);
        return;
    }
    retireWaiters().push_back(std::move(run));
}

bool AudioEngine::waitForRetiredThreads(int timeoutMs)
{
    QElapsedTimer clock;
    clock.start();
    bool allDone = true;
    for (QThread* t : retiringThreads().values()) {
        const qint64 left = qMax<qint64>(0, timeoutMs - clock.elapsed());
        if (!t->wait(QDeadlineTimer(left))) allDone = false;
    }
    return allDone;
}

AudioEngine::AudioEngine(QObject* parent)
    : QObject(parent)
    , m_queue(std::make_shared<AudioPacketQueue>())
{
    // The subscription nothing in this client had. Without it the
    // device in use was whatever startDevices() resolved at join and
    // stayed that way: AirPods connected mid-call were never used even
    // once macOS had made them the system default, and a device that
    // disappeared left a dead sink. See the "Device enumeration" note in
    // the header for why this instance lives on this thread.
    m_mediaDevices = new QMediaDevices(this);
    // Coalesced. Every notification used to re-enumerate on THIS thread at
    // once, and they come in bursts: building a VoiceProcessingIO unit on
    // macOS creates a private aggregate device (one burst), a Bluetooth
    // headset switching profile is another. Enumerating mid-burst asks
    // CoreAudio about devices while the HAL is reconfiguring them, and
    // those calls wait for it — a UI stall on every join. One enumeration
    // a short quiet period after the last notification sees the settled
    // list, and the worker's own debounce already expected bursts.
    for (QTimer* t : {&m_inputsChangedTimer, &m_outputsChangedTimer}) {
        t->setSingleShot(true);
        t->setInterval(kDeviceChangeCoalesceMs);
    }
    connect(&m_inputsChangedTimer, &QTimer::timeout,
            this, [this]() { pushDeviceSnapshot(true, true); });
    connect(&m_outputsChangedTimer, &QTimer::timeout,
            this, [this]() { pushDeviceSnapshot(false, true); });
    connect(m_mediaDevices, &QMediaDevices::audioInputsChanged,
            &m_inputsChangedTimer, qOverload<>(&QTimer::start));
    connect(m_mediaDevices, &QMediaDevices::audioOutputsChanged,
            &m_outputsChangedTimer, qOverload<>(&QTimer::start));

    // Volume and AGC. Read when a session starts (see start()) and
    // followed live, so a slider moved mid-call is heard as it moves.
    auto& gains = bsfchat::AudioGainSettings::instance();
    connect(&gains, &bsfchat::AudioGainSettings::changed,
            this, &AudioEngine::applyGainSettings);
    connect(&gains, &bsfchat::AudioGainSettings::peerGainChanged, this,
            [this](const QString& userId, float gain) {
                if (m_worker) m_queue->pushPeerGain(userId, gain);
            });

    // The UI's tap-to-resume. Routed through AudioDeviceStatus for the
    // same reason the device captions are: the producer and the consumer
    // have no owner in common.
    connect(&bsfchat::AudioDeviceStatus::instance(),
            &bsfchat::AudioDeviceStatus::resumeRequested,
            this, &AudioEngine::requestAudioResume);
}

void AudioEngine::applyGainSettings()
{
    if (!m_worker) return;
    const auto& gains = bsfchat::AudioGainSettings::instance();
    m_worker->setInputGain(gains.inputGain());
    m_worker->setOutputGain(gains.outputGain());
    m_worker->setAutoGain(gains.autoGain());
}

void AudioEngine::pushDeviceSnapshot(bool input, bool live, bool blocking)
{
    AudioWorker* worker = m_worker;
    // No pipeline to reconfigure. start() seeds the worker itself, from
    // the device set as it stands at that moment.
    if (!worker) return;

    const auto dir = input ? AudioWorker::Direction::Input
                           : AudioWorker::Direction::Output;
    const QList<QAudioDevice> devices = input ? QMediaDevices::audioInputs()
                                              : QMediaDevices::audioOutputs();
    const QAudioDevice def = input ? QMediaDevices::defaultAudioInput()
                                   : QMediaDevices::defaultAudioOutput();

    // A captured lambda rather than a slot invocation, deliberately:
    // QAudioDevice is not registered as a queued-connection metatype,
    // and capturing by value means it never has to be.
    if (live) {
        QMetaObject::invokeMethod(worker, [worker, dir, devices, def]() {
            worker->onSystemDevicesChanged(dir, devices, def);
        }, Qt::QueuedConnection);
    } else {
        // Non-blocking for startAsync(): queued ahead of startDevices() on
        // the same thread, so the worker still sees the snapshot first.
        QMetaObject::invokeMethod(worker, [worker, dir, devices, def]() {
            worker->setDeviceSnapshot(dir, devices, def);
        }, blocking ? Qt::BlockingQueuedConnection : Qt::QueuedConnection);
    }
}

AudioEngine::~AudioEngine() {
    // Destruction without a prior stop() is the application shutting down
    // (VoiceEngine always stops before deleting): block, as this always
    // did, so no audio thread is left running behind the exiting process.
    // The normal leave/switch path has already retired the thread.
    ++m_deferredStart;
    if (m_thread) teardownThread();
}

void AudioEngine::prepareThread() {
    ++m_startGeneration;
    m_thread = new QThread();
    m_thread->setObjectName(QStringLiteral("bsfchat-audio"));

    // No parent: a QObject cannot be moved to another thread while it
    // has one, and the worker must be affine to the audio thread.
    m_worker = new AudioWorker(m_queue);
    // Seed the gates before the thread exists, so a mute that was set
    // while we were stopped is in force from the very first mic frame
    // rather than one applyMicGate() later.
    m_worker->setMuted(m_muted);
    m_worker->setDeafened(m_deafened);
    // Same for volume: in force from the first frame, so a boosted or
    // attenuated user never hears one frame at unity on join.
    applyGainSettings();
    m_worker->moveToThread(m_thread);
    // Canonical worker-object idiom: the worker deletes itself inside
    // its own thread once the event loop exits, so we never destroy an
    // audio-thread QObject from the GUI thread.
    connect(m_thread, &QThread::finished, m_worker, &QObject::deleteLater);

    // Every signal below crosses from the audio thread to this object,
    // which is GUI-affine, so Qt::AutoConnection would already resolve
    // to a queued connection at emit time. Stated explicitly because
    // "must not be direct" is a correctness requirement here, not a
    // preference: peerLevelChanged and micLevelChanged land in QML
    // property bindings, and audioFrameReady lands in
    // PeerConnectionManager::sendAudioFrame, none of which may run on
    // the audio thread.
    connect(m_worker, &AudioWorker::audioFrameReady,
            this, &AudioEngine::audioFrameReady, Qt::QueuedConnection);
    connect(m_worker, &AudioWorker::micLevelChanged,
            this, &AudioEngine::micLevelChanged, Qt::QueuedConnection);
    connect(m_worker, &AudioWorker::peerLevelChanged,
            this, &AudioEngine::peerLevelChanged, Qt::QueuedConnection);
    // Queued for the same reason as the rest: AudioDeviceStatus is read
    // by a QML binding and must only ever be touched from here.
    connect(m_worker, &AudioWorker::captureStalledChanged,
            this, &AudioEngine::captureStalledChanged, Qt::QueuedConnection);
    connect(m_worker, &AudioWorker::playbackFailedChanged,
            this, &AudioEngine::playbackFailedChanged, Qt::QueuedConnection);
    connect(m_worker, &AudioWorker::deviceInUseChanged, this,
            [](bool input, const QString& description) {
                auto& status = bsfchat::AudioDeviceStatus::instance();
                if (input) status.setInputInUse(description);
                else       status.setOutputInUse(description);
            }, Qt::QueuedConnection);

    // TimeCritical is the honest description of a 20ms deadline. Where
    // the platform refuses the hint (Linux without CAP_SYS_NICE) Qt
    // warns and runs at default priority, which is what we had before.
    m_thread->start(QThread::TimeCriticalPriority);

    // Seed the worker's view of the device set before it opens anything,
    // so the join resolves through exactly the same policy as every
    // later change rather than through a parallel path that only runs
    // once.

}

void AudioEngine::finishStart() {
    // Per-user volumes for everyone who has one. Pushed from here, on the
    // GUI thread, before this function returns — and so ahead of any
    // packet from those users, since receivePeerAudio() runs on this
    // thread too. The first pump drains them before its first render.
    const auto& peerGains = bsfchat::AudioGainSettings::instance().peerGains();
    for (auto it = peerGains.cbegin(); it != peerGains.cend(); ++it)
        m_queue->pushPeerGain(it.key(), it.value());

    // Devices are open, so the lifecycle is Running. The Open action is
    // already done — startDevices() above IS the open — so the return
    // value is deliberately dropped here and only the state matters.
    m_lifecycle.onStart();
    g_lifecycleOwner = this;
    // Installed per session rather than once at startup, which is a
    // small departure from the advice in IosAudioSession.h. The reason
    // it is safe: an interruption that arrives with no session is a
    // no-op in the state machine anyway (VoiceAudioState::Stopped
    // answers None to everything), so the window the header warns about
    // has nothing to lose in it.
    bsfchat::ios_audio::setEventHandler(&AudioEngine::platformAudioEventTrampoline);
    publishAudioState();
    m_running = true;
}

bool AudioEngine::start() {
    if (m_thread) return true;
    // Blocking callers block for this too: never two pipelines at once.
    waitForRetiredThreads(kThreadJoinTimeoutMs);
    prepareThread();
    pushDeviceSnapshot(true, false);
    pushDeviceSnapshot(false, false);
    // Open the devices on the audio thread and wait for the verdict.
    // Blocking is safe in both directions: this thread is not the audio
    // thread, and the audio thread cannot be waiting on us. The event is
    // delivered even though the loop may not be up yet — invokeMethod
    // posts and then waits on the semaphore.
    bool ok = false;
    QMetaObject::invokeMethod(m_worker, [w = m_worker, &ok]() {
        ok = w->startDevices();
    }, Qt::BlockingQueuedConnection);

    if (!ok) {
        // Encoder creation failed; don't leave a thread running for a
        // pipeline that will never produce anything. teardownThread()
        // leaves us in the never-started state, so a later stop() from
        // VoiceEngine is a no-op and a later start() can retry cleanly.
        teardownThread();
        return false;
    }

    finishStart();
    return true;
}

void AudioEngine::startAsync() {
    if (m_thread) {
        // Already running or already starting; a second verdict would be
        // a lie about a pipeline nobody asked to open again.
        if (m_running) QMetaObject::invokeMethod(this, [this]() { emit startFinished(true); },
                                                 Qt::QueuedConnection);
        return;
    }
    if (retiringInProgress()) {
        // A previous pipeline is still closing its devices. Start when it
        // has, rather than opening a second unit on top of it. stop()
        // cancels this by bumping m_deferredStart.
        const quint64 ticket = ++m_deferredStart;
        QPointer<AudioEngine> self(this);
        retireWaiters().push_back([self, ticket]() {
            if (self && self->m_deferredStart == ticket && !self->m_thread)
                self->startAsync();
        });
        return;
    }
    prepareThread();
    const quint64 generation = m_startGeneration;
    AudioWorker* worker = m_worker;
    // Queued, and this object is GUI-affine: the verdict lands on the GUI
    // thread. Matched by generation, because a stop() + startAsync() pair
    // can leave an earlier worker's verdict in the event queue.
    connect(worker, &AudioWorker::devicesStartFinished, this,
            [this, generation](bool ok) {
        if (generation != m_startGeneration || !m_thread) return;
        if (!ok) {
            // Retired, not joined: the failed worker closes whatever it
            // half-opened on its own thread. This used to be
            // teardownThread() — a blocking stop, a wait of up to
            // kThreadJoinTimeoutMs on the GUI thread and then
            // terminate() on a thread that might be inside a driver.
            retireThread();
            emit startFinished(false);
            return;
        }
        finishStart();
        emit startFinished(true);
    }, Qt::QueuedConnection);
    pushDeviceSnapshot(true, false, /*blocking=*/false);
    pushDeviceSnapshot(false, false, /*blocking=*/false);
    QMetaObject::invokeMethod(worker, [worker]() {
        emit worker->devicesStartFinished(worker->startDevices());
    }, Qt::QueuedConnection);
}

void AudioEngine::stop() {
    // Cancels a start that is waiting for an earlier teardown to finish.
    ++m_deferredStart;
    if (!m_thread) return;
    retireThread();
}

void AudioEngine::retireThread() {
    // Everything teardownThread() does, without waiting for any of it.
    // Leaving or switching channels used to block the GUI here while the
    // devices closed (AudioUnitUninitialize/Dispose on macOS) and the
    // thread joined, up to kThreadJoinTimeoutMs. Now the audio thread
    // closes its own devices and then quits; the QThread is reaped on the
    // GUI thread when it finishes; and the next start waits for that
    // (startAsync defers, start blocks) so two pipelines never overlap.
    if (!m_thread) return;
    m_running = false;
    ++m_startGeneration; // a verdict still in flight is no longer ours
    if (m_worker) m_worker->requestStop();
    if (g_lifecycleOwner == this) {
        bsfchat::ios_audio::setEventHandler(nullptr);
        g_lifecycleOwner = nullptr;
    }
    m_lifecycle.onStop();

    QThread* thread = m_thread;
    AudioWorker* worker = m_worker;
    retiringThreads().insert(thread);
    // A shutdown wedged in a driver must not block every future join
    // (startAsync defers until this set is empty). Past the deadline the
    // thread is abandoned — left to finish or not on its own — and
    // whoever was waiting goes ahead.
    QTimer::singleShot(kRetireTimeoutMs, thread, [thread]() {
        if (!retiringThreads().remove(thread)) return;
        qCritical("[voice] audio thread still closing its devices after "
                  "%d ms — abandoning it so the next call can start",
                  kRetireTimeoutMs);
        releaseRetireWaitersIfIdle();
    });
    // Context = the QThread object, which lives on the GUI thread, so this
    // runs there (queued) once the audio thread has exited.
    connect(thread, &QThread::finished, thread, [thread]() {
        const bool wasWaitedOn = retiringThreads().remove(thread);
        thread->deleteLater();
        if (wasWaitedOn) releaseRetireWaitersIfIdle();
    });
    // stopDevices() then quit, in ONE queued call on the audio thread:
    // posting quit() separately could end the loop before the stop ran.
    if (worker) {
        QMetaObject::invokeMethod(worker, [worker]() {
            worker->stopDevices();
            QThread::currentThread()->quit();
        }, Qt::QueuedConnection);
    } else {
        thread->quit();
    }
    m_worker = nullptr;
    m_thread = nullptr;
    // The retiring worker keeps its own reference to the old queue while
    // it drains; the next pipeline gets a clean one.
    m_queue = std::make_shared<AudioPacketQueue>();
    bsfchat::AudioDeviceStatus::instance().setInputInUse(QString());
    bsfchat::AudioDeviceStatus::instance().setOutputInUse(QString());
    publishAudioState();
}

void AudioEngine::teardownThread() {
    if (!m_thread) return;
    m_running = false;

    // FIRST, before anything that waits. This is a direct atomic store
    // rather than a queued call, so it takes effect even though the
    // audio thread is busy — and it is what stops every queued
    // route-change job on that thread from doing a CoreAudio rebuild
    // while the GUI thread is blocked behind them. Without it, leaving a
    // call froze the app for as long as the backlog took to drain, which
    // with a rebuild loop feeding it was indefinitely.
    if (m_worker) m_worker->requestStop();

    // Then stop new ones arriving, so a late notification cannot try to
    // reopen devices on a pipeline that is being destroyed.
    if (g_lifecycleOwner == this) {
        bsfchat::ios_audio::setEventHandler(nullptr);
        g_lifecycleOwner = nullptr;
    }
    m_lifecycle.onStop();

    if (m_worker) {
        // Close the devices, kill the pump timer and destroy the Opus
        // encoder and every jitter buffer — all on the thread that
        // created them. Doing this before quit() rather than in
        // ~AudioWorker is what guarantees no QAudioSink is ever
        // destroyed from the wrong thread.
        QMetaObject::invokeMethod(m_worker, [w = m_worker]() {
            w->stopDevices();
        }, Qt::BlockingQueuedConnection);
    }

    m_thread->quit();
    if (!m_thread->wait(kThreadJoinTimeoutMs)) {
        // Never terminate(): killing a thread inside a CoreAudio/WASAPI
        // call can leave the driver's locks held for the whole process.
        // Abandon it instead; it finishes (and frees itself) on its own,
        // or the process exits around it.
        qCritical("[voice] audio thread did not exit within %dms — "
                  "abandoning it", kThreadJoinTimeoutMs);
        QThread* wedged = m_thread;
        QObject::connect(wedged, &QThread::finished, wedged, &QObject::deleteLater);
        m_worker = nullptr;
        m_thread = nullptr;
    } else {
        // The worker deleted itself via the finished() -> deleteLater
        // connection, which QThread flushes before wait() returns.
        m_worker = nullptr;
        delete m_thread;
        m_thread = nullptr;
    }

    // Anything the network pushed while we were shutting down.
    if (m_queue) m_queue->clear();

    // The settings dialog's "In use:" captions now describe a pipeline
    // that no longer exists. Cleared from here rather than from
    // stopDevices(), whose queued report would arrive after the worker
    // is gone and be discarded.
    bsfchat::AudioDeviceStatus::instance().setInputInUse(QString());
    bsfchat::AudioDeviceStatus::instance().setOutputInUse(QString());
    publishAudioState();
}

// ---------------------------------------------------------------------
// Platform audio lifecycle
// ---------------------------------------------------------------------

void AudioEngine::platformAudioEventTrampoline(
    bsfchat::ios_audio::SessionEvent event)
{
    if (g_lifecycleOwner) g_lifecycleOwner->onPlatformAudioEvent(event);
}

void AudioEngine::onPlatformAudioEvent(bsfchat::ios_audio::SessionEvent event)
{
    applyLifecycleAction(m_lifecycle.onEvent(event));
    publishAudioState();
}

void AudioEngine::requestAudioResume()
{
    applyLifecycleAction(m_lifecycle.onUserResumeRequested());
    publishAudioState();
}

void AudioEngine::applyLifecycleAction(VoiceAudioAction action)
{
    AudioWorker* worker = m_worker;
    if (!worker) return;

    switch (action) {
    case VoiceAudioAction::None:
    case VoiceAudioAction::Open:
    case VoiceAudioAction::Close:
        // Open and Close are performed by start()/stop() themselves;
        // seeing one here would mean the state machine and the caller
        // had got out of step.
        return;

    case VoiceAudioAction::Suspend:
        // Blocking: the UI is about to claim the microphone is closed,
        // and it must be closed before that claim is on screen.
        QMetaObject::invokeMethod(worker, [worker]() {
            worker->suspendDevices();
        }, Qt::BlockingQueuedConnection);
        return;

    case VoiceAudioAction::Resume: {
        bool ok = false;
        QMetaObject::invokeMethod(worker, [worker, &ok]() {
            ok = worker->resumeDevices();
        }, Qt::BlockingQueuedConnection);
        if (!ok) m_lifecycle.onResumeFailed();
        return;
    }

    case VoiceAudioAction::Rebuild: {
        // A media-services reset invalidates every audio object in the
        // process, so partial recovery is not an option: the encoder,
        // the jitter buffers and the session all go, and are built
        // again. The peer connections survive — nothing about them is
        // CoreAudio — so this is still not a disconnect.
        qWarning("[voice] rebuilding the audio pipeline after a media "
                 "services reset");
        bool ok = false;
        QMetaObject::invokeMethod(worker, [worker, &ok]() {
            worker->stopDevices();
            ok = worker->startDevices();
        }, Qt::BlockingQueuedConnection);
        if (!ok) {
            m_lifecycle.onResumeFailed();
            return;
        }
        // The worker forgot the gain settings and per-peer volumes along
        // with everything else it tore down.
        applyGainSettings();
        const auto& peerGains = bsfchat::AudioGainSettings::instance().peerGains();
        for (auto it = peerGains.cbegin(); it != peerGains.cend(); ++it)
            m_queue->pushPeerGain(it.key(), it.value());
        return;
    }

    case VoiceAudioAction::ReevaluateRoute:
        // Queued, not blocking: nothing is waiting on the answer, and a
        // route change can arrive in a burst.
        QMetaObject::invokeMethod(worker, [worker]() {
            worker->reevaluateDevices();
        }, Qt::QueuedConnection);
        return;
    }
}

void AudioEngine::publishAudioState()
{
    // Deliberately NOT forcing the user's mute toggle on, which
    // docs/ios-voice.md §3 suggests. Overwriting a user's own setting
    // means having to guess later whether to put it back, and guessing
    // wrong leaves someone muted who does not know why. The requirement
    // behind the suggestion — that nobody believes they are being heard
    // when they are not — is met by closing the devices (so nothing is
    // transmitted), by the mic level falling to zero, and by this
    // banner saying so in words.
    bsfchat::AudioDeviceStatus::instance().setVoiceAudioState(
        !m_lifecycle.audioLive()
            && m_lifecycle.state() != bsfchat::voice::VoiceAudioState::Stopped,
        m_lifecycle.needsUserResume(),
        QString::fromLatin1(m_lifecycle.reason()));
}

void AudioEngine::setMuted(bool muted) {
    m_muted = muted;
    if (m_worker) m_worker->setMuted(muted);
}

void AudioEngine::setDeafened(bool deafened) {
    m_deafened = deafened;
    if (m_worker) m_worker->setDeafened(deafened);
}

void AudioEngine::receivePeerAudio(const QString& peerId,
                                   const QByteArray& opusFrame) {
    // Drop on the floor when there is no pipeline to consume it, rather
    // than filling the queue to its cap and back-pressuring nothing.
    if (!m_worker) return;
    m_queue->push(AudioPacketQueue::Kind::Audio, peerId, opusFrame);
}

void AudioEngine::removePeer(const QString& peerId) {
    if (!m_worker) return;
    m_queue->push(AudioPacketQueue::Kind::RemovePeer, peerId);
}
