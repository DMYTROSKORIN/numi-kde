#pragma once

#include <QObject>

class QSocketNotifier;

// Turns SIGTERM / SIGINT / SIGHUP into a Qt signal delivered on the main
// thread (self-pipe), so `kill`, `systemctl --user stop` and a session ending
// by signal go through QCoreApplication::quit() → aboutToQuit and the open
// document is saved instead of lost.
class UnixSignalWatcher : public QObject
{
    Q_OBJECT
public:
    explicit UnixSignalWatcher(QObject *parent = nullptr);
    ~UnixSignalWatcher() override;

    bool isActive() const { return m_notifier != nullptr; }

signals:
    void terminationRequested(int signal);

private:
    void readSignal();
    QSocketNotifier *m_notifier = nullptr;
};
