#include "shortcutmanager.h"

#include <QAction>
#include <QCoreApplication>
#include <QDebug>
#include <QKeySequence>
#include <QSettings>

#ifdef NUMI_KDE_HAVE_GLOBAL_ACCEL
#include <KGlobalAccel>
#endif

namespace {

#ifdef NUMI_KDE_HAVE_GLOBAL_ACCEL
class KGlobalAccelBackend : public ShortcutBackend
{
public:
    explicit KGlobalAccelBackend(QObject *parent = nullptr)
        : ShortcutBackend(parent)
    {
        connect(KGlobalAccel::self(), &KGlobalAccel::globalShortcutChanged, this,
                [this](QAction *action, const QKeySequence &seq) { emit changedExternally(action, seq); });
    }

    QKeySequence registerAction(QAction *action, const QKeySequence &defaultShortcut,
                                const QKeySequence &initial) override
    {
        auto *accel = KGlobalAccel::self();
        // Autoloading: kglobalshortcutsrc wins over both values, so a shortcut
        // changed in System Settings survives every restart. `initial` only
        // seeds the very first registration.
        accel->setDefaultShortcut(action, {defaultShortcut}, KGlobalAccel::Autoloading);
        accel->setShortcut(action, {initial}, KGlobalAccel::Autoloading);
        return accel->shortcut(action).value(0);
    }

    bool assign(QAction *action, const QKeySequence &shortcut) override
    {
        // NoAutoloading = an explicit user change; kglobalaccel persists it.
        // The default shortcut is left alone (System Settings "Default" still
        // means Ctrl+Alt+1).
        return KGlobalAccel::self()->setShortcut(action, {shortcut}, KGlobalAccel::NoAutoloading);
    }

    bool isAvailable(const QKeySequence &shortcut) const override
    {
        return KGlobalAccel::isGlobalShortcutAvailable(shortcut, QCoreApplication::applicationName());
    }
};
#endif

} // namespace

ShortcutManager::ShortcutManager(QAction *action, QObject *parent)
    : QObject(parent)
    , m_action(action)
{
#ifdef NUMI_KDE_HAVE_GLOBAL_ACCEL
    m_backend = std::make_unique<KGlobalAccelBackend>();
#endif
    init();
}

ShortcutManager::ShortcutManager(QAction *action, std::unique_ptr<ShortcutBackend> backend, QObject *parent)
    : QObject(parent)
    , m_action(action)
    , m_backend(std::move(backend))
{
    init();
}

ShortcutManager::~ShortcutManager() = default;

void ShortcutManager::init()
{
    const QKeySequence defaultShortcut = QKeySequence::fromString(QLatin1String(kDefaultShortcut), QKeySequence::PortableText);
    // Versions up to 0.1.91 kept their own copy in QSettings and forced it on
    // every start. It is only a seed now, for a kglobalaccel without an entry.
    QSettings settings(QStringLiteral("numi-kde"), QStringLiteral("numi-kde"));
    QKeySequence initial = QKeySequence::fromString(
        settings.value(QStringLiteral("globalShortcut")).toString(), QKeySequence::PortableText);
    if (initial.isEmpty())
        initial = defaultShortcut;

    if (!m_action || !m_backend) {
        m_sequence = initial.toString(QKeySequence::PortableText);
        setStatus(QStringLiteral("Global shortcuts require KDE GlobalAccel"));
        return;
    }

    // The action text is what KGlobalAccel stores as the shortcut's friendly
    // name, so it has to be set before the shortcut is registered.
    m_action->setText(QStringLiteral("Show / Hide"));

    connect(m_backend.get(), &ShortcutBackend::changedExternally, this,
            [this](QAction *action, const QKeySequence &shortcut) {
                if (action == m_action)
                    setActive(shortcut);
            });

    const QKeySequence active = m_backend->registerAction(m_action, defaultShortcut, initial);
    if (active.isEmpty())
        qWarning() << "Global shortcut is not registered (kglobalaccel unavailable or shortcut cleared)";
    m_sequence = active.toString(QKeySequence::PortableText);
    m_action->setShortcut(active);
}

QString ShortcutManager::sequence() const
{
    return m_sequence;
}

QString ShortcutManager::status() const
{
    return m_status;
}

void ShortcutManager::setActive(const QKeySequence &shortcut)
{
    const QString text = shortcut.toString(QKeySequence::PortableText);
    if (m_action)
        m_action->setShortcut(shortcut);
    if (text == m_sequence)
        return;
    m_sequence = text;
    emit sequenceChanged();
}

void ShortcutManager::setSequence(const QString &sequence)
{
    const QKeySequence shortcut = QKeySequence::fromString(sequence, QKeySequence::PortableText);
    const QString normalized = shortcut.toString(QKeySequence::PortableText);
    if (normalized.isEmpty() || normalized == m_sequence)
        return;
    if (!m_action || !m_backend) {
        setStatus(QStringLiteral("Global shortcuts require KDE GlobalAccel"));
        return;
    }

    // KeySequenceItem already asked the user about conflicting global
    // shortcuts and stole the key if they agreed; a key that is still taken
    // means they declined. No second (QtWidgets) prompt here.
    if (!m_backend->isAvailable(shortcut)) {
        setStatus(QStringLiteral("Shortcut is already used"));
        return;
    }
    if (!m_backend->assign(m_action, shortcut)) {
        qWarning() << "Failed to register global shortcut" << normalized;
        setStatus(QStringLiteral("Shortcut is not available"));
        return;
    }

    QSettings settings(QStringLiteral("numi-kde"), QStringLiteral("numi-kde"));
    settings.setValue(QStringLiteral("globalShortcut"), normalized);
    setStatus(QStringLiteral("Shortcut saved"));
    setActive(shortcut);
}

void ShortcutManager::applyKeySequence(const QKeySequence &sequence)
{
    setSequence(sequence.toString(QKeySequence::PortableText));
}

void ShortcutManager::setStatus(const QString &status)
{
    if (m_status == status)
        return;
    m_status = status;
    emit statusChanged();
}
