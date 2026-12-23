#include "documentmodel.h"
#include "engineclient.h"
#include "kwinrulemanager.h"

#include <KWindowSystem>
#include <KX11Extras>
#include <netwm.h>
#include <QClipboard>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QTextStream>
#include <QWindow>
#include <QDateTime>
#include <QSettings>
#include <QStandardPaths>
#include <QHash>
#include <QSaveFile>
#include <QLocale>

#ifndef NUMI_KDE_APP_ID
#define NUMI_KDE_APP_ID "online.skorin.numi-kde"
#endif

namespace {
// Descriptions identify our KWin rules inside kwinrulesrc.
const QLatin1String kMainRuleDescription("Numi-KDE main window (managed by numi-kde)");
const QLatin1String kSettingsRuleDescription("Numi-KDE settings window (managed by numi-kde)");
// Written by numi-kde <= 0.1.80 in KWin 5 format; cleaned up on first start.
const QLatin1String kLegacyRuleDescription("Numi-KDE keep above (managed)");
const QLatin1String kMainWindowTitle("Numi-KDE");
const QLatin1String kSettingsWindowTitle("Numi-KDE Settings");
// Delay between a keypress and the evaluation it triggers; keypresses inside
// the delay join that evaluation. It grows with the time the last evaluation
// took (a slow document is not recomputed on every keypress while the user is
// still typing), within these bounds.
constexpr int kMinDebounceMs = 50;
constexpr int kMaxDebounceMs = 300;
}

DocumentModel::DocumentModel(QObject *parent)
    : QAbstractListModel(parent)
{
    // libqalculate lives in a separate process (numi-kde-engine); EngineClient
    // restarts it when it crashes or stalls, so a bad expression can never
    // take the application down.
    m_engine = new EngineClient(this);
    connect(m_engine, &EngineClient::evaluated, this, &DocumentModel::onEvaluated);
    connect(m_engine, &EngineClient::ratesUpdated, this, [this]() {
        if (!m_source.trimmed().isEmpty() && m_source.trimmed() != QStringLiteral("/help"))
            evaluate();
    });
    connect(m_engine, &EngineClient::networkStatusChanged, this, &DocumentModel::networkStatusChanged);
    connect(m_engine, &EngineClient::engineRestarted, this, [this]() {
        emit engineRestartsChanged();
        // Whatever was on screen came from the old engine; recompute it.
        if (!m_source.trimmed().isEmpty() && m_source.trimmed() != QStringLiteral("/help"))
            evaluate();
    });
    // Before QSettings below: the History store migrates the old `history=`
    // key out of numi-kde.conf on first start.
    m_history = new HistoryModel(this);
    connect(m_history, &HistoryModel::entriesRemoved, this, [this](const QStringList &ids) {
        // The open document was deleted from History: it stays on screen but
        // is not written back unless it is edited again.
        if (!m_currentId.isEmpty() && ids.contains(m_currentId)) {
            m_dirty = false;
            m_autosaveTimer->stop();
            setCurrentId(QString());
        }
    });
    connect(m_history, &HistoryModel::entriesRestored, this, [this](const QStringList &ids) {
        if (!m_currentId.isEmpty()) return;
        for (const QString &id : ids)
            if (m_history->textOf(id) == m_source) { setCurrentId(id); break; }
    });

    QSettings settings("numi-kde", "numi-kde");
    m_decimalPlaces = qBound(0, settings.value("decimalPlaces", 3).toInt(), 10);
    m_defaultCurrency = settings.value("defaultCurrency", "USD").toString().toUpper();

    m_debounceTimer = new QTimer(this);
    m_debounceTimer->setObjectName(QStringLiteral("evaluationDebounce"));
    m_debounceTimer->setSingleShot(true);
    m_debounceTimer->setInterval(kMinDebounceMs); // adapted to the last evaluation, see onEvaluated()
    connect(m_debounceTimer, &QTimer::timeout, this, &DocumentModel::evaluate);

    // Autosave: the open document is written into History 1.5 s after the
    // last edit, so a crash or a kill loses at most that much typing.
    m_autosaveTimer = new QTimer(this);
    m_autosaveTimer->setSingleShot(true);
    m_autosaveTimer->setInterval(1500);
    connect(m_autosaveTimer, &QTimer::timeout, this, &DocumentModel::autosave);

    m_engine->configure(m_decimalPlaces, m_defaultCurrency);
    m_engine->start();
}

DocumentModel::~DocumentModel() = default;

QString DocumentModel::source() const
{
    return m_source;
}

void DocumentModel::setSource(const QString &source)
{
    // /help: show empty results; inline help text is rendered in QML.
    if (source.trimmed() == "/help") {
        if (m_source == source) return;
        m_source = source;
        m_dirty = true;
        m_autosaveTimer->start();
        m_debounceTimer->stop();
        ++m_evalGeneration;   // anything still in flight is obsolete
        emit sourceChanged();
        beginResetModel();
        m_lines.clear();
        LineResult line;
        line.ok = true;
        line.highlightedHtml = QStringLiteral("<span style=\"color:#6fc4e8\">/help</span>");
        m_lines.append(line);
        m_errorCount = 0;
        m_resultCount = 0; // Don't count /help as a result
        m_total = 0.0;
        m_hasTotal = false;
        m_totalUnit.clear();
        endResetModel();
        emit linesChanged();
        return;
    }

    if (m_source == source) return;
    m_source = source;
    m_dirty = true;
    m_autosaveTimer->start();
    emit sourceChanged();
    // Not restarted by every keypress: with a long interval, continuous typing
    // would otherwise postpone the evaluation until the user pauses.
    if (!m_debounceTimer->isActive())
        m_debounceTimer->start();
}

int DocumentModel::errorCount() const { return m_errorCount; }
int DocumentModel::resultCount() const { return m_resultCount; }
bool DocumentModel::hasTotal() const { return m_hasTotal; }
int DocumentModel::decimalPlaces() const { return m_decimalPlaces; }
double DocumentModel::total() const { return m_total; }
QString DocumentModel::totalUnit() const { return m_totalUnit; }

void DocumentModel::setDecimalPlaces(int places)
{
    places = qBound(0, places, 10);
    if (m_decimalPlaces == places) return;
    m_decimalPlaces = places;
    QSettings settings("numi-kde", "numi-kde");
    settings.setValue("decimalPlaces", m_decimalPlaces);
    emit decimalPlacesChanged();
    evaluate();
}

QString DocumentModel::defaultCurrency() const { return m_defaultCurrency; }

void DocumentModel::setDefaultCurrency(const QString &currency)
{
    const QString upper = currency.trimmed().toUpper();
    if (m_defaultCurrency == upper) return;
    m_defaultCurrency = upper.isEmpty() ? QStringLiteral("USD") : upper;
    QSettings settings("numi-kde", "numi-kde");
    settings.setValue("defaultCurrency", m_defaultCurrency);
    emit defaultCurrencyChanged();
    evaluate();
}

QString DocumentModel::autostartPath()
{
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::ConfigLocation);
    return dir + QStringLiteral("/autostart/" NUMI_KDE_APP_ID ".desktop");
}

QString DocumentModel::legacyAutostartPath()
{
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::ConfigLocation);
    return dir + QStringLiteral("/autostart/numi-kde.desktop");
}

bool DocumentModel::autostart() const
{
    return QFile::exists(autostartPath()) || QFile::exists(legacyAutostartPath());
}

int DocumentModel::networkStatus() const
{
    return m_engine->networkStatus();
}

int DocumentModel::engineRestarts() const
{
    return m_engine->restartCount();
}

bool DocumentModel::isWayland() const
{
    return KWindowSystem::isPlatformWayland();
}

QString DocumentModel::version() const
{
#ifdef NUMI_KDE_VERSION
    return QStringLiteral(NUMI_KDE_VERSION);
#else
    return QStringLiteral("unknown");
#endif
}

void DocumentModel::setAutostart(bool enable)
{
    const QString path = autostartPath();
    if (enable) {
        QDir().mkpath(QFileInfo(path).absolutePath());
        QSaveFile file(path);
        if (file.open(QIODevice::WriteOnly | QIODevice::Text)) {
            QTextStream out(&file);
            out << "[Desktop Entry]\n";
            out << "Type=Application\n";
            out << "Name=Numi-KDE\n";
            out << "Comment=Document calculator, starts hidden in the system tray\n";
            out << "Exec=numi-kde --hidden\n";
            out << "Icon=" NUMI_KDE_APP_ID "\n";
            out << "Terminal=false\n";
            out << "X-KDE-autostart-phase=2\n";
            out.flush();
            file.commit();
        }
    } else {
        QFile::remove(path);
    }
    QFile::remove(legacyAutostartPath());
    emit autostartChanged();
}

void DocumentModel::migrateLegacyState()
{
    // <= 0.1.80: autostart entry under the old name with an absolute Exec path.
    if (QFile::exists(legacyAutostartPath()) && !QFile::exists(autostartPath()))
        setAutostart(true);

    // <= 0.1.80: hand-written KWin rule in KWin 5 format that KWin 6 ignores.
    KWinRuleManager rules;
    if (rules.cleanupLegacy({QString(kLegacyRuleDescription)}))
        KWinRuleManager::reloadKWin();
}

int DocumentModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : m_lines.size();
}

QVariant DocumentModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_lines.size())
        return {};

    const LineResult &line = m_lines.at(index.row());
    switch (role) {
    case LineRole:            return index.row() + 1;
    case ResultRole:          return line.result;
    case OkRole:              return line.ok;
    case DiagnosticRole:      return line.ok ? QString() : (line.error.isEmpty() ? QStringLiteral("Error") : line.error);
    case HighlightedHtmlRole: return line.highlightedHtml;
    default:                  return {};
    }
}

QHash<int, QByteArray> DocumentModel::roleNames() const
{
    return {
        {LineRole, "line"},
        {ResultRole, "result"},
        {OkRole, "ok"},
        {DiagnosticRole, "diagnostic"},
        {HighlightedHtmlRole, "highlightedHtml"},
    };
}

void DocumentModel::copyResult(int row)
{
    if (row < 0 || row >= m_lines.size()) return;
    copyText(m_lines.at(row).result);
}

void DocumentModel::copyText(const QString &text)
{
    if (!text.isEmpty())
        QGuiApplication::clipboard()->setText(text);
}

void DocumentModel::saveSession()
{
    autosave();
}

void DocumentModel::autosave()
{
    m_autosaveTimer->stop();
    if (!m_dirty) return;
    m_dirty = false;

    const QString trimmed = m_source.trimmed();
    if (trimmed.isEmpty() || trimmed == QStringLiteral("/help")) {
        // The document was emptied: its last content stays in History and the
        // next text starts a new document instead of overwriting it.
        setCurrentId(QString());
        return;
    }
    const QString summary = (m_evaluatedSource == m_source) ? summaryText() : QString();
    setCurrentId(m_history->upsert(m_currentId, m_source, summary));
}

void DocumentModel::newDocument()
{
    autosave();
    setSource(QString());
    m_dirty = false;
    m_autosaveTimer->stop();
    setCurrentId(QString());
}

bool DocumentModel::openDocument(const QString &id)
{
    const QString text = m_history->textOf(id);
    if (text.isEmpty()) return false;

    // Never replace the open document before it is saved.
    autosave();
    if (id == m_currentId && m_source == text)
        return true;

    const QString previous = m_currentId;
    setCurrentId(id);
    setSource(text);
    m_dirty = false;          // opening is not an edit: the entry keeps its place
    m_autosaveTimer->stop();
    emit documentOpened(id, previous);
    return true;
}

int DocumentModel::clearHistory()
{
    autosave();
    return m_history->clearUnpinned();
}

void DocumentModel::setCurrentId(const QString &id)
{
    if (m_currentId == id) return;
    m_currentId = id;
    m_history->setCurrentId(id);
    emit currentDocumentChanged();
}

QString DocumentModel::summaryText() const
{
    if (m_hasTotal)
        return tr("Total: %1").arg(QLocale().toString(m_total, 'f', m_decimalPlaces));
    if (m_resultCount > 0)
        return m_resultCount == 1 ? tr("1 result") : tr("%1 results").arg(m_resultCount);
    return QStringLiteral("");
}

QString DocumentModel::completeWord(const QString &prefix)
{
    return m_engine->completion(prefix);
}

QStringList DocumentModel::getCompletions(const QString &lineContext)
{
    return m_engine->completions(lineContext);
}

QString DocumentModel::highlightExample(const QString &line) const
{
    return m_engine->highlight(line);
}

void DocumentModel::setKeepAbove(bool above)
{
    m_keepAbove = above;
    // KWin rules are the Wayland mechanism only; on X11 (and offscreen) the
    // window state below is enough and kwinrulesrc must stay untouched.
    if (KWindowSystem::isPlatformWayland() && applyKWinRules(above))
        KWinRuleManager::reloadKWin();

    for (QWindow *win : qApp->allWindows()) {
        if (!win->isVisible()) continue;
        if (KWindowSystem::isPlatformX11()) {
            if (above) {
                KX11Extras::setState(win->winId(), NET::KeepAbove | NET::SkipTaskbar | NET::SkipPager);
            } else {
                // Keep-above off, but always stay out of the taskbar and pager.
                KX11Extras::clearState(win->winId(), NET::KeepAbove);
                KX11Extras::setState(win->winId(), NET::SkipTaskbar | NET::SkipPager);
            }
        }
    }
}

void DocumentModel::prepareShow()
{
    // Called from main.cpp BEFORE win->show(). On Wayland, KWin applies window
    // rules at surface map time, so the rules must exist before the window is
    // mapped. applyKWinRules() is a no-op when nothing changed, so this never
    // disturbs the position KWin has remembered for us.
    if (!KWindowSystem::isPlatformWayland())
        return;
    if (applyKWinRules(m_keepAbove))
        KWinRuleManager::reloadKWin();
}

// Ensures both of our KWin rules exist with the wanted keep-above state.
// Returns true when kwinrulesrc was modified (caller reloads KWin).
bool DocumentModel::applyKWinRules(bool keepAbove)
{
    KWinRuleManager rules;
    bool changed = false;

    KWinRuleManager::RuleSpec main;
    main.description = kMainRuleDescription;
    main.wmClass = QStringLiteral(NUMI_KDE_APP_ID);
    main.title = kMainWindowTitle;
    main.keepAbove = keepAbove;
    main.skipTaskbar = true;
    main.rememberPosition = false; // KWin never persists this for Wayland windows; the KWin script does it
    changed |= rules.ensureRule(main);

    KWinRuleManager::RuleSpec settings;
    settings.description = kSettingsRuleDescription;
    settings.wmClass = QStringLiteral(NUMI_KDE_APP_ID);
    settings.title = kSettingsWindowTitle;
    settings.keepAbove = keepAbove;
    settings.skipTaskbar = true;
    settings.rememberPosition = false;
    changed |= rules.ensureRule(settings);

    return changed;
}

void DocumentModel::evaluate()
{
    m_engine->configure(m_decimalPlaces, m_defaultCurrency);
    m_inflightSource = m_source;
    m_engine->evaluate(++m_evalGeneration, m_source);
    m_evalTimer.start();
}

void DocumentModel::onEvaluated(quint64 generation, const QList<LineResult> &qalcResults)
{
    if (generation != m_evalGeneration) return;   // superseded while in flight
    if (m_evalTimer.isValid())
        m_debounceTimer->setInterval(int(qBound(qint64(kMinDebounceMs), m_evalTimer.elapsed(), qint64(kMaxDebounceMs))));

    applyLines(qalcResults);
    m_errorCount = 0;
    m_resultCount = 0;
    m_total = 0.0;
    m_hasTotal = false;
    m_totalUnit.clear();
    QHash<QString, QPair<int, double>> typedTotals;   // currency / unit code → (rows, sum)
    int plainRows = 0;
    double plainSum = 0.0;

    for (const LineResult &res : std::as_const(m_lines)) {
        if (!res.ok) {
            m_errorCount++;
        } else if (!res.result.isEmpty()) {
            m_resultCount++;
            if (res.hasNumericValue && !res.totalKey.isEmpty()) {
                if (res.totalKey == kPlainTotalKey) {
                    plainRows++;
                    plainSum += res.numericValue;
                } else {
                    auto entry = typedTotals.value(res.totalKey, qMakePair(0, 0.0));
                    entry.first += 1;
                    entry.second += res.numericValue;
                    typedTotals.insert(res.totalKey, entry);
                }
            }
        }
    }

    // The footer sums every numeric row, from the first one on. Plain numbers
    // join a single currency/unit group ("100 EUR" + "50" → 150); rows of two
    // different currencies or units are not comparable, so no total is shown.
    if (typedTotals.size() <= 1) {
        int rows = plainRows;
        double sum = plainSum;
        if (!typedTotals.isEmpty()) {
            const auto entry = typedTotals.cbegin().value();
            rows += entry.first;
            sum += entry.second;
            m_totalUnit = typedTotals.cbegin().key();
        }
        if (rows >= 1) {
            m_total = sum;
            m_hasTotal = true;
        }
    }

    emit linesChanged();

    m_evaluatedSource = m_inflightSource;
    if (!m_currentId.isEmpty())
        m_history->setSummary(m_currentId, m_evaluatedSource, summaryText());
}

// Replaces the rows with a fresh evaluation, telling the views only what changed.
// A model reset made both ListViews (highlight overlay, results column) and the
// width-measuring Repeater destroy and recreate every delegate on every keypress;
// typing usually changes one or two rows, so changed rows get dataChanged and a
// grown or shrunk document inserts or removes rows at the end.
void DocumentModel::applyLines(const QList<LineResult> &lines)
{
    const int oldCount = m_lines.size();
    const int newCount = lines.size();
    const int common = qMin(oldCount, newCount);

    QList<int> changed;
    for (int i = 0; i < common; ++i) {
        const LineResult &a = m_lines.at(i);
        const LineResult &b = lines.at(i);
        if (a.ok != b.ok || a.result != b.result || a.error != b.error
                || a.highlightedHtml != b.highlightedHtml)
            changed.append(i);
    }

    if (newCount > oldCount)
        beginInsertRows({}, oldCount, newCount - 1);
    else if (newCount < oldCount)
        beginRemoveRows({}, newCount, oldCount - 1);
    m_lines = lines;
    if (newCount > oldCount)
        endInsertRows();
    else if (newCount < oldCount)
        endRemoveRows();

    // Contiguous runs become one signal each.
    for (int i = 0; i < changed.size();) {
        int j = i;
        while (j + 1 < changed.size() && changed.at(j + 1) == changed.at(j) + 1)
            ++j;
        emit dataChanged(index(changed.at(i)), index(changed.at(j)),
                         {ResultRole, OkRole, DiagnosticRole, HighlightedHtmlRole});
        i = j + 1;
    }
}
