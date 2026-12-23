// History suite: HistoryModel (documents store), DocumentModel's autosave and
// document switching, the SIGTERM watcher and HistoryPane.qml.
// Regression tests for the "History" findings of the 2026-12-23 audit.

#include "../src/documentmodel.h"
#include "../src/historymodel.h"
#include "../src/unixsignalwatcher.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickView>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <csignal>
#include <cstdio>

void check(const char *name, bool condition, const QString &got, const char *want);

namespace {

// Stands in for DocumentModel in the QML test: the pane only needs these.
class MockHistoryHost : public QObject {
    Q_OBJECT
    Q_PROPERTY(HistoryModel *history READ history CONSTANT)
    Q_PROPERTY(QString currentDocumentId READ currentDocumentId CONSTANT)
public:
    explicit MockHistoryHost(HistoryModel *h) : m_history(h) {}
    HistoryModel *history() const { return m_history; }
    QString currentDocumentId() const { return QString(); }
    Q_INVOKABLE bool openDocument(const QString &id) { lastOpened = id; return true; }
    Q_INVOKABLE int clearHistory() { return m_history->clearUnpinned(); }
    Q_INVOKABLE void newDocument() {}
    QString lastOpened;
private:
    HistoryModel *m_history;
};

QString idOfText(const HistoryModel &h, const QString &text)
{
    for (const auto &e : h.entries())
        if (e.text == text) return e.id;
    return {};
}

QString rowTexts(const HistoryModel &h)
{
    QStringList out;
    for (int r = 0; r < h.rowCount(); ++r)
        out << h.data(h.index(r), HistoryModel::TextRole).toString().replace('\n', "\\n");
    return out.join(" | ");
}

void runStoreTests()
{
    QTemporaryDir dir;
    const QString path = dir.filePath("history.json");

    // ── #3: one document = one entry, updated in place ──────────────────────
    {
        HistoryModel h(path);
        const QString id = h.upsert({}, "2+2", {});
        const QString same = h.upsert(id, "2+2\n3*4", {});
        h.upsert(id, "2+2\n3*4\n", {});
        check("History: edits of one document update one entry (audit #3)",
              same == id && h.totalCount() == 1 && h.textOf(id) == "2+2\n3*4\n",
              QString::number(h.totalCount()) + " entries", "1 entry");
    }
    // ── #5: unchanged text keeps its place; same text is never duplicated ──
    {
        HistoryModel h(path);   // reloads the entry written above
        const QString a = h.entries().first().id;
        const QString b = h.upsert({}, "100 EUR", {});
        const qint64 aModified = h.entry(a)->modified;
        h.upsert(a, h.textOf(a), {});   // reopened and saved without edits
        const bool kept = h.entry(a)->modified == aModified && h.idAt(0) == b;
        check("History: saving an unedited document does not move or duplicate it (audit #5)",
              kept && h.totalCount() == 2, rowTexts(h), "100 EUR | 2+2\\n3*4\\n");

        const QString adopted = h.upsert({}, "  100 EUR  ", {});
        check("History: a new document with an existing text reuses that entry",
              adopted == b && h.totalCount() == 2, QString::number(h.totalCount()), "2");
    }
    // ── #4: readable rows ────────────────────────────────────────────────────
    {
        check("History: title is the first non-empty line (audit #4)",
              HistoryModel::titleFor("\n\n  2+2\n3") == "2+2", HistoryModel::titleFor("\n\n  2+2\n3"), "2+2");
        check("History: a # comment heading names the document",
              HistoryModel::titleFor("# Budget december\nrent = 900") == "Budget december",
              HistoryModel::titleFor("# Budget december\nrent = 900"), "Budget december");
        check("History: line count ignores blank lines",
              HistoryModel::lineCountFor("1\n\n2\n") == 2, QString::number(HistoryModel::lineCountFor("1\n\n2\n")), "2");

        QTemporaryDir d2;
        HistoryModel h(d2.filePath("h.json"));
        const QString id = h.upsert({}, "\n100\n200", "Total: 300");
        const QString detail = h.data(h.index(h.rowOf(id)), HistoryModel::DetailRole).toString();
        check("History: row detail shows line count and total",
              detail == "2 lines · Total: 300", detail, "2 lines · Total: 300");

        h.setSummary(id, "something else", "Total: 1");
        check("History: a stale summary is not stored",
              h.entry(id)->summary == "Total: 300", h.entry(id)->summary, "Total: 300");
    }
    // ── #9: dates are stored as epoch ms and shown localised ────────────────
    {
        QTemporaryDir d2;
        HistoryModel h(d2.filePath("h.json"));
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        const QString today = h.dateText(now);
        const QString yesterday = h.dateText(QDateTime::currentDateTime().addDays(-1).toMSecsSinceEpoch());
        const QString old = h.dateText(QDateTime(QDate(2020, 3, 5), QTime(10, 0)).toMSecsSinceEpoch());
        check("History: today's entries show the time only (audit #9)",
              !today.isEmpty() && !today.contains("Yesterday") && today.contains(':'), today, "h:mm AM/PM");
        check("History: yesterday is named", yesterday.startsWith("Yesterday, "), yesterday, "Yesterday, …");
        check("History: older dates carry the year", old == "5 Mar 2020", old, "5 Mar 2020");

        h.upsert({}, "1+1", {});
        const QString section = h.data(h.index(0), HistoryModel::SectionRole).toString();
        check("History: entries are grouped (Today)", section == "Today", section, "Today");
    }
    // ── #6: pin, delete one, clear with undo ─────────────────────────────────
    {
        QTemporaryDir d2;
        HistoryModel h(d2.filePath("h.json"));
        const QString a = h.upsert({}, "a = 1", {});
        const QString b = h.upsert({}, "b = 2", {});
        const QString c = h.upsert({}, "c = 3", {});
        const QString d = h.upsert({}, "d = 4", {});
        h.setPinned(a, true);
        h.setCurrentId(d);
        check("History: pinned documents are listed first",
              h.idAt(0) == a && h.data(h.index(0), HistoryModel::SectionRole).toString() == "Pinned",
              rowTexts(h), "a = 1 | d = 4 | c = 3 | b = 2");

        check("History: clearable count skips pinned and the open document",
              h.clearableCount() == 2, QString::number(h.clearableCount()), "2");
        const int removed = h.clearUnpinned();
        check("History: clear keeps pinned and the open document (audit #6)",
              removed == 2 && h.totalCount() == 2 && h.entry(a) && h.entry(d),
              rowTexts(h), "a = 1 | d = 4");
        h.undoRemoval();
        check("History: clear can be undone",
              h.totalCount() == 4 && rowTexts(h) == "a = 1 | d = 4 | c = 3 | b = 2" && !h.canUndoRemoval(),
              rowTexts(h), "a = 1 | d = 4 | c = 3 | b = 2");

        QSignalSpy removedSpy(&h, &HistoryModel::entriesRemoved);
        h.remove(c);
        check("History: a single document can be deleted",
              h.totalCount() == 3 && !h.entry(c) && removedSpy.count() == 1,
              rowTexts(h), "a = 1 | d = 4 | b = 2");
        h.undoRemoval();
        check("History: deleting one document can be undone",
              h.entry(c) && rowTexts(h) == "a = 1 | d = 4 | c = 3 | b = 2", rowTexts(h),
              "a = 1 | d = 4 | c = 3 | b = 2");
        Q_UNUSED(b);

        HistoryModel reread(d2.filePath("h.json"));
        check("History: pins and undo are persisted",
              reread.totalCount() == 4 && reread.isPinned(a), rowTexts(reread), "4 entries, a pinned");
    }
    // ── Search ───────────────────────────────────────────────────────────────
    {
        QTemporaryDir d2;
        HistoryModel h(d2.filePath("h.json"));
        h.upsert({}, "rent = 900 EUR", {});
        h.upsert({}, "10 km to mi", {});
        h.upsert({}, "salary = 3000 eur\nrent", {});
        h.setFilterText("EUR");
        const int found = h.rowCount();
        h.setFilterText({});
        check("History: search matches the whole text, case-insensitively",
              found == 2 && h.rowCount() == 3, QString::number(found), "2");
    }
    // ── Limit: 100 unpinned, pinned never evicted ────────────────────────────
    {
        QTemporaryDir d2;
        HistoryModel h(d2.filePath("h.json"));
        const QString pinned = h.upsert({}, "pinned doc", {});
        h.setPinned(pinned, true);
        for (int i = 0; i < HistoryModel::kMaxUnpinned + 5; ++i)
            h.upsert({}, QStringLiteral("%1 + 1").arg(i), {});
        check("History: oldest unpinned documents are evicted past the limit, pinned stay",
              h.totalCount() == HistoryModel::kMaxUnpinned + 1 && h.entry(pinned)
                  && idOfText(h, "0 + 1").isEmpty() && !idOfText(h, "104 + 1").isEmpty(),
              QString::number(h.totalCount()), "101");
    }
    // ── Memory finding: entry size is capped ─────────────────────────────────
    {
        QTemporaryDir d2;
        HistoryModel h(d2.filePath("h.json"));
        QString big;
        const QString line = QStringLiteral("123456789 + 987654321\n");
        while (big.size() < HistoryModel::kMaxTextBytes + 1000) big += line;
        const QString id = h.upsert({}, big, {});
        const int stored = h.textOf(id).size();
        check("History: a huge document is capped at a line boundary",
              stored <= HistoryModel::kMaxTextBytes && stored > 0 && h.textOf(id).endsWith("987654321"),
              QString::number(stored), "<= 1 MiB");
    }
    // ── #10: own JSON file under XDG data; old settings key migrated once ───
    {
        check("History: stored under $XDG_DATA_HOME/numi-kde (audit #10)",
              HistoryModel::defaultStoragePath() == qEnvironmentVariable("XDG_DATA_HOME") + "/numi-kde/history.json",
              HistoryModel::defaultStoragePath(), "$XDG_DATA_HOME/numi-kde/history.json");

        QTemporaryDir d2;
        const QString p = d2.filePath("migrated.json");
        {
            QSettings settings("numi-kde", "numi-kde");
            QVariantList legacy;
            auto entry = [](const char *text, const char *stamp) {
                QVariantMap m; m["text"] = QString::fromUtf8(text); m["timestamp"] = QString::fromUtf8(stamp); return QVariant(m);
            };
            legacy << entry("2+2\n3*4", "Jan 2, 10:00") << entry("2+2", "Jan 1, 09:00")
                   << entry("2+2\n3*4", "Jan 1, 08:00") << entry("/help", "Jan 1, 07:00");
            settings.setValue("history", legacy);
            settings.setValue("decimalPlaces", 2);
            settings.sync();
        }
        HistoryModel h(p);
        QSettings after("numi-kde", "numi-kde");
        bool json = false;
        {
            QFile f(p);
            if (f.open(QIODevice::ReadOnly)) {
                const auto doc = QJsonDocument::fromJson(f.readAll());
                json = doc.object().value("version").toInt() == 1
                    && doc.object().value("documents").toArray().size() == 2;
            }
        }
        check("History: old history= key is migrated, deduplicated and removed from the config",
              h.totalCount() == 2 && rowTexts(h) == "2+2\\n3*4 | 2+2" && !after.contains("history")
                  && after.value("decimalPlaces").toInt() == 2 && json,
              rowTexts(h) + (after.contains("history") ? " (key kept)" : ""), "2+2\\n3*4 | 2+2");
        after.remove("decimalPlaces");

        HistoryModel again(p);
        check("History: migration runs only once", again.totalCount() == 2,
              QString::number(again.totalCount()), "2");
    }
    // ── #11: a second writer does not erase the first one's documents ──────
    {
        QTemporaryDir d2;
        const QString p = d2.filePath("shared.json");
        HistoryModel a(p);
        HistoryModel b(p);   // loaded before A wrote anything
        a.upsert({}, "from A", {});
        QTest::qWait(20);
        b.upsert({}, "from B", {});
        HistoryModel reread(p);
        check("History: two writers keep both documents (audit #11)",
              reread.totalCount() == 2 && !idOfText(reread, "from A").isEmpty(),
              rowTexts(reread), "from B | from A");
    }
}

void runDocumentModelTests()
{
    // DocumentModel stores into the default path; start from a clean file.
    QFile::remove(HistoryModel::defaultStoragePath());

    DocumentModel model;
    HistoryModel *h = model.history();
    QSignalSpy lines(&model, &DocumentModel::linesChanged);

    // ── #2: autosave after a pause, no hide/quit needed ─────────────────────
    model.setSource("7*7");
    QTest::qWait(2500);
    {
        HistoryModel onDisk(HistoryModel::defaultStoragePath());
        check("DocumentModel autosaves the open document without hide or quit (audit #2)",
              !idOfText(onDisk, "7*7").isEmpty() && model.currentDocumentId() == idOfText(onDisk, "7*7"),
              rowTexts(onDisk), "7*7");
    }
    const QString seven = model.currentDocumentId();
    {
        if (h->entry(seven) && h->entry(seven)->summary.isEmpty())
            lines.wait(5000);   // slow engine start: the summary follows the evaluation
        const QString summary = h->entry(seven) ? h->entry(seven)->summary : QString();
        check("DocumentModel stores the document total with the entry",
              summary.startsWith("Total: 49"), summary, "Total: 49…");
    }

    // ── #1/#7: opening an entry saves the current document first; undoable ─
    model.newDocument();
    check("DocumentModel Ctrl+N starts an unsaved empty document",
          model.source().isEmpty() && model.currentDocumentId().isEmpty() && h->totalCount() == 1,
          QString::number(h->totalCount()), "1");
    model.setSource("5*5");                    // typed, no pause, no hide
    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    model.openDocument(seven);
    const QString five = idOfText(*h, "5*5");
    check("DocumentModel opening a history entry saves the current document first (audit #1)",
          !five.isEmpty() && model.source() == "7*7" && model.currentDocumentId() == seven,
          rowTexts(*h), "5*5 saved, 7*7 open");
    check("DocumentModel reports the previous document for Go back (audit #7)",
          opened.count() == 1 && opened.first().at(1).toString() == five,
          opened.isEmpty() ? "no signal" : opened.first().at(1).toString(), "id of 5*5");

    // ── #5: reopen + hide without edits → no duplicate, no reorder ──────────
    const int before = h->totalCount();
    const QString top = h->idAt(0);
    model.saveSession();
    check("DocumentModel reopened document is not duplicated on hide (audit #5)",
          h->totalCount() == before && h->idAt(0) == top, rowTexts(*h), "5*5 | 7*7");

    model.openDocument(five);                  // Go back
    check("DocumentModel Go back returns to the previous document",
          model.source() == "5*5" && model.currentDocumentId() == five, model.source(), "5*5");

    // ── #3: editing an opened document updates it in place ──────────────────
    model.openDocument(seven);
    model.setSource("7*7\n+1");
    model.saveSession();
    check("DocumentModel edits of an opened document update its entry in place (audit #3)",
          h->totalCount() == 2 && h->textOf(seven) == "7*7\n+1" && h->idAt(0) == seven,
          rowTexts(*h), "7*7\\n+1 | 5*5");

    // ── Emptying the editor ends the document, the entry stays ──────────────
    model.setSource("");
    model.saveSession();
    model.setSource("8*8");
    model.saveSession();
    check("DocumentModel emptying a document starts a new one instead of overwriting",
          h->totalCount() == 3 && h->textOf(seven) == "7*7\n+1", rowTexts(*h), "8*8 | 7*7\\n+1 | 5*5");

    // ── Deleting the open document from History ─────────────────────────────
    const QString eight = model.currentDocumentId();
    h->remove(eight);
    model.saveSession();
    check("DocumentModel deleted open document is not written back without edits",
          model.currentDocumentId().isEmpty() && !h->entry(eight), rowTexts(*h), "7*7\\n+1 | 5*5");
    h->undoRemoval();
    check("DocumentModel undoing that delete re-attaches the open document",
          model.currentDocumentId() == eight, model.currentDocumentId(), "id of 8*8");

    // ── Clear keeps the open document ────────────────────────────────────────
    const int cleared = model.clearHistory();
    check("DocumentModel clearHistory keeps the open document",
          cleared == 2 && h->totalCount() == 1 && h->entry(eight), rowTexts(*h), "8*8");
    model.newDocument();
    model.clearHistory();
}

void runSignalWatcherTest()
{
    UnixSignalWatcher watcher;
    QSignalSpy spy(&watcher, &UnixSignalWatcher::terminationRequested);
    std::raise(SIGTERM);
    spy.wait(1000);
    check("SIGTERM is turned into a clean quit request (audit #2)",
          watcher.isActive() && spy.count() == 1 && spy.first().at(0).toInt() == SIGTERM,
          QString::number(spy.count()), "1");
}

void runPaneTests()
{
    QTemporaryDir dir;
    HistoryModel h(dir.filePath("pane.json"));
    h.upsert({}, "first = 1", {});
    h.upsert({}, "second = 2\nsecond * 2", "Total: 6");
    h.upsert({}, "# Rent\n900 EUR", {});
    MockHistoryHost host(&h);

    QQuickView view;
    view.setInitialProperties({{QStringLiteral("documentModel"), QVariant::fromValue(static_cast<QObject *>(&host))}});
    view.setSource(QUrl::fromLocalFile(QStringLiteral(NUMI_KDE_QML_DIR "/HistoryPane.qml")));
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    view.resize(300, 480);
    view.show();
    QTest::qWait(200);

    QQuickItem *root = view.rootObject();
    const bool loaded = root && view.status() == QQuickView::Ready;
    check("HistoryPane QML loads", loaded,
          view.errors().isEmpty() ? "null root" : view.errors().first().toString(), "Ready");
    if (!loaded) return;

    QMetaObject::invokeMethod(root, "activate");
    QTest::qWait(50);
    auto *list = root->property("listView").value<QQuickItem *>();
    auto *search = root->property("searchField").value<QQuickItem *>();
    auto *notice = root->property("notice").value<QQuickItem *>();
    check("HistoryPane lists every document and focuses search (audit #12)",
          list && list->property("count").toInt() == 3 && search && search->hasActiveFocus(),
          list ? list->property("count").toString() : "no list", "3");

    {
        // Every visible button of the drawer (pin and delete of the selected row, clear) has a spoken name.
        QStringList unnamed;
        int buttons = 0;
        // Delegates have only a visual parent: walk the item tree.
        QList<QQuickItem *> pending{root};
        while (!pending.isEmpty()) {
            QQuickItem *item = pending.takeLast();
            pending << item->childItems();
            if (!item->inherits("QQuickAbstractButton") || !item->isVisible()) continue;
            ++buttons;
            QString name;
            for (QObject *child : item->children())
                if (qstrcmp(child->metaObject()->className(), "QQuickAccessibleAttached") == 0)
                    name = child->property("name").toString();
            if (name.trimmed().isEmpty()) unnamed << item->property("text").toString();
        }
        check("HistoryPane: every visible button has an Accessible.name (audit kde-compat #10)",
              buttons >= 3 && unnamed.isEmpty(),
              QString::number(buttons) + " buttons, unnamed: " + unnamed.join(", "), ">= 3 buttons, unnamed: ");
    }


    for (const char ch : {'r', 'e', 'n', 't'})
        QTest::keyClick(&view, ch);
    QTest::qWait(50);
    check("HistoryPane search filters the list",
          list->property("count").toInt() == 1 && h.filterText() == "rent",
          list->property("count").toString(), "1");

    QTest::keyClick(&view, Qt::Key_Return);
    QTest::qWait(30);
    check("HistoryPane Enter opens the selected document",
          host.lastOpened == idOfText(h, "# Rent\n900 EUR"), host.lastOpened, "id of # Rent");

    QTest::keyClick(&view, Qt::Key_Escape);   // clears the search first
    QTest::qWait(30);
    QTest::keyClick(&view, Qt::Key_Down);
    QTest::keyClick(&view, Qt::Key_Down);
    QTest::qWait(30);
    const QString selected = h.idAt(list->property("currentIndex").toInt());
    QTest::keyClick(&view, Qt::Key_Delete);
    QTest::qWait(50);
    check("HistoryPane Delete removes the selected document and offers Undo",
          h.totalCount() == 2 && !h.entry(selected) && notice && notice->isVisible(),
          QString::number(h.totalCount()), "2 + notice");

    QMetaObject::invokeMethod(root, "clearUnpinned");
    QTest::qWait(30);
    check("HistoryPane clear empties the list and shows the placeholder",
          h.totalCount() == 0 && list->property("count").toInt() == 0, rowTexts(h), "");
    h.undoRemoval();
    QTest::qWait(30);
    check("HistoryPane Undo brings the cleared documents back",
          list->property("count").toInt() == 2, list->property("count").toString(), "2");
}

void runStaticQmlChecks()
{
    QFile f(QStringLiteral(NUMI_KDE_QML_DIR "/Main.qml"));
    const QString main = f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
    // Edge swipe off by dragMargin 0; the drawer stays interactive so an outside click
    // closes it (interactive: false ignored those presses in 0.1.92). The behaviour itself
    // is checked offscreen in the editor suite.
    check("History drawer cannot be opened by an edge swipe (audit #1)",
          main.contains("dragMargin: 0") && !main.contains("interactive: false"), "Main.qml",
          "dragMargin: 0, interactive");
    check("History button has the ↺ glyph, tooltip and Ctrl+H (audit #8)",
          main.contains(QStringLiteral("text: \"↺\"")) && !main.contains("\"view-history\"")
              && main.contains("History (Ctrl+H)") && main.contains("sequence: \"Ctrl+H\""),
          "Main.qml", "↺ + ToolTip + Shortcut");
}

}   // namespace

void runHistorySuite()
{
    runStoreTests();
    runDocumentModelTests();
    runSignalWatcherTest();
    runPaneTests();
    runStaticQmlChecks();
}

#include "history_test.moc"
