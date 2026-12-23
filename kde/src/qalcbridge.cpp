/**
 * Portions Copyright (c) Nikolas
 * Original MIT License: https://github.com/nikolaeu/numi/blob/master/license.txt
 * Modified by DMYTRO SKORIN under Apache License 2.0
 */

#include "qalcbridge.h"
#include "syntaxhighlighter.h"
#include <libqalculate/qalculate.h>

#ifndef NUMI_KDE_VERSION
#define NUMI_KDE_VERSION "0.0.0"
#endif
#include <QDebug>
#include <QStringList>
#include <QRegularExpression>
#include <QSet>
#include <QJsonDocument>
#include <QJsonArray>
#include <QUrl>
#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QNetworkReply>
#include <QDateTime>
#include <QTime>
#include <QLocale>
#include <QDir>
#include <QFile>
#include <QStandardPaths>
#include <algorithm>
#include <functional>
#include <cmath>

// Top-50 crypto CoinGecko IDs → ticker symbols
static const QList<QPair<QString,QString>> CRYPTO_LIST = {
    {"bitcoin","BTC"}, {"ethereum","ETH"}, {"tether","USDT"}, {"binancecoin","BNB"},
    {"solana","SOL"}, {"ripple","XRP"}, {"usd-coin","USDC"}, {"staked-ether","STETH"},
    {"dogecoin","DOGE"}, {"the-open-network","TON"}, {"cardano","ADA"},
    {"avalanche-2","AVAX"}, {"tron","TRX"}, {"shiba-inu","SHIB"},
    {"polkadot","DOT"}, {"bitcoin-cash","BCH"}, {"chainlink","LINK"},
    {"near","NEAR"}, {"litecoin","LTC"}, {"uniswap","UNI"},
    {"aptos","APT"}, {"internet-computer","ICP"}, {"cosmos","ATOM"},
    {"cronos","CRO"}, {"ethereum-classic","ETC"}, {"stellar","XLM"},
    {"filecoin","FIL"}, {"monero","XMR"}, {"okb","OKB"},
    {"hedera-hashgraph","HBAR"}, {"immutable-x","IMX"},
    {"vechain","VET"}, {"arbitrum","ARB"}, {"algorand","ALGO"},
    {"the-sandbox","SAND"}, {"decentraland","MANA"}, {"aave","AAVE"},
    {"quant-network","QNT"}, {"theta-token","THETA"}, {"elrond-erd-2","EGLD"},
    {"axie-infinity","AXS"}, {"eos","EOS"}, {"flow","FLOW"},
    {"tezos","XTZ"}, {"bitcoin-sv","BSV"}, {"neo","NEO"},
    {"kucoin-shares","KCS"}, {"iota","IOTA"}, {"pancakeswap-token","CAKE"},
    {"gala","GALA"}
};

QalcBridge::QalcBridge(QObject *parent) : QObject(parent) {
    m_calc = new Calculator();
    m_calc->loadGlobalDefinitions();
    m_calc->loadExchangeRates();
    m_highlighter = new SyntaxHighlighter(m_calc);

    m_nam = new QNetworkAccessManager(this);
    loadRatesFromCache();

    // Fetch on startup, then refresh every hour.
    m_ratesRefreshTimer = new QTimer(this);
    m_ratesRefreshTimer->setInterval(60 * 60 * 1000);
    connect(m_ratesRefreshTimer, &QTimer::timeout, this, [this]() {
        fetchFiatRates();
        fetchCryptoRates();
    });

    // Tests set NUMI_KDE_OFFLINE_RATES: rates come only from the cache file
    // (a fixture), so results never depend on the network or live prices.
    if (qEnvironmentVariableIsSet("NUMI_KDE_OFFLINE_RATES"))
        return;

    m_ratesRefreshTimer->start();
    {
        QMutexLocker locker(&m_calcMutex);
        rebuildNameIndexLocked();
    }

    fetchFiatRates();
    fetchCryptoRates();
}

// Builds the unit / currency / function name list used by getCompletions().
// Must be called with m_calcMutex held; publishes under m_snapshotMutex.
void QalcBridge::rebuildNameIndexLocked() {
    static const QRegularExpression plainName(QStringLiteral("^[A-Za-z][A-Za-z0-9_]*$"));
    QList<NameEntry> index;
    auto add = [&](const std::string &rawName, const std::string &rawTitle, NameKind kind) {
        const QString name = QString::fromStdString(rawName);
        if (name.size() < 2 || !plainName.match(name).hasMatch()) return;
        QString title = QString::fromStdString(rawTitle);
        if (title == name) title.clear();
        // Functions are inserted with their opening parenthesis.
        index.append({kind == NameKind::Function ? name + QLatin1Char('(') : name, title, kind});
    };
    for (size_t i = 0; ; ++i) {
        Unit *u = m_calc->getUnit(i);
        if (!u) break;
        if (!u->isActive() || u->isHidden()) continue;
        const NameKind kind = u->isCurrency() ? NameKind::Currency : NameKind::Unit;
        // Currency units created from exchange rates carry only name(), no name list.
        add(u->name(), u->title(true), kind);
        for (size_t j = 0; j < u->countNames(); ++j)
            add(u->getName(j).name, u->title(true), kind);
    }
    for (size_t i = 0; ; ++i) {
        MathFunction *f = m_calc->getFunction(i);
        if (!f) break;
        if (!f->isActive() || f->isHidden()) continue;
        add(f->name(), f->title(true), NameKind::Function);
        for (size_t j = 0; j < f->countNames(); ++j)
            add(f->getName(j).name, f->title(true), NameKind::Function);
    }
    std::sort(index.begin(), index.end(), [](const NameEntry &a, const NameEntry &b) {
        if (a.name.size() != b.name.size()) return a.name.size() < b.name.size();
        return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
    });
    index.erase(std::unique(index.begin(), index.end(),
                            [](const NameEntry &a, const NameEntry &b) { return a.name == b.name && a.kind == b.kind; }),
                index.end());
    QMutexLocker snapshotLock(&m_snapshotMutex);
    m_nameIndex = std::move(index);
    m_nameIndexDirty = false;
}

QalcBridge::~QalcBridge() {
    abortCalculation();
    delete m_highlighter;
    // Calculator's destructor joins its calculation thread. If that thread is
    // still busy (a timed-out line that libqalculate had to force-stop), the
    // join can block forever; leaking the engine at shutdown is the lesser evil.
    if (!m_calc->busy())
        delete m_calc;
}

QalcBridge::NetworkStatus QalcBridge::networkStatus() const
{
    if (m_fiatStatus == NetworkStatus::Fetching || m_cryptoStatus == NetworkStatus::Fetching)
        return NetworkStatus::Fetching;
    if (m_fiatStatus == NetworkStatus::Success && m_cryptoStatus == NetworkStatus::Success)
        return NetworkStatus::Success;
    if (m_fiatStatus == NetworkStatus::Idle && m_cryptoStatus == NetworkStatus::Idle)
        return NetworkStatus::Idle;
    if (m_fiatStatus == NetworkStatus::Error && m_cryptoStatus == NetworkStatus::Error)
        return NetworkStatus::Error;
    return NetworkStatus::Partial;
}

void QalcBridge::fetchFiatRates() {
    m_fiatStatus = NetworkStatus::Fetching;
    emit networkStatusChanged();

    QNetworkRequest req(QUrl(QStringLiteral("https://api.frankfurter.dev/v2/rates?base=USD")));
    req.setTransferTimeout(10000);
    req.setRawHeader("User-Agent", "numi-kde/" NUMI_KDE_VERSION);
    auto *reply = m_nam->get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        onFiatReply(reply);
    });
}

void QalcBridge::fetchCryptoRates() {
    m_cryptoStatus = NetworkStatus::Fetching;
    emit networkStatusChanged();

    QStringList ids;
    for (const auto &p : CRYPTO_LIST)
        ids << p.first;

    const QString url = QStringLiteral("https://api.coingecko.com/api/v3/simple/price?ids=")
                        + ids.join(QLatin1Char(','))
                        + QStringLiteral("&vs_currencies=usd");
    QNetworkRequest req{QUrl(url)};
    req.setTransferTimeout(10000);
    req.setRawHeader("User-Agent", "numi-kde/" NUMI_KDE_VERSION);
    auto *reply = m_nam->get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        onCryptoReply(reply);
    });
}

void QalcBridge::onFiatReply(QNetworkReply *reply) {
    reply->deleteLater();
    if (reply->error() != QNetworkReply::NoError) {
        m_fiatStatus = NetworkStatus::Error;
        emit networkStatusChanged();
        return;
    }

    const QJsonDocument document = QJsonDocument::fromJson(reply->readAll());
    QJsonObject usdRates;
    usdRates.insert(QStringLiteral("USD"), 1.0);

    if (document.isArray()) {
        const QJsonArray rows = document.array();
        for (const QJsonValue &value : rows) {
            const QJsonObject row = value.toObject();
            if (row.value(QStringLiteral("base")).toString().toUpper() != QStringLiteral("USD"))
                continue;

            const QString quote = row.value(QStringLiteral("quote")).toString().toUpper();
            const double usdToCurrency = row.value(QStringLiteral("rate")).toDouble();
            if (!quote.isEmpty() && usdToCurrency > 0.0)
                usdRates.insert(quote, 1.0 / usdToCurrency);
        }
    } else {
        const QJsonObject quoteRates = document.object().value(QStringLiteral("rates")).toObject();
        for (auto it = quoteRates.constBegin(); it != quoteRates.constEnd(); ++it) {
            const double usdToCurrency = it.value().toDouble();
            if (usdToCurrency > 0.0)
                usdRates.insert(it.key().toUpper(), 1.0 / usdToCurrency);
        }
    }

    if (usdRates.size() > 1) {
        applyFiatRates(usdRates);
        saveRatesToCache(false, usdRates);
        m_fiatStatus = NetworkStatus::Success;
        emit networkStatusChanged();
        emit ratesUpdated();
    } else {
        qWarning() << "numi-kde: fiat rates response contained no usable rates (unexpected API format)";
        m_fiatStatus = NetworkStatus::Error;
        emit networkStatusChanged();
    }
}

void QalcBridge::onCryptoReply(QNetworkReply *reply) {
    reply->deleteLater();
    if (reply->error() != QNetworkReply::NoError) {
        m_cryptoStatus = NetworkStatus::Error;
        emit networkStatusChanged();
        return;
    }

    QJsonObject data = QJsonDocument::fromJson(reply->readAll()).object();
    QJsonObject rates;
    for (const auto &p : CRYPTO_LIST) {
        if (data.contains(p.first)) {
            double price = data[p.first].toObject()["usd"].toDouble();
            if (price > 0)
                rates[p.second] = price;
        }
    }
    if (!rates.isEmpty()) {
        applyCryptoRates(rates);
        saveRatesToCache(true, rates);
        m_cryptoStatus = NetworkStatus::Success;
        emit networkStatusChanged();
        emit ratesUpdated();
    } else {
        qWarning() << "numi-kde: crypto rates response contained no usable rates (unexpected API format or all prices zero)";
        m_cryptoStatus = NetworkStatus::Error;
        emit networkStatusChanged();
    }
}

// If a currency unit named `name` already exists and is one of our alias units
// based directly on USD, refresh its rate in place. Returns false when the unit
// is missing or is libqalculate's own (EUR-based) definition, in which case the
// caller replaces it. Avoids leaking a fresh AliasUnit on every hourly refresh.
bool QalcBridge::updateUsdAliasUnit(const QString &name, double usdPerUnit, Unit *usd) {
    Unit *existing = m_calc->getUnit(name.toStdString());
    if (!existing || existing->subtype() != SUBTYPE_ALIAS_UNIT)
        return false;
    auto *alias = static_cast<AliasUnit *>(existing);
    if (alias->firstBaseUnit() != usd || alias->isBuiltin())
        return false;
    alias->setExpression(std::to_string(usdPerUnit));
    return true;
}

void QalcBridge::applyFiatRates(const QJsonObject &rates) {
    QMutexLocker locker(&m_calcMutex);
    m_nameIndexDirty = true;
    m_lineCache.clear();   // cached results used the old rates

    Unit *usd = m_calc->getUnit("USD");
    if (!usd) return;

    for (const QString &symbol : rates.keys()) {
        const double usdPerCurrency = rates[symbol].toDouble();
        if (usdPerCurrency <= 0.0) continue;
        const QString normalized = symbol.toUpper();
        m_fiatUsdRates.insert(normalized, usdPerCurrency);

        if (normalized == QStringLiteral("USD"))
            continue;

        if (updateUsdAliasUnit(normalized, usdPerCurrency, usd))
            continue;

        auto *unit = new AliasUnit(
            "Currency",
            normalized.toStdString(),
            normalized.toStdString(),
            normalized.toStdString(),
            normalized.toStdString(),
            usd,
            std::to_string(usdPerCurrency),
            1,
            "",
            false,
            false,
            true
        );
        m_calc->addUnit(unit, true);
    }
}

void QalcBridge::applyCryptoRates(const QJsonObject &rates) {
    QMutexLocker locker(&m_calcMutex);
    m_nameIndexDirty = true;
    m_lineCache.clear();   // cached results used the old rates

    Unit *usd = m_calc->getUnit("USD");
    if (!usd) return;

    for (const QString &symbol : rates.keys()) {
        double price = rates[symbol].toDouble();
        if (price <= 0) continue;
        m_cryptoUsdRates.insert(symbol.toUpper(), price);

        if (updateUsdAliasUnit(symbol, price, usd))
            continue;

        // 1 crypto = price USD  →  relation = price (as string)
        auto *unit = new AliasUnit(
            "Cryptocurrency",       // category
            symbol.toStdString(),   // name
            symbol.toStdString(),   // plural
            symbol.toStdString(),   // singular
            symbol.toStdString(),   // title
            usd,                    // reference unit (USD)
            std::to_string(price),  // 1 symbol = price USD
            1,                      // exponent
            "",                     // inverse (empty = linear)
            false,                  // is_local
            false,                  // is_builtin
            true                    // is_active
        );
        m_calc->addUnit(unit, true); // true = replace if exists
    }
}

void QalcBridge::setDecimalPlaces(int places) {
    QMutexLocker locker(&m_calcMutex);
    m_decimalPlaces = places;
}

void QalcBridge::abortCalculation() {
    // Safe to call from any thread. The flag makes evaluateDocument() skip the
    // lines it has not reached yet. The line being calculated right now is
    // left to libqalculate's own per-line timeout: calling Calculator::abort()
    // from another thread races with that timeout machinery and has been seen
    // to hang the calculation thread on slow machines (CI), which would
    // freeze every later evaluation.
    m_abortRequested.store(true);
}

void QalcBridge::setDefaultCurrency(const QString &currency) {
    QMutexLocker locker(&m_calcMutex);
    const QString upper = currency.trimmed().toUpper();
    m_defaultCurrency = upper.isEmpty() ? QStringLiteral("USD") : upper;
}

// Format a number with exactly maxDecimals decimal places.
// Uses system locale for thousands separators and decimal point.
// libqalculate gives up on a single line after this long. The GUI's engine
// watchdog (EngineClient) sits above it and kills a stuck engine process.
static constexpr int kLineTimeoutMs = 3000;
// Helper evaluations inside one line (see "Arithmetic after a conversion"):
// three of them plus the line itself stay below the GUI watchdog (6 s).
static constexpr int kHelperTimeoutMs = 700;
// Longer lines are not conversions typed by a person; they skip these helpers.
static constexpr int kMaxConversionMathLength = 2000;

// Drops trailing zeros (and a dangling decimal point) from a formatted number.
static QString trimFraction(QString s, const QString &dec) {
    if (s.contains(dec)) {
        while (s.endsWith(QLatin1Char('0'))) s.chop(1);
        if (s.endsWith(dec)) s.chop(1);
    }
    return s;
}

// Human formatting of a double at up to `maxDecimals` places:
//  * .5 always rounds away from zero (2.5 → 3, -2.5 → -3), never banker's;
//  * magnitudes a double cannot show exactly (>= 1e15) and non-zero values
//    that would collapse to 0 at the requested precision use scientific
//    notation with `maxDecimals` (at least 3) significant decimals: 1.204e24.
static QString smartFormat(double value, int maxDecimals) {
    if (std::isinf(value) || std::isnan(value)) return QString::number(value);
    QLocale locale;
    const QString dec = locale.decimalPoint();
    const double magnitude = std::fabs(value);

    // Round half away from zero at the requested precision, then print exactly.
    // The nudge (a few units in the last place, relative to the value) keeps
    // halves that binary representation left a hair below .5 (1.005 →
    // 1.00499999…) rounding up like the user expects, without lifting values
    // that really are below the half (1.4999999995 stays 1 at 0 decimals).
    const double scale = std::pow(10.0, maxDecimals);
    const double scaled = value * scale;
    double rounded = value;
    if (std::fabs(scaled) < 9007199254740992.0) {              // 2^53: exact integer range
        rounded = std::round(scaled + std::copysign(std::fabs(scaled) * 0x1p-50, scaled)) / scale;
        if (rounded == 0.0) rounded = 0.0;                      // no "-0"
    }

    const bool tooLarge = magnitude >= 1e15;
    // At 0 decimals the user asked for integers: 0.4 → 0 is the expected
    // answer, not 4e-1. With decimals enabled, a non-zero value that would
    // vanish into "0" after rounding is shown in scientific notation instead
    // (0.0005 at 3 decimals rounds to 0.001 and stays a plain number).
    const bool tooSmall = maxDecimals > 0 && value != 0.0 && rounded == 0.0;
    if (tooLarge || tooSmall) {
        const int sig = std::max(3, maxDecimals);
        QString e = locale.toString(value, 'e', sig);          // 1.204000e+24
        const int ePos = e.indexOf(QLatin1Char('e'));
        if (ePos < 0) return e;
        QString mantissa = trimFraction(e.left(ePos), dec);
        int exponent = e.mid(ePos + 1).toInt();                 // handles "+24" / "-07"
        return mantissa + QLatin1Char('e') + QString::number(exponent);
    }

    if (maxDecimals == 0) return locale.toString(rounded, 'f', 0);
    return trimFraction(locale.toString(rounded, 'f', maxDecimals), dec);
}

// smartFormat for an exact libqalculate number: rounds the exact value half
// away from zero, so neither a double's representation error nor its 53-bit
// mantissa decide the last digit ((86.67 * 25525 + 34)^2 = …653.0625 → .063).
static QString smartFormat(const Number &number, int maxDecimals)
{
    const double value = number.floatValue();
    if (!number.isReal() || number.isInterval() || !number.isRational() || !std::isfinite(value))
        return smartFormat(value, maxDecimals);
    const double magnitude = std::fabs(value);
    if (magnitude >= 1e15)
        return smartFormat(value, maxDecimals);

    Number scaled(number);
    Number factor(10, 1);
    factor.raise(Number(maxDecimals, 1));
    scaled.multiply(factor);
    const bool negative = scaled.isNegative();
    scaled.abs();
    // Half away from zero on the magnitude: floor(|x| + 1/2).
    scaled.add(Number(1, 2));
    scaled.floor();
    if (scaled.isZero()) {
        if (maxDecimals > 0 && !number.isZero())
            return smartFormat(value, maxDecimals);   // scientific notation for tiny values
        return QStringLiteral("0");
    }
    bool overflow = false;
    const long int scaledInteger = scaled.lintValue(&overflow);
    if (overflow || scaledInteger < 0)
        return smartFormat(value, maxDecimals);
    QString digits = QString::number(qint64(scaledInteger));
    if (digits.size() <= maxDecimals)
        digits = QString(maxDecimals - digits.size() + 1, QLatin1Char('0')) + digits;
    const QString whole = digits.left(digits.size() - maxDecimals);
    QString fraction = digits.right(maxDecimals);
    while (fraction.endsWith(QLatin1Char('0'))) fraction.chop(1);

    QLocale locale;
    bool ok = false;
    const qlonglong wholeValue = whole.toLongLong(&ok);
    if (!ok)
        return smartFormat(value, maxDecimals);
    QString out = (negative ? QStringLiteral("-") : QString()) + locale.toString(wholeValue);
    if (!fraction.isEmpty())
        out += locale.decimalPoint() + fraction;
    return out;
}

static QString pluralize(int value, const QString &one, const QString &many)
{
    return QStringLiteral("%1 %2").arg(value).arg(value == 1 ? one : many);
}

static QString formatEnglishInteger(qint64 value)
{
    return QLocale(QLocale::English, QLocale::UnitedStates).toString(value);
}

static QString joinEnglishParts(const QStringList &parts)
{
    if (parts.size() <= 1)
        return parts.join(QString());
    if (parts.size() == 2)
        return QStringLiteral("%1 and %2").arg(parts.at(0), parts.at(1));

    QStringList head = parts;
    const QString last = head.takeLast();
    return QStringLiteral("%1 and %2").arg(head.join(QStringLiteral(", ")), last);
}

static QString formatDateSpan(QDate from, QDate to)
{
    if (from > to) {
        std::swap(from, to);
    }

    const qint64 totalDays = from.daysTo(to);
    QDate cursor = from;

    int years = 0;
    while (cursor.addYears(1).isValid() && cursor.addYears(1) <= to) {
        cursor = cursor.addYears(1);
        ++years;
    }

    int months = 0;
    while (cursor.addMonths(1).isValid() && cursor.addMonths(1) <= to) {
        cursor = cursor.addMonths(1);
        ++months;
    }

    const int days = cursor.daysTo(to);
    QStringList parts;
    if (years > 0)
        parts << pluralize(years, QStringLiteral("year"), QStringLiteral("years"));
    if (months > 0)
        parts << pluralize(months, QStringLiteral("month"), QStringLiteral("months"));
    if (days > 0 || parts.isEmpty())
        parts << pluralize(days, QStringLiteral("day"), QStringLiteral("days"));

    return QStringLiteral("%1; %2 days.")
        .arg(joinEnglishParts(parts),
             formatEnglishInteger(totalDays));
}

static QString formatUserDate(const QDate &date)
{
    return date.toString(QStringLiteral("dd.MM.yyyy"));
}

static QDate parseUserDate(const QString &value)
{
    static const QStringList formatsFullYear = {
        QStringLiteral("d.M.yyyy"),
        QStringLiteral("dd.MM.yyyy"),
        QStringLiteral("d/M/yyyy"),
        QStringLiteral("dd/MM/yyyy"),
        QStringLiteral("d-M-yyyy"),
        QStringLiteral("dd-MM-yyyy"),
        QStringLiteral("yyyy-MM-dd"),
    };
    static const QStringList formatsShortYear = {
        QStringLiteral("d.M.yy"),
        QStringLiteral("dd.MM.yy"),
        QStringLiteral("d/M/yy"),
        QStringLiteral("dd/MM/yy"),
        QStringLiteral("d-M-yy"),
        QStringLiteral("dd-MM-yy"),
    };

    const QString trimmed = value.trimmed();

    for (const QString &format : formatsFullYear) {
        const QDate date = QDate::fromString(trimmed, format);
        if (date.isValid()) return date;
    }
    // Two-digit years use a sliding window: up to 20 years ahead of the current
    // year is this century ("31.12.30" → 2030), anything later the previous one
    // ("31.12.99" → 1999).
    for (const QString &format : formatsShortYear) {
        QDate date = QDate::fromString(trimmed, format);
        if (!date.isValid()) continue;
        const int century = QDate::currentDate().year() / 100 * 100;
        const int year = century + date.year() % 100;
        const QDate shifted(year > QDate::currentDate().year() + 20 ? year - 100 : year, date.month(), date.day());
        if (shifted.isValid()) return shifted;
    }
    return {};
}

static bool tryDateDifference(const QString &trimmed, QString *result)
{
    static QRegularExpression dateMinusDate(
        "^\\s*(\\d{1,4}[./-]\\d{1,2}[./-]\\d{1,4})\\s*-\\s*(\\d{1,4}[./-]\\d{1,2}[./-]\\d{1,4})\\s*$",
        QRegularExpression::CaseInsensitiveOption);
    static QRegularExpression todayMinusDate(
        "^\\s*(?:today|now)\\s*-\\s*(\\d{1,4}[./-]\\d{1,2}[./-]\\d{1,4})\\s*$",
        QRegularExpression::CaseInsensitiveOption);
    static QRegularExpression dateMinusToday(
        "^\\s*(\\d{1,4}[./-]\\d{1,2}[./-]\\d{1,4})\\s*-\\s*(?:today|now)\\s*$",
        QRegularExpression::CaseInsensitiveOption);

    auto match = dateMinusDate.match(trimmed);
    if (match.hasMatch()) {
        const QDate from = parseUserDate(match.captured(1));
        const QDate to = parseUserDate(match.captured(2));
        if (!from.isValid() || !to.isValid())
            return false;
        *result = formatDateSpan(from, to);
        return true;
    }

    match = todayMinusDate.match(trimmed);
    if (match.hasMatch()) {
        const QDate date = parseUserDate(match.captured(1));
        if (!date.isValid())
            return false;
        *result = formatDateSpan(date, QDate::currentDate());
        return true;
    }

    match = dateMinusToday.match(trimmed);
    if (match.hasMatch()) {
        const QDate date = parseUserDate(match.captured(1));
        if (!date.isValid())
            return false;
        *result = formatDateSpan(QDate::currentDate(), date);
        return true;
    }

    return false;
}

static bool tryTemperatureConversion(const QString &trimmed, int decimalPlaces, QString *result,
                                     double *outValue = nullptr, QString *outUnitLabel = nullptr)
{
    // Matches "NUMBER C|F|K to C|F|K" (with optional leading ° or º symbol).
    // C = Celsius, F = Fahrenheit, K = Kelvin.
    // We handle this ourselves because libqalculate uses C = Coulomb and F = Farad.
    static QRegularExpression tempRx(
        "^\\s*([-+]?(?:\\d+(?:[.,]\\d+)?|[.,]\\d+)(?:[eE][-+]?\\d+)?)\\s*[°º]?([CFK])\\s+to\\s+[°º]?([CFK])\\s*$",
        QRegularExpression::CaseInsensitiveOption);
    const auto match = tempRx.match(trimmed);
    if (!match.hasMatch()) return false;

    const QString fromUnit = match.captured(2).toUpper();
    const QString toUnit   = match.captured(3).toUpper();
    if (fromUnit == toUnit) return false;

    QString amountStr = match.captured(1);
    amountStr.replace(QLatin1Char(','), QLatin1Char('.'));
    bool ok = false;
    const double value = amountStr.toDouble(&ok);
    if (!ok) return false;

    // Convert to Celsius as intermediate
    double celsius;
    if (fromUnit == QStringLiteral("C"))      celsius = value;
    else if (fromUnit == QStringLiteral("F")) celsius = (value - 32.0) * 5.0 / 9.0;
    else                                       celsius = value - 273.15;  // K

    // Physical lower bound: absolute zero = 0 K = −273.15 °C.
    // Return true with empty result to signal a physics error to the caller
    // (prevents libqalculate from returning a nonsensical fallback).
    if (celsius < -273.15) {
        *result = QString();
        return true;
    }

    double output;
    QString unitLabel;
    if (toUnit == QStringLiteral("C"))      { output = celsius;                       unitLabel = QStringLiteral("°C"); }
    else if (toUnit == QStringLiteral("F")) { output = celsius * 9.0 / 5.0 + 32.0;  unitLabel = QStringLiteral("°F"); }
    else                                    { output = celsius + 273.15;              unitLabel = QStringLiteral("K");  }

    *result = smartFormat(output, decimalPlaces) + QLatin1Char(' ') + unitLabel;
    if (outValue) *outValue = output;
    if (outUnitLabel) *outUnitLabel = unitLabel;
    return true;
}

// Long and libqalculate spellings of the temperature scales become the
// shorthand the temperature helpers read: "100 degC to degF", "100 fahrenheit
// to celsius", "300 kelvin to C". A chain of conversions keeps only the last
// target ("100 C to F to K" → "100 C to K").
static QString normaliseTemperatureNames(const QString &text)
{
    static const QRegularExpression longNames(
        QStringLiteral("(?<![\\p{L}\\d_])(?:deg(?:rees?)?\\s*)?(celsius|fahrenheit)(?![\\p{L}\\d_])"),
        QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption);
    static const QRegularExpression degShort(
        QStringLiteral("(?<![\\p{L}\\d_])deg(?:rees?)?\\s*([CF])(?![\\p{L}\\d_])"),
        QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption);
    static const QRegularExpression kelvin(
        QStringLiteral("(?<=\\d|\\s)kelvins?(?![\\p{L}\\d_])"),
        QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption);
    static const QRegularExpression chain(
        QStringLiteral("(?:\\s+to\\s+[°º]?[CFK])+(\\s+to\\s+[°º]?[CFK])\\s*$"), QRegularExpression::CaseInsensitiveOption);
    QString out = text;
    QString rebuilt;
    qsizetype last = 0;
    auto it = longNames.globalMatch(out);
    while (it.hasNext()) {
        const auto m = it.next();
        rebuilt += out.mid(last, m.capturedStart() - last) + QStringLiteral("°")
                   + (m.captured(1).at(0).toLower() == QLatin1Char('c') ? QLatin1Char('C') : QLatin1Char('F'));
        last = m.capturedEnd();
    }
    out = rebuilt + out.mid(last);
    out.replace(degShort, QStringLiteral("°\\1"));
    out.replace(kelvin, QStringLiteral("K"));
    out.replace(chain, QStringLiteral("\\1"));
    return out;
}

static bool tryTimeArithmetic(const QString &trimmed, QString *result)
{
    static QRegularExpression timeArithRx(
        "^\\s*(?:time|now)\\s*([+-])\\s*(\\d+(?:[.,]\\d+)?)\\s*(s|sec|second|seconds|min|minute|minutes|h|hour|hours)\\s*$",
        QRegularExpression::CaseInsensitiveOption);
    const auto match = timeArithRx.match(trimmed);
    if (!match.hasMatch()) return false;
    const int sign = (match.captured(1) == QStringLiteral("+")) ? 1 : -1;
    QString amountStr = match.captured(2);
    amountStr.replace(QLatin1Char(','), QLatin1Char('.'));
    const double amount = amountStr.toDouble();
    const QString unit = match.captured(3).toLower();
    int secs = 0;
    if (unit == QStringLiteral("s") || unit == QStringLiteral("sec")
            || unit == QStringLiteral("second") || unit == QStringLiteral("seconds"))
        secs = qRound(amount);
    else if (unit == QStringLiteral("min") || unit == QStringLiteral("minute")
             || unit == QStringLiteral("minutes"))
        secs = qRound(amount * 60.0);
    else if (unit == QStringLiteral("h") || unit == QStringLiteral("hour")
             || unit == QStringLiteral("hours"))
        secs = qRound(amount * 3600.0);
    else
        return false;
    *result = QTime::currentTime().addSecs(sign * secs).toString(QStringLiteral("HH:mm:ss"));
    return true;
}

static bool tryDateArithmetic(const QString &trimmed, QString *result)
{
    // A date followed by one or more whole spans: "31.01.2024 + 1 month + 1 day".
    // Business days skip Saturdays and Sundays (no public holidays).
    static const QString spans = QStringLiteral(
        "((?:\\s*[+-]\\s*\\d+\\s*(?:business\\s+days?|working\\s+days?|workdays?|day|days|week|weeks|month|months|year|years)\\b)+)\\s*$");
    static QRegularExpression dateMath(
        QStringLiteral("^\\s*(\\d{1,4}[./-]\\d{1,2}[./-]\\d{1,4})") + spans,
        QRegularExpression::CaseInsensitiveOption);
    static QRegularExpression namedDateMath(
        QStringLiteral("^\\s*(today|now|tomorrow|yesterday)") + spans,
        QRegularExpression::CaseInsensitiveOption);
    static QRegularExpression spanRx(
        "([+-])\\s*(\\d+)\\s*(business\\s+days?|working\\s+days?|workdays?|day|days|week|weeks|month|months|year|years)\\b",
        QRegularExpression::CaseInsensitiveOption);

    QDate date;
    QString terms;

    const auto namedMatch = namedDateMath.match(trimmed);
    if (namedMatch.hasMatch()) {
        const QString keyword = namedMatch.captured(1).toLower();
        if (keyword == QStringLiteral("tomorrow"))
            date = QDate::currentDate().addDays(1);
        else if (keyword == QStringLiteral("yesterday"))
            date = QDate::currentDate().addDays(-1);
        else
            date = QDate::currentDate();
        terms = namedMatch.captured(2);
    } else {
        const auto match = dateMath.match(trimmed);
        if (!match.hasMatch())
            return false;
        date = parseUserDate(match.captured(1));
        if (!date.isValid())
            return false;
        terms = match.captured(2);
    }

    // Spans apply left to right, as written.
    auto it = spanRx.globalMatch(terms);
    while (it.hasNext()) {
        const auto term = it.next();
        int amount = term.captured(2).toInt();
        if (term.captured(1) == QStringLiteral("-"))
            amount = -amount;
        const QString unit = term.captured(3).toLower();
        if (unit.startsWith(QStringLiteral("business")) || unit.startsWith(QStringLiteral("work"))) {
            const int step = amount < 0 ? -1 : 1;
            for (int left = std::abs(amount); left > 0 && left < 100000;) {
                date = date.addDays(step);
                if (date.dayOfWeek() <= 5)
                    --left;
            }
        } else if (unit.startsWith(QStringLiteral("day")))
            date = date.addDays(amount);
        else if (unit.startsWith(QStringLiteral("week")))
            date = date.addDays(qint64(amount) * 7);
        else if (unit.startsWith(QStringLiteral("month")))
            date = date.addMonths(amount);
        else
            date = date.addYears(amount);
    }
    if (!date.isValid())
        return false;

    *result = formatUserDate(date);
    return true;
}

// A line that starts with a date ("15.06.2024 + 1.5 days", "01.01.2024 + 10
// business days") but that none of the date helpers understood. libqalculate
// would read the date as a decimal number and return nonsense.
static bool startsWithDate(const QString &trimmed)
{
    static QRegularExpression dateStart(QStringLiteral("^\\s*\\d{1,2}\\.\\d{1,2}\\.\\d{2,4}(?![\\d.])"));
    return dateStart.match(trimmed).hasMatch();
}

static bool parseDisplayNumber(const QString &text, double *value)
{
    static QRegularExpression firstNumber(
        "([+-]?(?:\\d{1,3}(?:[\\s.,'’]\\d{3})+|\\d+)(?:[.,]\\d+)?|[+-]?[.,]\\d+)(?:[eE]([+-]?\\d+))?");

    const auto match = firstNumber.match(text);
    if (!match.hasMatch())
        return false;
    // Scientific notation as printed by smartFormat and libqalculate ("4e-3", "2.47E-9").
    const double scale = match.captured(2).isEmpty() ? 1.0 : std::pow(10.0, match.captured(2).toInt());

    QString number = match.captured(1);
    QLocale locale;
    bool ok = false;
    double parsed = locale.toDouble(number, &ok);
    if (!ok) {
        number.remove(QLatin1Char(' '));
        number.remove(QLatin1Char('\''));
        number.remove(QStringLiteral("’"));
        const int lastDot = number.lastIndexOf(QLatin1Char('.'));
        const int lastComma = number.lastIndexOf(QLatin1Char(','));
        const int decimalIndex = std::max(lastDot, lastComma);
        QString normalized;
        for (int i = 0; i < number.size(); ++i) {
            const QChar ch = number.at(i);
            if (ch.isDigit() || ((ch == QLatin1Char('+') || ch == QLatin1Char('-')) && normalized.isEmpty())) {
                normalized.append(ch);
            } else if (i == decimalIndex && (ch == QLatin1Char('.') || ch == QLatin1Char(','))) {
                normalized.append(QLatin1Char('.'));
            }
        }
        parsed = normalized.toDouble(&ok);
    }

    if (!ok)
        return false;
    *value = parsed * scale;
    return true;
}

static QString totalKeyForExpression(const QString &trimmed)
{
    static QRegularExpression conversionTarget(
        "\\b(?:to|in|as)\\s+([A-Za-z_π\\p{L}][\\wπ\\p{L}]*)\\s*$",
        QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption);

    // Units keep their case ("m" is metre, "M" would be something else);
    // currency rows are keyed by their code in the currency evaluators.
    const auto match = conversionTarget.match(trimmed);
    if (match.hasMatch())
        return match.captured(1);

    return kPlainTotalKey;
}

// Total key from a printed quantity: "USD 302.39" → USD, "1,000 m" → M.
// Used for libqalculate output that is a single number with one currency or
// unit but whose expression has no conversion word ("USD 296.46 +2%",
// "2 km + 3 km"), so the footer can still sum these rows. Anything else
// (dates, times with several units, text) yields no key.
static bool totalKeyFromDisplay(const QString &display, QString *key)
{
    static QRegularExpression currencyPrefix(
        "^([A-Za-z]{3,5})\\s+[+-]?\\d[\\d\\s.,'’]*$",
        QRegularExpression::UseUnicodePropertiesOption);
    static QRegularExpression unitSuffix(
        "^[+-]?\\d[\\d\\s.,'’]*\\s+([A-Za-z°µ]+)$",
        QRegularExpression::UseUnicodePropertiesOption);

    const QString trimmed = display.trimmed();
    auto match = currencyPrefix.match(trimmed);
    if (match.hasMatch()) {
        *key = match.captured(1).toUpper();
        return true;
    }
    match = unitSuffix.match(trimmed);
    if (!match.hasMatch())
        return false;
    *key = match.captured(1);
    return true;
}

static bool isIncompleteExpression(const QString &trimmed)
{
    if (trimmed.isEmpty())
        return false;

    static QRegularExpression incompletePercent(
        "^\\s*[+-]?(?:\\d+(?:[.,]\\d+)?|\\.\\d+)\\s*%\\s+(?:from|of)\\s*$",
        QRegularExpression::CaseInsensitiveOption);
    if (incompletePercent.match(trimmed).hasMatch())
        return true;

    // "5 in" and "5 ft + 3 in" are inches, not a conversion waiting for its target.
    // "1 ft to in", "12 cm in in": inches are the target of the conversion.
    static QRegularExpression trailingInches("\\d\\s*in\\s*$");
    static QRegularExpression inchesTarget("\\b(?:to|in|as)\\s+in\\s*$", QRegularExpression::CaseInsensitiveOption);
    if (trailingInches.match(trimmed).hasMatch() || inchesTarget.match(trimmed).hasMatch())
        return false;

    static QRegularExpression trailingOperator(
        "(?:\\b(?:to|in|as|from|of)|:=|[+*/^=(,-])\\s*$",
        QRegularExpression::CaseInsensitiveOption);
    return trailingOperator.match(trimmed).hasMatch();
}

static bool hasExplicitDivisionByZero(const QString &trimmed)
{
    static QRegularExpression divisionByZero(
        "/\\s*[+-]?0+(?:[.,]0+)?(?=\\s*(?:$|[)+\\-*/^,]))");
    return divisionByZero.match(trimmed).hasMatch();
}

// ── Input normalisation ─────────────────────────────────────────────────────
// One rule for every evaluator: after normaliseNumberSeparators() a number has
// no group separators and a point as its decimal sign, which is what
// libqalculate reads in every locale.

// For each character: true when it sits directly inside the brackets of a
// function call ("max(1,2)") where a comma separates arguments. In a locale
// with a decimal comma, a call that separates its arguments with ";" keeps
// its commas as decimal signs ("max(1,5; 2)").
static QVector<bool> argumentSeparatorMask(const QString &s, bool decimalComma)
{
    QVector<bool> mask(s.size(), false);
    struct Frame { qsizetype open; bool function; };
    QVector<Frame> stack;
    QVector<QPair<qsizetype, qsizetype>> calls;
    for (qsizetype i = 0; i < s.size(); ++i) {
        const QChar c = s.at(i);
        if (c == QLatin1Char('(')) {
            qsizetype j = i - 1;
            while (j >= 0 && (s.at(j).isLetterOrNumber() || s.at(j) == QLatin1Char('_')))
                --j;
            const bool function = j + 1 < i && (s.at(j + 1).isLetter() || s.at(j + 1) == QLatin1Char('_'));
            stack.append({i, function});
        } else if (c == QLatin1Char(')') && !stack.isEmpty()) {
            const Frame f = stack.takeLast();
            if (f.function)
                calls.append({f.open, i});
        }
    }
    for (const Frame &f : std::as_const(stack))
        if (f.function)
            calls.append({f.open, s.size()});
    for (const auto &call : std::as_const(calls)) {
        int depth = 0;
        bool semicolon = false;
        for (qsizetype i = call.first + 1; i < call.second; ++i) {
            const QChar c = s.at(i);
            if (c == QLatin1Char('(')) ++depth;
            else if (c == QLatin1Char(')')) --depth;
            else if (depth == 0 && c == QLatin1Char(';')) semicolon = true;
        }
        if (decimalComma && semicolon)
            continue;
        depth = 0;
        for (qsizetype i = call.first + 1; i < call.second; ++i) {
            const QChar c = s.at(i);
            if (c == QLatin1Char('(')) ++depth;
            else if (c == QLatin1Char(')')) --depth;
            else if (depth == 0) mask[i] = true;
        }
    }
    return mask;
}

// One number written with separators ("1,000.5", "1.000,5", "3.141", "2,5").
static QString normaliseNumberPiece(const QString &piece, bool decimalComma)
{
    const bool hasDot = piece.contains(QLatin1Char('.'));
    const bool hasComma = piece.contains(QLatin1Char(','));
    if (!hasDot && !hasComma)
        return piece;
    if (hasDot && hasComma) {
        // The last separator is the decimal sign, the other one groups thousands.
        const qsizetype lastSep = std::max(piece.lastIndexOf(QLatin1Char('.')), piece.lastIndexOf(QLatin1Char(',')));
        const QChar decimal = piece.at(lastSep);
        const QChar group = decimal == QLatin1Char('.') ? QLatin1Char(',') : QLatin1Char('.');
        const QRegularExpression valid(QStringLiteral("^\\d{1,3}(?:%1\\d{3})*%2\\d+$")
                                           .arg(QRegularExpression::escape(group), QRegularExpression::escape(decimal)));
        if (!valid.match(piece).hasMatch())
            return piece;
        QString out = piece;
        out.remove(group);
        out.replace(decimal, QLatin1Char('.'));
        return out;
    }
    const QChar sep = hasDot ? QLatin1Char('.') : QLatin1Char(',');
    if (piece.count(sep) >= 2) {
        // "1.000.000" / "1,000,000": only thousands groups can repeat. Anything
        // else ("15.06.2024", "1.2.3") is left for the date parsers or an error.
        const QRegularExpression groups(QStringLiteral("^\\d{1,3}(?:%1\\d{3})+$").arg(QRegularExpression::escape(sep)));
        if (!groups.match(piece).hasMatch())
            return piece;
        QString out = piece;
        out.remove(sep);
        return out;
    }
    // A single separator. A point is always the decimal sign ("3.141", "0.001"
    // in every locale). A comma is the decimal sign where the locale uses one;
    // elsewhere it groups thousands only when exactly three digits follow
    // ("1,000"), otherwise it is a decimal comma too ("1,5").
    if (sep == QLatin1Char('.'))
        return piece;
    static const QRegularExpression oneGroup(QStringLiteral("^\\d{1,3},\\d{3}$"));
    QString out = piece;
    if (!decimalComma && oneGroup.match(piece).hasMatch())
        out.remove(QLatin1Char(','));
    else
        out.replace(QLatin1Char(','), QLatin1Char('.'));
    return out;
}

static QString normaliseNumberSeparators(const QString &line, bool decimalComma)
{
    QString text = line;
    // Non-breaking / narrow spaces and apostrophes between digit groups.
    static const QRegularExpression spaceGroups(QStringLiteral("(?<=\\d)[\\x{00A0}\\x{202F}'’](?=\\d{3}(?!\\d))"));
    text.remove(spaceGroups);

    static const QRegularExpression numberRx(QStringLiteral("(?<![\\p{L}\\d_.,])\\d+(?:[.,]\\d+)+"),
                                             QRegularExpression::UseUnicodePropertiesOption);
    const QVector<bool> argumentSeparator = argumentSeparatorMask(text, decimalComma);
    QString out;
    qsizetype last = 0;
    auto it = numberRx.globalMatch(text);
    while (it.hasNext()) {
        const auto m = it.next();
        const qsizetype start = m.capturedStart();
        const QString token = m.captured(0);
        // Commas that separate function arguments split the token ("max(10,200,300)").
        QString rebuilt;
        qsizetype pieceStart = 0;
        for (qsizetype i = 0; i <= token.size(); ++i) {
            const bool split = i == token.size()
                || (token.at(i) == QLatin1Char(',') && argumentSeparator.value(start + i));
            if (!split)
                continue;
            rebuilt += normaliseNumberPiece(token.mid(pieceStart, i - pieceStart), decimalComma);
            if (i < token.size())
                rebuilt += QLatin1Char(',');
            pieceStart = i + 1;
        }
        out += text.mid(last, start - last) + rebuilt;
        last = m.capturedEnd();
    }
    return out + text.mid(last);
}

// "€100", "100 €", "-$5", "100 EUR to $" → ISO codes our rate tables know.
static QString replaceCurrencySymbols(const QString &line)
{
    static const QHash<QChar, QString> codes = {
        {QChar(0x20AC), QStringLiteral("EUR")}, {QLatin1Char('$'), QStringLiteral("USD")},
        {QChar(0x00A3), QStringLiteral("GBP")}, {QChar(0x00A5), QStringLiteral("JPY")},
        {QChar(0x20B4), QStringLiteral("UAH")}, {QChar(0x20BD), QStringLiteral("RUB")},
        {QChar(0x20B9), QStringLiteral("INR")}, {QChar(0x20A9), QStringLiteral("KRW")},
        {QChar(0x20BA), QStringLiteral("TRY")}, {QChar(0x20AA), QStringLiteral("ILS")},
        {QChar(0x20BF), QStringLiteral("BTC")},
    };
    static const QString symbolClass = QStringLiteral("[\\x{20AC}$\\x{00A3}\\x{00A5}\\x{20B4}\\x{20BD}\\x{20B9}\\x{20A9}\\x{20BA}\\x{20AA}\\x{20BF}]");
    bool any = false;
    for (const QChar c : line)
        if (codes.contains(c)) { any = true; break; }
    if (!any)
        return line;

    static const QRegularExpression before(QStringLiteral("(%1)\\s*(\\d[\\d.,]*(?:[eE][+-]?\\d+)?)").arg(symbolClass));
    static const QRegularExpression after(QStringLiteral("(\\d)\\s*(%1)").arg(symbolClass));
    static const QRegularExpression alone(symbolClass);
    QString text = line;
    auto replaceWith = [&](const QRegularExpression &rx, const std::function<QString(const QRegularExpressionMatch &)> &make) {
        QString out;
        qsizetype last = 0;
        auto it = rx.globalMatch(text);
        while (it.hasNext()) {
            const auto m = it.next();
            out += text.mid(last, m.capturedStart() - last) + make(m);
            last = m.capturedEnd();
        }
        text = out + text.mid(last);
    };
    replaceWith(before, [&](const QRegularExpressionMatch &m) {
        return m.captured(2) + QLatin1Char(' ') + codes.value(m.captured(1).at(0));
    });
    replaceWith(after, [&](const QRegularExpressionMatch &m) {
        return m.captured(1) + QLatin1Char(' ') + codes.value(m.captured(2).at(0));
    });
    replaceWith(alone, [&](const QRegularExpressionMatch &m) { return codes.value(m.captured(0).at(0)); });
    return text;
}

// Numi's word operators and spellings libqalculate reads differently:
// "6 divided by 2", "2 multiplied by 3", "2 x 3", "10 sec" (secant otherwise),
// "log(100)" (natural logarithm in libqalculate, log10 in Numi).
static QString replaceWordOperators(const QString &line)
{
    QString text = line;
    static const QRegularExpression dividedBy(QStringLiteral("\\s+divided\\s+by\\s+"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression multipliedBy(QStringLiteral("\\s+multiplied\\s+by\\s+"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression timesX(QStringLiteral("(?<=[\\d)])\\s+[x\\x{00D7}]\\s+(?=[\\d(.])"));
    static const QRegularExpression seconds(QStringLiteral("(?<=\\d)\\s*secs?\\b(?!\\s*\\()"), QRegularExpression::CaseInsensitiveOption);
    text.replace(dividedBy, QStringLiteral(" / "));
    text.replace(multipliedBy, QStringLiteral(" * "));
    text.replace(timesX, QStringLiteral(" * "));
    text.replace(seconds, QStringLiteral(" s"));
    // Feet and inches: 5'10" → (5 ft + 10 in), 6' → 6 ft, 10" → 10 in.
    static const QRegularExpression feetInches(QStringLiteral("(?<![\\d.])(\\d+(?:\\.\\d+)?)['’]\\s*(\\d+(?:\\.\\d+)?)[\"”]"));
    static const QRegularExpression feet(QStringLiteral("(?<![\\d.])(\\d+(?:\\.\\d+)?)['’](?![\\d'’])"));
    static const QRegularExpression inches(QStringLiteral("(?<![\\d.])(\\d+(?:\\.\\d+)?)[\"”]"));
    text.replace(feetInches, QStringLiteral("(\\1 ft + \\2 in)"));
    text.replace(feet, QStringLiteral("\\1 ft"));
    text.replace(inches, QStringLiteral("\\1 in"));

    static const QRegularExpression logCall(QStringLiteral("(?<![\\p{L}\\d_])log\\s*\\("), QRegularExpression::UseUnicodePropertiesOption);
    qsizetype from = 0;
    while (true) {
        const auto m = logCall.match(text, from);
        if (!m.hasMatch())
            break;
        from = m.capturedEnd();
        int depth = 1;
        bool severalArguments = false;
        for (qsizetype i = m.capturedEnd(); i < text.size() && depth > 0; ++i) {
            const QChar c = text.at(i);
            if (c == QLatin1Char('(')) ++depth;
            else if (c == QLatin1Char(')')) --depth;
            else if (depth == 1 && (c == QLatin1Char(',') || c == QLatin1Char(';'))) severalArguments = true;
        }
        if (!severalArguments) {
            text.replace(m.capturedStart(), 3, QStringLiteral("log10"));
            from += 2;
        }
    }
    return text;
}

// "12:30", "9:15 + 45 min", "17:00 - 8:30": clock times. Single-digit minutes
// ("16:9", "2:4") stay a ratio.
static bool tryClockTime(const QString &trimmed, QString *result)
{
    static const QRegularExpression clockRx(QStringLiteral("^(\\d{1,2}):(\\d{2})(?::(\\d{2}))?$"));
    static const QRegularExpression shiftRx(
        QStringLiteral("^(\\d{1,2}:\\d{2}(?::\\d{2})?)((?:\\s*[+-]\\s*\\d+(?:\\.\\d+)?\\s*(?:h|hours?|min|minutes?|s|sec|seconds?)\\b)+)$"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression differenceRx(
        QStringLiteral("^(\\d{1,2}:\\d{2}(?::\\d{2})?)\\s*-\\s*(\\d{1,2}:\\d{2}(?::\\d{2})?)$"));
    static const QRegularExpression termRx(
        QStringLiteral("([+-])\\s*(\\d+(?:\\.\\d+)?)\\s*(h|hours?|min|minutes?|s|sec|seconds?)\\b"),
        QRegularExpression::CaseInsensitiveOption);

    auto parseClock = [](const QString &text, QTime *time) {
        const auto m = clockRx.match(text);
        if (!m.hasMatch())
            return false;
        *time = QTime(m.captured(1).toInt(), m.captured(2).toInt(), m.captured(3).isEmpty() ? 0 : m.captured(3).toInt());
        return time->isValid();
    };
    auto print = [](const QTime &time, bool withSeconds) {
        return time.toString(withSeconds ? QStringLiteral("HH:mm:ss") : QStringLiteral("HH:mm"));
    };

    QTime time;
    if (parseClock(trimmed, &time)) {
        *result = print(time, time.second() != 0);
        return true;
    }
    auto sm = shiftRx.match(trimmed);
    if (sm.hasMatch() && parseClock(sm.captured(1), &time)) {
        double seconds = 0.0;
        auto it = termRx.globalMatch(sm.captured(2));
        while (it.hasNext()) {
            const auto t = it.next();
            const QString unit = t.captured(3).toLower();
            const double factor = unit.startsWith(QLatin1Char('h')) ? 3600.0 : unit.startsWith(QLatin1Char('m')) ? 60.0 : 1.0;
            seconds += (t.captured(1) == QLatin1String("-") ? -1.0 : 1.0) * t.captured(2).toDouble() * factor;
        }
        const QTime shifted = time.addSecs(qRound64(seconds) % 86400);
        *result = print(shifted, shifted.second() != 0);
        return true;
    }
    auto dm = differenceRx.match(trimmed);
    QTime other;
    if (dm.hasMatch() && parseClock(dm.captured(1), &time) && parseClock(dm.captured(2), &other)) {
        int secs = other.secsTo(time);
        const bool negative = secs < 0;
        secs = std::abs(secs);
        QStringList parts;
        if (secs / 3600) parts << QStringLiteral("%1 h").arg(secs / 3600);
        if ((secs % 3600) / 60) parts << QStringLiteral("%1 min").arg((secs % 3600) / 60);
        if (secs % 60) parts << QStringLiteral("%1 s").arg(secs % 60);
        if (parts.isEmpty()) parts << QStringLiteral("0 min");
        *result = (negative ? QStringLiteral("-") : QString()) + parts.join(QLatin1Char(' '));
        return true;
    }
    return false;
}

// Drains libqalculate's message queue; returns the first error text, or empty.
static QString takeCalculationError(Calculator *calc)
{
    QString first;
    for (CalculatorMessage *message = calc->message(); message; message = calc->nextMessage()) {
        if (message->type() == MESSAGE_ERROR && first.isEmpty())
            first = QString::fromStdString(message->message());
    }
    calc->clearMessages();
    return first;
}

// Calculates on the calling thread under libqalculate's time control.
// Calculator::calculate(..., msecs, ...) runs the expression on libqalculate's
// own worker thread and polls it about once per millisecond, so every call cost
// at least ~1 ms of wall time and several context switches even for "2+2".
// Same timeout, same result, no second thread (see the threading contract).
static void calculateWithTimeout(Calculator *calc, MathStructure *result, const std::string &expression,
                                 int msecs, const EvaluationOptions &eo)
{
    struct ControlGuard {
        Calculator *calc;
        ~ControlGuard() { calc->stopControl(); }
    };
    calc->startControl(msecs);
    ControlGuard guard{calc};
    *result = calc->calculate(expression, eo);
}

// Runs a MathStructure operation (expand, eval) under libqalculate's time
// control. These run after calculate() has returned, outside its control, and
// some results take minutes to simplify ("(x+y)^60 / (x-y)^60 + 1" spent them
// in MathStructure::expand), so only the GUI watchdog stopped the line, after
// 6 s and with an engine restart. Returns false when the time ran out; the
// structure is then incomplete and must not be shown.
template <typename Operation>
static bool runWithTimeout(Calculator *calc, int msecs, Operation &&operation)
{
    struct ControlGuard {
        Calculator *calc;
        ~ControlGuard() { calc->stopControl(); }
    };
    calc->startControl(msecs);
    ControlGuard guard{calc};
    operation();
    return !calc->aborted();
}

static bool hasCalculationError(Calculator *calc)
{
    return !takeCalculationError(calc).isEmpty();
}

// The amount of a printed quantity, read from the exact structure instead of
// the rounded text: a number, or a number times units ("302.39 USD", "5 km").
static bool quantityValue(const MathStructure &m, double *value)
{
    auto isUnitFactor = [](const MathStructure &f) {
        return f.isUnit() || (f.isPower() && f.size() == 2 && f[0].isUnit() && f[1].isNumber());
    };
    double v = 0.0;
    if (m.isNumber()) {
        if (m.number().hasImaginaryPart()) return false;
        v = m.number().floatValue();
    } else if (m.isUnit()) {
        v = 1.0;
    } else if (m.isMultiplication()) {
        int numbers = 0;
        for (size_t i = 0; i < m.size(); ++i) {
            if (m[i].isNumber() && !m[i].number().hasImaginaryPart()) {
                v = m[i].number().floatValue();
                ++numbers;
            } else if (!isUnitFactor(m[i])) {
                return false;
            }
        }
        if (numbers > 1) return false;
        if (numbers == 0) v = 1.0;
    } else {
        return false;
    }
    if (!std::isfinite(v)) return false;
    *value = v;
    return true;
}

// libqalculate prints degrees as "oC"/"oF" without unicode signs.
static QString tidyLibraryOutput(QString out)
{
    static const QRegularExpression degrees(QStringLiteral("(?<![\\p{L}\\d_])o([CF])(?![\\p{L}\\d_])"),
                                            QRegularExpression::UseUnicodePropertiesOption);
    out.replace(degrees, QStringLiteral("°\\1"));
    return out;
}

// "F*V" in a result means C and F were read as coulomb and farad.
static QString temperatureLetterError(const QString &out)
{
    static const QRegularExpression faradVolt(QStringLiteral("\\bF\\*V\\b"));
    if (faradVolt.match(out).hasMatch())
        return QStringLiteral("C and F alone are coulomb and farad here: write °C and °F");
    return {};
}

// Human-readable reason for a failed calculation, shown as a tooltip on "Error".
static QString describeFailure(Calculator *calc, const MathStructure &result, const QString &libraryError)
{
    if (calc->aborted()) return QStringLiteral("Calculation took too long");
    if (!libraryError.isEmpty()) return libraryError;
    if (result.isUndefined()) return QStringLiteral("Result is undefined");
    if (result.isInfinite()) return QStringLiteral("Result is infinite");
    return QStringLiteral("Error");
}

bool QalcBridge::hasUsdRateForSymbol(const QString &symbol) const
{
    const QString normalized = symbol.toUpper();
    return normalized == QStringLiteral("USD")
        || m_fiatUsdRates.contains(normalized)
        || m_cryptoUsdRates.contains(normalized);
}

double QalcBridge::usdRateForSymbol(const QString &symbol, bool *ok) const
{
    const QString normalized = symbol.toUpper();
    if (normalized == QStringLiteral("USD")) {
        *ok = true;
        return 1.0;
    }

    const auto fiat = m_fiatUsdRates.constFind(normalized);
    if (fiat != m_fiatUsdRates.constEnd()) {
        *ok = true;
        return fiat.value();
    }

    const auto crypto = m_cryptoUsdRates.constFind(normalized);
    if (crypto != m_cryptoUsdRates.constEnd()) {
        *ok = true;
        return crypto.value();
    }

    if (!m_calc->getUnit(normalized.toStdString())) {
        *ok = false;
        return 0.0;
    }

    EvaluationOptions eo;
    eo.parse_options.angle_unit = ANGLE_UNIT_RADIANS;
    eo.structuring = STRUCTURING_SIMPLIFY;
    eo.parse_options.unknowns_enabled = false;

    PrintOptions po;
    po.number_fraction_format = FRACTION_DECIMAL;
    po.base = 10;
    po.min_decimals = 0;
    po.max_decimals = 12;
    po.use_min_decimals = false;
    po.use_max_decimals = true;
    po.digit_grouping = DIGIT_GROUPING_LOCALE;

    m_calc->clearMessages();
    MathStructure rateResult;
    calculateWithTimeout(m_calc, &rateResult, QStringLiteral("1 %1 to USD").arg(normalized).toStdString(), kLineTimeoutMs, eo);
    if (m_calc->aborted() || hasCalculationError(m_calc) || rateResult.isUndefined() || rateResult.isInfinite()) {
        *ok = false;
        return 0.0;
    }
    if (rateResult.isNumber()) {
        const double value = rateResult.number().floatValue();
        *ok = std::isfinite(value) && value > 0.0;
        return *ok ? value : 0.0;
    }

    const QString out = QString::fromStdString(m_calc->print(rateResult, 2000, po));
    double value = 0.0;
    *ok = parseDisplayNumber(out, &value) && value > 0.0;
    return *ok ? value : 0.0;
}

QString QalcBridge::convertCurrencyExpression(const QString &expression, bool *converted, double *outValue) const
{
    if (converted)
        *converted = false;

    static QRegularExpression currencyConversionRegex(
        "^\\s*([+-]?(?:\\d+(?:\\.\\d+)?|\\.\\d+)(?:[eE][+-]?\\d+)?)\\s+([A-Za-z]{2,5})\\s+to\\s+([A-Za-z]{2,5})\\s*$",
        QRegularExpression::CaseInsensitiveOption);

    const auto match = currencyConversionRegex.match(expression);
    if (!match.hasMatch())
        return {};

    const double amount = match.captured(1).toDouble();
    const QString from = match.captured(2).toUpper();
    const QString to = match.captured(3).toUpper();

    bool fromOk = false;
    bool toOk = false;
    const bool hasManagedRate = hasUsdRateForSymbol(from) || hasUsdRateForSymbol(to);
    if (!hasManagedRate)
        return {};

    const double fromRate = usdRateForSymbol(from, &fromOk);
    const double toRate = usdRateForSymbol(to, &toOk);
    if (!fromOk || !toOk || toRate <= 0.0)
        return {};

    if (converted)
        *converted = true;
    if (outValue)
        *outValue = amount * fromRate / toRate;
    return QStringLiteral("%1 %2").arg(to, smartFormat(amount * fromRate / toRate, m_decimalPlaces));
}

// Unified currency evaluator.
//
// Parses `expr` as a sum of signed terms where each term is one of:
//   NUMBER CURRENCY   (e.g. "200 USD", "1 BTC")
//   CURRENCY NUMBER   (e.g. "USD 200")
//   NUMBER            (dimensionless — treated as output currency units)
//   VARIABLE          (resolved via m_varCurrencyTag / m_varNumericValue)
//
// An optional trailing "to CURR" / "in CURR" overrides the output currency.
// Output currency defaults to the first term that carries a currency tag.
//
// Returns false when the expression contains no currency context at all
// (pure math / dates / physics units) so it safely falls through to libqalculate.
bool QalcBridge::tryEvaluateCurrencyExpr(const QString &rawExpr,
                                          QString *outResult,
                                          QString *outCurrency,
                                          double *outValue) const
{
    QString expr = rawExpr.trimmed();
    if (expr.isEmpty())
        return false;

    // Strip "to CURR" / "in CURR". The conversion may be followed by more
    // signed terms ("2100 EUR to AED +150"): they are added after the
    // conversion, and a plain number among them counts in the target currency.
    QString targetCurrency;
    {
        static QRegularExpression toRx(
            "\\b(?:to|in)\\s+([A-Za-z]{2,5})\\s*([+-].*)?$",
            QRegularExpression::CaseInsensitiveOption);
        const auto m = toRx.match(expr);
        if (m.hasMatch()) {
            const QString c = m.captured(1).toUpper();
            if (hasUsdRateForSymbol(c)) {
                targetCurrency = c;
                const QString tail = m.captured(2).trimmed();
                expr = expr.left(m.capturedStart()).trimmed();
                if (expr.isEmpty())
                    return false;
                if (!tail.isEmpty())
                    expr += QLatin1Char(' ') + tail;
            }
        }
    }

    // Split into signed chunks on "  +  " or "  -  " (operator surrounded by spaces).
    // Leading unary sign is consumed first.
    QVector<QPair<int, QString>> chunks; // (sign, chunk_text)
    {
        int initialSign = 1;
        if (!expr.isEmpty() && expr[0] == QLatin1Char('-')) {
            initialSign = -1;
            expr = expr.mid(1).trimmed();
        } else if (!expr.isEmpty() && expr[0] == QLatin1Char('+')) {
            expr = expr.mid(1).trimmed();
        }

        // (?<![eE]) prevents the exponent sign in scientific notation (e.g. "1e-3") from
        // being parsed as an arithmetic operator.
        static QRegularExpression opRx(R"((?<=[A-Za-z\d])(?<![eE])\s*([+-])\s*(?=[A-Za-z\d(]))");
        QRegularExpressionMatchIterator it = opRx.globalMatch(expr);
        int start = 0;
        int nextSign = initialSign;
        QStringList parts;
        QVector<int> signs;

        while (it.hasNext()) {
            const auto m = it.next();
            parts.append(expr.mid(start, m.capturedStart() - start).trimmed());
            signs.append(nextSign);
            nextSign = (m.captured(1) == QLatin1String("-")) ? -1 : 1;
            start = m.capturedEnd();
        }
        parts.append(expr.mid(start).trimmed());
        signs.append(nextSign);

        for (int i = 0; i < parts.size(); ++i)
            if (!parts[i].isEmpty())
                chunks.append({signs[i], parts[i]});
    }

    if (chunks.isEmpty())
        return false;

    // Parse each chunk into (amount, currency).
    struct Term { double amount; QString currency; };
    QVector<QPair<int, Term>> terms;
    bool hasAnyCurrency = false;

    static QRegularExpression numCurrRx("^(\\d+(?:[.,]\\d+)?(?:[eE][+-]?\\d+)?)\\s*([A-Za-z]{3,5})$");
    static QRegularExpression currNumRx("^([A-Za-z]{3,5})\\s*(\\d+(?:[.,]\\d+)?(?:[eE][+-]?\\d+)?)$");
    static QRegularExpression plainNumRx("^([+-]?\\d+(?:[.,]\\d+)?(?:[eE][+-]?\\d+)?)$");

    for (const auto &chunk : chunks) {
        const QString &s = chunk.second;
        Term t;

        // 1. Variable with currency tag
        if (m_varCurrencyTag.contains(s)) {
            t.amount   = m_varNumericValue.value(s, 0.0);
            t.currency = m_varCurrencyTag.value(s);
            hasAnyCurrency = true;
            terms.append({chunk.first, t});
            continue;
        }

        // 2. Variable without currency tag (plain numeric variable)
        if (m_varNumericValue.contains(s)) {
            t.amount   = m_varNumericValue.value(s);
            t.currency = QString();
            terms.append({chunk.first, t});
            continue;
        }

        // 3. NUMBER CURRENCY  (e.g. "200 USD", "1 BTC")
        {
            const auto m = numCurrRx.match(s);
            if (m.hasMatch()) {
                const QString curr = m.captured(2).toUpper();
                if (hasUsdRateForSymbol(curr)) {
                    QString n = m.captured(1);
                    n.replace(QLatin1Char(','), QLatin1Char('.'));
                    bool ok = false;
                    const double v = n.toDouble(&ok);
                    if (ok) {
                        t.amount = v;
                        t.currency = curr;
                        hasAnyCurrency = true;
                        terms.append({chunk.first, t});
                        continue;
                    }
                }
            }
        }

        // 4. CURRENCY NUMBER  (e.g. "USD 200", "BTC 1")
        {
            const auto m = currNumRx.match(s);
            if (m.hasMatch()) {
                const QString curr = m.captured(1).toUpper();
                if (hasUsdRateForSymbol(curr)) {
                    QString n = m.captured(2);
                    n.replace(QLatin1Char(','), QLatin1Char('.'));
                    bool ok = false;
                    const double v = n.toDouble(&ok);
                    if (ok) {
                        t.amount = v;
                        t.currency = curr;
                        hasAnyCurrency = true;
                        terms.append({chunk.first, t});
                        continue;
                    }
                }
            }
        }

        // 5. Plain NUMBER (dimensionless — inherits output currency)
        {
            const auto m = plainNumRx.match(s);
            if (m.hasMatch()) {
                QString n = m.captured(1);
                n.replace(QLatin1Char(','), QLatin1Char('.'));
                bool ok = false;
                const double v = n.toDouble(&ok);
                if (ok) {
                    t.amount = v;
                    t.currency = QString();
                    terms.append({chunk.first, t});
                    continue;
                }
            }
        }

        // Unrecognised chunk — not a currency expression we can handle
        return false;
    }

    // No currency context at all → let libqalculate handle it
    if (!hasAnyCurrency)
        return false;

    // Determine output currency:
    //   1. Explicit "to CURR" wins.
    //   2. When terms mix different currencies and the first tagged term is a
    //      cryptocurrency, fall back to m_defaultCurrency (e.g. "1 BTC + 1 ETH" → USD).
    //   3. Otherwise use the first tagged term's currency.
    QString outputCurrency = targetCurrency;
    if (outputCurrency.isEmpty()) {
        // Collect distinct currency tags across all terms
        QString firstCurrency;
        QSet<QString> distinctCurrencies;
        for (const auto &t : terms) {
            if (!t.second.currency.isEmpty()) {
                if (firstCurrency.isEmpty())
                    firstCurrency = t.second.currency;
                distinctCurrencies.insert(t.second.currency);
            }
        }

        if (firstCurrency.isEmpty())
            return false;

        // When terms mix different currencies, use the configured default output currency.
        if (distinctCurrencies.size() > 1
                && !m_defaultCurrency.isEmpty()
                && hasUsdRateForSymbol(m_defaultCurrency)) {
            outputCurrency = m_defaultCurrency;
        } else {
            outputCurrency = firstCurrency;
        }
    }
    if (outputCurrency.isEmpty())
        return false;

    bool outRateOk = false;
    const double outRate = usdRateForSymbol(outputCurrency, &outRateOk);
    if (!outRateOk || outRate <= 0.0)
        return false;

    // Sum all terms in output currency
    double total = 0.0;
    for (const auto &t : terms) {
        const double  amount = t.second.amount;
        const QString &curr  = t.second.currency;

        double inOutput;
        if (curr.isEmpty() || curr == outputCurrency) {
            inOutput = amount;
        } else {
            bool termOk = false;
            const double termRate = usdRateForSymbol(curr, &termOk);
            if (!termOk || termRate <= 0.0)
                return false;
            inOutput = amount * termRate / outRate;
        }
        total += t.first * inOutput;
    }

    *outResult = outputCurrency + QLatin1Char(' ') + smartFormat(total, m_decimalPlaces);
    if (outCurrency)
        *outCurrency = outputCurrency;
    if (outValue)
        *outValue = total;
    return true;
}

QString QalcBridge::highlightLine(const QString &line) const
{
    QMutexLocker locker(&m_calcMutex);
    return m_highlighter->highlightLine(line, {}, {});
}

QList<LineResult> QalcBridge::evaluateDocument(const QString &source,
                                               const std::function<void(int)> &reportProgress,
                                               const QSet<int> &skipLines) {
    QMutexLocker locker(&m_calcMutex);
    m_abortRequested.store(false);

    // Clear per-document variable state from any previous run.
    m_varCurrencyTag.clear();
    m_varNumericValue.clear();
    m_displayToInternal.clear();
    m_internalToDisplay.clear();
    m_userVarDisplayValues.clear();

    // Clear user-defined variables from previous evaluations.
    // We collect names first to avoid iterator invalidation during removal.
    // Only *local* variables are ours: the global definitions also contain
    // non-builtin unknowns such as x, y, z, and deleting those left dangling
    // pointers inside libqalculate — `sum(sin(x), 1, 10, x)` crashed the app.
    std::vector<std::string> toRemove;
    for (size_t i = 0; ; ++i) {
        Variable *v = m_calc->getVariable(i);
        if (!v) break;
        if (v->isLocal() && !v->isBuiltin()) {
            toRemove.push_back(v->name());
        }
    }
    for (const auto &name : toRemove) {
        m_calc->deleteName(name);
    }

    QList<LineResult> results;
    QStringList lines = source.split('\n');

    // Pre-scan: collect all user variable display names and build display↔internal maps.
    // Multi-word assignment regex: LHS can contain unicode letters, digits, underscores and spaces.
    static QRegularExpression assignmentRegex(
        "^([\\p{L}_][\\p{L}\\d_ ]*?)\\s*(?::=|=)\\s*(.+)$",
        QRegularExpression::UseUnicodePropertiesOption);
    // Looser regex for pre-scan: detects variable name even if RHS is empty ("VarName =")
    static QRegularExpression varNameRegex(
        "^([\\p{L}_][\\p{L}\\d_ ]*?)\\s*(?::=|=)",
        QRegularExpression::UseUnicodePropertiesOption);
    // True for a word libqalculate reads as a unit: "h", "EUR", also with a prefix ("km").
    QHash<QString, bool> unitWordCache;
    auto isUnitWord = [&](const QString &word) -> bool {
        const auto cached = unitWordCache.constFind(word);
        if (cached != unitWordCache.constEnd())
            return *cached;
        bool unit = m_calc->getActiveUnit(word.toStdString()) != nullptr;
        if (!unit) {
            MathStructure parsed;
            m_calc->parse(&parsed, word.toStdString());
            unit = parsed.isUnit();
        }
        unitWordCache.insert(word, unit);
        return unit;
    };

    // Local (user) variables were all deleted above, so whatever is still active belongs
    // to libqalculate's own definitions and must never be replaced by an assignment.
    auto isGlobalVariableWord = [&](const QString &word) -> bool {
        const Variable *v = m_calc->getActiveVariable(word.toStdString());
        return v && !v->isLocal();
    };

    QSet<QString> conflictingInternalNames;
    for (const QString &rawLn : lines) {
        QString t = rawLn.trimmed();
        if (t.startsWith('#') || t.isEmpty()) continue;
        auto m = varNameRegex.match(t);
        if (!m.hasMatch()) continue;
        QString displayName = m.captured(1).trimmed();
        if (displayName.isEmpty()) continue;
        QString internalName = displayName;
        internalName.replace(QRegularExpression("\\s+"), "_");
        // A variable called like a unit ("h", "m") would take the name away from the
        // unit inside libqalculate and break its other spellings ("hours" became
        // h*o*u*r*s). It lives under a prefixed name; the bare word still means the
        // variable in this document, except where only a unit fits (see substituteVars).
        // The same goes for a name libqalculate already defines as a variable (the
        // unknowns x, y, z, constants such as e): assigning to it replaced the global
        // object, and libqalculate keeps raw pointers to it (the default variable of
        // sum/integrate/solve/diff), so the next document crashed the engine.
        if (!displayName.contains(QLatin1Char(' '))
            && (isUnitWord(displayName) || isGlobalVariableWord(displayName)))
            internalName = QStringLiteral("nv_") + internalName;
        if (!m_displayToInternal.contains(displayName)) {
            if (m_internalToDisplay.contains(internalName)) {
                // Two different display names map to the same internal name.
                // E.g. "monthly income" and "monthly_income" both become "monthly_income".
                conflictingInternalNames.insert(internalName);
            } else {
                m_displayToInternal.insert(displayName, internalName);
                m_internalToDisplay.insert(internalName, displayName);
            }
        }
    }

    // Build sorted lists for syntax highlighting (longest names first to avoid partial matches).
    QSet<QString> singleWordVars;
    QStringList multiWordVarsSorted;
    for (auto it = m_displayToInternal.constBegin(); it != m_displayToInternal.constEnd(); ++it) {
        if (it.key().contains(' '))
            multiWordVarsSorted << it.key();
        else
            singleWordVars << it.key();
    }
    std::sort(multiWordVarsSorted.begin(), multiWordVarsSorted.end(),
              [](const QString &a, const QString &b) { return a.length() > b.length(); });

    // Sorted display names for substituteVars (multi-word only, longest first).
    QStringList multiWordDisplayNames = multiWordVarsSorted;

    EvaluationOptions eo;
    eo.parse_options.angle_unit = ANGLE_UNIT_RADIANS;
    eo.structuring = STRUCTURING_SIMPLIFY;
    eo.parse_options.unknowns_enabled = false;
    // An explicit target is printed in that unit ("90 min to h" → 1.5 h, not
    // "1 h + 30 min"), and every quantity keeps one amount for the Total.
    eo.mixed_units_conversion = MIXED_UNITS_CONVERSION_NONE;

    PrintOptions po;
    po.number_fraction_format = FRACTION_DECIMAL;
    po.base = 10;
    po.interval_display = INTERVAL_DISPLAY_MIDPOINT;
    po.min_decimals = m_decimalPlaces;
    po.max_decimals = m_decimalPlaces;
    po.use_min_decimals = true;
    po.use_max_decimals = true;
    po.digit_grouping = DIGIT_GROUPING_LOCALE;

    // For compound unit expressions (non-numeric libqalculate results): don't force
    // trailing zeros — "4 min + 20 s" is cleaner than "4.00 min + 20.00 s".
    PrintOptions po_display = po;
    po_display.min_decimals = 0;

    // Single-word variables stored under a prefixed name (see the pre-scan).
    QHash<QString, QString> renamedSingleWordVars;
    for (auto it = m_displayToInternal.constBegin(); it != m_displayToInternal.constEnd(); ++it) {
        if (!it.key().contains(QLatin1Char(' ')) && it.key() != it.value())
            renamedSingleWordVars.insert(it.key(), it.value());
    }
    auto isUserVariable = [&](const QString &word) {
        return m_displayToInternal.contains(word) || m_internalToDisplay.contains(word);
    };

    // Replaces display names with the internal names libqalculate knows: multi-word
    // names (underscores for spaces) and the renamed single-word ones. Other
    // single-word names are stored as they are.
    // A renamed name stays a unit where a variable cannot stand: as the target of
    // a conversion ("5 km to m" with a variable m) and inside a compound unit
    // ("60 km/h" with a variable h).
    auto substituteVars = [&](const QString &text) -> QString {
        QString result = text;
        for (const QString &disp : multiWordDisplayNames)
            result.replace(disp, m_displayToInternal.value(disp));
        if (renamedSingleWordVars.isEmpty())
            return result;

        static QRegularExpression wordRx(R"([\p{L}_][\p{L}\d_]*)", QRegularExpression::UseUnicodePropertiesOption);
        static QRegularExpression targetRx(
            R"((?:^|[^\p{L}\d_])(?:to|in|as)\s+(?:[A-Za-z°µ][A-Za-z0-9°µ^-]*[/*])*$)",
            QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption);
        static QRegularExpression unitBeforeRx(R"(([A-Za-z°µ][A-Za-z0-9°µ]*)(?:\^-?\d+)?[/*]$)");
        static QRegularExpression unitAfterRx(R"(^[/*]((?>[A-Za-z°µ][A-Za-z0-9°µ]*))(?!\s*\())");
        static QRegularExpression conversionRx(R"((?<![\p{L}\d_])(?:to|in|as)\s+[A-Za-z°µ])",
                                               QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption);
        const bool converts = result.contains(conversionRx);
        const QStringView view(result);
        QString out;
        qsizetype last = 0;
        auto it = wordRx.globalMatch(result);
        while (it.hasNext()) {
            const auto match = it.next();
            const auto renamed = renamedSingleWordVars.constFind(match.captured(0));
            if (renamed == renamedSingleWordVars.constEnd())
                continue;
            const qsizetype start = match.capturedStart(), end = match.capturedEnd();
            const QStringView before = view.mid(qMax<qsizetype>(0, start - 80), qMin<qsizetype>(80, start));
            const QStringView after = view.mid(end, 40);
            if (targetRx.matchView(before).hasMatch())
                continue;
            // In a conversion, the word right after a number is that number's
            // unit: "10 m to cm" with a variable m is ten metres, not the plain
            // number 10 · m converted to centimetres. Outside a conversion the
            // variable wins ("m = 10" / "5 m" → 50).
            static QRegularExpression afterNumberRx(R"((?<![\p{L}_])\d+(?:\.\d+)?(?:[eE][+-]?\d+)?\s*$)",
                                                    QRegularExpression::UseUnicodePropertiesOption);
            if (converts && afterNumberRx.matchView(before).hasMatch())
                continue;
            // "°C" is the unit even with a variable C; "min(1; 2)" is the function.
            if (start > 0 && (view[start - 1] == QChar(0x00B0) || view[start - 1] == QChar(0x00BA)))
                continue;
            if (after.startsWith(QLatin1Char('(')) && m_calc->getActiveFunction(match.captured(0).toStdString()))
                continue;
            const auto unitBefore = unitBeforeRx.matchView(before);
            if (unitBefore.hasMatch() && !isUserVariable(unitBefore.captured(1)) && isUnitWord(unitBefore.captured(1)))
                continue;
            const auto unitAfter = unitAfterRx.matchView(after);
            if (unitAfter.hasMatch() && !isUserVariable(unitAfter.captured(1)) && isUnitWord(unitAfter.captured(1)))
                continue;
            out += view.mid(last, start - last) + *renamed;
            last = end;
        }
        return out + view.mid(last);
    };

    // ── Arithmetic after a conversion ────────────────────────────────────────
    // "2100 EUR to AED +150", "1 km to m * 2", "(100 F to C) + 5": libqalculate
    // reads everything after "to" as the target unit and drops or mangles the
    // rest. These helpers convert first and apply the rest of the line (the
    // "tail") to the converted amount; a plain number in the tail counts in
    // the target currency or unit, as in Numi.

    // Number value of a helper expression. The short limit keeps a line with
    // helper calls below the GUI watchdog even if every call runs out of time.
    auto numberOf = [&](const QString &expression, double *value) -> bool {
        m_calc->clearMessages();
        MathStructure r;
        calculateWithTimeout(m_calc, &r, expression.toStdString(), kHelperTimeoutMs, eo);
        const bool failed = m_calc->aborted() || hasCalculationError(m_calc);
        if (failed || !r.isNumber() || r.number().hasImaginaryPart())
            return false;
        *value = r.number().floatValue();
        return std::isfinite(*value);
    };

    // A tail must continue with an operand: a number, a bracket or a user variable
    // ("to m * 2", "to m - -5", "to m * rate"), not with a unit ("to m * s").
    auto tailStartsWithOperand = [&](const QString &tail) -> bool {
        static QRegularExpression operandRx(
            R"(^[-+*/]\s*[-+]?\s*(?:[\d.(]|([\p{L}_][\p{L}\d_]*)))",
            QRegularExpression::UseUnicodePropertiesOption);
        const auto m = operandRx.match(substituteVars(tail));
        return m.hasMatch() && (m.captured(1).isEmpty() || m_internalToDisplay.contains(m.captured(1)));
    };

    // True when the tail is plain arithmetic: numbers (also 1e3, 0x10), operators,
    // brackets, percent and user variables. `normalized` is ready for libqalculate:
    // variables by their internal names, decimal commas as points.
    auto numericTail = [&](const QString &tail, QString *normalized) -> bool {
        QString text = substituteVars(tail);
        QString probe = text;
        static QRegularExpression hexRx(R"(\b0x[0-9A-Fa-f]+\b)");
        static QRegularExpression exponentRx(R"((?<=\d)[eE](?=[+-]?\d))");
        static QRegularExpression identifierRx(R"([\p{L}_][\p{L}\d_]*)",
                                               QRegularExpression::UseUnicodePropertiesOption);
        static QRegularExpression plainRx(R"(^[\d\s.,+\-*/^%()]*$)");
        probe.replace(hexRx, QStringLiteral("0"));
        probe.remove(exponentRx);
        auto it = identifierRx.globalMatch(probe);
        while (it.hasNext()) {
            if (!m_internalToDisplay.contains(it.next().captured(0)))
                return false;
        }
        // libqalculate is lenient with typos ("1.5.2", "5 5", "50%%", "5)") and
        // would return a confident number for them; such tails are not ours.
        static QRegularExpression identifierOrNumberRx(
            R"([\p{L}_][\p{L}\d_]*|\d+(?:[.,]\d+)?|[.,]\d+)",
            QRegularExpression::UseUnicodePropertiesOption);
        static QRegularExpression malformedRx(R"(N\s*[N(.,]|[)%]\s*[N(]|%\s*%|\(\s*\)|[.,]|[-+*/^(]\s*$)");
        QString shape = probe;
        shape.replace(identifierOrNumberRx, QStringLiteral("N"));
        if (shape.count(QLatin1Char('(')) != shape.count(QLatin1Char(')')) || malformedRx.match(shape).hasMatch())
            return false;
        probe.remove(identifierRx);
        if (!plainRx.match(probe).hasMatch())
            return false;
        // Thousands separators are gone by now, so a comma between digits is a decimal comma.
        static QRegularExpression decimalCommaRx(R"((?<=\d),(?=\d))");
        text.replace(decimalCommaRx, QStringLiteral("."));
        *normalized = text;
        return true;
    };

    // Arithmetic on money in one currency: `expression` holds numbers that are
    // already amounts of `currency`, and may hold amounts and variables of other
    // currencies (converted here), plain numbers and variables, and a final
    // "to CURR". Fails when anything else is left ("5 min", a typo).
    auto currencyArithmetic = [&](const QString &expression, const QString &currency,
                                  QString *outResult, QString *outCurrency, double *outValue = nullptr) -> bool {
        bool rateOk = false;
        const double currencyRate = usdRateForSymbol(currency, &rateOk);
        if (!rateOk || currencyRate <= 0.0)
            return false;

        // Optional final conversion: "100 USD to EUR + 5 to GBP".
        QString tail = expression;
        QString finalCurrency = currency;
        static QRegularExpression finalConversionRx(
            R"(\s+(?:to|in)\s+([A-Za-z]{2,5})\s*$)", QRegularExpression::CaseInsensitiveOption);
        const auto fm = finalConversionRx.match(tail);
        if (fm.hasMatch() && hasUsdRateForSymbol(fm.captured(1))) {
            finalCurrency = fm.captured(1).toUpper();
            tail = tail.left(fm.capturedStart());
        }

        auto inTargetCurrency = [&](double value, const QString &from, QString *literal) -> bool {
            bool ok = false;
            const double rate = usdRateForSymbol(from, &ok);
            if (!ok || rate <= 0.0)
                return false;
            *literal = QLatin1Char('(') + QString::number(value * rate / currencyRate, 'g', 17) + QLatin1Char(')');
            return true;
        };
        auto replaceAll = [&](const QRegularExpression &rx, const std::function<bool(const QRegularExpressionMatch &, QString *)> &convert) {
            QString out;
            qsizetype last = 0;
            auto it = rx.globalMatch(tail);
            while (it.hasNext()) {
                const auto match = it.next();
                QString literal;
                if (!convert(match, &literal))
                    continue;
                out += tail.mid(last, match.capturedStart() - last) + literal;
                last = match.capturedEnd();
            }
            tail = out + tail.mid(last);
        };

        // Variables, longest display names first, so that "tax" inside "tax rate"
        // is left alone: one that holds a currency amount becomes its value in
        // the target currency, any other one its internal name.
        QStringList names = m_displayToInternal.keys();
        for (const QString &name : m_varCurrencyTag.keys())
            if (!names.contains(name))
                names.append(name);
        std::sort(names.begin(), names.end(),
                  [](const QString &a, const QString &b) { return a.length() > b.length(); });
        for (const QString &name : names) {
            const QRegularExpression nameRx(
                QStringLiteral("(?<![\\p{L}\\d_])%1(?![\\p{L}\\d_])").arg(QRegularExpression::escape(name)),
                QRegularExpression::UseUnicodePropertiesOption);
            const bool isCurrency = m_varCurrencyTag.contains(name);
            replaceAll(nameRx, [&](const QRegularExpressionMatch &, QString *literal) {
                if (isCurrency)
                    return inTargetCurrency(m_varNumericValue.value(name), m_varCurrencyTag.value(name), literal);
                *literal = m_displayToInternal.value(name);
                return true;
            });
        }
        // "150 USD" and "USD 150".
        static QRegularExpression amountCurrencyRx(
            R"((?<![\p{L}\d_.])(\d+(?:[.,]\d+)?(?:[eE][+-]?\d+)?)\s*([A-Za-z]{3,5})(?![\p{L}\d_]))",
            QRegularExpression::UseUnicodePropertiesOption);
        static QRegularExpression currencyAmountRx(
            R"((?<![\p{L}\d_])([A-Za-z]{3,5})\s*(\d+(?:[.,]\d+)?(?:[eE][+-]?\d+)?)(?![\p{L}\d_.]))",
            QRegularExpression::UseUnicodePropertiesOption);
        auto literalAmount = [&](QString number, const QString &symbol, QString *literal) {
            if (!hasUsdRateForSymbol(symbol))
                return false;
            number.replace(QLatin1Char(','), QLatin1Char('.'));
            bool ok = false;
            const double value = number.toDouble(&ok);
            return ok && inTargetCurrency(value, symbol.toUpper(), literal);
        };
        replaceAll(amountCurrencyRx, [&](const QRegularExpressionMatch &match, QString *literal) {
            return literalAmount(match.captured(1), match.captured(2), literal);
        });
        replaceAll(currencyAmountRx, [&](const QRegularExpressionMatch &match, QString *literal) {
            return literalAmount(match.captured(2), match.captured(1), literal);
        });

        // Every amount is in the target currency now, so a further "to <target>"
        // changes nothing ("100 USD to EUR + 1 USD to EUR + 5").
        static QRegularExpression innerConversionRx(
            R"(\s+(?:to|in)\s+([A-Za-z]{2,5})(?![\p{L}\d_]))",
            QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption);
        replaceAll(innerConversionRx, [&](const QRegularExpressionMatch &match, QString *literal) {
            *literal = QString();
            return match.captured(1).toUpper() == currency;
        });

        QString plain;
        double total = 0.0;
        if (!numericTail(tail, &plain) || !numberOf(plain, &total))
            return false;

        if (finalCurrency != currency) {
            bool finalOk = false;
            const double finalRate = usdRateForSymbol(finalCurrency, &finalOk);
            if (!finalOk || finalRate <= 0.0)
                return false;
            total = total * currencyRate / finalRate;
        }
        *outResult = finalCurrency + QLatin1Char(' ') + smartFormat(total, m_decimalPlaces);
        *outCurrency = finalCurrency;
        if (outValue)
            *outValue = total;
        return true;
    };

    // Currency conversion followed by arithmetic the sum evaluator does not cover:
    // "2100 EUR to AED * 2", "... + 10%", "... * 2 + 5", "(2100 EUR to AED) + 150",
    // "... - tax * 2", with an optional final "to CURR".
    // On failure `rewritten`, when set, receives "amount CURR tail" for the
    // ordinary evaluators (tails with units or currencies outside our tables).
    auto tryCurrencyConversionThenMath = [&](const QString &text, QString *outResult, QString *outCurrency,
                                             QString *rewritten, double *outValue = nullptr) -> bool {
        static QRegularExpression bracketedRx(
            R"(^\(\s*([^()]+?\s+(?:to|in)\s+[A-Za-z]{2,5})\s*\)\s*([-+*/].+)$)",
            QRegularExpression::CaseInsensitiveOption);
        static QRegularExpression plainRx(
            R"(^(.+?\s+(?:to|in)\s+[A-Za-z]{2,5})\s*([-+*/].+)$)",
            QRegularExpression::CaseInsensitiveOption);
        const QString trimmedText = text.trimmed();
        if (trimmedText.size() > kMaxConversionMathLength)
            return false;
        auto m = bracketedRx.match(trimmedText);
        if (!m.hasMatch())
            m = plainRx.match(trimmedText);
        if (!m.hasMatch())
            return false;

        QString ignoredText, currency;
        double amount = 0.0;
        if (!tryEvaluateCurrencyExpr(m.captured(1), &ignoredText, &currency, &amount) || currency.isEmpty()
                || !hasUsdRateForSymbol(currency) || !tailStartsWithOperand(m.captured(2)))
            return false;

        const QString amountText = QString::number(amount, 'g', 17);
        // "amount CURR", not "CURR amount": the latter is misread by libqalculate
        // next to a currency outside our rate tables ("EUR 80 + 5 PLN").
        if (rewritten && amount >= 0.0)
            *rewritten = amountText + QLatin1Char(' ') + currency + QLatin1Char(' ') + m.captured(2);

        return currencyArithmetic(QStringLiteral("(%1) %2").arg(amountText, m.captured(2)),
                                  currency, outResult, outCurrency, outValue);
    };

    // Bracketed currency conversions anywhere in the line: "2 * (100 USD to EUR) + 1",
    // "5 + (100 USD to EUR) + (10 GBP to EUR)", also with arithmetic inside the
    // bracket ("2 * (100 USD to EUR + 5)"). Every bracket becomes its amount in
    // the currency of the first one, then the line is plain money arithmetic.
    auto tryCurrencyBracketMath = [&](const QString &text, QString *outResult, QString *outCurrency,
                                      double *outValue = nullptr) -> bool {
        static QRegularExpression bracketRx(
            R"((?<![\p{L}\d_])\(([^()]+)\))", QRegularExpression::UseUnicodePropertiesOption);
        static QRegularExpression conversionEndRx(
            R"(\s(?:to|in)\s+[A-Za-z]{2,5}$)", QRegularExpression::CaseInsensitiveOption);
        static QRegularExpression conversionTailRx(
            R"(\s(?:to|in)\s+[A-Za-z]{2,5}\s*[-+*/])", QRegularExpression::CaseInsensitiveOption);
        const QString trimmedText = text.trimmed();
        if (trimmedText.size() > kMaxConversionMathLength)
            return false;
        QString expression, currency;
        double currencyRate = 0.0;
        qsizetype last = 0;
        auto it = bracketRx.globalMatch(trimmedText);
        while (it.hasNext()) {
            const auto match = it.next();
            const QString content = match.captured(1).trimmed();
            QString ignoredText, tag;
            double amount = 0.0;
            if (content.contains(conversionEndRx)) {
                if (!tryEvaluateCurrencyExpr(content, &ignoredText, &tag, &amount))
                    continue;
            } else if (content.contains(conversionTailRx)) {
                if (!tryCurrencyConversionThenMath(content, &ignoredText, &tag, nullptr, &amount))
                    continue;
            } else {
                continue;
            }
            if (tag.isEmpty())
                continue;
            bool ok = false;
            const double rate = usdRateForSymbol(tag, &ok);
            if (!ok || rate <= 0.0)
                return false;
            if (currency.isEmpty()) {
                currency = tag;
                currencyRate = rate;
            }
            expression += trimmedText.mid(last, match.capturedStart() - last)
                          + QLatin1Char('(') + QString::number(amount * rate / currencyRate, 'g', 17) + QLatin1Char(')');
            last = match.capturedEnd();
        }
        if (currency.isEmpty())
            return false;
        expression += trimmedText.mid(last);
        return currencyArithmetic(expression, currency, outResult, outCurrency, outValue);
    };

    // Any other money arithmetic in one line: "100 EUR * 3 - 50", "price * 2",
    // "price - 10%", "(10/100*(100 USD))" (a rewritten "10% of 100 USD"). The
    // first amount or currency variable names the currency of the result and of
    // the plain numbers. Two amounts multiplied or divided are not money.
    auto tryCurrencyAnyMath = [&](const QString &text, QString *outResult, QString *outCurrency,
                                  double *outValue = nullptr) -> bool {
        const QString trimmedText = text.trimmed();
        if (trimmedText.isEmpty() || trimmedText.size() > kMaxConversionMathLength)
            return false;
        static QRegularExpression amountRx(
            R"((?<![\p{L}\d_.])(?:\d+(?:\.\d+)?(?:[eE][+-]?\d+)?\s*([A-Za-z]{3,5})|([A-Za-z]{3,5})\s*\d)(?![\p{L}_]))",
            QRegularExpression::UseUnicodePropertiesOption);
        QString currency;
        qsizetype firstAt = -1;
        int currencyTerms = 0;
        auto it = amountRx.globalMatch(trimmedText);
        while (it.hasNext()) {
            const auto m = it.next();
            const QString symbol = (m.captured(1).isEmpty() ? m.captured(2) : m.captured(1)).toUpper();
            if (!hasUsdRateForSymbol(symbol))
                continue;
            ++currencyTerms;
            if (firstAt < 0) {
                firstAt = m.capturedStart();
                currency = symbol;
            }
        }
        for (auto var = m_varCurrencyTag.constBegin(); var != m_varCurrencyTag.constEnd(); ++var) {
            const QRegularExpression nameRx(
                QStringLiteral("(?<![\\p{L}\\d_])%1(?![\\p{L}\\d_])").arg(QRegularExpression::escape(var.key())),
                QRegularExpression::UseUnicodePropertiesOption);
            auto vm = nameRx.globalMatch(trimmedText);
            while (vm.hasNext()) {
                const auto m = vm.next();
                ++currencyTerms;
                if (firstAt < 0 || m.capturedStart() < firstAt) {
                    firstAt = m.capturedStart();
                    currency = var.value();
                }
            }
        }
        if (currency.isEmpty())
            return false;
        static QRegularExpression productRx(R"([*/])");
        if (currencyTerms > 1 && trimmedText.contains(productRx))
            return false;
        return currencyArithmetic(trimmedText, currency, outResult, outCurrency, outValue);
    };

    static const QString unitPattern = QStringLiteral(
        R"(([A-Za-z°µ][A-Za-z0-9°µ]*(?:[/*][A-Za-z°µ][A-Za-z0-9°µ]*|\^-?\d+)*))");
    // A conversion word followed by its target; a bare "in" is inches ("5 ft + 3 in").
    static QRegularExpression conversionWordRx(
        R"((?<![\p{L}\d_])(?:to|in|as)\s+[A-Za-z°µ])",
        QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption);

    // Removes " to <unit>" for exactly this unit: inside a line that is converted
    // to that unit anyway it changes nothing ("1 km to m + 1 km to m + 5").
    auto stripConversionsTo = [&](const QString &text, const QString &unit) -> QString {
        static QRegularExpression rx(
            QStringLiteral(R"(\s+(?:to|in|as)\s+)") + unitPattern + QStringLiteral(R"((?![A-Za-z0-9°µ/^*]))"),
            QRegularExpression::CaseInsensitiveOption);
        QString out;
        qsizetype last = 0;
        auto it = rx.globalMatch(text);
        while (it.hasNext()) {
            const auto match = it.next();
            if (match.captured(1) != unit)
                continue;
            out += text.mid(last, match.capturedStart() - last);
            last = match.capturedEnd();
        }
        return out + text.mid(last);
    };

    // The amount of `left` in `unit`, measured two ways: as a ratio to one unit,
    // and as the coefficient of the converted quantity. They agree for ordinary
    // units; for units with an offset (celsius, fahrenheit) only the coefficient
    // is the amount, and a ratio that is not a number means `left` cannot be
    // expressed in the unit at all. A quantity without a single coefficient
    // (time printed as "1 h + 30 min") goes by its ratio.
    auto unitAmount = [&](const QString &left, const QString &unit, double *coefficient, bool *proportional) -> bool {
        double ratio = 0.0;
        if (!numberOf(QStringLiteral("(%1)/(1 %2)").arg(left, unit), &ratio))
            return false;
        m_calc->clearMessages();
        MathStructure quantity;
        calculateWithTimeout(m_calc, &quantity, QStringLiteral("%1 to %2").arg(left, unit).toStdString(), kHelperTimeoutMs, eo);
        if (m_calc->aborted() || hasCalculationError(m_calc))
            return false;
        *coefficient = ratio;
        if (quantity.isMultiplication() && quantity.size() >= 2 && quantity[0].isNumber()
                && !quantity[0].number().hasImaginaryPart()) {
            *coefficient = quantity[0].number().floatValue();
        } else if (quantity.isUnit() || quantity.isPower()) {
            *coefficient = 1.0;
        }
        if (!std::isfinite(*coefficient))
            return false;
        *proportional = qAbs(ratio - *coefficient) <= 1e-9 * qMax(1.0, qAbs(*coefficient));
        return true;
    };

    // `expression` is a quantity of `unit`, possibly with plain numbers added to
    // it ("1000 m + 5 cm + 3"). Returns a line that prints it in `finalUnit` with
    // the plain numbers counted in `unit`, as Numi does.
    auto adoptPlainNumbers = [&](const QString &expression, const QString &unit, const QString &finalUnit) -> QString {
        const QString converted = QStringLiteral("(%1) to %2").arg(expression, finalUnit);
        m_calc->clearMessages();
        MathStructure sum;
        calculateWithTimeout(m_calc, &sum, expression.toStdString(), kHelperTimeoutMs, eo);
        if (m_calc->aborted() || hasCalculationError(m_calc))
            return converted;
        MathStructure one;
        calculateWithTimeout(m_calc, &one, QStringLiteral("1 %1").arg(unit).toStdString(), kHelperTimeoutMs, eo);
        if (m_calc->aborted() || hasCalculationError(m_calc))
            return converted;
        auto amountIn = [&](MathStructure quantity, Number *amount) {
            quantity.divide(one);
            if (!runWithTimeout(m_calc, kHelperTimeoutMs, [&] { quantity.eval(eo); }))
                return false;
            if (!quantity.isNumber() || quantity.number().hasImaginaryPart())
                return false;
            *amount = quantity.number();
            return true;
        };

        Number plain;
        bool hasPlain = false;
        if (sum.isAddition()) {
            for (size_t i = sum.size(); i >= 1; --i) {
                if (sum[i - 1].isNumber() && !sum[i - 1].number().hasImaginaryPart()) {
                    plain.add(sum[i - 1].number());
                    sum.delChild(i);
                    hasPlain = true;
                }
            }
            if (sum.size() == 1)
                sum.setToChild(1);
        }
        Number total;
        // Not an amount of the unit: a plain number ("(1 km to m) / (2 km to m)")
        // stays one; anything else ("(2 m to cm) * (3 m to cm)", an area) is still
        // expressed through the unit.
        if (!hasPlain && sum.isNumber())
            return expression;
        if ((hasPlain && sum.size() == 0) || !amountIn(sum, &total))
            return converted;
        if (!hasPlain)
            return converted;
        total.add(plain);
        PrintOptions exact;
        exact.number_fraction_format = FRACTION_FRACTIONAL;
        exact.base = 10;
        exact.use_unicode_signs = false;
        return QStringLiteral("(%1) %2 to %3").arg(QString::fromStdString(total.print(exact)), unit, finalUnit);
    };

    // Unit conversion followed by arithmetic ("1 km to m + 5", "(1 km to m) * 2",
    // "1 km to m + 5 cm", "1 km to m + 5 to cm"), rewritten into one expression
    // libqalculate evaluates exactly. Returns the text unchanged when it has no
    // such shape or the left side is not a quantity of the target unit (number
    // bases, time zones, incompatible units).
    auto convertThenContinue = [&](const QString &text) -> QString {
        static QRegularExpression bracketedRx(
            QStringLiteral(R"(^\(\s*([^()]+)\s+(?:to|in|as)\s+)") + unitPattern
                + QStringLiteral(R"(\s*\)\s*([-+*/].+)$)"),
            QRegularExpression::CaseInsensitiveOption);
        static QRegularExpression plainRx(
            QStringLiteral(R"(^(.+)\s+(?:to|in|as)\s+)") + unitPattern + QStringLiteral(R"(\s*([-+*/].+)$)"),
            QRegularExpression::CaseInsensitiveOption);
        const QString trimmedText = text.trimmed();
        if (trimmedText.size() > kMaxConversionMathLength)
            return text;
        auto m = bracketedRx.match(trimmedText);
        if (!m.hasMatch())
            m = plainRx.match(trimmedText);
        // A conversion inside a bracket that goes on ("2 * (3 km to m + 1) + 1") is
        // not the conversion of the line; resolveBracketedConversions takes it.
        if (!m.hasMatch() || !tailStartsWithOperand(m.captured(3))
                || m.captured(1).count(QLatin1Char('(')) != m.captured(1).count(QLatin1Char(')')))
            return text;
        const QString unit = m.captured(2);
        // "1 km to m + 1 km to m + 5": earlier conversions to the same unit are no-ops.
        const QString left = stripConversionsTo(m.captured(1), unit);
        if (left.contains(conversionWordRx))
            return text;
        QString tail = m.captured(3);

        // "1 km to m + 5 to cm": the last conversion applies to the whole line.
        static QRegularExpression finalConversionRx(
            QStringLiteral(R"(\s+(?:to|in|as)\s+)") + unitPattern + QStringLiteral(R"(\s*$)"),
            QRegularExpression::CaseInsensitiveOption);
        QString finalUnit = unit;
        const auto fm = finalConversionRx.match(tail);
        if (fm.hasMatch()) {
            finalUnit = fm.captured(1);
            tail = tail.left(fm.capturedStart());
        }
        double coefficient = 0.0;
        bool proportional = false;
        if (!unitAmount(left, unit, &coefficient, &proportional))
            return text;

        QString plainTail;
        if (numericTail(tail, &plainTail)) {
            if (proportional)
                return QStringLiteral("(((%1)/(1 %2)) %3) %2 to %4").arg(left, unit, plainTail, finalUnit);
            double total = 0.0;
            if (!numberOf(QStringLiteral("(%1) %2").arg(QString::number(coefficient, 'g', 15), plainTail), &total))
                return text;
            return QStringLiteral("%1 %2 to %3").arg(QString::number(total, 'g', 15), unit, finalUnit);
        }
        // A tail with units of its own ("+ 5 cm", "+ 5 cm + 3"): the first
        // conversion named the unit of the result and of the plain numbers.
        tail = stripConversionsTo(tail, unit);
        if (!proportional || tail.contains(conversionWordRx))
            return text;
        // A tail without units that numericTail refused is a typo ("+ 5 5"): its
        // numbers are not counted in the unit, so the result shows the leftover
        // instead of a confident amount.
        static QRegularExpression lettersRx(R"([A-Za-z°µ])");
        if (!tail.contains(lettersRx))
            return QStringLiteral("(%1) %2 to %3").arg(left, tail, finalUnit);
        return adoptPlainNumbers(QStringLiteral("(%1) %2").arg(left, substituteVars(tail)), unit, finalUnit);
    };

    // Bracketed unit conversions anywhere in the line: "2 * (3 km to m) + 1",
    // "(1 km to m) + (2 km to m)". Every bracket becomes the quantity itself,
    // written in its target unit; the first bracket names the unit of the result
    // and of the plain numbers added to it.
    auto resolveBracketedConversions = [&](const QString &text) -> QString {
        static QRegularExpression bracketRx(
            QStringLiteral(R"((?<![\p{L}\d_])\(\s*([^()]+?)\s+(?:to|in|as)\s+)") + unitPattern + QStringLiteral(R"(\s*\))"),
            QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption);
        static QRegularExpression finalConversionRx(
            QStringLiteral(R"(\s+(?:to|in|as)\s+)") + unitPattern + QStringLiteral(R"(\s*$)"),
            QRegularExpression::CaseInsensitiveOption);
        QString trimmedText = text.trimmed();
        if (trimmedText.size() > kMaxConversionMathLength)
            return text;

        // A bracket that goes on after its conversion ("(3 km to m + 1)") is
        // reduced to its amount in the target unit first.
        {
            static QRegularExpression anyBracketRx(
                R"((?<![\p{L}\d_])\(([^()]+)\))", QRegularExpression::UseUnicodePropertiesOption);
            static QRegularExpression rewrittenRx(
                QStringLiteral(R"(^(.+)\s+to\s+)") + unitPattern + QStringLiteral("$"));
            QString reduced;
            qsizetype from = 0;
            auto brackets = anyBracketRx.globalMatch(trimmedText);
            while (brackets.hasNext()) {
                const auto match = brackets.next();
                const QString content = match.captured(1).trimmed();
                if (!content.contains(conversionWordRx) || finalConversionRx.match(content).hasMatch())
                    continue;
                const QString rewritten = convertThenContinue(content);
                const auto rm = rewrittenRx.match(rewritten);
                double coefficient = 0.0;
                bool proportional = false;
                if (rewritten == content || !rm.hasMatch()
                        || !unitAmount(rm.captured(1), rm.captured(2), &coefficient, &proportional) || !proportional)
                    continue;
                reduced += trimmedText.mid(from, match.capturedStart() - from)
                           + QStringLiteral("(%1 %2 to %2)").arg(QString::number(coefficient, 'g', 17), rm.captured(2));
                from = match.capturedEnd();
            }
            if (from > 0)
                trimmedText = reduced + trimmedText.mid(from);
        }

        QString expression, unit;
        qsizetype last = 0;
        auto it = bracketRx.globalMatch(trimmedText);
        while (it.hasNext()) {
            const auto match = it.next();
            double coefficient = 0.0;
            bool proportional = false;
            if (!unitAmount(match.captured(1), match.captured(2), &coefficient, &proportional) || !proportional)
                return text;
            if (unit.isEmpty())
                unit = match.captured(2);
            expression += trimmedText.mid(last, match.capturedStart() - last)
                          + QStringLiteral("(((%1)/(1 %2)) %2)").arg(match.captured(1), match.captured(2));
            last = match.capturedEnd();
        }
        if (unit.isEmpty())
            return text;
        expression += trimmedText.mid(last);

        QString finalUnit = unit;
        const auto fm = finalConversionRx.match(expression);
        if (fm.hasMatch()) {
            finalUnit = fm.captured(1);
            expression = expression.left(fm.capturedStart());
        }
        if (expression.contains(conversionWordRx))
            return text;
        return adoptPlainNumbers(expression, unit, finalUnit);
    };

    // Variables that hold a temperature from the shorthand below: display name → C, F or K.
    QHash<QString, QString> temperatureVars;

    // Temperature shorthand with single letters ("100 F to C", "100 F to C + 5",
    // "2 * (100 F to C)", "(100 F to C) + (50 F to C)"); libqalculate reads C and F
    // as coulomb and farad. A variable assigned from it remembers its scale, so
    // "c to F" and "c * 2" work. Returns true when the text is such an expression;
    // `error` is set for a temperature below absolute zero, `outScale` receives
    // the scale of the result.
    auto tryTemperatureExpression = [&](const QString &text, QString *display, double *value, QString *error,
                                        QString *outScale = nullptr) -> bool {
        static QRegularExpression bracketRx(
            R"(\(\s*([^()]+?\s+to\s+[°º]?[CFK])\s*\))", QRegularExpression::CaseInsensitiveOption);
        static QRegularExpression plainRx(
            R"(^(.+?\s+to\s+[°º]?[CFK])\s*([-+*/].+)$)",
            QRegularExpression::CaseInsensitiveOption);
        const QString belowZero = QStringLiteral("Temperature below absolute zero (0 K = −273.15 °C)");
        error->clear();
        QString trimmedText = text.trimmed();
        const bool shortEnough = trimmedText.size() <= kMaxConversionMathLength;
        auto finish = [&](double degrees, const QString &scale) {
            *value = degrees;
            *display = smartFormat(degrees, m_decimalPlaces) + QLatin1Char(' ')
                       + (scale == QLatin1String("K") ? scale : QStringLiteral("°") + scale);
            if (outScale)
                *outScale = scale;
            return true;
        };

        if (shortEnough && !temperatureVars.isEmpty()) {
            if (temperatureVars.contains(trimmedText))
                return finish(m_varNumericValue.value(trimmedText), temperatureVars.value(trimmedText));
            QStringList names = temperatureVars.keys();
            std::sort(names.begin(), names.end(),
                      [](const QString &a, const QString &b) { return a.length() > b.length(); });
            QStringList escaped;
            for (const QString &name : names)
                escaped << QRegularExpression::escape(name);
            const QString anyName = escaped.join(QLatin1Char('|'));
            // "c + 5", "c * 2": arithmetic on the degrees keeps the scale.
            const QRegularExpression arithmeticRx(
                QStringLiteral("^(%1)\\s*([-+*/].+)$").arg(anyName), QRegularExpression::UseUnicodePropertiesOption);
            const auto am = arithmeticRx.match(trimmedText);
            QString plainTail;
            double total = 0.0;
            if (am.hasMatch() && tailStartsWithOperand(am.captured(2)) && numericTail(am.captured(2), &plainTail)
                    && numberOf(QStringLiteral("(%1) %2").arg(QString::number(m_varNumericValue.value(am.captured(1)), 'g', 15),
                                                              plainTail), &total))
                return finish(total, temperatureVars.value(am.captured(1)));
            // "c to F": the variable stands for its temperature. One pass over the
            // text; a name after a number is the scale itself ("100 C to F").
            const QRegularExpression convertedRx(
                QStringLiteral("(?<![\\p{L}\\d_°º])(%1)(?=\\s+(?i:to)\\s+[°º]?(?i:[CFK])(?![\\p{L}\\d_]))").arg(anyName),
                QRegularExpression::UseUnicodePropertiesOption);
            QString expanded;
            qsizetype last = 0;
            auto it = convertedRx.globalMatch(trimmedText);
            while (it.hasNext()) {
                const auto match = it.next();
                // After a number, with any whitespace between, the name is the scale itself.
                qsizetype before = match.capturedStart() - 1;
                while (before >= 0 && trimmedText.at(before).isSpace())
                    --before;
                if (before >= 0 && before < match.capturedStart() - 1 && trimmedText.at(before).isDigit())
                    continue;
                expanded += trimmedText.mid(last, match.capturedStart() - last)
                            + QString::number(m_varNumericValue.value(match.captured(1)), 'g', 15)
                            + QLatin1Char(' ') + temperatureVars.value(match.captured(1));
                last = match.capturedEnd();
            }
            trimmedText = expanded + trimmedText.mid(last);
        }

        QString plainResult, label;
        double degrees = 0.0;
        if (tryTemperatureConversion(trimmedText, m_decimalPlaces, &plainResult, &degrees, &label)) {
            if (plainResult.isEmpty()) {
                *error = belowZero;
                return true;
            }
            return finish(degrees, label.right(1));
        }
        if (!shortEnough)
            return false;

        // Two temperatures of one scale added or subtracted: "20 °C - 10 °C",
        // "(20 °C - 10 °C) to °F". A difference converts as a difference (10 °C
        // apart is 18 °F apart), a sum as the temperature it names.
        {
            static QRegularExpression pairRx(
                QStringLiteral(R"(^\(?\s*([-+]?(?:\d+(?:\.\d+)?|\.\d+)(?:[eE][-+]?\d+)?)\s*[°º]?([CFK])\s*([-+])\s*)"
                               R"(((?:\d+(?:\.\d+)?|\.\d+)(?:[eE][-+]?\d+)?)\s*[°º]?([CFK])\s*\)?(?:\s+to\s+[°º]?([CFK]))?\s*$)"),
                QRegularExpression::CaseInsensitiveOption);
            const auto pm = pairRx.match(trimmedText);
            const bool bracketsBalanced = trimmedText.count(QLatin1Char('(')) == trimmedText.count(QLatin1Char(')'));
            // Without a target, bare letters stay libqalculate's (coulomb, farad, kelvin).
            const bool marked = !pm.captured(6).isEmpty() || trimmedText.contains(QChar(0x00B0)) || trimmedText.contains(QChar(0x00BA));
            if (pm.hasMatch() && bracketsBalanced && marked && pm.captured(2).toUpper() == pm.captured(5).toUpper()) {
                const QString from = pm.captured(2).toUpper();
                const QString to = pm.captured(6).isEmpty() ? from : pm.captured(6).toUpper();
                const double a = pm.captured(1).toDouble();
                const double b = pm.captured(4).toDouble();
                const bool difference = pm.captured(3) == QLatin1String("-");
                const double amount = difference ? a - b : a + b;
                auto toCelsius = [](double v, const QString &scale) {
                    return scale == QLatin1String("C") ? v : scale == QLatin1String("F") ? (v - 32.0) * 5.0 / 9.0 : v - 273.15;
                };
                auto fromCelsius = [](double v, const QString &scale) {
                    return scale == QLatin1String("C") ? v : scale == QLatin1String("F") ? v * 9.0 / 5.0 + 32.0 : v + 273.15;
                };
                if (difference && to != from) {
                    auto degreeSize = [](const QString &scale) { return scale == QLatin1String("F") ? 5.0 / 9.0 : 1.0; };
                    return finish(amount * degreeSize(from) / degreeSize(to), to);
                }
                if (!difference || to == from) {
                    if (!difference && toCelsius(amount, from) < -273.15) {
                        *error = belowZero;
                        return true;
                    }
                    return finish(to == from ? amount : fromCelsius(toCelsius(amount, from), to), to);
                }
            }
        }

        // Conversions in brackets become their degrees; the rest must be plain arithmetic.
        {
            QString expression, scale;
            qsizetype last = 0;
            auto it = bracketRx.globalMatch(trimmedText);
            while (it.hasNext()) {
                const auto match = it.next();
                QString bracketText, bracketLabel;
                double bracketDegrees = 0.0;
                if (!tryTemperatureConversion(match.captured(1), m_decimalPlaces, &bracketText, &bracketDegrees, &bracketLabel))
                    continue;
                if (bracketText.isEmpty()) {
                    *error = belowZero;
                    return true;
                }
                if (scale.isEmpty())
                    scale = bracketLabel.right(1);
                else if (scale != bracketLabel.right(1))
                    return false;
                expression += trimmedText.mid(last, match.capturedStart() - last)
                              + QLatin1Char('(') + QString::number(bracketDegrees, 'g', 15) + QLatin1Char(')');
                last = match.capturedEnd();
            }
            if (!scale.isEmpty()) {
                expression += trimmedText.mid(last);
                QString plain;
                double total = 0.0;
                if (!numericTail(expression, &plain) || !numberOf(plain, &total))
                    return false;
                return finish(total, scale);
            }
        }

        const auto tm = plainRx.match(trimmedText);
        QString tempText, tempLabel, plainTail;
        double total = 0.0;
        if (!tm.hasMatch()
                || !tailStartsWithOperand(tm.captured(2))
                || !numericTail(tm.captured(2), &plainTail)
                || !tryTemperatureConversion(tm.captured(1), m_decimalPlaces, &tempText, &degrees, &tempLabel))
            return false;
        if (tempText.isEmpty()) {
            *error = belowZero;
            return true;
        }
        // Negative degrees go in brackets so "-40 * 2" keeps its sign.
        if (!numberOf(QStringLiteral("(%1) %2").arg(QString::number(degrees, 'g', 15), plainTail), &total))
            return false;
        return finish(total, tempLabel.right(1));
    };

    // "255 to hex", "10 in bin", "8 as oct", also with arithmetic after it
    // ("255 to hex + 1" → 0x100). Whole numbers of any size ("2^64 to hex");
    // anything else sets `error` and returns true.
    auto tryBaseConversion = [&](const QString &text, QString *display, double *outValue, QString *error) -> bool {
        static QRegularExpression baseRx(
            R"(^(.+?)\s+(?:to|in|as)\s+(hex|hexadecimal|bin|binary|oct|octal)(\s*[-+*/].+)?$)",
            QRegularExpression::CaseInsensitiveOption);
        error->clear();
        const QString trimmedText = text.trimmed();
        if (trimmedText.size() > kMaxConversionMathLength)
            return false;
        const auto m = baseRx.match(trimmedText);
        // An "=" on the left is an assignment or a comparison, not a number; a
        // user variable called bin/hex/oct keeps its meaning.
        if (!m.hasMatch() || m.captured(1).contains(QLatin1Char('='))
                || m_displayToInternal.contains(m.captured(2)))
            return false;
        QString plainTail;
        const QString tail = m.captured(3).trimmed();
        if (!tail.isEmpty() && (!tailStartsWithOperand(tail) || !numericTail(tail, &plainTail)))
            return false;
        const QString base = m.captured(2).toLower();
        const int radix = base.startsWith(QLatin1Char('h')) ? 16 : base.startsWith(QLatin1Char('b')) ? 2 : 8;
        m_calc->clearMessages();
        MathStructure r;
        calculateWithTimeout(m_calc, &r, QStringLiteral("(%1) %2").arg(substituteVars(m.captured(1)), plainTail).toStdString(),
                          kHelperTimeoutMs, eo);
        if (m_calc->aborted() || hasCalculationError(m_calc) || !r.isNumber() || !r.number().isReal())
            return false;
        Number number = r.number();
        // A fraction is shown only when it ends in that base ("2.5 to hex" → 0x2.8);
        // 0.1 would be an endless approximation.
        if (!number.isInteger()) {
            bool terminates = number.isRational();
            if (terminates) {
                Number denominator = number.denominator();
                for (int i = 0; i < 4096 && denominator.isEven(); ++i)
                    denominator.divide(2);
                terminates = denominator.isOne();
            }
            if (!terminates) {
                *error = QStringLiteral("This number has no exact %1 form")
                             .arg(radix == 16 ? QStringLiteral("hex") : radix == 2 ? QStringLiteral("binary") : QStringLiteral("octal"));
                return true;
            }
        }
        const QString prefix = radix == 16 ? QStringLiteral("0x") : radix == 2 ? QStringLiteral("0b") : QStringLiteral("0o");
        const bool negative = number.isNegative();
        number.abs();
        PrintOptions digitsOnly;
        digitsOnly.base = radix;
        digitsOnly.base_display = BASE_DISPLAY_NONE;
        digitsOnly.digit_grouping = DIGIT_GROUPING_NONE;
        digitsOnly.lower_case_numbers = false;
        digitsOnly.use_unicode_signs = false;
        digitsOnly.twos_complement = false;
        digitsOnly.number_fraction_format = FRACTION_DECIMAL;
        digitsOnly.max_decimals = 4096;
        digitsOnly.use_max_decimals = true;
        QString digits = QString::fromStdString(number.print(digitsOnly)).remove(QLatin1Char(' '));
        if (digits.isEmpty())
            return false;
        static QRegularExpression digitsRx(QStringLiteral("^[0-9A-Fa-f]+(?:\\.[0-9A-Fa-f]+)?$"));
        if (!digitsRx.match(digits).hasMatch())
            return false;
        *display = (negative ? QStringLiteral("-") : QString()) + prefix + digits.toUpper();
        *outValue = r.number().floatValue();
        return true;
    };

    // A word libqalculate does not know as a whole is split into units, prefixes
    // and constants ("multiplied" → mu·L·t·i·p·li·e·d·b·y, "on" → byte·n) and
    // gives a confident nonsense result. Returns the first such word of the
    // expression (the conversion target is libqalculate's to check), or empty.
    // A split into units alone is a compound unit and fine ("kWh").
    QHash<QString, bool> wordKnownCache;
    auto unknownWord = [&](const QString &expression) -> QString {
        std::string from = expression.toStdString();
        std::string to;
        m_calc->separateToExpression(from, to, eo, false, true);
        QString text = QString::fromStdString(from);
        static QRegularExpression literalRx(
            QStringLiteral(R"((?<![\p{L}\d_])0[xXbBoO][0-9A-Fa-f]+|(?<=\d)[eE][+-]?\d+)"),
            QRegularExpression::UseUnicodePropertiesOption);
        text.replace(literalRx, QStringLiteral(" 0 "));
        static const QSet<QString> keywords = {
            QStringLiteral("to"), QStringLiteral("mod"), QStringLiteral("rem"), QStringLiteral("and"),
            QStringLiteral("or"), QStringLiteral("xor"), QStringLiteral("not"), QStringLiteral("per"),
            QStringLiteral("times"), QStringLiteral("plus"), QStringLiteral("minus"),
        };
        static QRegularExpression wordRx(QStringLiteral(R"([\p{L}_][\p{L}\d_]*)"), QRegularExpression::UseUnicodePropertiesOption);
        auto it = wordRx.globalMatch(text);
        while (it.hasNext()) {
            const QString word = it.next().captured(0);
            if (keywords.contains(word.toLower()) || isUserVariable(word))
                continue;
            const auto cached = wordKnownCache.constFind(word);
            bool known = false;
            if (cached != wordKnownCache.constEnd()) {
                known = *cached;
            } else {
                const std::string name = word.toStdString();
                known = m_calc->getActiveVariable(name) || m_calc->getActiveFunction(name) || m_calc->getActiveUnit(name);
                if (!known) {
                    m_calc->clearMessages();
                    MathStructure parsed;
                    m_calc->parse(&parsed, name, eo.parse_options);
                    const bool messages = m_calc->message() != nullptr;
                    m_calc->clearMessages();
                    std::function<bool(const MathStructure &)> onlyUnits = [&](const MathStructure &m) -> bool {
                        if (m.isVariable() || m.isFunction() || m.isSymbolic()) return false;
                        for (size_t i = 0; i < m.size(); ++i)
                            if (!onlyUnits(m[i])) return false;
                        return true;
                    };
                    known = !messages && onlyUnits(parsed);
                }
                wordKnownCache.insert(word, known);
            }
            if (!known)
                return word;
        }
        return {};
    };

    // Text labels, as in Numi: unknown words in front of the first number of a
    // line ("rent 500", "Rent: 500", "car insurance 120", "food 300 EUR") only
    // name the line and are dropped before evaluation. A word libqalculate or
    // this document knows is never a label: a user variable ("price 2"), a unit
    // ("km 5", also prefixed or a power), a function ("sqrt 16"), a constant, a
    // keyword. A split into units counts as a unit only when it reads like one
    // (at most two units and a capital after the first letter, or two letters:
    // "kWh", "mAh", "Nm"); "gas", "bus", "food" are labels. Unknown words after
    // the number ("500 rent", "5 rent 3") still are errors. Returns the line
    // without its label, or the line itself.
    QHash<QString, bool> labelWordCache;
    auto stripTextLabel = [&](const QString &text) -> QString {
        static QRegularExpression labelRx(
            QStringLiteral(R"(^\s*((?:[\p{L}_][\p{L}\d_]*[ \t]+)*[\p{L}_][\p{L}\d_]*)(?:[ \t]*:[ \t]*|[ \t]+)(?=\d|\.\d|\p{Sc}))"),
            QRegularExpression::UseUnicodePropertiesOption);
        if (text.contains(QLatin1Char('=')))
            return text;
        const auto m = labelRx.match(text);
        if (!m.hasMatch())
            return text;
        const QString label = m.captured(1);
        if (substituteVars(label) != label)
            return text;
        static const QSet<QString> reserved = {
            QStringLiteral("to"), QStringLiteral("in"), QStringLiteral("as"), QStringLiteral("of"),
            QStringLiteral("from"), QStringLiteral("on"), QStringLiteral("off"), QStringLiteral("mod"),
            QStringLiteral("rem"), QStringLiteral("and"), QStringLiteral("or"), QStringLiteral("xor"),
            QStringLiteral("not"), QStringLiteral("per"), QStringLiteral("times"), QStringLiteral("plus"),
            QStringLiteral("minus"), QStringLiteral("divided"), QStringLiteral("multiplied"), QStringLiteral("by"),
            QStringLiteral("x"), QStringLiteral("is"), QStringLiteral("what"), QStringLiteral("today"),
            QStringLiteral("now"), QStringLiteral("tomorrow"), QStringLiteral("yesterday"), QStringLiteral("sec"),
            QStringLiteral("secs"), QStringLiteral("hex"), QStringLiteral("hexadecimal"), QStringLiteral("bin"),
            QStringLiteral("binary"), QStringLiteral("oct"), QStringLiteral("octal"),
        };
        static QRegularExpression wordRx(QStringLiteral(R"([\p{L}_][\p{L}\d_]*)"), QRegularExpression::UseUnicodePropertiesOption);
        auto it = wordRx.globalMatch(label);
        while (it.hasNext()) {
            const QString word = it.next().captured(0);
            if (reserved.contains(word.toLower()) || isUserVariable(word))
                return text;
            const auto cached = labelWordCache.constFind(word);
            bool isLabelWord = false;
            if (cached != labelWordCache.constEnd()) {
                isLabelWord = *cached;
            } else {
                const std::string name = word.toStdString();
                bool known = m_calc->getActiveVariable(name) || m_calc->getActiveFunction(name)
                             || m_calc->getActiveUnit(name) || hasUsdRateForSymbol(word);
                if (!known) {
                    m_calc->clearMessages();
                    MathStructure parsed;
                    m_calc->parse(&parsed, name, eo.parse_options);
                    const bool messages = m_calc->message() != nullptr;
                    m_calc->clearMessages();
                    if (!messages) {
                        if (parsed.isUnit() || (parsed.isPower() && parsed.size() == 2 && parsed[0].isUnit()))
                            known = true;
                        else if (parsed.isMultiplication() && parsed.size() == 2
                                 && parsed[0].isUnit() && parsed[1].isUnit()) {
                            bool innerCapital = false;
                            for (qsizetype i = 1; i < word.size(); ++i)
                                innerCapital = innerCapital || word.at(i).isUpper();
                            known = innerCapital || word.size() == 2;
                        }
                    }
                }
                isLabelWord = !known;
                labelWordCache.insert(word, isLabelWord);
            }
            if (!isLabelWord)
                return text;
        }
        return text.mid(m.capturedEnd());
    };

    // libqalculate returns what it could not simplify as a valid-looking result:
    // "5 / 0", "mod(5; 0)", "EUR 300 - 50", "1 m + 1 s". These are errors.
    std::function<QString(const MathStructure &)> unsimplifiedReason = [&](const MathStructure &m) -> QString {
        if (m.isPower() && m.size() == 2 && m[0].isZero() && m[1].isNumber() && m[1].number().isNegative())
            return QStringLiteral("Division by zero");
        if (m.isFunction() && m.function()) {
            bool numericArguments = m.size() > 0;
            for (size_t i = 0; i < m.size(); ++i)
                numericArguments = numericArguments && m[i].isNumber();
            const std::string name = m.function()->referenceName();
            if ((name == "mod" || name == "rem") && m.size() >= 2 && m[1].isZero())
                return QStringLiteral("Division by zero");
            if (numericArguments)
                return QStringLiteral("%1() could not be evaluated").arg(QString::fromStdString(name));
        }
        if (m.isAddition() && m.size() >= 2) {
            std::function<bool(const MathStructure &)> hasUnit = [&](const MathStructure &t) -> bool {
                if (t.isUnit()) return true;
                for (size_t i = 0; i < t.size(); ++i)
                    if (hasUnit(t[i])) return true;
                return false;
            };
            const bool firstHasUnit = hasUnit(m[0]);
            for (size_t i = 1; i < m.size(); ++i) {
                if (hasUnit(m[i]) != firstHasUnit)
                    return QStringLiteral("A plain number and a quantity with a unit cannot be added");
                if (firstHasUnit) {
                    MathStructure ratio(m[i]);
                    ratio.divide(m[0]);
                    if (!runWithTimeout(m_calc, kHelperTimeoutMs, [&] { ratio.eval(eo); }) || !ratio.isNumber())
                        return QStringLiteral("Incompatible units");
                }
            }
        }
        for (size_t i = 0; i < m.size(); ++i) {
            const QString inner = unsimplifiedReason(m[i]);
            if (!inner.isEmpty())
                return inner;
        }
        return {};
    };

    // "1 km in m", "90 min as h": Numi's other conversion words. libqalculate
    // reads "in" as inches and "as" as attoseconds, so a final "in/as <unit>"
    // becomes "to <unit>" when every word of the target is a unit, a currency
    // or a number base. "5 ft + 3 in" (no target) keeps its inches.
    auto rewriteConversionWord = [&](const QString &text) -> QString {
        static QRegularExpression rx(
            QStringLiteral(R"(^(.*[\p{L}\d)%°µ])\s+(?:in|as)\s+)") + unitPattern + QStringLiteral(R"(\s*$)"),
            QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption);
        const auto m = rx.match(text);
        if (!m.hasMatch())
            return text;
        static QRegularExpression wordRx(QStringLiteral("[A-Za-z°µ][A-Za-z0-9°µ]*"));
        static QRegularExpression baseRx(QStringLiteral("^(?:hex|hexadecimal|bin|binary|oct|octal)$"),
                                         QRegularExpression::CaseInsensitiveOption);
        auto it = wordRx.globalMatch(m.captured(2));
        while (it.hasNext()) {
            const QString word = it.next().captured(0);
            // A variable named like a unit stays the unit as a target (see substituteVars).
            if (isUserVariable(word) && !renamedSingleWordVars.contains(word))
                return text;
            if (!isUnitWord(word) && !hasUsdRateForSymbol(word) && !baseRx.match(word).hasMatch())
                return text;
        }
        return m.captured(1) + QStringLiteral(" to ") + m.captured(2);
    };

    // End of the operand that starts at `pos`: a number with an optional unit or
    // currency ("50", "1.5e3", "50 EUR", "5 km"), a bracket, a variable
    // (multi-word display names too) or a function call. Returns -1 if none.
    auto operandEnd = [&](const QString &text, qsizetype pos) -> qsizetype {
        auto matchingBracket = [&](qsizetype open) -> qsizetype {
            int depth = 0;
            for (qsizetype i = open; i < text.size(); ++i) {
                if (text.at(i) == QLatin1Char('(')) ++depth;
                else if (text.at(i) == QLatin1Char(')') && --depth == 0) return i + 1;
            }
            return -1;
        };
        while (pos < text.size() && text.at(pos).isSpace()) ++pos;
        if (pos < text.size() && (text.at(pos) == QLatin1Char('+') || text.at(pos) == QLatin1Char('-'))) ++pos;
        while (pos < text.size() && text.at(pos).isSpace()) ++pos;
        if (pos >= text.size())
            return -1;
        if (text.at(pos) == QLatin1Char('('))
            return matchingBracket(pos);
        static QRegularExpression numberRx(QStringLiteral(R"(\G(?:\d+(?:\.\d+)?|\.\d+)(?:[eE][+-]?\d+)?)"));
        const auto nm = numberRx.match(text, pos);
        if (nm.hasMatch()) {
            qsizetype end = nm.capturedEnd();
            static QRegularExpression unitRx(QStringLiteral(R"(\G\s*([A-Za-z°µ][A-Za-z0-9°µ]*(?:[/^][A-Za-z0-9°µ]+)*))"));
            const auto um = unitRx.match(text, end);
            static QRegularExpression keywordRx(QStringLiteral("^(?:to|in|as|of|from|on|off|mod|rem|and|or|xor|per)$"),
                                                QRegularExpression::CaseInsensitiveOption);
            if (um.hasMatch() && !keywordRx.match(um.captured(1)).hasMatch() && !isUserVariable(um.captured(1))) {
                static QRegularExpression firstWordRx(QStringLiteral("^[A-Za-z°µ][A-Za-z0-9°µ]*"));
                const QString word = firstWordRx.match(um.captured(1)).captured(0);
                if (isUnitWord(word) || hasUsdRateForSymbol(word))
                    end = um.capturedEnd();
            }
            return end;
        }
        for (const QString &name : std::as_const(multiWordDisplayNames)) {
            if (QStringView(text).mid(pos).startsWith(name)) {
                const qsizetype end = pos + name.size();
                if (end >= text.size() || !(text.at(end).isLetterOrNumber() || text.at(end) == QLatin1Char('_')))
                    return end;
            }
        }
        static QRegularExpression identifierRx(QStringLiteral(R"(\G[\p{L}_][\p{L}\d_]*)"),
                                               QRegularExpression::UseUnicodePropertiesOption);
        const auto im = identifierRx.match(text, pos);
        if (!im.hasMatch())
            return -1;
        qsizetype end = im.capturedEnd();
        if (end < text.size() && text.at(end) == QLatin1Char('('))
            return matchingBracket(end);
        return end;
    };

    // "X% of Y" (also "from"), "X% on Y" (Y plus X%) and "X% off Y" (Y minus X%)
    // anywhere in a line: only the matched fragment is rewritten, so whatever
    // stands before it keeps its place and sign ("5 + 20% of 50" → 15,
    // "-20% of 50" → -10). Rewritten right to left, so "10% of 20% of 50" nests.
    auto rewritePercent = [&](const QString &input) -> QString {
        static QRegularExpression percentRx(
            QStringLiteral(R"((?<![\p{L}\d_.])(\d+(?:\.\d+)?|\.\d+)\s*%\s+(of|from|on|off)\s+)"),
            QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption);
        QString text = input;
        for (int guard = 0; guard < 32; ++guard) {
            QRegularExpressionMatch last;
            auto it = percentRx.globalMatch(text);
            while (it.hasNext()) {
                const auto m = it.next();
                if (operandEnd(text, m.capturedEnd()) > 0)
                    last = m;
            }
            if (!last.hasMatch())
                break;
            const qsizetype end = operandEnd(text, last.capturedEnd());
            const QString operand = text.mid(last.capturedEnd(), end - last.capturedEnd()).trimmed();
            // An exact fraction: "10.5" → (105/1000), never a decimal string.
            const QString numStr = last.captured(1);
            const qsizetype dotPos = numStr.indexOf(QLatin1Char('.'));
            QString digits = numStr;
            digits.remove(QLatin1Char('.'));
            const int decimals = dotPos >= 0 ? int(numStr.size() - dotPos - 1) : 0;
            const QString fraction = QStringLiteral("(%1/1%2)").arg(digits, QString(decimals + 2, QLatin1Char('0')));
            const QString kind = last.captured(2).toLower();
            QString replacement;
            if (kind == QLatin1String("on"))
                replacement = QStringLiteral("((%1)*(1+%2))").arg(operand, fraction);
            else if (kind == QLatin1String("off"))
                replacement = QStringLiteral("((%1)*(1-%2))").arg(operand, fraction);
            else
                replacement = QStringLiteral("(%1*(%2))").arg(fraction, operand);
            text = text.left(last.capturedStart()) + replacement + text.mid(end);
        }
        return text;
    };

    const bool decimalComma = QLocale().decimalPoint() == QStringLiteral(",");
    // The amount of a printed quantity for the Total, from the exact structure:
    // divided by one of the unit it was printed in (libqalculate picks prefixes
    // while printing, 5000 m is shown as "5 km"). Reading the printed text back
    // is the last resort: it is rounded and in libqalculate's own number format.
    auto printedAmount = [&](const MathStructure &structure, const QString &printed, double *value) -> bool {
        QString key;
        if (totalKeyFromDisplay(printed, &key)) {
            m_calc->clearMessages();
            MathStructure one;
            calculateWithTimeout(m_calc, &one, QStringLiteral("1 %1").arg(key).toStdString(), kHelperTimeoutMs, eo);
            if (!m_calc->aborted() && !hasCalculationError(m_calc)) {
                MathStructure amount(structure);
                amount.divide(one);
                if (runWithTimeout(m_calc, kHelperTimeoutMs, [&] { amount.eval(eo); }) && amount.isNumber() && !amount.number().hasImaginaryPart() && std::isfinite(amount.number().floatValue())) {
                    *value = amount.number().floatValue();
                    return true;
                }
            }
        }
        if (quantityValue(structure, value) && structure.isNumber())
            return true;
        return parseDisplayNumber(printed, value);
    };
    // Display name assigned on each line (empty for other lines), for the Total.
    QVector<QString> assignedNames(lines.size());

    // ── Per-line result cache ────────────────────────────────────────────────
    // Every keypress re-evaluates the whole document. A line whose result cannot
    // have changed is taken from the previous run instead of being calculated
    // again: one heavy line (3 s timeout) used to keep a core busy for as long as
    // the user typed anywhere else. The key chains the text of the line and of
    // every line above it (so the same variables are defined), the poisoned
    // flags, the variable names of the whole document (a variable named like a
    // unit changes that word everywhere), and the settings; rates clear the
    // cache. A line that names no variable only needs its own text. Assignments always run, because they define variables for later
    // lines. A line that reads the clock is never cached, and nothing is cached
    // below an assignment that does.
    static const QRegularExpression volatileWordRx(
        QStringLiteral(R"(\b(?:now|time|today|tomorrow|yesterday|rand\w*|random|date\w*|timestamp|clock)\b)"),
        QRegularExpression::CaseInsensitiveOption);
    size_t cacheBase = qHashMulti(0, m_decimalPlaces, m_defaultCurrency);
    for (auto it = m_displayToInternal.constBegin(); it != m_displayToInternal.constEnd(); ++it)
        cacheBase = qHashMulti(cacheBase, it.key(), it.value());
    for (const QString &name : std::as_const(conflictingInternalNames))
        cacheBase = qHashMulti(cacheBase, name);
    size_t cacheChain = cacheBase;
    // Only assignments change the calculator's state, and only through the
    // document's variables: a line that names none of them does not depend on
    // the lines above and is keyed by its own text (edits above keep it cached).
    static const QRegularExpression cacheWordRx(QStringLiteral(R"([\p{L}_][\p{L}\d_]*)"),
                                                QRegularExpression::UseUnicodePropertiesOption);
    auto namesUserVariable = [&](const QString &text) {
        for (const QString &disp : std::as_const(multiWordDisplayNames))
            if (text.contains(disp)) return true;
        for (auto it = cacheWordRx.globalMatch(text); it.hasNext();) {
            const QString word = it.next().captured(0);
            if (m_displayToInternal.contains(word) || m_internalToDisplay.contains(word)
                    || temperatureVars.contains(word))
                return true;
        }
        return false;
    };
    bool volatilePrefix = false;
    QHash<size_t, LineResult> nextLineCache;
    int cacheIndex = -1;          // line whose result is stored under cacheKey when it finishes
    size_t cacheKey = 0;
    const std::function<void(int)> progress = [&](int index) {
        if (index == cacheIndex)
            nextLineCache.insert(cacheKey, results.at(index));
        if (reportProgress)
            reportProgress(index);
    };

    for (const QString &rawLine : lines) {
        LineResult res;
        res.ok = false;
        QString trimmed = rawLine.trimmed();
        cacheChain = qHashMulti(cacheChain, rawLine, skipLines.contains(results.size()));
        const bool readsClock = volatileWordRx.match(trimmed).hasMatch();
        if (readsClock && trimmed.contains(QLatin1Char('=')))
            volatilePrefix = true;   // a variable holds the time now: anything below may use it
        cacheIndex = -1;

        res.highlightedHtml = m_highlighter->highlightLine(rawLine, singleWordVars, multiWordVarsSorted);

        // The document was superseded (new input arrived): stop spending time
        // on the remaining lines, the caller discards this result set anyway.
        if (m_abortRequested.load()) {
            res.ok = true;
            results.append(res);
            if (progress) progress(results.size() - 1);
            continue;
        }

        // Poisoned by the GUI watchdog: this exact line hung the engine before.
        if (skipLines.contains(results.size())) {
            res.ok = false;
            res.error = QStringLiteral("Calculation took too long");
            results.append(res);
            if (progress) progress(results.size() - 1);
            continue;
        }

        // Empty / comment lines
        if (trimmed.isEmpty() || trimmed.startsWith("//") || trimmed.startsWith("#")) {
            res.ok = true;
            res.result = "";
            results.append(res);
            if (progress) progress(results.size() - 1);
            continue;
        }

        if (!volatilePrefix && !readsClock && !trimmed.contains(QLatin1Char('='))) {
            const size_t key = namesUserVariable(trimmed) ? cacheChain : qHashMulti(cacheBase, rawLine, 0x6c696e65);
            const auto cached = m_lineCache.constFind(key);
            if (cached != m_lineCache.constEnd()) {
                LineResult hit = *cached;
                hit.highlightedHtml = res.highlightedHtml;
                nextLineCache.insert(key, hit);
                results.append(hit);
                if (reportProgress) reportProgress(results.size() - 1);
                continue;
            }
            cacheIndex = results.size();
            cacheKey = key;
        }

        // Preprocess input: one notation for every evaluator below. Numbers
        // lose their group separators and use a decimal point (a decimal comma
        // is accepted, see normaliseNumberSeparators), currency symbols become
        // codes, Numi's word operators and conversion words become libqalculate's.
        QString line = replaceCurrencySymbols(stripTextLabel(rawLine));
        line = normaliseNumberSeparators(line, decimalComma);
        line = replaceWordOperators(line);
        line = normaliseTemperatureNames(line);
        line = rewriteConversionWord(line);
        line = rewritePercent(line);
        trimmed = line.trimmed();
        const QString totalKey = totalKeyForExpression(trimmed);

        {
            QString clock;
            if (tryClockTime(trimmed, &clock)) {
                res.ok = true;
                res.result = clock;
                results.append(res);
                if (progress) progress(results.size() - 1);
                continue;
            }
        }

        // "50 as a % of 200", "50 is what % of 200" → 25%.
        {
            static QRegularExpression shareRx(
                R"(^(.+?)\s+(?:as\s+(?:an?\s*)?%|is\s+what\s*%)\s+of\s+(.+)$)", QRegularExpression::CaseInsensitiveOption);
            const auto sm = shareRx.match(trimmed);
            double share = 0.0;
            if (sm.hasMatch()) {
                if (numberOf(QStringLiteral("(%1)/(%2)*100").arg(substituteVars(sm.captured(1)), substituteVars(sm.captured(2))), &share)) {
                    res.ok = true;
                    res.result = smartFormat(share, m_decimalPlaces) + QLatin1Char('%');
                } else {
                    res.ok = false;
                    res.error = QStringLiteral("Both sides of \"as a % of\" must be numbers of the same kind");
                }
                results.append(res);
                if (progress) progress(results.size() - 1);
                continue;
            }
        }

        // Support ':' as division operator (e.g. 2:4 -> 2/4)
        static QRegularExpression colonDivRegex("(?<=\\d)\\s*:\\s*(?=\\d)");
        line.replace(colonDivRegex, "/");

        // Unified currency evaluator: handles variables with currency tags, multi-currency
        // sums, cross-crypto arithmetic, and explicit conversions — all via our rate tables.
        // Must run before libqalculate to prevent it from choosing an arbitrary output unit.
        // The Total sums the exact amount (`currValue`), never the rounded text.
        {
            QString currResult, currTag;
            double currValue = 0.0;
            bool currencyHandled = tryEvaluateCurrencyExpr(line.trimmed(), &currResult, &currTag, &currValue);
            if (!currencyHandled) {
                QString rewritten;
                currencyHandled = tryCurrencyConversionThenMath(line, &currResult, &currTag, &rewritten, &currValue)
                                  || tryCurrencyBracketMath(line, &currResult, &currTag, &currValue);
                if (!currencyHandled && !rewritten.isEmpty()) {
                    line = rewritten;
                    currencyHandled = tryEvaluateCurrencyExpr(line.trimmed(), &currResult, &currTag, &currValue);
                }
                if (!currencyHandled && !assignmentRegex.match(line.trimmed()).hasMatch())
                    currencyHandled = tryCurrencyAnyMath(line, &currResult, &currTag, &currValue);
            }

            if (currencyHandled) {
                res.ok = std::isfinite(currValue);
                res.result = currResult;
                res.hasNumericValue = res.ok;
                res.numericValue = currValue;
                res.totalKey = currTag.isEmpty() ? totalKey : currTag;
                if (!res.ok) res.error = QStringLiteral("Result is not a finite number");
                results.append(res);
                if (progress) progress(results.size() - 1);
                continue;
            }
        }

        if (isIncompleteExpression(trimmed)) {
            res.ok = true;
            res.result = "";
            results.append(res);
            if (progress) progress(results.size() - 1);
            continue;
        }

        if (hasExplicitDivisionByZero(trimmed)) {
            res.ok = false;
            res.error = QStringLiteral("Division by zero");
            results.append(res);
            if (progress) progress(results.size() - 1);
            continue;
        }

        if (trimmed.compare(QStringLiteral("time"), Qt::CaseInsensitive) == 0) {
            res.ok = true;
            res.result = QTime::currentTime().toString(QStringLiteral("HH:mm:ss"));
            results.append(res);
            if (progress) progress(results.size() - 1);
            continue;
        }

        if (trimmed.compare(QStringLiteral("now"), Qt::CaseInsensitive) == 0) {
            res.ok = true;
            res.result = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
            results.append(res);
            if (progress) progress(results.size() - 1);
            continue;
        }

        {
            QString timeArithResult;
            if (tryTimeArithmetic(trimmed, &timeArithResult)) {
                res.ok = true;
                res.result = timeArithResult;
                results.append(res);
        if (progress) progress(results.size() - 1);
                continue;
            }
        }

        QString dateDifferenceResult;
        if (tryDateDifference(trimmed, &dateDifferenceResult)) {
            res.ok = true;
            res.result = dateDifferenceResult;
            results.append(res);
            if (progress) progress(results.size() - 1);
            continue;
        }

        QString dateArithmeticResult;
        if (tryDateArithmetic(trimmed, &dateArithmeticResult)) {
            res.ok = true;
            res.result = dateArithmeticResult;
            results.append(res);
            if (progress) progress(results.size() - 1);
            continue;
        }
        if (startsWithDate(trimmed)) {
            res.ok = false;
            res.error = QStringLiteral("Dates can be shifted by whole days, weeks, months or years");
            results.append(res);
            if (progress) progress(results.size() - 1);
            continue;
        }

        {
            QString tempDisplay, tempError;
            double tempValue = 0.0;
            if (tryTemperatureExpression(trimmed, &tempDisplay, &tempValue, &tempError)) {
                if (!tempError.isEmpty()) {
                    res.ok = false;
                    res.error = tempError;
                } else {
                    res.ok = true;
                    res.result = tempDisplay;
                    res.hasNumericValue = true;
                    res.numericValue = tempValue;
                }
                results.append(res);
                if (progress) progress(results.size() - 1);
                continue;
            }
        }

        {
            QString baseDisplay, baseError;
            double baseValue = 0.0;
            if (tryBaseConversion(line, &baseDisplay, &baseValue, &baseError)) {
                res.ok = baseError.isEmpty();
                res.result = res.ok ? baseDisplay : QString();
                res.error = baseError;
                results.append(res);
                if (progress) progress(results.size() - 1);
                continue;
            }
        }

        bool currencyConverted = false;
        double convertedValue = 0.0;
        const QString currencyResult = convertCurrencyExpression(line, &currencyConverted, &convertedValue);
        if (currencyConverted) {
            res.ok = true;
            res.result = currencyResult;
            res.hasNumericValue = true;
            res.numericValue = convertedValue;
            res.totalKey = totalKey;
            results.append(res);
            if (progress) progress(results.size() - 1);
            continue;
        }

        // 1. "now" → "today()"
        static QRegularExpression nowRegex("\\bnow\\b", QRegularExpression::CaseInsensitiveOption);
        line.replace(nowRegex, "today()");

        // 2. Case-insensitive currencies: uppercase standalone 3-letter words
        //    Avoids converting natural-language words (to, in, of, as, from)
        static QSet<QString> skipWords = {"the", "and", "but", "not", "for", "nor",
                                           "yet", "has", "had", "was", "are", "its"};
        static QRegularExpression currencyRegex("\\b([a-z]{3,5})\\b");
        
        auto preprocessCurrencies = [&](QString l) -> QString {
            QRegularExpressionMatchIterator currIt = currencyRegex.globalMatch(l);
            struct Replacement { qsizetype start; qsizetype len; QString replacement; };
            QList<Replacement> reps;
            while (currIt.hasNext()) {
                auto m = currIt.next();
                QString word = m.captured(1);
                QString upper = word.toUpper();
                if (!skipWords.contains(word) && m_calc->getUnit(upper.toStdString())) {
                    reps.prepend({m.capturedStart(1), m.capturedLength(1), upper});
                }
            }
            for (const auto &r : reps)
                l.replace(r.start, r.len, r.replacement);
            return l;
        };

        line = preprocessCurrencies(line);

        // 3. Percentage patterns were rewritten with the rest of the input (rewritePercent).

        // 4. Variable assignment: detect first, then preprocess RHS
        auto assignMatch = assignmentRegex.match(line.trimmed());
        if (assignMatch.hasMatch()) {
            QString displayName = assignMatch.captured(1).trimmed();
            assignedNames[results.size()] = displayName;
            // For names not in the map (skipped due to collision), normalise the same way.
            QString internalName = m_displayToInternal.contains(displayName)
                ? m_displayToInternal.value(displayName)
                : QString(displayName).replace(QRegularExpression("\\s+"), "_");

            // Detect collision: two different display names map to the same internal name.
            if (conflictingInternalNames.contains(internalName)) {
                res.ok = false;
                res.error = QStringLiteral("Variable name conflict: \"%1\" clashes with another variable name").arg(displayName);
                results.append(res);
        if (progress) progress(results.size() - 1);
                continue;
            }

            // Validation: prevent using keywords as variable names.
            // We allow shadowing units (like 'A' for Ampere) as it's common in calculations.
            if (isIncompleteExpression(displayName)) {
                res.ok = false;
                res.error = QStringLiteral("Reserved name: %1").arg(displayName);
                results.append(res);
        if (progress) progress(results.size() - 1);
                continue;
            }

            // Strip "(annotation) = value" prefix from RHS — Numi syntax for labeled assignments.
            // e.g., "X = (label) = 100 + 200": (label) is an annotation, 100+200 is the actual value.
            static QRegularExpression annotationPrefixRe(R"(^\(.*?\)\s*[=:]=?\s*(.+)$)");
            QString rawRhs = assignMatch.captured(2).trimmed();
            auto annM = annotationPrefixRe.match(rawRhs);
            if (annM.hasMatch())
                rawRhs = annM.captured(1).trimmed();

            // Preprocess RHS: substitute multi-word display names, then apply percent patterns.
            QString rhs = substituteVars(rawRhs);
            {
                const QString continued = convertThenContinue(rhs);
                rhs = continued != rhs ? continued : resolveBracketedConversions(rhs);
            }

            // Temperature shorthand or a number base on the right side
            // ("c = 100 F to C + 5", "h = 255 to hex"): the variable holds the number.
            {
                QString tempDisplay, tempError;
                double tempValue = 0.0;
                QString tempScale;
                const bool isTemperature = tryTemperatureExpression(rawRhs, &tempDisplay, &tempValue, &tempError, &tempScale);
                // Whatever the variable held before, it is assigned anew on this line.
                temperatureVars.remove(displayName);
                if (isTemperature || tryBaseConversion(rawRhs, &tempDisplay, &tempValue, &tempError)) {
                    if (!tempError.isEmpty()) {
                        res.ok = false;
                        res.error = tempError;
                    } else {
                        m_varNumericValue[displayName] = tempValue;
                        m_userVarDisplayValues[displayName] = tempDisplay;
                        if (!tempScale.isEmpty())
                            temperatureVars.insert(displayName, tempScale);
                        const QString assignment = QStringLiteral("%1 := %2").arg(internalName).arg(tempValue, 0, 'g', 15);
                        MathStructure assigned;
                        calculateWithTimeout(m_calc, &assigned, assignment.toStdString(), kLineTimeoutMs, eo);
                        res.ok = true;
                        res.result = tempDisplay;
                        // A number shown in another base stays out of the total, as on its own line.
                        res.hasNumericValue = !tempDisplay.contains(QRegularExpression(QStringLiteral("^-?0[xbo]")));
                        res.numericValue = tempValue;
                    }
                    results.append(res);
                    if (progress) progress(results.size() - 1);
                    continue;
                }
            }

            // Try currency evaluation on the RHS before libqalculate.
            // tryEvaluateCurrencyExpr looks up m_varCurrencyTag by display name — pass original RHS.
            const QString rhsForCurrency = rawRhs;
            {
                QString currResult, currTag;
                double numVal = 0.0;
                if (tryEvaluateCurrencyExpr(rhsForCurrency, &currResult, &currTag, &numVal)
                        || tryCurrencyConversionThenMath(rhsForCurrency, &currResult, &currTag, nullptr, &numVal)
                        || tryCurrencyBracketMath(rhsForCurrency, &currResult, &currTag, &numVal)
                        || tryCurrencyAnyMath(rhsForCurrency, &currResult, &currTag, &numVal)) {
                    if (std::isfinite(numVal)) {
                        m_varCurrencyTag[displayName]  = currTag;
                        m_varNumericValue[displayName] = numVal;
                        m_userVarDisplayValues[displayName] = currResult;
                        // Store as plain number in libqalculate so arithmetic with
                        // other variables continues to work.
                        const QString qa = QStringLiteral("%1 := %2")
                                            .arg(internalName)
                                            .arg(numVal, 0, 'g', 15);
                        MathStructure tmp;
                        calculateWithTimeout(m_calc, &tmp, qa.toStdString(), kLineTimeoutMs, eo);
                        res.ok = true;
                        res.result = currResult;
                        res.hasNumericValue = true;
                        res.numericValue = numVal;
                        res.totalKey = currTag.isEmpty() ? totalKey : currTag;
                        results.append(res);
        if (progress) progress(results.size() - 1);
                        continue;
                    }
                }
            }

            const QString rhsUnknown = unknownWord(rhs);
            if (!rhsUnknown.isEmpty()) {
                res.ok = false;
                res.error = QStringLiteral("Unknown word: \"%1\"").arg(rhsUnknown);
            } else try {
                m_calc->clearMessages();
                MathStructure rhsResult;
                calculateWithTimeout(m_calc, &rhsResult, rhs.toStdString(), kLineTimeoutMs, eo);
                QString rhsError = takeCalculationError(m_calc);
                if (rhsError.isEmpty())
                    rhsError = unsimplifiedReason(rhsResult);
                if (m_calc->aborted() || !rhsError.isEmpty() || rhsResult.isUndefined() || rhsResult.isInfinite()) {
                    res.ok = false;
                    res.error = describeFailure(m_calc, rhsResult, rhsError);
                } else {
                    // Set the variable in the calculator using the internal (underscore) name.
                    QString assignment = QString("%1 := %2").arg(internalName, rhs);
                    MathStructure _assignTmp;
                    calculateWithTimeout(m_calc, &_assignTmp, assignment.toStdString(), kLineTimeoutMs, eo);

                    if (rhsResult.isNumber() && !rhsResult.number().hasImaginaryPart()) {
                        double v = rhsResult.number().floatValue();
                        if (!std::isfinite(v)) {
                            res.ok = false;
                            res.error = QStringLiteral("Result is not a finite number");
                        } else {
                            m_varNumericValue[displayName] = v;
                            res.result = smartFormat(rhsResult.number(), m_decimalPlaces);
                            m_userVarDisplayValues[displayName] = res.result;
                            res.hasNumericValue = true;
                            res.numericValue = v;
                            res.totalKey = totalKey;
                            res.ok = true;
                        }
                    } else {
                        QString rhsStr = tidyLibraryOutput(QString::fromStdString(m_calc->print(rhsResult, 2000, po_display)));
                        res.result = rhsStr;
                        QString printError = takeCalculationError(m_calc);
                        // "x = 2,5" used to store the first element of a vector.
                        if (printError.isEmpty() && rhsStr.startsWith(QLatin1Char('[')) && rhsStr.endsWith(QLatin1Char(']')))
                            printError = QStringLiteral("Vectors and matrices are not supported");
                        if (printError.isEmpty())
                            printError = temperatureLetterError(rhsStr);
                        res.ok = printError.isEmpty();
                        if (!res.ok) {
                            res.error = printError;
                            res.result.clear();
                        } else {
                            m_userVarDisplayValues[displayName] = rhsStr;
                            // Re-assign as plain number so downstream arithmetic works.
                            double numericForVar = 0.0;
                            if (printedAmount(rhsResult, rhsStr, &numericForVar) && std::isfinite(numericForVar)) {
                                m_varNumericValue[displayName] = numericForVar;
                                QString numAssignment = QString("%1 := %2").arg(internalName).arg(numericForVar, 0, 'g', 15);
                                MathStructure _numTmp;
                                calculateWithTimeout(m_calc, &_numTmp, numAssignment.toStdString(), kLineTimeoutMs, eo);
                                res.hasNumericValue = true;
                                res.numericValue = numericForVar;
                                QString displayKey;
                                res.totalKey = totalKeyFromDisplay(rhsStr, &displayKey) ? displayKey : totalKey;
                            }
                        }
                    }
                }
            } catch (...) {
                res.ok = false;
                res.error = QStringLiteral("Internal calculation error");
            }
        } else {
            line = substituteVars(line);
            {
                const QString continued = convertThenContinue(line);
                line = continued != line ? continued : resolveBracketedConversions(line);
            }
            const QString lineUnknown = unknownWord(line);
            if (!lineUnknown.isEmpty()) {
                res.ok = false;
                res.error = QStringLiteral("Unknown word: \"%1\"").arg(lineUnknown);
            } else try {
                m_calc->clearMessages();
                MathStructure result;
                calculateWithTimeout(m_calc, &result, line.toStdString(), kLineTimeoutMs, eo);
                QString calcError = takeCalculationError(m_calc);
                if (calcError.isEmpty())
                    calcError = unsimplifiedReason(result);
                if (m_calc->aborted() || !calcError.isEmpty() || result.isUndefined() || result.isInfinite()) {
                    res.ok = false;
                    res.error = describeFailure(m_calc, result, calcError);
                } else if (result.isNumber() && !result.number().hasImaginaryPart()) {
                    double v = result.number().floatValue();
                    if (!std::isfinite(v)) {
                        res.ok = false;
                        res.error = QStringLiteral("Result is not a finite number");
                    } else {
                        res.result = smartFormat(result.number(), m_decimalPlaces);
                        res.hasNumericValue = true;
                        res.numericValue = v;
                        res.totalKey = totalKey;
                        res.ok = true;
                    }
                } else {
                    // Expanding is cosmetic: when it runs out of time the result is
                    // shown as calculate() left it.
                    MathStructure resVal = result;
                    if (!runWithTimeout(m_calc, kHelperTimeoutMs, [&] { resVal.expand(eo); }))
                        resVal = result;
                    QString out = tidyLibraryOutput(QString::fromStdString(m_calc->print(resVal, 2000, po_display)));
                    // Strip surrounding quotes (dates, strings)
                    if (out.startsWith('"') && out.endsWith('"'))
                        out = out.mid(1, out.length() - 2);

                    // Disallow vectors/matrices. 
                    // Previously we also disallowed " + " and " - " to hide unsimplified results,
                    // but this broke currency sums (e.g. 600 AED + 400 USD).
                    const QString letterError = temperatureLetterError(out);
                    if (out.startsWith('[') && out.endsWith(']')) {
                        res.ok = false;
                        res.error = QStringLiteral("Vectors and matrices are not supported");
                    } else if (!letterError.isEmpty()) {
                        res.ok = false;
                        res.error = letterError;
                    } else {
                        res.result = out;
                        static QRegularExpression conversionWord(
                            "\\b(?:to|in|as)\\b",
                            QRegularExpression::CaseInsensitiveOption);
                        // A printed single quantity ("USD 302.39", "5 km") is keyed by
                        // the unit it was printed in; a conversion keeps its target key.
                        QString displayKey;
                        const bool singleQuantity = totalKeyFromDisplay(out, &displayKey);
                        if (singleQuantity || conversionWord.match(trimmed).hasMatch())
                            res.hasNumericValue = printedAmount(resVal, out, &res.numericValue);
                        if (res.hasNumericValue)
                            res.totalKey = singleQuantity ? displayKey : totalKey;
                        // A quantity printed with mixed units ("1 h + 30 min") has no
                        // single number to read back: take the amount in the unit the
                        // line converts to.
                        static QRegularExpression finalTargetRx(
                            QStringLiteral(R"(^(.+)\s+(?:to|in|as)\s+)") + unitPattern + QStringLiteral(R"(\s*$)"),
                            QRegularExpression::CaseInsensitiveOption);
                        const auto target = finalTargetRx.match(line.trimmed());
                        double amount = 0.0;
                        static QRegularExpression mixedUnitsRx(R"(\s[+-]\s)");
                        if (!singleQuantity && out.contains(mixedUnitsRx) && target.hasMatch()
                                && !target.captured(1).contains(conversionWordRx)
                                && numberOf(QStringLiteral("(%1)/(1 %2)").arg(target.captured(1), target.captured(2)), &amount)) {
                            res.hasNumericValue = true;
                            res.numericValue = amount;
                            res.totalKey = totalKeyForExpression(QStringLiteral("to ") + target.captured(2));
                        }
                        const QString printError = takeCalculationError(m_calc);
                        res.ok = printError.isEmpty();
                        if (!res.ok) res.error = printError;
                    }
                    if (!res.ok && res.error.isEmpty()) res.error = "Error";
                }
            } catch (...) {
                res.ok = false;
                res.error = QStringLiteral("Internal calculation error");
            }
        }

        if (res.ok && !res.hasNumericValue && !res.result.isEmpty()) {
            bool containsDigits = trimmed.contains(QRegularExpression("\\d"));
            bool isAssignment = trimmed.contains('=');
            bool hasOperators = trimmed.contains(QRegularExpression("[+\\-*/^%]"));
            bool isKnownSymbol = m_calc->getVariable(trimmed.toStdString()) 
                              || m_calc->getUnit(trimmed.toStdString())
                              || m_calc->getFunction(trimmed.toStdString());
            
            if (!containsDigits && !isAssignment && !hasOperators && !isKnownSymbol) {
                res.ok = true;
                res.result = "";
                res.error = "";
            }
        }

        if (!res.ok) {
            // If the line fails and contains no digits, treat it as junk text/comment and hide result
            if (!trimmed.contains(QRegularExpression("\\d"))) {
                res.ok = true;
                res.result = "";
                res.error = "";
            } else {
                if (res.error.isEmpty())
                    res.error = "Error";
            }
        }

        results.append(res);
        if (progress) progress(results.size() - 1);
    }

    // Total footer, part 1: a variable's own line is not counted again when a
    // later line uses the variable ("price = 100" / "price * 2" totals 200).
    for (qsizetype i = 0; i < results.size() && i < assignedNames.size(); ++i) {
        const QString &name = assignedNames.at(i);
        if (name.isEmpty() || results.at(i).totalKey.isEmpty())
            continue;
        const QRegularExpression nameRx(
            QStringLiteral("(?<![\\p{L}\\d_])%1(?![\\p{L}\\d_])").arg(QRegularExpression::escape(name)),
            QRegularExpression::UseUnicodePropertiesOption);
        for (qsizetype j = i + 1; j < lines.size(); ++j) {
            QString used = lines.at(j).trimmed();
            if (used.startsWith(QLatin1Char('#')) || used.startsWith(QStringLiteral("//")))
                continue;
            // A later "name = ..." counts only through its right side.
            if (assignedNames.value(j) == name)
                used = used.mid(used.indexOf(QLatin1Char('=')) + 1);
            if (used.contains(nameRx)) {
                results[i].totalKey.clear();
                break;
            }
            if (assignedNames.value(j) == name)
                break;   // reassigned before any use
        }
    }

    // Total footer, part 2: lengths, times, masses… in different but compatible
    // units are summed in the unit of the first such row ("5 km" + "300 m").
    {
        QString firstUnit;
        QHash<QString, double> factors;
        bool compatible = true;
        for (const LineResult &r : std::as_const(results)) {
            if (!r.ok || !r.hasNumericValue || r.totalKey.isEmpty() || r.totalKey == kPlainTotalKey
                    || hasUsdRateForSymbol(r.totalKey))
                continue;
            if (firstUnit.isEmpty()) {
                firstUnit = r.totalKey;
                factors.insert(firstUnit, 1.0);
                continue;
            }
            if (factors.contains(r.totalKey))
                continue;
            m_calc->clearMessages();
            MathStructure ratio;
            calculateWithTimeout(m_calc, &ratio, QStringLiteral("(1 %1)/(1 %2)").arg(r.totalKey, firstUnit).toStdString(),
                              kHelperTimeoutMs, eo);
            const bool failed = m_calc->aborted() || hasCalculationError(m_calc);
            if (failed || !ratio.isNumber() || ratio.number().hasImaginaryPart()
                    || !std::isfinite(ratio.number().floatValue())) {
                compatible = false;
                break;
            }
            factors.insert(r.totalKey, ratio.number().floatValue());
        }
        if (compatible && factors.size() > 1) {
            for (LineResult &r : results) {
                const auto factor = factors.constFind(r.totalKey);
                if (factor == factors.constEnd() || !r.hasNumericValue)
                    continue;
                r.numericValue *= *factor;
                r.totalKey = firstUnit;
            }
        }
    }

    // A superseded run stopped early: keep what the previous run knew as well.
    if (m_abortRequested.load() && m_lineCache.size() < 4096)
        m_lineCache.insert(nextLineCache);
    else
        m_lineCache = std::move(nextLineCache);

    if (m_nameIndexDirty)
        rebuildNameIndexLocked();

    {
        QMutexLocker snapshotLock(&m_snapshotMutex);
        m_snapshotVarNames = m_displayToInternal.keys();
        m_snapshotVarValues.clear();
        for (auto it = m_userVarDisplayValues.constBegin(); it != m_userVarDisplayValues.constEnd(); ++it)
            m_snapshotVarValues.insert(it.key(), it.value());
    }

    return results;
}

// Case-insensitive prefix match against a libqalculate name (std::string).
static bool caseInsensitivePrefixMatch(const std::string &name, const std::string &lowerPrefix)
{
    if (name.size() < lowerPrefix.size()) return false;
    for (size_t i = 0; i < lowerPrefix.size(); ++i)
        if (std::tolower((unsigned char)name[i]) != (unsigned char)lowerPrefix[i]) return false;
    return true;
}

QString QalcBridge::getCompletion(const QString &prefix) {
    if (prefix.isEmpty()) return prefix;
    QMutexLocker locker(&m_calcMutex);

    QStringList matches;
    std::string p = prefix.toLower().toStdString();

    for (size_t i = 0; ; ++i) {
        Unit *u = m_calc->getUnit(i);
        if (!u) break;
        for (size_t j = 0; j < u->countNames(); ++j) {
            const std::string &name = u->getName(j).name;
            if (caseInsensitivePrefixMatch(name, p)) matches << QString::fromStdString(name);
        }
    }
    for (size_t i = 0; ; ++i) {
        Variable *v = m_calc->getVariable(i);
        if (!v) break;
        for (size_t j = 0; j < v->countNames(); ++j) {
            const std::string &name = v->getName(j).name;
            if (caseInsensitivePrefixMatch(name, p)) matches << QString::fromStdString(name);
        }
    }
    for (size_t i = 0; ; ++i) {
        MathFunction *f = m_calc->getFunction(i);
        if (!f) break;
        for (size_t j = 0; j < f->countNames(); ++j) {
            const std::string &name = f->getName(j).name;
            if (caseInsensitivePrefixMatch(name, p)) matches << QString::fromStdString(name);
        }
    }

    static const QStringList keywords = {
        "today", "tomorrow", "yesterday", "now",
        "days", "weeks", "months", "years"
    };
    for (const auto &kw : keywords) {
        if (kw.startsWith(prefix, Qt::CaseInsensitive)) matches << kw;
    }

    matches.removeDuplicates();
    if (matches.isEmpty()) return prefix;
    if (matches.size() == 1) return matches.first();

    QString common = matches.first();
    for (int i = 1; i < matches.size(); ++i) {
        const QString &s = matches.at(i);
        int j = 0;
        while (j < common.length() && j < s.length() &&
               common[j].toLower() == s[j].toLower())
            j++;
        common = common.left(j);
    }
    return common.isEmpty() ? prefix : common;
}

QStringList QalcBridge::getCompletions(const QString &lineContext) {
    if (lineContext.trimmed().isEmpty()) return {};

    // Extract the "current segment" = text after the last operator/separator on this line.
    static const QString separators = QStringLiteral("+-*/()=^%,;");
    int sepPos = -1;
    for (int i = lineContext.length() - 1; i >= 0; --i) {
        if (separators.contains(lineContext[i])) { sepPos = i; break; }
    }
    QString segment = lineContext.mid(sepPos + 1);
    int lead = 0;
    while (lead < segment.length() && segment[lead] == ' ') ++lead;
    segment = segment.mid(lead);

    // For keyword matching: last space-separated token ("30 da" → "da").
    const int lastSpace = segment.lastIndexOf(' ');
    const QString lastWord = lastSpace != -1 ? segment.mid(lastSpace + 1) : segment;

    // For user-variable matching: full segment trimmed ("Var name " → "Var name")
    // so that typing a complete first word + space can complete multi-word variables.
    const QString segmentTrimmed = segment.trimmed();

    if (segmentTrimmed.isEmpty()) return {};

    QStringList result;
    QSet<QString> seen;

    // User-defined variables: match against full segment (supports multi-word completions).
    // Read from the snapshot published by the last evaluateDocument() run, so the
    // GUI thread never touches state the worker thread may be rewriting.
    {
        QMutexLocker snapshotLock(&m_snapshotMutex);
        for (const QString &displayName : std::as_const(m_snapshotVarNames)) {
            if (displayName.startsWith(segmentTrimmed, Qt::CaseInsensitive) && !seen.contains(displayName)) {
                seen.insert(displayName);
                result << (displayName + '\t' + m_snapshotVarValues.value(displayName));
            }
        }
    }

    // Keywords: match against last word only (single-token, never multi-word).
    if (!lastWord.isEmpty()) {
        static const QStringList keywords = {
            "today", "tomorrow", "yesterday", "now",
            "days", "weeks", "months", "years",
            "seconds", "minutes", "hours"
        };
        for (const auto &kw : keywords) {
            if (kw.startsWith(lastWord, Qt::CaseInsensitive) && !seen.contains(kw)) {
                seen.insert(kw);
                result << (kw + '\t');
            }
        }
    }

    std::sort(result.begin(), result.end(), [](const QString &a, const QString &b) {
        return a.section('\t', 0, 0).compare(b.section('\t', 0, 0), Qt::CaseInsensitive) < 0;
    });

    // Units, currencies and functions known to libqalculate: from two typed
    // characters on, currencies first, then units, then functions. The index
    // is pre-sorted (shorter names first), so the closest matches lead.
    if (lastWord.size() >= 2) {
        constexpr int kMaxLibraryCompletions = 12;

        // SI prefixes live apart from units in libqalculate ("kilometer" is
        // prefix + "meter"), so the everyday combinations are synthesised here.
        static const QStringList prefixes = {
            QStringLiteral("kilo"), QStringLiteral("mega"), QStringLiteral("giga"), QStringLiteral("tera"),
            QStringLiteral("milli"), QStringLiteral("micro"), QStringLiteral("nano"), QStringLiteral("centi"), QStringLiteral("deci")};
        static const QStringList prefixable = {
            QStringLiteral("meter"), QStringLiteral("gram"), QStringLiteral("second"), QStringLiteral("byte"),
            QStringLiteral("watt"), QStringLiteral("hertz"), QStringLiteral("joule"), QStringLiteral("volt"),
            QStringLiteral("ampere"), QStringLiteral("liter"), QStringLiteral("newton"), QStringLiteral("pascal")};
        const QString lower = lastWord.toLower();
        for (const QString &prefix : prefixes) {
            QString rest;
            if (lower.startsWith(prefix))
                rest = lower.mid(prefix.size());              // "kilom" → offer kilometer
            else if (!prefix.startsWith(lower))
                continue;                                     // "kil" → offer all kilo…
            for (const QString &base : prefixable) {
                if (!base.startsWith(rest)) continue;
                const QString name = prefix + base;
                if (seen.contains(name)) continue;
                seen.insert(name);
                result << (name + '\t');
            }
        }

        QMutexLocker snapshotLock(&m_snapshotMutex);
        for (NameKind kind : {NameKind::Currency, NameKind::Unit, NameKind::Function}) {
            int added = 0;
            for (const NameEntry &entry : std::as_const(m_nameIndex)) {
                if (entry.kind != kind || !entry.name.startsWith(lastWord, Qt::CaseInsensitive)) continue;
                const QString key = entry.name.endsWith(QLatin1Char('(')) ? entry.name.chopped(1) : entry.name;
                if (seen.contains(key) || seen.contains(entry.name)) continue;
                seen.insert(entry.name);
                QString description = entry.description;
                if (kind == NameKind::Currency && description.isEmpty()) description = QStringLiteral("currency");
                result << (entry.name + '\t' + description);
                if (++added >= kMaxLibraryCompletions) break;
            }
        }
    }

    return result;
}

void QalcBridge::loadRatesFromCache()
{
    const QString filePath = QStandardPaths::writableLocation(QStandardPaths::CacheLocation)
                             + QStringLiteral("/rates.json");
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly))
        return;

    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    if (doc.isNull() || !doc.isObject())
        return;

    const QJsonObject root = doc.object();
    const QJsonObject fiatObj   = root.value(QStringLiteral("fiat")).toObject();
    const QJsonObject cryptoObj = root.value(QStringLiteral("crypto")).toObject();

    if (!fiatObj.isEmpty()) {
        applyFiatRates(fiatObj);
        m_fiatStatus = NetworkStatus::Success;
    }
    if (!cryptoObj.isEmpty()) {
        applyCryptoRates(cryptoObj);
        m_cryptoStatus = NetworkStatus::Success;
    }
    if (!fiatObj.isEmpty() || !cryptoObj.isEmpty()) {
        emit networkStatusChanged();
        emit ratesUpdated();
    }
}

void QalcBridge::saveRatesToCache(bool isCrypto, const QJsonObject &rates)
{
    const QString cachePath = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    QDir().mkpath(cachePath);
    const QString filePath = cachePath + QStringLiteral("/rates.json");

    QJsonObject root;
    {
        QFile file(filePath);
        if (file.open(QIODevice::ReadOnly)) {
            const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
            if (!doc.isNull() && doc.isObject())
                root = doc.object();
        }
    }

    root[QStringLiteral("timestamp")] = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    if (isCrypto)
        root[QStringLiteral("crypto")] = rates;
    else
        root[QStringLiteral("fiat")] = rates;

    QFile file(filePath);
    if (file.open(QIODevice::WriteOnly))
        file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
}
