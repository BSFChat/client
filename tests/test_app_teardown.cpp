// Closing the app crashed on every quit (macOS 26.3, 2026-12-15):
// EXC_BAD_ACCESS in Settings::notificationsEnabled(), reached from
// ~ServerConnection through PushManager's QObject::destroyed handler,
// PushRegistrar::stateChanged and PushManager::refreshStatus().
//
// App parents Settings, ServerManager, NotificationManager and PushManager
// to itself in that order, and QObject deletes children in creation order,
// so Settings was freed first while the other three (and every
// ServerConnection) still held a raw pointer to it. App::~App now deletes
// them in reverse.
//
// This builds the real App around one restored sign-in, which is what puts
// an account key into PushManager, and destroys it. Two ways to fail:
//   * the order check below, in any build;
//   * the use-after-free itself, under the asan+ubsan CI job.
//
// No network (the server address is a refused localhost port), no OS
// keychain (MemorySecretStore), no real profile (a scratch one).

#include "core/App.h"
#include "core/AppProfile.h"
#include "core/NotificationManager.h"
#include "core/PushManager.h"
#include "core/SecretStore.h"
#include "core/Settings.h"
#include "net/PushRegistrar.h"
#include "net/ServerConnection.h"
#include "net/ServerManager.h"

#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest>

namespace {
const QString kServerUrl = QStringLiteral("http://127.0.0.1:9");
const QString kUserId = QStringLiteral("@teardown:example.org");
} // namespace

class TestAppTeardown : public QObject
{
    Q_OBJECT

    QTemporaryDir m_scratch;
    MemorySecretStore m_secrets;

private slots:
    void initTestCase()
    {
        QVERIFY(m_scratch.isValid());
        // Settings, LocalCache and the secret store, all away from whoever
        // runs this. setPath covers the file-backed QSettings platforms; the
        // profile keeps the others (CFPreferences, registry) off the real
        // "BSFChat" domain, and cleanupTestCase() empties it again.
        QStandardPaths::setTestModeEnabled(true);
        bsfchat::setActiveProfile(QStringLiteral("test-app-teardown"));
        QCoreApplication::setOrganizationName(bsfchat::organizationName());
        QCoreApplication::setApplicationName(bsfchat::applicationName());
        QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, m_scratch.path());
        SecretStore::setInstanceForTesting(&m_secrets);
        scratchSettings().clear();
    }

    void cleanupTestCase()
    {
        scratchSettings().clear();
        SecretStore::setInstanceForTesting(nullptr);
    }

    void quittingDestroysSettingsLast()
    {
        {
            Settings seed;
            Settings::ServerEntry entry;
            entry.url = kServerUrl;
            entry.userId = kUserId;
            entry.accessToken = QStringLiteral("not-a-real-token");
            entry.deviceId = QStringLiteral("TEARDOWN");
            entry.displayName = QStringLiteral("Teardown");
            seed.addServer(entry);
        }

        auto* app = new App;

        // The premises. Without a restored, signed-in connection that
        // PushManager has registered by key, nothing below exercises the
        // path that crashed.
        QCOMPARE(app->serverManager()->connectionCount(), 1);
        ServerConnection* conn = app->serverManager()->connectionAt(0);
        QVERIFY(conn);
        QVERIFY(conn->isConnected());
        const QString account = kUserId + QLatin1Char('|') + kServerUrl;
        QVERIFY2(app->pushManager()->registrar()->hasAccount(account),
                 "PushManager did not register the restored account");

        // Anything that is destroyed, or that PushManager reacts to, once
        // Settings is gone.
        bool settingsGone = false;
        QStringList afterSettings;
        connect(app->settings(), &QObject::destroyed, this, [&]() { settingsGone = true; });
        const auto note = [&](QObject* object, const QString& what) {
            connect(object, &QObject::destroyed, this, [&, what]() {
                if (settingsGone) afterSettings << what + QStringLiteral(" destroyed");
            });
        };
        note(conn, QStringLiteral("ServerConnection"));
        note(app->serverManager(), QStringLiteral("ServerManager"));
        note(app->notificationManager(), QStringLiteral("NotificationManager"));
        note(app->pushManager(), QStringLiteral("PushManager"));
        // PushManager::refreshStatus() is connected to this and reads
        // Settings; it runs before this lambda does.
        connect(app->pushManager()->registrar(), &PushRegistrar::stateChanged, this, [&]() {
            if (settingsGone) afterSettings << QStringLiteral("PushRegistrar::stateChanged");
        });

        delete app;

        QVERIFY(settingsGone);
        QVERIFY2(afterSettings.isEmpty(),
                 qPrintable(QStringLiteral("still alive after Settings was freed: ")
                            + afterSettings.join(QStringLiteral(", "))));
    }

private:
    static QSettings scratchSettings()
    {
        return QSettings(bsfchat::organizationName(), bsfchat::applicationName());
    }
};

QTEST_MAIN(TestAppTeardown)
#include "test_app_teardown.moc"
