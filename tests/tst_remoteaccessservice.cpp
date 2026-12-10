#include <QTest>
#include <QSignalSpy>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include "services/remoteaccessservice.h"

class TestRemoteAccessService : public QObject
{
    Q_OBJECT

private slots:
    void testReconnectWhilePendingSettlesCleanly()
    {
        // A stand-in gio that fails like a refused connection a moment
        // later. The real one is not what this tests, and under a test's
        // private session bus its sftp backend can wait two minutes for a
        // GNOME keyring that never starts (it did on a NixOS desktop).
        QTemporaryDir bin;
        QVERIFY(bin.isValid());
        QFile fake(bin.path() + "/gio");
        QVERIFY(fake.open(QIODevice::WriteOnly));
        fake.write("#!/bin/sh\nsleep 1\necho \"gio: $2: Connection refused\" >&2\nexit 2\n");
        fake.close();
        QVERIFY(fake.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const QByteArray oldPath = qgetenv("PATH");
        qputenv("PATH", QFile::encodeName(bin.path()) + ':' + oldPath);
        const auto restorePath = qScopeGuard([&] { qputenv("PATH", oldPath); });
        QCOMPARE(QStandardPaths::findExecutable("gio"), bin.path() + "/gio");

        RemoteAccessService service;
        QSignalSpy finished(&service, &RemoteAccessService::connectionFinished);

        // The second connect comes while the first gio is still running.
        service.connectToLocation("sftp://127.0.0.1:1/first");
        QVERIFY(service.busy());
        service.connectToLocation("sftp://127.0.0.1:1/second");

        QTRY_VERIFY_WITH_TIMEOUT(!service.busy(), 15000);
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(1).toString(), QString("sftp://127.0.0.1:1/second"));
        QCOMPARE(finished.at(0).at(0).toBool(), false);
        QVERIFY2(finished.at(0).at(2).toString().contains("Connection refused"),
                 qPrintable(finished.at(0).at(2).toString()));
    }
};

QTEST_GUILESS_MAIN(TestRemoteAccessService)
#include "tst_remoteaccessservice.moc"
