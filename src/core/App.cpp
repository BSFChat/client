#include "core/App.h"
#include "core/NotificationManager.h"
#include "core/PushManager.h"
#include "net/ServerManager.h"

App::App(QObject* parent)
    : QObject(parent)
    , m_settings(new Settings(this))
    , m_serverManager(new ServerManager(m_settings, this))
    // NotificationManager must be constructed AFTER ServerManager — it
    // wires into every already-restored connection in its constructor.
    , m_notificationManager(new NotificationManager(m_serverManager, m_settings, this))
    // Mobile push (docs/push-notifications.md); inert where not built in.
    , m_pushManager(new PushManager(m_serverManager, m_settings, this))
{
    // Android: the persistent background connection runs when the user
    // chose it, or when push cannot work here.
    m_notificationManager->setBackgroundSyncPolicy(
        [pm = m_pushManager]() { return pm->backgroundSyncWanted(); });
    connect(m_pushManager, &PushManager::backgroundSyncWantedChanged,
            m_notificationManager, &NotificationManager::refreshBackgroundSync);
}

// Explicit, in reverse order of dependency. Left to QObject, the children
// would go in creation order: Settings first, then ServerManager, whose
// ServerConnections are destroyed while NotificationManager and PushManager
// are still alive and still connected to them. PushManager's
// QObject::destroyed handler drops the account, PushRegistrar::stateChanged
// runs refreshStatus(), and that read the already-freed Settings: a crash
// on every quit (macOS 26.3, 2026-12-15; tests/test_app_teardown.cpp).
//
// PushManager going first also means a shutdown never reaches its
// connection-destroyed handler at all, which is what is wanted: quitting
// leaves the server-side pusher registered.
App::~App()
{
    delete m_pushManager;
    delete m_notificationManager;
    delete m_serverManager;   // the ServerConnections die here
    delete m_settings;        // last: everything above holds a raw Settings*
}
