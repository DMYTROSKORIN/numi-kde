#include "historymodel.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>
#include <QUuid>
#include <algorithm>

namespace {
const QLatin1String kLegacySettingsKey("history");
constexpr int kFormatVersion = 1;
constexpr int kPreviewLines = 8;
constexpr int kPreviewLineChars = 60;

bool isBlankDocument(const QString &text)
{
    const QString t = text.trimmed();
    return t.isEmpty() || t == QStringLiteral("/help");
}

QJsonObject toJson(const HistoryModel::Entry &e)
{
    return {
        {QStringLiteral("id"), e.id},
        {QStringLiteral("text"), e.text},
        {QStringLiteral("summary"), e.summary},
        {QStringLiteral("created"), e.created},
        {QStringLiteral("modified"), e.modified},
        {QStringLiteral("pinned"), e.pinned},
    };
}

bool fromJson(const QJsonValue &value, HistoryModel::Entry *out)
{
    const QJsonObject o = value.toObject();
    HistoryModel::Entry e;
    e.id = o.value(QStringLiteral("id")).toString();
    e.text = o.value(QStringLiteral("text")).toString();
    e.summary = o.value(QStringLiteral("summary")).toString();
    e.created = o.value(QStringLiteral("created")).toInteger();
    e.modified = o.value(QStringLiteral("modified")).toInteger();
    e.pinned = o.value(QStringLiteral("pinned")).toBool();
    if (e.id.isEmpty() || isBlankDocument(e.text))
        return false;
    if (e.created <= 0) e.created = e.modified;
    *out = e;
    return true;
}

QList<HistoryModel::Entry> readFile(const QString &path, bool *ok)
{
    QList<HistoryModel::Entry> result;
    *ok = false;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return result;
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    if (!doc.isObject())
        return result;
    for (const QJsonValue &v : doc.object().value(QStringLiteral("documents")).toArray()) {
        HistoryModel::Entry e;
        if (fromJson(v, &e))
            result.append(e);
    }
    *ok = true;
    return result;
}

void sortNewestFirst(QList<HistoryModel::Entry> &entries)
{
    std::stable_sort(entries.begin(), entries.end(),
                     [](const HistoryModel::Entry &a, const HistoryModel::Entry &b) {
                         return a.modified > b.modified;
                     });
}

QString limitText(const QString &text)
{
    if (text.size() <= HistoryModel::kMaxTextBytes)
        return text;
    // Very large documents are cut at a line boundary; a calculator document
    // of more than a million characters is not something people type.
    const int cut = text.lastIndexOf(QLatin1Char('\n'), HistoryModel::kMaxTextBytes);
    return text.left(cut > 0 ? cut : HistoryModel::kMaxTextBytes);
}
}

QString HistoryModel::defaultStoragePath()
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
           + QStringLiteral("/numi-kde/history.json");
}

HistoryModel::HistoryModel(QObject *parent)
    : HistoryModel(defaultStoragePath(), parent)
{
}

HistoryModel::HistoryModel(const QString &storagePath, QObject *parent)
    : QAbstractListModel(parent)
    , m_path(storagePath)
{
    load();
    rebuild();
}

// ── Storage ─────────────────────────────────────────────────────────────────

void HistoryModel::load()
{
    if (QFileInfo::exists(m_path)) {
        bool ok = false;
        m_entries = readFile(m_path, &ok);
        sortNewestFirst(m_entries);
        m_lastWrite = QFileInfo(m_path).lastModified();
        return;
    }
    if (migrateFromSettings())
        save();
}

// numi-kde <= 0.1.91 kept snapshots as a QVariantList under [General] history=
// in numi-kde.conf. Converted once: newest first, duplicates folded together.
bool HistoryModel::migrateFromSettings()
{
    QSettings settings(QStringLiteral("numi-kde"), QStringLiteral("numi-kde"));
    if (!settings.contains(kLegacySettingsKey))
        return false;
    const QVariantList legacy = settings.value(kLegacySettingsKey).value<QVariantList>();

    const QDateTime now = QDateTime::currentDateTime();
    qint64 previous = now.toMSecsSinceEpoch() + 1;
    QSet<QString> seen;
    for (const QVariant &v : legacy) {
        const QVariantMap map = v.toMap();
        const QString text = map.value(QStringLiteral("text")).toString();
        if (isBlankDocument(text) || seen.contains(text.trimmed()))
            continue;
        seen.insert(text.trimmed());

        // Old timestamps were "MMM d, hh:mm" in the C locale, without a year.
        const QString stamp = map.value(QStringLiteral("timestamp")).toString();
        QDateTime when = QLocale::c().toDateTime(
            stamp + QStringLiteral(" %1").arg(now.date().year()), QStringLiteral("MMM d, hh:mm yyyy"));
        if (when.isValid() && when > now)
            when = when.addYears(-1);
        qint64 ms = when.isValid() ? when.toMSecsSinceEpoch() : previous - 60000;
        ms = qMin(ms, previous - 1);   // keep the old order
        previous = ms;

        Entry e;
        e.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        e.text = limitText(text);
        e.created = ms;
        e.modified = ms;
        m_entries.append(e);
    }
    settings.remove(kLegacySettingsKey);
    settings.sync();
    return true;
}

// Another process may have written the file since we last did (only possible
// when two instances run despite KDBusService::Unique). Keep its documents
// instead of overwriting them.
void HistoryModel::mergeExternalChanges()
{
    const QFileInfo info(m_path);
    if (!info.exists() || info.lastModified() == m_lastWrite)
        return;
    bool ok = false;
    const QList<Entry> disk = readFile(m_path, &ok);
    if (!ok)
        return;
    for (const Entry &d : disk) {
        if (m_deletedIds.contains(d.id))
            continue;
        const int i = indexOf(d.id);
        if (i < 0)
            m_entries.append(d);
        else if (d.modified > m_entries[i].modified)
            m_entries[i] = d;
    }
    sortNewestFirst(m_entries);
}

void HistoryModel::save()
{
    const int before = m_entries.size();
    mergeExternalChanges();
    if (m_entries.size() != before)
        rebuild();

    QJsonArray docs;
    for (const Entry &e : std::as_const(m_entries))
        docs.append(toJson(e));
    const QJsonObject root{
        {QStringLiteral("version"), kFormatVersion},
        {QStringLiteral("documents"), docs},
    };

    QDir().mkpath(QFileInfo(m_path).absolutePath());
    QSaveFile file(m_path);
    if (!file.open(QIODevice::WriteOnly)) {
        qWarning("numi-kde: cannot write %s", qPrintable(m_path));
        return;
    }
    file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    if (!file.commit()) {
        qWarning("numi-kde: cannot save %s", qPrintable(m_path));
        return;
    }
    m_lastWrite = QFileInfo(m_path).lastModified();
}

// ── Model ───────────────────────────────────────────────────────────────────

int HistoryModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : m_rows.size();
}

QVariant HistoryModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size())
        return {};
    const Entry &e = m_entries.at(m_rows.at(index.row()));
    switch (role) {
    case Qt::DisplayRole:
    case TitleRole:     return titleFor(e.text);
    case IdRole:        return e.id;
    case TextRole:      return e.text;
    case PreviewRole: {
        QStringList lines = e.text.split(QLatin1Char('\n')).mid(0, kPreviewLines + 1);
        const bool more = lines.size() > kPreviewLines;
        lines = lines.mid(0, kPreviewLines);
        for (QString &l : lines)
            if (l.size() > kPreviewLineChars) l = l.left(kPreviewLineChars) + QStringLiteral("…");
        if (more) lines.append(QStringLiteral("…"));
        return lines.join(QLatin1Char('\n'));
    }
    case LineCountRole: return lineCountFor(e.text);
    case SummaryRole:   return e.summary;
    case DetailRole: {
        const int n = lineCountFor(e.text);
        QString detail = n == 1 ? tr("1 line") : tr("%1 lines").arg(n);
        if (!e.summary.isEmpty())
            detail += QStringLiteral(" · ") + e.summary;
        return detail;
    }
    case CreatedRole:   return e.created;
    case ModifiedRole:  return e.modified;
    case DateTextRole:  return dateText(e.modified);
    case PinnedRole:    return e.pinned;
    case CurrentRole:   return !m_currentId.isEmpty() && e.id == m_currentId;
    case SectionRole:   return sectionFor(e);
    default:            return {};
    }
}

QHash<int, QByteArray> HistoryModel::roleNames() const
{
    return {
        {IdRole, "documentId"},
        {TitleRole, "title"},
        {TextRole, "text"},
        {PreviewRole, "preview"},
        {LineCountRole, "lineCount"},
        {SummaryRole, "summary"},
        {DetailRole, "detail"},
        {CreatedRole, "created"},
        {ModifiedRole, "modified"},
        {DateTextRole, "dateText"},
        {PinnedRole, "pinned"},
        {CurrentRole, "isCurrent"},
        {SectionRole, "section"},
    };
}

bool HistoryModel::matches(const Entry &e) const
{
    return m_filter.isEmpty() || e.text.contains(m_filter, Qt::CaseInsensitive);
}

void HistoryModel::rebuild()
{
    beginResetModel();
    m_rows.clear();
    for (int pass = 0; pass < 2; ++pass) {
        const bool wantPinned = pass == 0;
        for (int i = 0; i < m_entries.size(); ++i)
            if (m_entries.at(i).pinned == wantPinned && matches(m_entries.at(i)))
                m_rows.append(i);
    }
    endResetModel();
    emit countChanged();
}

void HistoryModel::setFilterText(const QString &text)
{
    if (m_filter == text) return;
    m_filter = text;
    rebuild();
    emit filterTextChanged();
}

int HistoryModel::clearableCount() const
{
    int n = 0;
    for (const Entry &e : m_entries)
        if (!e.pinned && e.id != m_currentId) ++n;
    return n;
}

void HistoryModel::setCurrentId(const QString &id)
{
    if (m_currentId == id) return;
    m_currentId = id;
    if (!m_rows.isEmpty())
        emit dataChanged(index(0), index(m_rows.size() - 1), {CurrentRole});
    emit currentIdChanged();
    emit countChanged();   // clearableCount depends on it
}

int HistoryModel::indexOf(const QString &id) const
{
    if (id.isEmpty()) return -1;
    for (int i = 0; i < m_entries.size(); ++i)
        if (m_entries.at(i).id == id) return i;
    return -1;
}

const HistoryModel::Entry *HistoryModel::entry(const QString &id) const
{
    const int i = indexOf(id);
    return i < 0 ? nullptr : &m_entries.at(i);
}

QString HistoryModel::textOf(const QString &id) const
{
    const Entry *e = entry(id);
    return e ? e->text : QString();
}

QString HistoryModel::titleOf(const QString &id) const
{
    const Entry *e = entry(id);
    return e ? titleFor(e->text) : QString();
}

bool HistoryModel::isPinned(const QString &id) const
{
    const Entry *e = entry(id);
    return e && e->pinned;
}

qint64 HistoryModel::modifiedOf(const QString &id) const
{
    const Entry *e = entry(id);
    return e ? e->modified : 0;
}

QString HistoryModel::idAt(int row) const
{
    if (row < 0 || row >= m_rows.size()) return {};
    return m_entries.at(m_rows.at(row)).id;
}

int HistoryModel::rowOf(const QString &id) const
{
    const int i = indexOf(id);
    return i < 0 ? -1 : int(m_rows.indexOf(i));
}

// ── Editing ─────────────────────────────────────────────────────────────────

QString HistoryModel::upsert(const QString &id, const QString &rawText, const QString &summary)
{
    if (isBlankDocument(rawText))
        return id;
    const QString text = limitText(rawText);

    int i = indexOf(id);
    if (i < 0 && id.isEmpty()) {
        // A "new" document whose text already exists (restored, retyped,
        // pasted again): adopt the existing entry instead of duplicating it.
        for (int k = 0; k < m_entries.size(); ++k)
            if (m_entries.at(k).text.trimmed() == text.trimmed()) { i = k; break; }
    }

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 newest = m_entries.isEmpty() ? 0 : m_entries.first().modified;
    const qint64 stamp = qMax(now, newest + 1);   // strictly newest, even within one ms

    if (i >= 0) {
        Entry &e = m_entries[i];
        if (e.text == text) {
            if (!summary.isNull() && e.summary != summary) {
                e.summary = summary;
                save();
                const int row = rowOf(e.id);
                if (row >= 0) emit dataChanged(index(row), index(row));
            }
            return e.id;
        }
        Entry updated = e;
        updated.text = text;
        updated.summary = summary;
        updated.modified = stamp;
        m_entries.removeAt(i);
        m_entries.prepend(updated);
    } else {
        Entry e;
        e.id = id.isEmpty() ? QUuid::createUuid().toString(QUuid::WithoutBraces) : id;
        e.text = text;
        e.summary = summary;
        e.created = stamp;
        e.modified = stamp;
        m_entries.prepend(e);
        m_deletedIds.remove(e.id);
    }
    const QString result = m_entries.first().id;
    enforceLimit();
    save();
    rebuild();
    return result;
}

void HistoryModel::setSummary(const QString &id, const QString &text, const QString &summary)
{
    const int i = indexOf(id);
    if (i < 0 || m_entries.at(i).text != text || m_entries.at(i).summary == summary)
        return;
    m_entries[i].summary = summary;
    save();
    const int row = rowOf(id);
    if (row >= 0) emit dataChanged(index(row), index(row));
}

void HistoryModel::enforceLimit()
{
    int unpinned = 0;
    for (int i = 0; i < m_entries.size(); ++i) {
        const Entry &e = m_entries.at(i);
        if (e.pinned || e.id == m_currentId) continue;
        if (++unpinned > kMaxUnpinned) {
            m_deletedIds.insert(e.id);
            m_entries.removeAt(i--);
        }
    }
}

void HistoryModel::setPinned(const QString &id, bool pinned)
{
    const int i = indexOf(id);
    if (i < 0 || m_entries.at(i).pinned == pinned) return;
    m_entries[i].pinned = pinned;
    enforceLimit();
    save();
    rebuild();
}

void HistoryModel::setRemoved(const QList<QPair<int, Entry>> &removed)
{
    const bool had = !m_removed.isEmpty();
    m_removed = removed;
    if (had != !m_removed.isEmpty())
        emit canUndoRemovalChanged();
}

bool HistoryModel::remove(const QString &id)
{
    const int i = indexOf(id);
    if (i < 0) return false;
    setRemoved({qMakePair(i, m_entries.at(i))});
    m_deletedIds.insert(id);
    m_entries.removeAt(i);
    save();
    rebuild();
    emit entriesRemoved({id});
    return true;
}

int HistoryModel::clearUnpinned()
{
    QList<QPair<int, Entry>> removed;
    QStringList ids;
    QList<Entry> kept;
    for (int i = 0; i < m_entries.size(); ++i) {
        const Entry &e = m_entries.at(i);
        if (e.pinned || e.id == m_currentId) {
            kept.append(e);
        } else {
            removed.append(qMakePair(i, e));
            ids.append(e.id);
            m_deletedIds.insert(e.id);
        }
    }
    if (removed.isEmpty()) return 0;
    m_entries = kept;
    setRemoved(removed);
    save();
    rebuild();
    emit entriesRemoved(ids);
    return removed.size();
}

void HistoryModel::undoRemoval()
{
    if (m_removed.isEmpty()) return;
    QStringList ids;
    for (const auto &pair : std::as_const(m_removed)) {
        if (indexOf(pair.second.id) >= 0) continue;
        m_entries.insert(qMin(pair.first, int(m_entries.size())), pair.second);
        m_deletedIds.remove(pair.second.id);
        ids.append(pair.second.id);
    }
    sortNewestFirst(m_entries);
    setRemoved({});
    save();
    rebuild();
    emit entriesRestored(ids);
}

void HistoryModel::refreshDates()
{
    // Section headers are part of the layout; a reset re-reads them.
    rebuild();
}

// ── Presentation helpers ────────────────────────────────────────────────────

QString HistoryModel::titleFor(const QString &text)
{
    for (const QString &raw : text.split(QLatin1Char('\n'))) {
        QString line = raw.trimmed();
        if (line.isEmpty()) continue;
        if (line.startsWith(QLatin1Char('#'))) {
            // A comment heading names the document: "# Budget" → "Budget".
            while (line.startsWith(QLatin1Char('#'))) line.remove(0, 1);
            line = line.trimmed();
            if (line.isEmpty()) continue;
        }
        return line.size() > 120 ? line.left(120) + QStringLiteral("…") : line;
    }
    return tr("Untitled");
}

int HistoryModel::lineCountFor(const QString &text)
{
    int n = 0;
    for (const QString &line : text.split(QLatin1Char('\n')))
        if (!line.trimmed().isEmpty()) ++n;
    return n;
}

QString HistoryModel::dateText(qint64 msecs) const
{
    const QLocale locale;
    const QDateTime when = QDateTime::fromMSecsSinceEpoch(msecs);
    const QDate today = QDate::currentDate();
    const QString time = locale.toString(when.time(), QLocale::ShortFormat);
    if (when.date() == today)
        return time;
    if (when.date() == today.addDays(-1))
        return tr("Yesterday, %1").arg(time);
    if (when.date().year() == today.year())
        return locale.toString(when.date(), QStringLiteral("d MMM"));
    return locale.toString(when.date(), QStringLiteral("d MMM yyyy"));
}

QString HistoryModel::sectionFor(const Entry &e) const
{
    if (e.pinned) return tr("Pinned");
    const QDate date = QDateTime::fromMSecsSinceEpoch(e.modified).date();
    const QDate today = QDate::currentDate();
    if (date == today) return tr("Today");
    if (date == today.addDays(-1)) return tr("Yesterday");
    return tr("Earlier");
}
