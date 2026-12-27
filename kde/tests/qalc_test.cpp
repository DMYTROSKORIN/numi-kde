#include "../src/qalcbridge.h"
#include "../src/documentmodel.h"
#include "../src/kwinrulemanager.h"
#include "../src/windowmemory.h"
#include "../src/engineclient.h"
#include "../src/shortcutmanager.h"
#include <QAction>
#include <QSettings>
#include <memory>
#include <QEventLoop>
#include <QSignalSpy>
#include <KConfig>
#include <KConfigGroup>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusReply>
#include <QElapsedTimer>
#include <QJSEngine>
#include <QJSValue>
#include <QRegularExpression>
#include <QtConcurrent>
#include <QFuture>
#include <QThread>
#include <QMetaClassInfo>
#include <QApplication>
#include <QDir>
#include <QRandomGenerator>
#include <QFile>
#include <QJsonObject>
#include <QDate>
#include <QLocale>
#include <QString>
#include <QList>
#include <QTemporaryDir>
#include <QStandardPaths>
#include <QQuickView>
#include <QStyleHints>
#include <QProcess>
#include <QTimer>
#include <QJsonDocument>
#include <QQmlContext>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QAbstractListModel>
#include <QQuickItem>
#include <QFont>
#include <cstdio>
#include <cstdlib>
#include <clocale>
#include <cstring>

// Minimal mock for EditorPane QML tests — only Q_INVOKABLEs accessed by EditorPane.qml
class MockDocumentModel : public QObject {
    Q_OBJECT
public:
    explicit MockDocumentModel(QObject *parent = nullptr) : QObject(parent) {}

    Q_INVOKABLE QStringList getCompletions(const QString &prefix) {
        m_lastQuery = prefix;
        if (prefix.compare("kil", Qt::CaseInsensitive) == 0)
            return {"kilogram\t", "kilometer\t", "kilowatt\t"};
        if (prefix.compare("km", Qt::CaseInsensitive) == 0)
            return {"km\t"};
        // Used to test last-word extraction: lineContext "200 - 30 da" ends with "da"
        if (prefix.endsWith("da", Qt::CaseInsensitive))
            return {"days\t"};
        // Multi-word variable test: segment "Var name" (with or without trailing space)
        if (prefix.trimmed().compare("Var name", Qt::CaseInsensitive) == 0)
            return {"Var name extended\t1000"};
        return {};
    }
    Q_INVOKABLE QString completeWord(const QString &p) { return p; }
    Q_INVOKABLE QString highlightExample(const QString &t) { return t; }
    Q_INVOKABLE void saveSession() {}

    QString lastQuery() const { return m_lastQuery; }

private:
    QString m_lastQuery;
};

// Enough of DocumentModel for Main.qml to load: one result row and the
// properties/methods the window touches at start-up.
class MockMainModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(QString source MEMBER m_source NOTIFY sourceChanged)
    Q_PROPERTY(int decimalPlaces MEMBER m_decimalPlaces NOTIFY decimalPlacesChanged)
    Q_PROPERTY(bool hasTotal READ hasTotal CONSTANT)
    Q_PROPERTY(double total READ total CONSTANT)
    Q_PROPERTY(QString totalUnit READ totalUnit CONSTANT)
    Q_PROPERTY(int networkStatus READ networkStatus CONSTANT)
    Q_PROPERTY(bool isWayland READ isWayland CONSTANT)
    Q_PROPERTY(QObject *history READ history CONSTANT)
    Q_PROPERTY(QString currentDocumentId READ currentDocumentId CONSTANT)
    Q_PROPERTY(QString version READ version CONSTANT)
public:
    using QAbstractListModel::QAbstractListModel;
    int rowCount(const QModelIndex &parent = {}) const override { return parent.isValid() ? 0 : 1; }
    QVariant data(const QModelIndex &index, int role) const override {
        if (!index.isValid()) return {};
        switch (role) {
        case Qt::UserRole + 1: return QStringLiteral("2 + 2");
        case Qt::UserRole + 2: return QStringLiteral("4");
        case Qt::UserRole + 3: return true;
        case Qt::UserRole + 4: return QString();
        case Qt::UserRole + 5: return QStringLiteral("2 + 2");
        default: return {};
        }
    }
    QHash<int, QByteArray> roleNames() const override {
        return {{Qt::UserRole + 1, "line"}, {Qt::UserRole + 2, "result"}, {Qt::UserRole + 3, "ok"},
                {Qt::UserRole + 4, "diagnostic"}, {Qt::UserRole + 5, "highlightedHtml"}};
    }
    bool hasTotal() const { return false; }
    double total() const { return 0; }
    QString totalUnit() const { return {}; }
    int networkStatus() const { return 0; }
    bool isWayland() const { return false; }
    QObject *history() const { return nullptr; }
    QString currentDocumentId() const { return {}; }
    QString version() const { return QStringLiteral("test"); }
    Q_INVOKABLE void setKeepAbove(bool) {}
    Q_INVOKABLE void saveSession() {}
    Q_INVOKABLE void newDocument() {}
    Q_INVOKABLE void copyResult(int) {}
    Q_INVOKABLE void copyText(const QString &) {}
    Q_INVOKABLE QString highlightExample(const QString &t) { return t; }
    Q_INVOKABLE QStringList getCompletions(const QString &) { return {}; }
signals:
    void sourceChanged();
    void decimalPlacesChanged();
    void documentOpened(const QString &id, const QString &previousId);
private:
    QString m_source;
    int m_decimalPlaces = 3;
};

void runHistorySuite();   // tests/history_test.cpp

struct TestCase {
    const char *name;
    const char *input;
    const char *expected; // nullptr = expect ok==true, any value = exact match
    bool expectOk;
};

int passed = 0;
int failed = 0;

void check(const char *name, bool condition, const QString &got, const char *want) {
    if (condition) {
        std::printf("  PASS  %s\n", name);
        ++passed;
    } else {
        std::printf("  FAIL  %s\n        got:      \"%s\"\n        expected: \"%s\"\n",
                    name, got.toUtf8().constData(), want ? want : "(ok=true)");
        ++failed;
    }
}

static void runSuite(QalcBridge &bridge) {
    QJsonObject fiatRates;
    fiatRates.insert("USD", 1.0);
    fiatRates.insert("AED", 0.25);
    fiatRates.insert("EUR", 1.25);
    fiatRates.insert("UAH", 0.025);
    bridge.setDecimalPlaces(0); // baseline: integers shown without decimal point
    bridge.applyFiatRates(fiatRates);

    auto eval = [&](const QString &expr) -> LineResult {
        auto results = bridge.evaluateDocument(expr);
        return results.isEmpty() ? LineResult{} : results.first();
    };

    // ── Basic arithmetic ─────────────────────────────────────────────────────
    {
        auto r = eval("2 + 2");
        check("2 + 2 = 4", r.ok && r.result == "4", r.result, "4");
    }
    {
        auto r = eval("10 - 3");
        check("10 - 3 = 7", r.ok && r.result == "7", r.result, "7");
    }
    {
        auto r = eval("6 * 7");
        check("6 * 7 = 42", r.ok && r.result == "42", r.result, "42");
    }
    {
        auto r = eval("100 / 4");
        check("100 / 4 = 25", r.ok && r.result == "25", r.result, "25");
    }
    {
        auto r = eval("2 ^ 10");
        check("2 ^ 10 = 1,024", r.ok && r.result == QLocale().toString(1024), r.result, "1,024");
    }

    // ── decimal places = 0: integers have no decimal point ────────────────────
    {
        auto r = eval("500 + 0");
        check("places=0: 500 shows without decimal point", r.ok && r.result == "500", r.result, "500");
    }
    {
        auto r = eval("1000 / 2");
        check("places=0: 1000/2 = 500 shows without decimal point", r.ok && r.result == "500", r.result, "500");
    }

    // ── Decimal places display (configurable precision) ───────────────────────
    bridge.setDecimalPlaces(2);
    {
        auto r = eval("10000 + 1");
        check("places=2: integer 10001 shows without trailing zeros",
              r.ok && r.result == QLocale().toString(10001), r.result, "10,001");
    }
    {
        auto r = eval("500 + 0");
        check("places=2: integer 500 shows without trailing zeros",
              r.ok && r.result == "500", r.result, "500");
    }
    {
        auto r = eval("1 / 3");
        check("places=2: 1/3 shows as 0.33",
              r.ok && r.result == QLocale().toString(1.0/3.0, 'f', 2), r.result, "0.33");
    }
    bridge.setDecimalPlaces(0); // reset

    // ── Decimal results ───────────────────────────────────────────────────────
    bridge.setDecimalPlaces(3);
    {
        auto r = eval("1 / 3");
        check("1/3 has decimals", r.ok && r.result.contains('.'), r.result, "0.333");
    }
    {
        auto r = eval("22 / 7");
        check("22/7 ≈ 3.143", r.ok && r.result.startsWith("3."), r.result, "3.143...");
    }
    bridge.setDecimalPlaces(0); // reset for subsequent integer-result sections

    // ── Percentage ────────────────────────────────────────────────────────────
    {
        auto r = eval("20% from 1000");
        check("20% from 1000 = 200", r.ok && r.result == "200", r.result, "200");
    }
    {
        auto r = eval("20% of 1000");
        check("20% of 1000 = 200", r.ok && r.result == "200", r.result, "200");
    }
    {
        auto r = eval("50% from 200");
        check("50% from 200 = 100", r.ok && r.result == "100", r.result, "100");
    }
    {
        auto r = eval("10% of 50");
        check("10% of 50 = 5", r.ok && r.result == "5", r.result, "5");
    }
    {
        auto r = eval("20% from");
        check("incomplete percent waits for RHS", r.ok && r.result.isEmpty(), r.result, "");
    }
    {
        auto r = eval("10,5% of 200");
        check("10,5% of 200 = 21 (comma decimal)", r.ok && r.result == "21", r.result, "21");
    }
    {
        auto r = eval("50,0% from 200");
        check("50,0% from 200 = 100 (comma decimal)", r.ok && r.result == "100", r.result, "100");
    }
    {
        auto r = eval("600 USD to");
        check("incomplete conversion waits for target", r.ok && r.result.isEmpty(), r.result, "");
    }
    {
        auto r = eval("500/");
        check("incomplete division waits for RHS", r.ok && r.result.isEmpty(), r.result, "");
    }
    {
        auto r = eval("500/0");
        check("division by zero is an explained Error", !r.ok && r.error == "Division by zero", r.error, "Division by zero");
    }

    // ── Variables ────────────────────────────────────────────────────────────
    {
        auto results = bridge.evaluateDocument("x = 42\nx * 2");
        bool ok = results.size() == 2
               && results[0].ok && results[0].result == "42"
               && results[1].ok && results[1].result == "84";
        check("variable assignment and use", ok,
              results.size() >= 2 ? results[1].result : "size<2", "84");
    }
    {
        auto results = bridge.evaluateDocument("price = 100\ntax = 20% from price\ntax");
        bool ok = results.size() == 3
               && results[2].ok && results[2].result == "20";
        check("variable chain: 20% of price=100", ok,
              results.size() >= 3 ? results[2].result : "size<3", "20");
    }
    {
        bridge.evaluateDocument("x = 10");
        auto results = bridge.evaluateDocument("x + 5");
        bool ok = results.size() == 1 && (!results[0].ok || results[0].result != "15");
        check("variable deletion: x should not persist across evaluations", ok,
              results.size() >= 1 ? results[0].result : "no results", "Error/not 15");
    }
    // ── Variable name collision detection ─────────────────────────────────────
    {
        // "monthly income" and "monthly_income" both normalise to "monthly_income".
        // Both assignment lines must produce an error, not silently overwrite each other.
        auto results = bridge.evaluateDocument("monthly income = 5\nmonthly_income = 10");
        bool bothError = results.size() == 2 && !results[0].ok && !results[1].ok
                      && results[0].error.contains("conflict")
                      && results[1].error.contains("conflict");
        check("variable name collision: both lines get error",
              bothError,
              results.size() == 2
                  ? QString("line0.ok=%1 line1.ok=%2").arg(results[0].ok).arg(results[1].ok)
                  : "wrong size",
              "line0.ok=false line1.ok=false");
    }
    {
        // No collision: names that differ after normalisation work fine.
        auto results = bridge.evaluateDocument("monthly income = 5\nmonthly expenses = 10");
        bool ok = results.size() == 2 && results[0].ok && results[1].ok;
        check("variable names without collision both succeed",
              ok, QString("line0=%1 line1=%2").arg(results[0].ok).arg(results[1].ok),
              "line0=true line1=true");
    }
    {
        // Triple-space and single-underscore: all three normalise to same internalName.
        auto results = bridge.evaluateDocument("a b = 1\na_b = 2\na  b = 3");
        bool allError = results.size() == 3
                     && !results[0].ok && !results[1].ok && !results[2].ok;
        // results[0] is first — it was added to map, but still flagged because
        // results[1] creates a collision detected during pre-scan.
        check("triple collision: all three lines get error",
              allError,
              results.size() == 3
                  ? QString("ok=%1%2%3").arg(results[0].ok).arg(results[1].ok).arg(results[2].ok)
                  : "wrong size",
              "ok=000");
    }
    {
        // A = 500 AED to USD → currency-valued result; A+200 must compute the sum,
        // not show an unsimplified expression like "USD 136.xxx + 200.000".
        auto results = bridge.evaluateDocument("A = 500 AED to USD\nA + 200");
        bool line1ok = results.size() >= 1 && results[0].ok && !results[0].result.isEmpty();
        bool line2ok = results.size() >= 2 && results[1].ok
                    && results[1].result != "Error"
                    && !results[1].result.contains("+")
                    && results[1].hasNumericValue
                    && results[1].numericValue > 200.0;
        check("currency variable + plain number computes sum (bug: USD x + 200.000)",
              line1ok && line2ok,
              results.size() >= 2 ? results[1].result : "size<2",
              "single computed number > 200");
    }

    // ── Currency variable arithmetic (m_varCurrencyTag) ──────────────────────
    {
        // A = 500 AED to USD → A has tag USD (125); A + 200 USD must be "USD 325"
        auto r = bridge.evaluateDocument("A = 500 AED to USD\nA + 200 USD");
        bool ok = r.size() == 2
               && r[1].ok
               && !r[1].result.contains('+')
               && r[1].result.startsWith("USD ");
        check("VAR + N CURR: A + 200 USD gives single USD result",
              ok, r.size() >= 2 ? r[1].result : "size<2", "USD 325");
    }
    {
        // A + USD 200 (prefix style currency)
        auto r = bridge.evaluateDocument("A = 500 AED to USD\nA + USD 200");
        bool ok = r.size() == 2
               && r[1].ok
               && !r[1].result.contains('+')
               && r[1].result.startsWith("USD ");
        check("VAR + CURR N: A + USD 200 gives single USD result",
              ok, r.size() >= 2 ? r[1].result : "size<2", "USD 325");
    }
    {
        // A = 500 AED to USD (125 USD); A + 200 USD = USD 325; result carries tag
        auto r = bridge.evaluateDocument("A = 500 AED to USD\nA + 200 USD");
        bool ok = r.size() == 2 && r[1].ok && r[1].result == "USD 325";
        check("VAR + N CURR: exact result is USD 325",
              ok, r.size() >= 2 ? r[1].result : "size<2", "USD 325");
    }
    {
        // B + C where both have same tag (EUR)
        // B = 500 AED to EUR = 500 * 0.25 / 1.25 = 100 EUR
        // C = 300 AED to EUR = 300 * 0.25 / 1.25 = 60 EUR
        // B + C = 160 EUR
        auto r = bridge.evaluateDocument("B = 500 AED to EUR\nC = 300 AED to EUR\nB + C");
        bool ok = r.size() == 3
               && r[2].ok
               && !r[2].result.contains('+')
               && r[2].result.startsWith("EUR ");
        check("VAR1 + VAR2 same currency gives single result",
              ok, r.size() >= 3 ? r[2].result : "size<3", "EUR 160");
    }
    {
        // Assignment with conversion in RHS: A = 500 AED to EUR
        // 500 AED * 0.25 USD/AED / 1.25 USD/EUR = 100 EUR
        auto r = bridge.evaluateDocument("A = 500 AED to EUR");
        bool ok = r.size() == 1 && r[0].ok && r[0].result == "EUR 100";
        check("assignment RHS conversion: A = 500 AED to EUR gives EUR 100",
              ok, r.size() >= 1 ? r[0].result : "size<1", "EUR 100");
    }
    {
        // Multi-currency sum in assignment RHS: A = 500 AED + 400 AED (same currency)
        // 500 * 0.25 + 400 * 0.25 = 225 USD
        // (both are AED, output in AED: 500 + 400 = 900 AED)
        auto r = bridge.evaluateDocument("A = 500 AED + 400 AED");
        bool ok = r.size() == 1 && r[0].ok && r[0].result == "AED 900";
        check("assignment RHS same-currency sum: A = 500 AED + 400 AED = AED 900",
              ok, r.size() >= 1 ? r[0].result : "size<1", "AED 900");
    }
    {
        // Numi-style labeled assignment: "VAR = (annotation) = value"
        // The parenthesized annotation is stripped; only the numeric expression is evaluated.
        auto r = bridge.evaluateDocument("X = (description) = 100 + 200");
        bool ok = r.size() == 1 && r[0].ok && r[0].hasNumericValue
                  && std::abs(r[0].numericValue - 300.0) < 0.001;
        check("labeled assignment: X = (description) = 100 + 200 gives 300",
              ok, r.size() >= 1 ? r[0].result : "size<1", "300");
    }
    {
        // With places=0, integers show without decimal point.
        auto results = bridge.evaluateDocument("200 + 0");
        bool ok = results.size() == 1 && results[0].ok && results[0].result == "200";
        check("places=0: 200+0 shows as \"200\" (no decimal point)", ok,
              results.size() >= 1 ? results[0].result : "size<1", "200");
    }

    // ── Empty and comment lines ───────────────────────────────────────────────
    {
        auto results = bridge.evaluateDocument("// comment\n1 + 1");
        bool ok = results.size() == 2
               && results[0].ok && results[0].result.isEmpty()
               && results[1].ok && results[1].result == "2";
        check("comment line returns empty result", ok,
              results.size() >= 2 ? results[1].result : "size<2", "2");
    }
    {
        auto results = bridge.evaluateDocument("# hash comment\n3 + 3");
        bool ok = results.size() == 2
               && results[0].ok && results[0].result.isEmpty()
               && results[1].ok && results[1].result == "6";
        check("# comment line returns empty result", ok,
              results.size() >= 2 ? results[1].result : "size<2", "6");
    }
    {
        auto results = bridge.evaluateDocument("\n2 + 2");
        bool ok = results.size() == 2
               && results[0].ok && results[0].result.isEmpty()
               && results[1].ok && results[1].result == "4";
        check("empty line returns empty result", ok,
              results.size() >= 2 ? results[1].result : "size<2", "4");
    }

    // ── /help command ─────────────────────────────────────────────────────────
    {
        auto results = bridge.evaluateDocument("/help");
        // /help is handled at DocumentModel level; qalcbridge just evaluates it.
        // It will either fail or return a non-critical result — don't assert on value.
        check("/help line does not crash", results.size() >= 1, "ok", "no crash");
    }

    // ── Date/time keywords ───────────────────────────────────────────────────
    {
        auto r = eval("time");
        check("time returns current time", r.ok && !r.result.isEmpty(),
              r.result, "HH:mm:ss");
    }
    {
        auto r = eval("now");
        check("now returns current date and time", r.ok && r.result.contains(' '),
              r.result, "yyyy-MM-dd HH:mm:ss");
    }
    {
        auto r = eval("time + 60 min");
        const bool isTime = r.ok && r.result.length() == 8
                         && r.result[2] == ':' && r.result[5] == ':';
        check("time + 60 min returns HH:mm:ss", isTime, r.result, "HH:mm:ss");
    }
    {
        auto r = eval("time - 30 s");
        const bool isTime = r.ok && r.result.length() == 8
                         && r.result[2] == ':' && r.result[5] == ':';
        check("time - 30 s returns HH:mm:ss", isTime, r.result, "HH:mm:ss");
    }
    {
        auto r = eval("time + 2 h");
        const bool isTime = r.ok && r.result.length() == 8
                         && r.result[2] == ':' && r.result[5] == ':';
        check("time + 2 h returns HH:mm:ss", isTime, r.result, "HH:mm:ss");
    }
    {
        // Named-date arithmetic: today ± N days/weeks/months/years → DD.MM.YYYY
        auto r = eval("today + 2 days");
        const QString expected = QDate::currentDate().addDays(2).toString("dd.MM.yyyy");
        check("today + 2 days returns dd.MM.yyyy",
              r.ok && r.result == expected, r.result, expected.toUtf8().constData());
    }
    {
        auto r = eval("today - 1 week");
        const QString expected = QDate::currentDate().addDays(-7).toString("dd.MM.yyyy");
        check("today - 1 week returns dd.MM.yyyy",
              r.ok && r.result == expected, r.result, expected.toUtf8().constData());
    }
    {
        auto r = eval("now + 3 months");
        const QString expected = QDate::currentDate().addMonths(3).toString("dd.MM.yyyy");
        check("now + 3 months returns dd.MM.yyyy",
              r.ok && r.result == expected, r.result, expected.toUtf8().constData());
    }
    {
        auto r = eval("now + 2 days");
        const QString expected = QDate::currentDate().addDays(2).toString("dd.MM.yyyy");
        check("now + 2 days returns dd.MM.yyyy",
              r.ok && r.result == expected, r.result, expected.toUtf8().constData());
    }
    {
        auto r = eval("tomorrow + 5 days");
        const QString expected = QDate::currentDate().addDays(6).toString("dd.MM.yyyy");
        check("tomorrow + 5 days returns dd.MM.yyyy",
              r.ok && r.result == expected, r.result, expected.toUtf8().constData());
    }
    {
        auto r = eval("yesterday - 2 weeks");
        const QString expected = QDate::currentDate().addDays(-1 - 14).toString("dd.MM.yyyy");
        check("yesterday - 2 weeks returns dd.MM.yyyy",
              r.ok && r.result == expected, r.result, expected.toUtf8().constData());
    }
    {
        auto r = eval("today + 1 year");
        const QString expected = QDate::currentDate().addYears(1).toString("dd.MM.yyyy");
        check("today + 1 year returns dd.MM.yyyy",
              r.ok && r.result == expected, r.result, expected.toUtf8().constData());
    }
    {
        const QString date = QDate::currentDate().addYears(-2).addDays(-5).toString("dd.MM.yyyy");
        auto r = eval(QStringLiteral("today - %1").arg(date));
        check("today minus date returns detailed English span",
              r.ok && r.result == "2 years and 5 days; 735 days.",
              r.result, "2 years and 5 days; 735 days.");
    }
    {
        auto r = eval("01.01.2000 - 02.05.2026");
        const QString expected = QStringLiteral("26 years, 4 months and 1 day; %1 days.")
            .arg(QLocale(QLocale::English, QLocale::UnitedStates).toString(QDate(2000, 1, 1).daysTo(QDate(2026, 5, 2))));
        check("date minus date returns detailed English span",
              r.ok && r.result == expected,
              r.result, expected.toUtf8().constData());
    }
    {
        auto r = eval("01.02.2012 - today");
        const bool ok = r.ok
                     && !r.result.startsWith('-')
                     && !r.result.contains("excluding")
                     && r.result.contains(';')
                     && r.result.endsWith("days.");
        check("date minus today returns compact absolute span",
              ok, r.result, "compact positive date span");
    }
    {
        auto r = eval("01.01.2000 + 25 years");
        check("date plus years returns date",
              r.ok && r.result == "01.01.2025",
              r.result, "01.01.2025");
    }
    // ── 2-digit year input (DD.MM.YY → 2000s) ────────────────────────────────
    {
        auto r = eval("01.01.00 + 25 years");
        check("2-digit year 00 → 2000: date plus 25 years = 01.01.2025",
              r.ok && r.result == "01.01.2025",
              r.result, "01.01.2025");
    }
    {
        auto r = eval("01.01.26 - 01.01.25");
        check("2-digit year: 01.01.26 - 01.01.25 returns 1 year span",
              r.ok && r.result.contains("1 year"),
              r.result, "contains '1 year'");
    }
    {
        auto r = eval("05.03.26 + 1 month");
        check("2-digit year: 05.03.26 + 1 month = 05.04.2026",
              r.ok && r.result == "05.04.2026",
              r.result, "05.04.2026");
    }
    {
        auto r = eval("05/03/26 + 1 day");
        check("2-digit year slash separator: 05/03/26 + 1 day = 06.03.2026",
              r.ok && r.result == "06.03.2026",
              r.result, "06.03.2026");
    }
    {
        auto r = eval("05-03-26 + 1 year");
        check("2-digit year dash separator: 05-03-26 + 1 year = 05.03.2027",
              r.ok && r.result == "05.03.2027",
              r.result, "05.03.2027");
    }
    {
        auto r = eval("today - 01.01.2000");
        check("today is highlighted as an operator",
              r.highlightedHtml.contains("#ffd35a") && r.highlightedHtml.contains("today"),
              r.highlightedHtml, "highlighted today");
    }

    // ── Unit conversion ───────────────────────────────────────────────────────
    // Results include the target unit (e.g. "1,000 m"), which is correct behavior.
    {
        auto r = eval("1 km to m");
        check("1 km to m contains 1,000", r.ok && r.result.startsWith(QLocale().toString(1000)), r.result, "1,000 m");
    }
    {
        auto r = eval("1 hour to minutes");
        check("1 hour to minutes contains 60", r.ok && r.result.startsWith("60"), r.result, "60 min");
    }
    {
        auto r = eval("100 cm to m");
        check("100 cm to m contains 1", r.ok && r.result.startsWith("1"), r.result, "1 m");
    }
    {
        auto r = eval("1 kg to g");
        check("1 kg to g contains 1,000", r.ok && r.result.startsWith(QLocale().toString(1000)), r.result, "1,000 g");
    }

    // ── Temperature conversion ────────────────────────────────────────────────
    bridge.setDecimalPlaces(2);
    {
        auto r = eval("100 C to F");
        check("100 C to F = 212 °F", r.ok && r.result == "212 °F", r.result, "212 °F");
    }
    {
        auto r = eval("212 F to C");
        check("212 F to C = 100 °C", r.ok && r.result == "100 °C", r.result, "100 °C");
    }
    {
        auto r = eval("0 C to K");
        check("0 C to K = 273.15 K", r.ok && r.result == "273.15 K", r.result, "273.15 K");
    }
    {
        auto r = eval("273.15 K to C");
        check("273.15 K to C = 0 °C", r.ok && r.result == "0 °C", r.result, "0 °C");
    }
    {
        auto r = eval("32 F to K");
        check("32 F to K = 273.15 K", r.ok && r.result == "273.15 K", r.result, "273.15 K");
    }
    {
        auto r = eval("373.15 K to F");
        check("373.15 K to F = 212 °F", r.ok && r.result == "212 °F", r.result, "212 °F");
    }
    {
        // With ° prefix — same result
        auto r = eval("100 °C to F");
        check("100 °C to F (with degree symbol) = 212 °F", r.ok && r.result == "212 °F", r.result, "212 °F");
    }
    {
        // Physically impossible: below absolute zero in Kelvin → must not return a result
        auto r = eval("-300 K to C");
        check("-300 K to C is physically impossible, must not produce result",
              !r.ok || r.result.isEmpty(), r.result, "empty/error");
    }
    {
        // Exactly absolute zero: 0 K = -273.15 °C — must succeed
        auto r = eval("0 K to C");
        check("0 K to C = -273.15 °C (absolute zero boundary)",
              r.ok && r.result == "-273.15 °C", r.result, "-273.15 °C");
    }
    {
        // 1 K above absolute zero: must succeed
        auto r = eval("1 K to C");
        check("1 K to C = -272.15 °C (just above absolute zero)",
              r.ok && r.result == "-272.15 °C", r.result, "-272.15 °C");
    }
    bridge.setDecimalPlaces(0);

    // ── Currency preprocessing (lowercase) ───────────────────────────────────
    {
        auto r = eval("100 usd to USD");
        check("lowercase 'usd' preprocessed", r.ok, r.result, "(non-empty)");
    }
    {
        auto r = eval("500 AED to USD");
        check("Frankfurter fiat conversion uses injected USD rates",
              r.ok && r.result == "USD 125" && r.hasNumericValue && r.numericValue == 125.0 && r.totalKey == "USD",
              QString("%1 (%2)").arg(r.result, QString::number(r.numericValue)), "USD 125");
    }
    {
        // Arithmetic after a conversion applies to the converted amount; a plain
        // number counts in the target currency (2100 EUR = 10,500 AED at fixture rates).
        struct Case { const char *expr; const char *text; double value; };
        const Case cases[] = {
            {"2100 EUR to AED +150",      "AED 10,650", 10650.0},
            {"2100 EUR to AED - 150 USD", "AED 9,900",  9900.0},
            {"2100 EUR to AED * 2",       "AED 21,000", 21000.0},
            {"2100 EUR to AED + 10%",     "AED 11,550", 11550.0},
            {"(2100 EUR to AED) + 150",   "AED 10,650", 10650.0},
        };
        for (const Case &c : cases) {
            auto r = eval(c.expr);
            check(qPrintable(QStringLiteral("conversion then arithmetic: %1").arg(c.expr)),
                  r.ok && r.result == c.text && r.hasNumericValue
                      && qAbs(r.numericValue - c.value) < 1e-6 && r.totalKey == "AED",
                  QString("%1 (%2, %3)").arg(r.result, QString::number(r.numericValue), r.totalKey), c.text);
        }
    }
    {
        // The same for units and temperatures: the tail applies to the converted amount.
        struct Case { const char *expr; const char *text; double value; const char *key; };
        const Case cases[] = {
            {"1 km to m + 5",        "1,005 m",  1005.0, "m"},
            {"1 km to m * 2",        "2,000 m",  2000.0, "m"},
            {"1 km to m + 10%",      "1,100 m",  1100.0, "m"},
            {"(1 km to m) + 5",      "1,005 m",  1005.0, "m"},
            {"60 km/h to m/s + 1",   "18 m/s",   17.6666666667, nullptr},
            {"-40 C to F * 2",       "-80 °F",   -80.0,  nullptr},
        };
        for (const Case &c : cases) {
            auto r = eval(c.expr);
            check(qPrintable(QStringLiteral("unit conversion then arithmetic: %1").arg(c.expr)),
                  r.ok && r.result == QString::fromUtf8(c.text) && r.hasNumericValue
                      && (c.key ? r.totalKey == c.key && qAbs(r.numericValue - c.value) < 1e-6 : true),
                  QString("%1 (%2, %3)").arg(r.result, QString::number(r.numericValue), r.totalKey), c.text);
        }
        // Compound tails, other currencies and variables in the tail, precision.
        struct Money { const char *expr; const char *text; double value; const char *key; };
        const Money money[] = {
            {"100 USD to EUR * 2 + 5",              "EUR 165", 165.0,  "EUR"},
            {"100 USD to EUR + 5 * 2",              "EUR 90",  90.0,   "EUR"},
            {"100 USD to EUR * -2",                 "EUR -160", -160.0, "EUR"},
            {"100 USD to EUR - (5 USD)",            "EUR 76",  76.0,   "EUR"},
            {"100 USD to EUR + 5 to AED",           "AED 425", 425.0,  "AED"},
            {"0.0123456 JPY to BTC * 1000000000",   "BTC 2",   2.47,   "BTC"},
        };
        for (const Money &c : money) {
            auto r = eval(c.expr);
            check(qPrintable(QStringLiteral("currency conversion then arithmetic: %1").arg(c.expr)),
                  r.ok && r.result == c.text && r.hasNumericValue
                      && qAbs(r.numericValue - c.value) < 0.5 && r.totalKey == c.key,
                  QString("%1 (%2, %3)").arg(r.result, QString::number(r.numericValue), r.totalKey), c.text);
        }
        {
            // A converted amount assigned with "*" keeps its currency for later lines.
            auto r = bridge.evaluateDocument("B = 100 USD to EUR * 2\nB to AED\nB + 1 USD");
            check("assignment of conversion * n keeps the currency",
                  r.size() == 3 && r[0].result == "EUR 160" && r[1].result == "AED 800" && r[2].result == "USD 201",
                  r.size() == 3 ? r[0].result + " | " + r[1].result + " | " + r[2].result : QString(),
                  "EUR 160 | AED 800 | USD 201");
        }
        {
            auto r = bridge.evaluateDocument("rate = 1.5\n1 km to m * rate\n100 USD to EUR * rate");
            check("conversion then arithmetic with a variable in the tail",
                  r.size() == 3 && r[1].result == "1,500 m" && r[2].result == "EUR 120",
                  r.size() == 3 ? r[1].result + " | " + r[2].result : QString(), "1,500 m | EUR 120");
        }
        {
            // Units with an offset must not be scaled as a ratio; an incompatible unit stays untouched.
            auto named = eval("20 celsius to fahrenheit + 5");
            check("named temperature units: tail applies to the converted degrees",
                  named.ok && named.hasNumericValue && qAbs(named.numericValue - 73.0) < 1e-6,
                  named.result, "73 oF");
            auto spaced = eval("1 km to m*2 + 5");
            check("'*2' written without spaces is arithmetic, not part of the unit",
                  spaced.ok && spaced.result == "2,005 m", spaced.result, "2,005 m");
            auto chained = eval("1 km to m + 5 to cm");
            check("a final conversion applies to the whole line",
                  chained.ok && chained.result == "100,500 cm", chained.result, "100,500 cm");
            auto exact = eval("1/3 km to m * 3");
            check("unit arithmetic stays exact", exact.ok && exact.result == "1,000 m", exact.result, "1,000 m");
        }
        {
            auto sum = eval("100 USD to EUR + 1 USD to EUR + 1 USD to EUR + 1 USD to EUR");
            check("several conversions to the same currency add up",
                  sum.ok && sum.result == "EUR 82" && qAbs(sum.numericValue - 82.4) < 0.5, sum.result, "EUR 82");
            // A typo in the tail must not produce a confident number.
            auto typo = eval("100 USD to EUR + 5 5");
            check("malformed tail is not evaluated as a number",
                  typo.result != "EUR 135" && typo.result != "EUR 85", typo.result, "not EUR 135");
            auto names = bridge.evaluateDocument("tax = 10 EUR\ntax rate = 2\n100 USD to EUR + tax * tax rate");
            check("currency variable that prefixes a multi-word variable",
                  names.size() == 3 && names[2].result == "EUR 100",
                  names.size() == 3 ? names[2].result : QString(), "EUR 100");
        }
        {
            // Conversions inside a line, several conversions, plain numbers next to units.
            struct Case { const char *expr; const char *text; };
            const Case inside[] = {
                {"2 * (3 km to m) + 1",              "6,001 m"},
                {"(1 km to m) + (2 km to m)",        "3,000 m"},
                {"1 km to m + 1 km to m + 5",        "2,005 m"},
                {"1 km to m + 5 cm + 3",             "1,003 m"},
                {"5 ft + 3 in to cm + 1",            "161 cm"},
                {"2 * (100 USD to EUR) + 1",         "EUR 161"},
                {"5 + (100 USD to EUR) + (10 GBP to EUR)", "EUR 97"},
                {"255 to hex",                       "0xFF"},
                {"255 to hex + 1",                   "0x100"},
                {"10 in bin",                        "0b1010"},
            };
            for (const Case &c : inside) {
                auto r = eval(c.expr);
                check(qPrintable(QStringLiteral("conversion inside a line: %1").arg(c.expr)),
                      r.ok && r.result == c.text, r.result, c.text);
            }
            auto ratio = eval("(1 km to m) / (2 km to m) + 1");
            check("a ratio of two converted quantities stays a plain number",
                  ratio.ok && ratio.result == "2" && qAbs(ratio.numericValue - 1.5) < 1e-9, ratio.result, "2 (1.5)");
            auto assigned = bridge.evaluateDocument("h = 255 to hex\nh + 1\nbin = 3\n5 + bin");
            check("number base on the right side of an assignment; a variable named bin keeps working",
                  assigned.size() == 4 && assigned[0].result == "0xFF" && assigned[1].result == "256"
                      && assigned[3].result == "8",
                  assigned.size() == 4 ? assigned[0].result + " | " + assigned[1].result + " | " + assigned[3].result : QString(),
                  "0xFF | 256 | 8");
            auto negative = eval("-90 min to h");
            check("negative mixed-unit display exposes the real value",
                  negative.ok && negative.hasNumericValue && qAbs(negative.numericValue + 1.5) < 1e-9,
                  QString("%1 (%2)").arg(negative.result, QString::number(negative.numericValue)), "-1 h - 30 min (-1.5)");
            bridge.setDecimalPlaces(2);
            auto temps = bridge.evaluateDocument(
                "c = 100 F to C\nc to F\nc to K\nc * 2\nd = c to F\nd to K\nc = 5\nc + 1\n2 * (100 F to C)\n(100 F to C) + (50 F to C)");
            const QStringList tempsExpected = {"37.78 °C", "100 °F", "310.93 K", "75.56 °C", "100 °F", "310.93 K",
                                               "5", "6", "75.56 °C", "47.78 °C"};
            QStringList tempsGot;
            for (const auto &line : temps)
                tempsGot << line.result;
            check("a variable keeps its temperature scale; temperature brackets inside a line",
                  tempsGot == tempsExpected, tempsGot.join(" | "),
                  "37.78 °C | 100 °F | 310.93 K | 75.56 °C | 100 °F | 310.93 K | 5 | 6 | 75.56 °C | 47.78 °C");
            auto scaleNamed = bridge.evaluateDocument("C = 100 F to C\n100 C to F\n100  C to F\n100\tC to F\nC to F");
            check("a temperature variable named like a scale leaves literal conversions alone, whatever the spacing",
                  scaleNamed.size() == 5 && scaleNamed[1].result == "212 °F" && scaleNamed[2].result == "212 °F"
                      && scaleNamed[3].result == "212 °F" && scaleNamed[4].result == "100 °F",
                  scaleNamed.size() == 5 ? scaleNamed[1].result + " | " + scaleNamed[2].result + " | "
                                               + scaleNamed[3].result + " | " + scaleNamed[4].result
                                         : QString(),
                  "212 °F | 212 °F | 212 °F | 100 °F");
            auto shadow = bridge.evaluateDocument("h = 5\nm = 4\nh * m\n90 minutes to hours\n60 km/h to m/s\n5 km to m");
            check("a variable named like a unit leaves the unit usable where only a unit fits",
                  shadow.size() == 6 && shadow[2].result == "20" && shadow[3].result == "1.5 h"
                      && shadow[4].result == "16.67 m/s" && shadow[5].result == "5,000 m",
                  shadow.size() == 6 ? shadow[2].result + " | " + shadow[3].result + " | " + shadow[4].result + " | " + shadow[5].result : QString(),
                  "20 | 1.5 h | 16.67 m/s | 5,000 m");
            auto innerTail = eval("2 * (3 km to m + 1) + 1");
            check("arithmetic after a conversion inside a bracket",
                  innerTail.ok && innerTail.result == "6,003 m", innerTail.result, "6,003 m");
            auto innerMoney = eval("2 * (100 USD to EUR + 5) + 1");
            check("arithmetic after a currency conversion inside a bracket",
                  innerMoney.ok && innerMoney.result == "EUR 171", innerMoney.result, "EUR 171");
            auto inches = eval("1 km to m + 5 in");
            check("a line may end in inches",
                  inches.ok && inches.result == "1,000.13 m", inches.result, "1,000.13 m");
            bridge.setDecimalPlaces(0);
            auto typo = eval("1 km to m + 5 5");
            check("malformed unit tail is not evaluated as a number", typo.result != "1,055 m", typo.result, "not 1,055 m");
        }
        {
            // Single-letter temperatures on the right side of an assignment.
            auto r = bridge.evaluateDocument("c = 100 F to C + 5\nc * 2\nz = -300 K to C");
            check("temperature conversion in an assignment",
                  r.size() == 3 && r[0].ok && r[0].result == QString::fromUtf8("43 °C")
                      && r[1].ok && qAbs(r[1].numericValue - 85.5555555556) < 1e-6 && !r[2].ok,
                  r.size() == 3 ? r[0].result + " | " + r[1].result + " | " + r[2].error : QString(),
                  "43 °C | 86 | below absolute zero");
        }
        {
            // The footer value of results printed with mixed units or in scientific notation.
            auto mixed = eval("90 minutes to hours");
            check("mixed-unit display exposes the amount in the target unit",
                  mixed.ok && mixed.hasNumericValue && qAbs(mixed.numericValue - 1.5) < 1e-9,
                  QString("%1 (%2)").arg(mixed.result, QString::number(mixed.numericValue)), "1 h + 30 min (1.5)");
            bridge.setDecimalPlaces(2);   // scientific notation is never used at 0 decimals
            auto tiny = eval("0.004 BTC");
            bridge.setDecimalPlaces(0);
            check("scientific notation display exposes the real value",
                  tiny.ok && tiny.result == "BTC 4e-3" && tiny.hasNumericValue && qAbs(tiny.numericValue - 0.004) < 1e-12,
                  QString("%1 (%2)").arg(tiny.result, QString::number(tiny.numericValue)), "BTC 4e-3 (0.004)");
        }
        auto untouched = eval("60 km/h to m/s");
        check("unit conversion with '/' in the target is not split",
              untouched.ok && untouched.result == "17 m/s", untouched.result, "17 m/s");
        auto frozen = eval("-300 K to C + 1");
        check("temperature below absolute zero stays an error with a tail", !frozen.ok, frozen.result, "error");
    }
    {
        // No conversion word, libqalculate prints the currency itself: the row must
        // still expose its value and be keyed by the printed currency (Total footer).
        auto r = eval("USD 100 + 2%");
        check("currency percent arithmetic exposes value and USD key",
              r.ok && r.hasNumericValue && qAbs(r.numericValue - 102.0) < 1e-9 && r.totalKey == "USD",
              QString("%1 (%2, %3)").arg(r.result, QString::number(r.numericValue), r.totalKey), "USD 102 (102, USD)");
    }
    {
        auto r = eval("2 km + 3 km");
        check("unit arithmetic exposes value keyed by the printed unit",
              r.ok && r.hasNumericValue && r.numericValue == 5.0 && r.totalKey == "km",
              QString("%1 (%2, %3)").arg(r.result, QString::number(r.numericValue), r.totalKey), "5 km (5, km)");
    }
    {
        // Audit 23.12.2026 #9: money variables keep their currency and Total group.
        auto doc = bridge.evaluateDocument("price = 100 EUR\nprice * 2\n10% of 100 USD\n5 + 20% of 50 EUR");
        const auto alone = bridge.evaluateDocument("price = 100 EUR");
        const bool ok = doc.size() == 4 && alone.size() == 1 && alone[0].totalKey == "EUR"
            // used below: its own line leaves the Total to the lines that use it
            && doc[0].totalKey.isEmpty()
            && doc[1].result == "EUR 200" && doc[1].totalKey == "EUR"
            && doc[2].result == "USD 10" && doc[2].totalKey == "USD"
            && doc[3].result == "EUR 15" && doc[3].totalKey == "EUR";
        QStringList got;
        for (const auto &r : doc) got << r.result + "/" + r.totalKey;
        check("money variables and percent of money keep their currency (#9)", ok, got.join(" | "),
              "EUR 100/ | EUR 200/EUR | USD 10/USD | EUR 15/EUR");
    }
    {
        // Text labels (owner, 23.12.2026: "as in Numi"): unknown words before the
        // first number are a label; inside an expression they stay an error.
        auto doc = bridge.evaluateDocument(
            "rent 500\nRent: 500\nfood 300 EUR\ncar insurance 120\n5 rent 3\n500 rent\nkm 5\nprice = 4\nprice 2");
        const bool ok = doc.size() == 9
            && doc[0].ok && doc[0].hasNumericValue && doc[0].numericValue == 500.0
            && doc[1].ok && doc[1].numericValue == 500.0
            && doc[2].ok && doc[2].result == "EUR 300" && doc[2].totalKey == "EUR"
            && doc[3].ok && doc[3].numericValue == 120.0
            && !doc[4].ok && doc[4].error == "Unknown word: \"rent\""
            && !doc[5].ok && doc[5].error == "Unknown word: \"rent\""
            && doc[6].result == "5 km" && doc[6].totalKey == "km"
            && doc[8].result == "8";
        QStringList got;
        for (const auto &r : doc) got << (r.ok ? r.result + "/" + r.totalKey : r.error);
        check("text labels before a number are skipped, unknown words inside are errors", ok, got.join(" | "),
              "500 | 500 | EUR 300/EUR | 120 | Unknown word x2 | 5 km/km | 4 | 8");
    }
    {
        // Audit #5: the value behind a rounded currency result is exact.
        auto r = eval("10 EUR / 3");
        check("currency result value is not read back from the rounded text (#5)",
              r.ok && qAbs(r.numericValue - 10.0 / 3.0) < 1e-12,
              QString::number(r.numericValue, 'g', 17), "3.3333333333333335");
    }
    {
        // A date is not a quantity: no numeric value, no total key.
        auto r = eval("today + 1 day");
        check("date arithmetic carries no total key",
              r.ok && !r.hasNumericValue && r.totalKey.isEmpty(),
              QString("%1 (%2)").arg(r.result, r.totalKey), "<date> ()");
    }

    // ── Cryptocurrency conversion ───────────────────────────────────────────
    bridge.setDecimalPlaces(2); // crypto results often fractional; test with 2 places
    {
        QJsonObject rates;
        rates.insert("BTC", 50000.0);
        rates.insert("ETH", 2500.0);
        bridge.applyCryptoRates(rates);

        auto btcToEth = eval("1 BTC to ETH");
        check("1 BTC to ETH = ETH 20", btcToEth.ok && btcToEth.result == "ETH 20",
              btcToEth.result, "ETH 20");

        auto usdToEth = eval("400 USD to ETH");
        check("400 USD to ETH = ETH 0.16", usdToEth.ok && usdToEth.result == "ETH 0.16",
              usdToEth.result, "ETH 0.16");

        auto ethToUsd = eval("1 ETH to USD");
        check("1 ETH to USD = USD 2,500", ethToUsd.ok && ethToUsd.result == QStringLiteral("USD %1").arg(QLocale().toString(2500)),
              ethToUsd.result, "USD 2,500");
        check("crypto conversion exposes numeric value",
              ethToUsd.hasNumericValue && ethToUsd.numericValue == 2500.0,
              QString::number(ethToUsd.numericValue), "2500");

        auto btcToEur = eval("1 BTC to EUR");
        check("1 BTC to EUR uses Frankfurter fiat target rate",
              btcToEur.ok && btcToEur.result == QStringLiteral("EUR %1").arg(QLocale().toString(40000)) && btcToEur.hasNumericValue && btcToEur.numericValue == 40000.0,
              btcToEur.result, "EUR 40,000");

        auto btcToUah = eval("1 BTC to UAH");
        check("1 BTC to UAH supports fiat target",
              btcToUah.ok && btcToUah.result.startsWith("UAH ") && btcToUah.hasNumericValue && btcToUah.numericValue > 0.0 && btcToUah.totalKey == "UAH",
              QString("%1 (%2)").arg(btcToUah.result, QString::number(btcToUah.numericValue)),
              "UAH <number>");

        auto mixed = bridge.evaluateDocument("500 AED to USD\n1 BTC to UAH");
        bool ok = mixed.size() == 2
               && mixed[0].ok && mixed[0].hasNumericValue && mixed[0].numericValue > 0.0
               && mixed[1].ok && mixed[1].hasNumericValue && mixed[1].numericValue > 0.0;
        check("mixed fiat and crypto conversion rows expose numeric values",
              ok,
              mixed.size() >= 2
                ? QString("%1 + %2").arg(QString::number(mixed[0].numericValue),
                                         QString::number(mixed[1].numericValue))
                : "size<2",
              "two numeric conversion rows");

        // ── Scientific notation in currency expressions ───────────────────────
        // rates: BTC=50000 USD, ETH=2500 USD, EUR=1.25 USD. decimalPlaces=2.
        {
            // 0.001 BTC * 50000 USD/BTC = 50 USD
            auto r = eval("1e-3 BTC to USD");
            check("1e-3 BTC to USD = USD 50 (scientific notation)",
                  r.ok && r.result == "USD 50", r.result, "USD 50");
        }
        {
            // uppercase E: 100 BTC * 50000 = 5,000,000 USD
            const QString expected = QStringLiteral("USD %1").arg(QLocale().toString(5000000));
            auto r = eval("1E2 BTC to USD");
            check("1E2 BTC to USD (uppercase E) = USD 5,000,000",
                  r.ok && r.result == expected, r.result, expected.toUtf8().constData());
        }
        {
            // 150 USD / 1.25 USD/EUR = 120 EUR
            auto r = eval("1.5e2 USD to EUR");
            check("1.5e2 USD to EUR = EUR 120",
                  r.ok && r.result == "EUR 120", r.result, "EUR 120");
        }
        {
            // mixed crypto: 0.001 BTC + 0.001 ETH → USD (default currency)
            // 0.001 * 50000 + 0.001 * 2500 = 50 + 2.5 = 52.5 USD
            auto r = eval("1e-3 BTC + 1e-3 ETH");
            check("1e-3 BTC + 1e-3 ETH = USD 52.5 (scientific notation, mixed crypto)",
                  r.ok && r.result == "USD 52.5", r.result, "USD 52.5");
        }
        {
            // subtraction: 1e-3 BTC - 1e-4 BTC = 0.0009 BTC = 45 USD
            auto r = eval("1e-3 BTC - 1e-4 BTC to USD");
            check("1e-3 BTC - 1e-4 BTC to USD = USD 45",
                  r.ok && r.result == "USD 45", r.result, "USD 45");
        }
    }
    bridge.setDecimalPlaces(3); // switch to 3 places for math functions with irrational results

    // ── Math functions ────────────────────────────────────────────────────────
    {
        auto r = eval("sqrt(9)");
        check("sqrt(9) = 3", r.ok && r.result == "3", r.result, "3");
    }
    {
        auto r = eval("sqrt(2)");
        check("sqrt(2) has decimals", r.ok && r.result.startsWith("1."), r.result, "1.414...");
    }
    {
        auto r = eval("abs(-5)");
        check("abs(-5) = 5", r.ok && r.result == "5", r.result, "5");
    }
    bridge.setDecimalPlaces(0); // reset

    // ── Total across multiple lines ───────────────────────────────────────────
    {
        auto results = bridge.evaluateDocument("100\n200\n300");
        bool ok = results.size() == 3
               && results[0].result == "100"
               && results[1].result == "200"
               && results[2].result == "300";
        check("multi-line numeric results", ok,
              results.size() >= 3 ? results[2].result : "size<3", "300");
    }

    // ── Large numbers ─────────────────────────────────────────────────────────
    {
        auto r = eval("1000000 + 1");
        check("1,000,000 + 1 = 1,000,001", r.ok && r.result == QLocale().toString(1000001), r.result, "1,000,001");
    }
    {
        auto r = eval("999 * 999");
        check("999 * 999 = 998,001", r.ok && r.result == QLocale().toString(998001), r.result, "998,001");
    }

    // ── Negative numbers ─────────────────────────────────────────────────────
    {
        auto r = eval("-5 + 3");
        check("-5 + 3 = -2", r.ok && r.result == "-2", r.result, "-2");
    }
    {
        auto r = eval("0 - 7");
        check("0 - 7 = -7", r.ok && r.result == "-7", r.result, "-7");
    }

    // ── Completion ────────────────────────────────────────────────────────────
    {
        QString c = bridge.getCompletion("kil");
        check("completion 'kil' starts with 'kil'",
              c.toLower().startsWith("kil"), c, "kil...");
    }
    {
        auto results = bridge.evaluateDocument("m = 10\n5 m");
        // We now ALLOW shadowing units (like 'm' for meter).
        // m = 10, then 5 m = 50.
        bool ok = results.size() == 2 && results[0].ok && results[1].ok && results[1].result == "50";
        check("assignment to unit name 'm' is now allowed (shadowing)", ok,
              results.size() >= 2 ? results[1].result : "no results", "50");
    }
    {
        bridge.setDecimalPlaces(1); // 0.5 needs at least 1 decimal place to display correctly
        auto results = bridge.evaluateDocument("2 : 4");
        check("colon division support (2 : 4 = 0.5)",
              results.size() == 1 && results[0].result == "0.5", results.size() >= 1 ? results[0].result : "error", "0.5");
        bridge.setDecimalPlaces(0);
    }
    {
        auto results = bridge.evaluateDocument("asdasdasd");
        QString actual = results.isEmpty() ? "empty list" : (results[0].ok ? results[0].result : "Error: " + results[0].error);
        if (actual.isEmpty()) actual = "empty";
        check("ignore pure text junk",
              results.size() == 1 && results[0].result.isEmpty() && results[0].ok, actual, "empty");
    }
    {
        auto results = bridge.evaluateDocument("500.42 , 599 58");
        check("reject vector/list input with an explained Error",
              results.size() == 1 && !results[0].ok && results[0].error.contains("Vectors"),
              results.size() == 1 ? (results[0].ok ? "result shown" : results[0].error) : "no result",
              "Vectors and matrices are not supported");
    }
    {
        auto results = bridge.evaluateDocument("/helpjunk");
        check("ignore invalid /help commands",
              results.size() == 1 && results[0].result.isEmpty() && results[0].ok, "junk shown", "empty");
    }
    {
        bridge.setDecimalPlaces(3); // need 3 places to preserve the .414 part
        auto results = bridge.evaluateDocument("7,486,332.414 + 1");
        check("robust thousands separator removal",
              results.size() == 1 && results[0].result == QLocale().toString(7486333.414, 'f', 3),
              results.size() >= 1 ? results[0].result : "error", "7,486,333.414");
        bridge.setDecimalPlaces(0);
    }
    {
        auto results = bridge.evaluateDocument("UAH 22045 - 600");
        const QString expected = QStringLiteral("UAH %1").arg(QLocale().toString(21445));
        check("Numi-style unit propagation (UAH 22045 - 600)",
              results.size() == 1 && results[0].result == expected,
              results.size() >= 1 ? results[0].result : "error", expected.toUtf8().constData());
    }
    {
        // Mixed currencies now output in the default currency (USD by default).
        // 500 EUR * 1.25 USD/EUR - 100 USD = 625 - 100 = 525 USD
        // uses places=0 so result is "USD 525" without decimal point
        bridge.setDecimalPlaces(0);
        auto results = bridge.evaluateDocument("500 EUR - 100 USD");
        check("cross-currency uses default currency as output",
              results.size() == 1 && results[0].result == "USD 525",
              results.size() >= 1 ? results[0].result : "error", "USD 525");
    }
    {
        // Explicit "to CURR" still overrides default currency.
        // 500 EUR - 100 USD → EUR: 500 - 100/1.25 = 500 - 80 = 420 EUR
        auto results = bridge.evaluateDocument("500 EUR - 100 USD to EUR");
        check("explicit to EUR overrides default currency in mixed expression",
              results.size() == 1 && results[0].result == "EUR 420",
              results.size() >= 1 ? results[0].result : "error", "EUR 420");
    }

    // ── getCompletions ────────────────────────────────────────────────────────
    // getCompletions(lineContext) returns user-defined variables and keywords
    // matching the current word (text after the last operator on the line).
    // Format: "name\tvalue" — tab separates name from last computed value.
    {
        // Keyword "today" matches prefix "tod"
        auto list = bridge.getCompletions("tod");
        check("getCompletions 'tod' matches keyword 'today'",
              !list.isEmpty() && list[0].section('\t', 0, 0) == "today",
              list.isEmpty() ? "empty" : list[0].section('\t', 0, 0), "today");
    }
    {
        // "to" matches both "today" and "tomorrow" — at least 2 results
        auto list = bridge.getCompletions("to");
        check("getCompletions 'to' returns multiple keyword results",
              list.size() >= 2, QString::number(list.size()), ">=2");
    }
    {
        // All names returned must actually start with the queried prefix
        auto list = bridge.getCompletions("to");
        bool allMatch = !list.isEmpty() && std::all_of(list.cbegin(), list.cend(),
            [](const QString &s) { return s.section('\t', 0, 0).toLower().startsWith("to"); });
        check("getCompletions results all start with the query prefix",
              allMatch, allMatch ? QString("ok (%1 items)").arg(list.size()) : list.join(", "),
              "all start with 'to'");
    }
    {
        // User-defined variable appears in completions after evaluateDocument
        bridge.evaluateDocument("myvar = 42");
        auto list = bridge.getCompletions("myv");
        check("getCompletions finds user-defined variable 'myvar'",
              !list.isEmpty() && list[0].section('\t', 0, 0) == "myvar",
              list.isEmpty() ? "empty" : list[0].section('\t', 0, 0), "myvar");
    }
    {
        // Result includes value after tab separator
        auto list = bridge.getCompletions("myv");
        check("getCompletions result includes value after tab",
              !list.isEmpty() && list[0].contains('\t'),
              list.isEmpty() ? "no results" : list[0], "myvar\\t<value>");
    }
    {
        // Case-insensitive prefix match for user variable
        auto list = bridge.getCompletions("MYV");
        check("getCompletions case-insensitive match for user variable",
              !list.isEmpty() && list[0].section('\t', 0, 0).compare("myvar", Qt::CaseInsensitive) == 0,
              list.isEmpty() ? "empty" : list[0].section('\t', 0, 0), "myvar");
    }
    {
        // Prefix extracted from line context: text after the last separator
        auto list = bridge.getCompletions("100 + myv");
        check("getCompletions extracts prefix after '+' separator",
              !list.isEmpty() && list[0].section('\t', 0, 0) == "myvar",
              list.isEmpty() ? "empty" : list[0].section('\t', 0, 0), "myvar");
    }
    {
        // "today - 30 da": separator is '-', after it " 30 da" → last word = "da" → matches "days"
        auto list = bridge.getCompletions("today - 30 da");
        check("getCompletions extracts last word 'da' from 'today - 30 da'",
              !list.isEmpty() && list[0].section('\t', 0, 0).toLower().startsWith("da"),
              list.isEmpty() ? "empty" : list[0].section('\t', 0, 0), "days");
    }
    {
        auto list = bridge.getCompletions("xyznoexist");
        check("getCompletions no match returns empty list",
              list.isEmpty(), QString::number(list.size()), "0");
    }
    {
        auto list = bridge.getCompletions("");
        check("getCompletions empty prefix returns empty list",
              list.isEmpty(), QString::number(list.size()), "0");
    }
    {
        // Keywords (the leading group) are sorted alphabetically by name;
        // library names (units/functions) follow as separate groups.
        auto list = bridge.getCompletions("to");
        bool sorted = true;
        static const QStringList keywords = {"today", "tomorrow"};
        int keywordCount = 0;
        for (int i = 0; i < list.size(); ++i)
            if (keywords.contains(list[i].section('\t', 0, 0))) keywordCount = i + 1;
        for (int i = 1; i < keywordCount; ++i) {
            if (list[i].section('\t', 0, 0).toLower() < list[i-1].section('\t', 0, 0).toLower())
                { sorted = false; break; }
        }
        if (keywordCount != 2) sorted = false;
        check("getCompletions results sorted alphabetically",
              !list.isEmpty() && sorted,
              sorted ? QString("ok (%1 items)").arg(list.size()) : list.join(", "),
              "sorted");
    }
    {
        // Result names must not contain slashes or carets
        auto list = bridge.getCompletions("to");
        bool clean = true;
        for (const auto &item : list) {
            QString name = item.section('\t', 0, 0);
            if (name.contains('/') || name.contains('^')) { clean = false; break; }
        }
        check("getCompletions result names contain no slashes or carets",
              !list.isEmpty() && clean,
              clean ? QString("ok (%1 items)").arg(list.size()) : "bad item found",
              "no / ^");
    }
    {
        // "seconds" is now a keyword: "260 seconds" → prefix after separator = none,
        // segment = "260 seconds", lastWord = "seconds"
        auto list = bridge.getCompletions("260 seconds");
        check("getCompletions 'seconds' keyword matched in '260 seconds'",
              !list.isEmpty() && list[0].section('\t', 0, 0) == "seconds",
              list.isEmpty() ? "empty" : list[0].section('\t', 0, 0), "seconds");
    }
    {
        // "minutes" keyword
        auto list = bridge.getCompletions("30 min");
        check("getCompletions 'min' matches 'minutes' keyword",
              !list.isEmpty() && list[0].section('\t', 0, 0).startsWith("min"),
              list.isEmpty() ? "empty" : list[0].section('\t', 0, 0), "minutes");
    }
    {
        // "hours" keyword
        auto list = bridge.getCompletions("2 ho");
        check("getCompletions 'ho' matches 'hours' keyword",
              !list.isEmpty() && list[0].section('\t', 0, 0) == "hours",
              list.isEmpty() ? "empty" : list[0].section('\t', 0, 0), "hours");
    }
    {
        // Multi-word variable completion: "Что такое " (trailing space) matches
        // a variable defined as "Что такое переменная".
        bridge.evaluateDocument(QString::fromUtf8("Что такое переменная = 1000"));
        auto list = bridge.getCompletions(QString::fromUtf8("Что такое "));
        check("getCompletions matches multi-word variable on trailing-space prefix",
              !list.isEmpty() && list[0].section('\t', 0, 0) == QString::fromUtf8("Что такое переменная"),
              list.isEmpty() ? "empty" : list[0].section('\t', 0, 0),
              "Что такое переменная");
    }
    {
        // Compound unit result should have no forced .00 when places=2
        bridge.setDecimalPlaces(2);
        auto r = eval("260 seconds");
        check("260 seconds compound result has no .00 trailing zeros (places=2)",
              r.ok && !r.result.isEmpty() && !r.result.contains(".00"),
              r.result, "4 min + 20 s");
        bridge.setDecimalPlaces(0);
    }
}

#include <QSignalSpy>
#include <QTest>
#include <kconfig_version.h>

// KConfig::sync() is deprecated since KF 6.33 (syncNow()).
static void syncKConfig(KConfig &cfg)
{
#if KCONFIG_VERSION >= QT_VERSION_CHECK(6, 33, 0)
    cfg.syncNow();
#else
    cfg.sync();
#endif
}

static void runDocumentModelSuite() {
    DocumentModel model;
    QSignalSpy spy(&model, &DocumentModel::linesChanged);

    // spy must be cleared BEFORE setSource to avoid consuming the signal
    // that fires between setSource() and spy.wait().
    auto setAndWait = [&](const QString &src) {
        spy.clear();
        model.setSource(src);
        // 5 s budget; covers slow CI machines where currency/unit I/O takes > 2 s
        spy.wait(5000);
    };

    // ── DocumentModel totals ─────────────────────────────────────────────────
    {
        setAndWait("100\n200\n300");
        bool ok = model.rowCount() == 3
               && model.resultCount() == 3
               && model.errorCount() == 0
               && model.hasTotal()
               && model.total() == 600.0;
        check("DocumentModel total = 600", ok,
              QString::number(model.total()), "600");
    }
    {
        // Text labels (Numi): words before the number name the line, the amount counts.
        setAndWait("rent 500\nRent: 300\ncar insurance 120\n5 rent 3");
        bool ok = model.rowCount() == 4
               && model.resultCount() == 3
               && model.errorCount() == 1
               && model.hasTotal()
               && model.total() == 920.0;
        check("DocumentModel total counts labelled lines", ok,
              QString::number(model.total()), "920");
    }
    {
        setAndWait("1 km to m\n2 km to m");
        bool ok = model.rowCount() == 2
               && model.resultCount() == 2
               && model.errorCount() == 0
               && model.hasTotal()
               && model.total() == 3000.0;
        check("DocumentModel total includes converted unit results", ok,
              QString::number(model.total()), "3000");
    }
    {
        // Plain numbers join a single currency group: 500 AED = USD 125 (fixture rate) + 100.
        setAndWait("500 AED to USD\n100");
        bool ok = model.rowCount() == 2
               && model.resultCount() == 2
               && model.errorCount() == 0
               && model.hasTotal()
               && model.total() == 225.0;
        check("DocumentModel total: plain number joins a currency group", ok,
              model.hasTotal() ? QString::number(model.total()) : "no total", "225");
    }
    {
        // One numeric row is already a total (regression: hidden since 0.1.2).
        setAndWait("50+50+50");
        bool ok = model.rowCount() == 1
               && model.resultCount() == 1
               && model.hasTotal()
               && model.total() == 150.0;
        check("DocumentModel total for a single row", ok,
              model.hasTotal() ? QString::number(model.total()) : "no total", "150");
    }
    {
        // Currency arithmetic without a conversion word ("USD X +2%") is printed by
        // libqalculate as "USD 102"; it must still carry a value and the USD key.
        setAndWait("USD 10\nUSD 100 + 2%");
        bool ok = model.rowCount() == 2
               && model.resultCount() == 2
               && model.errorCount() == 0
               && model.hasTotal()
               && qAbs(model.total() - 112.0) < 1e-9;
        check("DocumentModel total includes currency percent arithmetic", ok,
              model.hasTotal() ? QString::number(model.total()) : "no total", "112");
    }
    {
        // Two different typed groups stay incomparable even with plain numbers present.
        setAndWait("100 EUR\n100 USD\n5");
        bool ok = model.rowCount() == 3
               && model.resultCount() == 3
               && !model.hasTotal();
        check("DocumentModel total rejects two currencies plus a plain number", ok,
              model.hasTotal() ? QString::number(model.total()) : "no total", "no total");
    }
    {
        setAndWait("500 AED to USD\n100 USD to UAH");
        bool ok = model.rowCount() == 2
               && model.resultCount() == 2
               && model.errorCount() == 0
               && !model.hasTotal();
        check("DocumentModel total rejects different currency targets", ok,
              model.hasTotal() ? QString::number(model.total()) : "no total", "no total");
    }
    {
        // The Total sums exact amounts, not the rounded text (audit 23.12.2026 #5).
        setAndWait("10 EUR / 3\n10 EUR / 3\n10 EUR / 3");
        bool ok = model.hasTotal() && qAbs(model.total() - 10.0) < 1e-9 && model.totalUnit() == "EUR";
        check("DocumentModel total of currency rows sums exact amounts (10 EUR / 3 three times = EUR 10)", ok,
              model.hasTotal() ? QString::number(model.total(), 'g', 12) + " " + model.totalUnit() : "no total", "10 EUR");
        const int places = model.decimalPlaces();
        spy.clear();
        model.setDecimalPlaces(0);   // re-evaluates the current document; wait for it
        spy.wait(5000);
        setAndWait("2/3 EUR\n2/3 EUR\n2/3 EUR");
        ok = model.hasTotal() && qAbs(model.total() - 2.0) < 1e-9;
        check("DocumentModel total at 0 decimals: three rows of 2/3 EUR total 2, not 3", ok,
              model.hasTotal() ? QString::number(model.total(), 'g', 12) : "no total", "2");
        spy.clear();
        model.setDecimalPlaces(places);
        spy.wait(5000);
    }
    {
        // Total label carries the currency or unit (#17).
        setAndWait("100 EUR\n12 * 3");
        bool ok = model.hasTotal() && model.total() == 136.0 && model.totalUnit() == "EUR";
        check("DocumentModel total names its currency", ok,
              model.hasTotal() ? QString::number(model.total()) + " " + model.totalUnit() : "no total", "136 EUR");
        setAndWait("100\n200");
        check("DocumentModel total of plain numbers has no unit", model.hasTotal() && model.totalUnit().isEmpty(),
              model.totalUnit(), "");
    }
    {
        // A variable's own line is not counted again where the variable is used (#17).
        setAndWait("price = 100\nprice * 2");
        bool ok = model.hasTotal() && model.total() == 200.0;
        check("DocumentModel total does not count an assignment twice", ok,
              model.hasTotal() ? QString::number(model.total()) : "no total", "200");
        setAndWait("rent = 1000\nfood = 300");
        ok = model.hasTotal() && model.total() == 1300.0;
        check("DocumentModel total counts assignments nobody uses", ok,
              model.hasTotal() ? QString::number(model.total()) : "no total", "1300");
    }
    {
        // Compatible units are summed in the unit of the first row (#17).
        setAndWait("5 km\n300 m");
        bool ok = model.hasTotal() && qAbs(model.total() - 5.3) < 1e-9 && model.totalUnit() == "km";
        check("DocumentModel total sums km and m in km", ok,
              model.hasTotal() ? QString::number(model.total()) + " " + model.totalUnit() : "no total", "5.3 km");
        setAndWait("5 km\n3 kg");
        check("DocumentModel total hides incompatible units", !model.hasTotal(),
              model.hasTotal() ? QString::number(model.total()) : "no total", "no total");
    }
    {
        // Mixed units no longer drop a row from the Total (#10): "1.5 h" has one amount.
        setAndWait("1 h + 30 min\n30 min");
        bool ok = model.hasTotal() && qAbs(model.total() - 120.0) < 1e-9 && model.totalUnit() == "min";
        check("DocumentModel total of time rows", ok,
              model.hasTotal() ? QString::number(model.total()) + " " + model.totalUnit() : "no total", "120 min");
    }
    {
        // Bug: "X AED to EUR" got totalKey="EUR" but "X EUR" got totalKey="number",
        // so they were treated as different dimensions and hasTotal() returned false.
        setAndWait("200 AED to EUR\n60 EUR");
        bool ok = model.rowCount() == 2
               && model.resultCount() == 2
               && model.errorCount() == 0
               && model.hasTotal();
        check("DocumentModel total: conversion-to-EUR + plain-EUR sums correctly", ok,
              model.hasTotal() ? "has total" : "no total", "has total");
    }
    {
        const QString date = QDate::currentDate().addYears(-2).addDays(-5).toString("dd.MM.yyyy");
        // The date span is text, not a quantity: only the plain row is summed.
        setAndWait(QStringLiteral("today - %1\n100").arg(date));
        bool ok = model.rowCount() == 2
               && model.resultCount() == 2
               && model.errorCount() == 0
               && model.hasTotal()
               && model.total() == 100.0;
        check("DocumentModel total ignores date span text", ok,
              model.hasTotal() ? QString::number(model.total()) : "no total", "100");
    }

    // ── History persistence behavior (details: `history` suite) ──────────────
    {
        model.setSource("1 + 1");
        model.saveSession();
        model.saveSession();

        HistoryModel *history = model.history();
        bool ok = history->totalCount() == 1
               && history->textOf(model.currentDocumentId()) == "1 + 1";
        check("DocumentModel history saves once", ok,
              QString::number(history->totalCount()), "1");

        model.newDocument();
        model.clearHistory();
        check("DocumentModel clearHistory", history->totalCount() == 0,
              QString::number(history->totalCount()), "0");
    }

    // ── Autostart desktop file ───────────────────────────────────────────────
    {
        const QString autostartDir = QStandardPaths::writableLocation(QStandardPaths::ConfigLocation) + "/autostart";
        const QString path = autostartDir + "/" NUMI_KDE_APP_ID ".desktop";
        const QString legacyPath = autostartDir + "/numi-kde.desktop";

        model.setAutostart(true);
        QString exec;
        {
            QFile f(path);
            if (f.open(QIODevice::ReadOnly | QIODevice::Text)) {
                for (const QString &line : QString::fromUtf8(f.readAll()).split('\n'))
                    if (line.startsWith("Exec=")) exec = line;
            }
        }
        bool enabled = model.autostart() && QFile::exists(path) && exec == "Exec=numi-kde --hidden";
        check("DocumentModel autostart creates XDG desktop file with relative Exec", enabled,
              QFile::exists(path) ? exec : "missing", "Exec=numi-kde --hidden");

        model.setAutostart(false);
        bool disabled = !model.autostart() && !QFile::exists(path);
        check("DocumentModel autostart removes desktop file", disabled,
              QFile::exists(path) ? "exists" : "missing", "missing");

        // <= 0.1.80 wrote ~/.config/autostart/numi-kde.desktop; migration replaces it.
        QDir().mkpath(autostartDir);
        {
            QFile legacy(legacyPath);
            QVERIFY(legacy.open(QIODevice::WriteOnly | QIODevice::Text));
            legacy.write("[Desktop Entry]\nType=Application\nExec=/usr/bin/numi-kde --hidden\n");
        }
        model.migrateLegacyState();
        bool migrated = QFile::exists(path) && !QFile::exists(legacyPath) && model.autostart();
        check("DocumentModel migrates legacy autostart entry", migrated,
              QStringLiteral("new=%1 legacy=%2").arg(QFile::exists(path)).arg(QFile::exists(legacyPath)),
              "new=1 legacy=0");
        model.setAutostart(false);
    }

    // ── /help command ────────────────────────────────────────────────────────
    {
        model.setSource("/help");
        const auto first = model.index(0, 0);
        const QString help = model.data(first, DocumentModel::ResultRole).toString();
        const QString html = model.data(first, DocumentModel::HighlightedHtmlRole).toString();
        bool ok = model.rowCount() == 1 && help.isEmpty() && html.contains("/help");
        check("DocumentModel /help returns empty result but highlighted HTML", ok,
              help, "empty result");
    }
    {
        // AED/USD are currency entities → yellow #ffd35a; "to" is a keyword → yellow #ffd35a
        const QString html = model.highlightExample("500 AED to USD");
        bool ok = html.contains("#ffd35a") && html.contains("AED")
               && html.contains("USD")   && html.contains("to");
        check("DocumentModel help examples use shared syntax highlighting", ok,
              html, "highlighted AED/USD/to in yellow");
    }

    // ── getCompletions via DocumentModel ─────────────────────────────────────
    {
        // After evaluating a doc with a variable, completion finds it
        setAndWait("myvar = 42");
        QStringList completions = model.getCompletions("myv");
        check("DocumentModel getCompletions finds user-defined variable",
              !completions.isEmpty() && completions[0].startsWith("myvar"),
              completions.isEmpty() ? "empty" : completions[0], "myvar*");
    }
    {
        // Keywords always available regardless of document content
        QStringList completions = model.getCompletions("tod");
        check("DocumentModel getCompletions finds 'today' keyword",
              !completions.isEmpty() && completions[0].startsWith("today"),
              completions.isEmpty() ? "empty" : completions[0], "today*");
    }
    {
        QStringList completions = model.getCompletions("");
        check("DocumentModel getCompletions empty prefix returns empty",
              completions.isEmpty(), QString::number(completions.size()), "0");
    }

    // ── Row-level updates instead of a model reset (audit cpu-energy #2) ─────
    {
        setAndWait("1 + 1\n2 + 2\n3 + 3");
        QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
        QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
        QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);
        QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
        setAndWait("1 + 1\n2 + 2\n3 + 4");
        const bool editOk = resets.isEmpty() && inserted.isEmpty() && removed.isEmpty() && changed.count() == 1
            && changed.first().at(0).toModelIndex().row() == 2 && changed.first().at(1).toModelIndex().row() == 2
            && model.data(model.index(2), DocumentModel::ResultRole).toString() == QStringLiteral("7");
        check("DocumentModel: editing one line signals dataChanged for that row only, no reset", editOk,
              QStringLiteral("resets=%1 changed=%2 inserted=%3 removed=%4").arg(resets.count()).arg(changed.count())
                  .arg(inserted.count()).arg(removed.count()), "resets=0 changed=1 (row 2) inserted=0 removed=0");

        resets.clear(); changed.clear();
        setAndWait("1 + 1\n2 + 2\n3 + 4\n5 * 5");
        const bool insertOk = resets.isEmpty() && inserted.count() == 1 && changed.isEmpty()
            && inserted.first().at(1).toInt() == 3 && inserted.first().at(2).toInt() == 3
            && model.rowCount() == 4 && model.data(model.index(3), DocumentModel::ResultRole).toString() == QStringLiteral("25");
        check("DocumentModel: a new line is inserted as one row", insertOk,
              QStringLiteral("resets=%1 inserted=%2 changed=%3 rows=%4").arg(resets.count()).arg(inserted.count())
                  .arg(changed.count()).arg(model.rowCount()), "resets=0 inserted=1 (row 3) changed=0 rows=4");

        resets.clear();
        setAndWait("1 + 1");
        const bool removeOk = resets.isEmpty() && removed.count() == 1 && removed.first().at(1).toInt() == 1
            && removed.first().at(2).toInt() == 3 && model.rowCount() == 1;
        check("DocumentModel: deleted lines are removed as rows", removeOk,
              QStringLiteral("resets=%1 removed=%2 rows=%3").arg(resets.count()).arg(removed.count()).arg(model.rowCount()),
              "resets=0 removed=1 (rows 1-3) rows=1");
    }

    // ── Debounce follows the cost of the last evaluation (audit cpu-energy #6) ─
    {
        auto *debounce = model.findChild<QTimer *>(QStringLiteral("evaluationDebounce"));
        setAndWait("sum(sin(x), 1, 2 * 10^4, x)");
        const int slow = debounce ? debounce->interval() : -1;
        setAndWait("1 + 2");
        const int fast = debounce ? debounce->interval() : -1;
        check("DocumentModel: debounce grows after a slow evaluation and returns to 50 ms",
              slow > 50 && slow <= 300 && fast >= 50 && fast < slow,
              QStringLiteral("slow=%1 fast=%2").arg(slow).arg(fast), "50 < slow <= 300, 50 <= fast < slow");
    }

    // ── Generation ID: rapid source changes ──────────────────────────────────
    {
        // Set source three times without waiting. The final linesChanged signal
        // must reflect "3 + 3" (= 6), not any earlier evaluation.
        if (!spy.isEmpty()) spy.clear();
        model.setSource("1 + 1");
        model.setSource("2 + 2");
        model.setSource("3 + 3");
        spy.wait(2000);
        const QString result = model.data(model.index(0), DocumentModel::ResultRole).toString();
        // Result may include decimals depending on current decimalPlaces setting (e.g. "6.000").
        check("async: rapid source changes yield result for last source",
              result.startsWith("6"), result, "6*");
    }
}

// ── EditorPane QML key handler tests ─────────────────────────────────────────
// These test that key handlers in EditorPane.qml do not accidentally consume
// events (e.g. the v0.1.48 regression where Enter never created a new line).
static void runEditorSuite() {
    MockDocumentModel mock;

    QQuickView view;
    view.setInitialProperties({{QStringLiteral("documentModel"), QVariant::fromValue(static_cast<QObject *>(&mock))}});
    view.setSource(QUrl::fromLocalFile(QStringLiteral(NUMI_KDE_QML_DIR "/EditorPane.qml")));
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    view.resize(600, 400);
    view.show();
    QTest::qWait(300);

    QQuickItem *root = view.rootObject();
    if (!root || view.status() != QQuickView::Ready) {
        check("EditorPane QML loads successfully", false,
              view.errors().isEmpty() ? "null root" : view.errors().first().toString(),
              "Ready");
        return;
    }
    check("EditorPane QML loads successfully", true, "ok", "ok");

    root->forceActiveFocus();
    QTest::qWait(100);

    auto setText = [&](const QString &t) {
        root->setProperty("text", t);
        QTest::qWait(30);
        QTest::keyClick(&view, Qt::Key_End, Qt::ControlModifier);
        QTest::qWait(20);
    };

    // ── Regression: Enter must create a new line (broke in v0.1.47) ──────────
    {
        setText("2 + 2");
        QTest::keyClick(&view, Qt::Key_Return);
        QTest::qWait(60);
        QString text = root->property("text").toString();
        check("Enter key creates new line (regression: popup handler must not consume Enter)",
              text.contains('\n'),
              QString("got: \"%1\"").arg(text.left(30)), "2 + 2\\n");
    }

    // ── Multiple Enter presses each create a new line ─────────────────────────
    {
        setText("line1");
        QTest::keyClick(&view, Qt::Key_Return);
        QTest::keyClick(&view, Qt::Key_Return);
        QTest::qWait(60);
        int newlines = root->property("text").toString().count('\n');
        check("Multiple Enter presses produce multiple new lines",
              newlines >= 2, QString::number(newlines), ">=2");
    }

    // ── Tab with no completions leaves text unchanged ─────────────────────────
    {
        setText("xyznoexist");
        QString before = root->property("text").toString().trimmed();
        QTest::keyClick(&view, Qt::Key_Tab);
        QTest::qWait(60);
        QString after = root->property("text").toString().trimmed();
        check("Tab with no match leaves text unchanged",
              after == before, after, before.toUtf8().constData());
    }

    // ── Cursor blink (audit cpu-energy #1) ────────────────────────────────────
    // No endless Animation (it kept the scene graph rendering ~40 frames/s while
    // the window was open); a timer at the platform flash rate that stops when
    // the editor loses focus.
    {
        auto *textEdit = root->property("textEdit").value<QQuickItem *>();
        textEdit->forceActiveFocus();
        QTest::qWait(50);
        QList<QObject *> timers, animations;
        std::function<void(QObject *)> walk = [&](QObject *o) {
            if (QByteArray(o->metaObject()->className()).contains("QQmlTimer")) timers << o;
            if (o->inherits("QQuickAbstractAnimation") && o->property("running").toBool()) animations << o;
            for (QObject *c : o->children()) walk(c);
        };
        walk(textEdit);
        QObject *blink = timers.value(0);
        const int flash = QGuiApplication::styleHints()->cursorFlashTime();
        const bool focusedOk = animations.isEmpty() && blink
            && blink->property("interval").toInt() == flash / 2
            && blink->property("running").toBool() == (flash > 0);
        check("Cursor blinks with a platform-rate timer, no running animation", focusedOk,
              QStringLiteral("animations=%1 timer=%2 interval=%3 running=%4").arg(animations.size()).arg(blink != nullptr)
                  .arg(blink ? blink->property("interval").toInt() : -1).arg(blink && blink->property("running").toBool()),
              "animations=0, timer running at cursorFlashTime/2");
        textEdit->setFocus(false);
        QTest::qWait(50);
        const bool stopped = blink && !blink->property("running").toBool();
        check("Cursor blink stops when the editor loses focus", stopped,
              blink ? QStringLiteral("running=%1").arg(blink->property("running").toBool()) : QStringLiteral("no timer"), "running=false");
        textEdit->forceActiveFocus();
        QTest::qWait(50);
    }

    // ── Tab queries getCompletions with the current word ─────────────────────
    {
        setText("kil");
        QTest::keyClick(&view, Qt::Key_Tab);
        QTest::qWait(60);
        check("Tab key passes word prefix to getCompletions",
              mock.lastQuery().compare("kil", Qt::CaseInsensitive) == 0,
              mock.lastQuery(), "kil");
    }

    // ── Tab with single match completes without popup ─────────────────────────
    {
        setText("km");
        QTest::keyClick(&view, Qt::Key_Tab);
        QTest::qWait(60);
        check("Tab with single match queries getCompletions",
              mock.lastQuery().compare("km", Qt::CaseInsensitive) == 0,
              mock.lastQuery(), "km");
    }

    // ── Tab replaces only the current word, not the number before it ─────────
    // Regression: "200 - 30 da" + Tab → _getWordStart must return position of 'd',
    // not '3'. Without last-word fix, "30 da" was removed instead of just "da".
    {
        setText("100\n200 - 30 da");
        QTest::keyClick(&view, Qt::Key_Tab);
        QTest::qWait(80);
        QString text = root->property("text").toString();
        check("Tab with 'N WORD' pattern replaces only the word, not the number before it",
              text.startsWith("100\n") && text.contains("200 - 30 ") && !text.contains("200 - days"),
              QString("got: \"%1\"").arg(text.left(50)), "100\\n200 - 30 days");
    }

    // ── Tab on non-first line must NOT erase preceding lines ─────────────────
    // Regression: _getWordStart() returned 0 (absolute) when no separator was
    // found on the current line (sepIdx=-1 → start=sepIdx+1=0).
    // editor.remove(0, cursor) then erased the entire preceding content.
    {
        setText("100\n200\nkil");
        QTest::keyClick(&view, Qt::Key_Tab);
        QTest::qWait(80);
        QString text = root->property("text").toString();
        check("Tab completion on line 3 preserves lines 1 and 2 (regression: wordStart=0 erasure)",
              text.startsWith("100\n200\n"),
              QString("got: \"%1\"").arg(text.left(40)), "100\\n200\\n...");
    }
    {
        // Verify the completion was actually inserted on the correct line
        setText("100\n200\nkil");
        QTest::keyClick(&view, Qt::Key_Tab);
        QTest::qWait(80);
        QString text = root->property("text").toString();
        QString thirdLine = text.section('\n', 2, 2);
        check("Tab completion on line 3 inserts the completion on line 3",
              !thirdLine.isEmpty() && thirdLine != "kil",
              QString("line3: \"%1\"").arg(thirdLine), "kilogram/kilometer/kilowatt");
    }

    // ── Multi-word variable completion via trailing space ────────────────────
    // "Var name " + Tab → getCompletions returns "Var name extended\t1000"
    // → should replace the full segment "Var name " with "Var name extended"
    {
        setText("Var name ");
        QTest::keyClick(&view, Qt::Key_Tab);
        QTest::qWait(80);
        QString text = root->property("text").toString().trimmed();
        check("Tab with trailing space completes multi-word variable (replaces full segment)",
              text == "Var name extended",
              QString("got: \"%1\"").arg(text), "Var name extended");
    }

    // ── Esc key does not crash the editor ─────────────────────────────────────
    {
        setText("hello");
        QTest::keyClick(&view, Qt::Key_Escape);
        QTest::qWait(60);
        check("Esc key does not crash the editor",
              view.rootObject() != nullptr, "ok", "ok");
    }
}

// ── Main window: objects passed without context properties, accessible controls ──
// (audit 2026-12-23 kde-compat #9, #10). Loads the real Main.qml with
// setInitialProperties, as main.cpp does, and checks that every glyph button
// (– □ × ⚙ ?), the editor and the result rows carry an Accessible.name.
static QString accessibleName(QObject *item);
static void runHistoryButtonAndDrawerChecks(QObject *windowObject);

static void runMainWindowSuite() {
    MockMainModel model;
    QQmlEngine engine;
    QQmlComponent component(&engine, QUrl::fromLocalFile(QStringLiteral(NUMI_KDE_QML_DIR "/Main.qml")));
    const QVariant none = QVariant::fromValue(static_cast<QObject *>(nullptr));
    std::unique_ptr<QObject> window(component.createWithInitialProperties(
        {{QStringLiteral("documentModel"), QVariant::fromValue(static_cast<QObject *>(&model))},
         {QStringLiteral("shortcutManager"), none},
         {QStringLiteral("updateChecker"), none}}));
    if (!window) {
        const QString errors = component.errorString();
        if (errors.contains(QStringLiteral("kquickcontrols"))) {
            std::printf("  SKIP  main window: org.kde.kquickcontrols is not installed\n");
            return;
        }
        check("main window: Main.qml loads with initial properties (no context properties)", false, errors, "created");
        return;
    }
    check("main window: Main.qml loads with initial properties (no context properties)", true, "created", "created");
    QTest::qWait(100);

    QObject *content = window.get();
    QStringList missing;
    int named = 0;
    for (const char *id : {"minimizeButton", "maximizeButton", "closeButton", "settingsButton", "helpButton"}) {
        QQuickItem *button = content->findChild<QQuickItem *>(QLatin1String(id));
        const QString name = button ? accessibleName(button) : QString();
        const QString tip = button ? button->property("text").toString() : QString();
        if (!button || name.trimmed().isEmpty() || name == tip) missing << QLatin1String(id);
        else ++named;
    }
    check("main window: glyph buttons have a spoken Accessible.name, not the glyph",
          named == 5 && missing.isEmpty(), "missing: " + missing.join(", "), "missing: ");

    bool editorNamed = false;
    bool resultNamed = false;
    // View delegates have only a visual parent, so walk the item tree.
    QList<QQuickItem *> pending;
    if (auto *quickWindow = qobject_cast<QQuickWindow *>(window.get())) pending << quickWindow->contentItem();
    while (!pending.isEmpty()) {
        QQuickItem *item = pending.takeLast();
        pending << item->childItems();
        const QString name = accessibleName(item);
        if (item->inherits("QQuickTextEdit") && !name.isEmpty()) editorNamed = true;
        if (name == QStringLiteral("4")) resultNamed = true;
    }
    check("main window: the editor and the result rows have accessible names",
          editorNamed && resultNamed,
          QStringLiteral("editor=%1 result=%2").arg(editorNamed).arg(resultNamed), "editor=1 result=1");

    runHistoryButtonAndDrawerChecks(window.get());
}

// ── History button glyph and drawer closing (0.1.92 regressions) ─────────────
// The History button lost its glyph when it switched to a theme icon that did not
// resolve, and the non-interactive drawer ignored presses outside it. The window
// is rendered offscreen; NUMI_KDE_TEST_SCREENSHOTS=<dir> saves the frames.
static void saveShot(const QImage &image, const char *name) {
    const QString dir = qEnvironmentVariable("NUMI_KDE_TEST_SCREENSHOTS");
    if (!dir.isEmpty()) image.save(QDir(dir).filePath(QLatin1String(name)));
}

static int differingPixels(const QImage &image, const QRect &rect) {
    const QRect r = rect.intersected(image.rect());
    if (r.isEmpty()) return 0;
    const QRgb background = image.pixel(r.topLeft());
    int count = 0;
    for (int y = r.top(); y <= r.bottom(); ++y)
        for (int x = r.left(); x <= r.right(); ++x)
            if (image.pixel(x, y) != background) ++count;
    return count;
}

static void runHistoryButtonAndDrawerChecks(QObject *windowObject) {
    auto *window = qobject_cast<QQuickWindow *>(windowObject);
    if (!window) {
        check("history: Main.qml root is a window", false, "no QQuickWindow", "QQuickWindow");
        return;
    }
    window->resize(640, 420);
    window->show();
    if (!QTest::qWaitForWindowExposed(window)) {
        check("history: main window is exposed offscreen", false, "not exposed", "exposed");
        return;
    }
    QTest::qWait(200);

    auto *button = window->findChild<QQuickItem *>(QStringLiteral("historyButton"));
    auto *glyph = button ? button->property("contentItem").value<QQuickItem *>() : nullptr;
    const QString glyphText = glyph ? glyph->property("text").toString() : QString();
    check("history: the History button shows the ↺ glyph (no theme icon needed)",
          glyph && glyph->isVisible() && glyphText == QStringLiteral("↺"), glyphText, "↺");

    QImage frame = window->grabWindow();
    saveShot(frame, "history-button.png");
    const QRectF area = button ? button->mapRectToScene(QRectF(0, 0, button->width(), button->height())) : QRectF();
    const qreal dpr = frame.devicePixelRatio();
    const QRect pixels(qRound(area.x() * dpr), qRound(area.y() * dpr), qRound(area.width() * dpr), qRound(area.height() * dpr));
    const int inked = differingPixels(frame, pixels);
    check("history: the History button paints a visible glyph", inked >= 12, QString::number(inked), ">= 12 pixels");

    QObject *drawer = window->findChild<QObject *>(QStringLiteral("historyDrawer"));
    if (!drawer) {
        check("history: the drawer is found", false, "missing", "historyDrawer");
        return;
    }
    auto waitOpened = [drawer](bool opened) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 3000) {
            const bool isOpened = drawer->property("opened").toBool();
            const bool isVisible = drawer->property("visible").toBool();
            if (opened ? isOpened : !isVisible) return true;
            QTest::qWait(20);
        }
        return false;
    };
    auto openDrawer = [&]() {
        if (!drawer->property("opened").toBool()) QMetaObject::invokeMethod(windowObject, "toggleHistory");
        const bool opened = waitOpened(true);
        if (!opened) check("history: the drawer opens with toggleHistory()", false, "closed", "open");
        return opened;
    };
    auto forceClose = [&]() {
        QMetaObject::invokeMethod(drawer, "close");
        waitOpened(false);
    };

    // A button click opens the drawer, a press on the workspace closes it.
    const QPoint buttonCenter = area.center().toPoint();
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, buttonCenter);
    const bool openedByButton = waitOpened(true);
    check("history: clicking the History button opens the drawer", openedByButton, openedByButton ? "open" : "closed", "open");
    saveShot(window->grabWindow(), "history-open.png");
    {
        // Empty History shows the ↺ glyph (a theme icon with background: null painted nothing).
        bool emptyGlyph = false;
        QList<QQuickItem *> items{window->contentItem()};
        QQuickItem *paneItem = drawer->property("contentItem").value<QQuickItem *>();
        if (paneItem) items << paneItem;
        while (!items.isEmpty()) {
            QQuickItem *item = items.takeLast();
            items << item->childItems();
            if (item->inherits("QQuickText") && item->isVisible() && item->property("text").toString() == QStringLiteral("↺")
                && item->property("font").value<QFont>().pixelSize() >= 32)
                emptyGlyph = true;
        }
        check("history: the empty History shows the ↺ glyph", emptyGlyph, emptyGlyph ? "shown" : "missing", "shown");
    }
    const QPoint workspace(window->width() - 40, window->height() / 2);
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, workspace);
    const bool closedByWorkspace = waitOpened(false);
    check("history: a click on the workspace closes the drawer", closedByWorkspace,
          closedByWorkspace ? "closed" : "open", "closed");
    saveShot(window->grabWindow(), "history-after-outside-click.png");
    forceClose();

    if (openDrawer()) {
        QTest::keyClick(window, Qt::Key_Escape);
        const bool closedByEsc = waitOpened(false);
        check("history: Esc closes the drawer", closedByEsc, closedByEsc ? "closed" : "open", "closed");
        forceClose();
    }
    if (openDrawer()) {
        QTest::keyClick(window, Qt::Key_H, Qt::ControlModifier);
        const bool closedByShortcut = waitOpened(false);
        check("history: Ctrl+H closes the open drawer", closedByShortcut, closedByShortcut ? "closed" : "open", "closed");
        forceClose();
        QTest::keyClick(window, Qt::Key_H, Qt::ControlModifier);
        const bool openedByShortcut = waitOpened(true);
        check("history: Ctrl+H opens the drawer", openedByShortcut, openedByShortcut ? "open" : "closed", "open");
    }

    // No edge swipe: dragging from the left edge must not pull the drawer open.
    forceClose();
    const int y = window->height() / 2;
    QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, QPoint(1, y));
    for (int x = 10; x <= 200; x += 10) QTest::mouseMove(window, QPoint(x, y), 5);
    QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, QPoint(200, y));
    QTest::qWait(400);
    const qreal position = drawer->property("position").toReal();
    check("history: no edge swipe opens the drawer", !drawer->property("visible").toBool() && position == 0.0,
          QString::number(position), "0");
    window->hide();
}

// ── Autocomplete of units/currencies/functions + error texts ─────────────────
static bool hasCompletion(const QStringList &list, const QString &name) {
    for (const QString &item : list)
        if (item.section('\t', 0, 0) == name) return true;
    return false;
}

static void runCompletionAndErrorSuite(QalcBridge &bridge) {
    std::printf("\n--- completions ---\n");
    {
        const QStringList c = bridge.getCompletions(QStringLiteral("5 kilo"));
        check("completions: units are offered from two typed letters (kilo → kilometer, kilogram)",
              hasCompletion(c, "kilometer") && hasCompletion(c, "kilogram"), c.join(" | "), "kilometer, kilogram …");
    }
    {
        const QStringList c = bridge.getCompletions(QStringLiteral("100 US"));
        check("completions: currencies are offered (US → USD)", hasCompletion(c, "USD"), c.join(" | "), "USD …");
        const QStringList e = bridge.getCompletions(QStringLiteral("100 eu"));
        check("completions: fixture currency EUR is offered case-insensitively", hasCompletion(e, "EUR"), e.join(" | "), "EUR …");
    }
    {
        const QStringList c = bridge.getCompletions(QStringLiteral("2 + sq"));
        check("completions: functions are offered with an opening parenthesis (sq → sqrt()", hasCompletion(c, "sqrt("), c.join(" | "), "sqrt( …");
        QString desc;
        for (const QString &item : c) if (item.startsWith("sqrt(\t")) desc = item.section('\t', 1);
        check("completions: function entries carry libqalculate's title", !desc.isEmpty(), desc, "non-empty title");
    }
    {
        const QStringList c = bridge.getCompletions(QStringLiteral("k"));
        bool libraryNames = false;
        for (const QString &item : c) if (item.section('\t', 0, 0).size() > 1) libraryNames = true;
        check("completions: a single typed letter does not flood with library names", !libraryNames, c.join(" | "), "no unit/function names");
    }
    {
        const QStringList c = bridge.getCompletions(QStringLiteral("30 da"));
        check("completions: keywords still come first (da → days)", !c.isEmpty() && c.first().section('\t', 0, 0) == "days",
              c.isEmpty() ? "none" : c.first(), "days …");
        int idx = -1; for (int i = 0; i < c.size(); ++i) if (c.at(i).section('\t', 0, 0) == "day") idx = i;
        check("completions: library names follow keywords (day unit present)", idx > 0, QString::number(idx), "> 0");
    }
    {
        bridge.evaluateDocument(QStringLiteral("Monthly income = 5000\nMonthly income * 12"));
        const QStringList c = bridge.getCompletions(QStringLiteral("Mon"));
        check("completions: user variables lead, library names follow",
              !c.isEmpty() && c.first().section('\t', 0, 0) == "Monthly income" && hasCompletion(c, "month"),
              c.join(" | "), "Monthly income first, month later");
    }
    {
        const QStringList c = bridge.getCompletions(QStringLiteral("cent"));
        check("completions: at most 12 units for a broad prefix", c.size() <= 12 + 3, QString::number(c.size()), "<= 15");
    }

    std::printf("\n--- error texts ---\n");
    auto errorOf = [&bridge](const QString &line) {
        const QList<LineResult> r = bridge.evaluateDocument(line);
        return r.isEmpty() ? QStringLiteral("(no result)") : (r.first().ok ? QStringLiteral("(ok: %1)").arg(r.first().result) : r.first().error);
    };
    check("errors: explicit division by zero is explained", errorOf("1/0") == "Division by zero", errorOf("1/0"), "Division by zero");
    check("errors: temperature below absolute zero is explained", errorOf("-300 K to C").contains("absolute zero"), errorOf("-300 K to C"), "…absolute zero…");
    check("errors: vectors are explained", errorOf("[1, 2] * 3").contains("Vectors"), errorOf("[1, 2] * 3"), "Vectors and matrices are not supported");
    check("errors: infinite result is explained", errorOf("ln(0)") == "Result is infinite", errorOf("ln(0)"), "Result is infinite");
    check("errors: a correct line has no error text",
          bridge.evaluateDocument("2 + 2").first().error.isEmpty(), bridge.evaluateDocument("2 + 2").first().error, "");
}

// ── KWin rule manager tests ─────────────────────────────────────────────────
// kwinrulesrc is owned by KWin; we must only ever touch our own group and the
// [General] rules list, in the format KWin 6 actually reads.
static void runKWinRulesSuite() {
    QTemporaryDir dir;
    const QString path = dir.filePath("kwinrulesrc");
    const QString foreignId = QStringLiteral("11111111-2222-3333-4444-555555555555");
    const QString legacyDesc = QStringLiteral("Numi-KDE keep above (managed)");
    const QString mainDesc = QStringLiteral("Numi-KDE main window (managed by numi-kde)");

    // Fixture: a user rule in KWin 6 format plus the legacy numeric group that
    // numi-kde <= 0.1.80 wrote, listed via the KWin 5 count= key.
    {
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
        f.write(QStringLiteral(
            "[General]\ncount=1\nrules=%1\n\n"
            "[%1]\nDescription=User rule for Firefox\nwmclass=firefox\nwmclassmatch=1\n\n"
            "[1]\nDescription=%2\nabove=true\naboverule=2\nwmclass=numi-kde\nwmclassmatch=2\nposition=100,200\npositionrule=4\n")
            .arg(foreignId, legacyDesc).toUtf8());
    }

    KWinRuleManager mgr(path);
    KWinRuleManager::RuleSpec spec;
    spec.description = mainDesc;
    spec.wmClass = QStringLiteral(NUMI_KDE_APP_ID);
    spec.title = QStringLiteral("Numi-KDE");
    spec.keepAbove = true;

    {
        const bool changed = mgr.cleanupLegacy({legacyDesc});
        KConfig cfg(path, KConfig::SimpleConfig);
        const bool legacyGone = !cfg.hasGroup(QStringLiteral("1"));
        const bool countGone = !KConfigGroup(&cfg, "General").hasKey("count");
        const bool foreignKept = cfg.hasGroup(foreignId)
            && KConfigGroup(&cfg, foreignId).readEntry("wmclass") == QStringLiteral("firefox");
        check("kwinrules: legacy numeric group and count= removed, foreign rule kept",
              changed && legacyGone && countGone && foreignKept,
              QStringLiteral("changed=%1 legacyGone=%2 countGone=%3 foreignKept=%4")
                  .arg(changed).arg(legacyGone).arg(countGone).arg(foreignKept),
              "all true");
    }

    QString groupName;
    {
        const bool changed = mgr.ensureRule(spec);
        groupName = mgr.findGroupByDescription(mainDesc);
        KConfig cfg(path, KConfig::SimpleConfig);
        const QStringList rules = KConfigGroup(&cfg, "General").readEntry("rules", QStringList());
        KConfigGroup g(&cfg, groupName);
        const bool ok = changed && !groupName.isEmpty()
            && rules == QStringList{foreignId, groupName}
            && g.readEntry("wmclass") == QStringLiteral(NUMI_KDE_APP_ID)
            && g.readEntry("wmclassmatch") == QStringLiteral("1")
            && g.readEntry("title") == QStringLiteral("Numi-KDE")
            && g.readEntry("above") == QStringLiteral("true")
            && g.readEntry("positionrule") == QStringLiteral("4");
        check("kwinrules: ensureRule creates UUID group listed after foreign rule", ok,
              QStringLiteral("group=%1 rules=%2").arg(groupName, rules.join(',')), "listed");
    }
    {
        const bool changed = mgr.ensureRule(spec);
        check("kwinrules: ensureRule is a no-op when nothing changed", !changed,
              changed ? "changed" : "unchanged", "unchanged");
    }
    {
        // KWin stores the remembered position in our group; toggling keep-above must keep it.
        {
            KConfig cfg(path, KConfig::SimpleConfig);
            KConfigGroup(&cfg, groupName).writeEntry("position", "640,480");
            syncKConfig(cfg);
        }
        spec.keepAbove = false;
        const bool changed = mgr.ensureRule(spec);
        KConfig cfg(path, KConfig::SimpleConfig);
        KConfigGroup g(&cfg, groupName);
        const bool ok = changed
            && g.readEntry("above") == QStringLiteral("false")
            && g.readEntry("position") == QStringLiteral("640,480")
            && mgr.findGroupByDescription(mainDesc) == groupName;
        check("kwinrules: keep-above toggle preserves KWin's remembered position", ok,
              QStringLiteral("above=%1 position=%2").arg(g.readEntry("above"), g.readEntry("position")),
              "above=false position=640,480");
    }
    {
        // Newer KWin keeps the list under [General] Order=; when present we maintain both.
        {
            KConfig cfg(path, KConfig::SimpleConfig);
            KConfigGroup(&cfg, "General").writeEntry("Order", QStringList{foreignId});
            syncKConfig(cfg);
        }
        KWinRuleManager::RuleSpec second = spec;
        second.description = QStringLiteral("Numi-KDE settings window (managed by numi-kde)");
        second.title = QStringLiteral("Numi-KDE Settings");
        mgr.ensureRule(second);
        KConfig cfg(path, KConfig::SimpleConfig);
        const QStringList order = KConfigGroup(&cfg, "General").readEntry("Order", QStringList());
        const QString settingsGroup = mgr.findGroupByDescription(second.description);
        const bool ok = !settingsGroup.isEmpty() && order.contains(settingsGroup) && order.contains(foreignId);
        check("kwinrules: new rule is appended to Order= when KWin uses it", ok,
              order.join(','), "foreign + settings group");
    }
}

// ── WindowMemory (KWin script D-Bus endpoint) ────────────────────────────────
static void runWindowMemorySuite() {
    WindowMemory memory;
    {
        check("windowmemory: nothing saved yet returns empty string",
              memory.savedGeometry(QStringLiteral("Numi-KDE")).isEmpty(),
              memory.savedGeometry(QStringLiteral("Numi-KDE")), "");
    }
    {
        memory.rememberGeometry(QStringLiteral("Numi-KDE"), 100, 120, 813, 523);
        memory.rememberGeometry(QStringLiteral("Numi-KDE Settings"), 640, 300, 280, 400);
        const bool ok = memory.savedGeometry(QStringLiteral("Numi-KDE")) == QStringLiteral("100,120")
                     && memory.savedGeometry(QStringLiteral("Numi-KDE Settings")) == QStringLiteral("640,300");
        check("windowmemory: geometry is stored per window caption", ok,
              memory.savedGeometry(QStringLiteral("Numi-KDE")) + " / " + memory.savedGeometry(QStringLiteral("Numi-KDE Settings")),
              "100,120 / 640,300");
    }
    {
        memory.rememberGeometry(QStringLiteral("Numi-KDE"), -40, 7, 813, 523);
        check("windowmemory: latest position wins",
              memory.savedGeometry(QStringLiteral("Numi-KDE")) == QStringLiteral("-40,7"),
              memory.savedGeometry(QStringLiteral("Numi-KDE")), "-40,7");
    }
}


// ── Global shortcut policy (audit 2026-12-23 kde-compat #4) ──────────────────
// kglobalshortcutsrc is the source of truth: a shortcut changed in System
// Settings must survive a restart; our QSettings copy is only a first seed.

class FakeShortcutBackend : public ShortcutBackend
{
public:
    QKeySequence stored;           // what kglobalshortcutsrc holds
    QKeySequence registeredDefault;
    QStringList takenByOthers;
    int assignCalls = 0;

    QKeySequence registerAction(QAction *, const QKeySequence &def, const QKeySequence &initial) override
    {
        registeredDefault = def;
        if (stored.isEmpty())
            stored = initial;      // first registration ever
        return stored;
    }
    bool assign(QAction *, const QKeySequence &shortcut) override
    {
        ++assignCalls;
        stored = shortcut;
        return true;
    }
    bool isAvailable(const QKeySequence &shortcut) const override
    {
        return !takenByOthers.contains(shortcut.toString(QKeySequence::PortableText));
    }
    void changeInSystemSettings(QAction *action, const QString &seq)
    {
        stored = QKeySequence::fromString(seq, QKeySequence::PortableText);
        emit changedExternally(action, stored);
    }
};

static void runShortcutSuite() {
    QSettings settings(QStringLiteral("numi-kde"), QStringLiteral("numi-kde"));
    const auto key = [](const char *s) { return QKeySequence::fromString(QLatin1String(s), QKeySequence::PortableText); };
    {
        // User changed Ctrl+Alt+1 to Alt+1 in System Settings; our old copy still says Ctrl+Alt+1.
        settings.setValue(QStringLiteral("globalShortcut"), QStringLiteral("Ctrl+Alt+1"));
        QAction action;
        action.setObjectName(QStringLiteral("toggle-window"));
        auto backend = std::make_unique<FakeShortcutBackend>();
        backend->stored = key("Alt+1");
        FakeShortcutBackend *fake = backend.get();
        ShortcutManager manager(&action, std::move(backend));
        check("shortcut: start keeps the shortcut changed in System Settings",
              manager.sequence() == QStringLiteral("Alt+1") && fake->stored == key("Alt+1") && fake->assignCalls == 0,
              manager.sequence() + " stored=" + fake->stored.toString() + " assigns=" + QString::number(fake->assignCalls),
              "Alt+1 stored=Alt+1 assigns=0");
        check("shortcut: default stays Ctrl+Alt+1, action uses the active key",
              fake->registeredDefault == key("Ctrl+Alt+1") && action.shortcut() == key("Alt+1"),
              fake->registeredDefault.toString() + " / " + action.shortcut().toString(), "Ctrl+Alt+1 / Alt+1");

        QSignalSpy spy(&manager, &ShortcutManager::sequenceChanged);
        fake->changeInSystemSettings(&action, QStringLiteral("Meta+Space"));
        check("shortcut: change in System Settings while running is picked up",
              manager.sequence() == QStringLiteral("Meta+Space") && spy.count() == 1,
              manager.sequence() + " signals=" + QString::number(spy.count()), "Meta+Space signals=1");

        fake->takenByOthers << QStringLiteral("Meta+E");
        manager.applyKeySequence(key("Meta+E"));
        check("shortcut: a key still owned by another component is refused without a prompt",
              manager.sequence() == QStringLiteral("Meta+Space") && fake->assignCalls == 0
                  && manager.status() == QStringLiteral("Shortcut is already used"),
              manager.sequence() + " / " + manager.status(), "Meta+Space / Shortcut is already used");

        manager.applyKeySequence(key("Meta+J"));
        check("shortcut: a key picked in our settings is assigned and persisted",
              manager.sequence() == QStringLiteral("Meta+J") && fake->stored == key("Meta+J") && fake->assignCalls == 1
                  && manager.status() == QStringLiteral("Shortcut saved"),
              manager.sequence() + " stored=" + fake->stored.toString() + " / " + manager.status(),
              "Meta+J stored=Meta+J / Shortcut saved");
    }
    {
        // Fresh kglobalaccel, no previous version: the default is registered.
        settings.remove(QStringLiteral("globalShortcut"));
        QAction action;
        action.setObjectName(QStringLiteral("toggle-window"));
        auto backend = std::make_unique<FakeShortcutBackend>();
        FakeShortcutBackend *fake = backend.get();
        ShortcutManager manager(&action, std::move(backend));
        check("shortcut: first start registers the default Ctrl+Alt+1",
              manager.sequence() == QStringLiteral("Ctrl+Alt+1") && fake->stored == key("Ctrl+Alt+1"),
              manager.sequence(), "Ctrl+Alt+1");
    }
    {
        // kglobalaccel lost its entry, an older version stored Meta+K: seed with it.
        settings.setValue(QStringLiteral("globalShortcut"), QStringLiteral("Meta+K"));
        QAction action;
        action.setObjectName(QStringLiteral("toggle-window"));
        auto backend = std::make_unique<FakeShortcutBackend>();
        FakeShortcutBackend *fake = backend.get();
        ShortcutManager manager(&action, std::move(backend));
        check("shortcut: legacy QSettings value only seeds an empty kglobalaccel",
              manager.sequence() == QStringLiteral("Meta+K") && fake->registeredDefault == key("Ctrl+Alt+1"),
              manager.sequence() + " default=" + fake->registeredDefault.toString(), "Meta+K default=Ctrl+Alt+1");
        settings.remove(QStringLiteral("globalShortcut"));
    }
}

// ── Settings accessibility (audit 2026-12-23 kde-compat #10) ─────────────────
// Every interactive control of the settings window needs an accessible name,
// otherwise Orca reads only "spin box" / "edit". Loads the real SettingsPane.qml.

static QString accessibleName(QObject *item)
{
    // Accessible.* is an attached object parented to its item.
    for (QObject *child : item->children()) {
        if (qstrcmp(child->metaObject()->className(), "QQuickAccessibleAttached") == 0)
            return child->property("name").toString();
    }
    return {};
}

static void runSettingsAccessibilitySuite() {
    QQuickView view;
    const QVariant none = QVariant::fromValue(static_cast<QObject *>(nullptr));
    view.setInitialProperties({{QStringLiteral("documentModel"), none},
                               {QStringLiteral("shortcutManager"), none},
                               {QStringLiteral("updateChecker"), none}});
    view.setSource(QUrl::fromLocalFile(QStringLiteral(NUMI_KDE_QML_DIR "/SettingsPane.qml")));
    if (view.status() != QQuickView::Ready || !view.rootObject()) {
        QString errors;
        for (const QQmlError &e : view.errors()) errors += e.toString() + QLatin1Char('\n');
        if (errors.contains(QStringLiteral("kquickcontrols"))) {
            // kf6-kdeclarative (KeySequenceItem) is a runtime dependency, not a build one.
            std::printf("  SKIP  settings a11y: org.kde.kquickcontrols is not installed\n");
            return;
        }
        check("settings a11y: SettingsPane.qml loads", false, errors, "Ready");
        return;
    }

    QStringList unnamed;
    int controls = 0;
    const QList<QQuickItem *> items = view.rootObject()->findChildren<QQuickItem *>();
    for (QQuickItem *item : items) {
        const QString cls = QString::fromLatin1(item->metaObject()->className());
        const bool control = cls.contains(QStringLiteral("SpinBox")) || cls.contains(QStringLiteral("TextField"))
                          || cls.contains(QStringLiteral("CheckBox")) || cls.startsWith(QStringLiteral("KeySequenceItem"));
        if (!control || cls.contains(QStringLiteral("Background"))) continue;
        ++controls;
        QString name = accessibleName(item);
        if (name.isEmpty()) name = item->property("text").toString();   // CheckBox: text is the name
        if (name.trimmed().isEmpty()) unnamed << cls;
    }
    check("settings a11y: every control has an accessible name",
          controls >= 10 && unnamed.isEmpty(),
          QString::number(controls) + " controls, unnamed: " + unnamed.join(", "), ">= 10 controls, unnamed: ");
}

// ── KWin script (resources/kwin-script/contents/code/main.js) ────────────────
// The script runs inside KWin, which we cannot start in CI. Instead it runs in
// a QJSEngine with a mocked `workspace` and `callDBus`, which is enough to pin
// down its contract: which windows it touches, what it sends, what it applies.
static QString readTextFile(const QString &path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return {};
    return QString::fromUtf8(f.readAll());
}

static void runKWinScriptSuite() {
    const QString scriptPath = QStringLiteral(NUMI_KDE_KWIN_SCRIPT);
    const QString script = readTextFile(scriptPath);
    check("kwinscript: main.js is readable", !script.isEmpty(), scriptPath, "non-empty file");
    if (script.isEmpty()) return;

    QJSEngine engine;
    engine.installExtensions(QJSEngine::ConsoleExtension);
    const QString prelude = QStringLiteral(R"JS(
        var __calls = [];
        var __savedReply = "";
        function __signal() {
            var handlers = [];
            return {
                connect: function (f) { handlers.push(f); },
                disconnect: function (f) { var i = handlers.indexOf(f); if (i >= 0) handlers.splice(i, 1); },
                count: function () { return handlers.length; },
                emit: function () { for (var i = 0; i < handlers.length; i++) handlers[i].apply(null, arguments); }
            };
        }
        var workspace = {
            __windows: [],
            windowList: function () { return this.__windows.slice(); },
            windowAdded: __signal(),
            virtualScreenGeometry: { x: 0, y: 0, width: 2560, height: 1440 }
        };
        function callDBus(service, path, iface, method) {
            var args = Array.prototype.slice.call(arguments, 4);
            var cb = (args.length && typeof args[args.length - 1] === "function") ? args.pop() : null;
            __calls.push({ service: service, path: path, iface: iface, method: method, args: args });
            if (cb && method === "savedGeometry") cb(__savedReply);
        }
        function __makeWindow(cls, caption, x, y, w, h, normal) {
            return {
                resourceClass: cls, caption: caption,
                normalWindow: normal === undefined ? true : normal,
                move: false, resize: false,
                frameGeometry: { x: x, y: y, width: w, height: h },
                interactiveMoveResizeFinished: __signal(),
                interactiveMoveResizeStarted: __signal(),
                frameGeometryChanged: __signal(),
                closed: __signal()
            };
        }
        function __add(w) { workspace.__windows.push(w); workspace.windowAdded.emit(w); return w; }
        function __calls_of(method) { return __calls.filter(function (c) { return c.method === method; }); }
    )JS");
    QJSValue r = engine.evaluate(prelude, QStringLiteral("prelude.js"));
    check("kwinscript: mock prelude evaluates", !r.isError(), r.toString(), "no error");

    r = engine.evaluate(script, scriptPath);
    check("kwinscript: main.js evaluates without error", !r.isError(), r.toString(), "no error");
    if (r.isError()) return;

    auto eval = [&engine](const QString &js) { return engine.evaluate(js); };
    auto count = [&](const QString &method) { return eval(QStringLiteral("__calls_of('%1').length").arg(method)).toInt(); };

    // 1. Foreign windows are ignored completely.
    eval(QStringLiteral("__add(__makeWindow('org.kde.konsole', 'Konsole', 10, 10, 800, 600));"
                        "__add(__makeWindow('org.mozilla.firefox', 'Numi-KDE', 10, 10, 800, 600));"));
    check("kwinscript: foreign windows trigger no D-Bus traffic", count(QStringLiteral("savedGeometry")) == 0,
          QString::number(count(QStringLiteral("savedGeometry"))), "0");

    // 2. Our window without a saved position asks once and stays put.
    eval(QStringLiteral("__savedReply = ''; var w1 = __add(__makeWindow('online.skorin.numi-kde', 'Numi-KDE', 873, 436, 813, 523));"));
    const bool asked = count(QStringLiteral("savedGeometry")) == 1
        && eval(QStringLiteral("__calls_of('savedGeometry')[0].args[0]")).toString() == QStringLiteral("Numi-KDE");
    check("kwinscript: our window asks savedGeometry once with its caption", asked,
          eval(QStringLiteral("JSON.stringify(__calls_of('savedGeometry'))")).toString(), "one call, arg 'Numi-KDE'");
    check("kwinscript: empty reply leaves geometry untouched",
          eval(QStringLiteral("w1.frameGeometry.x + ',' + w1.frameGeometry.y")).toString() == QStringLiteral("873,436"),
          eval(QStringLiteral("w1.frameGeometry.x + ',' + w1.frameGeometry.y")).toString(), "873,436");

    // 3. Saved position is applied, size preserved.
    eval(QStringLiteral("__savedReply = '100,120'; var w2 = __add(__makeWindow('online.skorin.numi-kde', 'Numi-KDE', 873, 436, 813, 523));"));
    const QString g2 = eval(QStringLiteral("[w2.frameGeometry.x, w2.frameGeometry.y, w2.frameGeometry.width, w2.frameGeometry.height].join(',')")).toString();
    check("kwinscript: saved position is applied on windowAdded, size kept", g2 == QStringLiteral("100,120,813,523"), g2, "100,120,813,523");

    // 3a. KWin puts the window back to its own placement right after the restore
    //     (KWin 6.8): the saved position is applied again.
    eval(QStringLiteral("w2.frameGeometry = { x: 873, y: 436, width: 813, height: 523 }; w2.frameGeometryChanged.emit();"));
    const QString g2a = eval(QStringLiteral("w2.frameGeometry.x + ',' + w2.frameGeometry.y")).toString();
    check("kwinscript: a placement that undoes the restore is corrected", g2a == QStringLiteral("100,120"), g2a, "100,120");

    // 3b. The user's own move ends the hold: the window stays where it is dragged.
    eval(QStringLiteral("w2.interactiveMoveResizeStarted.emit(); w2.frameGeometry = { x: 500, y: 400, width: 813, height: 523 }; w2.frameGeometryChanged.emit();"));
    const QString g2b = eval(QStringLiteral("w2.frameGeometry.x + ',' + w2.frameGeometry.y")).toString();
    check("kwinscript: a user move is never pulled back", g2b == QStringLiteral("500,400"), g2b, "500,400");
    check("kwinscript: the hold releases its geometry handler", eval(QStringLiteral("w2.frameGeometryChanged.count()")).toInt() == 0,
          eval(QStringLiteral("w2.frameGeometryChanged.count()")).toString(), "0");

    // 3c. The hold cannot fight forever: it gives up after a few corrections.
    eval(QStringLiteral("__savedReply = '100,120'; var w2c = __add(__makeWindow('online.skorin.numi-kde', 'Numi-KDE', 873, 436, 813, 523));"
                        "for (var i = 0; i < 20; i++) { w2c.frameGeometry = { x: 873, y: 436, width: 813, height: 523 }; w2c.frameGeometryChanged.emit(); }"));
    const QString g2c = eval(QStringLiteral("w2c.frameGeometry.x + ',' + w2c.frameGeometry.y")).toString();
    check("kwinscript: the hold gives up after a few corrections", g2c == QStringLiteral("873,436"), g2c, "873,436");

    // 4. Off-screen positions are rejected (monitor removed, resolution changed).
    eval(QStringLiteral("__savedReply = '5000,5000'; var w3 = __add(__makeWindow('online.skorin.numi-kde', 'Numi-KDE', 873, 436, 813, 523));"));
    const QString g3 = eval(QStringLiteral("w3.frameGeometry.x + ',' + w3.frameGeometry.y")).toString();
    check("kwinscript: off-screen saved position is ignored", g3 == QStringLiteral("873,436"), g3, "873,436");
    eval(QStringLiteral("__savedReply = '-900,10'; var w3b = __add(__makeWindow('online.skorin.numi-kde', 'Numi-KDE', 873, 436, 813, 523));"));
    const QString g3b = eval(QStringLiteral("w3b.frameGeometry.x + ',' + w3b.frameGeometry.y")).toString();
    check("kwinscript: negative off-screen position is ignored", g3b == QStringLiteral("873,436"), g3b, "873,436");

    // 5. Finished interactive move reports rounded geometry with the caption.
    eval(QStringLiteral("__calls = []; w2.frameGeometry = { x: 640.6, y: 300.2, width: 813.33, height: 523.33 }; w2.interactiveMoveResizeFinished.emit();"));
    const QString rem = eval(QStringLiteral("JSON.stringify(__calls_of('rememberGeometry').map(function(c){return c.args;}))")).toString();
    check("kwinscript: move end reports caption + rounded x,y,w,h", rem == QStringLiteral("[[\"Numi-KDE\",641,300,813,523]]"), rem, "[[\"Numi-KDE\",641,300,813,523]]");

    // 6. Nothing is reported while a move/resize is still in progress.
    eval(QStringLiteral("__calls = []; w2.move = true; w2.interactiveMoveResizeFinished.emit(); w2.move = false;"));
    check("kwinscript: in-progress move is not reported", count(QStringLiteral("rememberGeometry")) == 0,
          QString::number(count(QStringLiteral("rememberGeometry"))), "0");

    // 7. Hiding the window (toplevel closed) saves the position too.
    eval(QStringLiteral("__calls = []; w2.closed.emit();"));
    check("kwinscript: closed window reports its last position", count(QStringLiteral("rememberGeometry")) == 1,
          QString::number(count(QStringLiteral("rememberGeometry"))), "1");

    // 8. Non-normal windows (popups, tooltips) of ours are ignored.
    eval(QStringLiteral("__calls = []; __add(__makeWindow('online.skorin.numi-kde', 'Numi-KDE', 0, 0, 10, 10, false));"));
    check("kwinscript: non-normal windows are ignored", count(QStringLiteral("savedGeometry")) == 0,
          QString::number(count(QStringLiteral("savedGeometry"))), "0");

    // 9. Every call targets the same service/path/interface triple.
    const QString triple = eval(QStringLiteral("(function(){ var s = {}; __calls.forEach(function(c){ s[c.service+'|'+c.path+'|'+c.iface] = 1; }); "
                                              "__calls = []; __add(__makeWindow('online.skorin.numi-kde', 'Numi-KDE', 1, 1, 10, 10)); "
                                              "__calls.forEach(function(c){ s[c.service+'|'+c.path+'|'+c.iface] = 1; }); return Object.keys(s).join(';'); })()")).toString();
    check("kwinscript: single service|path|interface triple",
          triple == QStringLiteral("online.skorin.numi-kde|/WindowMemory|online.skorin.numi_kde.WindowMemory"),
          triple, "online.skorin.numi-kde|/WindowMemory|online.skorin.numi_kde.WindowMemory");
}

// ── D-Bus contract between main.js and WindowMemory ──────────────────────────
// A hyphen in the interface name silently broke every call in development.
// This suite reads the constants out of main.js, validates them against the
// D-Bus spec and the C++ Q_CLASSINFO, and round-trips through a real bus.
static QString jsConst(const QString &script, const QString &name) {
    const QRegularExpression re(QStringLiteral("const\\s+%1\\s*=\\s*\"([^\"]+)\"").arg(name));
    return re.match(script).captured(1);
}

static bool validDBusInterfaceName(const QString &name) {
    if (name.size() > 255 || !name.contains(QLatin1Char('.'))) return false;
    static const QRegularExpression element(QStringLiteral("^[A-Za-z_][A-Za-z0-9_]*$"));
    for (const QString &part : name.split(QLatin1Char('.')))
        if (!element.match(part).hasMatch()) return false;
    return true;
}

static void runDBusContractSuite() {
    const QString script = readTextFile(QStringLiteral(NUMI_KDE_KWIN_SCRIPT));
    const QString service = jsConst(script, QStringLiteral("SERVICE"));
    const QString path    = jsConst(script, QStringLiteral("PATH"));
    const QString iface   = jsConst(script, QStringLiteral("IFACE"));
    const QString appId   = jsConst(script, QStringLiteral("APP_ID"));

    check("dbus: main.js declares SERVICE/PATH/IFACE/APP_ID",
          !service.isEmpty() && !path.isEmpty() && !iface.isEmpty() && !appId.isEmpty(),
          service + " " + path + " " + iface + " " + appId, "four non-empty constants");

    check("dbus: interface name is valid per D-Bus spec (no '-')", validDBusInterfaceName(iface), iface, "elements of [A-Za-z0-9_]");

    QString classInfo;
    const QMetaObject &mo = WindowMemory::staticMetaObject;
    for (int i = 0; i < mo.classInfoCount(); ++i)
        if (QLatin1String(mo.classInfo(i).name()) == QLatin1String("D-Bus Interface"))
            classInfo = QString::fromLatin1(mo.classInfo(i).value());
    check("dbus: main.js IFACE equals WindowMemory Q_CLASSINFO", iface == classInfo, iface + " vs " + classInfo, "identical");

    check("dbus: main.js APP_ID equals the build's NUMI_KDE_APP_ID", appId == QStringLiteral(NUMI_KDE_APP_ID), appId, NUMI_KDE_APP_ID);

    // KDBusService(Unique) derives the service name from organizationDomain
    // ("skorin.online" reversed) + applicationName ("numi-kde"), see main.cpp.
    check("dbus: SERVICE matches KDBusService name for skorin.online / numi-kde",
          service == QStringLiteral("online.skorin.numi-kde"), service, "online.skorin.numi-kde");

    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        std::printf("  SKIP  dbus: no session bus (run under dbus-run-session for the live round trip)\n");
        return;
    }
    // The real app may own SERVICE on a developer machine; use a private name
    // for the round trip. Path and interface are the ones the script uses.
    const QString testService = QStringLiteral("online.skorin.numi_kde.test%1").arg(QCoreApplication::applicationPid());
    WindowMemory memory;
    const bool registered = bus.registerService(testService)
                         && bus.registerObject(path, &memory, QDBusConnection::ExportAllSlots);
    check("dbus: WindowMemory registers at the script's PATH", registered, path, "registered");
    if (!registered) return;

    QDBusInterface remote(testService, path, iface, bus);
    check("dbus: remote interface object is valid", remote.isValid(), remote.lastError().message(), "valid");
    QDBusReply<void> setReply = remote.call(QStringLiteral("rememberGeometry"), QStringLiteral("Numi-KDE"), 321, 654, 813, 523);
    check("dbus: rememberGeometry(s,i,i,i,i) call succeeds", setReply.isValid(), setReply.error().message(), "no error");
    QDBusReply<QString> getReply = remote.call(QStringLiteral("savedGeometry"), QStringLiteral("Numi-KDE"));
    check("dbus: savedGeometry(s) returns what was remembered",
          getReply.isValid() && getReply.value() == QStringLiteral("321,654"),
          getReply.isValid() ? getReply.value() : getReply.error().message(), "321,654");
    bus.unregisterObject(path);
    bus.unregisterService(testService);
}

// ── Golden documents (tests/fixtures/golden/*.numi → *.expected) ─────────────
// Each .numi is evaluated as a whole document; every line's result (or ERROR)
// must match the .expected file line by line. `--record` rewrites .expected.
static QString goldenLineOutput(const LineResult &r) {
    if (!r.ok) return QStringLiteral("ERROR");
    return r.result.isEmpty() ? QStringLiteral("(empty)") : r.result;
}

static void runGoldenSuite(bool record, const QString &subdir = QStringLiteral("golden")) {
    QDir dir(QStringLiteral(NUMI_KDE_TEST_FIXTURES "/") + subdir);
    const QStringList files = dir.entryList({QStringLiteral("*.numi")}, QDir::Files, QDir::Name);
    check("golden: fixture directory has documents", !files.isEmpty(), dir.absolutePath(), "at least one .numi");

    for (const QString &name : files) {
        const QString source = readTextFile(dir.filePath(name));
        QStringList lines = source.split(QLatin1Char('\n'));
        if (!lines.isEmpty() && lines.last().isEmpty()) lines.removeLast();

        int decimals = 3;
        static const QRegularExpression directive(QStringLiteral("^#\\s*decimals\\s*=\\s*(\\d+)"));
        if (!lines.isEmpty()) {
            const auto m = directive.match(lines.first());
            if (m.hasMatch()) decimals = m.captured(1).toInt();
        }

        QalcBridge bridge;
        bridge.setDecimalPlaces(decimals);
        const QList<LineResult> results = bridge.evaluateDocument(lines.join(QLatin1Char('\n')));
        // Evaluated again after a variant with an extra line, every line comes
        // from the per-line cache (or is recalculated): same output either way.
        bridge.evaluateDocument(lines.join(QLatin1Char('\n')) + QStringLiteral("\n1 + 1"));
        const QList<LineResult> cachedResults = bridge.evaluateDocument(lines.join(QLatin1Char('\n')));

        QStringList actual;
        for (const LineResult &r : results) actual << goldenLineOutput(r);

        const QString expectedPath = dir.filePath(QString(name).replace(QStringLiteral(".numi"), QStringLiteral(".expected")));
        if (record) {
            QFile f(expectedPath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
            f.write((actual.join(QLatin1Char('\n')) + QLatin1Char('\n')).toUtf8());
            std::printf("  RECORDED  %s (%d lines)\n", qPrintable(name), int(actual.size()));
            continue;
        }

        QStringList expected = readTextFile(expectedPath).split(QLatin1Char('\n'));
        if (!expected.isEmpty() && expected.last().isEmpty()) expected.removeLast();

        bool same = expected.size() == actual.size();
        QString firstDiff;
        for (int i = 0; same && i < expected.size(); ++i) {
            if (expected.at(i) != actual.at(i)) {
                same = false;
                firstDiff = QStringLiteral("line %1 '%2': got '%3', expected '%4'")
                                .arg(i + 1).arg(lines.value(i), actual.at(i), expected.at(i));
            }
        }
        if (!same && firstDiff.isEmpty())
            firstDiff = QStringLiteral("%1 lines, expected %2").arg(actual.size()).arg(expected.size());
        check(qPrintable(QStringLiteral("golden: %1").arg(name)), same, firstDiff, "matches .expected");

        QStringList cachedActual;
        for (const LineResult &r : cachedResults) cachedActual << goldenLineOutput(r);
        // Lines reading the clock may legitimately differ by a second between runs.
        static const QRegularExpression clockRx(QStringLiteral(R"(\b(?:now|time)\b)"), QRegularExpression::CaseInsensitiveOption);
        bool cachedSame = cachedActual.size() == actual.size();
        QString cachedDiff;
        for (int i = 0; cachedSame && i < actual.size(); ++i) {
            if (actual.at(i) != cachedActual.at(i) && !clockRx.match(lines.value(i)).hasMatch()) {
                cachedSame = false;
                cachedDiff = QStringLiteral("line %1 '%2': first '%3', again '%4'")
                                 .arg(i + 1).arg(lines.value(i), actual.at(i), cachedActual.at(i));
            }
        }
        check(qPrintable(QStringLiteral("golden (re-evaluated): %1").arg(name)), cachedSame, cachedDiff, "same as the first run");
    }
}

// ── Engine stress: abort + concurrent readers ────────────────────────────────
// Every wait here has a deadline: a hang must show up as a FAIL, never as a
// stuck CI job.
static bool waitFinished(const QFuture<void> &f, int ms) {
    QElapsedTimer t; t.start();
    while (!f.isFinished() && t.elapsed() < ms) QThread::msleep(20);
    return f.isFinished();
}

static void runEngineStressSuite() {
    // ONE engine for the whole suite: libqalculate's Calculator is a
    // process-wide singleton (global CALCULATOR pointer) and a second instance
    // next to a live one misbehaves. It is never destroyed: if the per-line
    // timeout ever force-stops the calculation thread (slow CI runners),
    // ~Calculator() and static destructors hang — main() leaves via _Exit()
    // after this suite for the same reason.
    auto *bridge = new QalcBridge;
    bridge->setDecimalPlaces(2);

    // 1. Cancelling a document skips the lines not yet reached while the line
    //    in flight runs to completion (~0.6 s here, a few seconds on CI).
    {
        // ~0.2 s locally, a second or two on a slow runner: far below the 3 s
        // per-line timeout, so libqalculate never has to force-stop anything.
        const QString heavy = QStringLiteral("sum(sin(x), 1, 3 * 10^4, x)\n2 + 2\n1 km to m");
        QList<LineResult> results;
        QElapsedTimer t; t.start();
        QFuture<void> fut = QtConcurrent::run([bridge, heavy, &results]() { results = bridge->evaluateDocument(heavy); });
        QThread::msleep(20);
        bridge->abortCalculation();
        const bool finished = waitFinished(fut, 20000);
        const qint64 ms = t.elapsed();
        check("stress: cancelled evaluation returns without running the remaining lines", finished && ms < 4500,
              QStringLiteral("finished=%1 after %2 ms").arg(finished).arg(ms), "finished, < 4500 ms");
        if (!finished) return;
        check("stress: cancelled evaluation still returns one result per line", results.size() == 3,
              QString::number(results.size()), "3");
        check("stress: lines after the cancel point carry no result",
              results.size() == 3 && results.at(2).result.isEmpty() && results.at(1).result.isEmpty(),
              results.size() == 3 ? results.at(1).result + "|" + results.at(2).result : QStringLiteral("n/a"), "|");
        const QList<LineResult> again = bridge->evaluateDocument(QStringLiteral("2 + 2"));
        check("stress: evaluation works normally after a cancel",
              again.size() == 1 && again.at(0).ok && again.at(0).result == QStringLiteral("4"),
              again.isEmpty() ? QStringLiteral("no result") : again.at(0).result, "4");
    }

    // 2. The thread-safe surface (snapshot completions, cancel) is hammered from
    //    this thread while evaluations run on the worker. Calculator-touching
    //    calls (highlight, single completion, setters) are NOT made here: the
    //    contract in qalcbridge.h forbids driving libqalculate from two threads.
    {
        bridge->setDecimalPlaces(2);
        QString doc;
        for (int i = 0; i < 12; ++i)
            doc += QStringLiteral("Variable number %1 = %2 * 1.5\n").arg(i).arg(i + 1);
        doc += QStringLiteral("Variable number 3 + Variable number 4\n1 km to m\n20% of 500\n");

        std::atomic<bool> stop{false};
        std::atomic<int> evaluations{0};
        QFuture<void> worker = QtConcurrent::run([&]() {
            while (!stop.load()) {
                bridge->evaluateDocument(doc);
                ++evaluations;
            }
        });

        // Bounded by iterations as well as time: every reader that takes the
        // calculator mutex may wait for a whole document evaluation, and on a
        // slow runner an unbounded loop turned into minutes.
        QElapsedTimer t; t.start();
        int reads = 0;
        while (t.elapsed() < 1500 && reads < 2000) {
            bridge->getCompletions(QStringLiteral("Variable num"));
            bridge->getCompletions(QStringLiteral("kilo"));
            if (reads % 50 == 0) bridge->abortCalculation();   // supersede, like the GUI does
            ++reads;
        }
        stop.store(true);
        const bool finished = waitFinished(worker, 30000);
        check("stress: concurrent completions/highlighting during evaluation do not crash or hang",
              finished && reads > 0 && evaluations.load() > 0,
              QStringLiteral("finished=%1 %2 reads, %3 evaluations").arg(finished).arg(reads).arg(evaluations.load()), "finished, > 0 each");
        if (!finished) return; // the engine stays alive with its stuck worker

        // Worker is idle now: Calculator-touching calls are fine again from this thread.
        bridge->evaluateDocument(doc);
        const QStringList completions = bridge->getCompletions(QStringLiteral("Variable number 1"));
        check("stress: completion snapshot is consistent after the run",
              completions.size() == 3 /* 1, 10, 11 */,
              QString::number(completions.size()), "3");
        check("stress: highlight and single completion work after the concurrent phase",
              bridge->highlightLine(QStringLiteral("# note")).contains("<span") && bridge->getCompletion(QStringLiteral("kil")).startsWith("kil"),
              bridge->getCompletion(QStringLiteral("kil")), "kil…");
    }

    // 3. Per-line result cache (audit cpu-energy #4): a heavy line is not
    //    calculated again while the user types below it, and nothing stale is
    //    ever served when the lines above, the variables, the poisoned lines,
    //    the settings or the rates change.
    {
        bridge->setDecimalPlaces(3);
        const QString heavy = QStringLiteral("sum(sin(x), 1, 3 * 10^4, x)");
        QElapsedTimer t; t.start();
        const QList<LineResult> first = bridge->evaluateDocument(heavy + QStringLiteral("\n2 + 2"));
        const qint64 firstMs = t.elapsed();
        t.restart();
        const QList<LineResult> typed = bridge->evaluateDocument(heavy + QStringLiteral("\n2 + 23"));
        const qint64 typedMs = t.elapsed();
        check("cache: typing below a heavy line does not recalculate it",
              first.size() == 2 && typed.size() == 2 && typed.at(0).result == first.at(0).result
                  && typed.at(1).result == QStringLiteral("25") && typedMs * 3 < firstMs,
              QStringLiteral("%1 ms then %2 ms, '%3' / '%4'").arg(firstMs).arg(typedMs)
                  .arg(first.value(0).result, typed.value(0).result),
              "second run < 1/3 of the first, same heavy result, 25");

        t.restart();
        const QList<LineResult> above = bridge->evaluateDocument(QStringLiteral("1 + 12\n") + heavy);
        const qint64 aboveMs = t.elapsed();
        check("cache: typing above a line that uses no variable does not recalculate it",
              above.size() == 2 && above.at(1).result == first.at(0).result && aboveMs * 3 < firstMs,
              QStringLiteral("%1 ms (first run %2 ms)").arg(aboveMs).arg(firstMs), "< 1/3 of the first run");

        // Same document, evaluated before and after another one that shares
        // lines with it, must give the same answers.
        auto stable = [&](const char *name, const QString &doc, const QString &other) {
            const QList<LineResult> before = bridge->evaluateDocument(doc);
            bridge->evaluateDocument(other);
            const QList<LineResult> after = bridge->evaluateDocument(doc);
            QStringList a, b;
            for (const LineResult &r : before) a << goldenLineOutput(r);
            for (const LineResult &r : after) b << goldenLineOutput(r);
            check(name, a == b, b.join(QStringLiteral(" | ")), qPrintable(a.join(QStringLiteral(" | "))));
        };
        stable("cache: a changed assignment above is not served from the cache",
               QStringLiteral("a = 5\na * 3"), QStringLiteral("a = 2\na * 3"));
        stable("cache: a unit-named variable defined below changes the line above",
               QStringLiteral("10 h to min\nh = 2"), QStringLiteral("10 h to min"));
        stable("cache: a variable defined below and used above",
               QStringLiteral("price * 2\nprice = 4"), QStringLiteral("price * 2"));

        const QList<LineResult> skipped = bridge->evaluateDocument(QStringLiteral("x1 = 3\nx1 + 1"), {}, {0});
        const QList<LineResult> lifted = bridge->evaluateDocument(QStringLiteral("x1 = 3\nx1 + 1"));
        check("cache: lifting a poisoned line recalculates the lines below it",
              skipped.size() == 2 && lifted.size() == 2 && lifted.at(1).result == QStringLiteral("4"),
              lifted.value(1).result, "4");

        bridge->setDecimalPlaces(2);
        const QString third2 = bridge->evaluateDocument(QStringLiteral("1/3")).value(0).result;
        bridge->setDecimalPlaces(4);
        const QString third4 = bridge->evaluateDocument(QStringLiteral("1/3")).value(0).result;
        check("cache: decimal places are part of the key", third2 == QStringLiteral("0.33") && third4 == QStringLiteral("0.3333"),
              third2 + " / " + third4, "0.33 / 0.3333");
        bridge->setDecimalPlaces(2);

        const QString eurBefore = bridge->evaluateDocument(QStringLiteral("100 USD to EUR")).value(0).result;
        bridge->applyFiatRates(QJsonObject{{QStringLiteral("EUR"), 2.5}});
        const QString eurChanged = bridge->evaluateDocument(QStringLiteral("100 USD to EUR")).value(0).result;
        bridge->applyFiatRates(QJsonObject{{QStringLiteral("EUR"), 1.25}});
        check("cache: new exchange rates are not answered from the cache",
              !eurBefore.isEmpty() && eurChanged != eurBefore && eurChanged.contains(QStringLiteral("40")),
              eurBefore + " -> " + eurChanged, "EUR 80 -> EUR 40");

        t.restart();
        const QList<LineResult> clock1 = bridge->evaluateDocument(QStringLiteral("t0 = now\nt0 + 1 s"));
        check("cache: lines below a clock reading are always recalculated",
              clock1.size() == 2 && clock1.at(1).ok, clock1.value(1).result, "a time");
    }
}

// ── Engine process: protocol, supersede, stall recovery, crash recovery ─────
// The GUI must survive anything libqalculate does. These tests drive the real
// numi-kde-engine binary from the build directory through EngineClient.
static QList<LineResult> evaluateAndWait(EngineClient &engine, quint64 gen, const QString &source, int timeoutMs, bool *ok) {
    QList<LineResult> out;
    QEventLoop loop;
    bool got = false;
    QMetaObject::Connection c = QObject::connect(&engine, &EngineClient::evaluated, &loop,
        [&](quint64 g, const QList<LineResult> &lines) { if (g == gen) { out = lines; got = true; loop.quit(); } });
    QTimer::singleShot(timeoutMs, &loop, &QEventLoop::quit);
    engine.evaluate(gen, source);
    loop.exec();
    QObject::disconnect(c);
    *ok = got;
    return out;
}

static void runEngineProcessSuite() {
    // Progress events are rate-limited (audit cpu-energy #5): one message per
    // line used to cost a wakeup and a JSON round in both processes.
    {
        QProcess proc;
        proc.start(EngineClient::enginePath(), {});
        proc.waitForStarted(5000);
        QStringList doc;
        for (int i = 0; i < 300; ++i) doc << QStringLiteral("%1 + %2 * 3").arg(i).arg(i + 1);
        const QJsonObject req{{QStringLiteral("op"), QStringLiteral("evaluate")}, {QStringLiteral("id"), 7},
                              {QStringLiteral("source"), doc.join(QLatin1Char('\n'))}, {QStringLiteral("skip"), QJsonArray()}};
        proc.write(QJsonDocument(req).toJson(QJsonDocument::Compact) + '\n');
        QElapsedTimer t; t.start();
        int progressEvents = 0;
        bool done = false;
        int lines = 0;
        while (!done && t.elapsed() < 20000 && proc.waitForReadyRead(20000)) {
            while (proc.canReadLine()) {
                const QJsonObject m = QJsonDocument::fromJson(proc.readLine()).object();
                if (m.value(QStringLiteral("ev")).toString() == QStringLiteral("progress")) ++progressEvents;
                else if (m.value(QStringLiteral("id")).toInt() == 7 && m.contains(QStringLiteral("lines"))) {
                    lines = m.value(QStringLiteral("lines")).toArray().size();
                    done = true;
                }
            }
        }
        const qint64 ms = t.elapsed();
        proc.closeWriteChannel();
        proc.waitForFinished(3000);
        check("engine: progress events are rate-limited (at most one per 250 ms)",
              done && lines == 300 && progressEvents <= ms / 250 + 2,
              QStringLiteral("%1 events in %2 ms for %3 lines").arg(progressEvents).arg(ms).arg(lines), "<= ms/250 + 2, 300 lines");
    }

    EngineClient engine;
    engine.setWatchdogMs(1500);
    check("engine: binary found next to the test binary / in libexec", QFile::exists(EngineClient::enginePath()),
          EngineClient::enginePath(), "existing file");
    check("engine: process starts", engine.start(), engine.isRunning() ? "running" : "not running", "running");

    bool ok = false;
    {
        engine.configure(2, QStringLiteral("USD"));
        const QList<LineResult> r = evaluateAndWait(engine, 1, QStringLiteral("2 + 2\n1 km to m\n100 USD to EUR"), 10000, &ok);
        check("engine: evaluate round trip returns one result per line",
              ok && r.size() == 3 && r.at(0).result == "4" && r.at(1).result == "1,000 m" && r.at(2).result == "EUR 80",
              ok ? (r.size() == 3 ? r.at(0).result + " | " + r.at(1).result + " | " + r.at(2).result : QString::number(r.size())) : "timeout",
              "4 | 1,000 m | EUR 80");
        check("engine: highlighted HTML travels with the result", ok && r.size() == 3 && !r.at(0).highlightedHtml.isEmpty(),
              ok && r.size() == 3 ? r.at(0).highlightedHtml.left(40) : "n/a", "non-empty html");
    }
    {
        const QStringList c = engine.completions(QStringLiteral("5 kilo"));
        check("engine: synchronous completions answer", !c.isEmpty() && c.first().startsWith("kilo"), c.join(" | ").left(80), "kilo… entries");
        const QString h = engine.highlight(QStringLiteral("# note"));
        check("engine: synchronous highlight answers", h.contains("<span") && h.contains("note"), h.left(60), "html span around the comment");
    }
    {
        // A stalled calculation: watchdog kills the engine, poisons the line,
        // reports partial results, and the engine comes back for the next document.
        QSignalSpy restarted(&engine, &EngineClient::engineRestarted);
        QElapsedTimer t; t.start();
        const QList<LineResult> r = evaluateAndWait(engine, 2, QStringLiteral("1 + 1\nsum(sin(x), 1, 10^9, x)\n3 + 3"), 20000, &ok);
        const qint64 ms = t.elapsed();
        check("engine: stalled line is reported as timed out within the watchdog budget",
              ok && r.size() == 3 && !r.at(1).ok && r.at(1).error.contains("too long") && ms < 8000,
              ok ? QStringLiteral("%1 ms, line2='%2'").arg(ms).arg(r.size() == 3 ? r.at(1).error : "n/a") : "timeout",
              "< 8000 ms, 'Calculation took too long'");
        restarted.wait(5000);
        check("engine: process is restarted after a stall", restarted.count() >= 1 && engine.isRunning(),
              QStringLiteral("restarts=%1 running=%2").arg(restarted.count()).arg(engine.isRunning()), "restarts>=1 running");
        check("engine: the poisoned line is the one that stalled", ok && r.size() == 3 && r.at(0).ok && r.at(2).ok,
              ok && r.size() == 3 ? QStringLiteral("%1 %2 %3").arg(r.at(0).ok).arg(r.at(1).ok).arg(r.at(2).ok) : "n/a", "1 0 1");

        // Same document again: the poisoned line is skipped, the rest computes normally and fast.
        t.restart();
        const QList<LineResult> again = evaluateAndWait(engine, 3, QStringLiteral("1 + 1\nsum(sin(x), 1, 10^9, x)\n3 + 3"), 10000, &ok);
        check("engine: poisoned line is skipped on re-evaluation, other lines computed",
              ok && again.size() == 3 && again.at(0).result == "2" && !again.at(1).ok && again.at(2).result == "6" && t.elapsed() < 3000,
              ok ? QStringLiteral("%1 | %2 | %3 in %4 ms").arg(again.value(0).result, again.value(1).error, again.value(2).result).arg(t.elapsed()) : "timeout",
              "2 | Calculation took too long | 6, fast");

        // Editing the line lifts the poison.
        const QList<LineResult> edited = evaluateAndWait(engine, 4, QStringLiteral("sum(sin(x), 1, 10, x)"), 10000, &ok);
        check("engine: a changed line is evaluated again", ok && edited.size() == 1 && edited.at(0).ok,
              ok && edited.size() == 1 ? edited.at(0).result : "timeout", "1.41");
    }
    {
        // A crash: reported, restarted, and the next evaluation works.
        QSignalSpy restarted(&engine, &EngineClient::engineRestarted);
        engine.debugCrashEngine();
        restarted.wait(5000);
        const QList<LineResult> r = evaluateAndWait(engine, 5, QStringLiteral("6 * 7"), 10000, &ok);
        check("engine: after a crash the engine is respawned and answers", restarted.count() >= 1 && ok && r.size() == 1 && r.at(0).result == "42",
              QStringLiteral("restarts=%1 result=%2").arg(restarted.count()).arg(ok && r.size() == 1 ? r.at(0).result : "timeout"), "restarts>=1 result=42");
        check("engine: restart counter is exposed", engine.restartCount() >= 2, QString::number(engine.restartCount()), ">= 2");
    }
    {
        // Superseding: only the newest generation is delivered.
        QList<quint64> delivered;
        QEventLoop loop;
        QObject::connect(&engine, &EngineClient::evaluated, &loop, [&](quint64 g, const QList<LineResult> &) {
            delivered << g; if (g == 12) loop.quit(); });
        QTimer::singleShot(10000, &loop, &QEventLoop::quit);
        engine.evaluate(10, QStringLiteral("sum(sin(x), 1, 10^5, x)"));
        engine.evaluate(11, QStringLiteral("sum(sin(x), 1, 10^5, x)\n1"));
        engine.evaluate(12, QStringLiteral("7 * 6"));
        loop.exec();
        check("engine: the newest document is delivered after rapid supersedes", delivered.contains(12),
              QStringLiteral("delivered generations: %1").arg([&]{ QStringList l; for (auto g : delivered) l << QString::number(g); return l.join(","); }()), "… 12");
    }
    {
        // Assigning to a name libqalculate defines itself (the unknown x, the
        // constant e) used to replace its global object; the next document that
        // relied on it (sum/integrate/diff default variable) crashed the engine.
        const int restartsBefore = engine.restartCount();
        struct Step { QString source; QString expected; };
        const QList<Step> steps = {
            {QStringLiteral("x = 5"), QStringLiteral("5")},
            {QStringLiteral("sum(x^2, 1, 10, x)"), QStringLiteral("385")},
            {QStringLiteral("x = 5"), QStringLiteral("5")},
            {QStringLiteral("integrate(x^2, 0, 3)"), QStringLiteral("9")},
            {QStringLiteral("x = 5"), QStringLiteral("5")},
            {QStringLiteral("diff(x^3)"), QStringLiteral("3x^2")},
            {QStringLiteral("y = 2"), QStringLiteral("2")},
            {QStringLiteral("sum(y^2, 1, 3, y)"), QStringLiteral("14")},
            {QStringLiteral("x = 5\nx * 2"), QStringLiteral("10")},
            {QStringLiteral("e = 3"), QStringLiteral("3")},
            {QStringLiteral("round(e, 2)"), QStringLiteral("2.72")},
        };
        quint64 gen = 100;
        for (const Step &step : steps) {
            const QList<LineResult> r = evaluateAndWait(engine, ++gen, step.source, 10000, &ok);
            const QString got = ok && !r.isEmpty() ? (r.last().ok ? r.last().result : r.last().error) : QStringLiteral("timeout");
            const QByteArray name = QStringLiteral("engine: global variable names survive user assignments: %1")
                                        .arg(QString(step.source).replace('\n', QLatin1String("; "))).toUtf8();
            check(name.constData(), got == step.expected, got, step.expected.toUtf8().constData());
        }
        check("engine: no engine restart after assigning x/y/e", engine.restartCount() == restartsBefore,
              QString::number(engine.restartCount() - restartsBefore), "0");
    }
    {
        // Sync replies must not pile up: the engine acknowledges every cancel and
        // configure, and those acks used to stay in EngineClient forever (one per
        // keystroke on a document long enough to still be running).
        QString doc;
        for (int i = 1; i <= 300; ++i)
            doc += QStringLiteral("%1 * 3 + sqrt(%1) to km\n").arg(i);
        quint64 gen = 200;
        for (int i = 0; i < 150; ++i) {
            engine.evaluate(++gen, doc + QString::number(i));
            if (i % 10 == 0) {
                engine.configure(2, QStringLiteral("USD"));
                engine.highlight(QStringLiteral("1 + %1").arg(i));
            }
            QElapsedTimer t; t.start();
            while (t.elapsed() < 15)
                QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        }
        const QList<LineResult> r = evaluateAndWait(engine, ++gen, QStringLiteral("6 * 7"), 20000, &ok);
        check("engine: still answers after a typing burst on a long document", ok && r.size() == 1 && r.at(0).result == "42",
              ok && r.size() == 1 ? r.at(0).result : "timeout", "42");
        QElapsedTimer settle; settle.start();
        while (settle.elapsed() < 500)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        check("engine: no sync replies are retained after the burst (cancel/configure acks dropped)",
              engine.pendingSyncReplies() == 0, QString::number(engine.pendingSyncReplies()), "0");
    }
    {
        // Found by the differential fuzz (audit follow-up): in 0.1.91 the document
        // "x = h + 1" followed by one that sums over x crashed the engine with
        // SIGSEGV (the assignment replaced libqalculate's global x). Replays the
        // minimised sequence, then a seeded random edit sequence over the golden
        // documents; the engine must never restart.
        const int restartsBefore = engine.restartCount();
        quint64 gen = 400;
        evaluateAndWait(engine, ++gen, QStringLiteral("x = h + 1"), 10000, &ok);
        const QList<LineResult> r = evaluateAndWait(engine, ++gen, QStringLiteral("y = 4\nsum(x * y, 1, 3, x)"), 10000, &ok);
        const QString got = ok && r.size() == 2 ? (r.at(1).ok ? r.at(1).result : r.at(1).error) : QStringLiteral("timeout");
        check("engine: fuzz case x = h + 1, then sum over x in the next document", got == "24", got, "24");

        QStringList pool;
        QList<QStringList> docs;
        const QDir goldenDir(QStringLiteral(NUMI_KDE_TEST_FIXTURES "/golden"));
        for (const QString &name : goldenDir.entryList({QStringLiteral("*.numi")}, QDir::Files, QDir::Name)) {
            QFile f(goldenDir.filePath(name));
            if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
                continue;
            const QStringList lines = QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'));
            docs.append(lines);
            for (const QString &l : lines)
                if (!l.isEmpty() && !l.startsWith(QLatin1String("# decimals")))
                    pool.append(l);
        }
        QRandomGenerator rng(20261223);
        int evaluations = 0;
        int answered = 0;
        for (QStringList doc : std::as_const(docs)) {
            for (int step = 0; step < 6; ++step) {
                const double roll = rng.generateDouble();
                const int k = rng.bounded(doc.size() + 1);
                if (roll < 0.35)
                    doc.insert(k, pool.at(rng.bounded(pool.size())));
                else if (roll < 0.6 && !doc.isEmpty())
                    doc.removeAt(qMin(k, doc.size() - 1));
                else if (roll < 0.8 && !doc.isEmpty())
                    doc[qMin(k, doc.size() - 1)] += QStringList{"1", " ", "0", "+1"}.at(rng.bounded(4));
                else
                    doc.append(pool.at(rng.bounded(pool.size())));
                bool answeredOk = false;
                evaluateAndWait(engine, ++gen, doc.join(QLatin1Char('\n')), 20000, &answeredOk);
                ++evaluations;
                answered += answeredOk ? 1 : 0;
            }
        }
        check("engine: seeded random edits over the golden documents are all answered", answered == evaluations,
              QStringLiteral("%1 of %2").arg(answered).arg(evaluations), "all");
        check("engine: no engine restart during the random edits", engine.restartCount() == restartsBefore,
              QString::number(engine.restartCount() - restartsBefore), "0");
    }
    {
        // MathStructure::expand() ran after calculate(), outside libqalculate's
        // time control: this line spent minutes there and only the 6 s watchdog
        // stopped it (engine killed, line poisoned). It now stays below the watchdog.
        engine.setWatchdogMs(6000);   // the production watchdog
        const int restartsBefore = engine.restartCount();
        QElapsedTimer t;
        t.start();
        const QList<LineResult> r = evaluateAndWait(engine, 500, QStringLiteral("(x+y)^60 / (x-y)^60 + 1\n2 + 2"), 20000, &ok);
        const qint64 elapsed = t.elapsed();
        check("engine: a slow expand() obeys the per-line time limit", ok && elapsed < 5500,
              ok ? QStringLiteral("%1 ms").arg(elapsed) : QStringLiteral("timeout"), "< 5500 ms");
        check("engine: the line after a slow expand() is calculated", ok && r.size() == 2 && r.at(1).result == "4",
              ok && r.size() == 2 ? r.at(1).result : QStringLiteral("no result"), "4");
        check("engine: no restart for a slow expand()", engine.restartCount() == restartsBefore,
              QString::number(engine.restartCount() - restartsBefore), "0");
        engine.setWatchdogMs(1500);
    }
}

int main(int argc, char *argv[]) {
    // `numi-kde-tests locale de_DE.UTF-8 [--record]` runs the golden documents of
    // fixtures/golden-locale/de_DE under that locale; every other suite is en_US.
    const bool localeSuite = argc > 2 && std::strcmp(argv[1], "locale") == 0;
    const QByteArray pinnedLocale = localeSuite ? QByteArray(argv[2]) : QByteArray("en_US.UTF-8");
    QTemporaryDir tempHome;
    if (!tempHome.isValid()) {
        std::printf("Unable to create temporary HOME for tests\n");
        return 1;
    }

    qputenv("HOME", tempHome.path().toUtf8());
    qputenv("XDG_CONFIG_HOME", tempHome.filePath(".config").toUtf8());
    qputenv("XDG_CACHE_HOME", tempHome.filePath(".cache").toUtf8());
    qputenv("XDG_DATA_HOME", tempHome.filePath(".local/share").toUtf8());
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM"))
        qputenv("QT_QPA_PLATFORM", "offscreen");
    // libqalculate's Calculator() re-reads the locale from the environment
    // (setlocale(LC_ALL, "")), so the environment itself has to be pinned.
    qputenv("LC_ALL", pinnedLocale);
    qputenv("LANG", pinnedLocale);

    // Deterministic, network-free exchange rates: QalcBridge loads them from
    // the cache file, and NUMI_KDE_OFFLINE_RATES stops it from fetching live ones.
    qputenv("NUMI_KDE_OFFLINE_RATES", "1");

    QApplication app(argc, argv);
    app.setApplicationName("numi-kde-test");
    app.setOrganizationName("numi-kde");
    // Number formatting must not depend on the machine: smartFormat() uses the
    // default QLocale, libqalculate's digit grouping reads the C locale at
    // Calculator construction. Pin both to en_US before any QalcBridge exists.
    if (localeSuite) {
        if (!std::setlocale(LC_ALL, pinnedLocale.constData())) {
            // ctest reports exit code 77 as "skipped" (SKIP_RETURN_CODE), never as passed.
            std::printf("SKIP: locale %s unavailable (install its glibc-langpack)\n", pinnedLocale.constData());
            return 77;
        }
        QLocale::setDefault(QLocale(QString::fromLatin1(pinnedLocale.left(pinnedLocale.indexOf('.')))));
    } else {
        QLocale::setDefault(QLocale(QLocale::English, QLocale::UnitedStates));
        if (!std::setlocale(LC_ALL, "en_US.UTF-8"))
            std::printf("WARNING: en_US.UTF-8 locale unavailable (install glibc-langpack-en); golden results may differ\n");
    }
    {
        // In-process QalcBridge (this test binary) and the numi-kde-engine child
        // (application name "numi-kde") read their rate cache from different
        // directories under XDG_CACHE_HOME; install the fixture in both.
        const QStringList cacheDirs = {
            QStandardPaths::writableLocation(QStandardPaths::CacheLocation),
            tempHome.filePath(".cache/numi-kde"),
            tempHome.filePath(".cache/numi-kde/numi-kde"),   // org/app layout used by Qt for CacheLocation
        };
        for (const QString &cacheDir : cacheDirs) {
            QDir().mkpath(cacheDir);
            if (!QFile::copy(QStringLiteral(NUMI_KDE_TEST_FIXTURES "/rates.json"), cacheDir + "/rates.json"))
                std::printf("WARNING: could not install rates fixture into %s\n", qPrintable(cacheDir));
        }
    }

    const QString suite = argc > 1 ? QString::fromLocal8Bit(argv[1]) : QStringLiteral("qalc");

    if (suite == QStringLiteral("documentmodel")) {
        std::printf("=== numi-kde DocumentModel Test Suite ===\n\n");
        runDocumentModelSuite();
    } else if (suite == QStringLiteral("editor")) {
        std::printf("=== numi-kde Editor Key Handler Test Suite ===\n\n");
        runEditorSuite();
        runMainWindowSuite();
    } else if (suite == QStringLiteral("kwinrules")) {
        std::printf("=== numi-kde KWin Rules Test Suite ===\n\n");
        runKWinRulesSuite();
        std::printf("\n=== numi-kde Window Memory Test Suite ===\n\n");
        runWindowMemorySuite();
    } else if (suite == QStringLiteral("integration")) {
        std::printf("=== numi-kde KDE Integration: Global Shortcut ===\n\n");
        runShortcutSuite();
        std::printf("\n=== numi-kde Settings Accessibility Test Suite ===\n\n");
        runSettingsAccessibilitySuite();
    } else if (suite == QStringLiteral("kwinscript")) {
        std::printf("=== numi-kde KWin Script Test Suite ===\n\n");
        runKWinScriptSuite();
        std::printf("\n=== numi-kde D-Bus Contract Test Suite ===\n\n");
        runDBusContractSuite();
    } else if (suite == QStringLiteral("golden")) {
        const bool record = argc > 2 && QString::fromLocal8Bit(argv[2]) == QStringLiteral("--record");
        std::printf("=== numi-kde Golden Document Test Suite%s ===\n\n", record ? " (recording)" : "");
        runGoldenSuite(record);
    } else if (localeSuite) {
        const bool record = argc > 3 && QString::fromLocal8Bit(argv[3]) == QStringLiteral("--record");
        const QString name = QString::fromLatin1(pinnedLocale.left(pinnedLocale.indexOf('.')));
        std::printf("=== numi-kde Golden Documents under %s%s ===\n\n", qPrintable(name), record ? " (recording)" : "");
        runGoldenSuite(record, QStringLiteral("golden-locale/") + name);
    } else if (suite == QStringLiteral("stress")) {
        std::printf("=== numi-kde Engine Stress Test Suite ===\n\n");
        runEngineStressSuite();
    } else if (suite == QStringLiteral("engine")) {
        std::printf("=== numi-kde Engine Process Test Suite ===\n\n");
        runEngineProcessSuite();
    } else if (suite == QStringLiteral("history")) {
        std::printf("=== numi-kde History Test Suite ===\n\n");
        runHistorySuite();
    } else {
        std::printf("=== numi-kde QalcBridge Test Suite ===\n\n");
        QalcBridge bridge;
        bridge.setDecimalPlaces(3);
        runSuite(bridge);
        runCompletionAndErrorSuite(bridge);
    }

    std::printf("\n=== Results: %d passed, %d failed ===\n", passed, failed);
    if (suite == QStringLiteral("stress")) {
        // The stress engine is deliberately leaked (see runEngineStressSuite);
        // skip static destructors that could wait on its calculation thread.
        std::fflush(stdout);
        std::_Exit(failed > 0 ? 1 : 0);
    }
    return failed > 0 ? 1 : 0;
}

#include "qalc_test.moc"
