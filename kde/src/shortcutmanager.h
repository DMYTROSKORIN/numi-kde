#pragma once

#include <QKeySequence>
#include <QObject>
#include <QString>

#include <memory>

class QAction;

// Storage of the global shortcut. KGlobalAccel (kglobalshortcutsrc) is the
// source of truth: the user may change the shortcut in System Settings and the
// app must never overwrite that choice on start-up (KDE HIG). The interface
// exists so the policy in ShortcutManager can be tested without kglobalaccel.
class ShortcutBackend : public QObject
{
    Q_OBJECT

public:
    using QObject::QObject;

    // Registers the action with its default. The active shortcut is the one the
    // user stored earlier, if any; `initial` is used only when nothing is stored
    // yet. Returns the active shortcut (empty when registration failed).
    virtual QKeySequence registerAction(QAction *action, const QKeySequence &defaultShortcut,
                                        const QKeySequence &initial) = 0;
    // The user picked a new shortcut in our settings: make it active and persist it.
    virtual bool assign(QAction *action, const QKeySequence &shortcut) = 0;
    // False when another component owns the key combination.
    virtual bool isAvailable(const QKeySequence &shortcut) const = 0;

signals:
    // The shortcut changed elsewhere (System Settings → Shortcuts).
    void changedExternally(QAction *action, const QKeySequence &shortcut);
};

class ShortcutManager : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString sequence READ sequence WRITE setSequence NOTIFY sequenceChanged)
    Q_PROPERTY(QString status READ status NOTIFY statusChanged)

public:
    static constexpr const char *kDefaultShortcut = "Ctrl+Alt+1";

    // Uses KGlobalAccel when available.
    explicit ShortcutManager(QAction *action, QObject *parent = nullptr);
    // Tests: inject a backend (ownership is taken).
    ShortcutManager(QAction *action, std::unique_ptr<ShortcutBackend> backend, QObject *parent = nullptr);
    ~ShortcutManager() override;

    QString sequence() const;
    void setSequence(const QString &sequence);
    QString status() const;
    Q_INVOKABLE void applyKeySequence(const QKeySequence &sequence);

signals:
    void sequenceChanged();
    void statusChanged();

private:
    void init();
    void setStatus(const QString &status);
    void setActive(const QKeySequence &shortcut);

    QAction *m_action = nullptr;
    std::unique_ptr<ShortcutBackend> m_backend;
    QString m_sequence;
    QString m_status;
};
