// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d13_i3c_widget.h"

#include <QAbstractItemView>
#include <QBrush>
#include <QCheckBox>
#include <QCloseEvent>
#include <QColor>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFont>
#include <QFontMetrics>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTabWidget>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace octool { namespace gui {

namespace {

QString hexU8(std::uint8_t v) {
    return QString::number(static_cast<unsigned>(v), 16).toUpper().rightJustified(2, QLatin1Char('0'));
}

QString hexU16(std::uint16_t v) {
    return QString::number(static_cast<unsigned>(v), 16).toUpper().rightJustified(4, QLatin1Char('0'));
}

QString hexU32(std::uint32_t v) {
    return QString::number(static_cast<unsigned long>(v), 16).toUpper().rightJustified(8, QLatin1Char('0'));
}

QString formatBytesSpacedHex(const std::uint8_t *data, std::size_t len) {
    if (!data || len == 0u) return QString();
    QStringList parts;
    parts.reserve(static_cast<int>(len));
    for (std::size_t i = 0u; i < len; ++i) {
        parts.push_back(hexU8(data[i]));
    }
    return parts.join(QLatin1Char(' '));
}

bool parseHexU32Strict(const QString &input, std::uint32_t &out, std::uint32_t maxVal) {
    out = 0u;
    QString s = input.trimmed();
    if (s.isEmpty()) return false;
    if (s.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)) {
        s = s.mid(2);
    }
    if (s.isEmpty()) return false;
    std::uint64_t acc = 0u;
    for (int i = 0; i < s.size(); ++i) {
        const ushort uc = s.at(i).unicode();
        unsigned d = 16u;
        if (uc >= '0' && uc <= '9') d = static_cast<unsigned>(uc - '0');
        else if (uc >= 'a' && uc <= 'f') d = static_cast<unsigned>(uc - 'a' + 10);
        else if (uc >= 'A' && uc <= 'F') d = static_cast<unsigned>(uc - 'A' + 10);
        else return false;
        acc = (acc << 4u) | static_cast<std::uint64_t>(d);
        if (acc > static_cast<std::uint64_t>(maxVal)) return false;
    }
    out = static_cast<std::uint32_t>(acc);
    return true;
}

bool parseHexByteList(const QString &input,
                      std::vector<std::uint8_t> &out,
                      std::size_t maxBytes,
                      QString *errorOut = nullptr) {
    out.clear();
    if (errorOut) errorOut->clear();
    const QString trimmed = input.trimmed();
    if (trimmed.isEmpty()) return true;

    bool hasSeparator = false;
    for (int i = 0; i < trimmed.size(); ++i) {
        const QChar ch = trimmed.at(i);
        if (ch.isSpace() || ch == QLatin1Char(',') || ch == QLatin1Char(';') || ch == QLatin1Char(':')) {
            hasSeparator = true;
            break;
        }
    }

    if (!hasSeparator) {
        QString raw = trimmed;
        if (raw.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)) {
            raw = raw.mid(2);
        }
        if (raw.isEmpty()) {
            if (errorOut) *errorOut = QStringLiteral("Empty hex payload after 0x prefix");
            return false;
        }
        if (raw.size() <= 2) {
            std::uint32_t val = 0u;
            if (!parseHexU32Strict(raw, val, 0xFFu)) {
                if (errorOut) *errorOut = QStringLiteral("Invalid hex byte: ") + trimmed;
                return false;
            }
            if (maxBytes < 1u) {
                if (errorOut) *errorOut = QStringLiteral("Payload exceeds byte limit");
                return false;
            }
            out.push_back(static_cast<std::uint8_t>(val));
            return true;
        }
        if ((raw.size() % 2) != 0) {
            if (errorOut) *errorOut = QStringLiteral("Contiguous hex string must have even digit count");
            return false;
        }
        const std::size_t count = static_cast<std::size_t>(raw.size() / 2);
        if (count > maxBytes) {
            if (errorOut) *errorOut = QStringLiteral("Hex payload exceeds maximum length");
            return false;
        }
        out.reserve(count);
        for (int i = 0; i < raw.size(); i += 2) {
            std::uint32_t val = 0u;
            if (!parseHexU32Strict(raw.mid(i, 2), val, 0xFFu)) {
                if (errorOut) *errorOut = QStringLiteral("Invalid hex byte at offset ") + QString::number(i / 2);
                return false;
            }
            out.push_back(static_cast<std::uint8_t>(val));
        }
        return true;
    }

    QString token;
    auto flushToken = [&]() -> bool {
        if (token.isEmpty()) return true;
        std::uint32_t val = 0u;
        if (!parseHexU32Strict(token, val, 0xFFu)) {
            if (errorOut) *errorOut = QStringLiteral("Invalid hex byte token: ") + token;
            return false;
        }
        if (out.size() >= maxBytes) {
            if (errorOut) *errorOut = QStringLiteral("Payload exceeds maximum length");
            return false;
        }
        out.push_back(static_cast<std::uint8_t>(val));
        token.clear();
        return true;
    };

    for (int i = 0; i < trimmed.size(); ++i) {
        const QChar ch = trimmed.at(i);
        if (ch.isSpace() || ch == QLatin1Char(',') || ch == QLatin1Char(';') || ch == QLatin1Char(':')) {
            if (!flushToken()) return false;
        } else {
            token.append(ch);
        }
    }
    return flushToken();
}

QString formatPagePath(const std::vector<core::R8I3cWizardPageId> &pages) {
    QStringList parts;
    for (std::size_t i = 0u; i < pages.size(); ++i) {
        parts.push_back(QString::number(static_cast<int>(pages[i])));
    }
    return parts.join(QStringLiteral("->"));
}

QString launchTargetName(core::R8I3cLaunchTarget target) {
    switch (target) {
    case core::R8I3cLaunchTarget::None:
        return QStringLiteral("none");
    case core::R8I3cLaunchTarget::LaunchMaster:
        return QStringLiteral("true_i3c_master");
    case core::R8I3cLaunchTarget::LaunchSlave:
        return QStringLiteral("i3c_i2c_slave");
    }
    return QStringLiteral("none");
}

QString errnoLabel(int rc) {
    if (rc == 0) return QStringLiteral("OK");
    switch (-rc) {
    case ENODEV: return QStringLiteral("-ENODEV (device not connected)");
    case EIO: return QStringLiteral("-EIO (I/O error)");
    case EINVAL: return QStringLiteral("-EINVAL (invalid argument)");
    case ERANGE: return QStringLiteral("-ERANGE (out of range)");
    case ETIMEDOUT: return QStringLiteral("-ETIMEDOUT (ACK timeout)");
    case ECANCELED: return QStringLiteral("-ECANCELED (cancelled)");
    case EACCES: return QStringLiteral("-EACCES (permission denied)");
    case ENOTSUP: return QStringLiteral("-ENOTSUP (unsupported)");
#ifdef EPROTO
    case EPROTO: return QStringLiteral("-EPROTO (protocol/parity mismatch)");
#endif
    default:
        return QStringLiteral("err=") + QString::number(rc);
    }
}

std::uint32_t doubleToSafeU32(double v) {
    if (!std::isfinite(v)) return 0u;
    const double rounded = std::floor(v + 0.5);
    const double lo = -2147483648.0;
    const double hi = 4294967295.0;
    const double clamped = std::max(lo, std::min(hi, rounded));
    const std::int64_t asInt = static_cast<std::int64_t>(clamped);
    return static_cast<std::uint32_t>(asInt & static_cast<std::int64_t>(0xFFFFFFFFLL));
}

QString cellCoordA1(int row, int col) {
    const QChar colChar(static_cast<ushort>('A' + (col >= 0 && col < 26 ? col : 0)));
    return QString(colChar) + QString::number(row + 1) +
           QStringLiteral(" (R") + QString::number(row) +
           QStringLiteral("C") + QString::number(col) + QStringLiteral(")");
}

// RFC-4180 CSV parser (pure QtCore, Qt 5.12 safe)
std::vector<QStringList> parseCsvRows(const QString &csvText) {
    std::vector<QStringList> rows;
    QStringList currentRow;
    QString cell;
    bool inQuotes = false;
    bool sawAnyOnRow = false;

    for (int i = 0; i < csvText.size(); ++i) {
        const QChar ch = csvText.at(i);
        if (inQuotes) {
            if (ch == QLatin1Char('"')) {
                if (i + 1 < csvText.size() && csvText.at(i + 1) == QLatin1Char('"')) {
                    cell.append(QLatin1Char('"'));
                    ++i;
                } else {
                    inQuotes = false;
                }
            } else {
                cell.append(ch);
            }
            continue;
        }

        if (ch == QLatin1Char('"')) {
            inQuotes = true;
            sawAnyOnRow = true;
        } else if (ch == QLatin1Char(',')) {
            currentRow.push_back(cell);
            cell.clear();
            sawAnyOnRow = true;
        } else if (ch == QLatin1Char('\r')) {
            if (i + 1 < csvText.size() && csvText.at(i + 1) == QLatin1Char('\n')) {
                ++i;
            }
            currentRow.push_back(cell);
            cell.clear();
            if (sawAnyOnRow || currentRow.size() > 1 || !currentRow.at(0).isEmpty()) {
                rows.push_back(currentRow);
            }
            currentRow.clear();
            sawAnyOnRow = false;
        } else if (ch == QLatin1Char('\n')) {
            currentRow.push_back(cell);
            cell.clear();
            if (sawAnyOnRow || currentRow.size() > 1 || !currentRow.at(0).isEmpty()) {
                rows.push_back(currentRow);
            }
            currentRow.clear();
            sawAnyOnRow = false;
        } else {
            cell.append(ch);
            sawAnyOnRow = true;
        }
    }

    if (sawAnyOnRow || !cell.isEmpty() || !currentRow.isEmpty()) {
        currentRow.push_back(cell);
        rows.push_back(currentRow);
    }
    return rows;
}

// ============================================================================
// Pure C++11 Bounded Recursive-Descent Spreadsheet Formula Evaluator
// Supports:
//   - Hex literals (0x..), decimals, parentheses
//   - Unary (+, -, ~), binary (*, /, %, +, -, <<, >>, &, ^, |)
//   - Cell refs: A1..P16 (1-based row) and R<r>C<c> (0-based)
//   - Functions: SUM, AVG/AVERAGE, MIN, MAX, XOR, AND, OR, COUNT, ABS
//   - Ranges inside functions: A1:D1, R0C0:R1C3
// ============================================================================
class FormulaEvaluator {
public:
    using CellReaderFn = std::function<R9D13FormulaResult(int row, int col)>;

    FormulaEvaluator(const QString &expr, int rows, int cols, CellReaderFn reader)
        : expr_(expr),
          pos_(0),
          rows_(rows),
          cols_(cols),
          reader_(std::move(reader)),
          opsCount_(0) {}

    R9D13FormulaResult evaluate() {
        skipWs();
        if (pos_ < expr_.size() && expr_.at(pos_) == QLatin1Char('=')) {
            ++pos_;
        }
        skipWs();
        if (pos_ >= expr_.size()) {
            return makeErr(QStringLiteral("#SYNTAX!"));
        }
        R9D13FormulaResult res = parseBitOr(0);
        if (!res.ok) return res;
        skipWs();
        if (pos_ != expr_.size()) {
            return makeErr(QStringLiteral("#SYNTAX!"));
        }
        if (!std::isfinite(res.value)) {
            return makeErr(QStringLiteral("#ERR!"));
        }
        return res;
    }

private:
    enum {
        kMaxNestingDepth = 32,
        kMaxOperations = 512
    };

    static R9D13FormulaResult makeOk(double v) {
        R9D13FormulaResult r;
        r.ok = true;
        r.value = v;
        return r;
    }

    static R9D13FormulaResult makeErr(const QString &code) {
        R9D13FormulaResult r;
        r.ok = false;
        r.value = 0.0;
        r.errorCode = code;
        return r;
    }

    bool consumeOpBudget() {
        ++opsCount_;
        return opsCount_ <= kMaxOperations;
    }

    void skipWs() {
        while (pos_ < expr_.size() && expr_.at(pos_).isSpace()) {
            ++pos_;
        }
    }

    bool peekChar(char c) const {
        return pos_ < expr_.size() && expr_.at(pos_) == QLatin1Char(c);
    }

    bool matchTwo(char a, char b) {
        if (pos_ + 1 < expr_.size() &&
            expr_.at(pos_) == QLatin1Char(a) &&
            expr_.at(pos_ + 1) == QLatin1Char(b)) {
            pos_ += 2;
            return true;
        }
        return false;
    }

    R9D13FormulaResult parseBitOr(int depth) {
        if (depth > kMaxNestingDepth) return makeErr(QStringLiteral("#ERR!"));
        R9D13FormulaResult lhs = parseBitXor(depth + 1);
        if (!lhs.ok) return lhs;
        for (;;) {
            skipWs();
            if (!peekChar('|')) break;
            ++pos_;
            if (!consumeOpBudget()) return makeErr(QStringLiteral("#ERR!"));
            R9D13FormulaResult rhs = parseBitXor(depth + 1);
            if (!rhs.ok) return rhs;
            lhs.value = static_cast<double>(doubleToSafeU32(lhs.value) | doubleToSafeU32(rhs.value));
        }
        return lhs;
    }

    R9D13FormulaResult parseBitXor(int depth) {
        if (depth > kMaxNestingDepth) return makeErr(QStringLiteral("#ERR!"));
        R9D13FormulaResult lhs = parseBitAnd(depth + 1);
        if (!lhs.ok) return lhs;
        for (;;) {
            skipWs();
            if (!peekChar('^')) break;
            ++pos_;
            if (!consumeOpBudget()) return makeErr(QStringLiteral("#ERR!"));
            R9D13FormulaResult rhs = parseBitAnd(depth + 1);
            if (!rhs.ok) return rhs;
            lhs.value = static_cast<double>(doubleToSafeU32(lhs.value) ^ doubleToSafeU32(rhs.value));
        }
        return lhs;
    }

    R9D13FormulaResult parseBitAnd(int depth) {
        if (depth > kMaxNestingDepth) return makeErr(QStringLiteral("#ERR!"));
        R9D13FormulaResult lhs = parseShift(depth + 1);
        if (!lhs.ok) return lhs;
        for (;;) {
            skipWs();
            if (!peekChar('&')) break;
            ++pos_;
            if (!consumeOpBudget()) return makeErr(QStringLiteral("#ERR!"));
            R9D13FormulaResult rhs = parseShift(depth + 1);
            if (!rhs.ok) return rhs;
            lhs.value = static_cast<double>(doubleToSafeU32(lhs.value) & doubleToSafeU32(rhs.value));
        }
        return lhs;
    }

    R9D13FormulaResult parseShift(int depth) {
        if (depth > kMaxNestingDepth) return makeErr(QStringLiteral("#ERR!"));
        R9D13FormulaResult lhs = parseAddSub(depth + 1);
        if (!lhs.ok) return lhs;
        for (;;) {
            skipWs();
            const bool isShl = matchTwo('<', '<');
            const bool isShr = !isShl && matchTwo('>', '>');
            if (!isShl && !isShr) break;
            if (!consumeOpBudget()) return makeErr(QStringLiteral("#ERR!"));
            R9D13FormulaResult rhs = parseAddSub(depth + 1);
            if (!rhs.ok) return rhs;
            const std::int64_t shiftAmt = static_cast<std::int64_t>(std::floor(rhs.value + 0.5));
            const std::uint32_t u = doubleToSafeU32(lhs.value);
            if (shiftAmt < 0 || shiftAmt >= 32) {
                lhs.value = 0.0;
            } else if (isShl) {
                lhs.value = static_cast<double>(u << static_cast<unsigned>(shiftAmt));
            } else {
                lhs.value = static_cast<double>(u >> static_cast<unsigned>(shiftAmt));
            }
        }
        return lhs;
    }

    R9D13FormulaResult parseAddSub(int depth) {
        if (depth > kMaxNestingDepth) return makeErr(QStringLiteral("#ERR!"));
        R9D13FormulaResult lhs = parseMulDiv(depth + 1);
        if (!lhs.ok) return lhs;
        for (;;) {
            skipWs();
            if (peekChar('+')) {
                ++pos_;
                if (!consumeOpBudget()) return makeErr(QStringLiteral("#ERR!"));
                R9D13FormulaResult rhs = parseMulDiv(depth + 1);
                if (!rhs.ok) return rhs;
                lhs.value += rhs.value;
            } else if (peekChar('-')) {
                ++pos_;
                if (!consumeOpBudget()) return makeErr(QStringLiteral("#ERR!"));
                R9D13FormulaResult rhs = parseMulDiv(depth + 1);
                if (!rhs.ok) return rhs;
                lhs.value -= rhs.value;
            } else {
                break;
            }
        }
        return lhs;
    }

    R9D13FormulaResult parseMulDiv(int depth) {
        if (depth > kMaxNestingDepth) return makeErr(QStringLiteral("#ERR!"));
        R9D13FormulaResult lhs = parseUnary(depth + 1);
        if (!lhs.ok) return lhs;
        for (;;) {
            skipWs();
            if (peekChar('*')) {
                ++pos_;
                if (!consumeOpBudget()) return makeErr(QStringLiteral("#ERR!"));
                R9D13FormulaResult rhs = parseUnary(depth + 1);
                if (!rhs.ok) return rhs;
                lhs.value *= rhs.value;
            } else if (peekChar('/')) {
                ++pos_;
                if (!consumeOpBudget()) return makeErr(QStringLiteral("#ERR!"));
                R9D13FormulaResult rhs = parseUnary(depth + 1);
                if (!rhs.ok) return rhs;
                if (std::fabs(rhs.value) < 1e-12) return makeErr(QStringLiteral("#DIV/0!"));
                lhs.value /= rhs.value;
            } else if (peekChar('%')) {
                ++pos_;
                if (!consumeOpBudget()) return makeErr(QStringLiteral("#ERR!"));
                R9D13FormulaResult rhs = parseUnary(depth + 1);
                if (!rhs.ok) return rhs;
                const std::uint32_t d = doubleToSafeU32(rhs.value);
                if (d == 0u) return makeErr(QStringLiteral("#DIV/0!"));
                lhs.value = static_cast<double>(doubleToSafeU32(lhs.value) % d);
            } else {
                break;
            }
        }
        return lhs;
    }

    R9D13FormulaResult parseUnary(int depth) {
        if (depth > kMaxNestingDepth) return makeErr(QStringLiteral("#ERR!"));
        skipWs();
        if (peekChar('+')) {
            ++pos_;
            return parseUnary(depth + 1);
        }
        if (peekChar('-')) {
            ++pos_;
            R9D13FormulaResult v = parseUnary(depth + 1);
            if (!v.ok) return v;
            v.value = -v.value;
            return v;
        }
        if (peekChar('~')) {
            ++pos_;
            R9D13FormulaResult v = parseUnary(depth + 1);
            if (!v.ok) return v;
            v.value = static_cast<double>(~doubleToSafeU32(v.value));
            return v;
        }
        return parsePrimary(depth + 1);
    }

    bool parseCellRefToken(const QString &ident, int &rowOut, int &colOut) const {
        const QString u = ident.toUpper();
        if (u.size() >= 4 && u.at(0) == QLatin1Char('R')) {
            const int cPos = u.indexOf(QLatin1Char('C'), 1);
            if (cPos > 1 && cPos + 1 < u.size()) {
                bool okR = false;
                bool okC = false;
                const int r = u.mid(1, cPos - 1).toInt(&okR, 10);
                const int c = u.mid(cPos + 1).toInt(&okC, 10);
                if (okR && okC && r >= 0 && c >= 0) {
                    rowOut = r;
                    colOut = c;
                    return true;
                }
            }
        }
        if (u.size() >= 2 && u.at(0) >= QLatin1Char('A') && u.at(0) <= QLatin1Char('P')) {
            bool okRow = false;
            const int r1 = u.mid(1).toInt(&okRow, 10);
            if (okRow && r1 >= 1) {
                colOut = static_cast<int>(u.at(0).unicode() - 'A');
                rowOut = r1 - 1;
                return true;
            }
        }
        return false;
    }

    QString readIdent() {
        const int start = pos_;
        while (pos_ < expr_.size()) {
            const QChar ch = expr_.at(pos_);
            if (ch.isLetterOrNumber() || ch == QLatin1Char('_')) {
                ++pos_;
            } else {
                break;
            }
        }
        return expr_.mid(start, pos_ - start);
    }

    R9D13FormulaResult evaluateFunction(const QString &fnName, int depth) {
        const QString fn = fnName.toUpper();
        std::vector<double> values;

        skipWs();
        if (peekChar(')')) {
            return makeErr(QStringLiteral("#SYNTAX!"));
        }

        for (;;) {
            skipWs();
            // Check for cell range REF:REF first
            const int savedPos = pos_;
            bool handledRange = false;
            if (pos_ < expr_.size() && expr_.at(pos_).isLetter()) {
                const QString id1 = readIdent();
                int r1 = -1;
                int c1 = -1;
                skipWs();
                if (parseCellRefToken(id1, r1, c1) && peekChar(':')) {
                    ++pos_;
                    skipWs();
                    const QString id2 = readIdent();
                    int r2 = -1;
                    int c2 = -1;
                    if (!parseCellRefToken(id2, r2, c2)) {
                        return makeErr(QStringLiteral("#REF!"));
                    }
                    if (r1 < 0 || r1 >= rows_ || c1 < 0 || c1 >= cols_ ||
                        r2 < 0 || r2 >= rows_ || c2 < 0 || c2 >= cols_) {
                        return makeErr(QStringLiteral("#REF!"));
                    }
                    const int rLo = std::min(r1, r2);
                    const int rHi = std::max(r1, r2);
                    const int cLo = std::min(c1, c2);
                    const int cHi = std::max(c1, c2);
                    for (int r = rLo; r <= rHi; ++r) {
                        for (int c = cLo; c <= cHi; ++c) {
                            if (!consumeOpBudget()) return makeErr(QStringLiteral("#ERR!"));
                            const R9D13FormulaResult cellVal = reader_(r, c);
                            if (!cellVal.ok) return cellVal;
                            values.push_back(cellVal.value);
                        }
                    }
                    handledRange = true;
                }
            }
            if (!handledRange) {
                pos_ = savedPos;
                const R9D13FormulaResult arg = parseBitOr(depth + 1);
                if (!arg.ok) return arg;
                values.push_back(arg.value);
            }

            skipWs();
            if (peekChar(',')) {
                ++pos_;
                continue;
            }
            if (peekChar(')')) {
                ++pos_;
                break;
            }
            return makeErr(QStringLiteral("#SYNTAX!"));
        }

        if (values.empty()) return makeErr(QStringLiteral("#SYNTAX!"));

        if (fn == QStringLiteral("SUM")) {
            double s = 0.0;
            for (std::size_t i = 0u; i < values.size(); ++i) s += values[i];
            return makeOk(s);
        }
        if (fn == QStringLiteral("AVG") || fn == QStringLiteral("AVERAGE")) {
            double s = 0.0;
            for (std::size_t i = 0u; i < values.size(); ++i) s += values[i];
            return makeOk(s / static_cast<double>(values.size()));
        }
        if (fn == QStringLiteral("MIN")) {
            double m = values[0];
            for (std::size_t i = 1u; i < values.size(); ++i) {
                if (values[i] < m) m = values[i];
            }
            return makeOk(m);
        }
        if (fn == QStringLiteral("MAX")) {
            double m = values[0];
            for (std::size_t i = 1u; i < values.size(); ++i) {
                if (values[i] > m) m = values[i];
            }
            return makeOk(m);
        }
        if (fn == QStringLiteral("XOR")) {
            std::uint32_t acc = 0u;
            for (std::size_t i = 0u; i < values.size(); ++i) {
                acc ^= doubleToSafeU32(values[i]);
            }
            return makeOk(static_cast<double>(acc));
        }
        if (fn == QStringLiteral("AND")) {
            std::uint32_t acc = doubleToSafeU32(values[0]);
            for (std::size_t i = 1u; i < values.size(); ++i) {
                acc &= doubleToSafeU32(values[i]);
            }
            return makeOk(static_cast<double>(acc));
        }
        if (fn == QStringLiteral("OR")) {
            std::uint32_t acc = 0u;
            for (std::size_t i = 0u; i < values.size(); ++i) {
                acc |= doubleToSafeU32(values[i]);
            }
            return makeOk(static_cast<double>(acc));
        }
        if (fn == QStringLiteral("COUNT")) {
            return makeOk(static_cast<double>(values.size()));
        }
        if (fn == QStringLiteral("ABS")) {
            if (values.size() != 1u) return makeErr(QStringLiteral("#SYNTAX!"));
            return makeOk(std::fabs(values[0]));
        }
        return makeErr(QStringLiteral("#NAME?"));
    }

    R9D13FormulaResult parsePrimary(int depth) {
        if (depth > kMaxNestingDepth) return makeErr(QStringLiteral("#ERR!"));
        skipWs();
        if (pos_ >= expr_.size()) return makeErr(QStringLiteral("#SYNTAX!"));

        if (peekChar('(')) {
            ++pos_;
            R9D13FormulaResult inner = parseBitOr(depth + 1);
            if (!inner.ok) return inner;
            skipWs();
            if (!peekChar(')')) return makeErr(QStringLiteral("#SYNTAX!"));
            ++pos_;
            return inner;
        }

        // Hex literal 0x...
        if (pos_ + 2 <= expr_.size() &&
            expr_.at(pos_) == QLatin1Char('0') &&
            (expr_.at(pos_ + 1) == QLatin1Char('x') || expr_.at(pos_ + 1) == QLatin1Char('X'))) {
            pos_ += 2;
            const int start = pos_;
            while (pos_ < expr_.size()) {
                const ushort uc = expr_.at(pos_).unicode();
                if ((uc >= '0' && uc <= '9') ||
                    (uc >= 'a' && uc <= 'f') ||
                    (uc >= 'A' && uc <= 'F')) {
                    ++pos_;
                } else {
                    break;
                }
            }
            if (pos_ == start) return makeErr(QStringLiteral("#SYNTAX!"));
            std::uint32_t val = 0u;
            if (!parseHexU32Strict(expr_.mid(start, pos_ - start), val, 0xFFFFFFFFu)) {
                return makeErr(QStringLiteral("#ERR!"));
            }
            return makeOk(static_cast<double>(val));
        }

        // Decimal literal
        if (expr_.at(pos_).isDigit() || expr_.at(pos_) == QLatin1Char('.')) {
            const int start = pos_;
            bool sawDot = false;
            while (pos_ < expr_.size()) {
                const QChar ch = expr_.at(pos_);
                if (ch.isDigit()) {
                    ++pos_;
                } else if (ch == QLatin1Char('.') && !sawDot) {
                    sawDot = true;
                    ++pos_;
                } else {
                    break;
                }
            }
            bool ok = false;
            const double val = expr_.mid(start, pos_ - start).toDouble(&ok);
            if (!ok || !std::isfinite(val)) return makeErr(QStringLiteral("#SYNTAX!"));
            return makeOk(val);
        }

        // Identifier: function call or cell reference
        if (expr_.at(pos_).isLetter()) {
            const QString ident = readIdent();
            skipWs();
            if (peekChar('(')) {
                ++pos_;
                return evaluateFunction(ident, depth + 1);
            }
            int row = -1;
            int col = -1;
            if (parseCellRefToken(ident, row, col)) {
                if (row < 0 || row >= rows_ || col < 0 || col >= cols_) {
                    return makeErr(QStringLiteral("#REF!"));
                }
                return reader_(row, col);
            }
            return makeErr(QStringLiteral("#NAME?"));
        }

        return makeErr(QStringLiteral("#SYNTAX!"));
    }

    QString expr_;
    int pos_;
    int rows_;
    int cols_;
    CellReaderFn reader_;
    int opsCount_;
};

std::uint32_t mapUiModeToStartTxMode(int uiModeIdx) {
    switch (uiModeIdx) {
    case 0: return 0u;   // I3C_CCC_NONE -> Private
    case 1: return 1u;   // I3C_CCC_Reset
    case 2: return 2u;   // I3C_CCC_SetAASA
    case 3: return 3u;   // I3C_CCC_Broadcast
    case 4: return 3u;   // I3C_CCC_Direct
    case 5: return 5u;   // I3C_Reset_&_Init
    case 6: return 6u;   // I3C_CCC_ENTDAA
    case 7: return 7u;   // I3C_CCC_Direct_Just_Addr
    case 8: return 8u;   // I3C_CCC_HDR_DDR
    case 9: return 9u;   // I3C_CCC_DefiningByte_Broadcast
    case 10: return 9u;  // I3C_CCC_DefiningByte_Direct
    case 11: return 10u; // I3C_Reset_num_static_slaves
    case 12: return 11u; // I3C_Broadcast_Header -> SDR
    case 13: return 11u; // I3C Byte
    case 14: return 11u; // I3C Word
    case 15: return 11u; // I3C Block
    case 16: return 0u;  // I2C Byte
    case 17: return 0u;  // I2C Word
    case 18: return 0u;  // I2C Block
    default: return 0u;
    }
}

// D13-G-09: Shared pure wire-frame builder used by BOTH previewMasterTxFrame()
// and executeMasterTx() so hex previews match live bus frames across all 20 UI modes.
core::R8I3cHostFrameFields buildMasterTxFrameForUiMode(int uiMode,
                                                       bool isI2c,
                                                       std::uint8_t addr7,
                                                       std::uint8_t cmdByte,
                                                       std::uint8_t wrLen,
                                                       std::uint8_t rdLen,
                                                       const std::vector<std::uint8_t> &payload) {
    core::R8I3cHostFrameFields f;
    const std::uint8_t addr8 = static_cast<std::uint8_t>(addr7 << 1u);
    const std::uint8_t clampedWr = static_cast<std::uint8_t>(std::min<std::uint8_t>(wrLen, 32u));

    if (uiMode == 1) {
        f.opcode = static_cast<std::uint8_t>(core::R8I3cMasterController::kOpRstdaa);
        return f;
    }
    if (uiMode == 2) {
        f.opcode = static_cast<std::uint8_t>(core::R8I3cMasterController::kOpSetAasa);
        f.addrOrOffset = addr8;
        return f;
    }
    if (uiMode == 5) {
        f.opcode = static_cast<std::uint8_t>(core::R8I3cMasterController::kOpStaticScan);
        return f;
    }
    if (uiMode == 6) {
        f.opcode = static_cast<std::uint8_t>(core::R8I3cMasterController::kOpEntdaa);
        return f;
    }
    if (uiMode == 7) {
        f.opcode = (rdLen >= 1u)
                       ? static_cast<std::uint8_t>(core::R8I3cMasterController::kOpDirectCccRead)
                       : static_cast<std::uint8_t>(core::R8I3cMasterController::kOpDirectCccWrite);
        f.addrOrOffset = addr8;
        f.rdLen = rdLen;
        f.ccc = payload.empty() ? cmdByte : payload[0];
        return f;
    }
    if (uiMode == 8) {
        // Matches hdrDdrRead() / hdrDdrWrite() + startTransaction(8):
        f.addrOrOffset = addr8;
        if (rdLen > 0u) {
            const std::size_t wordCount =
                std::min<std::size_t>(16u, std::max<std::size_t>(1u, static_cast<std::size_t>(rdLen >> 1u)));
            f.opcode = static_cast<std::uint8_t>(core::R8I3cMasterController::kOpHdrDdrRead);
            f.wrLen = 1u;
            f.rdLen = static_cast<std::uint8_t>(wordCount * 2u);
            f.ccc = static_cast<std::uint8_t>(cmdByte | 0x80u);
            f.payload.push_back(f.ccc);
        } else {
            const std::size_t wordCount =
                std::min<std::size_t>(15u, (payload.size() + 1u) / 2u);
            f.opcode = static_cast<std::uint8_t>(core::R8I3cMasterController::kOpHdrDdrWrite);
            f.wrLen = static_cast<std::uint8_t>(wordCount * 2u + 1u);
            f.rdLen = 0u;
            f.ccc = cmdByte;
            f.payload.reserve(f.wrLen);
            f.payload.push_back(cmdByte);
            for (std::size_t i = 0u; i < wordCount; ++i) {
                const std::uint8_t hi = (i * 2u < payload.size()) ? payload[i * 2u] : 0u;
                const std::uint8_t lo = (i * 2u + 1u < payload.size()) ? payload[i * 2u + 1u] : 0u;
                f.payload.push_back(hi);
                f.payload.push_back(lo);
            }
        }
        return f;
    }
    if (uiMode == 11) {
        f.opcode = static_cast<std::uint8_t>(core::R8I3cMasterController::kOpResetStaticCount);
        f.addrOrOffset = addr8;
        return f;
    }
    if (uiMode >= 13 && uiMode <= 18) {
        // Matches i3cSmb* / i2cSmb* (D13-G-03 SMBus block byte-count prefix):
        const bool i3cSmb = (uiMode <= 15);
        const int widthKind = (uiMode - 13) % 3; // 0=Byte, 1=Word, 2=Block
        f.addrOrOffset = addr8;
        if (rdLen > 0u) {
            f.opcode = i3cSmb ? static_cast<std::uint8_t>(core::R8I3cMasterController::kOpI3cSdrRead)
                              : static_cast<std::uint8_t>(core::R8I3cMasterController::kOpI2cRead);
            f.wrLen = 1u;
            f.payload.push_back(cmdByte);
            if (widthKind == 0) f.rdLen = 1u;
            else if (widthKind == 1) f.rdLen = 2u;
            else f.rdLen = static_cast<std::uint8_t>(std::min<std::size_t>(rdLen, 31u) + 1u);
        } else {
            f.opcode = i3cSmb ? static_cast<std::uint8_t>(core::R8I3cMasterController::kOpI3cSdrWrite)
                              : static_cast<std::uint8_t>(core::R8I3cMasterController::kOpI2cWrite);
            f.rdLen = 0u;
            if (widthKind == 0) {
                f.wrLen = 2u;
                f.payload.push_back(cmdByte);
                f.payload.push_back(payload.empty() ? 0u : payload[0]);
            } else if (widthKind == 1) {
                f.wrLen = 3u;
                f.payload.push_back(cmdByte);
                f.payload.push_back(payload.size() >= 1u ? payload[0] : 0u);
                f.payload.push_back(payload.size() >= 2u ? payload[1] : 0u);
            } else {
                const std::size_t dataLen = std::min<std::size_t>(payload.size(), 30u);
                f.wrLen = static_cast<std::uint8_t>(dataLen + 2u);
                f.payload.reserve(f.wrLen);
                f.payload.push_back(cmdByte);
                f.payload.push_back(static_cast<std::uint8_t>(dataLen));
                f.payload.insert(f.payload.end(), payload.begin(),
                                 payload.begin() + static_cast<std::ptrdiff_t>(dataLen));
            }
        }
        return f;
    }
    if (uiMode == 19) {
        // D13-G-05: Role Handover first sends GETACCMST (Direct CCC 0x91, rdLen=1) before 0x23.
        f.opcode = static_cast<std::uint8_t>(core::R8I3cMasterController::kOpDirectCccRead);
        f.addrOrOffset = addr8;
        f.ccc = 0x91u;
        f.wrLen = 0u;
        f.rdLen = 1u;
        return f;
    }

    const std::uint32_t startTxMode = mapUiModeToStartTxMode(uiMode);
    f.addrOrOffset = addr8;
    f.rdLen = rdLen;

    if (startTxMode == 9u) {
        f.opcode = (rdLen >= 1u)
                       ? static_cast<std::uint8_t>(core::R8I3cMasterController::kOpDefByteRead)
                       : static_cast<std::uint8_t>(core::R8I3cMasterController::kOpDefByteWrite);
        f.hasDefByte = 1u;
        f.ccc = payload.size() >= 1u ? payload[0] : cmdByte;
        f.defByte = payload.size() >= 2u ? payload[1] : 0u;
        f.wrLen = (clampedWr >= 2u) ? static_cast<std::uint8_t>(clampedWr - 2u) : 0u;
        if (clampedWr > 2u && payload.size() > 2u) {
            const std::size_t extra = std::min<std::size_t>(
                static_cast<std::size_t>(clampedWr - 2u), payload.size() - 2u);
            f.payload.assign(payload.begin() + 2,
                             payload.begin() + 2 + static_cast<std::ptrdiff_t>(extra));
        }
        return f;
    }
    if (startTxMode == 3u) {
        f.ccc = payload.empty() ? cmdByte : payload[0];
        if (!payload.empty() && clampedWr >= 1u) {
            f.wrLen = static_cast<std::uint8_t>(clampedWr - 1u);
            if (clampedWr > 1u && payload.size() > 1u) {
                const std::size_t extra = std::min<std::size_t>(
                    static_cast<std::size_t>(clampedWr - 1u), payload.size() - 1u);
                f.payload.assign(payload.begin() + 1,
                                 payload.begin() + 1 + static_cast<std::ptrdiff_t>(extra));
            }
        } else {
            f.wrLen = 0u;
        }
        if (rdLen != 0u) {
            f.opcode = static_cast<std::uint8_t>(core::R8I3cMasterController::kOpDirectCccRead);
        } else if (addr7 == 0x7Eu) {
            f.opcode = static_cast<std::uint8_t>(core::R8I3cMasterController::kOpBroadcastCccWrite);
        } else {
            f.opcode = static_cast<std::uint8_t>(core::R8I3cMasterController::kOpDirectCccWrite);
        }
        return f;
    }

    f.wrLen = clampedWr;
    const std::size_t copyLen = std::min<std::size_t>(clampedWr, payload.size());
    if (copyLen > 0u) {
        f.payload.assign(payload.begin(), payload.begin() + static_cast<std::ptrdiff_t>(copyLen));
    }
    if (startTxMode == 11u) {
        if (isI2c) {
            f.opcode = (rdLen >= 1u)
                           ? static_cast<std::uint8_t>(core::R8I3cMasterController::kOpI2cRepStartRead)
                           : static_cast<std::uint8_t>(core::R8I3cMasterController::kOpI2cRepStartWrite);
        } else {
            f.opcode = (rdLen >= 1u)
                           ? static_cast<std::uint8_t>(core::R8I3cMasterController::kOpI3cSdrRead)
                           : static_cast<std::uint8_t>(core::R8I3cMasterController::kOpI3cSdrWrite);
        }
    } else {
        if (isI2c) {
            f.opcode = (rdLen >= 1u)
                           ? static_cast<std::uint8_t>(core::R8I3cMasterController::kOpI2cRead)
                           : static_cast<std::uint8_t>(core::R8I3cMasterController::kOpI2cWrite);
        } else {
            f.opcode = (rdLen >= 1u)
                           ? static_cast<std::uint8_t>(core::R8I3cMasterController::kOpI3cPrivateRead)
                           : static_cast<std::uint8_t>(core::R8I3cMasterController::kOpI3cPrivateWrite);
        }
    }
    return f;
}

core::R8I3cFrame64 buildSampleEntdaaFrame() {
    core::R8I3cFrame64 f;
    f.fill(0u);
    f[0] = static_cast<std::uint8_t>('a');
    f[1] = static_cast<std::uint8_t>('r');
    f[2] = static_cast<std::uint8_t>('b');
    f[4] = core::R8I3cMasterController::kOpAsyncEntdaaDesc;
    f[11] = 1u;    // MaxDataSpeedLimit
    f[12] = 1u;    // IBIReqCapable
    f[13] = 1u;    // IBIPayload
    f[14] = 0u;    // OfflineCapable
    f[15] = 0u;    // VirtualTargetSupport
    f[16] = 1u;    // AdvancedCapabilities
    f[17] = 0u;    // DeviceRole
    f[19] = 0x13u; // DCR_System_Controller
    f[23] = 0x04u; // MIPIMID low
    f[24] = 0x01u; // MIPIMID high (0x0104)
    f[25] = 0x00u; // IDTSEL
    f[26] = 0x34u; // PartID low
    f[27] = 0x12u; // PartID high (0x1234)
    f[28] = 0x02u; // MIPIID
    return f;
}

} // namespace

// ============================================================================
// Construction / Destruction (ZERO Hardware / Timer / File I/O in ctor!)
// ============================================================================

R9D13I3cSuitePanel::R9D13I3cSuitePanel(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      suppressDialogs_(ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")),
      defaultConfirmWhenSuppressed_(true),
      protocolMode_(core::R84S10Mode::SafeHardwareWrite),
      maxAckWaitUs_(core::R8I3cMasterController::kDefaultMaxAckWaitUs),
      ackPollDelayUs_(core::R8I3cMasterController::kDefaultAckPollDelayUs),
      activeKit_(core::R8I3cSelectionKit::makeMainWindowDefaults()),
      wizardSession_(new core::R8I3cWizardSession(core::R8I3cWizardKind::Full, activeKit_)),
      masterWrGrid_(64u, core::R8I3cGridViewMode::Byte, "Wr Payload"),
      masterRdGrid_(64u, core::R8I3cGridViewMode::Byte, "Rd Payload"),
      slaveTxGrid_(256u, core::R8I3cGridViewMode::Byte, "TX Buffer"),
      slaveRxGrid_(256u, core::R8I3cGridViewMode::Byte, "RX Buffer"),
      currentGridBuffer_(GridMasterWr),
      updatingGridUi_(false),
      updatingWizardUi_(false),
      lastError_(0) {
    setObjectName(QStringLiteral("r9D13I3cSuitePanel"));
    setWindowTitle(QStringLiteral("I3C Master/Slave Suite (D13)"));

    // Mirror activeKit defaults into initial bus characteristics readout (pure memory).
    lastMasterBusChar_.maxWrLen = activeKit_.maxWrLen;
    lastMasterBusChar_.maxRdLen = activeKit_.maxRdLen;
    lastMasterBusChar_.staticAddrStart = activeKit_.staticAddrStart7();
    lastMasterBusChar_.staticAddrEnd = activeKit_.staticAddrEnd7();
    lastMasterBusChar_.hjPolicy = activeKit_.hotJoinPolicy();
    lastMasterBusChar_.reqMasterPolicy = activeKit_.reqMasterPolicy();
    lastMasterBusChar_.ibiPolicy = activeKit_.ibiPolicy();
    lastMasterBusChar_.bcr = activeKit_.masterBcr;
    lastMasterBusChar_.dcr = activeKit_.masterDcrIndex;

    // 500 ms monitor timer (matches true_i3c_master::monitor) -- STOPPED by default!
    monitorTimer_ = new QTimer(this);
    monitorTimer_->setInterval(static_cast<int>(core::R8I3cMasterController::kMonitorIntervalMs));
    connect(monitorTimer_, &QTimer::timeout, this, &R9D13I3cSuitePanel::onMonitorTimeout);

    buildUi();
    syncUiFromWizard();
    updateMasterBusReadout();
    populateSlaveStatusTable(lastSlaveStatus_);
    syncGridTableFromCore();
    populateErrorReferenceTable();
    updateConnectionLabels();

    setBanner(QStringLiteral("I3C Suite ready (offline/standby; ZERO bus I/O executed; live writes require confirmation)."),
              false);
}

R9D13I3cSuitePanel::~R9D13I3cSuitePanel() {
    if (monitorTimer_) {
        monitorTimer_->stop();
    }
    teardownLiveControllers();
}

void R9D13I3cSuitePanel::closeEvent(QCloseEvent *event) {
    if (monitorTimer_) {
        monitorTimer_->stop();
    }
    if (monitorEnableCheck_) {
        monitorEnableCheck_->setChecked(false);
    }
    disconnectUart();
    QWidget::closeEvent(event);
}

// ============================================================================
// Configuration & Context Injection
// ============================================================================

void R9D13I3cSuitePanel::setConfirmHook(R9ConfirmHook hook) {
    confirmHook_ = std::move(hook);
}

void R9D13I3cSuitePanel::setSuppressDialogs(bool suppress) {
    suppressDialogs_ = suppress;
}

void R9D13I3cSuitePanel::setDefaultConfirmWhenSuppressed(bool allow) {
    defaultConfirmWhenSuppressed_ = allow;
}

void R9D13I3cSuitePanel::setI3cUartTransport(std::shared_ptr<core::R8I3cUartTransport> uart) {
    teardownLiveControllers();
    ctx_.transports.i3cUart = std::move(uart);
    updateConnectionLabels();
}

void R9D13I3cSuitePanel::setI2cDevTransport(std::shared_ptr<core::R8SmbusI2cTransport> i2cDev) {
    ctx_.transports.i2cDev = std::move(i2cDev);
    updateConnectionLabels();
}

void R9D13I3cSuitePanel::setProtocolMode(core::R84S10Mode mode) {
    protocolMode_ = mode;
    if (policyModeCombo_) {
        const int targetIdx = (mode == core::R84S10Mode::FaithfulElfReplay) ? 1 : 0;
        if (policyModeCombo_->currentIndex() != targetIdx) {
            policyModeCombo_->setCurrentIndex(targetIdx);
        }
    }
    recreateControllersKeepingSession();
}

void R9D13I3cSuitePanel::setAckWaitBudget(std::uint64_t maxWaitUs, std::uint32_t pollDelayUs) {
    maxAckWaitUs_ = maxWaitUs;
    ackPollDelayUs_ = pollDelayUs == 0u ? 1u : pollDelayUs;
    if (masterCtrl_) masterCtrl_->setAckWaitBudget(maxAckWaitUs_, ackPollDelayUs_);
    if (slaveCtrl_) slaveCtrl_->setAckWaitBudget(maxAckWaitUs_, ackPollDelayUs_);
}

bool R9D13I3cSuitePanel::isUartConnected() const {
    return uartSession_ && uartSession_->isConnected();
}

bool R9D13I3cSuitePanel::isMonitorPollingActive() const {
    return monitorTimer_ && monitorTimer_->isActive();
}

QString R9D13I3cSuitePanel::statusText() const {
    return statusBanner_ ? statusBanner_->text() : QString();
}

QString R9D13I3cSuitePanel::busLogText() const {
    return busLogEdit_ ? busLogEdit_->toPlainText() : QString();
}

const core::R8I3cRegisterGrid &R9D13I3cSuitePanel::registerGrid(int bufferIndex) const {
    switch (bufferIndex) {
    case GridMasterRd: return masterRdGrid_;
    case GridSlaveTx: return slaveTxGrid_;
    case GridSlaveRx: return slaveRxGrid_;
    case GridMasterWr:
    default:
        return masterWrGrid_;
    }
}

QString R9D13I3cSuitePanel::cellFormula(int bufferIndex, int row, int col) const {
    if (bufferIndex < 0 || bufferIndex >= 4) return QString();
    const auto &fmap = cellFormulas_[static_cast<std::size_t>(bufferIndex)];
    const auto it = fmap.find(std::make_pair(row, col));
    return (it != fmap.end()) ? it->second : QString();
}

// ============================================================================
// UI Construction
// ============================================================================

void R9D13I3cSuitePanel::buildUi() {
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(8, 8, 8, 8);
    root->setSpacing(6);

    statusBanner_ = r9MakeStatusBanner(this, QStringLiteral("r9D13StatusBanner"));
    root->addWidget(statusBanner_);

    root->addWidget(buildToolbar());

    suiteTabs_ = new QTabWidget(this);
    suiteTabs_->setObjectName(QStringLiteral("r9D13SuiteTabs"));
    suiteTabs_->addTab(buildWizardTab(), QStringLiteral("Wizard (wizard)"));
    suiteTabs_->addTab(buildMasterTab(), QStringLiteral("Master (init/tx/ccc)"));
    suiteTabs_->addTab(buildSlaveTab(), QStringLiteral("Slave (status/tx/rx)"));
    suiteTabs_->addTab(buildGridTab(), QStringLiteral("Spreadsheet (grid)"));
    suiteTabs_->addTab(buildDecoderTab(), QStringLiteral("Decoder (error/entdaa)"));
    root->addWidget(suiteTabs_, 3);

    auto *logGroup = new QGroupBox(QStringLiteral("I3C Bus Activity & Event Console"), this);
    logGroup->setObjectName(QStringLiteral("r9D13LogGroup"));
    auto *logLayout = new QVBoxLayout(logGroup);
    logLayout->setContentsMargins(6, 6, 6, 6);
    auto *logTop = new QHBoxLayout();
    auto *clearLogBtn = new QPushButton(QStringLiteral("Clear Log"), logGroup);
    clearLogBtn->setObjectName(QStringLiteral("r9D13ClearLogBtn"));
    connect(clearLogBtn, &QPushButton::clicked, this, [this]() {
        if (busLogEdit_) busLogEdit_->clear();
    });
    logTop->addStretch(1);
    logTop->addWidget(clearLogBtn);
    logLayout->addLayout(logTop);

    busLogEdit_ = new QPlainTextEdit(logGroup);
    busLogEdit_->setObjectName(QStringLiteral("r9D13BusLogEdit"));
    busLogEdit_->setReadOnly(true);
    busLogEdit_->setMaximumBlockCount(1000);
    busLogEdit_->setMinimumHeight(96);
    logLayout->addWidget(busLogEdit_);
    root->addWidget(logGroup, 1);
}

QWidget *R9D13I3cSuitePanel::buildToolbar() {
    auto *box = new QGroupBox(QStringLiteral("STM32 VCP UART / Linux I2C-Dev Transport & Mode"), this);
    box->setObjectName(QStringLiteral("r9D13TransportGroup"));
    auto *v = new QVBoxLayout(box);
    v->setContentsMargins(6, 6, 6, 6);
    v->setSpacing(4);

    auto *row1 = new QHBoxLayout();
    uartDeviceCombo_ = new QComboBox(box);
    uartDeviceCombo_->setObjectName(QStringLiteral("r9D13UartDeviceCombo"));
    uartDeviceCombo_->setMinimumWidth(160);

    uartVidEdit_ = new QLineEdit(QString::fromLatin1(core::R8I3cUartTransport::kStm32VendorId), box);
    uartVidEdit_->setObjectName(QStringLiteral("r9D13UartVidEdit"));
    uartVidEdit_->setMaximumWidth(64);
    uartPidEdit_ = new QLineEdit(QString::fromLatin1(core::R8I3cUartTransport::kStm32ProductId), box);
    uartPidEdit_->setObjectName(QStringLiteral("r9D13UartPidEdit"));
    uartPidEdit_->setMaximumWidth(64);

    uartBaudSpin_ = new QSpinBox(box);
    uartBaudSpin_->setObjectName(QStringLiteral("r9D13UartBaudSpin"));
    uartBaudSpin_->setRange(9600, 4000000);
    uartBaudSpin_->setValue(static_cast<int>(core::R8I3cUartTransport::kBaudRate));

    uartTimeoutSpin_ = new QSpinBox(box);
    uartTimeoutSpin_->setObjectName(QStringLiteral("r9D13UartTimeoutSpin"));
    uartTimeoutSpin_->setRange(50, 10000);
    uartTimeoutSpin_->setValue(static_cast<int>(core::R8I3cUartTransport::kDefaultTimeoutMs));
    uartTimeoutSpin_->setSuffix(QStringLiteral(" ms"));

    scanUartBtn_ = new QPushButton(QStringLiteral("Scan UART"), box);
    scanUartBtn_->setObjectName(QStringLiteral("r9D13ScanUartBtn"));
    connectUartBtn_ = new QPushButton(QStringLiteral("Connect"), box);
    connectUartBtn_->setObjectName(QStringLiteral("r9D13ConnectUartBtn"));
    disconnectUartBtn_ = new QPushButton(QStringLiteral("Disconnect"), box);
    disconnectUartBtn_->setObjectName(QStringLiteral("r9D13DisconnectUartBtn"));

    row1->addWidget(new QLabel(QStringLiteral("Port:"), box));
    row1->addWidget(uartDeviceCombo_);
    row1->addWidget(new QLabel(QStringLiteral("VID:"), box));
    row1->addWidget(uartVidEdit_);
    row1->addWidget(new QLabel(QStringLiteral("PID:"), box));
    row1->addWidget(uartPidEdit_);
    row1->addWidget(new QLabel(QStringLiteral("Baud:"), box));
    row1->addWidget(uartBaudSpin_);
    row1->addWidget(uartTimeoutSpin_);
    row1->addWidget(scanUartBtn_);
    row1->addWidget(connectUartBtn_);
    row1->addWidget(disconnectUartBtn_);
    row1->addStretch(1);
    v->addLayout(row1);

    auto *row2 = new QHBoxLayout();
    connStateLabel_ = new QLabel(box);
    connStateLabel_->setObjectName(QStringLiteral("r9D13ConnStateLabel"));

    policyModeCombo_ = new QComboBox(box);
    policyModeCombo_->setObjectName(QStringLiteral("r9D13PolicyModeCombo"));
    policyModeCombo_->addItem(QStringLiteral("SafeHardwareWrite (S10-B1..B10 Fixed)"));
    policyModeCombo_->addItem(QStringLiteral("FaithfulElfReplay (Parity Witness)"));

    monitorEnableCheck_ = new QCheckBox(QStringLiteral("500 ms Monitor"), box);
    monitorEnableCheck_->setObjectName(QStringLiteral("r9D13MonitorCheck"));
    monitorEnableCheck_->setChecked(false);

    monitorStepBtn_ = new QPushButton(QStringLiteral("Poll Step"), box);
    monitorStepBtn_->setObjectName(QStringLiteral("r9D13MonitorStepBtn"));

    loadCaptureBtn_ = new QPushButton(QStringLiteral("Load Capture JSON"), box);
    loadCaptureBtn_->setObjectName(QStringLiteral("r9D13LoadCaptureBtn"));

    exportSnapshotBtn_ = new QPushButton(QStringLiteral("Export Snapshot JSON"), box);
    exportSnapshotBtn_->setObjectName(QStringLiteral("r9D13ExportSnapshotBtn"));

    row2->addWidget(connStateLabel_, 1);
    row2->addWidget(new QLabel(QStringLiteral("Policy:"), box));
    row2->addWidget(policyModeCombo_);
    row2->addWidget(monitorEnableCheck_);
    row2->addWidget(monitorStepBtn_);
    row2->addWidget(loadCaptureBtn_);
    row2->addWidget(exportSnapshotBtn_);
    v->addLayout(row2);

    connect(scanUartBtn_, &QPushButton::clicked, this, [this]() { (void)scanUartDevices(); });
    connect(connectUartBtn_, &QPushButton::clicked, this, [this]() { (void)connectUart(); });
    connect(disconnectUartBtn_, &QPushButton::clicked, this, [this]() { disconnectUart(); });
    connect(policyModeCombo_,
            static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D13I3cSuitePanel::onProtocolModeChanged);
    connect(monitorEnableCheck_, &QCheckBox::toggled, this, [this](bool checked) {
        setMonitorPollingEnabled(checked);
    });
    connect(monitorStepBtn_, &QPushButton::clicked, this, [this]() { stepMonitorOnce(); });
    connect(loadCaptureBtn_, &QPushButton::clicked, this, [this]() { (void)loadOfflineCaptureFile(); });
    connect(exportSnapshotBtn_, &QPushButton::clicked, this, [this]() {
        QString err;
        const bool ok = r9SaveTextFileOrPrompt(
            this,
            QStringLiteral("Export I3C Suite Snapshot JSON"),
            QStringLiteral("JSON Files (*.json)"),
            exportSuiteSnapshotJson(),
            QString(),
            suppressDialogs_,
            &err);
        if (ok) {
            setBanner(QStringLiteral("Exported I3C Suite snapshot JSON."), false);
        } else if (!err.isEmpty()) {
            setBanner(QStringLiteral("Snapshot export failed: ") + err, true);
        }
    });

    return box;
}

QWidget *R9D13I3cSuitePanel::buildWizardTab() {
    auto *tab = new QWidget(this);
    tab->setObjectName(QStringLiteral("r9D13WizardTab"));
    auto *root = new QVBoxLayout(tab);
    root->setSpacing(6);

    auto *topRow = new QHBoxLayout();
    wizKindCombo_ = new QComboBox(tab);
    wizKindCombo_->setObjectName(QStringLiteral("r9D13WizKindCombo"));
    wizKindCombo_->addItem(QStringLiteral("Full Wizard (Start Page 0)"));
    wizKindCombo_->addItem(QStringLiteral("Master-Only Wizard (1->2->5)"));
    wizKindCombo_->addItem(QStringLiteral("Slave-Only Wizard (3->4->5)"));

    wizPagePathLabel_ = new QLabel(QStringLiteral("Path: 0"), tab);
    wizPagePathLabel_->setObjectName(QStringLiteral("r9D13WizPagePathLabel"));
    wizLaunchTargetLabel_ = new QLabel(QStringLiteral("Launch Target: none"), tab);
    wizLaunchTargetLabel_->setObjectName(QStringLiteral("r9D13WizLaunchTargetLabel"));

    topRow->addWidget(new QLabel(QStringLiteral("Wizard Kind:"), tab));
    topRow->addWidget(wizKindCombo_);
    topRow->addWidget(wizPagePathLabel_);
    topRow->addWidget(wizLaunchTargetLabel_);
    topRow->addStretch(1);
    root->addLayout(topRow);

    wizStack_ = new QStackedWidget(tab);
    wizStack_->setObjectName(QStringLiteral("r9D13WizStack"));

    // Page 0: Slave or Master
    auto *p0 = new QWidget(wizStack_);
    p0->setObjectName(QStringLiteral("r9D13WizPage0"));
    auto *p0Layout = new QVBoxLayout(p0);
    p0Layout->addWidget(new QLabel(QStringLiteral("Page 0: Start as Master or Slave (kit[1] is_master)"), p0));
    wizMasterRadio_ = new QRadioButton(QStringLiteral("Master Controller (nextId = 1, kit[1] = 1)"), p0);
    wizMasterRadio_->setObjectName(QStringLiteral("r9D13WizMasterRadio"));
    wizSlaveRadio_ = new QRadioButton(QStringLiteral("Slave Device (nextId = 3, kit[1] = 0)"), p0);
    wizSlaveRadio_->setObjectName(QStringLiteral("r9D13WizSlaveRadio"));
    wizMasterRadio_->setChecked(true);
    p0Layout->addWidget(wizMasterRadio_);
    p0Layout->addWidget(wizSlaveRadio_);
    p0Layout->addStretch(1);
    wizStack_->addWidget(p0);

    // Page 1: Master Config (scrollable)
    auto *p1Scroll = new QScrollArea(wizStack_);
    p1Scroll->setWidgetResizable(true);
    auto *p1 = new QWidget(p1Scroll);
    p1->setObjectName(QStringLiteral("r9D13WizPage1"));
    auto *p1Grid = new QGridLayout(p1);

    wizStaticStartEdit_ = new QLineEdit(QStringLiteral("10"), p1);
    wizStaticStartEdit_->setObjectName(QStringLiteral("r9D13WizStaticStartEdit"));
    wizStaticEndEdit_ = new QLineEdit(QStringLiteral("EF"), p1);
    wizStaticEndEdit_->setObjectName(QStringLiteral("r9D13WizStaticEndEdit"));

    wizHjPolicyCombo_ = new QComboBox(p1);
    wizHjPolicyCombo_->setObjectName(QStringLiteral("r9D13WizHjPolicyCombo"));
    const std::vector<std::string> &hjPols = core::r84S10HotJoinPolicies();
    for (std::size_t i = 0u; i < hjPols.size(); ++i) {
        wizHjPolicyCombo_->addItem(QString::fromStdString(hjPols[i]));
    }

    wizReqMasterPolicyCombo_ = new QComboBox(p1);
    wizReqMasterPolicyCombo_->setObjectName(QStringLiteral("r9D13WizReqMasterPolicyCombo"));
    const std::vector<std::string> &rmPols = core::r84S10ReqMasterPolicies();
    for (std::size_t i = 0u; i < rmPols.size(); ++i) {
        wizReqMasterPolicyCombo_->addItem(QString::fromStdString(rmPols[i]));
    }

    wizIbiPolicyCombo_ = new QComboBox(p1);
    wizIbiPolicyCombo_->setObjectName(QStringLiteral("r9D13WizIbiPolicyCombo"));
    const std::vector<std::string> &ibiPols = core::r84S10IbiPolicies();
    for (std::size_t i = 0u; i < ibiPols.size(); ++i) {
        wizIbiPolicyCombo_->addItem(QString::fromStdString(ibiPols[i]));
    }

    wizMasterBcrEdit_ = new QLineEdit(QStringLiteral("00"), p1);
    wizMasterBcrEdit_->setObjectName(QStringLiteral("r9D13WizMasterBcrEdit"));
    wizMasterDcrCombo_ = new QComboBox(p1);
    wizMasterDcrCombo_->setObjectName(QStringLiteral("r9D13WizMasterDcrCombo"));
    const std::vector<std::string> &dcrs = core::r84S10DcrCatalog();
    for (std::size_t i = 0u; i < dcrs.size(); ++i) {
        wizMasterDcrCombo_->addItem(QString::number(static_cast<int>(i)) + QStringLiteral(": ") +
                                    QString::fromStdString(dcrs[i]));
    }
    wizMasterStaticAddrEdit_ = new QLineEdit(QStringLiteral("FC"), p1);
    wizMasterStaticAddrEdit_->setObjectName(QStringLiteral("r9D13WizMasterStaticAddrEdit"));

    wizEditorialRevCheck_ = new QCheckBox(QStringLiteral("Editorial Rev >= 1.1"), p1);
    wizEditorialRevCheck_->setObjectName(QStringLiteral("r9D13WizEditorialRevCheck"));
    wizMinorVerSpin_ = new QSpinBox(p1);
    wizMinorVerSpin_->setObjectName(QStringLiteral("r9D13WizMinorVerSpin"));
    wizMinorVerSpin_->setRange(0, 14);

    wizMaxWrSpin_ = new QSpinBox(p1);
    wizMaxWrSpin_->setObjectName(QStringLiteral("r9D13WizMaxWrSpin"));
    wizMaxWrSpin_->setRange(1, 65535);
    wizMaxRdSpin_ = new QSpinBox(p1);
    wizMaxRdSpin_->setObjectName(QStringLiteral("r9D13WizMaxRdSpin"));
    wizMaxRdSpin_->setRange(1, 65535);
    wizIbiLenSpin_ = new QSpinBox(p1);
    wizIbiLenSpin_->setObjectName(QStringLiteral("r9D13WizIbiLenSpin"));
    wizIbiLenSpin_->setRange(0, 255);

    wizSyncUnitCombo_ = new QComboBox(p1);
    wizSyncUnitCombo_->setObjectName(QStringLiteral("r9D13WizSyncUnitCombo"));
    const std::vector<std::string> &units = core::r84S10SyncTimeUnits();
    for (std::size_t i = 0u; i < units.size(); ++i) {
        wizSyncUnitCombo_->addItem(QString::fromStdString(units[i]));
    }
    wizSyncDelaySpin_ = new QSpinBox(p1);
    wizSyncDelaySpin_->setObjectName(QStringLiteral("r9D13WizSyncDelaySpin"));
    wizSyncDelaySpin_->setRange(0, 255);
    wizRepPeriodSpin_ = new QSpinBox(p1);
    wizRepPeriodSpin_->setObjectName(QStringLiteral("r9D13WizRepPeriodSpin"));
    wizRepPeriodSpin_->setRange(0, 65535);

    wizXsyncOdrCombo_ = new QComboBox(p1);
    wizXsyncOdrCombo_->setObjectName(QStringLiteral("r9D13WizXsyncOdrCombo"));
    const std::vector<std::string> &odrs = core::r84S10OdrCatalog();
    for (std::size_t i = 0u; i < odrs.size(); ++i) {
        wizXsyncOdrCombo_->addItem(QString::fromStdString(odrs[i]));
    }

    wizAllowIbiCheck_ = new QCheckBox(QStringLiteral("Allow IBI"), p1);
    wizAllowIbiCheck_->setObjectName(QStringLiteral("r9D13WizAllowIbiCheck"));
    wizAllowReqMasterCheck_ = new QCheckBox(QStringLiteral("Allow ReqMaster"), p1);
    wizAllowReqMasterCheck_->setObjectName(QStringLiteral("r9D13WizAllowReqMasterCheck"));
    wizAllowHjCheck_ = new QCheckBox(QStringLiteral("Allow HotJoin"), p1);
    wizAllowHjCheck_->setObjectName(QStringLiteral("r9D13WizAllowHjCheck"));
    wizSpikeFilterCheck_ = new QCheckBox(QStringLiteral("Spike Filter"), p1);
    wizSpikeFilterCheck_->setObjectName(QStringLiteral("r9D13WizSpikeFilterCheck"));

    int r = 0;
    p1Grid->addWidget(new QLabel(QStringLiteral("Static Start (7-bit hex):"), p1), r, 0);
    p1Grid->addWidget(wizStaticStartEdit_, r, 1);
    p1Grid->addWidget(new QLabel(QStringLiteral("Static End (7-bit hex):"), p1), r, 2);
    p1Grid->addWidget(wizStaticEndEdit_, r, 3);
    ++r;
    p1Grid->addWidget(new QLabel(QStringLiteral("HotJoin Policy:"), p1), r, 0);
    p1Grid->addWidget(wizHjPolicyCombo_, r, 1);
    p1Grid->addWidget(new QLabel(QStringLiteral("ReqMaster Policy:"), p1), r, 2);
    p1Grid->addWidget(wizReqMasterPolicyCombo_, r, 3);
    ++r;
    p1Grid->addWidget(new QLabel(QStringLiteral("IBI Policy:"), p1), r, 0);
    p1Grid->addWidget(wizIbiPolicyCombo_, r, 1);
    p1Grid->addWidget(new QLabel(QStringLiteral("Master DCR:"), p1), r, 2);
    p1Grid->addWidget(wizMasterDcrCombo_, r, 3);
    ++r;
    p1Grid->addWidget(new QLabel(QStringLiteral("Master BCR (hex):"), p1), r, 0);
    p1Grid->addWidget(wizMasterBcrEdit_, r, 1);
    p1Grid->addWidget(new QLabel(QStringLiteral("Master Static Addr (hex):"), p1), r, 2);
    p1Grid->addWidget(wizMasterStaticAddrEdit_, r, 3);
    ++r;
    p1Grid->addWidget(wizEditorialRevCheck_, r, 0);
    p1Grid->addWidget(wizMinorVerSpin_, r, 1);
    p1Grid->addWidget(new QLabel(QStringLiteral("IBI Len:"), p1), r, 2);
    p1Grid->addWidget(wizIbiLenSpin_, r, 3);
    ++r;
    p1Grid->addWidget(new QLabel(QStringLiteral("Max Wr Len:"), p1), r, 0);
    p1Grid->addWidget(wizMaxWrSpin_, r, 1);
    p1Grid->addWidget(new QLabel(QStringLiteral("Max Rd Len:"), p1), r, 2);
    p1Grid->addWidget(wizMaxRdSpin_, r, 3);
    ++r;
    p1Grid->addWidget(new QLabel(QStringLiteral("Sync Time Unit:"), p1), r, 0);
    p1Grid->addWidget(wizSyncUnitCombo_, r, 1);
    p1Grid->addWidget(new QLabel(QStringLiteral("Sync Delay / Rep:"), p1), r, 2);
    auto *syncPair = new QHBoxLayout();
    syncPair->addWidget(wizSyncDelaySpin_);
    syncPair->addWidget(wizRepPeriodSpin_);
    p1Grid->addLayout(syncPair, r, 3);
    ++r;
    p1Grid->addWidget(new QLabel(QStringLiteral("XSync ODR:"), p1), r, 0);
    p1Grid->addWidget(wizXsyncOdrCombo_, r, 1);
    p1Grid->addWidget(wizSpikeFilterCheck_, r, 2);
    ++r;
    p1Grid->addWidget(wizAllowIbiCheck_, r, 0);
    p1Grid->addWidget(wizAllowReqMasterCheck_, r, 1);
    p1Grid->addWidget(wizAllowHjCheck_, r, 2);
    p1Scroll->setWidget(p1);
    wizStack_->addWidget(p1Scroll);

    // Page 2: Master Init
    auto *p2 = new QWidget(wizStack_);
    p2->setObjectName(QStringLiteral("r9D13WizPage2"));
    auto *p2Layout = new QVBoxLayout(p2);
    p2Layout->addWidget(new QLabel(QStringLiteral("Page 2: Master Bus Initialization Option (kit[2] clean_bus_init)"), p2));
    wizCleanBusInitCheck_ = new QCheckBox(QStringLiteral("Perform Clean Bus Initialization on Launch"), p2);
    wizCleanBusInitCheck_->setObjectName(QStringLiteral("r9D13WizCleanBusInitCheck"));
    wizCleanBusInitCheck_->setChecked(true);
    p2Layout->addWidget(wizCleanBusInitCheck_);
    p2Layout->addStretch(1);
    wizStack_->addWidget(p2);

    // Page 3: Slave Config + 48-bit PID (scrollable)
    auto *p3Scroll = new QScrollArea(wizStack_);
    p3Scroll->setWidgetResizable(true);
    auto *p3 = new QWidget(p3Scroll);
    p3->setObjectName(QStringLiteral("r9D13WizPage3"));
    auto *p3Grid = new QGridLayout(p3);

    wizSlaveStaticAddrEdit_ = new QLineEdit(QStringLiteral("76"), p3);
    wizSlaveStaticAddrEdit_->setObjectName(QStringLiteral("r9D13WizSlaveStaticAddrEdit"));
    wizSlaveHdrDdrCheck_ = new QCheckBox(QStringLiteral("HDR-DDR Capable"), p3);
    wizSlaveHdrDdrCheck_->setObjectName(QStringLiteral("r9D13WizSlaveHdrDdrCheck"));
    wizSlaveBcrEdit_ = new QLineEdit(QStringLiteral("00"), p3);
    wizSlaveBcrEdit_->setObjectName(QStringLiteral("r9D13WizSlaveBcrEdit"));
    wizSlaveDcrEdit_ = new QLineEdit(QStringLiteral("00"), p3);
    wizSlaveDcrEdit_->setObjectName(QStringLiteral("r9D13WizSlaveDcrEdit"));
    wizSlaveIbiLenSpin_ = new QSpinBox(p3);
    wizSlaveIbiLenSpin_->setObjectName(QStringLiteral("r9D13WizSlaveIbiLenSpin"));
    wizSlaveIbiLenSpin_->setRange(0, 255);
    wizSlaveSensorMandEdit_ = new QLineEdit(QStringLiteral("00"), p3);
    wizSlaveSensorMandEdit_->setObjectName(QStringLiteral("r9D13WizSlaveSensorMandEdit"));
    wizSlaveIntOscSpin_ = new QDoubleSpinBox(p3);
    wizSlaveIntOscSpin_->setObjectName(QStringLiteral("r9D13WizSlaveIntOscSpin"));
    wizSlaveIntOscSpin_->setRange(0.0, 127.5);
    wizSlaveIntOscSpin_->setDecimals(1);
    wizSlaveIntOscSpin_->setSingleStep(0.5);
    wizSlaveInaccSpin_ = new QDoubleSpinBox(p3);
    wizSlaveInaccSpin_->setObjectName(QStringLiteral("r9D13WizSlaveInaccSpin"));
    wizSlaveInaccSpin_->setRange(0.0, 25.5);
    wizSlaveInaccSpin_->setDecimals(1);
    wizSlaveInaccSpin_->setSingleStep(0.1);
    wizSlaveMaxWrSpin_ = new QSpinBox(p3);
    wizSlaveMaxWrSpin_->setObjectName(QStringLiteral("r9D13WizSlaveMaxWrSpin"));
    wizSlaveMaxWrSpin_->setRange(0, 65535);
    wizSlaveMaxRdSpin_ = new QSpinBox(p3);
    wizSlaveMaxRdSpin_->setObjectName(QStringLiteral("r9D13WizSlaveMaxRdSpin"));
    wizSlaveMaxRdSpin_->setRange(0, 65535);
    wizSlaveTurnaroundSpin_ = new QSpinBox(p3);
    wizSlaveTurnaroundSpin_->setObjectName(QStringLiteral("r9D13WizSlaveTurnaroundSpin"));
    wizSlaveTurnaroundSpin_->setRange(0, 16777215);
    wizSlaveSpikeCheck_ = new QCheckBox(QStringLiteral("Slave Spike Filter"), p3);
    wizSlaveSpikeCheck_->setObjectName(QStringLiteral("r9D13WizSlaveSpikeCheck"));

    wizPidMfgEdit_ = new QLineEdit(QStringLiteral("0104"), p3);
    wizPidMfgEdit_->setObjectName(QStringLiteral("r9D13WizPidMfgEdit"));
    wizPidRandomCheck_ = new QCheckBox(QStringLiteral("PID Random"), p3);
    wizPidRandomCheck_->setObjectName(QStringLiteral("r9D13WizPidRandomCheck"));
    wizPidPartEdit_ = new QLineEdit(QStringLiteral("0000"), p3);
    wizPidPartEdit_->setObjectName(QStringLiteral("r9D13WizPidPartEdit"));
    wizPidInstSpin_ = new QSpinBox(p3);
    wizPidInstSpin_->setObjectName(QStringLiteral("r9D13WizPidInstSpin"));
    wizPidInstSpin_->setRange(0, 15);
    wizPidDescEdit_ = new QLineEdit(QStringLiteral("000"), p3);
    wizPidDescEdit_->setObjectName(QStringLiteral("r9D13WizPidDescEdit"));

    r = 0;
    p3Grid->addWidget(new QLabel(QStringLiteral("Slave Static Addr (hex):"), p3), r, 0);
    p3Grid->addWidget(wizSlaveStaticAddrEdit_, r, 1);
    p3Grid->addWidget(wizSlaveHdrDdrCheck_, r, 2);
    p3Grid->addWidget(wizSlaveSpikeCheck_, r, 3);
    ++r;
    p3Grid->addWidget(new QLabel(QStringLiteral("Slave BCR (hex):"), p3), r, 0);
    p3Grid->addWidget(wizSlaveBcrEdit_, r, 1);
    p3Grid->addWidget(new QLabel(QStringLiteral("Slave DCR (hex):"), p3), r, 2);
    p3Grid->addWidget(wizSlaveDcrEdit_, r, 3);
    ++r;
    p3Grid->addWidget(new QLabel(QStringLiteral("Slave IBI Len:"), p3), r, 0);
    p3Grid->addWidget(wizSlaveIbiLenSpin_, r, 1);
    p3Grid->addWidget(new QLabel(QStringLiteral("Sensor Mand Byte (hex):"), p3), r, 2);
    p3Grid->addWidget(wizSlaveSensorMandEdit_, r, 3);
    ++r;
    p3Grid->addWidget(new QLabel(QStringLiteral("Int Osc (MHz):"), p3), r, 0);
    p3Grid->addWidget(wizSlaveIntOscSpin_, r, 1);
    p3Grid->addWidget(new QLabel(QStringLiteral("Inaccuracy (%):"), p3), r, 2);
    p3Grid->addWidget(wizSlaveInaccSpin_, r, 3);
    ++r;
    p3Grid->addWidget(new QLabel(QStringLiteral("Slave Max Wr:"), p3), r, 0);
    p3Grid->addWidget(wizSlaveMaxWrSpin_, r, 1);
    p3Grid->addWidget(new QLabel(QStringLiteral("Slave Max Rd:"), p3), r, 2);
    p3Grid->addWidget(wizSlaveMaxRdSpin_, r, 3);
    ++r;
    p3Grid->addWidget(new QLabel(QStringLiteral("Max Turnaround (us):"), p3), r, 0);
    p3Grid->addWidget(wizSlaveTurnaroundSpin_, r, 1);
    p3Grid->addWidget(wizPidRandomCheck_, r, 2);
    ++r;
    p3Grid->addWidget(new QLabel(QStringLiteral("PID Mfg ID (15-bit hex):"), p3), r, 0);
    p3Grid->addWidget(wizPidMfgEdit_, r, 1);
    p3Grid->addWidget(new QLabel(QStringLiteral("PID Part ID (16-bit hex):"), p3), r, 2);
    p3Grid->addWidget(wizPidPartEdit_, r, 3);
    ++r;
    p3Grid->addWidget(new QLabel(QStringLiteral("PID Instance (0..15):"), p3), r, 0);
    p3Grid->addWidget(wizPidInstSpin_, r, 1);
    p3Grid->addWidget(new QLabel(QStringLiteral("PID Descriptor (12-bit hex):"), p3), r, 2);
    p3Grid->addWidget(wizPidDescEdit_, r, 3);
    p3Scroll->setWidget(p3);
    wizStack_->addWidget(p3Scroll);

    // Page 4: Slave Imitate
    auto *p4 = new QWidget(wizStack_);
    p4->setObjectName(QStringLiteral("r9D13WizPage4"));
    auto *p4Layout = new QFormLayout(p4);
    wizImpersonateCheck_ = new QCheckBox(QStringLiteral("Enable Impersonate (kit[0x94])"), p4);
    wizImpersonateCheck_->setObjectName(QStringLiteral("r9D13WizImpersonateCheck"));
    wizImpersonateAddrEdit_ = new QLineEdit(QStringLiteral("10"), p4);
    wizImpersonateAddrEdit_->setObjectName(QStringLiteral("r9D13WizImpersonateAddrEdit"));
    p4Layout->addRow(wizImpersonateCheck_);
    p4Layout->addRow(QStringLiteral("Impersonate Dynamic Addr (hex, kit[0x95]):"), wizImpersonateAddrEdit_);
    wizStack_->addWidget(p4);

    // Page 5: Conclusion & 0x98-byte Summary
    auto *p5 = new QWidget(wizStack_);
    p5->setObjectName(QStringLiteral("r9D13WizPage5"));
    auto *p5Layout = new QVBoxLayout(p5);
    p5Layout->addWidget(new QLabel(QStringLiteral("Page 5: Conclusion & 0x98-Byte i3c_selection_kit Round-Trip Summary"), p5));
    wizSummaryEdit_ = new QPlainTextEdit(p5);
    wizSummaryEdit_->setObjectName(QStringLiteral("r9D13WizSummaryEdit"));
    wizSummaryEdit_->setReadOnly(true);
    p5Layout->addWidget(wizSummaryEdit_);
    wizStack_->addWidget(p5);

    root->addWidget(wizStack_, 1);

    auto *navRow = new QHBoxLayout();
    wizResetBtn_ = new QPushButton(QStringLiteral("Reset Wizard"), tab);
    wizResetBtn_->setObjectName(QStringLiteral("r9D13WizResetBtn"));
    wizNextBtn_ = new QPushButton(QStringLiteral("Next Page"), tab);
    wizNextBtn_->setObjectName(QStringLiteral("r9D13WizNextBtn"));
    wizCompleteBtn_ = new QPushButton(QStringLiteral("Complete Wizard"), tab);
    wizCompleteBtn_->setObjectName(QStringLiteral("r9D13WizCompleteBtn"));
    wizCancelBtn_ = new QPushButton(QStringLiteral("Cancel Wizard"), tab);
    wizCancelBtn_->setObjectName(QStringLiteral("r9D13WizCancelBtn"));
    wizApplyKitBtn_ = new QPushButton(QStringLiteral("Apply Kit to Controllers"), tab);
    wizApplyKitBtn_->setObjectName(QStringLiteral("r9D13WizApplyKitBtn"));

    navRow->addWidget(wizResetBtn_);
    navRow->addWidget(wizNextBtn_);
    navRow->addWidget(wizCompleteBtn_);
    navRow->addWidget(wizCancelBtn_);
    navRow->addStretch(1);
    navRow->addWidget(wizApplyKitBtn_);
    root->addLayout(navRow);

    connect(wizKindCombo_,
            static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D13I3cSuitePanel::onWizardKindChanged);
    connect(wizMasterRadio_, &QRadioButton::toggled, this, [this](bool) { onWizardRoleToggled(); });
    connect(wizSlaveRadio_, &QRadioButton::toggled, this, [this](bool) { onWizardRoleToggled(); });
    connect(wizResetBtn_, &QPushButton::clicked, this, [this]() {
        onWizardKindChanged(wizKindCombo_->currentIndex());
    });
    connect(wizNextBtn_, &QPushButton::clicked, this, [this]() { (void)advanceWizard(); });
    connect(wizCompleteBtn_, &QPushButton::clicked, this, [this]() { completeWizard(); });
    connect(wizCancelBtn_, &QPushButton::clicked, this, [this]() { cancelWizard(); });
    connect(wizApplyKitBtn_, &QPushButton::clicked, this, [this]() { applyWizardKitToControllers(); });

    return tab;
}

QWidget *R9D13I3cSuitePanel::buildMasterTab() {
    auto *scroll = new QScrollArea(this);
    scroll->setObjectName(QStringLiteral("r9D13MasterTabScroll"));
    scroll->setWidgetResizable(true);
    auto *tab = new QWidget(scroll);
    tab->setObjectName(QStringLiteral("r9D13MasterTab"));
    auto *root = new QVBoxLayout(tab);
    root->setSpacing(6);

    // Group 1: Master Init & Bus Discovery (`master-init`)
    auto *initGroup = new QGroupBox(QStringLiteral("Master Init & Discovery (master-init -- Live Writes Gated)"), tab);
    initGroup->setObjectName(QStringLiteral("r9D13MasterInitGroup"));
    auto *initLayout = new QVBoxLayout(initGroup);

    auto *wrRow = new QHBoxLayout();
    masterCfgBtn_ = new QPushButton(QStringLiteral("Configure Master (0x24)"), initGroup);
    masterCfgBtn_->setObjectName(QStringLiteral("r9D13MasterCfgBtn"));
    masterInitBtn_ = new QPushButton(QStringLiteral("Update Bus (0x1F)"), initGroup);
    masterInitBtn_->setObjectName(QStringLiteral("r9D13MasterInitBtn"));
    masterBusInit34Btn_ = new QPushButton(QStringLiteral("Run 34-Step Bus Init"), initGroup);
    masterBusInit34Btn_->setObjectName(QStringLiteral("r9D13MasterBusInit34Btn"));
    masterRstdaaBtn_ = new QPushButton(QStringLiteral("CCC Reset / RSTDAA"), initGroup);
    masterRstdaaBtn_->setObjectName(QStringLiteral("r9D13MasterRstdaaBtn"));
    masterSetAasaBtn_ = new QPushButton(QStringLiteral("SetAASA (0x29)"), initGroup);
    masterSetAasaBtn_->setObjectName(QStringLiteral("r9D13MasterSetAasaBtn"));
    masterEntdaaBtn_ = new QPushButton(QStringLiteral("ENTDAA (0x18)"), initGroup);
    masterEntdaaBtn_->setObjectName(QStringLiteral("r9D13MasterEntdaaBtn"));
    masterResetStaticBtn_ = new QPushButton(QStringLiteral("Reset Static Count"), initGroup);
    masterResetStaticBtn_->setObjectName(QStringLiteral("r9D13MasterResetStaticBtn"));
    wrRow->addWidget(masterCfgBtn_);
    wrRow->addWidget(masterInitBtn_);
    wrRow->addWidget(masterBusInit34Btn_);
    wrRow->addWidget(masterRstdaaBtn_);
    wrRow->addWidget(masterSetAasaBtn_);
    wrRow->addWidget(masterEntdaaBtn_);
    wrRow->addWidget(masterResetStaticBtn_);
    initLayout->addLayout(wrRow);

    auto *auxRow = new QHBoxLayout();
    masterForceModeCheck_ = new QCheckBox(QStringLiteral("Forceful Mode"), initGroup);
    masterForceModeCheck_->setObjectName(QStringLiteral("r9D13MasterForceModeCheck"));
    masterForceApplyBtn_ = new QPushButton(QStringLiteral("Apply Force (0x31/32)"), initGroup);
    masterForceApplyBtn_->setObjectName(QStringLiteral("r9D13MasterForceApplyBtn"));
    masterUpdateHjIbiBtn_ = new QPushButton(QStringLiteral("Update HJ/Role/IBI"), initGroup);
    masterUpdateHjIbiBtn_->setObjectName(QStringLiteral("r9D13MasterUpdateHjIbiBtn"));
    masterGetBusCharBtn_ = new QPushButton(QStringLiteral("Get Bus Char (RO)"), initGroup);
    masterGetBusCharBtn_->setObjectName(QStringLiteral("r9D13MasterGetBusCharBtn"));
    masterUpdateStatusBtn_ = new QPushButton(QStringLiteral("Update Status (RO)"), initGroup);
    masterUpdateStatusBtn_->setObjectName(QStringLiteral("r9D13MasterUpdateStatusBtn"));
    masterStaticScanBtn_ = new QPushButton(QStringLiteral("Static Scan (RO)"), initGroup);
    masterStaticScanBtn_->setObjectName(QStringLiteral("r9D13MasterStaticScanBtn"));
    masterI3cScanBtn_ = new QPushButton(QStringLiteral("I3C Scan (RO)"), initGroup);
    masterI3cScanBtn_->setObjectName(QStringLiteral("r9D13MasterI3cScanBtn"));
    masterI2cProbeBtn_ = new QPushButton(QStringLiteral("I2C-Dev Probe (RO)"), initGroup);
    masterI2cProbeBtn_->setObjectName(QStringLiteral("r9D13MasterI2cProbeBtn"));
    masterRelinquishBtn_ = new QPushButton(QStringLiteral("Relinquish -> Slave Wizard"), initGroup);
    masterRelinquishBtn_->setObjectName(QStringLiteral("r9D13MasterRelinquishBtn"));

    auxRow->addWidget(masterForceModeCheck_);
    auxRow->addWidget(masterForceApplyBtn_);
    auxRow->addWidget(masterUpdateHjIbiBtn_);
    auxRow->addWidget(masterGetBusCharBtn_);
    auxRow->addWidget(masterUpdateStatusBtn_);
    auxRow->addWidget(masterStaticScanBtn_);
    auxRow->addWidget(masterI3cScanBtn_);
    auxRow->addWidget(masterI2cProbeBtn_);
    auxRow->addWidget(masterRelinquishBtn_);
    initLayout->addLayout(auxRow);

    masterBusReadoutLabel_ = new QLabel(initGroup);
    masterBusReadoutLabel_->setObjectName(QStringLiteral("r9D13MasterBusReadoutLabel"));
    masterBusReadoutLabel_->setWordWrap(true);
    masterBusReadoutLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    initLayout->addWidget(masterBusReadoutLabel_);
    root->addWidget(initGroup);

    // Group 2: Master Transaction (`master-tx`)
    auto *txGroup = new QGroupBox(QStringLiteral("Master Transaction Builder (master-tx -- 20 Modes, UART / I2C-Dev)"), tab);
    txGroup->setObjectName(QStringLiteral("r9D13MasterTxGroup"));
    auto *txGrid = new QGridLayout(txGroup);

    masterTransportCombo_ = new QComboBox(txGroup);
    masterTransportCombo_->setObjectName(QStringLiteral("r9D13MasterTransportCombo"));
    masterTransportCombo_->addItem(QStringLiteral("I3C STM32 UART (64-B arbi)"));
    masterTransportCombo_->addItem(QStringLiteral("Linux I2C-Dev (/dev/i2c-*)"));

    masterModeCombo_ = new QComboBox(txGroup);
    masterModeCombo_->setObjectName(QStringLiteral("r9D13MasterModeCombo"));
    const std::vector<std::string> &modes = core::r84S10MasterModeNames();
    for (std::size_t i = 0u; i < modes.size(); ++i) {
        masterModeCombo_->addItem(QString::number(static_cast<int>(i)) + QStringLiteral(": ") +
                                  QString::fromStdString(modes[i]));
    }

    masterIsI2cCheck_ = new QCheckBox(QStringLiteral("I2C Mode"), txGroup);
    masterIsI2cCheck_->setObjectName(QStringLiteral("r9D13MasterIsI2cCheck"));

    masterAddrEdit_ = new QLineEdit(QStringLiteral("10"), txGroup);
    masterAddrEdit_->setObjectName(QStringLiteral("r9D13MasterAddrEdit"));
    masterCmdEdit_ = new QLineEdit(QStringLiteral("00"), txGroup);
    masterCmdEdit_->setObjectName(QStringLiteral("r9D13MasterCmdEdit"));

    masterWrLenSpin_ = new QSpinBox(txGroup);
    masterWrLenSpin_->setObjectName(QStringLiteral("r9D13MasterWrLenSpin"));
    masterWrLenSpin_->setRange(0, 32);
    masterWrLenSpin_->setValue(1);

    masterRdLenSpin_ = new QSpinBox(txGroup);
    masterRdLenSpin_->setObjectName(QStringLiteral("r9D13MasterRdLenSpin"));
    masterRdLenSpin_->setRange(0, 32);
    masterRdLenSpin_->setValue(0);

    masterWrPayloadEdit_ = new QLineEdit(QStringLiteral("00"), txGroup);
    masterWrPayloadEdit_->setObjectName(QStringLiteral("r9D13MasterWrPayloadEdit"));
    masterWrPayloadEdit_->setPlaceholderText(QStringLiteral("Hex bytes, e.g. 01 02 A5"));

    masterFramePreviewEdit_ = new QLineEdit(txGroup);
    masterFramePreviewEdit_->setObjectName(QStringLiteral("r9D13MasterFramePreviewEdit"));
    masterFramePreviewEdit_->setReadOnly(true);

    masterTxPreviewBtn_ = new QPushButton(QStringLiteral("Preview Frame (Offline)"), txGroup);
    masterTxPreviewBtn_->setObjectName(QStringLiteral("r9D13MasterTxPreviewBtn"));
    masterTxExecBtn_ = new QPushButton(QStringLiteral("Execute Master TX"), txGroup);
    masterTxExecBtn_->setObjectName(QStringLiteral("r9D13MasterTxExecBtn"));

    txGrid->addWidget(new QLabel(QStringLiteral("Transport:"), txGroup), 0, 0);
    txGrid->addWidget(masterTransportCombo_, 0, 1);
    txGrid->addWidget(new QLabel(QStringLiteral("Mode:"), txGroup), 0, 2);
    txGrid->addWidget(masterModeCombo_, 0, 3);
    txGrid->addWidget(masterIsI2cCheck_, 0, 4);

    txGrid->addWidget(new QLabel(QStringLiteral("Addr (7-bit hex):"), txGroup), 1, 0);
    txGrid->addWidget(masterAddrEdit_, 1, 1);
    txGrid->addWidget(new QLabel(QStringLiteral("Cmd/Reg (hex):"), txGroup), 1, 2);
    txGrid->addWidget(masterCmdEdit_, 1, 3);
    auto *lenRow = new QHBoxLayout();
    lenRow->addWidget(new QLabel(QStringLiteral("Wr:"), txGroup));
    lenRow->addWidget(masterWrLenSpin_);
    lenRow->addWidget(new QLabel(QStringLiteral("Rd:"), txGroup));
    lenRow->addWidget(masterRdLenSpin_);
    txGrid->addLayout(lenRow, 1, 4);

    txGrid->addWidget(new QLabel(QStringLiteral("Wr Payload (hex):"), txGroup), 2, 0);
    txGrid->addWidget(masterWrPayloadEdit_, 2, 1, 1, 2);
    txGrid->addWidget(masterTxPreviewBtn_, 2, 3);
    txGrid->addWidget(masterTxExecBtn_, 2, 4);

    txGrid->addWidget(new QLabel(QStringLiteral("64-B Frame Preview:"), txGroup), 3, 0);
    txGrid->addWidget(masterFramePreviewEdit_, 3, 1, 1, 4);
    root->addWidget(txGroup);

    // Group 3: CCC & Defining Byte Dispatcher (`master-ccc`)
    auto *cccGroup = new QGroupBox(QStringLiteral("Master CCC & Defining Byte Dispatcher (master-ccc -- 57 CCCs / 33 DefBytes)"), tab);
    cccGroup->setObjectName(QStringLiteral("r9D13MasterCccGroup"));
    auto *cccGrid = new QGridLayout(cccGroup);

    masterCccCombo_ = new QComboBox(cccGroup);
    masterCccCombo_->setObjectName(QStringLiteral("r9D13MasterCccCombo"));
    const std::vector<core::R8I3cCccDescriptor> &cccs = core::r84S10CccCatalog();
    for (std::size_t i = 0u; i < cccs.size(); ++i) {
        masterCccCombo_->addItem(QString::fromLatin1(cccs[i].label));
    }

    masterUseDefByteCheck_ = new QCheckBox(QStringLiteral("Use Defining Byte"), cccGroup);
    masterUseDefByteCheck_->setObjectName(QStringLiteral("r9D13MasterUseDefByteCheck"));

    masterDefByteCombo_ = new QComboBox(cccGroup);
    masterDefByteCombo_->setObjectName(QStringLiteral("r9D13MasterDefByteCombo"));
    const std::vector<core::R8I3cDefiningByteDescriptor> &defs = core::r84S10DefBytes();
    for (std::size_t i = 0u; i < defs.size(); ++i) {
        masterDefByteCombo_->addItem(QString::fromLatin1(defs[i].label));
    }

    masterCccAddrEdit_ = new QLineEdit(QStringLiteral("7E"), cccGroup);
    masterCccAddrEdit_->setObjectName(QStringLiteral("r9D13MasterCccAddrEdit"));

    masterCccWrLenSpin_ = new QSpinBox(cccGroup);
    masterCccWrLenSpin_->setObjectName(QStringLiteral("r9D13MasterCccWrLenSpin"));
    masterCccWrLenSpin_->setRange(0, 30);
    masterCccWrLenSpin_->setValue(1);

    masterCccRdLenSpin_ = new QSpinBox(cccGroup);
    masterCccRdLenSpin_->setObjectName(QStringLiteral("r9D13MasterCccRdLenSpin"));
    masterCccRdLenSpin_->setRange(0, 32);
    masterCccRdLenSpin_->setValue(0);

    masterCccPayloadEdit_ = new QLineEdit(cccGroup);
    masterCccPayloadEdit_->setObjectName(QStringLiteral("r9D13MasterCccPayloadEdit"));
    masterCccPayloadEdit_->setPlaceholderText(QStringLiteral("Optional extra CCC write bytes (hex)"));

    masterCccPreviewEdit_ = new QLineEdit(cccGroup);
    masterCccPreviewEdit_->setObjectName(QStringLiteral("r9D13MasterCccPreviewEdit"));
    masterCccPreviewEdit_->setReadOnly(true);

    masterCccPreviewBtn_ = new QPushButton(QStringLiteral("Preview CCC Frame"), cccGroup);
    masterCccPreviewBtn_->setObjectName(QStringLiteral("r9D13MasterCccPreviewBtn"));
    masterCccSendBtn_ = new QPushButton(QStringLiteral("Send CCC"), cccGroup);
    masterCccSendBtn_->setObjectName(QStringLiteral("r9D13MasterCccSendBtn"));

    cccGrid->addWidget(new QLabel(QStringLiteral("CCC:"), cccGroup), 0, 0);
    cccGrid->addWidget(masterCccCombo_, 0, 1);
    cccGrid->addWidget(masterUseDefByteCheck_, 0, 2);
    cccGrid->addWidget(masterDefByteCombo_, 0, 3, 1, 2);

    cccGrid->addWidget(new QLabel(QStringLiteral("Target Addr (7-bit hex):"), cccGroup), 1, 0);
    cccGrid->addWidget(masterCccAddrEdit_, 1, 1);
    cccGrid->addWidget(new QLabel(QStringLiteral("Extra Wr / Rd:"), cccGroup), 1, 2);
    auto *cccLenRow = new QHBoxLayout();
    cccLenRow->addWidget(masterCccWrLenSpin_);
    cccLenRow->addWidget(masterCccRdLenSpin_);
    cccGrid->addLayout(cccLenRow, 1, 3);
    cccGrid->addWidget(masterCccPreviewBtn_, 1, 4);

    cccGrid->addWidget(new QLabel(QStringLiteral("Extra Payload (hex):"), cccGroup), 2, 0);
    cccGrid->addWidget(masterCccPayloadEdit_, 2, 1, 1, 3);
    cccGrid->addWidget(masterCccSendBtn_, 2, 4);

    cccGrid->addWidget(new QLabel(QStringLiteral("CCC Frame Preview:"), cccGroup), 3, 0);
    cccGrid->addWidget(masterCccPreviewEdit_, 3, 1, 1, 4);
    root->addWidget(cccGroup);
    root->addStretch(1);

    scroll->setWidget(tab);

    connect(masterCfgBtn_, &QPushButton::clicked, this, [this]() { (void)runMasterConfigure(); });
    connect(masterInitBtn_, &QPushButton::clicked, this, [this]() { (void)runMasterInitialize(); });
    connect(masterBusInit34Btn_, &QPushButton::clicked, this, [this]() { (void)runMasterBusInit34(); });
    connect(masterRstdaaBtn_, &QPushButton::clicked, this, [this]() { (void)runMasterCccReset(); });
    connect(masterSetAasaBtn_, &QPushButton::clicked, this, [this]() { (void)runMasterSetAasa(); });
    connect(masterEntdaaBtn_, &QPushButton::clicked, this, [this]() { (void)runMasterEntdaa(); });
    connect(masterResetStaticBtn_, &QPushButton::clicked, this, [this]() { (void)runMasterResetStaticCount(); });
    connect(masterForceApplyBtn_, &QPushButton::clicked, this, [this]() {
        (void)runMasterForceMode(masterForceModeCheck_->isChecked());
    });
    connect(masterUpdateHjIbiBtn_, &QPushButton::clicked, this, [this]() { (void)runMasterUpdateHjRoleIbi(); });
    connect(masterGetBusCharBtn_, &QPushButton::clicked, this, [this]() { (void)runMasterGetBusChar(); });
    connect(masterUpdateStatusBtn_, &QPushButton::clicked, this, [this]() { (void)runMasterUpdateStatus(); });
    connect(masterStaticScanBtn_, &QPushButton::clicked, this, [this]() { (void)runMasterStaticScan(); });
    connect(masterI3cScanBtn_, &QPushButton::clicked, this, [this]() { (void)runMasterI3cScan(); });
    connect(masterI2cProbeBtn_, &QPushButton::clicked, this, [this]() { (void)runI2cDevProbe(); });
    connect(masterRelinquishBtn_, &QPushButton::clicked, this, [this]() { (void)requestMasterRoleRelinquish(); });
    connect(masterModeCombo_,
            static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D13I3cSuitePanel::onMasterModeChanged);
    connect(masterTxPreviewBtn_, &QPushButton::clicked, this, [this]() { (void)previewMasterTxFrame(); });
    connect(masterTxExecBtn_, &QPushButton::clicked, this, [this]() { (void)executeMasterTx(); });
    connect(masterCccCombo_,
            static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D13I3cSuitePanel::onMasterCccChanged);
    connect(masterCccPreviewBtn_, &QPushButton::clicked, this, [this]() { (void)previewMasterCccFrame(); });
    connect(masterCccSendBtn_, &QPushButton::clicked, this, [this]() { (void)executeMasterCcc(); });

    return scroll;
}

QWidget *R9D13I3cSuitePanel::buildSlaveTab() {
    auto *scroll = new QScrollArea(this);
    scroll->setObjectName(QStringLiteral("r9D13SlaveTabScroll"));
    scroll->setWidgetResizable(true);
    auto *tab = new QWidget(scroll);
    tab->setObjectName(QStringLiteral("r9D13SlaveTab"));
    auto *root = new QVBoxLayout(tab);
    root->setSpacing(6);

    // Control & TX Group (`slave-tx`)
    auto *ctrlGroup = new QGroupBox(QStringLiteral("Slave Control & TX Buffer (slave-tx -- Live Writes Gated)"), tab);
    ctrlGroup->setObjectName(QStringLiteral("r9D13SlaveCtrlGroup"));
    auto *ctrlLayout = new QVBoxLayout(ctrlGroup);

    auto *btnRow = new QHBoxLayout();
    slaveCfgBtn_ = new QPushButton(QStringLiteral("Configure Slave (0x23)"), ctrlGroup);
    slaveCfgBtn_->setObjectName(QStringLiteral("r9D13SlaveCfgBtn"));
    slaveInitCfgBtn_ = new QPushButton(QStringLiteral("Write 32-B Config (0x26)"), ctrlGroup);
    slaveInitCfgBtn_->setObjectName(QStringLiteral("r9D13SlaveInitCfgBtn"));
    slaveHotJoinCheck_ = new QCheckBox(QStringLiteral("Enable HJ"), ctrlGroup);
    slaveHotJoinCheck_->setObjectName(QStringLiteral("r9D13SlaveHotJoinCheck"));
    slaveHotJoinCheck_->setChecked(true);
    slaveHotJoinBtn_ = new QPushButton(QStringLiteral("HotJoin (0x2B)"), ctrlGroup);
    slaveHotJoinBtn_->setObjectName(QStringLiteral("r9D13SlaveHotJoinBtn"));
    slaveReqMasterBtn_ = new QPushButton(QStringLiteral("Request Mastership (0x2D)"), ctrlGroup);
    slaveReqMasterBtn_->setObjectName(QStringLiteral("r9D13SlaveReqMasterBtn"));
    slaveSwitchMasterBtn_ = new QPushButton(QStringLiteral("Switch -> Master Wizard"), ctrlGroup);
    slaveSwitchMasterBtn_->setObjectName(QStringLiteral("r9D13SlaveSwitchMasterBtn"));
    btnRow->addWidget(slaveCfgBtn_);
    btnRow->addWidget(slaveInitCfgBtn_);
    btnRow->addWidget(slaveHotJoinCheck_);
    btnRow->addWidget(slaveHotJoinBtn_);
    btnRow->addWidget(slaveReqMasterBtn_);
    btnRow->addWidget(slaveSwitchMasterBtn_);
    ctrlLayout->addLayout(btnRow);

    auto *txGrid = new QGridLayout();
    slaveTxOffsetSpin_ = new QSpinBox(ctrlGroup);
    slaveTxOffsetSpin_->setObjectName(QStringLiteral("r9D13SlaveTxOffsetSpin"));
    slaveTxOffsetSpin_->setRange(0, 255);
    slaveTxOffsetSpin_->setPrefix(QStringLiteral("0x"));
    slaveTxOffsetSpin_->setDisplayIntegerBase(16);

    slaveTxPayloadEdit_ = new QLineEdit(QStringLiteral("DE AD BE EF"), ctrlGroup);
    slaveTxPayloadEdit_->setObjectName(QStringLiteral("r9D13SlaveTxPayloadEdit"));
    slaveTxPreviewEdit_ = new QLineEdit(ctrlGroup);
    slaveTxPreviewEdit_->setObjectName(QStringLiteral("r9D13SlaveTxPreviewEdit"));
    slaveTxPreviewEdit_->setReadOnly(true);

    slaveTxPreviewBtn_ = new QPushButton(QStringLiteral("Preview TX (0x29)"), ctrlGroup);
    slaveTxPreviewBtn_->setObjectName(QStringLiteral("r9D13SlaveTxPreviewBtn"));
    slaveTxWriteBtn_ = new QPushButton(QStringLiteral("Write TX Chunk (0x29)"), ctrlGroup);
    slaveTxWriteBtn_->setObjectName(QStringLiteral("r9D13SlaveTxWriteBtn"));
    slaveTxWrite256Btn_ = new QPushButton(QStringLiteral("Write Full 256-B TX Grid"), ctrlGroup);
    slaveTxWrite256Btn_->setObjectName(QStringLiteral("r9D13SlaveTxWrite256Btn"));

    txGrid->addWidget(new QLabel(QStringLiteral("TX Offset:"), ctrlGroup), 0, 0);
    txGrid->addWidget(slaveTxOffsetSpin_, 0, 1);
    txGrid->addWidget(new QLabel(QStringLiteral("TX Payload (<=32 B hex):"), ctrlGroup), 0, 2);
    txGrid->addWidget(slaveTxPayloadEdit_, 0, 3);
    txGrid->addWidget(slaveTxPreviewBtn_, 0, 4);
    txGrid->addWidget(slaveTxWriteBtn_, 0, 5);
    txGrid->addWidget(slaveTxWrite256Btn_, 0, 6);
    txGrid->addWidget(new QLabel(QStringLiteral("0x29 Frame Preview:"), ctrlGroup), 1, 0);
    txGrid->addWidget(slaveTxPreviewEdit_, 1, 1, 1, 6);
    ctrlLayout->addLayout(txGrid);
    root->addWidget(ctrlGroup);

    // Slave RX Group (`slave-rx`)
    auto *rxGroup = new QGroupBox(QStringLiteral("Slave RX Buffer & Events (slave-rx -- Read-Only)"), tab);
    rxGroup->setObjectName(QStringLiteral("r9D13SlaveRxGroup"));
    auto *rxGrid = new QGridLayout(rxGroup);

    slaveRxOffsetSpin_ = new QSpinBox(rxGroup);
    slaveRxOffsetSpin_->setObjectName(QStringLiteral("r9D13SlaveRxOffsetSpin"));
    slaveRxOffsetSpin_->setRange(0, 255);
    slaveRxOffsetSpin_->setPrefix(QStringLiteral("0x"));
    slaveRxOffsetSpin_->setDisplayIntegerBase(16);

    slaveRxLenSpin_ = new QSpinBox(rxGroup);
    slaveRxLenSpin_->setObjectName(QStringLiteral("r9D13SlaveRxLenSpin"));
    slaveRxLenSpin_->setRange(1, 32);
    slaveRxLenSpin_->setValue(16);

    slaveRxOutputEdit_ = new QLineEdit(rxGroup);
    slaveRxOutputEdit_->setObjectName(QStringLiteral("r9D13SlaveRxOutputEdit"));
    slaveRxOutputEdit_->setReadOnly(true);

    slaveRxReadBtn_ = new QPushButton(QStringLiteral("Read RX Chunk (0x2A)"), rxGroup);
    slaveRxReadBtn_->setObjectName(QStringLiteral("r9D13SlaveRxReadBtn"));
    slaveRxRead256Btn_ = new QPushButton(QStringLiteral("Read Full 256-B RX Grid"), rxGroup);
    slaveRxRead256Btn_->setObjectName(QStringLiteral("r9D13SlaveRxRead256Btn"));
    slavePollEventsBtn_ = new QPushButton(QStringLiteral("Poll Slave Events"), rxGroup);
    slavePollEventsBtn_->setObjectName(QStringLiteral("r9D13SlavePollEventsBtn"));

    rxGrid->addWidget(new QLabel(QStringLiteral("RX Offset:"), rxGroup), 0, 0);
    rxGrid->addWidget(slaveRxOffsetSpin_, 0, 1);
    rxGrid->addWidget(new QLabel(QStringLiteral("Len:"), rxGroup), 0, 2);
    rxGrid->addWidget(slaveRxLenSpin_, 0, 3);
    rxGrid->addWidget(slaveRxReadBtn_, 0, 4);
    rxGrid->addWidget(slaveRxRead256Btn_, 0, 5);
    rxGrid->addWidget(slavePollEventsBtn_, 0, 6);
    rxGrid->addWidget(new QLabel(QStringLiteral("RX Bytes (hex):"), rxGroup), 1, 0);
    rxGrid->addWidget(slaveRxOutputEdit_, 1, 1, 1, 6);
    root->addWidget(rxGroup);

    // Slave Status Group (`slave-status`)
    auto *stGroup = new QGroupBox(QStringLiteral("Slave Live & Offline 16-Byte Status (slave-status -- 22 Fields)"), tab);
    stGroup->setObjectName(QStringLiteral("r9D13SlaveStatusGroup"));
    auto *stLayout = new QVBoxLayout(stGroup);

    auto *stBar = new QHBoxLayout();
    slaveReadStatusBtn_ = new QPushButton(QStringLiteral("Read Live Status (0x28)"), stGroup);
    slaveReadStatusBtn_->setObjectName(QStringLiteral("r9D13SlaveReadStatusBtn"));
    slaveOfflineStatusHexEdit_ = new QLineEdit(stGroup);
    slaveOfflineStatusHexEdit_->setObjectName(QStringLiteral("r9D13SlaveOfflineStatusHexEdit"));
    slaveOfflineStatusHexEdit_->setPlaceholderText(QStringLiteral("16-byte status hex (offline decode), e.g. C5 00 10 24 ..."));
    slaveDecodeStatusBtn_ = new QPushButton(QStringLiteral("Decode Offline 16-B Status"), stGroup);
    slaveDecodeStatusBtn_->setObjectName(QStringLiteral("r9D13SlaveDecodeStatusBtn"));
    stBar->addWidget(slaveReadStatusBtn_);
    stBar->addWidget(slaveOfflineStatusHexEdit_, 1);
    stBar->addWidget(slaveDecodeStatusBtn_);
    stLayout->addLayout(stBar);

    slaveStatusTable_ = new QTableWidget(0, 2, stGroup);
    slaveStatusTable_->setObjectName(QStringLiteral("r9D13SlaveStatusTable"));
    slaveStatusTable_->setHorizontalHeaderLabels(QStringList() << QStringLiteral("Field") << QStringLiteral("Value"));
    slaveStatusTable_->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    slaveStatusTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    slaveStatusTable_->setMinimumHeight(200);
    stLayout->addWidget(slaveStatusTable_);
    root->addWidget(stGroup, 1);

    scroll->setWidget(tab);

    connect(slaveCfgBtn_, &QPushButton::clicked, this, [this]() { (void)runSlaveConfigure(); });
    connect(slaveInitCfgBtn_, &QPushButton::clicked, this, [this]() { (void)runSlaveInitConfig(); });
    connect(slaveHotJoinBtn_, &QPushButton::clicked, this, [this]() {
        (void)runSlaveHotJoin(slaveHotJoinCheck_->isChecked());
    });
    connect(slaveReqMasterBtn_, &QPushButton::clicked, this, [this]() { (void)runSlaveRequestMastership(); });
    connect(slaveSwitchMasterBtn_, &QPushButton::clicked, this, [this]() { (void)beginSlaveSwitchToMaster(); });
    connect(slaveReadStatusBtn_, &QPushButton::clicked, this, [this]() { (void)readLiveSlaveStatus(); });
    connect(slaveDecodeStatusBtn_, &QPushButton::clicked, this, [this]() {
        (void)decodeOfflineSlaveStatusHex(slaveOfflineStatusHexEdit_->text());
    });
    connect(slaveTxPreviewBtn_, &QPushButton::clicked, this, [this]() { (void)previewSlaveTxFrame(); });
    connect(slaveTxWriteBtn_, &QPushButton::clicked, this, [this]() { (void)executeSlaveTxChunk(); });
    connect(slaveTxWrite256Btn_, &QPushButton::clicked, this, [this]() { (void)executeSlaveWriteFullTx256(); });
    connect(slaveRxReadBtn_, &QPushButton::clicked, this, [this]() { (void)readSlaveRxChunk(); });
    connect(slaveRxRead256Btn_, &QPushButton::clicked, this, [this]() { (void)readSlaveFullRx256(); });
    connect(slavePollEventsBtn_, &QPushButton::clicked, this, [this]() { (void)pollSlaveEventsOnce(); });

    return scroll;
}

QWidget *R9D13I3cSuitePanel::buildGridTab() {
    auto *tab = new QWidget(this);
    tab->setObjectName(QStringLiteral("r9D13GridTab"));
    auto *root = new QVBoxLayout(tab);
    root->setSpacing(6);

    auto *topRow = new QHBoxLayout();
    gridBufferCombo_ = new QComboBox(tab);
    gridBufferCombo_->setObjectName(QStringLiteral("r9D13GridBufferCombo"));
    gridBufferCombo_->addItem(QStringLiteral("Master Wr Payload (64 B)"));
    gridBufferCombo_->addItem(QStringLiteral("Master Rd Payload (64 B)"));
    gridBufferCombo_->addItem(QStringLiteral("Slave TX Buffer (256 B)"));
    gridBufferCombo_->addItem(QStringLiteral("Slave RX Buffer (256 B)"));

    gridViewModeCombo_ = new QComboBox(tab);
    gridViewModeCombo_->setObjectName(QStringLiteral("r9D13GridViewModeCombo"));
    gridViewModeCombo_->addItem(QStringLiteral("Byte (8-bit LE)"));
    gridViewModeCombo_->addItem(QStringLiteral("Word (16-bit LE)"));
    gridViewModeCombo_->addItem(QStringLiteral("Dword (32-bit LE)"));

    gridImportCsvBtn_ = new QPushButton(QStringLiteral("Import CSV"), tab);
    gridImportCsvBtn_->setObjectName(QStringLiteral("r9D13GridImportCsvBtn"));
    gridExportCsvBtn_ = new QPushButton(QStringLiteral("Export CSV"), tab);
    gridExportCsvBtn_->setObjectName(QStringLiteral("r9D13GridExportCsvBtn"));
    gridImportJsonBtn_ = new QPushButton(QStringLiteral("Import JSON"), tab);
    gridImportJsonBtn_->setObjectName(QStringLiteral("r9D13GridImportJsonBtn"));
    gridExportJsonBtn_ = new QPushButton(QStringLiteral("Export JSON"), tab);
    gridExportJsonBtn_->setObjectName(QStringLiteral("r9D13GridExportJsonBtn"));

    topRow->addWidget(new QLabel(QStringLiteral("Buffer:"), tab));
    topRow->addWidget(gridBufferCombo_);
    topRow->addWidget(new QLabel(QStringLiteral("View:"), tab));
    topRow->addWidget(gridViewModeCombo_);
    topRow->addStretch(1);
    topRow->addWidget(gridImportCsvBtn_);
    topRow->addWidget(gridExportCsvBtn_);
    topRow->addWidget(gridImportJsonBtn_);
    topRow->addWidget(gridExportJsonBtn_);
    root->addLayout(topRow);

    auto *formulaRow = new QHBoxLayout();
    gridCellCoordLabel_ = new QLabel(QStringLiteral("A1 (R0C0)"), tab);
    gridCellCoordLabel_->setObjectName(QStringLiteral("r9D13GridCellCoordLabel"));
    gridCellCoordLabel_->setMinimumWidth(96);

    gridFormulaEdit_ = new QLineEdit(tab);
    gridFormulaEdit_->setObjectName(QStringLiteral("r9D13GridFormulaEdit"));
    gridFormulaEdit_->setPlaceholderText(QStringLiteral("Hex value (e.g. A5) or formula (e.g. =SUM(A1:D1), =XOR(A1:C1), =A1*2+0x10)"));

    gridFormulaApplyBtn_ = new QPushButton(QStringLiteral("Set Cell / Formula"), tab);
    gridFormulaApplyBtn_->setObjectName(QStringLiteral("r9D13GridFormulaApplyBtn"));
    gridRecalcBtn_ = new QPushButton(QStringLiteral("Recalculate"), tab);
    gridRecalcBtn_->setObjectName(QStringLiteral("r9D13GridRecalcBtn"));

    formulaRow->addWidget(new QLabel(QStringLiteral("Cell:"), tab));
    formulaRow->addWidget(gridCellCoordLabel_);
    formulaRow->addWidget(gridFormulaEdit_, 1);
    formulaRow->addWidget(gridFormulaApplyBtn_);
    formulaRow->addWidget(gridRecalcBtn_);
    root->addLayout(formulaRow);

    auto *rawRow = new QHBoxLayout();
    gridRawHexEdit_ = new QLineEdit(tab);
    gridRawHexEdit_->setObjectName(QStringLiteral("r9D13GridRawHexEdit"));
    gridRawHexEdit_->setPlaceholderText(QStringLiteral("Raw hex bytes to load into active grid (e.g. 01 02 03 04)"));
    gridLoadHexBtn_ = new QPushButton(QStringLiteral("Load Hex"), tab);
    gridLoadHexBtn_->setObjectName(QStringLiteral("r9D13GridLoadHexBtn"));
    gridDumpHexBtn_ = new QPushButton(QStringLiteral("Dump Hex"), tab);
    gridDumpHexBtn_->setObjectName(QStringLiteral("r9D13GridDumpHexBtn"));

    rawRow->addWidget(new QLabel(QStringLiteral("Raw Bytes:"), tab));
    rawRow->addWidget(gridRawHexEdit_, 1);
    rawRow->addWidget(gridLoadHexBtn_);
    rawRow->addWidget(gridDumpHexBtn_);
    root->addLayout(rawRow);

    gridTable_ = new QTableWidget(4, 16, tab);
    gridTable_->setObjectName(QStringLiteral("r9D13GridTable"));
    gridTable_->setSelectionMode(QAbstractItemView::SingleSelection);
    root->addWidget(gridTable_, 1);

    connect(gridBufferCombo_,
            static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D13I3cSuitePanel::onGridBufferChanged);
    connect(gridViewModeCombo_,
            static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D13I3cSuitePanel::onGridViewModeChanged);
    connect(gridTable_, &QTableWidget::cellChanged,
            this, &R9D13I3cSuitePanel::onGridCellChanged);
    connect(gridTable_, &QTableWidget::currentCellChanged, this,
            [this](int row, int col, int, int) { onGridCellSelected(row, col); });
    connect(gridFormulaApplyBtn_, &QPushButton::clicked,
            this, &R9D13I3cSuitePanel::onGridFormulaApplyClicked);
    connect(gridFormulaEdit_, &QLineEdit::returnPressed,
            this, &R9D13I3cSuitePanel::onGridFormulaApplyClicked);
    connect(gridRecalcBtn_, &QPushButton::clicked, this, [this]() { recalculateGridFormulas(); });
    connect(gridLoadHexBtn_, &QPushButton::clicked, this, [this]() {
        (void)loadGridHexBytes(gridRawHexEdit_->text());
    });
    connect(gridDumpHexBtn_, &QPushButton::clicked, this, [this]() {
        gridRawHexEdit_->setText(dumpGridHexBytes());
        setBanner(QStringLiteral("Dumped active register grid raw bytes."), false);
    });
    connect(gridImportCsvBtn_, &QPushButton::clicked, this, [this]() { (void)importGridFromCsvFile(); });
    connect(gridExportCsvBtn_, &QPushButton::clicked, this, [this]() { (void)exportGridToCsvFile(); });
    connect(gridImportJsonBtn_, &QPushButton::clicked, this, [this]() { (void)importGridFromJsonFile(); });
    connect(gridExportJsonBtn_, &QPushButton::clicked, this, [this]() { (void)exportGridToJsonFile(); });

    return tab;
}

QWidget *R9D13I3cSuitePanel::buildDecoderTab() {
    auto *scroll = new QScrollArea(this);
    scroll->setObjectName(QStringLiteral("r9D13DecoderTabScroll"));
    scroll->setWidgetResizable(true);
    auto *tab = new QWidget(scroll);
    tab->setObjectName(QStringLiteral("r9D13DecoderTab"));
    auto *root = new QVBoxLayout(tab);
    root->setSpacing(6);

    // 1. Error Mask Decoder (`decode-error`)
    auto *errGroup = new QGroupBox(QStringLiteral("HAL_I3C Error Mask Decoder (decode-error -- 24 STM32 Codes, S10-B7 Safe/Faithful)"), tab);
    errGroup->setObjectName(QStringLiteral("r9D13ErrorDecoderGroup"));
    auto *errLayout = new QVBoxLayout(errGroup);

    auto *errTop = new QHBoxLayout();
    errMaskEdit_ = new QLineEdit(QStringLiteral("0x00200010"), errGroup);
    errMaskEdit_->setObjectName(QStringLiteral("r9D13ErrMaskEdit"));
    errDecodeBtn_ = new QPushButton(QStringLiteral("Decode Error Mask"), errGroup);
    errDecodeBtn_->setObjectName(QStringLiteral("r9D13ErrDecodeBtn"));
    errTop->addWidget(new QLabel(QStringLiteral("Error Mask (32-bit hex):"), errGroup));
    errTop->addWidget(errMaskEdit_, 1);
    errTop->addWidget(errDecodeBtn_);
    errLayout->addLayout(errTop);

    errResultEdit_ = new QPlainTextEdit(errGroup);
    errResultEdit_->setObjectName(QStringLiteral("r9D13ErrResultEdit"));
    errResultEdit_->setReadOnly(true);
    errResultEdit_->setMaximumHeight(90);
    errLayout->addWidget(errResultEdit_);

    errRefTable_ = new QTableWidget(0, 3, errGroup);
    errRefTable_->setObjectName(QStringLiteral("r9D13ErrRefTable"));
    errRefTable_->setHorizontalHeaderLabels(
        QStringList() << QStringLiteral("Code / Mask") << QStringLiteral("Kind") << QStringLiteral("Clean Message"));
    errRefTable_->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    errRefTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    errRefTable_->setMaximumHeight(130);
    errLayout->addWidget(errRefTable_);
    root->addWidget(errGroup);

    // 2. ENTDAA Descriptor Decoder (`decode-entdaa`)
    auto *entGroup = new QGroupBox(QStringLiteral("ENTDAA Slave Descriptor Decoder (decode-entdaa -- Opcode 0x1E, S10-B7 Fix)"), tab);
    entGroup->setObjectName(QStringLiteral("r9D13EntdaaDecoderGroup"));
    auto *entLayout = new QVBoxLayout(entGroup);

    auto *entTop = new QHBoxLayout();
    entdaaHexEdit_ = new QLineEdit(entGroup);
    entdaaHexEdit_->setObjectName(QStringLiteral("r9D13EntdaaHexEdit"));
    entdaaHexEdit_->setPlaceholderText(QStringLiteral("64-byte ENTDAA frame hex OR 18-byte payload [11..28] hex"));
    entdaaSampleBtn_ = new QPushButton(QStringLiteral("Load Sample"), entGroup);
    entdaaSampleBtn_->setObjectName(QStringLiteral("r9D13EntdaaSampleBtn"));
    entdaaDecodeBtn_ = new QPushButton(QStringLiteral("Decode ENTDAA"), entGroup);
    entdaaDecodeBtn_->setObjectName(QStringLiteral("r9D13EntdaaDecodeBtn"));
    entTop->addWidget(entdaaHexEdit_, 1);
    entTop->addWidget(entdaaSampleBtn_);
    entTop->addWidget(entdaaDecodeBtn_);
    entLayout->addLayout(entTop);

    entdaaTable_ = new QTableWidget(0, 2, entGroup);
    entdaaTable_->setObjectName(QStringLiteral("r9D13EntdaaTable"));
    entdaaTable_->setHorizontalHeaderLabels(QStringList() << QStringLiteral("Descriptor Field") << QStringLiteral("Value"));
    entdaaTable_->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    entdaaTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    entdaaTable_->setMinimumHeight(140);
    entLayout->addWidget(entdaaTable_);

    entdaaLogEdit_ = new QPlainTextEdit(entGroup);
    entdaaLogEdit_->setObjectName(QStringLiteral("r9D13EntdaaLogEdit"));
    entdaaLogEdit_->setReadOnly(true);
    entdaaLogEdit_->setMaximumHeight(76);
    entLayout->addWidget(entdaaLogEdit_);
    root->addWidget(entGroup);

    // 3. Raw 64-Byte RX Frame Analyzer ("arb" / "mes" S10-B6 bounded decode)
    auto *rawGroup = new QGroupBox(QStringLiteral("Raw 64-Byte RX Frame Decoder (\"arb\" / \"mes\" -- S10-B6 Safe)"), tab);
    rawGroup->setObjectName(QStringLiteral("r9D13RawRxGroup"));
    auto *rawLayout = new QVBoxLayout(rawGroup);

    auto *rawTop = new QHBoxLayout();
    rawRxFrameEdit_ = new QLineEdit(rawGroup);
    rawRxFrameEdit_->setObjectName(QStringLiteral("r9D13RawRxFrameEdit"));
    rawRxFrameEdit_->setPlaceholderText(QStringLiteral("Up to 64 hex bytes (e.g. 6D 65 73 20 4F 4B ...)"));
    rawRxDecodeBtn_ = new QPushButton(QStringLiteral("Decode 64-B RX Frame"), rawGroup);
    rawRxDecodeBtn_->setObjectName(QStringLiteral("r9D13RawRxDecodeBtn"));
    rawTop->addWidget(rawRxFrameEdit_, 1);
    rawTop->addWidget(rawRxDecodeBtn_);
    rawLayout->addLayout(rawTop);

    rawRxResultEdit_ = new QPlainTextEdit(rawGroup);
    rawRxResultEdit_->setObjectName(QStringLiteral("r9D13RawRxResultEdit"));
    rawRxResultEdit_->setReadOnly(true);
    rawRxResultEdit_->setMaximumHeight(76);
    rawLayout->addWidget(rawRxResultEdit_);
    root->addWidget(rawGroup);

    scroll->setWidget(tab);

    connect(errDecodeBtn_, &QPushButton::clicked, this, [this]() {
        (void)decodeErrorMaskHex(errMaskEdit_->text());
    });
    connect(entdaaSampleBtn_, &QPushButton::clicked, this, [this]() {
        const core::R8I3cFrame64 sample = buildSampleEntdaaFrame();
        entdaaHexEdit_->setText(formatBytesSpacedHex(sample.data(), sample.size()));
        (void)decodeEntdaaHex(entdaaHexEdit_->text());
    });
    connect(entdaaDecodeBtn_, &QPushButton::clicked, this, [this]() {
        (void)decodeEntdaaHex(entdaaHexEdit_->text());
    });
    connect(rawRxDecodeBtn_, &QPushButton::clicked, this, [this]() {
        (void)decodeRawRxFrameHex(rawRxFrameEdit_->text());
    });

    return scroll;
}

// ============================================================================
// Live Controller Lifecycle & Confirmation Gate
// ============================================================================

bool R9D13I3cSuitePanel::ensureLiveControllers(QString *reasonOut) {
    if (reasonOut) reasonOut->clear();
    if (!ctx_.transports.i3cUart) {
        if (reasonOut) *reasonOut = QStringLiteral("No I3C UART transport bound in R9PanelLiveContext");
        return false;
    }
    if (!uartSession_) {
        uartSession_.reset(new core::R8I3cUartSession(*ctx_.transports.i3cUart, protocolMode_));
    }
    if (!masterCtrl_) {
        masterCtrl_.reset(new core::R8I3cMasterController(*uartSession_, activeKit_, protocolMode_));
        masterCtrl_->setAckWaitBudget(maxAckWaitUs_, ackPollDelayUs_);
    }
    if (!slaveCtrl_) {
        slaveCtrl_.reset(new core::R8I3cSlaveController(*uartSession_, activeKit_, protocolMode_));
        slaveCtrl_->setAckWaitBudget(maxAckWaitUs_, ackPollDelayUs_);
    }
    return true;
}

void R9D13I3cSuitePanel::teardownLiveControllers() {
    masterCtrl_.reset();
    slaveCtrl_.reset();
    if (uartSession_) {
        uartSession_->close();
        uartSession_.reset();
    }
}

void R9D13I3cSuitePanel::recreateControllersKeepingSession() {
    masterCtrl_.reset();
    slaveCtrl_.reset();
    if (uartSession_) {
        masterCtrl_.reset(new core::R8I3cMasterController(*uartSession_, activeKit_, protocolMode_));
        masterCtrl_->setAckWaitBudget(maxAckWaitUs_, ackPollDelayUs_);
        slaveCtrl_.reset(new core::R8I3cSlaveController(*uartSession_, activeKit_, protocolMode_));
        slaveCtrl_->setAckWaitBudget(maxAckWaitUs_, ackPollDelayUs_);
    }
}

bool R9D13I3cSuitePanel::confirmBusWrite(const QString &actionTitle, const QString &details) {
    const bool ok = r9ConfirmHardwareWrite(
        this,
        actionTitle,
        details,
        suppressDialogs_,
        defaultConfirmWhenSuppressed_,
        confirmHook_);
    if (!ok) {
        lastError_ = -ECANCELED;
        setBanner(QStringLiteral("Cancelled by user: ") + actionTitle, false);
        appendLog(QStringLiteral("[GATE] Write cancelled: ") + actionTitle);
    }
    return ok;
}

void R9D13I3cSuitePanel::setBanner(const QString &text, bool isError) {
    r9SetStatusBanner(statusBanner_, text, isError);
}

void R9D13I3cSuitePanel::appendLog(const QString &line) {
    if (!busLogEdit_ || line.isEmpty()) return;
    busLogEdit_->appendPlainText(line);
}

void R9D13I3cSuitePanel::updateConnectionLabels() {
    if (!connStateLabel_) return;
    QStringList parts;
    if (isUartConnected()) {
        parts.push_back(QStringLiteral("UART: Connected (") +
                        QString::fromStdString(uartSession_->devicePath()) + QStringLiteral(")"));
    } else if (ctx_.transports.i3cUart) {
        parts.push_back(QStringLiteral("UART: Bound (Disconnected)"));
    } else {
        parts.push_back(QStringLiteral("UART: Offline"));
    }
    parts.push_back(ctx_.transports.i2cDev ? QStringLiteral("I2C-Dev: Bound")
                                           : QStringLiteral("I2C-Dev: Offline"));
    connStateLabel_->setText(parts.join(QStringLiteral(" | ")));
}

// ============================================================================
// 1. UART Transport & Monitor
// ============================================================================

int R9D13I3cSuitePanel::scanUartDevices() {
    if (!ctx_.transports.i3cUart) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("UART scan failed: no I3C UART transport bound."), true);
        return lastError_;
    }
    const std::vector<core::R8UsbSerialDevice> devs = ctx_.transports.i3cUart->enumerateDevices();
    if (uartDeviceCombo_) {
        uartDeviceCombo_->clear();
        for (std::size_t i = 0u; i < devs.size(); ++i) {
            const QString label = QString::fromStdString(devs[i].devPath) +
                                  QStringLiteral(" [") +
                                  QString::fromStdString(devs[i].vendorId) +
                                  QStringLiteral(":") +
                                  QString::fromStdString(devs[i].productId) +
                                  QStringLiteral("]");
            uartDeviceCombo_->addItem(label, QString::fromStdString(devs[i].devPath));
        }
    }
    lastError_ = 0;
    const QString msg = QStringLiteral("Scanned ") + QString::number(static_cast<int>(devs.size())) +
                        QStringLiteral(" USB serial device(s).");
    setBanner(msg, false);
    appendLog(QStringLiteral("[UART] ") + msg);
    return 0;
}

int R9D13I3cSuitePanel::connectUart() {
    QString reason;
    if (!ensureLiveControllers(&reason)) {
        lastError_ = -ENODEV;
        setBanner(reason, true);
        return lastError_;
    }
    const std::string vid = uartVidEdit_ ? uartVidEdit_->text().trimmed().toStdString()
                                         : std::string(core::R8I3cUartTransport::kStm32VendorId);
    const std::string pid = uartPidEdit_ ? uartPidEdit_->text().trimmed().toStdString()
                                         : std::string(core::R8I3cUartTransport::kStm32ProductId);
    const std::uint32_t baud = uartBaudSpin_ ? static_cast<std::uint32_t>(uartBaudSpin_->value())
                                             : core::R8I3cUartTransport::kBaudRate;
    const std::uint32_t timeoutMs = uartTimeoutSpin_ ? static_cast<std::uint32_t>(uartTimeoutSpin_->value())
                                                     : core::R8I3cUartTransport::kDefaultTimeoutMs;

    const core::R8I3cUartOpenResult res = uartSession_->openMatchingStm32(vid, pid, baud, timeoutMs);
    lastError_ = res.error;
    updateConnectionLabels();
    if (res.error != 0) {
        const QString msg = QStringLiteral("UART connect failed: ") + errnoLabel(res.error) +
                            (res.logLine.empty() ? QString()
                                                 : QStringLiteral(" -- ") +
                                                       QString::fromStdString(res.logLine).trimmed());
        setBanner(msg, true);
        appendLog(QStringLiteral("[UART] ") + msg);
        return res.error;
    }

    const QString msg = QStringLiteral("Connected to ") +
                        QString::fromStdString(res.matchedDevPath) +
                        QStringLiteral(" @ ") + QString::number(res.configuredBaud) +
                        QStringLiteral(" baud (VTIME=") + QString::number(res.vtimeDeciseconds) +
                        QStringLiteral(")");
    setBanner(msg, false);
    appendLog(QStringLiteral("[UART] ") + msg);
    return 0;
}

void R9D13I3cSuitePanel::disconnectUart() {
    if (monitorTimer_ && monitorTimer_->isActive()) {
        monitorTimer_->stop();
    }
    if (monitorEnableCheck_ && monitorEnableCheck_->isChecked()) {
        monitorEnableCheck_->setChecked(false);
    }
    if (uartSession_) {
        uartSession_->close();
    }
    updateConnectionLabels();
    setBanner(QStringLiteral("UART disconnected."), false);
}

void R9D13I3cSuitePanel::setMonitorPollingEnabled(bool enabled) {
    if (!monitorTimer_) return;
    if (enabled) {
        if (!isUartConnected()) {
            if (monitorEnableCheck_) monitorEnableCheck_->setChecked(false);
            setBanner(QStringLiteral("Cannot start 500 ms monitor: UART not connected."), true);
            return;
        }
        monitorTimer_->start();
        setBanner(QStringLiteral("500 ms monitor polling started."), false);
    } else {
        monitorTimer_->stop();
        setBanner(QStringLiteral("500 ms monitor polling stopped."), false);
    }
}

void R9D13I3cSuitePanel::stepMonitorOnce() {
    if (!isUartConnected() || !masterCtrl_ || !slaveCtrl_) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("Poll step skipped: UART not connected."), true);
        return;
    }
    if (activeKit_.isMaster != 0u) {
        const core::R8I3cMasterEventSummary sum = masterCtrl_->monitorTick();
        applyMasterEventSummary(sum);
    } else {
        (void)slaveCtrl_->pollReceiveStep();
        const core::R8I3cSlaveEventSummary sum = slaveCtrl_->processPendingEvents();
        applySlaveEventSummary(sum);
    }
    updateConnectionLabels();
}

void R9D13I3cSuitePanel::onMonitorTimeout() {
    if (!isUartConnected()) {
        setMonitorPollingEnabled(false);
        return;
    }
    stepMonitorOnce();
}

void R9D13I3cSuitePanel::onProtocolModeChanged(int index) {
    protocolMode_ = (index == 1) ? core::R84S10Mode::FaithfulElfReplay
                                 : core::R84S10Mode::SafeHardwareWrite;
    recreateControllersKeepingSession();
    setBanner(QStringLiteral("Protocol mode set to ") +
                  (protocolMode_ == core::R84S10Mode::SafeHardwareWrite
                       ? QStringLiteral("SafeHardwareWrite")
                       : QStringLiteral("FaithfulElfReplay")),
              false);
}

// ============================================================================
// 2. Wizard (`wizard`)
// ============================================================================

void R9D13I3cSuitePanel::resetWizard(core::R8I3cWizardKind kind) {
    wizardSession_.reset(new core::R8I3cWizardSession(kind, activeKit_));
    wizardSession_->show();
    updatingWizardUi_ = true;
    if (wizKindCombo_) {
        const int idx = (kind == core::R8I3cWizardKind::MasterOnly)
                            ? 1
                            : ((kind == core::R8I3cWizardKind::SlaveOnly) ? 2 : 0);
        wizKindCombo_->setCurrentIndex(idx);
    }
    updatingWizardUi_ = false;
    syncUiFromWizard();
    setBanner(QStringLiteral("I3C Wizard reset."), false);
}

core::R8I3cWizardPageId R9D13I3cSuitePanel::advanceWizard() {
    if (!wizardSession_) resetWizard(core::R8I3cWizardKind::Full);
    captureWizardUiIntoKit();
    const core::R8I3cWizardPageId nextPage = wizardSession_->advance();
    if (wizardSession_->isFinished()) {
        activeKit_ = wizardSession_->kit();
    }
    syncUiFromWizard();
    setBanner(QStringLiteral("Wizard advanced to page ") +
                  QString::number(static_cast<int>(nextPage)) +
                  QStringLiteral(" (target: ") + launchTargetName(wizardSession_->launchTarget()) +
                  QStringLiteral(")"),
              false);
    return nextPage;
}

void R9D13I3cSuitePanel::completeWizard() {
    if (!wizardSession_) resetWizard(core::R8I3cWizardKind::Full);
    captureWizardUiIntoKit();
    for (unsigned guard = 0u; guard < 8u && !wizardSession_->isFinished(); ++guard) {
        (void)wizardSession_->advance();
    }
    activeKit_ = wizardSession_->kit();
    syncUiFromWizard();
    setBanner(QStringLiteral("Wizard completed: path=") + formatPagePath(wizardSession_->visitedPages()) +
                  QStringLiteral(", launch=") + launchTargetName(wizardSession_->launchTarget()),
              false);
}

void R9D13I3cSuitePanel::cancelWizard() {
    if (!wizardSession_) return;
    wizardSession_->cancel();
    syncUiFromWizard();
    setBanner(QStringLiteral("Wizard cancelled (launch target: none)."), false);
}

void R9D13I3cSuitePanel::applyWizardKitToControllers() {
    captureWizardUiIntoKit();
    if (wizardSession_) {
        activeKit_ = wizardSession_->kit();
    }
    lastMasterBusChar_.maxWrLen = activeKit_.maxWrLen;
    lastMasterBusChar_.maxRdLen = activeKit_.maxRdLen;
    lastMasterBusChar_.staticAddrStart = activeKit_.staticAddrStart7();
    lastMasterBusChar_.staticAddrEnd = activeKit_.staticAddrEnd7();
    lastMasterBusChar_.hjPolicy = activeKit_.hotJoinPolicy();
    lastMasterBusChar_.reqMasterPolicy = activeKit_.reqMasterPolicy();
    lastMasterBusChar_.ibiPolicy = activeKit_.ibiPolicy();
    lastMasterBusChar_.bcr = activeKit_.masterBcr;
    lastMasterBusChar_.dcr = activeKit_.masterDcrIndex;
    recreateControllersKeepingSession();
    updateMasterBusReadout();
    updateWizardSummaryText();
    setBanner(QStringLiteral("Applied 0x98-byte i3c_selection_kit to Master/Slave controllers."), false);
}

QString R9D13I3cSuitePanel::exportWizardKitJson() const {
    const core::R8I3cSelectionKit &k = wizardSession_ ? wizardSession_->kit() : activeKit_;
    const std::array<std::uint8_t, core::R8I3cSelectionKit::kRawStructBytes> raw = k.serializeTo0x98();
    QJsonObject obj;
    obj.insert(QStringLiteral("page_path"),
               wizardSession_ ? formatPagePath(wizardSession_->visitedPages()) : QString());
    obj.insert(QStringLiteral("launch_target"),
               wizardSession_ ? launchTargetName(wizardSession_->launchTarget()) : QStringLiteral("none"));
    obj.insert(QStringLiteral("is_master"), k.isMaster != 0u);
    obj.insert(QStringLiteral("clean_bus_init"), k.cleanBusInit != 0u);
    obj.insert(QStringLiteral("static_addr_start_7bit"), QStringLiteral("0x") + hexU8(k.staticAddrStart7()));
    obj.insert(QStringLiteral("static_addr_end_7bit"), QStringLiteral("0x") + hexU8(k.staticAddrEnd7()));
    obj.insert(QStringLiteral("policy_bits"), QStringLiteral("0x") + hexU8(k.policyBits));
    obj.insert(QStringLiteral("master_bcr"), QStringLiteral("0x") + hexU8(k.masterBcr));
    obj.insert(QStringLiteral("master_dcr_index"), static_cast<int>(k.masterDcrIndex));
    obj.insert(QStringLiteral("impersonate_en"), k.impersonateEn != 0u);
    obj.insert(QStringLiteral("impersonate_dyn_addr"), QStringLiteral("0x") + hexU8(k.impersonateDynAddr));
    obj.insert(QStringLiteral("raw_0x98_hex"), formatBytesSpacedHex(raw.data(), raw.size()));
    return QString::fromUtf8(QJsonDocument(obj).toJson(QJsonDocument::Indented));
}

void R9D13I3cSuitePanel::onWizardKindChanged(int index) {
    if (updatingWizardUi_) return;
    core::R8I3cWizardKind kind = core::R8I3cWizardKind::Full;
    if (index == 1) kind = core::R8I3cWizardKind::MasterOnly;
    else if (index == 2) kind = core::R8I3cWizardKind::SlaveOnly;
    resetWizard(kind);
}

void R9D13I3cSuitePanel::onWizardRoleToggled() {
    if (updatingWizardUi_ || !wizardSession_) return;
    wizardSession_->chooseRole(wizMasterRadio_ && wizMasterRadio_->isChecked());
    updateWizardSummaryText();
}

void R9D13I3cSuitePanel::syncUiFromWizard() {
    if (!wizardSession_) return;
    updatingWizardUi_ = true;
    const core::R8I3cSelectionKit &k = wizardSession_->kit();

    if (wizMasterRadio_ && wizSlaveRadio_) {
        wizMasterRadio_->setChecked(k.isMaster != 0u);
        wizSlaveRadio_->setChecked(k.isMaster == 0u);
    }
    if (wizStaticStartEdit_) wizStaticStartEdit_->setText(hexU8(k.staticAddrStart7()));
    if (wizStaticEndEdit_) wizStaticEndEdit_->setText(hexU8(k.staticAddrEnd7()));
    if (wizHjPolicyCombo_) wizHjPolicyCombo_->setCurrentIndex(static_cast<int>(k.hotJoinPolicy()));
    if (wizReqMasterPolicyCombo_) wizReqMasterPolicyCombo_->setCurrentIndex(static_cast<int>(k.reqMasterPolicy()));
    if (wizIbiPolicyCombo_) wizIbiPolicyCombo_->setCurrentIndex(static_cast<int>(k.ibiPolicy()));
    if (wizMasterBcrEdit_) wizMasterBcrEdit_->setText(hexU8(k.masterBcr));
    if (wizMasterDcrCombo_ && k.masterDcrIndex < static_cast<std::uint32_t>(wizMasterDcrCombo_->count())) {
        wizMasterDcrCombo_->setCurrentIndex(static_cast<int>(k.masterDcrIndex));
    }
    if (wizMasterStaticAddrEdit_) wizMasterStaticAddrEdit_->setText(hexU8(k.masterStaticAddr));
    if (wizEditorialRevCheck_) wizEditorialRevCheck_->setChecked(k.editorialRevGe11());
    if (wizMinorVerSpin_) wizMinorVerSpin_->setValue(static_cast<int>(k.minorVersion()));
    if (wizMaxWrSpin_) wizMaxWrSpin_->setValue(static_cast<int>(k.maxWrLen));
    if (wizMaxRdSpin_) wizMaxRdSpin_->setValue(static_cast<int>(k.maxRdLen));
    if (wizIbiLenSpin_) wizIbiLenSpin_->setValue(static_cast<int>(k.ibiLen));
    if (wizSyncUnitCombo_ && k.syncTimeUnitPlus1 >= 1u &&
        k.syncTimeUnitPlus1 <= static_cast<std::uint32_t>(wizSyncUnitCombo_->count())) {
        wizSyncUnitCombo_->setCurrentIndex(static_cast<int>(k.syncTimeUnitPlus1 - 1u));
    }
    if (wizSyncDelaySpin_) wizSyncDelaySpin_->setValue(static_cast<int>(k.syncTimeDelay));
    if (wizRepPeriodSpin_) wizRepPeriodSpin_->setValue(static_cast<int>(k.repPeriod));
    if (wizXsyncOdrCombo_ && k.xsyncOdrPlus1 >= 1u &&
        k.xsyncOdrPlus1 <= static_cast<std::uint32_t>(wizXsyncOdrCombo_->count())) {
        wizXsyncOdrCombo_->setCurrentIndex(static_cast<int>(k.xsyncOdrPlus1 - 1u));
    }
    if (wizAllowIbiCheck_) wizAllowIbiCheck_->setChecked((k.allowFlags & 0x01u) != 0u);
    if (wizAllowReqMasterCheck_) wizAllowReqMasterCheck_->setChecked((k.allowFlags & 0x02u) != 0u);
    if (wizAllowHjCheck_) wizAllowHjCheck_->setChecked((k.allowFlags & 0x08u) != 0u);
    if (wizSpikeFilterCheck_) wizSpikeFilterCheck_->setChecked(k.spikeFilter != 0u);
    if (wizCleanBusInitCheck_) wizCleanBusInitCheck_->setChecked(k.cleanBusInit != 0u);

    if (wizSlaveStaticAddrEdit_) wizSlaveStaticAddrEdit_->setText(hexU8(k.slaveConfigBlock[1]));
    if (wizSlaveHdrDdrCheck_) wizSlaveHdrDdrCheck_->setChecked(k.slaveConfigBlock[3] != 0u);
    if (wizSlaveBcrEdit_) wizSlaveBcrEdit_->setText(hexU8(k.slaveConfigBlock[4]));
    if (wizSlaveDcrEdit_) wizSlaveDcrEdit_->setText(hexU8(k.slaveConfigBlock[5]));
    if (wizSlaveIbiLenSpin_) wizSlaveIbiLenSpin_->setValue(static_cast<int>(k.slaveConfigBlock[6]));
    if (wizSlaveSensorMandEdit_) wizSlaveSensorMandEdit_->setText(hexU8(k.slaveConfigBlock[7]));
    if (wizSlaveIntOscSpin_) wizSlaveIntOscSpin_->setValue(static_cast<double>(k.slaveConfigBlock[0x10u]) * 0.5);
    if (wizSlaveInaccSpin_) wizSlaveInaccSpin_->setValue(static_cast<double>(k.slaveConfigBlock[0x11u]) * 0.1);
    const std::uint16_t sWr = static_cast<std::uint16_t>(
        k.slaveConfigBlock[0x12u] | (static_cast<std::uint16_t>(k.slaveConfigBlock[0x13u]) << 8u));
    const std::uint16_t sRd = static_cast<std::uint16_t>(
        k.slaveConfigBlock[0x14u] | (static_cast<std::uint16_t>(k.slaveConfigBlock[0x15u]) << 8u));
    const std::uint32_t sTurn = static_cast<std::uint32_t>(k.slaveConfigBlock[0x18u]) |
                                (static_cast<std::uint32_t>(k.slaveConfigBlock[0x19u]) << 8u) |
                                (static_cast<std::uint32_t>(k.slaveConfigBlock[0x1au]) << 16u);
    if (wizSlaveMaxWrSpin_) wizSlaveMaxWrSpin_->setValue(static_cast<int>(sWr));
    if (wizSlaveMaxRdSpin_) wizSlaveMaxRdSpin_->setValue(static_cast<int>(sRd));
    if (wizSlaveTurnaroundSpin_) wizSlaveTurnaroundSpin_->setValue(static_cast<int>(sTurn));
    if (wizSlaveSpikeCheck_) wizSlaveSpikeCheck_->setChecked(k.slaveConfigBlock[0x1bu] != 0u);

    if (wizPidMfgEdit_) wizPidMfgEdit_->setText(hexU16(k.pidMfgId));
    if (wizPidRandomCheck_) wizPidRandomCheck_->setChecked(k.pidRandom);
    if (wizPidPartEdit_) wizPidPartEdit_->setText(hexU16(k.pidPartId));
    if (wizPidInstSpin_) wizPidInstSpin_->setValue(static_cast<int>(k.pidInstanceId));
    if (wizPidDescEdit_) wizPidDescEdit_->setText(hexU16(k.pidDescriptor));

    if (wizImpersonateCheck_) wizImpersonateCheck_->setChecked(k.impersonateEn != 0u);
    if (wizImpersonateAddrEdit_) wizImpersonateAddrEdit_->setText(hexU8(k.impersonateDynAddr));

    const int pg = static_cast<int>(wizardSession_->currentPage());
    if (wizStack_) {
        const int stackIdx = (pg >= 0 && pg <= 5) ? pg : 5;
        wizStack_->setCurrentIndex(stackIdx);
    }
    if (wizPagePathLabel_) {
        wizPagePathLabel_->setText(QStringLiteral("Path: ") + formatPagePath(wizardSession_->visitedPages()));
    }
    if (wizLaunchTargetLabel_) {
        wizLaunchTargetLabel_->setText(QStringLiteral("Launch Target: ") +
                                       launchTargetName(wizardSession_->launchTarget()));
    }
    updatingWizardUi_ = false;
    updateWizardSummaryText();
}

void R9D13I3cSuitePanel::captureWizardUiIntoKit() {
    if (!wizardSession_) return;
    core::R8I3cSelectionKit &k = wizardSession_->kit();
    if (wizardSession_->kind() == core::R8I3cWizardKind::Full && wizMasterRadio_) {
        wizardSession_->chooseRole(wizMasterRadio_->isChecked());
    }

    std::uint32_t v1 = 0u;
    std::uint32_t v2 = 0u;
    if (wizStaticStartEdit_ && wizStaticEndEdit_ &&
        parseHexU32Strict(wizStaticStartEdit_->text(), v1, 0x7Fu) &&
        parseHexU32Strict(wizStaticEndEdit_->text(), v2, 0x7Fu)) {
        k.setStaticAddrRange(static_cast<std::uint8_t>(v1), static_cast<std::uint8_t>(v2));
    }
    if (wizHjPolicyCombo_) k.setHotJoinPolicy(static_cast<std::uint8_t>(wizHjPolicyCombo_->currentIndex()));
    if (wizReqMasterPolicyCombo_) k.setReqMasterPolicy(static_cast<std::uint8_t>(wizReqMasterPolicyCombo_->currentIndex()));
    if (wizIbiPolicyCombo_) k.setIbiPolicy(static_cast<std::uint8_t>(wizIbiPolicyCombo_->currentIndex()));
    if (wizMasterBcrEdit_ && parseHexU32Strict(wizMasterBcrEdit_->text(), v1, 0xFFu)) {
        k.masterBcr = static_cast<std::uint8_t>(v1);
    }
    if (wizMasterDcrCombo_) k.masterDcrIndex = static_cast<std::uint32_t>(std::max(0, wizMasterDcrCombo_->currentIndex()));
    if (wizMasterStaticAddrEdit_ && parseHexU32Strict(wizMasterStaticAddrEdit_->text(), v1, 0xFFu)) {
        k.masterStaticAddr = static_cast<std::uint8_t>(v1);
    }
    if (wizEditorialRevCheck_ && wizMinorVerSpin_) {
        k.setVersion(wizEditorialRevCheck_->isChecked(), static_cast<std::uint8_t>(wizMinorVerSpin_->value()));
    }
    if (wizMaxWrSpin_) k.maxWrLen = static_cast<std::uint16_t>(wizMaxWrSpin_->value());
    if (wizMaxRdSpin_) k.maxRdLen = static_cast<std::uint16_t>(wizMaxRdSpin_->value());
    if (wizIbiLenSpin_) k.ibiLen = static_cast<std::uint8_t>(wizIbiLenSpin_->value());
    if (wizSyncUnitCombo_) k.syncTimeUnitPlus1 = static_cast<std::uint32_t>(wizSyncUnitCombo_->currentIndex() + 1);
    if (wizSyncDelaySpin_) k.syncTimeDelay = static_cast<std::uint8_t>(wizSyncDelaySpin_->value());
    if (wizRepPeriodSpin_) k.repPeriod = static_cast<std::uint16_t>(wizRepPeriodSpin_->value());
    if (wizXsyncOdrCombo_) k.xsyncOdrPlus1 = static_cast<std::uint32_t>(wizXsyncOdrCombo_->currentIndex() + 1);

    std::uint8_t allow = 0u;
    if (wizAllowIbiCheck_ && wizAllowIbiCheck_->isChecked()) allow |= 0x01u;
    if (wizAllowReqMasterCheck_ && wizAllowReqMasterCheck_->isChecked()) allow |= 0x02u;
    if (wizAllowHjCheck_ && wizAllowHjCheck_->isChecked()) allow |= 0x08u;
    k.allowFlags = allow;
    if (wizSpikeFilterCheck_) k.spikeFilter = wizSpikeFilterCheck_->isChecked() ? 1u : 0u;
    if (wizCleanBusInitCheck_) k.cleanBusInit = wizCleanBusInitCheck_->isChecked() ? 1u : 0u;

    if (wizSlaveStaticAddrEdit_ && parseHexU32Strict(wizSlaveStaticAddrEdit_->text(), v1, 0xFFu)) {
        k.setSlaveStaticAddr(static_cast<std::uint8_t>(v1));
    }
    if (wizSlaveHdrDdrCheck_) k.setSlaveHdrDdrCap(wizSlaveHdrDdrCheck_->isChecked());
    if (wizSlaveBcrEdit_ && parseHexU32Strict(wizSlaveBcrEdit_->text(), v1, 0xFFu)) {
        k.setSlaveBcr(static_cast<std::uint8_t>(v1));
    }
    if (wizSlaveDcrEdit_ && parseHexU32Strict(wizSlaveDcrEdit_->text(), v1, 0xFFu)) {
        k.setSlaveDcr(static_cast<std::uint8_t>(v1));
    }
    if (wizSlaveIbiLenSpin_) k.setSlaveIbiLen(static_cast<std::uint8_t>(wizSlaveIbiLenSpin_->value()));
    if (wizSlaveSensorMandEdit_ && parseHexU32Strict(wizSlaveSensorMandEdit_->text(), v1, 0xFFu)) {
        k.setSlaveSensorMandByte(static_cast<std::uint8_t>(v1));
    }
    if (wizSlaveIntOscSpin_) k.setSlaveIntOscMhz(wizSlaveIntOscSpin_->value());
    if (wizSlaveInaccSpin_) k.setSlaveInaccuracyPct(wizSlaveInaccSpin_->value());
    if (wizSlaveMaxWrSpin_) k.setSlaveMaxWrLen(static_cast<std::uint16_t>(wizSlaveMaxWrSpin_->value()));
    if (wizSlaveMaxRdSpin_) k.setSlaveMaxRdLen(static_cast<std::uint16_t>(wizSlaveMaxRdSpin_->value()));
    if (wizSlaveTurnaroundSpin_) k.setSlaveMaxTurnaroundUs(static_cast<std::uint32_t>(wizSlaveTurnaroundSpin_->value()));
    if (wizSlaveSpikeCheck_) k.setSlaveSpikeFilter(wizSlaveSpikeCheck_->isChecked());

    if (wizPidMfgEdit_ && parseHexU32Strict(wizPidMfgEdit_->text(), v1, 0x7FFFu)) {
        k.pidMfgId = static_cast<std::uint16_t>(v1);
    }
    if (wizPidRandomCheck_) k.pidRandom = wizPidRandomCheck_->isChecked();
    if (wizPidPartEdit_ && parseHexU32Strict(wizPidPartEdit_->text(), v1, 0xFFFFu)) {
        k.pidPartId = static_cast<std::uint16_t>(v1);
    }
    if (wizPidInstSpin_) k.pidInstanceId = static_cast<std::uint8_t>(wizPidInstSpin_->value());
    if (wizPidDescEdit_ && parseHexU32Strict(wizPidDescEdit_->text(), v1, 0x0FFFu)) {
        k.pidDescriptor = static_cast<std::uint16_t>(v1);
    }

    if (wizImpersonateCheck_) k.impersonateEn = wizImpersonateCheck_->isChecked() ? 1u : 0u;
    if (wizImpersonateAddrEdit_ && parseHexU32Strict(wizImpersonateAddrEdit_->text(), v1, 0xFFu)) {
        k.impersonateDynAddr = static_cast<std::uint8_t>(v1);
    }
}

void R9D13I3cSuitePanel::updateWizardSummaryText() {
    if (!wizSummaryEdit_) return;
    const core::R8I3cSelectionKit &k = wizardSession_ ? wizardSession_->kit() : activeKit_;
    const std::array<std::uint8_t, core::R8I3cSelectionKit::kRawStructBytes> raw = k.serializeTo0x98();
    const core::R8I3cSelectionKit rt = core::R8I3cSelectionKit::deserializeFrom0x98(raw);
    const std::vector<std::string> &dcrs = core::r84S10DcrCatalog();
    const QString dcrName = QString::fromStdString(dcrs[rt.masterDcrIndex % dcrs.size()]);

    QString summary;
    summary += QStringLiteral("Role: ") + (rt.isMaster ? QStringLiteral("Master (kit[1]=1)") : QStringLiteral("Slave (kit[1]=0)")) + QLatin1Char('\n');
    summary += QStringLiteral("Visited Path: ") + (wizardSession_ ? formatPagePath(wizardSession_->visitedPages()) : QString()) + QLatin1Char('\n');
    summary += QStringLiteral("Launch Target: ") + (wizardSession_ ? launchTargetName(wizardSession_->launchTarget()) : QStringLiteral("none")) + QLatin1Char('\n');
    summary += QStringLiteral("Policy Bits (0x0A): 0x") + hexU8(rt.policyBits) +
               QStringLiteral(" | Master DCR: ") + dcrName +
               QStringLiteral(" | Static Range: 0x") + hexU8(rt.staticAddrStart7()) +
               QStringLiteral("..0x") + hexU8(rt.staticAddrEnd7()) + QLatin1Char('\n');
    summary += QStringLiteral("Impersonate (0x94/0x95): en=") + QString::number(rt.impersonateEn) +
               QStringLiteral(", dynAddr=0x") + hexU8(rt.impersonateDynAddr) + QLatin1Char('\n');
    summary += QStringLiteral("0x98-Byte Serialized Kit:\n") + formatBytesSpacedHex(raw.data(), raw.size());
    wizSummaryEdit_->setPlainText(summary);
}

// ============================================================================
// 3. Master Init & Discovery (`master-init`)
// ============================================================================

int R9D13I3cSuitePanel::runMasterConfigure() {
    if (!confirmBusWrite(QStringLiteral("Confirm I3C Master Configure (0x24)"),
                         QStringLiteral("Switch STM32 I3C dongle into Master mode (opcode 0x24)?"))) {
        return -ECANCELED;
    }
    QString reason;
    if (!ensureLiveControllers(&reason) || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("Master configure failed: UART not connected."), true);
        return lastError_;
    }
    lastError_ = masterCtrl_->configureComport();
    setBanner(lastError_ == 0 ? QStringLiteral("Master mode configured (opcode 0x24).")
                              : QStringLiteral("Master configure failed: ") + errnoLabel(lastError_),
              lastError_ != 0);
    appendLog(QStringLiteral("[MASTER] configureComport(0x24) -> ") + errnoLabel(lastError_));
    return lastError_;
}

int R9D13I3cSuitePanel::runMasterInitialize() {
    if (!confirmBusWrite(QStringLiteral("Confirm I3C Master Update Bus (0x1F)"),
                         QStringLiteral("Write 12-byte Master bus characteristics struct to I3C controller (opcode 0x1F)?"))) {
        return -ECANCELED;
    }
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("Master initialize failed: UART not connected."), true);
        return lastError_;
    }
    lastError_ = masterCtrl_->initialize();
    setBanner(lastError_ == 0 ? QStringLiteral("Master bus initialized (opcode 0x1F).")
                              : QStringLiteral("Master initialize failed: ") + errnoLabel(lastError_),
              lastError_ != 0);
    appendLog(QStringLiteral("[MASTER] initialize(0x1F) -> ") + errnoLabel(lastError_));
    return lastError_;
}

int R9D13I3cSuitePanel::runMasterBusInit34() {
    if (!confirmBusWrite(QStringLiteral("Confirm 34-Step I3C Bus Init"),
                         QStringLiteral("Execute the full 34-step I3C Bus Initialization sequence (RSTDAA, static scan, ENTDAA, BCR/DCR/PID/MXDS/XTIME)?"))) {
        return -ECANCELED;
    }
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("34-step Bus Init failed: UART not connected."), true);
        return lastError_;
    }
    const core::R8I3cBusInitResult res = masterCtrl_->performBusInit34();
    lastError_ = res.error;
    lastBusInitSteps_ = res.executedSteps;
    lastMasterStatus_ = masterCtrl_->status();
    updateMasterBusReadout();

    const QString msg = QStringLiteral("34-Step Bus Init completed ") +
                        QString::number(res.stepsCompleted) +
                        QStringLiteral("/34 steps (") + errnoLabel(res.error) + QStringLiteral(")");
    setBanner(msg, res.error != 0);
    appendLog(QStringLiteral("[MASTER] ") + msg);
    return res.error;
}

int R9D13I3cSuitePanel::runMasterCccReset() {
    if (!confirmBusWrite(QStringLiteral("Confirm I3C CCC Reset (RSTDAA 0x17)"),
                         QStringLiteral("Broadcast RSTDAA (opcode 0x17) to reset all dynamic addresses on the I3C bus?"))) {
        return -ECANCELED;
    }
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("CCC Reset failed: UART not connected."), true);
        return lastError_;
    }
    lastError_ = masterCtrl_->cccReset();
    lastMasterStatus_ = masterCtrl_->status();
    updateMasterBusReadout();
    setBanner(lastError_ == 0 ? QStringLiteral("CCC Reset (RSTDAA) complete.")
                              : QStringLiteral("CCC Reset failed: ") + errnoLabel(lastError_),
              lastError_ != 0);
    appendLog(QStringLiteral("[MASTER] cccReset(0x17) -> ") + errnoLabel(lastError_));
    return lastError_;
}

int R9D13I3cSuitePanel::runMasterSetAasa() {
    if (!confirmBusWrite(QStringLiteral("Confirm I3C SetAASA (0x29)"),
                         QStringLiteral("Broadcast SETAASA (CCC 0x29) to assign static addresses as dynamic addresses?"))) {
        return -ECANCELED;
    }
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("SetAASA failed: UART not connected."), true);
        return lastError_;
    }
    lastError_ = masterCtrl_->setAasa();
    setBanner(lastError_ == 0 ? QStringLiteral("Broadcast SETAASA (CCC 0x29) sent.")
                              : QStringLiteral("SetAASA failed: ") + errnoLabel(lastError_),
              lastError_ != 0);
    appendLog(QStringLiteral("[MASTER] setAasa(CCC 0x29) -> ") + errnoLabel(lastError_));
    return lastError_;
}

int R9D13I3cSuitePanel::runMasterEntdaa() {
    if (!confirmBusWrite(QStringLiteral("Confirm I3C ENTDAA (0x18)"),
                         QStringLiteral("Execute Dynamic Address Arbitration (ENTDAA opcode 0x18) on the I3C bus?"))) {
        return -ECANCELED;
    }
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("ENTDAA failed: UART not connected."), true);
        return lastError_;
    }
    std::uint8_t dynCount = 0u;
    lastError_ = masterCtrl_->busInit2(&dynCount);
    lastMasterStatus_ = masterCtrl_->status();
    updateMasterBusReadout();
    const QString msg = (lastError_ == 0)
                            ? QStringLiteral("ENTDAA complete: dynamic slaves = ") + QString::number(dynCount)
                            : QStringLiteral("ENTDAA failed: ") + errnoLabel(lastError_);
    setBanner(msg, lastError_ != 0);
    appendLog(QStringLiteral("[MASTER] ") + msg);
    return lastError_;
}

int R9D13I3cSuitePanel::runMasterResetStaticCount() {
    if (!confirmBusWrite(QStringLiteral("Confirm Reset Static Slave Count (0x22)"),
                         QStringLiteral("Reset I3C Master static slave counter (opcode 0x22)?"))) {
        return -ECANCELED;
    }
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("Reset static count failed: UART not connected."), true);
        return lastError_;
    }
    lastError_ = masterCtrl_->resetNumStaticSlaves();
    lastMasterStatus_ = masterCtrl_->status();
    updateMasterBusReadout();
    setBanner(lastError_ == 0 ? QStringLiteral("Static slave counter reset.")
                              : QStringLiteral("Reset static count failed: ") + errnoLabel(lastError_),
              lastError_ != 0);
    return lastError_;
}

int R9D13I3cSuitePanel::runMasterForceMode(bool enable) {
    if (!confirmBusWrite(QStringLiteral("Confirm I3C Master Force Mode"),
                         QStringLiteral("Set Master forceful mode = ") +
                             (enable ? QStringLiteral("ENABLED (0x31)") : QStringLiteral("DISABLED (0x32)")) +
                             QStringLiteral("?"))) {
        return -ECANCELED;
    }
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("Force mode failed: UART not connected."), true);
        return lastError_;
    }
    lastError_ = masterCtrl_->forceMode(enable);
    setBanner(lastError_ == 0 ? QStringLiteral("Master force mode updated.")
                              : QStringLiteral("Force mode failed: ") + errnoLabel(lastError_),
              lastError_ != 0);
    return lastError_;
}

int R9D13I3cSuitePanel::runMasterUpdateHjRoleIbi() {
    if (!confirmBusWrite(QStringLiteral("Confirm Update HJ / Role / IBI"),
                         QStringLiteral("Send HotJoin, IBI, and Mastership Request enable/disable frames to all dynamic slaves?"))) {
        return -ECANCELED;
    }
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("Update HJ/Role/IBI failed: UART not connected."), true);
        return lastError_;
    }
    lastError_ = masterCtrl_->updateHjRoleIbi();
    setBanner(lastError_ == 0 ? QStringLiteral("Updated HJ/Role/IBI policies on bus.")
                              : QStringLiteral("Update HJ/Role/IBI failed: ") + errnoLabel(lastError_),
              lastError_ != 0);
    return lastError_;
}

int R9D13I3cSuitePanel::runMasterGetBusChar() {
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("Get Bus Char failed: UART not connected."), true);
        return lastError_;
    }
    lastError_ = masterCtrl_->getBusChar(&lastMasterBusChar_);
    updateMasterBusReadout();
    setBanner(lastError_ == 0 ? QStringLiteral("Read Master bus characteristics (0x20).")
                              : QStringLiteral("Get Bus Char failed: ") + errnoLabel(lastError_),
              lastError_ != 0);
    return lastError_;
}

int R9D13I3cSuitePanel::runMasterUpdateStatus() {
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("Update Status failed: UART not connected."), true);
        return lastError_;
    }
    lastError_ = masterCtrl_->updateStatus(&lastMasterStatus_);
    updateMasterBusReadout();
    setBanner(lastError_ == 0 ? QStringLiteral("Read Master bus status (0x21).")
                              : QStringLiteral("Update Status failed: ") + errnoLabel(lastError_),
              lastError_ != 0);
    return lastError_;
}

int R9D13I3cSuitePanel::runMasterStaticScan() {
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("Static Scan failed: UART not connected."), true);
        return lastError_;
    }
    lastError_ = masterCtrl_->staticAddressUpdate(&lastStaticScan_);
    updateMasterBusReadout();
    const QString msg = (lastError_ == 0)
                            ? QStringLiteral("Static Scan found ") + QString::number(static_cast<int>(lastStaticScan_.size())) +
                                  QStringLiteral(" device(s): ") +
                                  formatBytesSpacedHex(lastStaticScan_.data(), lastStaticScan_.size())
                            : QStringLiteral("Static Scan failed: ") + errnoLabel(lastError_);
    setBanner(msg, lastError_ != 0);
    appendLog(QStringLiteral("[MASTER] ") + msg);
    return lastError_;
}

int R9D13I3cSuitePanel::runMasterI3cScan() {
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("I3C Scan failed: UART not connected."), true);
        return lastError_;
    }
    lastError_ = masterCtrl_->i3cScan(lastI3cScan_);
    updateMasterBusReadout();
    const QString msg = (lastError_ == 0)
                            ? QStringLiteral("I3C Scan found ") + QString::number(static_cast<int>(lastI3cScan_.size())) +
                                  QStringLiteral(" device(s): ") +
                                  formatBytesSpacedHex(lastI3cScan_.data(), lastI3cScan_.size())
                            : QStringLiteral("I3C Scan failed: ") + errnoLabel(lastError_);
    setBanner(msg, lastError_ != 0);
    appendLog(QStringLiteral("[MASTER] ") + msg);
    return lastError_;
}

int R9D13I3cSuitePanel::runI2cDevProbe() {
    std::uint32_t addr7 = 0u;
    if (!masterAddrEdit_ || !parseHexU32Strict(masterAddrEdit_->text(), addr7, 0x7Fu)) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Invalid 7-bit I2C probe address (expected 0x00..0x7F)."), true);
        return lastError_;
    }
    if (!ctx_.transports.i2cDev) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("I2C-Dev probe failed: no i2cDev transport bound."), true);
        return lastError_;
    }
    const std::uint8_t addr8 = static_cast<std::uint8_t>(addr7 << 1u);
    core::R8BusStatus diag;
    const core::R8BusProbeStatus st =
        ctx_.transports.i2cDev->probeAddress(addr8, &diag);
    lastError_ = diag.error;
    QString stStr = QStringLiteral("Miss");
    if (st == core::R8BusProbeStatus::Hit) stStr = QStringLiteral("Hit");
    else if (st == core::R8BusProbeStatus::BusError) stStr = QStringLiteral("BusError");

    const QString msg = QStringLiteral("I2C-Dev probe 0x") + hexU8(static_cast<std::uint8_t>(addr7)) +
                        QStringLiteral(" (addr8=0x") + hexU8(addr8) + QStringLiteral(") -> ") +
                        stStr + QStringLiteral(" (") + errnoLabel(diag.error) + QStringLiteral(")");
    setBanner(msg, st == core::R8BusProbeStatus::BusError);
    appendLog(QStringLiteral("[I2C-DEV] ") + msg);
    return (st == core::R8BusProbeStatus::BusError && diag.error != 0) ? diag.error : 0;
}

bool R9D13I3cSuitePanel::requestMasterRoleRelinquish() {
    if (masterCtrl_) {
        core::R8I3cWizardSession *relWiz = masterCtrl_->requestRoleRelinquish(
            [this](const core::R8I3cSelectionKit &slaveKit) {
                activeKit_ = slaveKit;
                appendLog(QStringLiteral("[MASTER] Role relinquish wizard completed -> switched kit to Slave."));
            });
        if (relWiz) {
            wizardSession_.reset(new core::R8I3cWizardSession(core::R8I3cWizardKind::SlaveOnly, relWiz->kit()));
            wizardSession_->show();
            syncUiFromWizard();
            if (suiteTabs_) suiteTabs_->setCurrentIndex(0);
            setBanner(QStringLiteral("Role relinquish SlaveOnly wizard opened (S10-B8 RAII fix)."), false);
            return true;
        }
    }
    resetWizard(core::R8I3cWizardKind::SlaveOnly);
    if (suiteTabs_) suiteTabs_->setCurrentIndex(0);
    setBanner(QStringLiteral("Role relinquish SlaveOnly wizard opened (offline RAII)."), false);
    return true;
}

void R9D13I3cSuitePanel::updateMasterBusReadout() {
    if (!masterBusReadoutLabel_) return;
    QStringList dynList;
    for (std::size_t i = 0u; i < lastMasterStatus_.dynamicAddresses.size(); ++i) {
        dynList.push_back(QStringLiteral("0x") + hexU8(lastMasterStatus_.dynamicAddresses[i]));
    }
    const QString text =
        QStringLiteral("BusChar: maxWr=") + QString::number(lastMasterBusChar_.maxWrLen) +
        QStringLiteral(" maxRd=") + QString::number(lastMasterBusChar_.maxRdLen) +
        QStringLiteral(" static=0x") + hexU8(lastMasterBusChar_.staticAddrStart) +
        QStringLiteral("..0x") + hexU8(lastMasterBusChar_.staticAddrEnd) +
        QStringLiteral(" | HJ=") + QString::number(lastMasterBusChar_.hjPolicy) +
        QStringLiteral(" RM=") + QString::number(lastMasterBusChar_.reqMasterPolicy) +
        QStringLiteral(" IBI=") + QString::number(lastMasterBusChar_.ibiPolicy) +
        QStringLiteral(" BCR=0x") + hexU8(lastMasterBusChar_.bcr) +
        QStringLiteral(" DCR=0x") + hexU8(static_cast<std::uint8_t>(lastMasterBusChar_.dcr & 0xFFu)) +
        QStringLiteral("\nStatus: ack=") + QString::number(lastMasterStatus_.ack ? 1 : 0) +
        QStringLiteral(" stopPrem=") + QString::number(lastMasterStatus_.slaveStopPrematurely ? 1 : 0) +
        QStringLiteral(" parErr=") + QString::number(lastMasterStatus_.parError ? 1 : 0) +
        QStringLiteral(" crcErr=") + QString::number(lastMasterStatus_.crcError ? 1 : 0) +
        QStringLiteral(" rdBytes=") + QString::number(lastMasterStatus_.readBytes) +
        QStringLiteral(" intBytes=") + QString::number(lastMasterStatus_.interruptBytes) +
        QStringLiteral(" staticCnt=") + QString::number(lastMasterStatus_.staticSlaveCount) +
        QStringLiteral(" dynCnt=") + QString::number(lastMasterStatus_.dynamicSlaveCount) +
        (dynList.isEmpty() ? QString() : QStringLiteral(" [") + dynList.join(QStringLiteral(", ")) + QStringLiteral("]"));
    masterBusReadoutLabel_->setText(text);
}

// ============================================================================
// 4. Master TX (`master-tx`)
// ============================================================================

void R9D13I3cSuitePanel::onMasterModeChanged(int index) {
    if (!masterIsI2cCheck_) return;
    const bool isI2cMode = (index >= 16 && index <= 18);
    masterIsI2cCheck_->setChecked(isI2cMode);
}

QString R9D13I3cSuitePanel::previewMasterTxFrame() {
    std::uint32_t addr7 = 0u;
    std::uint32_t cmdByte = 0u;
    if (!masterAddrEdit_ || !parseHexU32Strict(masterAddrEdit_->text(), addr7, 0x7Fu)) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Invalid Master TX 7-bit address (expected 0x00..0x7F)."), true);
        return QString();
    }
    if (masterCmdEdit_ && !masterCmdEdit_->text().trimmed().isEmpty() &&
        !parseHexU32Strict(masterCmdEdit_->text(), cmdByte, 0xFFu)) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Invalid Master TX command byte (expected 0x00..0xFF)."), true);
        return QString();
    }
    std::vector<std::uint8_t> payload;
    QString parseErr;
    if (masterWrPayloadEdit_ &&
        !parseHexByteList(masterWrPayloadEdit_->text(), payload, 32u, &parseErr)) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Invalid Master TX payload: ") + parseErr, true);
        return QString();
    }

    const int uiMode = masterModeCombo_ ? masterModeCombo_->currentIndex() : 0;
    const bool isI2c = masterIsI2cCheck_ && masterIsI2cCheck_->isChecked();
    const std::uint8_t rdLen = masterRdLenSpin_ ? static_cast<std::uint8_t>(masterRdLenSpin_->value()) : 0u;
    const std::uint8_t wrLen = masterWrLenSpin_ ? static_cast<std::uint8_t>(masterWrLenSpin_->value())
                                                : static_cast<std::uint8_t>(payload.size());

    const core::R8I3cHostFrameFields f = buildMasterTxFrameForUiMode(
        uiMode,
        isI2c,
        static_cast<std::uint8_t>(addr7),
        static_cast<std::uint8_t>(cmdByte),
        wrLen,
        rdLen,
        payload);

    const core::R8I3cFrame64 frame = core::encodeArbiFrame(f);
    const QString hexStr = formatBytesSpacedHex(frame.data(), frame.size());
    if (masterFramePreviewEdit_) masterFramePreviewEdit_->setText(hexStr);
    lastError_ = 0;
    setBanner(QStringLiteral("Encoded 64-byte Master TX preview (opcode 0x") + hexU8(f.opcode) + QStringLiteral(")."),
              false);
    return hexStr;
}

int R9D13I3cSuitePanel::executeMasterTx() {
    std::uint32_t addr7 = 0u;
    std::uint32_t cmdByte = 0u;
    if (!masterAddrEdit_ || !parseHexU32Strict(masterAddrEdit_->text(), addr7, 0x7Fu)) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Invalid Master TX 7-bit address (expected 0x00..0x7F)."), true);
        return lastError_;
    }
    if (masterCmdEdit_ && !masterCmdEdit_->text().trimmed().isEmpty() &&
        !parseHexU32Strict(masterCmdEdit_->text(), cmdByte, 0xFFu)) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Invalid Master TX command byte (expected 0x00..0xFF)."), true);
        return lastError_;
    }
    std::vector<std::uint8_t> payload;
    QString parseErr;
    if (masterWrPayloadEdit_ &&
        !parseHexByteList(masterWrPayloadEdit_->text(), payload, 32u, &parseErr)) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Invalid Master TX payload: ") + parseErr, true);
        return lastError_;
    }

    const int transportIdx = masterTransportCombo_ ? masterTransportCombo_->currentIndex() : 0;
    const int uiMode = masterModeCombo_ ? masterModeCombo_->currentIndex() : 0;
    const bool isI2c = masterIsI2cCheck_ && masterIsI2cCheck_->isChecked();
    const std::uint8_t wrLen = masterWrLenSpin_ ? static_cast<std::uint8_t>(masterWrLenSpin_->value()) : 0u;
    const std::uint8_t rdLen = masterRdLenSpin_ ? static_cast<std::uint8_t>(masterRdLenSpin_->value()) : 0u;

    // If payload edit is empty while wrLen > 0, pull payload directly from Master Wr Spreadsheet Grid.
    if (payload.empty() && wrLen > 0u) {
        const std::vector<std::uint8_t> gridBytes = masterWrGrid_.dumpBytes();
        const std::size_t take = std::min<std::size_t>(std::min<std::size_t>(wrLen, 32u), gridBytes.size());
        payload.assign(gridBytes.begin(), gridBytes.begin() + static_cast<std::ptrdiff_t>(take));
    }

    const QString summary = QStringLiteral("Execute Master TX on ") +
                            (transportIdx == 1 ? QStringLiteral("Linux I2C-Dev") : QStringLiteral("I3C STM32 UART")) +
                            QStringLiteral(": addr=0x") + hexU8(static_cast<std::uint8_t>(addr7)) +
                            QStringLiteral(", mode=") + QString::number(uiMode) +
                            QStringLiteral(", wrLen=") + QString::number(wrLen) +
                            QStringLiteral(", rdLen=") + QString::number(rdLen) + QStringLiteral("?");
    if (!confirmBusWrite(QStringLiteral("Confirm I3C Master TX"), summary)) {
        return -ECANCELED;
    }

    // Path A: Linux /dev/i2c-* transport (`ctx_.transports.i2cDev`)
    if (transportIdx == 1) {
        if (!ctx_.transports.i2cDev) {
            lastError_ = -ENODEV;
            setBanner(QStringLiteral("Master TX failed: no i2cDev transport bound."), true);
            return lastError_;
        }
        core::R8BusStatus diag;
        const std::uint8_t addr8 = static_cast<std::uint8_t>(addr7 << 1u);
        const std::uint8_t cmd = static_cast<std::uint8_t>(cmdByte);
        int rc = 0;
        std::vector<std::uint8_t> rxBytes;

        if (rdLen == 1u && wrLen <= 1u) {
            std::uint8_t b = 0u;
            rc = ctx_.transports.i2cDev->readByte(addr8, cmd, b, &diag);
            if (rc == 0) rxBytes.push_back(b);
        } else if (rdLen == 2u && wrLen <= 1u) {
            std::uint16_t w = 0u;
            rc = ctx_.transports.i2cDev->readWord(addr8, cmd, w, &diag);
            if (rc == 0) {
                rxBytes.push_back(static_cast<std::uint8_t>(w & 0xFFu));
                rxBytes.push_back(static_cast<std::uint8_t>((w >> 8u) & 0xFFu));
            }
        } else if (rdLen > 0u) {
            rxBytes.assign(rdLen, 0u);
            rc = ctx_.transports.i2cDev->readBlock(addr8, &cmd, 1u, rxBytes.data(), rxBytes.size(), &diag);
        } else if (uiMode == 16 || (payload.size() == 1u && uiMode != 18)) {
            const std::uint8_t v = payload.empty() ? 0u : payload[0];
            rc = ctx_.transports.i2cDev->writeByte(addr8, cmd, v, &diag);
        } else if (uiMode == 17 || (payload.size() == 2u && uiMode != 18)) {
            const std::uint16_t w = static_cast<std::uint16_t>(
                (payload.size() >= 1u ? payload[0] : 0u) |
                (static_cast<std::uint16_t>(payload.size() >= 2u ? payload[1] : 0u) << 8u));
            rc = ctx_.transports.i2cDev->writeWord(addr8, cmd, w, &diag);
        } else {
            rc = ctx_.transports.i2cDev->writeBlock(
                addr8, &cmd, 1u, payload.empty() ? nullptr : payload.data(), payload.size(), &diag);
        }

        lastError_ = rc;
        if (rc == 0 && !rxBytes.empty()) {
            (void)masterRdGrid_.loadBytes(rxBytes.data(), std::min<std::size_t>(rxBytes.size(), 64u));
            if (currentGridBuffer_ == GridMasterRd) syncGridTableFromCore();
        }
        const QString msg = (rc == 0)
                                ? QStringLiteral("I2C-Dev TX OK (rx=") +
                                      (rxBytes.empty() ? QStringLiteral("none")
                                                       : formatBytesSpacedHex(rxBytes.data(), rxBytes.size())) +
                                      QStringLiteral(")")
                                : QStringLiteral("I2C-Dev TX failed: ") + errnoLabel(rc);
        setBanner(msg, rc != 0);
        appendLog(QStringLiteral("[I2C-DEV] ") + msg);
        return rc;
    }

    // Path B: STM32 I3C UART transport (`ctx_.transports.i3cUart`)
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("Master TX failed: UART not connected."), true);
        return lastError_;
    }

    const std::uint8_t addr8 = static_cast<std::uint8_t>(addr7 << 1u);
    const std::uint8_t cmd = static_cast<std::uint8_t>(cmdByte);

    if (uiMode == 5) {
        const core::R8I3cBusInitResult initRes = masterCtrl_->performBusInit34();
        lastError_ = initRes.error;
        lastBusInitSteps_ = initRes.executedSteps;
        lastMasterStatus_ = masterCtrl_->status();
        updateMasterBusReadout();
        const QString msg = QStringLiteral("Master TX Mode 5 (34-step Bus Init): ") +
                            QString::number(initRes.stepsCompleted) + QStringLiteral("/34 (") +
                            errnoLabel(initRes.error) + QStringLiteral(")");
        setBanner(msg, initRes.error != 0);
        appendLog(QStringLiteral("[MASTER] ") + msg);
        return initRes.error;
    }

    if (uiMode == 8) {
        // HDR-DDR write or read (S10-B4 fix verified in SafeHardwareWrite; ELF uses rdLen >> 1)
        if (rdLen > 0u) {
            const std::size_t wordCount =
                std::min<std::size_t>(16u, std::max<std::size_t>(1u, static_cast<std::size_t>(rdLen >> 1u)));
            std::vector<std::uint16_t> wordsOut;
            const core::R8I3cTransactionResult r = masterCtrl_->hdrDdrRead(addr8, cmd, wordCount, wordsOut);
            lastError_ = r.error;
            if (masterFramePreviewEdit_) {
                masterFramePreviewEdit_->setText(formatBytesSpacedHex(r.txFrame.data(), r.txFrame.size()));
            }
            if (r.error == 0 && !wordsOut.empty()) {
                std::vector<std::uint8_t> raw;
                raw.reserve(wordsOut.size() * 2u);
                for (std::size_t i = 0u; i < wordsOut.size(); ++i) {
                    raw.push_back(static_cast<std::uint8_t>((wordsOut[i] >> 8u) & 0xFFu));
                    raw.push_back(static_cast<std::uint8_t>(wordsOut[i] & 0xFFu));
                }
                (void)masterRdGrid_.loadBytes(raw.data(), std::min<std::size_t>(raw.size(), 64u));
                if (currentGridBuffer_ == GridMasterRd) syncGridTableFromCore();
            }
            setBanner(r.error == 0 ? QStringLiteral("HDR-DDR Read complete (opcode 0x") + hexU8(r.sentOpcode) + QStringLiteral(").")
                                   : QStringLiteral("HDR-DDR Read failed: ") + errnoLabel(r.error),
                      r.error != 0);
            appendLog(QStringLiteral("[MASTER] hdrDdrRead -> ") + errnoLabel(r.error));
            return r.error;
        }
        std::vector<std::uint16_t> words;
        for (std::size_t i = 0u; i < payload.size(); i += 2u) {
            const std::uint8_t hi = payload[i];
            const std::uint8_t lo = (i + 1u < payload.size()) ? payload[i + 1u] : 0u;
            words.push_back(static_cast<std::uint16_t>((static_cast<std::uint16_t>(hi) << 8u) | lo));
        }
        const core::R8I3cTransactionResult r = masterCtrl_->hdrDdrWrite(addr8, cmd, words);
        lastError_ = r.error;
        if (masterFramePreviewEdit_) {
            masterFramePreviewEdit_->setText(formatBytesSpacedHex(r.txFrame.data(), r.txFrame.size()));
        }
        setBanner(r.error == 0 ? QStringLiteral("HDR-DDR Write sent (opcode 0x") + hexU8(r.sentOpcode) + QStringLiteral(").")
                               : QStringLiteral("HDR-DDR Write failed: ") + errnoLabel(r.error),
                  r.error != 0);
        appendLog(QStringLiteral("[MASTER] hdrDdrWrite -> ") + errnoLabel(r.error));
        return r.error;
    }

    if (uiMode >= 13 && uiMode <= 18) {
        int rc = 0;
        std::vector<std::uint8_t> rxBytes;
        const bool i3cSmb = (uiMode <= 15);
        const int widthKind = (uiMode - 13) % 3; // 0=Byte, 1=Word, 2=Block
        if (rdLen > 0u) {
            if (widthKind == 0) {
                std::uint8_t v = 0u;
                rc = i3cSmb ? masterCtrl_->i3cSmbReadByte(addr8, cmd, v)
                            : masterCtrl_->i2cSmbReadByte(addr8, cmd, v);
                if (rc == 0) rxBytes.push_back(v);
            } else if (widthKind == 1) {
                std::uint16_t w = 0u;
                rc = i3cSmb ? masterCtrl_->i3cSmbReadWord(addr8, cmd, w)
                            : masterCtrl_->i2cSmbReadWord(addr8, cmd, w);
                if (rc == 0) {
                    rxBytes.push_back(static_cast<std::uint8_t>(w & 0xFFu));
                    rxBytes.push_back(static_cast<std::uint8_t>((w >> 8u) & 0xFFu));
                }
            } else {
                rc = i3cSmb ? masterCtrl_->i3cSmbReadBlock(addr8, cmd, rdLen, rxBytes)
                            : masterCtrl_->i2cSmbReadBlock(addr8, cmd, rdLen, rxBytes);
            }
        } else {
            if (widthKind == 0) {
                const std::uint8_t v = payload.empty() ? 0u : payload[0];
                rc = i3cSmb ? masterCtrl_->i3cSmbWriteByte(addr8, cmd, v)
                            : masterCtrl_->i2cSmbWriteByte(addr8, cmd, v);
            } else if (widthKind == 1) {
                const std::uint16_t w = static_cast<std::uint16_t>(
                    (payload.size() >= 1u ? payload[0] : 0u) |
                    (static_cast<std::uint16_t>(payload.size() >= 2u ? payload[1] : 0u) << 8u));
                rc = i3cSmb ? masterCtrl_->i3cSmbWriteWord(addr8, cmd, w)
                            : masterCtrl_->i2cSmbWriteWord(addr8, cmd, w);
            } else {
                rc = i3cSmb ? masterCtrl_->i3cSmbWriteBlock(addr8, cmd, payload)
                            : masterCtrl_->i2cSmbWriteBlock(addr8, cmd, payload);
            }
        }
        lastError_ = rc;
        if (rc == 0 && !rxBytes.empty()) {
            (void)masterRdGrid_.loadBytes(rxBytes.data(), std::min<std::size_t>(rxBytes.size(), 64u));
            if (currentGridBuffer_ == GridMasterRd) syncGridTableFromCore();
        }
        setBanner(rc == 0 ? QStringLiteral("SMBus TX complete.")
                          : QStringLiteral("SMBus TX failed: ") + errnoLabel(rc),
                  rc != 0);
        appendLog(QStringLiteral("[MASTER] SMBus mode ") + QString::number(uiMode) +
                  QStringLiteral(" -> ") + errnoLabel(rc));
        return rc;
    }

    if (uiMode == 19) {
        // D13-G-05: Matches true_i3c_master::Apply_clicked case 0x13:
        // must verify GETACCMST (0x91) odd-parity acceptance BEFORE sending 0x23!
        bool accepted = false;
        std::uint8_t rawResp = 0u;
        const int accRc = masterCtrl_->getAccmst(addr8, accepted, &rawResp);
        if (accRc != 0) {
            lastError_ = accRc;
            setBanner(QStringLiteral("Role handover GETACCMST (0x91) failed: ") + errnoLabel(accRc), true);
            appendLog(QStringLiteral("[MASTER] GETACCMST(0x91) -> ") + errnoLabel(accRc));
            return lastError_;
        }
        const std::uint8_t expected =
            core::R8I3cMasterController::encodeOddParityAddr7(static_cast<std::uint8_t>(addr7));
        if (!accepted) {
#ifdef EPROTO
            lastError_ = -EPROTO;
#else
            lastError_ = -EIO;
#endif
            const QString msg = QStringLiteral("Role handover rejected by GETACCMST (got 0x") +
                                hexU8(rawResp) + QStringLiteral(", expected odd-parity 0x") +
                                hexU8(expected) + QStringLiteral("); opcode 0x23 suppressed.");
            setBanner(msg, true);
            appendLog(QStringLiteral("[MASTER] ") + msg);
            return lastError_;
        }

        core::R8I3cHostFrameFields f;
        f.opcode = core::R8I3cMasterController::kOpRoleHandover;
        f.addrOrOffset = addr8;
        const core::R8I3cFrame64 frame = core::encodeArbiFrame(f);
        const int rc = uartSession_->sendFrame(frame);
        lastError_ = rc < 0 ? rc : 0;
        if (masterFramePreviewEdit_) {
            masterFramePreviewEdit_->setText(formatBytesSpacedHex(frame.data(), frame.size()));
        }
        if (lastError_ == 0) {
            (void)requestMasterRoleRelinquish();
        }
        setBanner(lastError_ == 0 ? QStringLiteral("Role handover accepted via GETACCMST (0x91); sent 0x23.")
                                  : QStringLiteral("Role handover failed: ") + errnoLabel(lastError_),
                  lastError_ != 0);
        appendLog(QStringLiteral("[MASTER] Role Handover -> ") + errnoLabel(lastError_));
        return lastError_;
    }

    core::R8I3cTransactionRequest req;
    req.startTxMode = mapUiModeToStartTxMode(uiMode);
    req.isI2c = isI2c;
    req.addr7 = static_cast<std::uint8_t>(addr7);
    req.wrLen = wrLen;
    req.rdLen = rdLen;
    req.wrPayload = payload;
    const core::R8I3cTransactionResult res = masterCtrl_->startTransaction(req);
    lastError_ = res.error;
    if (masterFramePreviewEdit_) {
        masterFramePreviewEdit_->setText(formatBytesSpacedHex(res.txFrame.data(), res.txFrame.size()));
    }
    if (!payload.empty()) {
        (void)masterWrGrid_.loadBytes(payload.data(), std::min<std::size_t>(payload.size(), 64u));
        if (currentGridBuffer_ == GridMasterWr) syncGridTableFromCore();
    }
    const QString msg = (res.error == 0)
                            ? QStringLiteral("Master TX sent (opcode 0x") + hexU8(res.sentOpcode) +
                                  QStringLiteral(", frameSent=") + (res.frameSent ? QStringLiteral("true") : QStringLiteral("false")) +
                                  QStringLiteral(")")
                            : QStringLiteral("Master TX failed: ") + errnoLabel(res.error);
    setBanner(msg, res.error != 0);
    appendLog(QStringLiteral("[MASTER] ") + msg);
    return res.error;
}

// ============================================================================
// 5. Master CCC & Defining Byte (`master-ccc`)
// ============================================================================

void R9D13I3cSuitePanel::onMasterCccChanged(int index) {
    const std::vector<core::R8I3cCccDescriptor> &cccs = core::r84S10CccCatalog();
    if (index < 0 || static_cast<std::size_t>(index) >= cccs.size()) return;
    const core::R8I3cCccDescriptor &desc = cccs[static_cast<std::size_t>(index)];
    if (masterCccAddrEdit_) {
        masterCccAddrEdit_->setText(desc.isDirect ? QStringLiteral("10") : QStringLiteral("7E"));
    }
    if (masterCccWrLenSpin_) masterCccWrLenSpin_->setValue(static_cast<int>(desc.autoWrLen));
    if (masterCccRdLenSpin_) masterCccRdLenSpin_->setValue(static_cast<int>(desc.autoRdLen));
}

QString R9D13I3cSuitePanel::previewMasterCccFrame() {
    const std::vector<core::R8I3cCccDescriptor> &cccs = core::r84S10CccCatalog();
    const std::vector<core::R8I3cDefiningByteDescriptor> &defs = core::r84S10DefBytes();
    const int cccIdx = masterCccCombo_ ? masterCccCombo_->currentIndex() : 0;
    if (cccIdx < 0 || static_cast<std::size_t>(cccIdx) >= cccs.size()) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Invalid CCC selection."), true);
        return QString();
    }
    std::uint32_t addr7 = 0u;
    if (!masterCccAddrEdit_ || !parseHexU32Strict(masterCccAddrEdit_->text(), addr7, 0x7Fu)) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Invalid CCC target 7-bit address (expected 0x00..0x7F)."), true);
        return QString();
    }
    std::vector<std::uint8_t> extra;
    QString parseErr;
    if (masterCccPayloadEdit_ &&
        !parseHexByteList(masterCccPayloadEdit_->text(), extra, 30u, &parseErr)) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Invalid CCC payload: ") + parseErr, true);
        return QString();
    }

    const core::R8I3cCccDescriptor &ccc = cccs[static_cast<std::size_t>(cccIdx)];
    const bool useDef = masterUseDefByteCheck_ && masterUseDefByteCheck_->isChecked();
    const int defIdx = masterDefByteCombo_ ? masterDefByteCombo_->currentIndex() : 0;
    const std::uint8_t defVal = (defIdx >= 0 && static_cast<std::size_t>(defIdx) < defs.size())
                                    ? defs[static_cast<std::size_t>(defIdx)].value
                                    : 0u;
    const std::uint8_t rdLen = masterCccRdLenSpin_ ? static_cast<std::uint8_t>(masterCccRdLenSpin_->value()) : 0u;

    core::R8I3cHostFrameFields f;
    f.addrOrOffset = static_cast<std::uint8_t>(addr7 << 1u);
    f.ccc = ccc.code;
    f.rdLen = rdLen;
    f.wrLen = static_cast<std::uint8_t>(extra.size());
    f.payload = extra;
    if (useDef) {
        f.hasDefByte = 1u;
        f.defByte = defVal;
        f.opcode = (rdLen >= 1u)
                       ? static_cast<std::uint8_t>(core::R8I3cMasterController::kOpDefByteRead)
                       : static_cast<std::uint8_t>(core::R8I3cMasterController::kOpDefByteWrite);
    } else if (rdLen != 0u) {
        f.opcode = static_cast<std::uint8_t>(core::R8I3cMasterController::kOpDirectCccRead);
    } else if (addr7 == 0x7Eu) {
        f.opcode = static_cast<std::uint8_t>(core::R8I3cMasterController::kOpBroadcastCccWrite);
    } else {
        f.opcode = static_cast<std::uint8_t>(core::R8I3cMasterController::kOpDirectCccWrite);
    }

    const core::R8I3cFrame64 frame = core::encodeArbiFrame(f);
    const QString hexStr = formatBytesSpacedHex(frame.data(), frame.size());
    if (masterCccPreviewEdit_) masterCccPreviewEdit_->setText(hexStr);
    lastError_ = 0;
    setBanner(QStringLiteral("Encoded CCC preview: ") + QString::fromLatin1(ccc.label) +
                  QStringLiteral(" -> opcode 0x") + hexU8(f.opcode),
              false);
    return hexStr;
}

int R9D13I3cSuitePanel::executeMasterCcc() {
    const std::vector<core::R8I3cCccDescriptor> &cccs = core::r84S10CccCatalog();
    const std::vector<core::R8I3cDefiningByteDescriptor> &defs = core::r84S10DefBytes();
    const int cccIdx = masterCccCombo_ ? masterCccCombo_->currentIndex() : 0;
    if (cccIdx < 0 || static_cast<std::size_t>(cccIdx) >= cccs.size()) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Invalid CCC selection."), true);
        return lastError_;
    }
    std::uint32_t addr7 = 0u;
    if (!masterCccAddrEdit_ || !parseHexU32Strict(masterCccAddrEdit_->text(), addr7, 0x7Fu)) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Invalid CCC target 7-bit address (expected 0x00..0x7F)."), true);
        return lastError_;
    }
    std::vector<std::uint8_t> extra;
    QString parseErr;
    if (masterCccPayloadEdit_ &&
        !parseHexByteList(masterCccPayloadEdit_->text(), extra, 30u, &parseErr)) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Invalid CCC payload: ") + parseErr, true);
        return lastError_;
    }

    const core::R8I3cCccDescriptor &ccc = cccs[static_cast<std::size_t>(cccIdx)];
    const bool useDef = masterUseDefByteCheck_ && masterUseDefByteCheck_->isChecked();
    const int defIdx = masterDefByteCombo_ ? masterDefByteCombo_->currentIndex() : 0;
    const std::uint8_t defVal = (defIdx >= 0 && static_cast<std::size_t>(defIdx) < defs.size())
                                    ? defs[static_cast<std::size_t>(defIdx)].value
                                    : 0u;
    const std::uint8_t rdLen = masterCccRdLenSpin_ ? static_cast<std::uint8_t>(masterCccRdLenSpin_->value()) : 0u;

    const QString details = QStringLiteral("Send I3C CCC ") + QString::fromLatin1(ccc.label) +
                            QStringLiteral(" to addr 0x") + hexU8(static_cast<std::uint8_t>(addr7)) +
                            (useDef ? QStringLiteral(" with DefByte 0x") + hexU8(defVal) : QString()) +
                            QStringLiteral(" (rdLen=") + QString::number(rdLen) + QStringLiteral(")?");
    if (!confirmBusWrite(QStringLiteral("Confirm I3C Master CCC"), details)) {
        return -ECANCELED;
    }

    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("Master CCC failed: UART not connected."), true);
        return lastError_;
    }

    core::R8I3cTransactionRequest req;
    req.startTxMode = useDef ? 9u : 3u;
    req.isI2c = false;
    req.addr7 = static_cast<std::uint8_t>(addr7);
    req.rdLen = rdLen;
    req.wrPayload.push_back(ccc.code);
    if (useDef) {
        req.wrPayload.push_back(defVal);
    }
    req.wrPayload.insert(req.wrPayload.end(), extra.begin(), extra.end());
    req.wrLen = static_cast<std::uint8_t>(req.wrPayload.size());

    const core::R8I3cTransactionResult res = masterCtrl_->startTransaction(req);
    lastError_ = res.error;
    if (masterCccPreviewEdit_) {
        masterCccPreviewEdit_->setText(formatBytesSpacedHex(res.txFrame.data(), res.txFrame.size()));
    }
    const QString msg = (res.error == 0)
                            ? QStringLiteral("Sent CCC ") + QString::fromLatin1(ccc.label) +
                                  QStringLiteral(" (opcode 0x") + hexU8(res.sentOpcode) + QStringLiteral(")")
                            : QStringLiteral("Master CCC failed: ") + errnoLabel(res.error);
    setBanner(msg, res.error != 0);
    appendLog(QStringLiteral("[MASTER-CCC] ") + msg);
    return res.error;
}

// ============================================================================
// 6. Slave Status (`slave-status`)
// ============================================================================

void R9D13I3cSuitePanel::populateSlaveStatusTable(const core::R8I3cSlaveStatus &st) {
    if (!slaveStatusTable_) return;
    struct RowEntry {
        const char *name;
        QString val;
    };
    const RowEntry rows[22] = {
        {"currentOffset", QStringLiteral("0x") + hexU8(st.currentOffset)},
        {"newAssignedAddress", QStringLiteral("0x") + hexU8(st.newAssignedAddress)},
        {"addressAssigned", st.addressAssigned ? QStringLiteral("1 (true)") : QStringLiteral("0 (false)")},
        {"i3cMode", st.i3cMode ? QStringLiteral("1 (I3C)") : QStringLiteral("0 (I2C)")},
        {"roleChanged", st.roleChanged ? QStringLiteral("1") : QStringLiteral("0")},
        {"slaveInWrite", st.slaveInWrite ? QStringLiteral("1") : QStringLiteral("0")},
        {"slaveInRead", st.slaveInRead ? QStringLiteral("1") : QStringLiteral("0")},
        {"slaveReadDone", st.slaveReadDone ? QStringLiteral("1") : QStringLiteral("0")},
        {"slaveWriteReady", st.slaveWriteReady ? QStringLiteral("1") : QStringLiteral("0")},
        {"ddrCrcError", st.ddrCrcError ? QStringLiteral("1") : QStringLiteral("0")},
        {"ddrFatalError", st.ddrFatalError ? QStringLiteral("1") : QStringLiteral("0")},
        {"ddrParError", st.ddrParError ? QStringLiteral("1") : QStringLiteral("0")},
        {"parError", st.parError ? QStringLiteral("1") : QStringLiteral("0")},
        {"slaveTBitError", st.slaveTBitError ? QStringLiteral("1") : QStringLiteral("0")},
        {"bytesSent", QString::number(st.bytesSent)},
        {"bytesWrittenTo", QString::number(st.bytesWrittenTo)},
        {"currentOutputDataRate", QString::number(st.currentOutputDataRate)},
        {"maxWrLenOut", QString::number(st.maxWrLenOut)},
        {"maxRdLenOut", QString::number(st.maxRdLenOut)},
        {"totalSlaves", QString::number(st.totalSlaves)},
        {"ibiLenOut", QString::number(st.ibiLenOut)},
        {"initialOffset", QStringLiteral("0x") + hexU8(st.initialOffset)}
    };

    slaveStatusTable_->setRowCount(22);
    for (int i = 0; i < 22; ++i) {
        slaveStatusTable_->setItem(i, 0, new QTableWidgetItem(QString::fromLatin1(rows[i].name)));
        slaveStatusTable_->setItem(i, 1, new QTableWidgetItem(rows[i].val));
    }
}

int R9D13I3cSuitePanel::readLiveSlaveStatus() {
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("Slave status read failed: UART not connected."), true);
        return lastError_;
    }
    lastError_ = slaveCtrl_->updateSlaveStatus(&lastSlaveStatus_);
    if (lastError_ == 0) {
        populateSlaveStatusTable(lastSlaveStatus_);
    }
    setBanner(lastError_ == 0 ? QStringLiteral("Read live Slave status (opcode 0x28, 22 fields).")
                              : QStringLiteral("Slave status read failed: ") + errnoLabel(lastError_),
              lastError_ != 0);
    appendLog(QStringLiteral("[SLAVE] updateSlaveStatus(0x28) -> ") + errnoLabel(lastError_));
    return lastError_;
}

bool R9D13I3cSuitePanel::decodeOfflineSlaveStatusHex(const QString &hexText) {
    std::vector<std::uint8_t> bytes;
    QString parseErr;
    if (!parseHexByteList(hexText, bytes, 16u, &parseErr) || bytes.size() != 16u) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Offline Slave status decode requires exactly 16 hex bytes") +
                      (parseErr.isEmpty() ? QString() : QStringLiteral(": ") + parseErr),
                  true);
        return false;
    }
    lastSlaveStatus_ = core::R8I3cSlaveController::unpackStatusPayload(bytes.data());
    populateSlaveStatusTable(lastSlaveStatus_);
    lastError_ = 0;
    setBanner(QStringLiteral("Decoded offline 16-byte Slave status (addr=0x") +
                  hexU8(lastSlaveStatus_.newAssignedAddress) + QStringLiteral(")."),
              false);
    return true;
}

// ============================================================================
// 7. Slave TX & Control (`slave-tx`)
// ============================================================================

QString R9D13I3cSuitePanel::previewSlaveTxFrame() {
    const std::uint8_t offset = slaveTxOffsetSpin_ ? static_cast<std::uint8_t>(slaveTxOffsetSpin_->value()) : 0u;
    std::vector<std::uint8_t> payload;
    QString parseErr;
    if (slaveTxPayloadEdit_ &&
        !parseHexByteList(slaveTxPayloadEdit_->text(), payload, 32u, &parseErr)) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Invalid Slave TX payload: ") + parseErr, true);
        return QString();
    }
    if (static_cast<std::size_t>(offset) + payload.size() > 256u) {
        lastError_ = -ERANGE;
        setBanner(QStringLiteral("Slave TX offset + length exceeds 256-byte buffer."), true);
        return QString();
    }
    core::R8I3cHostFrameFields f;
    f.opcode = core::R8I3cSlaveController::kOpSetTxBuffer;
    f.wrLen = static_cast<std::uint8_t>(payload.size());
    f.addrOrOffset = offset;
    if (protocolMode_ == core::R84S10Mode::SafeHardwareWrite) {
        f.payload = payload;
    }
    const core::R8I3cFrame64 frame = core::encodeArbiFrame(f);
    const QString hexStr = formatBytesSpacedHex(frame.data(), frame.size());
    if (slaveTxPreviewEdit_) slaveTxPreviewEdit_->setText(hexStr);
    lastError_ = 0;
    setBanner(QStringLiteral("Encoded Slave TX 0x29 preview (offset=0x") + hexU8(offset) +
                  QStringLiteral(", len=") + QString::number(static_cast<int>(payload.size())) + QStringLiteral(")."),
              false);
    return hexStr;
}

int R9D13I3cSuitePanel::executeSlaveTxChunk() {
    const std::uint8_t offset = slaveTxOffsetSpin_ ? static_cast<std::uint8_t>(slaveTxOffsetSpin_->value()) : 0u;
    std::vector<std::uint8_t> payload;
    QString parseErr;
    if (slaveTxPayloadEdit_ &&
        !parseHexByteList(slaveTxPayloadEdit_->text(), payload, 32u, &parseErr)) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Invalid Slave TX payload: ") + parseErr, true);
        return lastError_;
    }
    if (static_cast<std::size_t>(offset) + payload.size() > 256u) {
        lastError_ = -ERANGE;
        setBanner(QStringLiteral("Slave TX offset + length exceeds 256-byte buffer."), true);
        return lastError_;
    }

    const QString details = QStringLiteral("Write ") + QString::number(static_cast<int>(payload.size())) +
                            QStringLiteral(" byte(s) to Slave TX buffer at offset 0x") + hexU8(offset) +
                            QStringLiteral(" (opcode 0x29)?");
    if (!confirmBusWrite(QStringLiteral("Confirm Slave TX Write (0x29)"), details)) {
        return -ECANCELED;
    }

    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("Slave TX write failed: UART not connected."), true);
        return lastError_;
    }

    const core::R8I3cSlaveTxResult res = slaveCtrl_->setTxBuffer(
        offset, payload.empty() ? nullptr : payload.data(), payload.size());
    lastError_ = res.error;
    if (slaveTxPreviewEdit_) {
        slaveTxPreviewEdit_->setText(formatBytesSpacedHex(res.txFrame.data(), res.txFrame.size()));
    }
    if (res.error == 0) {
        std::vector<std::uint8_t> buf = slaveTxGrid_.dumpBytes();
        if (buf.size() == 256u && !payload.empty()) {
            std::memcpy(&buf[offset], payload.data(), payload.size());
            (void)slaveTxGrid_.loadBytes(buf.data(), buf.size());
            if (currentGridBuffer_ == GridSlaveTx) syncGridTableFromCore();
        }
    }
    const QString msg = (res.error == 0)
                            ? QStringLiteral("Slave TX chunk written (offset=0x") + hexU8(offset) +
                                  QStringLiteral(", frame[11]=0x") + hexU8(res.txFrame[11]) + QStringLiteral(")")
                            : QStringLiteral("Slave TX write failed: ") + errnoLabel(res.error);
    setBanner(msg, res.error != 0);
    appendLog(QStringLiteral("[SLAVE-TX] ") + msg);
    return res.error;
}

int R9D13I3cSuitePanel::executeSlaveWriteFullTx256() {
    if (!confirmBusWrite(QStringLiteral("Confirm Slave Full 256-B TX Write"),
                         QStringLiteral("Write all 256 bytes from the Slave TX Spreadsheet Grid (8 x 32-byte 0x29 chunks)?"))) {
        return -ECANCELED;
    }
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("Slave full TX write failed: UART not connected."), true);
        return lastError_;
    }
    const std::vector<std::uint8_t> raw = slaveTxGrid_.dumpBytes();
    std::array<std::uint8_t, 256> buf;
    buf.fill(0u);
    const std::size_t n = std::min<std::size_t>(raw.size(), 256u);
    if (n > 0u) std::memcpy(buf.data(), raw.data(), n);
    lastError_ = slaveCtrl_->writeFullTxBuffer256(buf);
    setBanner(lastError_ == 0 ? QStringLiteral("Wrote full 256-byte Slave TX buffer (8 x 32 B).")
                              : QStringLiteral("Slave full TX write failed: ") + errnoLabel(lastError_),
              lastError_ != 0);
    appendLog(QStringLiteral("[SLAVE-TX] writeFullTxBuffer256 -> ") + errnoLabel(lastError_));
    return lastError_;
}

int R9D13I3cSuitePanel::runSlaveConfigure() {
    if (!confirmBusWrite(QStringLiteral("Confirm Slave Configure (0x23)"),
                         QStringLiteral("Switch STM32 I3C dongle into Slave mode (opcode 0x23)?"))) {
        return -ECANCELED;
    }
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("Slave configure failed: UART not connected."), true);
        return lastError_;
    }
    lastError_ = slaveCtrl_->configureComport();
    setBanner(lastError_ == 0 ? QStringLiteral("Slave mode configured (opcode 0x23).")
                              : QStringLiteral("Slave configure failed: ") + errnoLabel(lastError_),
              lastError_ != 0);
    appendLog(QStringLiteral("[SLAVE] configureComport(0x23) -> ") + errnoLabel(lastError_));
    return lastError_;
}

int R9D13I3cSuitePanel::runSlaveInitConfig() {
    if (!confirmBusWrite(QStringLiteral("Confirm Slave Write Config (0x26)"),
                         QStringLiteral("Write 32-byte Slave configuration block to dongle (opcode 0x26)?"))) {
        return -ECANCELED;
    }
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("Slave config write failed: UART not connected."), true);
        return lastError_;
    }
    lastError_ = slaveCtrl_->initialize();
    setBanner(lastError_ == 0 ? QStringLiteral("Slave 32-byte config written (opcode 0x26).")
                              : QStringLiteral("Slave config write failed: ") + errnoLabel(lastError_),
              lastError_ != 0);
    appendLog(QStringLiteral("[SLAVE] initialize(0x26) -> ") + errnoLabel(lastError_));
    return lastError_;
}

int R9D13I3cSuitePanel::runSlaveHotJoin(bool enable) {
    if (!confirmBusWrite(QStringLiteral("Confirm Slave HotJoin (0x2B)"),
                         QStringLiteral("Issue Slave HotJoin (enable=") +
                             (enable ? QStringLiteral("true") : QStringLiteral("false")) +
                             QStringLiteral(", opcode 0x2B)?"))) {
        return -ECANCELED;
    }
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("Slave HotJoin failed: UART not connected."), true);
        return lastError_;
    }
    lastError_ = slaveCtrl_->doHotJoin(enable);
    setBanner(lastError_ == 0 ? QStringLiteral("Slave HotJoin sent (opcode 0x2B).")
                              : QStringLiteral("Slave HotJoin failed: ") + errnoLabel(lastError_),
              lastError_ != 0);
    appendLog(QStringLiteral("[SLAVE] doHotJoin(0x2B) -> ") + errnoLabel(lastError_));
    return lastError_;
}

int R9D13I3cSuitePanel::runSlaveRequestMastership() {
    if (!confirmBusWrite(QStringLiteral("Confirm Slave Request Mastership (0x2D)"),
                         QStringLiteral("Issue I3C Slave Request Mastership (opcode 0x2D)?"))) {
        return -ECANCELED;
    }
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("Request Mastership failed: UART not connected."), true);
        return lastError_;
    }
    lastError_ = slaveCtrl_->requestMastership();
    setBanner(lastError_ == 0 ? QStringLiteral("Slave Request Mastership sent (opcode 0x2D).")
                              : QStringLiteral("Request Mastership failed: ") + errnoLabel(lastError_),
              lastError_ != 0);
    appendLog(QStringLiteral("[SLAVE] requestMastership(0x2D) -> ") + errnoLabel(lastError_));
    return lastError_;
}

bool R9D13I3cSuitePanel::beginSlaveSwitchToMaster() {
    if (slaveCtrl_) {
        core::R8I3cWizardSession *mWiz = slaveCtrl_->beginSwitchToMasterWizard(
            [this](const core::R8I3cSelectionKit &masterKit) {
                activeKit_ = masterKit;
                appendLog(QStringLiteral("[SLAVE] Switch-to-Master wizard completed -> switched kit to Master."));
            });
        if (mWiz) {
            wizardSession_.reset(new core::R8I3cWizardSession(core::R8I3cWizardKind::MasterOnly, mWiz->kit()));
            wizardSession_->show();
            syncUiFromWizard();
            if (suiteTabs_) suiteTabs_->setCurrentIndex(0);
            setBanner(QStringLiteral("Switch-to-Master MasterOnly wizard opened (1->2->5)."), false);
            return true;
        }
    }
    resetWizard(core::R8I3cWizardKind::MasterOnly);
    if (suiteTabs_) suiteTabs_->setCurrentIndex(0);
    setBanner(QStringLiteral("Switch-to-Master MasterOnly wizard opened (offline)."), false);
    return true;
}

// ============================================================================
// 8. Slave RX (`slave-rx`)
// ============================================================================

int R9D13I3cSuitePanel::readSlaveRxChunk() {
    const std::uint8_t offset = slaveRxOffsetSpin_ ? static_cast<std::uint8_t>(slaveRxOffsetSpin_->value()) : 0u;
    const std::size_t len = slaveRxLenSpin_ ? static_cast<std::size_t>(slaveRxLenSpin_->value()) : 16u;
    if (len == 0u || len > 32u || static_cast<std::size_t>(offset) + len > 256u) {
        lastError_ = -ERANGE;
        setBanner(QStringLiteral("Slave RX offset + length out of 256-byte bounds."), true);
        return lastError_;
    }
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("Slave RX read failed: UART not connected."), true);
        return lastError_;
    }

    std::uint8_t tmp[32];
    std::memset(tmp, 0, sizeof(tmp));
    lastError_ = slaveCtrl_->getRxBuffer(offset, len, tmp);
    if (lastError_ == 0) {
        const QString hexStr = formatBytesSpacedHex(tmp, len);
        if (slaveRxOutputEdit_) slaveRxOutputEdit_->setText(hexStr);
        std::vector<std::uint8_t> buf = slaveRxGrid_.dumpBytes();
        if (buf.size() == 256u) {
            std::memcpy(&buf[offset], tmp, len);
            (void)slaveRxGrid_.loadBytes(buf.data(), buf.size());
            if (currentGridBuffer_ == GridSlaveRx) syncGridTableFromCore();
        }
        setBanner(QStringLiteral("Read ") + QString::number(static_cast<int>(len)) +
                      QStringLiteral(" Slave RX byte(s) at offset 0x") + hexU8(offset) + QStringLiteral("."),
                  false);
        appendLog(QStringLiteral("[SLAVE-RX] offset=0x") + hexU8(offset) + QStringLiteral(" -> ") + hexStr);
    } else {
        setBanner(QStringLiteral("Slave RX read failed: ") + errnoLabel(lastError_), true);
        appendLog(QStringLiteral("[SLAVE-RX] getRxBuffer(0x2A) -> ") + errnoLabel(lastError_));
    }
    return lastError_;
}

int R9D13I3cSuitePanel::readSlaveFullRx256() {
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("Slave full RX read failed: UART not connected."), true);
        return lastError_;
    }
    std::array<std::uint8_t, 256> buf;
    buf.fill(0u);
    lastError_ = slaveCtrl_->readFullRxBuffer256(buf);
    if (lastError_ == 0) {
        (void)slaveRxGrid_.loadBytes(buf.data(), buf.size());
        if (slaveRxOutputEdit_) {
            slaveRxOutputEdit_->setText(formatBytesSpacedHex(buf.data(), 32u));
        }
        if (currentGridBuffer_ == GridSlaveRx) syncGridTableFromCore();
    }
    setBanner(lastError_ == 0 ? QStringLiteral("Read full 256-byte Slave RX buffer into grid.")
                              : QStringLiteral("Slave full RX read failed: ") + errnoLabel(lastError_),
              lastError_ != 0);
    appendLog(QStringLiteral("[SLAVE-RX] readFullRxBuffer256 -> ") + errnoLabel(lastError_));
    return lastError_;
}

int R9D13I3cSuitePanel::pollSlaveEventsOnce() {
    if (!ensureLiveControllers() || !isUartConnected()) {
        lastError_ = -ENODEV;
        setBanner(QStringLiteral("Poll Slave events failed: UART not connected."), true);
        return lastError_;
    }
    const core::R8I3cPollStepResult pr = slaveCtrl_->pollReceiveStep();
    const core::R8I3cSlaveEventSummary ev = slaveCtrl_->processPendingEvents();
    applySlaveEventSummary(ev);
    lastError_ = pr.error;
    setBanner(pr.error == 0 ? QStringLiteral("Polled Slave RX events (lines=") +
                                  QString::number(static_cast<int>(ev.logLines.size())) + QStringLiteral(").")
                            : QStringLiteral("Slave event poll error: ") + errnoLabel(pr.error),
              pr.error != 0);
    return pr.error;
}

void R9D13I3cSuitePanel::applyMasterEventSummary(const core::R8I3cMasterEventSummary &summary) {
    for (std::size_t i = 0u; i < summary.logLines.size(); ++i) {
        appendLog(QStringLiteral("[MASTER-EVT] ") + QString::fromStdString(summary.logLines[i]).trimmed());
    }
    if (summary.busCharUpdated && masterCtrl_) {
        lastMasterBusChar_ = masterCtrl_->busCharacteristics();
        updateMasterBusReadout();
    }
    if (!summary.lastRdBytes.empty()) {
        (void)masterRdGrid_.loadBytes(summary.lastRdBytes.data(),
                                      std::min<std::size_t>(summary.lastRdBytes.size(), 64u));
        if (currentGridBuffer_ == GridMasterRd) syncGridTableFromCore();
    }
    if (!summary.errors.empty()) {
        lastErrorDecode_ = summary.errors.back();
        if (errResultEdit_) errResultEdit_->setPlainText(QString::fromStdString(lastErrorDecode_.combinedLog));
    }
    if (!summary.entdaaSlaves.empty()) {
        lastEntdaaDecode_ = summary.entdaaSlaves.back();
        populateEntdaaTable(lastEntdaaDecode_);
        if (entdaaLogEdit_) entdaaLogEdit_->setPlainText(QString::fromStdString(lastEntdaaDecode_.formattedLog));
    }
}

void R9D13I3cSuitePanel::applySlaveEventSummary(const core::R8I3cSlaveEventSummary &summary) {
    for (std::size_t i = 0u; i < summary.logLines.size(); ++i) {
        appendLog(QStringLiteral("[SLAVE-EVT] ") + QString::fromStdString(summary.logLines[i]).trimmed());
    }
    if (!summary.errors.empty()) {
        lastErrorDecode_ = summary.errors.back();
        if (errResultEdit_) errResultEdit_->setPlainText(QString::fromStdString(lastErrorDecode_.combinedLog));
    }
    if (summary.hotJoinAcked) {
        lastSlaveStatus_.newAssignedAddress = summary.dynamicAddress;
        lastSlaveStatus_.addressAssigned = true;
        populateSlaveStatusTable(lastSlaveStatus_);
    }
}

// ============================================================================
// 9. Spreadsheet & Register Grid (`grid`, CSV/JSON + Formulas)
// ============================================================================

core::R8I3cRegisterGrid &R9D13I3cSuitePanel::activeGrid() {
    switch (currentGridBuffer_) {
    case GridMasterRd: return masterRdGrid_;
    case GridSlaveTx: return slaveTxGrid_;
    case GridSlaveRx: return slaveRxGrid_;
    case GridMasterWr:
    default:
        return masterWrGrid_;
    }
}

const core::R8I3cRegisterGrid &R9D13I3cSuitePanel::activeGrid() const {
    return registerGrid(currentGridBuffer_);
}

std::uint32_t R9D13I3cSuitePanel::cellWidthMask(core::R8I3cGridViewMode mode) {
    switch (mode) {
    case core::R8I3cGridViewMode::Byte: return 0xFFu;
    case core::R8I3cGridViewMode::Word: return 0xFFFFu;
    case core::R8I3cGridViewMode::Dword: return 0xFFFFFFFFu;
    }
    return 0xFFu;
}

void R9D13I3cSuitePanel::setGridBufferIndex(int bufferIndex) {
    if (bufferIndex < 0 || bufferIndex > 3) return;
    currentGridBuffer_ = bufferIndex;
    if (gridBufferCombo_ && gridBufferCombo_->currentIndex() != bufferIndex) {
        gridBufferCombo_->setCurrentIndex(bufferIndex);
    }
    if (gridViewModeCombo_) {
        const int vmIdx = static_cast<int>(activeGrid().viewMode());
        if (gridViewModeCombo_->currentIndex() != vmIdx) {
            gridViewModeCombo_->setCurrentIndex(vmIdx);
        }
    }
    syncGridTableFromCore();
}

void R9D13I3cSuitePanel::setGridViewMode(core::R8I3cGridViewMode mode) {
    (void)activeGrid().setViewMode(mode);
    if (gridViewModeCombo_) {
        const int idx = static_cast<int>(mode);
        if (gridViewModeCombo_->currentIndex() != idx) {
            gridViewModeCombo_->setCurrentIndex(idx);
        }
    }
    syncGridTableFromCore();
    recalculateGridFormulas();
}

void R9D13I3cSuitePanel::syncGridToController(int bufferIndex) {
    if (bufferIndex == GridMasterWr && masterCtrl_) {
        const std::vector<std::uint8_t> raw = masterWrGrid_.dumpBytes();
        (void)masterCtrl_->wrGrid().loadBytes(raw.data(), raw.size());
    } else if (bufferIndex == GridMasterRd && masterCtrl_) {
        const std::vector<std::uint8_t> raw = masterRdGrid_.dumpBytes();
        (void)masterCtrl_->rdGrid().loadBytes(raw.data(), raw.size());
    } else if (bufferIndex == GridSlaveTx && slaveCtrl_) {
        const std::vector<std::uint8_t> raw = slaveTxGrid_.dumpBytes();
        (void)slaveCtrl_->txGrid().loadBytes(raw.data(), raw.size());
    } else if (bufferIndex == GridSlaveRx && slaveCtrl_) {
        const std::vector<std::uint8_t> raw = slaveRxGrid_.dumpBytes();
        (void)slaveCtrl_->rxGrid().loadBytes(raw.data(), raw.size());
    }
}

void R9D13I3cSuitePanel::syncControllerToGrid(int bufferIndex) {
    if (bufferIndex == GridMasterWr && masterCtrl_) {
        const std::vector<std::uint8_t> raw = masterCtrl_->wrGrid().dumpBytes();
        (void)masterWrGrid_.loadBytes(raw.data(), raw.size());
    } else if (bufferIndex == GridMasterRd && masterCtrl_) {
        const std::vector<std::uint8_t> raw = masterCtrl_->rdGrid().dumpBytes();
        (void)masterRdGrid_.loadBytes(raw.data(), raw.size());
    } else if (bufferIndex == GridSlaveTx && slaveCtrl_) {
        const std::vector<std::uint8_t> raw = slaveCtrl_->txGrid().dumpBytes();
        (void)slaveTxGrid_.loadBytes(raw.data(), raw.size());
    } else if (bufferIndex == GridSlaveRx && slaveCtrl_) {
        const std::vector<std::uint8_t> raw = slaveCtrl_->rxGrid().dumpBytes();
        (void)slaveRxGrid_.loadBytes(raw.data(), raw.size());
    }
}

void R9D13I3cSuitePanel::syncGridTableFromCore() {
    if (!gridTable_) return;
    updatingGridUi_ = true;

    const core::R8I3cRegisterGrid &g = activeGrid();
    const int rows = static_cast<int>(g.rows());
    const int cols = static_cast<int>(g.cols());
    gridTable_->setRowCount(rows);
    gridTable_->setColumnCount(cols);

    const std::vector<std::string> rh = g.rowHeaders();
    const std::vector<std::string> ch = g.colHeaders();
    QStringList rowHdrs;
    QStringList colHdrs;
    for (std::size_t r = 0u; r < rh.size(); ++r) rowHdrs.push_back(QString::fromStdString(rh[r]));
    for (std::size_t c = 0u; c < ch.size(); ++c) {
        const QChar a1Col(static_cast<ushort>('A' + static_cast<int>(c)));
        colHdrs.push_back(QString::fromStdString(ch[c]) + QStringLiteral(" (") + QString(a1Col) + QStringLiteral(")"));
    }
    gridTable_->setVerticalHeaderLabels(rowHdrs);
    gridTable_->setHorizontalHeaderLabels(colHdrs);

    const QFontMetrics fm(gridTable_->font());
    const int colPx = std::max(44, g.columnPixelWidth(fm.height()) + 16);
    for (int c = 0; c < cols; ++c) {
        gridTable_->setColumnWidth(c, colPx);
    }

    const auto &fmap = cellFormulas_[static_cast<std::size_t>(currentGridBuffer_)];
    for (int r = 0; r < rows; ++r) {
        for (int c = 0; c < cols; ++c) {
            QTableWidgetItem *item = gridTable_->item(r, c);
            if (!item) {
                item = new QTableWidgetItem();
                gridTable_->setItem(r, c, item);
            }
            const QString valStr = QString::fromStdString(g.cellText(static_cast<std::size_t>(r),
                                                                     static_cast<std::size_t>(c)));
            item->setText(valStr);
            item->setTextAlignment(static_cast<int>(Qt::AlignRight | Qt::AlignVCenter));
            const auto fit = fmap.find(std::make_pair(r, c));
            if (fit != fmap.end()) {
                item->setData(Qt::UserRole, fit->second);
                item->setForeground(QBrush(QColor(0x00, 0x7a, 0x3d)));
                item->setToolTip(QStringLiteral("Formula: ") + fit->second + QStringLiteral(" -> 0x") + valStr);
            } else {
                item->setData(Qt::UserRole, QString());
                item->setForeground(QBrush(QColor(Qt::blue)));
                item->setToolTip(cellCoordA1(r, c) + QStringLiteral(" = 0x") + valStr);
            }
        }
    }

    updatingGridUi_ = false;
}

R9D13FormulaResult R9D13I3cSuitePanel::evalCellValueRecursive(
    int row,
    int col,
    std::vector<std::pair<int, int> > &stack,
    int depth) const {
    const core::R8I3cRegisterGrid &g = activeGrid();
    if (row < 0 || col < 0 ||
        static_cast<std::size_t>(row) >= g.rows() ||
        static_cast<std::size_t>(col) >= g.cols()) {
        R9D13FormulaResult err;
        err.ok = false;
        err.errorCode = QStringLiteral("#REF!");
        return err;
    }

    const std::pair<int, int> coord(row, col);
    for (std::size_t i = 0u; i < stack.size(); ++i) {
        if (stack[i] == coord) {
            R9D13FormulaResult err;
            err.ok = false;
            err.errorCode = QStringLiteral("#CYCLE!");
            return err;
        }
    }

    const auto &fmap = cellFormulas_[static_cast<std::size_t>(currentGridBuffer_)];
    const auto fit = fmap.find(coord);
    if (fit != fmap.end()) {
        stack.push_back(coord);
        const R9D13FormulaResult r = evalFormulaRecursive(fit->second, stack, depth + 1);
        stack.pop_back();
        return r;
    }

    std::uint32_t hexVal = 0u;
    const QString txt = QString::fromStdString(g.cellText(static_cast<std::size_t>(row),
                                                          static_cast<std::size_t>(col)));
    (void)parseHexU32Strict(txt, hexVal, 0xFFFFFFFFu);
    R9D13FormulaResult ok;
    ok.ok = true;
    ok.value = static_cast<double>(hexVal);
    return ok;
}

R9D13FormulaResult R9D13I3cSuitePanel::evalFormulaRecursive(
    const QString &formulaText,
    std::vector<std::pair<int, int> > &stack,
    int depth) const {
    if (depth > 32) {
        R9D13FormulaResult err;
        err.ok = false;
        err.errorCode = QStringLiteral("#ERR!");
        return err;
    }
    const core::R8I3cRegisterGrid &g = activeGrid();
    FormulaEvaluator evaluator(
        formulaText,
        static_cast<int>(g.rows()),
        static_cast<int>(g.cols()),
        [this, &stack, depth](int r, int c) -> R9D13FormulaResult {
            return evalCellValueRecursive(r, c, stack, depth + 1);
        });
    return evaluator.evaluate();
}

R9D13FormulaResult R9D13I3cSuitePanel::evaluateFormulaForActiveGrid(const QString &formulaText,
                                                                    int originRow,
                                                                    int originCol) const {
    std::vector<std::pair<int, int> > stack;
    if (originRow >= 0 && originCol >= 0) {
        stack.push_back(std::make_pair(originRow, originCol));
    }
    return evalFormulaRecursive(formulaText, stack, 0);
}

void R9D13I3cSuitePanel::recalculateGridFormulas() {
    auto &fmap = cellFormulas_[static_cast<std::size_t>(currentGridBuffer_)];
    core::R8I3cRegisterGrid &g = activeGrid();
    const std::uint32_t mask = cellWidthMask(g.viewMode());
    const int rows = static_cast<int>(g.rows());
    const int cols = static_cast<int>(g.cols());

    updatingGridUi_ = true;
    int errCount = 0;
    for (auto it = fmap.begin(); it != fmap.end(); ++it) {
        const int r = it->first.first;
        const int c = it->first.second;
        if (r < 0 || r >= rows || c < 0 || c >= cols) continue;

        const R9D13FormulaResult res = evaluateFormulaForActiveGrid(it->second, r, c);
        QTableWidgetItem *item = gridTable_ ? gridTable_->item(r, c) : nullptr;
        if (res.ok) {
            const std::uint32_t masked = doubleToSafeU32(res.value) & mask;
            const QString hexStr = QString::number(static_cast<unsigned long>(masked), 16).toUpper();
            (void)g.setCellText(static_cast<std::size_t>(r), static_cast<std::size_t>(c), hexStr.toStdString());
            if (item) {
                item->setText(hexStr);
                item->setData(Qt::UserRole, it->second);
                item->setForeground(QBrush(QColor(0x00, 0x7a, 0x3d)));
                item->setToolTip(QStringLiteral("Formula: ") + it->second +
                                 QStringLiteral(" -> 0x") + hexStr +
                                 QStringLiteral(" (") + QString::number(res.value, 'g', 10) + QStringLiteral(")"));
            }
        } else {
            ++errCount;
            if (item) {
                item->setText(res.errorCode);
                item->setData(Qt::UserRole, it->second);
                item->setForeground(QBrush(QColor(Qt::red)));
                item->setToolTip(QStringLiteral("Formula error: ") + it->second +
                                 QStringLiteral(" -> ") + res.errorCode);
            }
        }
    }
    updatingGridUi_ = false;
    syncGridToController(currentGridBuffer_);

    if (errCount > 0) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Recalculated spreadsheet with ") + QString::number(errCount) +
                      QStringLiteral(" formula error(s)."),
                  true);
    }
}

bool R9D13I3cSuitePanel::setGridCellInput(int row, int col, const QString &input) {
    core::R8I3cRegisterGrid &g = activeGrid();
    if (row < 0 || col < 0 ||
        static_cast<std::size_t>(row) >= g.rows() ||
        static_cast<std::size_t>(col) >= g.cols()) {
        lastError_ = -ERANGE;
        setBanner(QStringLiteral("Cell coordinates out of range."), true);
        return false;
    }

    const QString trimmed = input.trimmed();
    auto &fmap = cellFormulas_[static_cast<std::size_t>(currentGridBuffer_)];
    const std::pair<int, int> key(row, col);

    if (trimmed.startsWith(QLatin1Char('='))) {
        fmap[key] = trimmed;
        const R9D13FormulaResult res = evaluateFormulaForActiveGrid(trimmed, row, col);
        recalculateGridFormulas();
        if (!res.ok) {
            lastError_ = -EINVAL;
            setBanner(QStringLiteral("Formula error at ") + cellCoordA1(row, col) +
                          QStringLiteral(": ") + res.errorCode,
                      true);
            return false;
        }
        lastError_ = 0;
        setBanner(QStringLiteral("Evaluated ") + cellCoordA1(row, col) + QStringLiteral(" = ") +
                      QString::fromStdString(g.cellText(static_cast<std::size_t>(row),
                                                        static_cast<std::size_t>(col))),
                  false);
        return true;
    }

    fmap.erase(key);
    const int rc = g.setCellText(static_cast<std::size_t>(row),
                                 static_cast<std::size_t>(col),
                                 trimmed.toStdString());
    if (rc != 0) {
        lastError_ = rc;
        syncGridTableFromCore();
        recalculateGridFormulas();
        setBanner(QStringLiteral("Invalid hex cell value at ") + cellCoordA1(row, col) +
                      QStringLiteral(": ") + trimmed,
                  true);
        return false;
    }

    syncGridTableFromCore();
    recalculateGridFormulas();
    syncGridToController(currentGridBuffer_);
    lastError_ = 0;
    return true;
}

bool R9D13I3cSuitePanel::loadGridHexBytes(const QString &hexText) {
    core::R8I3cRegisterGrid &g = activeGrid();
    std::vector<std::uint8_t> bytes;
    QString err;
    if (!parseHexByteList(hexText, bytes, g.bufferBytes(), &err)) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Load grid hex failed: ") + err, true);
        return false;
    }
    cellFormulas_[static_cast<std::size_t>(currentGridBuffer_)].clear();
    const int rc = g.loadBytes(bytes.empty() ? nullptr : bytes.data(), bytes.size());
    lastError_ = rc;
    syncGridTableFromCore();
    syncGridToController(currentGridBuffer_);
    setBanner(rc == 0 ? QStringLiteral("Loaded ") + QString::number(static_cast<int>(bytes.size())) +
                            QStringLiteral(" byte(s) into active register grid.")
                      : QStringLiteral("Load grid bytes failed: ") + errnoLabel(rc),
              rc != 0);
    return rc == 0;
}

QString R9D13I3cSuitePanel::dumpGridHexBytes() const {
    const std::vector<std::uint8_t> bytes = activeGrid().dumpBytes();
    return formatBytesSpacedHex(bytes.data(), bytes.size());
}

QString R9D13I3cSuitePanel::exportGridToCsv() const {
    if (!gridTable_) return QString();
    // Export formula strings where present, otherwise canonical cell values!
    QStringList lines;
    const int cols = gridTable_->columnCount();
    const int rows = gridTable_->rowCount();
    const auto &fmap = cellFormulas_[static_cast<std::size_t>(currentGridBuffer_)];

    QStringList headers;
    headers.reserve(cols);
    for (int c = 0; c < cols; ++c) {
        const QTableWidgetItem *hdr = gridTable_->horizontalHeaderItem(c);
        headers.push_back(r9CsvEscapeCell(hdr ? hdr->text() : QString::number(c)));
    }
    lines.push_back(headers.join(QLatin1Char(',')));

    for (int r = 0; r < rows; ++r) {
        QStringList cells;
        cells.reserve(cols);
        for (int c = 0; c < cols; ++c) {
            const auto fit = fmap.find(std::make_pair(r, c));
            if (fit != fmap.end()) {
                cells.push_back(r9CsvEscapeCell(fit->second));
            } else {
                const QTableWidgetItem *item = gridTable_->item(r, c);
                cells.push_back(r9CsvEscapeCell(item ? item->text() : QString()));
            }
        }
        lines.push_back(cells.join(QLatin1Char(',')));
    }
    return lines.join(QLatin1Char('\n')) + QLatin1Char('\n');
}

bool R9D13I3cSuitePanel::importGridFromCsv(const QString &csvText) {
    const std::vector<QStringList> rows = parseCsvRows(csvText);
    if (rows.empty()) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("CSV import failed: empty CSV input."), true);
        return false;
    }

    core::R8I3cRegisterGrid &g = activeGrid();
    const int gridRows = static_cast<int>(g.rows());
    const int gridCols = static_cast<int>(g.cols());

    // Detect optional header row (if row 0 contains non-hex non-formula label like "0 (A)")
    std::size_t startRow = 0u;
    if (!rows[0].isEmpty()) {
        const QString firstCell = rows[0].at(0).trimmed();
        std::uint32_t dummy = 0u;
        if (!firstCell.startsWith(QLatin1Char('=')) &&
            !parseHexU32Strict(firstCell, dummy, 0xFFFFFFFFu)) {
            startRow = 1u;
        }
    }

    auto &fmap = cellFormulas_[static_cast<std::size_t>(currentGridBuffer_)];
    fmap.clear();

    // Pass 1: apply literal hex cells, collect formulas for Pass 2
    int importedCells = 0;
    for (std::size_t ri = startRow; ri < rows.size(); ++ri) {
        const int r = static_cast<int>(ri - startRow);
        if (r >= gridRows) break;
        const QStringList &line = rows[ri];
        for (int c = 0; c < line.size() && c < gridCols; ++c) {
            const QString val = line.at(c).trimmed();
            if (val.isEmpty()) continue;
            if (val.startsWith(QLatin1Char('='))) {
                fmap[std::make_pair(r, c)] = val;
                ++importedCells;
            } else {
                const int rc = g.setCellText(static_cast<std::size_t>(r),
                                             static_cast<std::size_t>(c),
                                             val.toStdString());
                if (rc != 0) {
                    lastError_ = rc;
                    setBanner(QStringLiteral("CSV import error at R") + QString::number(r) +
                                  QStringLiteral("C") + QString::number(c) + QStringLiteral(": ") + val,
                              true);
                    return false;
                }
                ++importedCells;
            }
        }
    }

    syncGridTableFromCore();
    recalculateGridFormulas();
    syncGridToController(currentGridBuffer_);
    lastError_ = 0;
    setBanner(QStringLiteral("Imported ") + QString::number(importedCells) +
                  QStringLiteral(" CSV cell(s) into register grid."),
              false);
    return true;
}

QString R9D13I3cSuitePanel::exportGridToJson() const {
    const core::R8I3cRegisterGrid &g = activeGrid();
    const std::vector<std::uint8_t> raw = g.dumpBytes();
    const auto &fmap = cellFormulas_[static_cast<std::size_t>(currentGridBuffer_)];

    QJsonObject root;
    root.insert(QStringLiteral("title"), QString::fromStdString(g.title()));
    root.insert(QStringLiteral("buffer_index"), currentGridBuffer_);
    root.insert(QStringLiteral("buffer_bytes"), static_cast<int>(g.bufferBytes()));
    const QString vmName = (g.viewMode() == core::R8I3cGridViewMode::Word)
                               ? QStringLiteral("word")
                               : ((g.viewMode() == core::R8I3cGridViewMode::Dword)
                                      ? QStringLiteral("dword")
                                      : QStringLiteral("byte"));
    root.insert(QStringLiteral("view_mode"), vmName);
    root.insert(QStringLiteral("rows"), static_cast<int>(g.rows()));
    root.insert(QStringLiteral("cols"), static_cast<int>(g.cols()));

    QJsonArray bytesArr;
    for (std::size_t i = 0u; i < raw.size(); ++i) {
        bytesArr.append(static_cast<int>(raw[i]));
    }
    root.insert(QStringLiteral("bytes"), bytesArr);
    root.insert(QStringLiteral("raw_hex"), formatBytesSpacedHex(raw.data(), raw.size()));

    QJsonArray formulaArr;
    for (auto it = fmap.begin(); it != fmap.end(); ++it) {
        QJsonObject fObj;
        fObj.insert(QStringLiteral("row"), it->first.first);
        fObj.insert(QStringLiteral("col"), it->first.second);
        fObj.insert(QStringLiteral("formula"), it->second);
        formulaArr.append(fObj);
    }
    root.insert(QStringLiteral("formulas"), formulaArr);

    QJsonArray cellRows;
    for (std::size_t r = 0u; r < g.rows(); ++r) {
        QJsonArray rowArr;
        for (std::size_t c = 0u; c < g.cols(); ++c) {
            rowArr.append(QString::fromStdString(g.cellText(r, c)));
        }
        cellRows.append(rowArr);
    }
    root.insert(QStringLiteral("cells"), cellRows);

    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
}

bool R9D13I3cSuitePanel::importGridFromJson(const QString &jsonText) {
    QJsonParseError perr;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonText.toUtf8(), &perr);
    if (perr.error != QJsonParseError::NoError || (!doc.isObject() && !doc.isArray())) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("JSON grid import failed: ") + perr.errorString(), true);
        return false;
    }

    if (doc.isArray()) {
        // Accept plain table array (e.g. r9ExportTableToJson output)
        const QJsonArray arr = doc.array();
        core::R8I3cRegisterGrid &g = activeGrid();
        cellFormulas_[static_cast<std::size_t>(currentGridBuffer_)].clear();
        const int rows = std::min<int>(arr.size(), static_cast<int>(g.rows()));
        const int cols = static_cast<int>(g.cols());
        for (int r = 0; r < rows; ++r) {
            if (!arr.at(r).isObject()) continue;
            const QJsonObject rowObj = arr.at(r).toObject();
            for (int c = 0; c < cols; ++c) {
                const QTableWidgetItem *hdr = gridTable_ ? gridTable_->horizontalHeaderItem(c) : nullptr;
                const QString k = hdr ? hdr->text() : QString::number(c);
                if (rowObj.contains(k)) {
                    (void)g.setCellText(static_cast<std::size_t>(r),
                                        static_cast<std::size_t>(c),
                                        rowObj.value(k).toString().toStdString());
                }
            }
        }
        syncGridTableFromCore();
        syncGridToController(currentGridBuffer_);
        lastError_ = 0;
        setBanner(QStringLiteral("Imported JSON array into register grid."), false);
        return true;
    }

    const QJsonObject obj = doc.object();
    if (obj.contains(QStringLiteral("buffer_index"))) {
        const int idx = obj.value(QStringLiteral("buffer_index")).toInt(-1);
        if (idx >= 0 && idx <= 3) setGridBufferIndex(idx);
    }
    if (obj.contains(QStringLiteral("view_mode"))) {
        const QString vm = obj.value(QStringLiteral("view_mode")).toString().toLower();
        if (vm == QStringLiteral("byte")) setGridViewMode(core::R8I3cGridViewMode::Byte);
        else if (vm == QStringLiteral("word")) setGridViewMode(core::R8I3cGridViewMode::Word);
        else if (vm == QStringLiteral("dword")) setGridViewMode(core::R8I3cGridViewMode::Dword);
    }

    core::R8I3cRegisterGrid &g = activeGrid();
    auto &fmap = cellFormulas_[static_cast<std::size_t>(currentGridBuffer_)];
    fmap.clear();

    if (obj.contains(QStringLiteral("bytes")) && obj.value(QStringLiteral("bytes")).isArray()) {
        const QJsonArray barr = obj.value(QStringLiteral("bytes")).toArray();
        if (static_cast<std::size_t>(barr.size()) > g.bufferBytes()) {
            lastError_ = -ERANGE;
            setBanner(QStringLiteral("JSON bytes array exceeds active grid capacity."), true);
            return false;
        }
        std::vector<std::uint8_t> raw;
        raw.reserve(static_cast<std::size_t>(barr.size()));
        for (int i = 0; i < barr.size(); ++i) {
            const int v = barr.at(i).toInt(-1);
            if (v < 0 || v > 255) {
                lastError_ = -EINVAL;
                setBanner(QStringLiteral("Invalid byte value in JSON bytes array."), true);
                return false;
            }
            raw.push_back(static_cast<std::uint8_t>(v));
        }
        (void)g.loadBytes(raw.empty() ? nullptr : raw.data(), raw.size());
    } else if (obj.contains(QStringLiteral("raw_hex")) && obj.value(QStringLiteral("raw_hex")).isString()) {
        if (!loadGridHexBytes(obj.value(QStringLiteral("raw_hex")).toString())) {
            return false;
        }
    }

    if (obj.contains(QStringLiteral("formulas")) && obj.value(QStringLiteral("formulas")).isArray()) {
        const QJsonArray farr = obj.value(QStringLiteral("formulas")).toArray();
        for (int i = 0; i < farr.size(); ++i) {
            const QJsonObject fObj = farr.at(i).toObject();
            const int r = fObj.value(QStringLiteral("row")).toInt(-1);
            const int c = fObj.value(QStringLiteral("col")).toInt(-1);
            const QString formula = fObj.value(QStringLiteral("formula")).toString().trimmed();
            if (r >= 0 && c >= 0 &&
                static_cast<std::size_t>(r) < g.rows() &&
                static_cast<std::size_t>(c) < g.cols() &&
                formula.startsWith(QLatin1Char('='))) {
                fmap[std::make_pair(r, c)] = formula;
            }
        }
    }

    syncGridTableFromCore();
    recalculateGridFormulas();
    syncGridToController(currentGridBuffer_);
    lastError_ = 0;
    setBanner(QStringLiteral("Imported JSON register grid (with ") +
                  QString::number(static_cast<int>(fmap.size())) + QStringLiteral(" formula(s))."),
              false);
    return true;
}

bool R9D13I3cSuitePanel::exportGridToCsvFile(const QString &filePath) {
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this,
        QStringLiteral("Export Register Grid CSV"),
        QStringLiteral("CSV Files (*.csv)"),
        exportGridToCsv(),
        filePath,
        suppressDialogs_,
        &err);
    lastError_ = ok ? 0 : -EIO;
    setBanner(ok ? QStringLiteral("Exported register grid CSV.")
                 : QStringLiteral("CSV export failed: ") + err,
              !ok);
    return ok;
}

bool R9D13I3cSuitePanel::importGridFromCsvFile(const QString &filePath) {
    QString path = filePath;
    if (path.isEmpty()) {
        if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) {
            lastError_ = -EINVAL;
            setBanner(QStringLiteral("No CSV path supplied while dialogs are suppressed."), true);
            return false;
        }
        path = QFileDialog::getOpenFileName(this, QStringLiteral("Import Register Grid CSV"),
                                            QString(), QStringLiteral("CSV Files (*.csv);;All Files (*)"));
        if (path.isEmpty()) return false;
    }
    QString content;
    QString err;
    if (!r9ReadBoundedUtf8File(path, content, 4u * 1024u * 1024u, &err)) {
        lastError_ = -EIO;
        setBanner(QStringLiteral("CSV read failed: ") + err, true);
        return false;
    }
    return importGridFromCsv(content);
}

bool R9D13I3cSuitePanel::exportGridToJsonFile(const QString &filePath) {
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this,
        QStringLiteral("Export Register Grid JSON"),
        QStringLiteral("JSON Files (*.json)"),
        exportGridToJson(),
        filePath,
        suppressDialogs_,
        &err);
    lastError_ = ok ? 0 : -EIO;
    setBanner(ok ? QStringLiteral("Exported register grid JSON.")
                 : QStringLiteral("JSON export failed: ") + err,
              !ok);
    return ok;
}

bool R9D13I3cSuitePanel::importGridFromJsonFile(const QString &filePath) {
    QString path = filePath;
    if (path.isEmpty()) {
        if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) {
            lastError_ = -EINVAL;
            setBanner(QStringLiteral("No JSON path supplied while dialogs are suppressed."), true);
            return false;
        }
        path = QFileDialog::getOpenFileName(this, QStringLiteral("Import Register Grid JSON"),
                                            QString(), QStringLiteral("JSON Files (*.json);;All Files (*)"));
        if (path.isEmpty()) return false;
    }
    QString content;
    QString err;
    if (!r9ReadBoundedUtf8File(path, content, 4u * 1024u * 1024u, &err)) {
        lastError_ = -EIO;
        setBanner(QStringLiteral("JSON read failed: ") + err, true);
        return false;
    }
    return importGridFromJson(content);
}

void R9D13I3cSuitePanel::onGridBufferChanged(int index) {
    if (index < 0 || index > 3) return;
    currentGridBuffer_ = index;
    syncControllerToGrid(currentGridBuffer_);
    if (gridViewModeCombo_) {
        const int vmIdx = static_cast<int>(activeGrid().viewMode());
        if (gridViewModeCombo_->currentIndex() != vmIdx) {
            gridViewModeCombo_->setCurrentIndex(vmIdx);
        }
    }
    syncGridTableFromCore();
    recalculateGridFormulas();
}

void R9D13I3cSuitePanel::onGridViewModeChanged(int index) {
    core::R8I3cGridViewMode vm = core::R8I3cGridViewMode::Byte;
    if (index == 1) vm = core::R8I3cGridViewMode::Word;
    else if (index == 2) vm = core::R8I3cGridViewMode::Dword;
    (void)activeGrid().setViewMode(vm);
    syncGridTableFromCore();
    recalculateGridFormulas();
}

void R9D13I3cSuitePanel::onGridCellChanged(int row, int col) {
    if (updatingGridUi_ || !gridTable_) return;
    const QTableWidgetItem *item = gridTable_->item(row, col);
    if (!item) return;
    (void)setGridCellInput(row, col, item->text());
}

void R9D13I3cSuitePanel::onGridCellSelected(int row, int col) {
    if (row < 0 || col < 0) return;
    if (gridCellCoordLabel_) {
        gridCellCoordLabel_->setText(cellCoordA1(row, col));
    }
    if (gridFormulaEdit_) {
        const QString formula = cellFormula(currentGridBuffer_, row, col);
        if (!formula.isEmpty()) {
            gridFormulaEdit_->setText(formula);
        } else {
            const core::R8I3cRegisterGrid &g = activeGrid();
            if (static_cast<std::size_t>(row) < g.rows() &&
                static_cast<std::size_t>(col) < g.cols()) {
                gridFormulaEdit_->setText(QString::fromStdString(
                    g.cellText(static_cast<std::size_t>(row), static_cast<std::size_t>(col))));
            }
        }
    }
}

void R9D13I3cSuitePanel::onGridFormulaApplyClicked() {
    if (!gridTable_ || !gridFormulaEdit_) return;
    const int row = gridTable_->currentRow() >= 0 ? gridTable_->currentRow() : 0;
    const int col = gridTable_->currentColumn() >= 0 ? gridTable_->currentColumn() : 0;
    (void)setGridCellInput(row, col, gridFormulaEdit_->text());
}

// ============================================================================
// 10. Protocol Decoders (`decode-error`, `decode-entdaa`) & Offline Capture
// ============================================================================

void R9D13I3cSuitePanel::populateErrorReferenceTable() {
    if (!errRefTable_) return;
    const std::vector<core::R8I3cErrorEntry> &table = core::r84S10ErrorTable();
    errRefTable_->setRowCount(static_cast<int>(table.size()));
    for (std::size_t i = 0u; i < table.size(); ++i) {
        const int r = static_cast<int>(i);
        errRefTable_->setItem(r, 0, new QTableWidgetItem(QStringLiteral("0x") + hexU32(table[i].codeOrMask)));
        errRefTable_->setItem(r, 1, new QTableWidgetItem(
            table[i].isLow5BitProtocolCode ? QStringLiteral("Low5 Protocol") : QStringLiteral("Single-Bit Flag")));
        errRefTable_->setItem(r, 2, new QTableWidgetItem(QString::fromLatin1(table[i].cleanMessage)));
    }
}

bool R9D13I3cSuitePanel::decodeErrorMaskHex(const QString &maskHex) {
    std::uint32_t mask = 0u;
    if (!parseHexU32Strict(maskHex, mask, 0xFFFFFFFFu)) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Invalid 32-bit error mask hex: ") + maskHex, true);
        return false;
    }

    lastErrorDecode_ = core::decodeI3cErrorMask(mask, protocolMode_);
    lastError_ = 0;

    QString out;
    out += QStringLiteral("Raw Mask: 0x") + hexU32(lastErrorDecode_.rawMask) +
           QStringLiteral(" | Policy: ") +
           (protocolMode_ == core::R84S10Mode::SafeHardwareWrite ? QStringLiteral("SafeHardwareWrite")
                                                                 : QStringLiteral("FaithfulElfReplay")) +
           QStringLiteral(" | Matches: ") + QString::number(static_cast<int>(lastErrorDecode_.messages.size())) +
           QLatin1Char('\n');
    out += QStringLiteral("S10-B7 MultiBitFanoutWitness=") +
           (lastErrorDecode_.legacyMultiBitFanoutWitnessed ? QStringLiteral("true") : QStringLiteral("false")) +
           QStringLiteral(" | NonNulBleedWitness=") +
           (lastErrorDecode_.legacyNonNulBleedWitnessed ? QStringLiteral("true") : QStringLiteral("false")) +
           QLatin1Char('\n');
    for (std::size_t i = 0u; i < lastErrorDecode_.messages.size(); ++i) {
        out += QStringLiteral("  [") + QString::number(static_cast<int>(i)) + QStringLiteral("] ") +
               QString::fromStdString(lastErrorDecode_.messages[i]) + QLatin1Char('\n');
    }
    if (errResultEdit_) errResultEdit_->setPlainText(out);
    if (errMaskEdit_ && errMaskEdit_->text().trimmed() != maskHex.trimmed()) {
        errMaskEdit_->setText(maskHex.trimmed());
    }
    setBanner(QStringLiteral("Decoded error mask 0x") + hexU32(mask) +
                  QStringLiteral(" (") + QString::number(static_cast<int>(lastErrorDecode_.messages.size())) +
                  QStringLiteral(" entry/entries)."),
              false);
    return true;
}

void R9D13I3cSuitePanel::populateEntdaaTable(const core::R8I3cEntdaaDescriptor &desc) {
    if (!entdaaTable_) return;
    const std::vector<std::string> &dcrs = core::r84S10DcrCatalog();
    QString dcrText = QStringLiteral("0x") + hexU32(desc.dcr);
    if (desc.dcr < static_cast<std::uint32_t>(dcrs.size())) {
        dcrText += QStringLiteral(" (") + QString::fromStdString(dcrs[desc.dcr]) + QStringLiteral(")");
    }

    struct RowEntry {
        const char *name;
        QString val;
    };
    const RowEntry rows[13] = {
        {"MaxDataSpeedLimit", QString::number(desc.maxDataSpeedLimit)},
        {"IBIReqCapable", QString::number(desc.ibiReqCapable)},
        {"IBIPayload", QString::number(desc.ibiPayload)},
        {"OfflineCapable", QString::number(desc.offlineCapable)},
        {"VirtualTargetSupport", QString::number(desc.virtualTargetSupport)},
        {"AdvancedCapabilities", QString::number(desc.advancedCapabilities)},
        {"DeviceRole", QString::number(desc.deviceRole)},
        {"DCR", dcrText},
        {"MIPIMID", QStringLiteral("0x") + hexU16(desc.mipiMid)},
        {"IDTSEL", QStringLiteral("0x") + hexU8(desc.idtsel)},
        {"PartID", QStringLiteral("0x") + hexU16(desc.partId)},
        {"MIPIID", QStringLiteral("0x") + hexU8(desc.mipiId)},
        {"D13-G-06 ENTDAA BCR/DCR Clobber Witness",
         desc.legacyEntdaaBcrDcrClobberedWitnessed ? QStringLiteral("true") : QStringLiteral("false")}
    };

    entdaaTable_->setRowCount(13);
    for (int i = 0; i < 13; ++i) {
        entdaaTable_->setItem(i, 0, new QTableWidgetItem(QString::fromLatin1(rows[i].name)));
        entdaaTable_->setItem(i, 1, new QTableWidgetItem(rows[i].val));
    }
}

bool R9D13I3cSuitePanel::decodeEntdaaHex(const QString &frameHex) {
    std::vector<std::uint8_t> bytes;
    QString parseErr;
    if (!parseHexByteList(frameHex, bytes, 64u, &parseErr) ||
        (bytes.size() != 64u && bytes.size() != 18u)) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("ENTDAA decode expects 64-byte frame or 18-byte payload [11..28]") +
                      (parseErr.isEmpty() ? QString() : QStringLiteral(": ") + parseErr),
                  true);
        return false;
    }

    core::R8I3cFrame64 frame;
    frame.fill(0u);
    if (bytes.size() == 64u) {
        std::memcpy(frame.data(), bytes.data(), 64u);
    } else {
        frame[0] = static_cast<std::uint8_t>('a');
        frame[1] = static_cast<std::uint8_t>('r');
        frame[2] = static_cast<std::uint8_t>('b');
        frame[4] = core::R8I3cMasterController::kOpAsyncEntdaaDesc;
        std::memcpy(&frame[11], bytes.data(), 18u);
    }

    lastEntdaaDecode_ = core::decodeEntdaaDescriptor(frame, protocolMode_);
    populateEntdaaTable(lastEntdaaDecode_);
    if (entdaaLogEdit_) {
        entdaaLogEdit_->setPlainText(QString::fromStdString(lastEntdaaDecode_.formattedLog));
    }
    lastError_ = 0;
    setBanner(QStringLiteral("Decoded ENTDAA descriptor (DCR=0x") + hexU32(lastEntdaaDecode_.dcr) +
                  QStringLiteral(", PartID=0x") + hexU16(lastEntdaaDecode_.partId) + QStringLiteral(")."),
              false);
    return true;
}

bool R9D13I3cSuitePanel::decodeRawRxFrameHex(const QString &frameHex) {
    std::vector<std::uint8_t> bytes;
    QString parseErr;
    if (!parseHexByteList(frameHex, bytes, 64u, &parseErr) || bytes.empty()) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Raw RX frame decode failed: ") +
                      (parseErr.isEmpty() ? QStringLiteral("empty input") : parseErr),
                  true);
        return false;
    }

    core::R8I3cFrame64 frame;
    frame.fill(0u);
    std::memcpy(frame.data(), bytes.data(), bytes.size());
    const core::R8I3cDecodedRxFrame dec = core::decodeRxFrame(frame);

    QString out;
    if (dec.kind == core::R8I3cRxFrameKind::ArbBinary) {
        out = QStringLiteral("Kind: ArbBinary\n") +
              QStringLiteral("Opcode: 0x") + hexU8(dec.opcode) +
              QStringLiteral(" | wrLen=") + QString::number(dec.wrLen) +
              QStringLiteral(" | rdLen=") + QString::number(dec.rdLen) +
              QStringLiteral(" | addr/cmd=0x") + hexU8(dec.addrOrCmd) +
              QStringLiteral("\nPayload: ") + formatBytesSpacedHex(dec.payload.data(), dec.payload.size());
    } else if (dec.kind == core::R8I3cRxFrameKind::MesAscii) {
        out = QStringLiteral("Kind: MesAscii (S10-B6 bounded <=60 B)\nMessage: ") +
              QString::fromStdString(dec.asciiMessage);
    } else {
        out = QStringLiteral("Kind: Unknown (prefix != \"arb\" / \"mes\")");
    }
    if (rawRxResultEdit_) rawRxResultEdit_->setPlainText(out);
    lastError_ = 0;
    setBanner(QStringLiteral("Decoded raw 64-byte RX frame."), false);
    return true;
}

bool R9D13I3cSuitePanel::loadOfflineCaptureJson(const QString &jsonText) {
    QJsonParseError perr;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonText.toUtf8(), &perr);
    if (perr.error != QJsonParseError::NoError || !doc.isObject()) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Offline capture JSON parse failed: ") + perr.errorString(), true);
        return false;
    }

    QJsonObject obj = doc.object();
    if (obj.contains(QStringLiteral("inputs")) && obj.value(QStringLiteral("inputs")).isObject()) {
        obj = obj.value(QStringLiteral("inputs")).toObject();
    }

    bool appliedAny = false;

    if (obj.contains(QStringLiteral("policy")) && obj.value(QStringLiteral("policy")).isString()) {
        const QString p = obj.value(QStringLiteral("policy")).toString().toLower();
        if (p == QStringLiteral("faithful")) setProtocolMode(core::R84S10Mode::FaithfulElfReplay);
        else if (p == QStringLiteral("safe")) setProtocolMode(core::R84S10Mode::SafeHardwareWrite);
        appliedAny = true;
    }

    if (obj.contains(QStringLiteral("wizard_kind")) && obj.value(QStringLiteral("wizard_kind")).isString()) {
        const QString wk = obj.value(QStringLiteral("wizard_kind")).toString().toLower();
        if (wk == QStringLiteral("master")) resetWizard(core::R8I3cWizardKind::MasterOnly);
        else if (wk == QStringLiteral("slave")) resetWizard(core::R8I3cWizardKind::SlaveOnly);
        else resetWizard(core::R8I3cWizardKind::Full);
        if (obj.contains(QStringLiteral("is_master")) && wizardSession_) {
            wizardSession_->chooseRole(obj.value(QStringLiteral("is_master")).toBool(true));
        }
        syncUiFromWizard();
        appliedAny = true;
    }

    if (obj.contains(QStringLiteral("error_mask"))) {
        QString maskStr;
        const QJsonValue v = obj.value(QStringLiteral("error_mask"));
        if (v.isString()) {
            maskStr = v.toString();
        } else if (v.isDouble()) {
            const std::uint32_t m = doubleToSafeU32(v.toDouble());
            maskStr = QStringLiteral("0x") + hexU32(m);
        }
        if (!maskStr.isEmpty() && decodeErrorMaskHex(maskStr)) {
            appliedAny = true;
        }
    }

    if (obj.contains(QStringLiteral("entdaa_frame")) && obj.value(QStringLiteral("entdaa_frame")).isString()) {
        if (decodeEntdaaHex(obj.value(QStringLiteral("entdaa_frame")).toString())) {
            appliedAny = true;
        }
    }

    if (obj.contains(QStringLiteral("status_payload"))) {
        const QJsonValue sp = obj.value(QStringLiteral("status_payload"));
        if (sp.isString()) {
            if (decodeOfflineSlaveStatusHex(sp.toString())) appliedAny = true;
        } else if (sp.isArray() && sp.toArray().size() == 16) {
            const QJsonArray arr = sp.toArray();
            std::uint8_t b[16];
            for (int i = 0; i < 16; ++i) b[i] = static_cast<std::uint8_t>(arr.at(i).toInt(0) & 0xFF);
            lastSlaveStatus_ = core::R8I3cSlaveController::unpackStatusPayload(b);
            populateSlaveStatusTable(lastSlaveStatus_);
            appliedAny = true;
        }
    }

    if (obj.contains(QStringLiteral("bytes")) || obj.contains(QStringLiteral("raw_hex")) ||
        obj.contains(QStringLiteral("formulas"))) {
        const QString subJson = QString::fromUtf8(QJsonDocument(obj).toJson(QJsonDocument::Compact));
        if (importGridFromJson(subJson)) {
            appliedAny = true;
        }
    }

    if (obj.contains(QStringLiteral("raw_rx_frame")) && obj.value(QStringLiteral("raw_rx_frame")).isString()) {
        if (decodeRawRxFrameHex(obj.value(QStringLiteral("raw_rx_frame")).toString())) {
            appliedAny = true;
        }
    }

    if (!appliedAny) {
        lastError_ = -EINVAL;
        setBanner(QStringLiteral("Offline capture JSON contained no recognized I3C fields."), true);
        return false;
    }

    lastError_ = 0;
    setBanner(QStringLiteral("Loaded offline I3C capture JSON cleanly (zero hardware I/O)."), false);
    return true;
}

bool R9D13I3cSuitePanel::loadOfflineCaptureFile(const QString &filePath) {
    QString path = filePath;
    if (path.isEmpty()) {
        if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) {
            lastError_ = -EINVAL;
            setBanner(QStringLiteral("No capture path supplied while dialogs are suppressed."), true);
            return false;
        }
        path = QFileDialog::getOpenFileName(this, QStringLiteral("Load Offline I3C Capture JSON"),
                                            QString(), QStringLiteral("JSON Files (*.json);;All Files (*)"));
        if (path.isEmpty()) return false;
    }
    QString content;
    QString err;
    if (!r9ReadBoundedUtf8File(path, content, 4u * 1024u * 1024u, &err)) {
        lastError_ = -EIO;
        setBanner(QStringLiteral("Capture file read failed: ") + err, true);
        return false;
    }
    return loadOfflineCaptureJson(content);
}

QString R9D13I3cSuitePanel::exportSuiteSnapshotJson() const {
    QJsonObject root;
    root.insert(QStringLiteral("feature_id"), QStringLiteral("r9.d13.i3c_suite"));
    root.insert(QStringLiteral("gui_object_name"), objectName());
    root.insert(QStringLiteral("cli_command"), QStringLiteral("r9-i3c"));
    root.insert(QStringLiteral("uart_connected"), isUartConnected());
    root.insert(QStringLiteral("protocol_mode"),
                protocolMode_ == core::R84S10Mode::SafeHardwareWrite
                    ? QStringLiteral("safe")
                    : QStringLiteral("faithful"));
    root.insert(QStringLiteral("wizard"),
                QJsonDocument::fromJson(exportWizardKitJson().toUtf8()).object());
    root.insert(QStringLiteral("grid"),
                QJsonDocument::fromJson(exportGridToJson().toUtf8()).object());
    root.insert(QStringLiteral("last_error_mask"), QStringLiteral("0x") + hexU32(lastErrorDecode_.rawMask));
    root.insert(QStringLiteral("last_entdaa_dcr"), QStringLiteral("0x") + hexU32(lastEntdaaDecode_.dcr));
    root.insert(QStringLiteral("last_slave_addr"), QStringLiteral("0x") + hexU8(lastSlaveStatus_.newAssignedAddress));
    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
}

R9D13I3cSuitePanel *addR9D13Tabs(QTabWidget *tabs, const R9PanelLiveContext &ctx) {
    if (!tabs) return nullptr;
    auto *panel = new R9D13I3cSuitePanel(ctx, tabs);
    tabs->addTab(panel, QStringLiteral("I3C Bus Suite"));
    return panel;
}

} } // namespace octool::gui
