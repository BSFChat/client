#pragma once

#include <QObject>
#include "core/Settings.h"

class ServerManager;
class NotificationManager;
class PushManager;

class App : public QObject {
    Q_OBJECT

public:
    explicit App(QObject* parent = nullptr);
    ~App() override;

    ServerManager* serverManager() const { return m_serverManager; }
    Settings* settings() const { return m_settings; }
    NotificationManager* notificationManager() const { return m_notificationManager; }
    PushManager* pushManager() const { return m_pushManager; }

private:
    // Created in this order, destroyed by ~App in the reverse of it: each
    // one holds raw pointers to those above. Add a new member to ~App too.
    Settings* m_settings;
    ServerManager* m_serverManager;
    NotificationManager* m_notificationManager;
    PushManager* m_pushManager;
};
