#pragma once

#include <QAbstractListModel>
#include <QDateTime>
#include <QList>
#include <QSet>
#include <QString>

// Saved documents ("History"). One document is one entry: editing the open
// document updates its entry in place and moves it to the top, so the list
// never fills up with near-identical snapshots.
//
// Storage: $XDG_DATA_HOME/numi-kde/history.json, written atomically with
// QSaveFile. Documents are user data, not settings, so they no longer live in
// numi-kde.conf; the old `history=` key is migrated once.
class HistoryModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(QString filterText READ filterText WRITE setFilterText NOTIFY filterTextChanged)
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)
    Q_PROPERTY(int totalCount READ totalCount NOTIFY countChanged)
    Q_PROPERTY(int clearableCount READ clearableCount NOTIFY countChanged)
    Q_PROPERTY(bool canUndoRemoval READ canUndoRemoval NOTIFY canUndoRemovalChanged)
    Q_PROPERTY(QString currentId READ currentId NOTIFY currentIdChanged)

public:
    enum Roles {
        IdRole = Qt::UserRole + 1,
        TitleRole,
        TextRole,
        PreviewRole,
        LineCountRole,
        SummaryRole,
        DetailRole,
        CreatedRole,
        ModifiedRole,
        DateTextRole,
        PinnedRole,
        CurrentRole,
        SectionRole,
    };

    struct Entry {
        QString id;
        QString text;
        QString summary;      // "Total: 600" / "3 results"; empty when unknown
        qint64 created = 0;   // ms since epoch
        qint64 modified = 0;  // ms since epoch
        bool pinned = false;
    };

    static constexpr int kMaxUnpinned = 100;
    static constexpr int kMaxTextBytes = 1024 * 1024;

    // Default location: $XDG_DATA_HOME/numi-kde/history.json.
    static QString defaultStoragePath();

    explicit HistoryModel(QObject *parent = nullptr);
    explicit HistoryModel(const QString &storagePath, QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    QString filterText() const { return m_filter; }
    void setFilterText(const QString &text);
    int totalCount() const { return m_entries.size(); }
    int clearableCount() const;
    bool canUndoRemoval() const { return !m_removed.isEmpty(); }
    QString currentId() const { return m_currentId; }
    void setCurrentId(const QString &id);
    QString storagePath() const { return m_path; }

    // Creates or updates a document. Empty id → a new entry (or the existing
    // entry with the same text, so restoring never duplicates). Unchanged text
    // keeps the entry where it is. Returns the entry id.
    QString upsert(const QString &id, const QString &text, const QString &summary);
    // Sets the summary of `id` only if the entry still holds exactly `text`.
    void setSummary(const QString &id, const QString &text, const QString &summary);

    const Entry *entry(const QString &id) const;
    QList<Entry> entries() const { return m_entries; }   // newest first, pinned not separated

    Q_INVOKABLE QString textOf(const QString &id) const;
    Q_INVOKABLE QString titleOf(const QString &id) const;
    Q_INVOKABLE bool isPinned(const QString &id) const;
    Q_INVOKABLE qint64 modifiedOf(const QString &id) const;
    Q_INVOKABLE QString idAt(int row) const;
    Q_INVOKABLE int rowOf(const QString &id) const;
    Q_INVOKABLE QString dateText(qint64 msecs) const;
    Q_INVOKABLE void setPinned(const QString &id, bool pinned);
    Q_INVOKABLE bool remove(const QString &id);
    // Removes every unpinned document except the open one; returns how many.
    Q_INVOKABLE int clearUnpinned();
    Q_INVOKABLE void undoRemoval();
    Q_INVOKABLE void refreshDates();   // re-evaluates "Today"/"Yesterday" labels

    static QString titleFor(const QString &text);
    static int lineCountFor(const QString &text);

signals:
    void filterTextChanged();
    void countChanged();
    void canUndoRemovalChanged();
    void currentIdChanged();
    void entriesRemoved(const QStringList &ids);
    void entriesRestored(const QStringList &ids);

private:
    void load();
    bool migrateFromSettings();
    void save();
    void mergeExternalChanges();
    void rebuild();
    void enforceLimit();
    void setRemoved(const QList<QPair<int, Entry>> &removed);
    int indexOf(const QString &id) const;
    bool matches(const Entry &e) const;
    QString sectionFor(const Entry &e) const;

    QString m_path;
    QList<Entry> m_entries;   // sorted by modified desc
    QList<int> m_rows;        // visible rows → m_entries indexes (pinned first)
    QString m_filter;
    QString m_currentId;
    QList<QPair<int, Entry>> m_removed;   // last removal, for undo (original index, entry)
    QSet<QString> m_deletedIds;            // removed in this session; never merged back
    QDateTime m_lastWrite;
};
