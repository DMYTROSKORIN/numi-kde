#include "windowmemory.h"

#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusReply>
#include <QCoreApplication>
#include <QSettings>
#include <QStandardPaths>

namespace {
const QLatin1String kGroup("WindowMemory");
const QLatin1String kScriptId("numi-kde-window-memory");
const QLatin1String kScriptVersionKey("KWinScript/loadedForVersion");
}

WindowMemory::WindowMemory(QObject *parent)
    : QObject(parent)
{
}

bool WindowMemory::registerOnSessionBus()
{
    return QDBusConnection::sessionBus().registerObject(
        QStringLiteral("/WindowMemory"), this, QDBusConnection::ExportAllSlots);
}

QString WindowMemory::keyFor(const QString &window)
{
    // Captions are stable ("Numi-KDE", "Numi-KDE Settings"); keep keys simple.
    QString key = window.trimmed().toLower();
    key.replace(QLatin1Char(' '), QLatin1Char('-'));
    key.remove(QLatin1Char('/'));
    return key.isEmpty() ? QStringLiteral("main") : key;
}

void WindowMemory::rememberGeometry(const QString &window, int x, int y, int width, int height)
{
    Q_UNUSED(width)
    Q_UNUSED(height)
    QSettings s(QStringLiteral("numi-kde"), QStringLiteral("numi-kde"));
    s.beginGroup(kGroup);
    s.setValue(keyFor(window), QStringLiteral("%1,%2").arg(x).arg(y));
    s.endGroup();
}

QString WindowMemory::savedGeometry(const QString &window) const
{
    QSettings s(QStringLiteral("numi-kde"), QStringLiteral("numi-kde"));
    s.beginGroup(kGroup);
    const QString value = s.value(keyFor(window)).toString();
    s.endGroup();
    return value;
}

void WindowMemory::ensureKWinScriptLoaded()
{
    QDBusInterface scripting(QStringLiteral("org.kde.KWin"),
                             QStringLiteral("/Scripting"),
                             QStringLiteral("org.kde.kwin.Scripting"));
    if (!scripting.isValid())
        return;
    const QDBusReply<bool> loaded = scripting.call(QStringLiteral("isScriptLoaded"), QString(kScriptId));
    if (loaded.isValid() && loaded.value()) {
        // KWin keeps the copy of the script it read when the session began. After a package
        // update that copy is the old one, so the first start of a new version loads it again.
        const QString version = QCoreApplication::applicationVersion();
        QSettings s(QStringLiteral("numi-kde"), QStringLiteral("numi-kde"));
        if (s.value(kScriptVersionKey).toString() == version)
            return;
        const QString file = QStandardPaths::locate(
            QStandardPaths::GenericDataLocation,
            QStringLiteral("kwin/scripts/%1/contents/code/main.js").arg(kScriptId));
        if (file.isEmpty())
            return;
        scripting.call(QStringLiteral("unloadScript"), QString(kScriptId));
        const QDBusReply<int> id = scripting.call(QStringLiteral("loadScript"), file, QString(kScriptId));
        if (!id.isValid() || id.value() < 0)
            return;
        scripting.call(QStringLiteral("start"));
        s.setValue(kScriptVersionKey, version);
        return;
    }
    {
        // A session that begins after this start reads the installed script by itself.
        QSettings s(QStringLiteral("numi-kde"), QStringLiteral("numi-kde"));
        s.setValue(kScriptVersionKey, QCoreApplication::applicationVersion());
    }

    // Enabled-by-default scripts are picked up when KWin re-reads its config.
    QDBusInterface kwin(QStringLiteral("org.kde.KWin"),
                        QStringLiteral("/KWin"),
                        QStringLiteral("org.kde.KWin"));
    if (kwin.isValid())
        kwin.call(QStringLiteral("reconfigure"));
}
