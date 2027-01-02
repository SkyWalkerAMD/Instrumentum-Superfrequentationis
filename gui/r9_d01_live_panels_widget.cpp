// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d01_live_panels_widget.h"

#include "core/r8_bus_vrm.h"

#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QFileDialog>
#include <QFrame>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QLabel>
#include <QLineEdit>
#include <QMetaObject>
#include <QPushButton>
#include <QScrollArea>
#include <QSlider>
#include <QStringList>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>

#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#ifdef __linux__
#include <dirent.h>
#include <fstream>
#endif

namespace octool { namespace gui {

namespace detail {

// Thread-safe armable EC proxy that blocks hardware I/O during R8 inner widget
// construction (e.g. R8GptMbPanel / R8NvlMb3Panel ctors) so D01 hosts perform
// strictly ZERO hardware I/O in constructors, then arms transparently after ctor.
class R9D01GatedEcProxy final : public core::R8EcTransport {
public:
    explicit R9D01GatedEcProxy(std::shared_ptr<core::R8EcTransport> target)
        : target_(std::move(target)), armed_(false) {}

    void setArmed(bool armed) { armed_.store(armed); }
    bool isArmed() const { return armed_.load(); }

    void setTarget(std::shared_ptr<core::R8EcTransport> target) {
        std::lock_guard<std::mutex> lock(mu_);
        target_ = std::move(target);
    }

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        out = 0;
        if (!armed_.load()) return -EAGAIN;
        std::shared_ptr<core::R8EcTransport> t = copyTarget();
        return t ? t->readEcRamByte(bank, offset, out) : -ENODEV;
    }

    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        if (!armed_.load()) return -EAGAIN;
        std::shared_ptr<core::R8EcTransport> t = copyTarget();
        return t ? t->writeEcRamByte(bank, offset, value) : -ENODEV;
    }

    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override {
        out = 0;
        if (!armed_.load()) return -EAGAIN;
        std::shared_ptr<core::R8EcTransport> t = copyTarget();
        return t ? t->readEcRamWord(bank, offset, out) : -ENODEV;
    }

    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override {
        if (!armed_.load()) return -EAGAIN;
        std::shared_ptr<core::R8EcTransport> t = copyTarget();
        return t ? t->writeEcRamWord(bank, offset, value) : -ENODEV;
    }

    int stopEc() override {
        if (!armed_.load()) return -EAGAIN;
        std::shared_ptr<core::R8EcTransport> t = copyTarget();
        return t ? t->stopEc() : -ENODEV;
    }

    int startEc() override {
        if (!armed_.load()) return -EAGAIN;
        std::shared_ptr<core::R8EcTransport> t = copyTarget();
        return t ? t->startEc() : -ENODEV;
    }

    int readEcI2c(std::uint8_t addr, std::uint8_t reg,
                  std::uint8_t *buf, std::size_t len) override {
        if (!armed_.load()) return -EAGAIN;
        std::shared_ptr<core::R8EcTransport> t = copyTarget();
        return t ? t->readEcI2c(addr, reg, buf, len) : -ENODEV;
    }

    int writeEcI2c(std::uint8_t addr, std::uint8_t reg,
                   const std::uint8_t *buf, std::size_t len) override {
        if (!armed_.load()) return -EAGAIN;
        std::shared_ptr<core::R8EcTransport> t = copyTarget();
        return t ? t->writeEcI2c(addr, reg, buf, len) : -ENODEV;
    }

private:
    std::shared_ptr<core::R8EcTransport> copyTarget() const {
        std::lock_guard<std::mutex> lock(mu_);
        return target_;
    }

    mutable std::mutex mu_;
    std::shared_ptr<core::R8EcTransport> target_;
    std::atomic<bool> armed_;
};

// Thread-safe armable SMBus/I2C proxy supporting both ctor I/O suppression
// and live target swapping (e.g. NVL I2C MMIO base reconfiguration).
class R9D01GatedSmbusProxy final : public core::R8SmbusI2cTransport {
public:
    explicit R9D01GatedSmbusProxy(std::shared_ptr<core::R8SmbusI2cTransport> target)
        : target_(std::move(target)), armed_(false) {}

    void setArmed(bool armed) { armed_.store(armed); }
    bool isArmed() const { return armed_.load(); }

    void setTarget(std::shared_ptr<core::R8SmbusI2cTransport> target) {
        std::lock_guard<std::mutex> lock(mu_);
        target_ = std::move(target);
    }

    bool hasTarget() const {
        std::lock_guard<std::mutex> lock(mu_);
        return static_cast<bool>(target_);
    }

    core::R8BusProbeStatus probeAddress(std::uint8_t address,
                                        core::R8BusStatus *diag = nullptr) override {
        if (!armed_.load()) {
            fillErr(diag, -EAGAIN);
            return core::R8BusProbeStatus::BusError;
        }
        std::shared_ptr<core::R8SmbusI2cTransport> t = copyTarget();
        if (!t) {
            fillErr(diag, -ENODEV);
            return core::R8BusProbeStatus::BusError;
        }
        return t->probeAddress(address, diag);
    }

    int readByte(std::uint8_t address, std::uint8_t command,
                 std::uint8_t &out, core::R8BusStatus *diag = nullptr) override {
        out = 0;
        if (!armed_.load()) {
            fillErr(diag, -EAGAIN);
            return -EAGAIN;
        }
        std::shared_ptr<core::R8SmbusI2cTransport> t = copyTarget();
        if (!t) {
            fillErr(diag, -ENODEV);
            return -ENODEV;
        }
        return t->readByte(address, command, out, diag);
    }

    int writeByte(std::uint8_t address, std::uint8_t command,
                  std::uint8_t value, core::R8BusStatus *diag = nullptr) override {
        if (!armed_.load()) {
            fillErr(diag, -EAGAIN);
            return -EAGAIN;
        }
        std::shared_ptr<core::R8SmbusI2cTransport> t = copyTarget();
        if (!t) {
            fillErr(diag, -ENODEV);
            return -ENODEV;
        }
        return t->writeByte(address, command, value, diag);
    }

    int readWord(std::uint8_t address, std::uint8_t command,
                 std::uint16_t &out, core::R8BusStatus *diag = nullptr) override {
        out = 0;
        if (!armed_.load()) {
            fillErr(diag, -EAGAIN);
            return -EAGAIN;
        }
        std::shared_ptr<core::R8SmbusI2cTransport> t = copyTarget();
        if (!t) {
            fillErr(diag, -ENODEV);
            return -ENODEV;
        }
        return t->readWord(address, command, out, diag);
    }

    int writeWord(std::uint8_t address, std::uint8_t command,
                  std::uint16_t value, core::R8BusStatus *diag = nullptr) override {
        if (!armed_.load()) {
            fillErr(diag, -EAGAIN);
            return -EAGAIN;
        }
        std::shared_ptr<core::R8SmbusI2cTransport> t = copyTarget();
        if (!t) {
            fillErr(diag, -ENODEV);
            return -ENODEV;
        }
        return t->writeWord(address, command, value, diag);
    }

    int readBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                  std::uint8_t *out, std::size_t outLen,
                  core::R8BusStatus *diag = nullptr) override {
        if (!armed_.load()) {
            fillErr(diag, -EAGAIN);
            return -EAGAIN;
        }
        std::shared_ptr<core::R8SmbusI2cTransport> t = copyTarget();
        if (!t) {
            fillErr(diag, -ENODEV);
            return -ENODEV;
        }
        return t->readBlock(address, cmd, cmdLen, out, outLen, diag);
    }

    int writeBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen,
                   core::R8BusStatus *diag = nullptr) override {
        if (!armed_.load()) {
            fillErr(diag, -EAGAIN);
            return -EAGAIN;
        }
        std::shared_ptr<core::R8SmbusI2cTransport> t = copyTarget();
        if (!t) {
            fillErr(diag, -ENODEV);
            return -ENODEV;
        }
        return t->writeBlock(address, cmd, cmdLen, data, dataLen, diag);
    }

    int resetController() override {
        if (!armed_.load()) return -EAGAIN;
        std::shared_ptr<core::R8SmbusI2cTransport> t = copyTarget();
        return t ? t->resetController() : -ENODEV;
    }

private:
    static void fillErr(core::R8BusStatus *diag, int err) {
        if (!diag) return;
        diag->error = err;
        diag->polls = 0;
        diag->rawStatus = 0;
    }

    std::shared_ptr<core::R8SmbusI2cTransport> copyTarget() const {
        std::lock_guard<std::mutex> lock(mu_);
        return target_;
    }

    mutable std::mutex mu_;
    std::shared_ptr<core::R8SmbusI2cTransport> target_;
    std::atomic<bool> armed_;
};

// Bridges ENE Aura's 1-byte Send-Byte command (`writeBlock(addr, &cmd, 1, nullptr, 0)`)
// across SMBus transports whose `writeBlock` requires non-empty payload bytes
// (such as `R8MbSmbTransport`, `R8EcSmbusTransport`, and strict mock buses),
// matching `cli/r9_d01_cmd.cpp` `DramRgbSendByteAdapter`. Also supports live
// bus switching (`mbsmb|ecsmb|nvl-i2c|i2c`) and tracks the last bus error so
// `R9D01DramRgbHost` never masks SMBus write failures as success.
class R9D01DramRgbBusAdapter final : public core::R8SmbusI2cTransport {
public:
    explicit R9D01DramRgbBusAdapter(std::shared_ptr<core::R8SmbusI2cTransport> inner)
        : inner_(std::move(inner)), lastError_(0) {}

    void setTarget(std::shared_ptr<core::R8SmbusI2cTransport> inner) {
        std::lock_guard<std::mutex> lock(mu_);
        inner_ = std::move(inner);
    }

    bool hasTarget() const {
        std::lock_guard<std::mutex> lock(mu_);
        return static_cast<bool>(inner_);
    }

    void clearLastError() { lastError_.store(0); }
    int lastError() const { return lastError_.load(); }

    core::R8BusProbeStatus probeAddress(std::uint8_t address,
                                        core::R8BusStatus *diag = nullptr) override {
        std::shared_ptr<core::R8SmbusI2cTransport> t = copyInner();
        if (!t) {
            fillErr(diag, -ENODEV);
            recordError(-ENODEV);
            return core::R8BusProbeStatus::BusError;
        }
        const core::R8BusProbeStatus st = t->probeAddress(address, diag);
        if (st == core::R8BusProbeStatus::BusError) {
            recordError((diag && diag->error != 0) ? diag->error : -EIO);
        }
        return st;
    }

    int readByte(std::uint8_t address, std::uint8_t command,
                 std::uint8_t &out, core::R8BusStatus *diag = nullptr) override {
        out = 0;
        std::shared_ptr<core::R8SmbusI2cTransport> t = copyInner();
        if (!t) {
            fillErr(diag, -ENODEV);
            recordError(-ENODEV);
            return -ENODEV;
        }
        const int rc = t->readByte(address, command, out, diag);
        if (rc != 0) recordError(rc);
        return rc;
    }

    int writeByte(std::uint8_t address, std::uint8_t command,
                  std::uint8_t value, core::R8BusStatus *diag = nullptr) override {
        std::shared_ptr<core::R8SmbusI2cTransport> t = copyInner();
        if (!t) {
            fillErr(diag, -ENODEV);
            recordError(-ENODEV);
            return -ENODEV;
        }
        const int rc = t->writeByte(address, command, value, diag);
        if (rc != 0) recordError(rc);
        return rc;
    }

    int readWord(std::uint8_t address, std::uint8_t command,
                 std::uint16_t &out, core::R8BusStatus *diag = nullptr) override {
        out = 0;
        std::shared_ptr<core::R8SmbusI2cTransport> t = copyInner();
        if (!t) {
            fillErr(diag, -ENODEV);
            recordError(-ENODEV);
            return -ENODEV;
        }
        const int rc = t->readWord(address, command, out, diag);
        if (rc != 0) recordError(rc);
        return rc;
    }

    int writeWord(std::uint8_t address, std::uint8_t command,
                  std::uint16_t value, core::R8BusStatus *diag = nullptr) override {
        std::shared_ptr<core::R8SmbusI2cTransport> t = copyInner();
        if (!t) {
            fillErr(diag, -ENODEV);
            recordError(-ENODEV);
            return -ENODEV;
        }
        const int rc = t->writeWord(address, command, value, diag);
        if (rc != 0) recordError(rc);
        return rc;
    }

    int readBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                  std::uint8_t *out, std::size_t outLen,
                  core::R8BusStatus *diag = nullptr) override {
        std::shared_ptr<core::R8SmbusI2cTransport> t = copyInner();
        if (!t) {
            fillErr(diag, -ENODEV);
            recordError(-ENODEV);
            return -ENODEV;
        }
        const int rc = t->readBlock(address, cmd, cmdLen, out, outLen, diag);
        if (rc != 0) recordError(rc);
        return rc;
    }

    int writeBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen,
                   core::R8BusStatus *diag = nullptr) override {
        std::shared_ptr<core::R8SmbusI2cTransport> t = copyInner();
        if (!t) {
            fillErr(diag, -ENODEV);
            recordError(-ENODEV);
            return -ENODEV;
        }
        if (cmd != nullptr && cmdLen == 1u && dataLen == 0u) {
            if (auto *fch = dynamic_cast<core::R8AmdFchSmbTransport *>(t.get())) {
                const int rc = fch->txRx(address, cmd, 1u, nullptr, 0u, diag);
                if (rc != 0) recordError(rc);
                return rc;
            }
        }
        int rc = t->writeBlock(address, cmd, cmdLen, data, dataLen, diag);
        if ((rc == -EINVAL || rc == -EOPNOTSUPP) &&
            cmd != nullptr && cmdLen == 1u && dataLen == 0u) {
            rc = t->writeByte(address, cmd[0], 0x00u, diag);
        }
        if (rc != 0) recordError(rc);
        return rc;
    }

    int resetController() override {
        std::shared_ptr<core::R8SmbusI2cTransport> t = copyInner();
        if (!t) {
            recordError(-ENODEV);
            return -ENODEV;
        }
        const int rc = t->resetController();
        if (rc != 0) recordError(rc);
        return rc;
    }

private:
    static void fillErr(core::R8BusStatus *diag, int err) {
        if (!diag) return;
        diag->error = err;
        diag->polls = 0;
        diag->rawStatus = 0;
    }

    void recordError(int err) {
        int expected = 0;
        (void)lastError_.compare_exchange_strong(expected, err);
    }

    std::shared_ptr<core::R8SmbusI2cTransport> copyInner() const {
        std::lock_guard<std::mutex> lock(mu_);
        return inner_;
    }

    mutable std::mutex mu_;
    std::shared_ptr<core::R8SmbusI2cTransport> inner_;
    std::atomic<int> lastError_;
};

} // namespace detail

namespace {

// ---------------------------------------------------------------------------
// Local pure-memory offline replay transports (zero hardware I/O)
// ---------------------------------------------------------------------------
class OfflineMemoryEc final : public core::R8EcTransport {
public:
    std::map<std::uint16_t, std::uint8_t> ram;

    static std::uint16_t key(std::uint8_t bank, std::uint8_t off) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bank) << 8) | off);
    }

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        const auto it = ram.find(key(bank, offset));
        out = (it != ram.end()) ? it->second : 0u;
        return 0;
    }
    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        ram[key(bank, offset)] = value;
        return 0;
    }
    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override {
        out = 0;
        if (offset == 0xffu) return -EINVAL;
        std::uint8_t lo = 0;
        std::uint8_t hi = 0;
        (void)readEcRamByte(bank, offset, lo);
        (void)readEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), hi);
        out = static_cast<std::uint16_t>(static_cast<unsigned>(lo) | (static_cast<unsigned>(hi) << 8u));
        return 0;
    }
    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override {
        if (offset == 0xffu) return -EINVAL;
        (void)writeEcRamByte(bank, offset, static_cast<std::uint8_t>(value & 0xffu));
        return writeEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u),
                              static_cast<std::uint8_t>((value >> 8u) & 0xffu));
    }
    int stopEc() override { return 0; }
    int startEc() override { return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOTSUP; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOTSUP; }
};

class OfflineMemorySmbus final : public core::R8SmbusI2cTransport {
public:
    std::map<std::uint8_t, std::uint8_t> currentPage;
    std::map<std::uint32_t, std::uint8_t> bytes;
    std::map<std::uint32_t, std::uint16_t> words;
    std::map<std::uint32_t, std::uint32_t> dwords;

    static std::uint32_t regKey(std::uint8_t addr, std::uint8_t page, std::uint8_t cmd) {
        return (static_cast<std::uint32_t>(addr) << 16) |
               (static_cast<std::uint32_t>(page) << 8) |
               static_cast<std::uint32_t>(cmd);
    }

    std::uint8_t pageFor(std::uint8_t addr) const {
        const auto it = currentPage.find(addr);
        return (it != currentPage.end()) ? it->second : 0u;
    }

    core::R8BusProbeStatus probeAddress(std::uint8_t, core::R8BusStatus *diag) override {
        if (diag) *diag = core::R8BusStatus{};
        return core::R8BusProbeStatus::Hit;
    }
    int readByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out, core::R8BusStatus *diag) override {
        if (diag) *diag = core::R8BusStatus{};
        const auto it = bytes.find(regKey(addr, pageFor(addr), cmd));
        if (it != bytes.end()) {
            out = it->second;
            return 0;
        }
        const auto it0 = bytes.find(regKey(addr, 0u, cmd));
        out = (it0 != bytes.end()) ? it0->second : 0u;
        return 0;
    }
    int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val, core::R8BusStatus *diag) override {
        if (diag) *diag = core::R8BusStatus{};
        if (cmd == 0x00u && (addr == 0x40u || addr == 0x42u || addr == 0x48u)) {
            currentPage[addr] = val;
            return 0;
        }
        bytes[regKey(addr, pageFor(addr), cmd)] = val;
        return 0;
    }
    int readWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t &out, core::R8BusStatus *diag) override {
        if (diag) *diag = core::R8BusStatus{};
        const auto it = words.find(regKey(addr, pageFor(addr), cmd));
        out = (it != words.end()) ? it->second : 0u;
        return 0;
    }
    int writeWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t val, core::R8BusStatus *diag) override {
        if (diag) *diag = core::R8BusStatus{};
        words[regKey(addr, pageFor(addr), cmd)] = val;
        return 0;
    }
    int readBlock(std::uint8_t addr, const std::uint8_t *cmd, std::size_t cmdLen,
                  std::uint8_t *out, std::size_t outLen, core::R8BusStatus *diag) override {
        if (diag) *diag = core::R8BusStatus{};
        if (!cmd || cmdLen < 1u || !out || outLen != 4u) return -EINVAL;
        const auto it = dwords.find(regKey(addr, pageFor(addr), cmd[0]));
        const std::uint32_t v = (it != dwords.end()) ? it->second : 0u;
        out[0] = static_cast<std::uint8_t>(v & 0xffu);
        out[1] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
        out[2] = static_cast<std::uint8_t>((v >> 16) & 0xffu);
        out[3] = static_cast<std::uint8_t>((v >> 24) & 0xffu);
        return 0;
    }
    int writeBlock(std::uint8_t addr, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen, core::R8BusStatus *diag) override {
        if (diag) *diag = core::R8BusStatus{};
        if (!cmd || cmdLen < 1u || !data || dataLen != 4u) return -EINVAL;
        const std::uint32_t v = static_cast<std::uint32_t>(data[0]) |
                                (static_cast<std::uint32_t>(data[1]) << 8) |
                                (static_cast<std::uint32_t>(data[2]) << 16) |
                                (static_cast<std::uint32_t>(data[3]) << 24);
        dwords[regKey(addr, pageFor(addr), cmd[0])] = v;
        return 0;
    }
    int resetController() override { return 0; }
};

// ---------------------------------------------------------------------------
// Shared formatting, JSON, file dialog & widget helper utilities
// ---------------------------------------------------------------------------
QPushButton *makeToolBtn(const QString &objName, const QString &text, QWidget *parent) {
    auto *btn = new QPushButton(text, parent);
    btn->setObjectName(objName);
    return btn;
}

QScrollArea *wrapInScrollArea(QWidget *host, QWidget *inner) {
    auto *sa = new QScrollArea(host);
    sa->setWidgetResizable(true);
    sa->setFrameShape(QFrame::NoFrame);
    sa->setWidget(inner);
    return sa;
}

QString formatHexU8(std::uint8_t v) {
    return QStringLiteral("0x%1").arg(static_cast<unsigned>(v), 2, 16, QLatin1Char('0'));
}

QString formatHexU64(std::uint64_t v) {
    return QStringLiteral("0x%1").arg(static_cast<qulonglong>(v), 16, 16, QLatin1Char('0'));
}

QString formatRgbHexQt(std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    return QStringLiteral("#%1%2%3")
        .arg(static_cast<unsigned>(r), 2, 16, QLatin1Char('0'))
        .arg(static_cast<unsigned>(g), 2, 16, QLatin1Char('0'))
        .arg(static_cast<unsigned>(b), 2, 16, QLatin1Char('0'));
}

QString probeStatusName(core::R8BusProbeStatus st) {
    switch (st) {
    case core::R8BusProbeStatus::Hit:
        return QStringLiteral("hit");
    case core::R8BusProbeStatus::Miss:
        return QStringLiteral("miss");
    case core::R8BusProbeStatus::BusError:
        return QStringLiteral("bus_error");
    }
    return QStringLiteral("unknown");
}

bool parseUInt64Strict(const QString &rawText, std::uint64_t &out) {
    out = 0;
    const QString s = rawText.trimmed();
    if (s.isEmpty() || s.startsWith(QLatin1Char('-')) || s.startsWith(QLatin1Char('+'))) {
        return false;
    }
    bool ok = false;
    qulonglong parsed = 0;
    if (s.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)) {
        const QString hex = s.mid(2);
        if (hex.isEmpty()) return false;
        parsed = hex.toULongLong(&ok, 16);
    } else {
        parsed = s.toULongLong(&ok, 10);
    }
    if (!ok) return false;
    out = static_cast<std::uint64_t>(parsed);
    return true;
}

bool parseJsonObjectStrict(const QString &jsonText, QJsonObject &out, QString &errOut) {
    out = QJsonObject();
    errOut.clear();
    if (jsonText.trimmed().isEmpty()) {
        errOut = QStringLiteral("Empty JSON input");
        return false;
    }
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonText.toUtf8(), &pe);
    if (pe.error != QJsonParseError::NoError) {
        errOut = QStringLiteral("JSON parse error: %1").arg(pe.errorString());
        return false;
    }
    if (!doc.isObject()) {
        errOut = QStringLiteral("Expected top-level JSON object");
        return false;
    }
    out = doc.object();
    return true;
}

bool jsonToUInt64(const QJsonValue &val, std::uint64_t &out, std::uint64_t maxVal) {
    out = 0;
    if (val.isDouble()) {
        const double d = val.toDouble();
        if (!std::isfinite(d) || d < 0.0 || std::floor(d) != d) return false;
        if (d > static_cast<double>(maxVal)) return false;
        out = static_cast<std::uint64_t>(d);
        return true;
    }
    if (val.isString()) {
        std::uint64_t parsed = 0;
        if (!parseUInt64Strict(val.toString(), parsed) || parsed > maxVal) return false;
        out = parsed;
        return true;
    }
    return false;
}

bool jsonToInt(const QJsonValue &val, int &out, int minVal, int maxVal) {
    out = 0;
    if (val.isDouble()) {
        const double d = val.toDouble();
        if (!std::isfinite(d) || std::floor(d) != d) return false;
        if (d < static_cast<double>(minVal) || d > static_cast<double>(maxVal)) return false;
        out = static_cast<int>(d);
        return true;
    }
    if (val.isString()) {
        bool ok = false;
        const int parsed = val.toString().trimmed().toInt(&ok, 10);
        if (!ok || parsed < minVal || parsed > maxVal) return false;
        out = parsed;
        return true;
    }
    return false;
}

bool jsonToDouble(const QJsonValue &val, double &out) {
    out = 0.0;
    if (val.isDouble()) {
        const double d = val.toDouble();
        if (!std::isfinite(d)) return false;
        out = d;
        return true;
    }
    if (val.isString()) {
        bool ok = false;
        const double d = val.toString().trimmed().toDouble(&ok);
        if (!ok || !std::isfinite(d)) return false;
        out = d;
        return true;
    }
    return false;
}

bool jsonToBool(const QJsonValue &val, bool &out) {
    if (val.isBool()) {
        out = val.toBool();
        return true;
    }
    if (val.isDouble()) {
        const double d = val.toDouble();
        if (d == 0.0) {
            out = false;
            return true;
        }
        if (d == 1.0) {
            out = true;
            return true;
        }
    }
    if (val.isString()) {
        const QString s = val.toString().trimmed().toLower();
        if (s == QStringLiteral("true") || s == QStringLiteral("1")) {
            out = true;
            return true;
        }
        if (s == QStringLiteral("false") || s == QStringLiteral("0")) {
            out = false;
            return true;
        }
    }
    return false;
}

bool resolveOpenPath(QWidget *parent,
                     const QString &title,
                     const QString &filter,
                     const QString &directPath,
                     bool suppressDialogs,
                     QString &pathOut,
                     QString &errOut) {
    pathOut.clear();
    errOut.clear();
    if (!directPath.isEmpty()) {
        pathOut = directPath;
        return true;
    }
    if (r9DialogsSuppressed(suppressDialogs)) {
        errOut = QStringLiteral("No input path provided while dialogs are suppressed");
        return false;
    }
    pathOut = QFileDialog::getOpenFileName(parent, title, QString(), filter);
    if (pathOut.isEmpty()) {
        errOut = QStringLiteral("File selection cancelled");
        return false;
    }
    return true;
}

bool resolveSavePath(QWidget *parent,
                     const QString &title,
                     const QString &defaultName,
                     const QString &filter,
                     const QString &directPath,
                     bool suppressDialogs,
                     QString &pathOut,
                     QString &errOut) {
    pathOut.clear();
    errOut.clear();
    if (!directPath.isEmpty()) {
        pathOut = directPath;
        return true;
    }
    if (r9DialogsSuppressed(suppressDialogs)) {
        errOut = QStringLiteral("No output path provided while dialogs are suppressed");
        return false;
    }
    pathOut = QFileDialog::getSaveFileName(parent, title, defaultName, filter);
    if (pathOut.isEmpty()) {
        errOut = QStringLiteral("File selection cancelled");
        return false;
    }
    return true;
}

QString readChildLabelText(const QWidget *root, const char *objName) {
    if (!root) return QString();
    const QLabel *lbl = root->findChild<QLabel *>(QString::fromLatin1(objName));
    return lbl ? lbl->text() : QString();
}

void setChildLabelText(QWidget *root, const char *objName, const QString &text) {
    if (!root) return;
    if (QLabel *lbl = root->findChild<QLabel *>(QString::fromLatin1(objName))) {
        lbl->setText(text);
    }
}

void clearInnerStatusLabel(QWidget *inner, const QString &idleText) {
    if (!inner) return;
    if (QLabel *lbl = inner->findChild<QLabel *>(QStringLiteral("statusLabel"))) {
        lbl->setText(idleText);
        lbl->setProperty("errorState", false);
    }
}

std::shared_ptr<core::R8Clock> resolveClock(const R9PanelLiveContext &ctx) {
    if (ctx.transports.clock) return ctx.transports.clock;
    return std::shared_ptr<core::R8Clock>(new core::R8SystemClock());
}

// ---------------------------------------------------------------------------
// Shared NVL MB3 JSON export / offline-capture helpers (Mode 3 & Mode 0)
// ---------------------------------------------------------------------------
struct NvlLabelMapEntry {
    const char *labelObj;
    const char *jsonKey;
};

const NvlLabelMapEntry kNvlValueLabels[19] = {
    {"label_8",  "vcore_mv"},
    {"label_9",  "vccsa_mv"},
    {"label_10", "vccio_mv"},
    {"label_11", "rail_1v8_cpu_mv"},
    {"label_12", "rail_1v8_soc_mv"},
    {"label_13", "rail_1v8_quiet_mv"},
    {"label_14", "vnnaon_mv"},
    {"label_25", "vnn_quiet_hidden_mv"},
    {"label_28", "mc_volt_mv"},
    {"label_38", "vccio_quiet_hidden_mv"},
    {"label_29", "rail_1v8_a_mv"},
    {"label_35", "rail_0v85_mv"},
    {"label_31", "rail_1v25_mv"},
    {"label_34", "gt_mv"},
    {"label_20", "vcore_ll"},
    {"label_21", "vccsa_ll"},
    {"label_22", "vcore_ocp_a"},
    {"label_23", "vccsa_ocp_a"},
    {"label_43", "vcore_offset_mv"}
};

QString exportNvlMb3PanelJson(const R8NvlMb3Panel *inner,
                              const QString &featureId,
                              const QString &objectName,
                              int mode,
                              bool includeMmioBase,
                              std::uint64_t mmioBase) {
    QJsonObject root;
    root.insert(QStringLiteral("feature_id"), featureId);
    root.insert(QStringLiteral("object_name"), objectName);
    root.insert(QStringLiteral("mode"), mode);
    root.insert(QStringLiteral("mode_name"),
                mode == 3 ? QStringLiteral("nvl_i2c_and_mb_smb") : QStringLiteral("ec_smbus"));
    root.insert(QStringLiteral("valid_mode"), inner ? inner->isValidMode() : false);
    if (includeMmioBase) {
        root.insert(QStringLiteral("nvl_i2c_mmio_base"), formatHexU64(mmioBase));
    }

    QJsonObject labelsObj;
    QJsonObject valuesObj;
    for (std::size_t i = 0; i < sizeof(kNvlValueLabels) / sizeof(kNvlValueLabels[0]); ++i) {
        const QString txt = readChildLabelText(inner, kNvlValueLabels[i].labelObj);
        labelsObj.insert(QString::fromLatin1(kNvlValueLabels[i].labelObj), txt);
        bool ok = false;
        const int num = txt.toInt(&ok);
        if (ok) {
            valuesObj.insert(QString::fromLatin1(kNvlValueLabels[i].jsonKey), num);
        } else {
            valuesObj.insert(QString::fromLatin1(kNvlValueLabels[i].jsonKey), txt);
        }
    }
    root.insert(QStringLiteral("labels"), labelsObj);
    root.insert(QStringLiteral("values"), valuesObj);
    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
}

bool loadNvlMb3OfflineJson(R8NvlMb3Panel *inner,
                           int defaultMode,
                           const QString &jsonText,
                           QString &statusOut) {
    statusOut.clear();
    QJsonObject root;
    if (!parseJsonObjectStrict(jsonText, root, statusOut)) return false;

    const QJsonObject inputs = root.contains(QStringLiteral("inputs")) &&
                                       root.value(QStringLiteral("inputs")).isObject()
                                   ? root.value(QStringLiteral("inputs")).toObject()
                                   : root;

    // Path A: Raw register capture format (vrm3701 / aux) decoded via R8NvlMb3Controller.
    if (inputs.contains(QStringLiteral("vrm3701")) || inputs.contains(QStringLiteral("aux"))) {
        int mode = defaultMode;
        if (inputs.contains(QStringLiteral("mode"))) {
            int parsedMode = defaultMode;
            if (!jsonToInt(inputs.value(QStringLiteral("mode")), parsedMode, -1, 16)) {
                statusOut = QStringLiteral("Invalid mode field in NVL MB3 capture");
                return false;
            }
            mode = parsedMode;
        }
        if (mode != 0 && mode != 3) {
            statusOut = QStringLiteral("Unsupported NVL MB3 capture mode (%1)").arg(mode);
            return false;
        }

        OfflineMemoryEc offEc;
        OfflineMemorySmbus offNvl;
        OfflineMemorySmbus offMb;
        OfflineMemorySmbus offEcSmb;
        OfflineMemorySmbus &vrmBus = (mode == 3) ? offNvl : offEcSmb;
        OfflineMemorySmbus &auxBus = (mode == 3) ? offMb : offEcSmb;

        if (inputs.contains(QStringLiteral("vrm3701"))) {
            if (!inputs.value(QStringLiteral("vrm3701")).isObject()) {
                statusOut = QStringLiteral("Expected vrm3701 object");
                return false;
            }
            const QJsonObject v = inputs.value(QStringLiteral("vrm3701")).toObject();
            struct WordKey { const char *name; std::uint8_t page; std::uint8_t reg; };
            static const WordKey kWords[8] = {
                {"p0_cf", 0x00u, 0xcfu}, {"p0_21", 0x00u, 0x21u},
                {"p1_cf", 0x01u, 0xcfu}, {"p1_21", 0x01u, 0x21u},
                {"p2_cf", 0x02u, 0xcfu}, {"p2_21", 0x02u, 0x21u},
                {"p51_02", 0x51u, 0x02u}, {"p55_02", 0x55u, 0x02u}
            };
            for (std::size_t i = 0; i < 8u; ++i) {
                const QString k = QString::fromLatin1(kWords[i].name);
                if (v.contains(k)) {
                    std::uint64_t val = 0;
                    if (!jsonToUInt64(v.value(k), val, 0xffffu)) {
                        statusOut = QStringLiteral("Invalid vrm3701 word field %1").arg(k);
                        return false;
                    }
                    vrmBus.words[OfflineMemorySmbus::regKey(0x40u, kWords[i].page, kWords[i].reg)] =
                        static_cast<std::uint16_t>(val);
                }
            }
            struct ByteKey { const char *name; std::uint8_t page; std::uint8_t reg; };
            static const ByteKey kBytes[2] = {
                {"p52_64", 0x52u, 0x64u}, {"p56_64", 0x56u, 0x64u}
            };
            for (std::size_t i = 0; i < 2u; ++i) {
                const QString k = QString::fromLatin1(kBytes[i].name);
                if (v.contains(k)) {
                    std::uint64_t val = 0;
                    if (!jsonToUInt64(v.value(k), val, 0xffu)) {
                        statusOut = QStringLiteral("Invalid vrm3701 byte field %1").arg(k);
                        return false;
                    }
                    vrmBus.bytes[OfflineMemorySmbus::regKey(0x40u, kBytes[i].page, kBytes[i].reg)] =
                        static_cast<std::uint8_t>(val);
                }
            }
        }

        if (inputs.contains(QStringLiteral("aux"))) {
            if (!inputs.value(QStringLiteral("aux")).isObject()) {
                statusOut = QStringLiteral("Expected aux object");
                return false;
            }
            const QJsonObject a = inputs.value(QStringLiteral("aux")).toObject();
            struct AuxKey { const char *name; std::uint8_t addr; std::uint8_t cmd; };
            static const AuxKey kAux[9] = {
                {"0x20_1", 0x20u, 1u}, {"0x20_2", 0x20u, 2u}, {"0x20_3", 0x20u, 3u},
                {"0x22_1", 0x22u, 1u}, {"0x22_2", 0x22u, 2u}, {"0x22_3", 0x22u, 3u},
                {"0x2a_1", 0x2au, 1u}, {"0x2a_2", 0x2au, 2u}, {"0x2a_3", 0x2au, 3u}
            };
            for (std::size_t i = 0; i < 9u; ++i) {
                const QString k = QString::fromLatin1(kAux[i].name);
                if (a.contains(k)) {
                    std::uint64_t val = 0;
                    if (!jsonToUInt64(a.value(k), val, 0xffu)) {
                        statusOut = QStringLiteral("Invalid aux byte field %1").arg(k);
                        return false;
                    }
                    auxBus.bytes[OfflineMemorySmbus::regKey(kAux[i].addr, 0u, kAux[i].cmd)] =
                        static_cast<std::uint8_t>(val);
                }
            }
        }

        core::R8NvlMb3Controller ctrl(mode, &offEc, &offNvl, &offMb, &offEcSmb,
                                      core::R8PanelPolicy::SafeHardwareWrite);
        const core::R8NvlMb3Snapshot snap = ctrl.refresh();
        if (snap.error != 0) {
            statusOut = QStringLiteral("Offline NVL MB3 decode error (%1)").arg(snap.error);
            return false;
        }
        for (std::size_t i = 0; i < snap.labels.size(); ++i) {
            setChildLabelText(inner, snap.labels[i].objectName,
                              QString::fromStdString(snap.labels[i].text));
        }
        statusOut = QStringLiteral("Loaded offline NVL MB3 capture (mode %1, zero hardware I/O)").arg(mode);
        return true;
    }

    // Path B: Exported / direct label or values object.
    int applied = 0;
    if (root.contains(QStringLiteral("labels")) && root.value(QStringLiteral("labels")).isObject()) {
        const QJsonObject labelsObj = root.value(QStringLiteral("labels")).toObject();
        for (std::size_t i = 0; i < sizeof(kNvlValueLabels) / sizeof(kNvlValueLabels[0]); ++i) {
            const QString key = QString::fromLatin1(kNvlValueLabels[i].labelObj);
            if (labelsObj.contains(key)) {
                setChildLabelText(inner, kNvlValueLabels[i].labelObj, labelsObj.value(key).toString());
                ++applied;
            }
        }
    }
    const QJsonObject valsObj = root.contains(QStringLiteral("values")) &&
                                        root.value(QStringLiteral("values")).isObject()
                                    ? root.value(QStringLiteral("values")).toObject()
                                    : root;
    for (std::size_t i = 0; i < sizeof(kNvlValueLabels) / sizeof(kNvlValueLabels[0]); ++i) {
        const QString key = QString::fromLatin1(kNvlValueLabels[i].jsonKey);
        if (!valsObj.contains(key)) continue;
        const QJsonValue v = valsObj.value(key);
        if (v.isDouble()) {
            setChildLabelText(inner, kNvlValueLabels[i].labelObj,
                              QString::number(static_cast<int>(v.toDouble())));
            ++applied;
        } else if (v.isString()) {
            setChildLabelText(inner, kNvlValueLabels[i].labelObj, v.toString());
            ++applied;
        }
    }
    if (applied == 0) {
        statusOut = QStringLiteral("Unrecognized NVL MB3 capture JSON schema");
        return false;
    }
    statusOut = QStringLiteral("Loaded offline NVL MB3 JSON (%1 field(s), zero hardware I/O)").arg(applied);
    return true;
}

// ---------------------------------------------------------------------------
// Shared TR5 VRM (am5_vrm_module) JSON export / offline-capture helpers
// ---------------------------------------------------------------------------
QJsonObject readVrmRailUiToJson(const R8Am5VrmModuleWidget *inner, int railIndex) {
    QJsonObject obj;
    if (!inner) return obj;
    const QLineEdit *vminE = (railIndex == 0) ? inner->vcoreVMinEdit() : inner->vsocVMinEdit();
    const QLineEdit *vmaxE = (railIndex == 0) ? inner->vcoreVMaxEdit() : inner->vsocVMaxEdit();
    const QLineEdit *llE = (railIndex == 0) ? inner->vcoreGamerLlEdit() : inner->vsocGamerLlEdit();
    const QComboBox *ioC = (railIndex == 0) ? inner->vcoreIoutCombo() : inner->vsocIoutCombo();
    const QComboBox *tpC = (railIndex == 0) ? inner->vcoreTempCombo() : inner->vsocTempCombo();
    const QComboBox *suC = (railIndex == 0) ? inner->vcoreSlewUpCombo() : inner->vsocSlewUpCombo();
    const QComboBox *sdC = (railIndex == 0) ? inner->vcoreSlewDownCombo() : inner->vsocSlewDownCombo();
    const QLineEdit *frE = (railIndex == 0) ? inner->vcoreFreqEdit() : inner->vsocFreqEdit();

    obj.insert(QStringLiteral("vmin_mv"), vminE ? vminE->text().toInt() : 0);
    obj.insert(QStringLiteral("vmax_mv"), vmaxE ? vmaxE->text().toInt() : 0);
    obj.insert(QStringLiteral("gamer_ll_mohms"), llE ? llE->text().toDouble() : 0.0);
    obj.insert(QStringLiteral("iout_scale_idx"), ioC ? ioC->currentIndex() : 0);
    obj.insert(QStringLiteral("iout_scale"), ioC ? ioC->currentText() : QString());
    obj.insert(QStringLiteral("temp_scale_idx"), tpC ? tpC->currentIndex() : 0);
    obj.insert(QStringLiteral("temp_scale"), tpC ? tpC->currentText() : QString());
    obj.insert(QStringLiteral("slew_up_idx"), suC ? suC->currentIndex() : 0);
    obj.insert(QStringLiteral("slew_up"), suC ? suC->currentText() : QString());
    obj.insert(QStringLiteral("slew_down_idx"), sdC ? sdC->currentIndex() : 0);
    obj.insert(QStringLiteral("slew_down"), sdC ? sdC->currentText() : QString());
    obj.insert(QStringLiteral("frequency_khz"), frE ? frE->text().toInt() : 0);
    return obj;
}

void writeVrmRailStateToUi(R8Am5VrmModuleWidget *inner,
                           int railIndex,
                           const core::R8Am5VrmRailState &rail) {
    if (!inner) return;
    QLineEdit *vminE = (railIndex == 0) ? inner->vcoreVMinEdit() : inner->vsocVMinEdit();
    QLineEdit *vmaxE = (railIndex == 0) ? inner->vcoreVMaxEdit() : inner->vsocVMaxEdit();
    QLineEdit *llE = (railIndex == 0) ? inner->vcoreGamerLlEdit() : inner->vsocGamerLlEdit();
    QComboBox *ioC = (railIndex == 0) ? inner->vcoreIoutCombo() : inner->vsocIoutCombo();
    QComboBox *tpC = (railIndex == 0) ? inner->vcoreTempCombo() : inner->vsocTempCombo();
    QComboBox *suC = (railIndex == 0) ? inner->vcoreSlewUpCombo() : inner->vsocSlewUpCombo();
    QComboBox *sdC = (railIndex == 0) ? inner->vcoreSlewDownCombo() : inner->vsocSlewDownCombo();
    QLineEdit *frE = (railIndex == 0) ? inner->vcoreFreqEdit() : inner->vsocFreqEdit();

    if (vminE) vminE->setText(QString::number(rail.vMinMv));
    if (vmaxE) vmaxE->setText(QString::number(rail.vMaxMv));
    if (llE) llE->setText(QString::number(rail.gamerLlMOhms, 'f', 3));
    if (ioC && rail.ioutScaleIdx >= 0 && rail.ioutScaleIdx < ioC->count()) {
        ioC->setCurrentIndex(rail.ioutScaleIdx);
    }
    if (tpC && rail.tempScaleIdx >= 0 && rail.tempScaleIdx < tpC->count()) {
        tpC->setCurrentIndex(rail.tempScaleIdx);
    }
    if (suC && rail.slewUpIdx >= 0 && rail.slewUpIdx < suC->count()) {
        suC->setCurrentIndex(rail.slewUpIdx);
    }
    if (sdC && rail.slewDownIdx >= 0 && rail.slewDownIdx < sdC->count()) {
        sdC->setCurrentIndex(rail.slewDownIdx);
    }
    if (frE) frE->setText(QString::number(rail.frequencyKhz));
}

bool decodeVrmRailJsonObj(const QJsonObject &obj,
                          int exponent,
                          core::R8Am5VrmRailState &out,
                          QString &errOut) {
    out = core::R8Am5VrmRailState();
    // Raw capture form (am5-vrm-refresh)
    if (obj.contains(QStringLiteral("vmin_raw")) ||
        obj.contains(QStringLiteral("vmax_raw")) ||
        obj.contains(QStringLiteral("freq_raw"))) {
        std::uint64_t vminRaw = 0, vmaxRaw = 0, freqRaw = 0, llRaw = 0;
        std::uint64_t iout = 0, temp = 0, slewRaw = 0;
        if (obj.contains(QStringLiteral("vmin_raw"))) {
            if (!jsonToUInt64(obj.value(QStringLiteral("vmin_raw")), vminRaw, 0xffffu)) {
                errOut = QStringLiteral("Invalid vmin_raw");
                return false;
            }
            out.vMinMv = core::r8Vrm192cDecodeLinear16Mv(static_cast<std::uint16_t>(vminRaw), exponent);
        }
        if (obj.contains(QStringLiteral("vmax_raw"))) {
            if (!jsonToUInt64(obj.value(QStringLiteral("vmax_raw")), vmaxRaw, 0xffffu)) {
                errOut = QStringLiteral("Invalid vmax_raw");
                return false;
            }
            out.vMaxMv = core::r8Vrm192cDecodeLinear16Mv(static_cast<std::uint16_t>(vmaxRaw), exponent);
        }
        if (obj.contains(QStringLiteral("freq_raw"))) {
            if (!jsonToUInt64(obj.value(QStringLiteral("freq_raw")), freqRaw, 0xffffu)) {
                errOut = QStringLiteral("Invalid freq_raw");
                return false;
            }
            out.frequencyKhz = core::r8Vrm192cDecodeFrequencyKhz(static_cast<std::uint16_t>(freqRaw));
        }
        if (obj.contains(QStringLiteral("gamer_ll_raw"))) {
            if (!jsonToUInt64(obj.value(QStringLiteral("gamer_ll_raw")), llRaw, 0xffffu)) {
                errOut = QStringLiteral("Invalid gamer_ll_raw");
                return false;
            }
            out.gamerLlMOhms = core::r8Vrm192cDecodeGamerLl(static_cast<std::uint16_t>(llRaw));
        }
        if (obj.contains(QStringLiteral("iout_scale"))) {
            if (!jsonToUInt64(obj.value(QStringLiteral("iout_scale")), iout, 3u)) {
                errOut = QStringLiteral("Invalid iout_scale");
                return false;
            }
            out.ioutScaleIdx = static_cast<int>(iout);
        }
        if (obj.contains(QStringLiteral("temp_scale"))) {
            if (!jsonToUInt64(obj.value(QStringLiteral("temp_scale")), temp, 1u)) {
                errOut = QStringLiteral("Invalid temp_scale");
                return false;
            }
            out.tempScaleIdx = static_cast<int>(temp);
        }
        if (obj.contains(QStringLiteral("slew_raw"))) {
            if (!jsonToUInt64(obj.value(QStringLiteral("slew_raw")), slewRaw, 0xffu)) {
                errOut = QStringLiteral("Invalid slew_raw");
                return false;
            }
            out.slewUpIdx = static_cast<int>(slewRaw & 0x0fu);
            out.slewDownIdx = static_cast<int>((slewRaw >> 4) & 0x0fu);
        }
        return true;
    }

    // Decoded / exported form
    bool matched = false;
    if (obj.contains(QStringLiteral("vmin_mv"))) {
        if (!jsonToInt(obj.value(QStringLiteral("vmin_mv")), out.vMinMv, 0, 5000)) {
            errOut = QStringLiteral("Invalid vmin_mv");
            return false;
        }
        matched = true;
    }
    if (obj.contains(QStringLiteral("vmax_mv"))) {
        if (!jsonToInt(obj.value(QStringLiteral("vmax_mv")), out.vMaxMv, 0, 5000)) {
            errOut = QStringLiteral("Invalid vmax_mv");
            return false;
        }
        matched = true;
    }
    if (obj.contains(QStringLiteral("gamer_ll_mohms"))) {
        if (!jsonToDouble(obj.value(QStringLiteral("gamer_ll_mohms")), out.gamerLlMOhms)) {
            errOut = QStringLiteral("Invalid gamer_ll_mohms");
            return false;
        }
        matched = true;
    }
    if (obj.contains(QStringLiteral("iout_scale_idx"))) {
        if (!jsonToInt(obj.value(QStringLiteral("iout_scale_idx")), out.ioutScaleIdx, 0, 3)) {
            errOut = QStringLiteral("Invalid iout_scale_idx");
            return false;
        }
        matched = true;
    } else if (obj.contains(QStringLiteral("iout_scale")) &&
               obj.value(QStringLiteral("iout_scale")).isDouble()) {
        if (!jsonToInt(obj.value(QStringLiteral("iout_scale")), out.ioutScaleIdx, 0, 3)) {
            errOut = QStringLiteral("Invalid iout_scale");
            return false;
        }
        matched = true;
    }
    if (obj.contains(QStringLiteral("temp_scale_idx"))) {
        if (!jsonToInt(obj.value(QStringLiteral("temp_scale_idx")), out.tempScaleIdx, 0, 1)) {
            errOut = QStringLiteral("Invalid temp_scale_idx");
            return false;
        }
        matched = true;
    } else if (obj.contains(QStringLiteral("temp_scale")) &&
               obj.value(QStringLiteral("temp_scale")).isDouble()) {
        if (!jsonToInt(obj.value(QStringLiteral("temp_scale")), out.tempScaleIdx, 0, 1)) {
            errOut = QStringLiteral("Invalid temp_scale");
            return false;
        }
        matched = true;
    }
    if (obj.contains(QStringLiteral("slew_up_idx"))) {
        if (!jsonToInt(obj.value(QStringLiteral("slew_up_idx")), out.slewUpIdx, 0, 15)) {
            errOut = QStringLiteral("Invalid slew_up_idx");
            return false;
        }
        matched = true;
    } else if (obj.contains(QStringLiteral("slew_up")) &&
               obj.value(QStringLiteral("slew_up")).isDouble()) {
        if (!jsonToInt(obj.value(QStringLiteral("slew_up")), out.slewUpIdx, 0, 15)) {
            errOut = QStringLiteral("Invalid slew_up");
            return false;
        }
        matched = true;
    }
    if (obj.contains(QStringLiteral("slew_down_idx"))) {
        if (!jsonToInt(obj.value(QStringLiteral("slew_down_idx")), out.slewDownIdx, 0, 15)) {
            errOut = QStringLiteral("Invalid slew_down_idx");
            return false;
        }
        matched = true;
    } else if (obj.contains(QStringLiteral("slew_down")) &&
               obj.value(QStringLiteral("slew_down")).isDouble()) {
        if (!jsonToInt(obj.value(QStringLiteral("slew_down")), out.slewDownIdx, 0, 15)) {
            errOut = QStringLiteral("Invalid slew_down");
            return false;
        }
        matched = true;
    }
    if (obj.contains(QStringLiteral("frequency_khz"))) {
        if (!jsonToInt(obj.value(QStringLiteral("frequency_khz")), out.frequencyKhz, -4096, 10000)) {
            errOut = QStringLiteral("Invalid frequency_khz");
            return false;
        }
        matched = true;
    }
    if (!matched) {
        errOut = QStringLiteral("No recognized TR5 VRM rail fields");
    }
    return matched;
}

QString exportTr5VrmJson(const R8Am5VrmModuleWidget *inner,
                         const QString &featureId,
                         const QString &objectName) {
    QJsonObject root;
    root.insert(QStringLiteral("feature_id"), featureId);
    root.insert(QStringLiteral("object_name"), objectName);
    if (inner) {
        const auto &ctrl = inner->controller();
        root.insert(QStringLiteral("address"), formatHexU8(ctrl.config().address));
        root.insert(QStringLiteral("title"), QString::fromStdString(ctrl.config().title));
        root.insert(QStringLiteral("calibrated"), ctrl.isCalibrated());
        root.insert(QStringLiteral("vout_exponent"), ctrl.voutExponent());
    }
    root.insert(QStringLiteral("vcore"), readVrmRailUiToJson(inner, 0));
    root.insert(QStringLiteral("vsoc"), readVrmRailUiToJson(inner, 1));
    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
}

bool loadTr5VrmOfflineJson(R8Am5VrmModuleWidget *inner,
                           const QString &jsonText,
                           QString &statusOut) {
    statusOut.clear();
    QJsonObject root;
    if (!parseJsonObjectStrict(jsonText, root, statusOut)) return false;

    const QJsonObject inputs = root.contains(QStringLiteral("inputs")) &&
                                       root.value(QStringLiteral("inputs")).isObject()
                                   ? root.value(QStringLiteral("inputs")).toObject()
                                   : root;

    int exponent = inner ? inner->controller().voutExponent() : -9;
    if (inputs.contains(QStringLiteral("vout_mode"))) {
        std::uint64_t vm = 0;
        if (!jsonToUInt64(inputs.value(QStringLiteral("vout_mode")), vm, 0xffu)) {
            statusOut = QStringLiteral("Invalid vout_mode in TR5 VRM capture");
            return false;
        }
        exponent = core::r8Vrm192cDecodeExponent(static_cast<std::uint8_t>(vm));
    } else if (inputs.contains(QStringLiteral("vout_exponent"))) {
        if (!jsonToInt(inputs.value(QStringLiteral("vout_exponent")), exponent, -16, 15)) {
            statusOut = QStringLiteral("Invalid vout_exponent in TR5 VRM capture");
            return false;
        }
    }

    int railsLoaded = 0;
    if (inputs.contains(QStringLiteral("vcore")) && inputs.value(QStringLiteral("vcore")).isObject()) {
        core::R8Am5VrmRailState vc;
        if (!decodeVrmRailJsonObj(inputs.value(QStringLiteral("vcore")).toObject(), exponent, vc, statusOut)) {
            return false;
        }
        writeVrmRailStateToUi(inner, 0, vc);
        ++railsLoaded;
    }
    if (inputs.contains(QStringLiteral("vsoc")) && inputs.value(QStringLiteral("vsoc")).isObject()) {
        core::R8Am5VrmRailState vs;
        if (!decodeVrmRailJsonObj(inputs.value(QStringLiteral("vsoc")).toObject(), exponent, vs, statusOut)) {
            return false;
        }
        writeVrmRailStateToUi(inner, 1, vs);
        ++railsLoaded;
    }
    // Single-rail capture format (am5-vrm-apply-vcore / vsoc)
    if (railsLoaded == 0) {
        core::R8Am5VrmRailState single;
        if (decodeVrmRailJsonObj(inputs, exponent, single, statusOut)) {
            const int targetRail = (root.value(QStringLiteral("action")).toString() ==
                                    QStringLiteral("am5-vrm-apply-vsoc"))
                                       ? 1
                                       : 0;
            writeVrmRailStateToUi(inner, targetRail, single);
            ++railsLoaded;
        }
    }
    if (railsLoaded == 0) {
        if (statusOut.isEmpty()) {
            statusOut = QStringLiteral("Unrecognized TR5 VRM capture JSON schema");
        }
        return false;
    }
    statusOut = QStringLiteral("Loaded offline TR5 VRM capture (%1 rail(s), exp %2, zero hardware I/O)")
                    .arg(railsLoaded)
                    .arg(exponent);
    return true;
}

} // namespace

// ============================================================================
// 1. R9D01GptMbHost
// ============================================================================

R9D01GptMbHost::R9D01GptMbHost(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      suppressDialogs_(ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")),
      confirmHook_(),
      ecProxy_(ctx.transports.ec
                   ? std::make_shared<detail::R9D01GatedEcProxy>(ctx.transports.ec)
                   : std::shared_ptr<detail::R9D01GatedEcProxy>()),
      ecSmbusProxy_(ctx.transports.ecSmbus
                        ? std::make_shared<detail::R9D01GatedSmbusProxy>(ctx.transports.ecSmbus)
                        : std::shared_ptr<detail::R9D01GatedSmbusProxy>()),
      lastProbeStatus_(core::R8BusProbeStatus::Miss),
      lastProbeError_(0),
      statusBanner_(nullptr),
      inner_(nullptr) {
    setObjectName(QStringLiteral("r9D01GptMbPanel"));
    setWindowTitle(QStringLiteral("Strix Halo Motherboard Tuning (gpt_mb)"));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(6, 6, 6, 6);
    root->setSpacing(6);

    auto *toolbar = new QHBoxLayout();
    auto *probeBtn = makeToolBtn(QStringLiteral("r9D01GptMbProbeBtn"),
                                 QStringLiteral("Probe VRM1 (0x42)"), this);
    auto *refreshBtn = makeToolBtn(QStringLiteral("r9D01GptMbRefreshBtn"),
                                   QStringLiteral("Refresh"), this);
    auto *loadBtn = makeToolBtn(QStringLiteral("r9D01GptMbLoadJsonBtn"),
                                QStringLiteral("Load Capture JSON"), this);
    auto *exportBtn = makeToolBtn(QStringLiteral("r9D01GptMbExportJsonBtn"),
                                  QStringLiteral("Export JSON"), this);
    toolbar->addWidget(probeBtn);
    toolbar->addWidget(refreshBtn);
    toolbar->addWidget(loadBtn);
    toolbar->addWidget(exportBtn);
    toolbar->addStretch(1);
    root->addLayout(toolbar);

    statusBanner_ = r9MakeStatusBanner(
        this, QStringLiteral("r9D01GptMbStatusBanner"),
        ctx_.hasEcSmbus()
            ? QStringLiteral("Live EC-SMBus bound (idle). Click Probe VRM1 or Refresh, or load offline capture JSON.")
            : QStringLiteral("No live EC-SMBus transport bound. Offline capture JSON load/export available."));
    r9SetStatusBanner(statusBanner_, statusBanner_->text(), false);
    root->addWidget(statusBanner_);

    // Proxies stay UNARMED during R8GptMbPanel construction -> ZERO hardware I/O in ctor!
    inner_ = new R8GptMbPanel(ecProxy_, ecSmbusProxy_, true, this);
    if (ecProxy_) ecProxy_->setArmed(true);
    if (ecSmbusProxy_) ecSmbusProxy_->setArmed(true);
    clearInnerStatusLabel(inner_,
                          ctx_.hasEcSmbus()
                              ? QStringLiteral("Idle (click Refresh)")
                              : QStringLiteral("Detached (no EC-SMBus transport)"));
    syncInnerConfirmPolicy();

    root->addWidget(wrapInScrollArea(this, inner_), 1);

    connect(probeBtn, &QPushButton::clicked, this, &R9D01GptMbHost::onProbeClicked);
    connect(refreshBtn, &QPushButton::clicked, this, &R9D01GptMbHost::onRefreshClicked);
    connect(loadBtn, &QPushButton::clicked, this, &R9D01GptMbHost::onLoadJsonClicked);
    connect(exportBtn, &QPushButton::clicked, this, &R9D01GptMbHost::onExportJsonClicked);
}

R9D01GptMbHost::~R9D01GptMbHost() {
    if (inner_) {
        delete inner_;
        inner_ = nullptr;
    }
}

void R9D01GptMbHost::syncInnerConfirmPolicy() {
    if (!inner_) return;
    inner_->setConfirmWrites(true);
    inner_->setShowInfoDialogs(!r9DialogsSuppressed(suppressDialogs_));
    inner_->setConfirmCallback([this](const QString &title, const QString &message) -> bool {
        if (!r9ConfirmHardwareWrite(this, title, message, suppressDialogs_, true, confirmHook_)) {
            return false;
        }
        std::string cpuVendor;
        if (core::r9RequireAmdLiveHost(ctx_.transports, &cpuVendor) != 0) {
            const QString vendorText = cpuVendor.empty()
                ? QStringLiteral("non-AMD")
                : QString::fromStdString(cpuVendor);
            r9SetStatusBanner(
                statusBanner_,
                QStringLiteral("GPT MB write refused (-19 / -ENODEV): AMD-only live feature on non-AMD host (%1)")
                    .arg(vendorText),
                true);
            return false;
        }
        return true;
    });
}

void R9D01GptMbHost::setSuppressDialogs(bool suppress) {
    suppressDialogs_ = suppress;
    syncInnerConfirmPolicy();
}

void R9D01GptMbHost::setConfirmHook(R9ConfirmHook hook) {
    confirmHook_ = std::move(hook);
    syncInnerConfirmPolicy();
}

core::R8BusProbeStatus R9D01GptMbHost::probeVrm1() {
    std::string cpuVendor;
    if (core::r9RequireAmdLiveHost(ctx_.transports, &cpuVendor) != 0) {
        const QString vendorText = cpuVendor.empty()
            ? QStringLiteral("non-AMD")
            : QString::fromStdString(cpuVendor);
        lastProbeStatus_ = core::R8BusProbeStatus::BusError;
        lastProbeError_ = -ENODEV;
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("GPT MB probe refused (-19 / -ENODEV): AMD-only live feature on non-AMD host (%1)")
                .arg(vendorText),
            true);
        return lastProbeStatus_;
    }
    core::R8GptMbController ctrl(ecProxy_.get(), ecSmbusProxy_.get(), true,
                                 core::R8PanelPolicy::SafeHardwareWrite);
    core::R8BusStatus diag;
    lastProbeStatus_ = ctrl.probeVrm1Presence(&diag);
    lastProbeError_ = diag.error;
    if (lastProbeStatus_ == core::R8BusProbeStatus::Hit) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Probe VRM1 @ 0x42: HIT (polls=%1)").arg(diag.polls),
                          false);
    } else if (lastProbeStatus_ == core::R8BusProbeStatus::Miss) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Probe VRM1 @ 0x42: MISS (no ACK, polls=%1)").arg(diag.polls),
                          false);
    } else {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Probe VRM1 @ 0x42: BUS ERROR (%1)").arg(diag.error),
                          true);
    }
    return lastProbeStatus_;
}

bool R9D01GptMbHost::refresh() {
    if (!inner_) return false;
    std::string cpuVendor;
    if (core::r9RequireAmdLiveHost(ctx_.transports, &cpuVendor) != 0) {
        const QString vendorText = cpuVendor.empty()
            ? QStringLiteral("non-AMD")
            : QString::fromStdString(cpuVendor);
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("GPT MB refresh refused (-19 / -ENODEV): AMD-only live feature on non-AMD host (%1)")
                .arg(vendorText),
            true);
        return false;
    }
    const bool ok = inner_->refresh();
    if (ok) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Refreshed GPT MB live telemetry (Vcore=%1 mV, VSOC=%2 mV, 1V8=%3 mV)")
                              .arg(inner_->lastSnapshot().vcoreMv)
                              .arg(inner_->lastSnapshot().vsocMv)
                              .arg(inner_->lastSnapshot().rail1v8Mv),
                          false);
    } else {
        r9SetStatusBanner(statusBanner_, inner_->statusText(), true);
    }
    return ok;
}

QString R9D01GptMbHost::exportJson() const {
    QJsonObject root;
    root.insert(QStringLiteral("feature_id"), QStringLiteral("r9.d01.gpt_mb"));
    root.insert(QStringLiteral("object_name"), objectName());
    root.insert(QStringLiteral("strix_halo"), true);
    root.insert(QStringLiteral("live_transport_bound"), ctx_.hasEcSmbus());
    root.insert(QStringLiteral("probe_status"), probeStatusName(lastProbeStatus_));
    root.insert(QStringLiteral("probe_error"), lastProbeError_);

    struct GptFieldMap { const char *labelObj; const char *jsonKey; };
    static const GptFieldMap kFields[15] = {
        {"label_8",  "vcore_mv"},
        {"label_9",  "vccd_mv"},
        {"label_10", "vsoc_mv"},
        {"label_11", "vddio_a_mv"},
        {"label_12", "vddio_b_mv"},
        {"label_13", "mem_vddq_a_mv"},
        {"label_14", "mem_vddq_b_mv"},
        {"label_50", "dram_vdd_a_offset_mv"},
        {"label_16", "dram_vdd_b_offset_mv"},
        {"label_17", "rail_1v8_mv"},
        {"label_28", "vcore_ocp_a"},
        {"label_29", "vccd_ocp_a"},
        {"label_30", "vsoc_ocp_a"},
        {"label_39", "vmax_mv"},
        {"label_42", "vmin_mv"}
    };
    QJsonObject values;
    for (std::size_t i = 0; i < 15u; ++i) {
        const QString txt = readChildLabelText(inner_, kFields[i].labelObj);
        bool ok = false;
        const int num = txt.toInt(&ok);
        if (ok) values.insert(QString::fromLatin1(kFields[i].jsonKey), num);
        else values.insert(QString::fromLatin1(kFields[i].jsonKey), txt);
    }
    root.insert(QStringLiteral("values"), values);
    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
}

bool R9D01GptMbHost::exportJsonToFile(const QString &directPath) {
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this, QStringLiteral("Export GPT MB JSON"),
        QStringLiteral("JSON (*.json);;All Files (*)"),
        exportJson(), directPath, suppressDialogs_, &err);
    r9SetStatusBanner(statusBanner_,
                      ok ? QStringLiteral("Exported GPT MB JSON") : err, !ok);
    return ok;
}

bool R9D01GptMbHost::loadOfflineCaptureJsonText(const QString &jsonText) {
    QJsonObject root;
    QString err;
    if (!parseJsonObjectStrict(jsonText, root, err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }

    const QJsonObject inputs = root.contains(QStringLiteral("inputs")) &&
                                       root.value(QStringLiteral("inputs")).isObject()
                                   ? root.value(QStringLiteral("inputs")).toObject()
                                   : root;

    // Path A: Raw register capture (vrm2825 / vrm2901 / ec_0x28)
    if (inputs.contains(QStringLiteral("vrm2825")) ||
        inputs.contains(QStringLiteral("vrm2901")) ||
        inputs.contains(QStringLiteral("ec_0x28"))) {
        bool strixHalo = true;
        if (inputs.contains(QStringLiteral("strix_halo"))) {
            if (!jsonToBool(inputs.value(QStringLiteral("strix_halo")), strixHalo)) {
                r9SetStatusBanner(statusBanner_, QStringLiteral("Invalid strix_halo boolean"), true);
                return false;
            }
        }
        OfflineMemoryEc offEc;
        OfflineMemorySmbus offSmb;

        if (inputs.contains(QStringLiteral("vrm2825"))) {
            if (!inputs.value(QStringLiteral("vrm2825")).isObject()) {
                r9SetStatusBanner(statusBanner_, QStringLiteral("Expected vrm2825 object"), true);
                return false;
            }
            const QJsonObject v1 = inputs.value(QStringLiteral("vrm2825")).toObject();
            struct WKey { const char *name; std::uint8_t page; std::uint8_t reg; };
            static const WKey kV1[11] = {
                {"p0_5f", 0u, 0x5fu}, {"p0_21", 0u, 0x21u}, {"p0_76", 0u, 0x76u},
                {"p0_2b", 0u, 0x2bu}, {"p0_24", 0u, 0x24u},
                {"p1_5f", 1u, 0x5fu}, {"p1_21", 1u, 0x21u}, {"p1_76", 1u, 0x76u},
                {"p2_5f", 2u, 0x5fu}, {"p2_21", 2u, 0x21u}, {"p2_76", 2u, 0x76u}
            };
            for (std::size_t i = 0; i < 11u; ++i) {
                const QString k = QString::fromLatin1(kV1[i].name);
                if (v1.contains(k)) {
                    std::uint64_t val = 0;
                    if (!jsonToUInt64(v1.value(k), val, 0xffffu)) {
                        r9SetStatusBanner(statusBanner_, QStringLiteral("Invalid vrm2825 field %1").arg(k), true);
                        return false;
                    }
                    offSmb.words[OfflineMemorySmbus::regKey(0x42u, kV1[i].page, kV1[i].reg)] =
                        static_cast<std::uint16_t>(val);
                }
            }
        }
        if (inputs.contains(QStringLiteral("vrm2901"))) {
            if (!inputs.value(QStringLiteral("vrm2901")).isObject()) {
                r9SetStatusBanner(statusBanner_, QStringLiteral("Expected vrm2901 object"), true);
                return false;
            }
            const QJsonObject v2 = inputs.value(QStringLiteral("vrm2901")).toObject();
            struct WKey { const char *name; std::uint8_t page; std::uint8_t reg; };
            static const WKey kV2[6] = {
                {"p0_62", 0u, 0x62u}, {"p0_21", 0u, 0x21u},
                {"p1_62", 1u, 0x62u}, {"p1_21", 1u, 0x21u},
                {"p2_21", 2u, 0x21u}, {"p3_21", 3u, 0x21u}
            };
            for (std::size_t i = 0; i < 6u; ++i) {
                const QString k = QString::fromLatin1(kV2[i].name);
                if (v2.contains(k)) {
                    std::uint64_t val = 0;
                    if (!jsonToUInt64(v2.value(k), val, 0xffffu)) {
                        r9SetStatusBanner(statusBanner_, QStringLiteral("Invalid vrm2901 field %1").arg(k), true);
                        return false;
                    }
                    offSmb.words[OfflineMemorySmbus::regKey(0x48u, kV2[i].page, kV2[i].reg)] =
                        static_cast<std::uint16_t>(val);
                }
            }
        }
        if (inputs.contains(QStringLiteral("ec_0x28"))) {
            if (!inputs.value(QStringLiteral("ec_0x28")).isObject()) {
                r9SetStatusBanner(statusBanner_, QStringLiteral("Expected ec_0x28 object"), true);
                return false;
            }
            const QJsonObject aux = inputs.value(QStringLiteral("ec_0x28")).toObject();
            struct BKey { const char *name; std::uint8_t cmd; };
            static const BKey kAux[3] = {{"cmd_01", 0x01u}, {"cmd_02", 0x02u}, {"cmd_03", 0x03u}};
            for (std::size_t i = 0; i < 3u; ++i) {
                const QString k = QString::fromLatin1(kAux[i].name);
                if (aux.contains(k)) {
                    std::uint64_t val = 0;
                    if (!jsonToUInt64(aux.value(k), val, 0xffu)) {
                        r9SetStatusBanner(statusBanner_, QStringLiteral("Invalid ec_0x28 field %1").arg(k), true);
                        return false;
                    }
                    offSmb.bytes[OfflineMemorySmbus::regKey(0x28u, 0u, kAux[i].cmd)] =
                        static_cast<std::uint8_t>(val);
                }
            }
        }

        core::R8GptMbController ctrl(&offEc, &offSmb, strixHalo,
                                     core::R8PanelPolicy::SafeHardwareWrite);
        const core::R8GptMbSnapshot snap = ctrl.refresh();
        if (snap.error != 0) {
            r9SetStatusBanner(statusBanner_,
                              QStringLiteral("Offline GPT MB decode error (%1)").arg(snap.error),
                              true);
            return false;
        }
        setChildLabelText(inner_, "label_8", QString::number(snap.vcoreMv));
        setChildLabelText(inner_, "label_9", QString::number(snap.vccdMv));
        setChildLabelText(inner_, "label_10", QString::number(snap.vsocMv));
        setChildLabelText(inner_, "label_11", QString::number(snap.vddioAMv));
        setChildLabelText(inner_, "label_12", QString::number(snap.vddioBMv));
        setChildLabelText(inner_, "label_13", QString::number(snap.memVddqAMv));
        setChildLabelText(inner_, "label_14", QString::number(snap.memVddqBMv));
        setChildLabelText(inner_, "label_39", QString::number(snap.vmaxMv));
        setChildLabelText(inner_, "label_42", QString::number(snap.vminMv));
        setChildLabelText(inner_, "label_28", QString::number(snap.vcoreOcpA));
        setChildLabelText(inner_, "label_29", QString::number(snap.vccdOcpA));
        setChildLabelText(inner_, "label_30", QString::number(snap.vsocOcpA));
        setChildLabelText(inner_, "label_50", QString::number(snap.dramVddAOffsetMv));
        setChildLabelText(inner_, "label_16", QString::number(snap.dramVddBOffsetMv));
        setChildLabelText(inner_, "label_17", QString::number(snap.rail1v8Mv));
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Loaded offline GPT MB capture (Vcore=%1 mV, 1V8=%2 mV, zero hardware I/O)")
                              .arg(snap.vcoreMv)
                              .arg(snap.rail1v8Mv),
                          false);
        return true;
    }

    // Path B: Exported / direct value fields
    const QJsonObject vals = root.contains(QStringLiteral("values")) &&
                                     root.value(QStringLiteral("values")).isObject()
                                 ? root.value(QStringLiteral("values")).toObject()
                                 : root;
    struct GptFieldMap { const char *labelObj; const char *jsonKey; };
    static const GptFieldMap kFields[15] = {
        {"label_8",  "vcore_mv"},
        {"label_9",  "vccd_mv"},
        {"label_10", "vsoc_mv"},
        {"label_11", "vddio_a_mv"},
        {"label_12", "vddio_b_mv"},
        {"label_13", "mem_vddq_a_mv"},
        {"label_14", "mem_vddq_b_mv"},
        {"label_50", "dram_vdd_a_offset_mv"},
        {"label_16", "dram_vdd_b_offset_mv"},
        {"label_17", "rail_1v8_mv"},
        {"label_28", "vcore_ocp_a"},
        {"label_29", "vccd_ocp_a"},
        {"label_30", "vsoc_ocp_a"},
        {"label_39", "vmax_mv"},
        {"label_42", "vmin_mv"}
    };
    int applied = 0;
    for (std::size_t i = 0; i < 15u; ++i) {
        const QString k = QString::fromLatin1(kFields[i].jsonKey);
        if (!vals.contains(k)) continue;
        int num = 0;
        if (jsonToInt(vals.value(k), num, -100000, 100000)) {
            setChildLabelText(inner_, kFields[i].labelObj, QString::number(num));
            ++applied;
        }
    }
    if (applied == 0) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Unrecognized GPT MB capture JSON schema"), true);
        return false;
    }
    r9SetStatusBanner(statusBanner_,
                      QStringLiteral("Loaded offline GPT MB JSON (%1 field(s), zero hardware I/O)").arg(applied),
                      false);
    return true;
}

bool R9D01GptMbHost::loadOfflineCaptureJsonFile(const QString &directPath) {
    QString path, err;
    if (!resolveOpenPath(this, QStringLiteral("Load GPT MB Capture JSON"),
                         QStringLiteral("JSON (*.json);;All Files (*)"),
                         directPath, suppressDialogs_, path, err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    QString text;
    if (!r9ReadBoundedUtf8File(path, text, 4u * 1024u * 1024u, &err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    return loadOfflineCaptureJsonText(text);
}

void R9D01GptMbHost::onProbeClicked() { (void)probeVrm1(); }
void R9D01GptMbHost::onRefreshClicked() { (void)refresh(); }
void R9D01GptMbHost::onLoadJsonClicked() { (void)loadOfflineCaptureJsonFile(); }
void R9D01GptMbHost::onExportJsonClicked() { (void)exportJsonToFile(); }

// ============================================================================
// 2. R9D01NvlMb3I2cHost (Mode 3: NVL_I2C + MB_SMB)
// ============================================================================

R9D01NvlMb3I2cHost::R9D01NvlMb3I2cHost(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      suppressDialogs_(ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")),
      confirmHook_(),
      vrmInitialized_(false),
      mmioBase_(ctx.transports.nvlI2cConcrete
                    ? ctx.transports.nvlI2cConcrete->mmioBase()
                    : core::R8NvlI2cMasterConfig::DefaultMmioBase),
      ecProxy_(ctx.transports.ec
                   ? std::make_shared<detail::R9D01GatedEcProxy>(ctx.transports.ec)
                   : std::shared_ptr<detail::R9D01GatedEcProxy>()),
      nvlI2cProxy_(ctx.transports.nvlI2c
                       ? std::make_shared<detail::R9D01GatedSmbusProxy>(ctx.transports.nvlI2c)
                       : std::shared_ptr<detail::R9D01GatedSmbusProxy>()),
      mbSmbProxy_(ctx.transports.mbSmb
                      ? std::make_shared<detail::R9D01GatedSmbusProxy>(ctx.transports.mbSmb)
                      : std::shared_ptr<detail::R9D01GatedSmbusProxy>()),
      ecSmbusProxy_(ctx.transports.ecSmbus
                        ? std::make_shared<detail::R9D01GatedSmbusProxy>(ctx.transports.ecSmbus)
                        : std::shared_ptr<detail::R9D01GatedSmbusProxy>()),
      mmioBaseEdit_(nullptr),
      statusBanner_(nullptr),
      inner_(nullptr) {
    setObjectName(QStringLiteral("r9D01NvlMb3I2cPanel"));
    setWindowTitle(QStringLiteral("Nova Lake I2C Motherboard Tuning (nvl_mb3 mode 3)"));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(6, 6, 6, 6);
    root->setSpacing(6);

    auto *toolbar = new QHBoxLayout();
    auto *refreshBtn = makeToolBtn(QStringLiteral("r9D01NvlMb3I2cRefreshBtn"),
                                   QStringLiteral("Refresh"), this);
    auto *saveVroBtn = makeToolBtn(QStringLiteral("r9D01NvlMb3I2cSaveVroBtn"),
                                   QStringLiteral("Save .vro"), this);
    auto *loadVroBtn = makeToolBtn(QStringLiteral("r9D01NvlMb3I2cLoadVroBtn"),
                                   QStringLiteral("Load .vro"), this);
    auto *loadJsonBtn = makeToolBtn(QStringLiteral("r9D01NvlMb3I2cLoadJsonBtn"),
                                    QStringLiteral("Load Capture JSON"), this);
    auto *exportJsonBtn = makeToolBtn(QStringLiteral("r9D01NvlMb3I2cExportJsonBtn"),
                                      QStringLiteral("Export JSON"), this);
    toolbar->addWidget(refreshBtn);
    toolbar->addWidget(saveVroBtn);
    toolbar->addWidget(loadVroBtn);
    toolbar->addWidget(loadJsonBtn);
    toolbar->addWidget(exportJsonBtn);
    toolbar->addStretch(1);
    root->addLayout(toolbar);

    auto *mmioRow = new QHBoxLayout();
    mmioRow->addWidget(new QLabel(QStringLiteral("NVL I2C MMIO Base:"), this));
    mmioBaseEdit_ = new QLineEdit(formatHexU64(mmioBase_), this);
    mmioBaseEdit_->setObjectName(QStringLiteral("r9D01NvlI2cMmioBaseEdit"));
    auto *setBaseBtn = makeToolBtn(QStringLiteral("r9D01NvlI2cSetBaseBtn"),
                                   QStringLiteral("Set MMIO Base"), this);
    mmioRow->addWidget(mmioBaseEdit_, 1);
    mmioRow->addWidget(setBaseBtn);
    root->addLayout(mmioRow);

    const bool hasMode3 = ctx_.hasNvlI2c() && ctx_.hasMbSmb();
    statusBanner_ = r9MakeStatusBanner(
        this, QStringLiteral("r9D01NvlMb3I2cStatusBanner"),
        hasMode3
            ? QStringLiteral("Mode 3 (NVL_I2C @ %1 + MB_SMB) bound (idle). Click Refresh or load offline JSON.")
                  .arg(formatHexU64(mmioBase_))
            : QStringLiteral("Mode 3 detached (missing NVL_I2C/MB_SMB). Offline JSON load/export available."));
    r9SetStatusBanner(statusBanner_, statusBanner_->text(), false);
    root->addWidget(statusBanner_);

    // Proxies stay UNARMED during R8NvlMb3Panel construction -> ZERO hardware I/O in ctor!
    inner_ = new R8NvlMb3Panel(3, ecProxy_, nvlI2cProxy_, mbSmbProxy_, ecSmbusProxy_, this);
    if (ecProxy_) ecProxy_->setArmed(true);
    if (nvlI2cProxy_) nvlI2cProxy_->setArmed(true);
    if (mbSmbProxy_) mbSmbProxy_->setArmed(true);
    if (ecSmbusProxy_) ecSmbusProxy_->setArmed(true);
    clearInnerStatusLabel(inner_,
                          hasMode3
                              ? QStringLiteral("Idle - mode 3 (click Refresh)")
                              : QStringLiteral("Detached - mode 3 (no live transport)"));
    syncInnerConfirmPolicy();

    // Rewire inner Save/Load .vro buttons so suppressDialogs_ is honored (zero modal QFileDialog in headless tests).
    if (QPushButton *innerSaveBtn = inner_->findChild<QPushButton *>(QStringLiteral("pushButton_3"))) {
        disconnect(innerSaveBtn, &QPushButton::clicked, inner_, nullptr);
        connect(innerSaveBtn, &QPushButton::clicked, this, &R9D01NvlMb3I2cHost::onSaveVroClicked);
    }
    if (QPushButton *innerLoadBtn = inner_->findChild<QPushButton *>(QStringLiteral("pushButton_4"))) {
        disconnect(innerLoadBtn, &QPushButton::clicked, inner_, nullptr);
        connect(innerLoadBtn, &QPushButton::clicked, this, &R9D01NvlMb3I2cHost::onLoadVroClicked);
    }

    root->addWidget(wrapInScrollArea(this, inner_), 1);

    connect(refreshBtn, &QPushButton::clicked, this, &R9D01NvlMb3I2cHost::onRefreshClicked);
    connect(setBaseBtn, &QPushButton::clicked, this, &R9D01NvlMb3I2cHost::onSetMmioBaseClicked);
    connect(saveVroBtn, &QPushButton::clicked, this, &R9D01NvlMb3I2cHost::onSaveVroClicked);
    connect(loadVroBtn, &QPushButton::clicked, this, &R9D01NvlMb3I2cHost::onLoadVroClicked);
    connect(loadJsonBtn, &QPushButton::clicked, this, &R9D01NvlMb3I2cHost::onLoadJsonClicked);
    connect(exportJsonBtn, &QPushButton::clicked, this, &R9D01NvlMb3I2cHost::onExportJsonClicked);
}

R9D01NvlMb3I2cHost::~R9D01NvlMb3I2cHost() {
    if (inner_) {
        delete inner_;
        inner_ = nullptr;
    }
}

int R9D01NvlMb3I2cHost::ensureVrmInitialized() {
    if (core::r9RequireIntelLiveHost(ctx_.transports) != 0) return -ENODEV;
    if (vrmInitialized_) return 0;
    core::R8NvlMb3Controller ctrl(3, ecProxy_.get(), nvlI2cProxy_.get(),
                                  mbSmbProxy_.get(), ecSmbusProxy_.get(),
                                  core::R8PanelPolicy::SafeHardwareWrite);
    if (!ctrl.isValid()) return ctrl.initError();
    int resumeErr = 0;
    const int rc = ctrl.initializeVrm(&resumeErr);
    if (rc == 0 && resumeErr == 0) {
        vrmInitialized_ = true;
        return 0;
    }
    return (rc != 0) ? rc : resumeErr;
}

void R9D01NvlMb3I2cHost::syncInnerConfirmPolicy() {
    if (!inner_) return;
    inner_->setConfirmWrites(true);
    inner_->setShowInfoDialogs(!r9DialogsSuppressed(suppressDialogs_));
    inner_->setConfirmCallback([this](const QString &title, const QString &message) -> bool {
        if (!r9ConfirmHardwareWrite(this, title, message, suppressDialogs_, true, confirmHook_)) {
            return false;
        }
        std::string cpuVendor;
        if (core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor) != 0) {
            const QString vendorText = cpuVendor.empty()
                ? QStringLiteral("non-Intel")
                : QString::fromStdString(cpuVendor);
            r9SetStatusBanner(
                statusBanner_,
                QStringLiteral("NVL MB3 (mode 3 I2C) refused (-19 / -ENODEV): Intel-only live feature on non-Intel host (%1)")
                    .arg(vendorText),
                true);
            return false;
        }
        const int initRc = ensureVrmInitialized();
        if (initRc != 0) {
            r9SetStatusBanner(statusBanner_,
                              QStringLiteral("Mode 3 VRM3701 deferred init failed (%1)").arg(initRc),
                              true);
            return false;
        }
        return true;
    });
}

void R9D01NvlMb3I2cHost::setSuppressDialogs(bool suppress) {
    suppressDialogs_ = suppress;
    syncInnerConfirmPolicy();
}

void R9D01NvlMb3I2cHost::setConfirmHook(R9ConfirmHook hook) {
    confirmHook_ = std::move(hook);
    syncInnerConfirmPolicy();
}

bool R9D01NvlMb3I2cHost::setNvlI2cMmioBase(std::uint64_t mmioBase) {
    if (mmioBase == 0u) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("NVL I2C MMIO base must be non-zero"), true);
        return false;
    }
    mmioBase_ = mmioBase;
    vrmInitialized_ = false;
    if (mmioBaseEdit_) mmioBaseEdit_->setText(formatHexU64(mmioBase_));

    if (ctx_.transports.lowLevel && nvlI2cProxy_) {
        core::R8NvlI2cMasterConfig cfg = ctx_.transports.nvlI2cConcrete
                                             ? ctx_.transports.nvlI2cConcrete->config()
                                             : core::R8NvlI2cMasterConfig();
        cfg.mmioBase = mmioBase_;
        std::shared_ptr<core::R8NvlI2cMaster> rebuilt(
            new core::R8NvlI2cMaster(*ctx_.transports.lowLevel, cfg));
        ctx_.transports.nvlI2cConcrete = rebuilt;
        ctx_.transports.nvlI2c = rebuilt;
        nvlI2cProxy_->setTarget(rebuilt);
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("NVL I2C transport rebound to MMIO base %1")
                              .arg(formatHexU64(mmioBase_)),
                          false);
    } else {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("NVL I2C MMIO base recorded as %1 (no low-level MMIO bus bound)")
                              .arg(formatHexU64(mmioBase_)),
                          false);
    }
    return true;
}

bool R9D01NvlMb3I2cHost::applyMmioBaseFromInput() {
    if (!mmioBaseEdit_) return false;
    std::uint64_t parsed = 0;
    if (!parseUInt64Strict(mmioBaseEdit_->text(), parsed) || parsed == 0u) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Invalid NVL I2C MMIO base address: '%1'")
                              .arg(mmioBaseEdit_->text()),
                          true);
        return false;
    }
    return setNvlI2cMmioBase(parsed);
}

bool R9D01NvlMb3I2cHost::refresh() {
    if (!inner_ || !inner_->isValidMode()) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Mode 3 transport not bound"), true);
        return false;
    }
    std::string cpuVendor;
    if (core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor) != 0) {
        const QString vendorText = cpuVendor.empty()
            ? QStringLiteral("non-Intel")
            : QString::fromStdString(cpuVendor);
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("NVL MB3 (mode 3 I2C) refresh refused (-19 / -ENODEV): Intel-only live feature on non-Intel host (%1)")
                .arg(vendorText),
            true);
        return false;
    }
    const int initRc = ensureVrmInitialized();
    if (initRc != 0) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Mode 3 VRM3701 deferred init failed (%1)").arg(initRc),
                          true);
        return false;
    }
    const bool ok = inner_->refresh();
    if (ok) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Refreshed NVL MB3 (mode 3, Vcore=%1 mV, GT=%2 mV, VCCSA=%3 mV)")
                              .arg(inner_->lastSnapshot().vcoreMv)
                              .arg(inner_->lastSnapshot().gtMv)
                              .arg(inner_->lastSnapshot().vccsaMv),
                          false);
    } else {
        r9SetStatusBanner(statusBanner_, inner_->statusText(), true);
    }
    return ok;
}

bool R9D01NvlMb3I2cHost::saveVroToFile(const QString &directPath) {
    if (!inner_ || !inner_->isValidMode()) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Mode 3 transport not bound; cannot save .vro"), true);
        return false;
    }
    QString path, err;
    if (!resolveSavePath(this, QStringLiteral("Save NVL MB3 .vro Profile"),
                         QStringLiteral("volt_profile.vro"),
                         QStringLiteral("Profiles (*.vro);;All Files (*)"),
                         directPath, suppressDialogs_, path, err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    std::string cpuVendor;
    if (core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor) != 0) {
        const QString vendorText = cpuVendor.empty()
            ? QStringLiteral("non-Intel")
            : QString::fromStdString(cpuVendor);
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("NVL MB3 (mode 3 I2C) save .vro refused (-19 / -ENODEV): Intel-only live feature on non-Intel host (%1)")
                .arg(vendorText),
            true);
        return false;
    }
    const int initRc = ensureVrmInitialized();
    if (initRc != 0) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Mode 3 VRM3701 deferred init failed (%1)").arg(initRc),
                          true);
        return false;
    }
    const bool ok = inner_->saveProfileToFile(path);
    r9SetStatusBanner(statusBanner_, ok ? QStringLiteral("Saved .vro profile") : inner_->statusText(), !ok);
    return ok;
}

bool R9D01NvlMb3I2cHost::loadVroFromFile(const QString &directPath) {
    if (!inner_ || !inner_->isValidMode()) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Mode 3 transport not bound; cannot load .vro"), true);
        return false;
    }
    QString path, err;
    if (!resolveOpenPath(this, QStringLiteral("Load NVL MB3 .vro Profile"),
                         QStringLiteral("Profiles (*.vro);;All Files (*)"),
                         directPath, suppressDialogs_, path, err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    std::string cpuVendor;
    if (core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor) != 0) {
        const QString vendorText = cpuVendor.empty()
            ? QStringLiteral("non-Intel")
            : QString::fromStdString(cpuVendor);
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("NVL MB3 (mode 3 I2C) load .vro refused (-19 / -ENODEV): Intel-only live feature on non-Intel host (%1)")
                .arg(vendorText),
            true);
        return false;
    }
    const bool ok = inner_->loadProfileFromFile(path);
    r9SetStatusBanner(statusBanner_, ok ? QStringLiteral("Loaded and applied .vro profile") : inner_->statusText(), !ok);
    return ok;
}

QString R9D01NvlMb3I2cHost::exportJson() const {
    return exportNvlMb3PanelJson(inner_, QStringLiteral("r9.d01.nvl_mb3_i2c"),
                                 objectName(), 3, true, mmioBase_);
}

bool R9D01NvlMb3I2cHost::exportJsonToFile(const QString &directPath) {
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this, QStringLiteral("Export NVL MB3 I2C JSON"),
        QStringLiteral("JSON (*.json);;All Files (*)"),
        exportJson(), directPath, suppressDialogs_, &err);
    r9SetStatusBanner(statusBanner_, ok ? QStringLiteral("Exported NVL MB3 I2C JSON") : err, !ok);
    return ok;
}

bool R9D01NvlMb3I2cHost::loadOfflineCaptureJsonText(const QString &jsonText) {
    QString status;
    const bool ok = loadNvlMb3OfflineJson(inner_, 3, jsonText, status);
    r9SetStatusBanner(statusBanner_, status, !ok);
    return ok;
}

bool R9D01NvlMb3I2cHost::loadOfflineCaptureJsonFile(const QString &directPath) {
    QString path, err;
    if (!resolveOpenPath(this, QStringLiteral("Load NVL MB3 Capture JSON"),
                         QStringLiteral("JSON (*.json);;All Files (*)"),
                         directPath, suppressDialogs_, path, err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    QString text;
    if (!r9ReadBoundedUtf8File(path, text, 4u * 1024u * 1024u, &err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    return loadOfflineCaptureJsonText(text);
}

void R9D01NvlMb3I2cHost::onRefreshClicked() { (void)refresh(); }
void R9D01NvlMb3I2cHost::onSetMmioBaseClicked() { (void)applyMmioBaseFromInput(); }
void R9D01NvlMb3I2cHost::onSaveVroClicked() { (void)saveVroToFile(); }
void R9D01NvlMb3I2cHost::onLoadVroClicked() { (void)loadVroFromFile(); }
void R9D01NvlMb3I2cHost::onLoadJsonClicked() { (void)loadOfflineCaptureJsonFile(); }
void R9D01NvlMb3I2cHost::onExportJsonClicked() { (void)exportJsonToFile(); }

// ============================================================================
// 3. R9D01NvlMb3EcSmbHost (Mode 0: EC-SMB)
// ============================================================================

R9D01NvlMb3EcSmbHost::R9D01NvlMb3EcSmbHost(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      suppressDialogs_(ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")),
      confirmHook_(),
      vrmInitialized_(false),
      ecProxy_(ctx.transports.ec
                   ? std::make_shared<detail::R9D01GatedEcProxy>(ctx.transports.ec)
                   : std::shared_ptr<detail::R9D01GatedEcProxy>()),
      nvlI2cProxy_(ctx.transports.nvlI2c
                       ? std::make_shared<detail::R9D01GatedSmbusProxy>(ctx.transports.nvlI2c)
                       : std::shared_ptr<detail::R9D01GatedSmbusProxy>()),
      mbSmbProxy_(ctx.transports.mbSmb
                      ? std::make_shared<detail::R9D01GatedSmbusProxy>(ctx.transports.mbSmb)
                      : std::shared_ptr<detail::R9D01GatedSmbusProxy>()),
      ecSmbusProxy_(ctx.transports.ecSmbus
                        ? std::make_shared<detail::R9D01GatedSmbusProxy>(ctx.transports.ecSmbus)
                        : std::shared_ptr<detail::R9D01GatedSmbusProxy>()),
      statusBanner_(nullptr),
      inner_(nullptr) {
    setObjectName(QStringLiteral("r9D01NvlMb3EcSmbPanel"));
    setWindowTitle(QStringLiteral("Nova Lake EC-SMB Motherboard Tuning (nvl_mb3 mode 0)"));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(6, 6, 6, 6);
    root->setSpacing(6);

    auto *toolbar = new QHBoxLayout();
    auto *refreshBtn = makeToolBtn(QStringLiteral("r9D01NvlMb3EcSmbRefreshBtn"),
                                   QStringLiteral("Refresh"), this);
    auto *saveVroBtn = makeToolBtn(QStringLiteral("r9D01NvlMb3EcSmbSaveVroBtn"),
                                   QStringLiteral("Save .vro"), this);
    auto *loadVroBtn = makeToolBtn(QStringLiteral("r9D01NvlMb3EcSmbLoadVroBtn"),
                                   QStringLiteral("Load .vro"), this);
    auto *loadJsonBtn = makeToolBtn(QStringLiteral("r9D01NvlMb3EcSmbLoadJsonBtn"),
                                    QStringLiteral("Load Capture JSON"), this);
    auto *exportJsonBtn = makeToolBtn(QStringLiteral("r9D01NvlMb3EcSmbExportJsonBtn"),
                                      QStringLiteral("Export JSON"), this);
    toolbar->addWidget(refreshBtn);
    toolbar->addWidget(saveVroBtn);
    toolbar->addWidget(loadVroBtn);
    toolbar->addWidget(loadJsonBtn);
    toolbar->addWidget(exportJsonBtn);
    toolbar->addStretch(1);
    root->addLayout(toolbar);

    const bool hasMode0 = ctx_.hasEcSmbus();
    statusBanner_ = r9MakeStatusBanner(
        this, QStringLiteral("r9D01NvlMb3EcSmbStatusBanner"),
        hasMode0
            ? QStringLiteral("Mode 0 (EC-SMB) bound (idle). Click Refresh or load offline JSON.")
            : QStringLiteral("Mode 0 detached (missing EC-SMBus). Offline JSON load/export available."));
    r9SetStatusBanner(statusBanner_, statusBanner_->text(), false);
    root->addWidget(statusBanner_);

    // Proxies stay UNARMED during R8NvlMb3Panel construction -> ZERO hardware I/O in ctor!
    inner_ = new R8NvlMb3Panel(0, ecProxy_, nvlI2cProxy_, mbSmbProxy_, ecSmbusProxy_, this);
    if (ecProxy_) ecProxy_->setArmed(true);
    if (nvlI2cProxy_) nvlI2cProxy_->setArmed(true);
    if (mbSmbProxy_) mbSmbProxy_->setArmed(true);
    if (ecSmbusProxy_) ecSmbusProxy_->setArmed(true);
    clearInnerStatusLabel(inner_,
                          hasMode0
                              ? QStringLiteral("Idle - mode 0 (click Refresh)")
                              : QStringLiteral("Detached - mode 0 (no live transport)"));
    syncInnerConfirmPolicy();

    // Rewire inner Save/Load .vro buttons so suppressDialogs_ is honored (zero modal QFileDialog in headless tests).
    if (QPushButton *innerSaveBtn = inner_->findChild<QPushButton *>(QStringLiteral("pushButton_3"))) {
        disconnect(innerSaveBtn, &QPushButton::clicked, inner_, nullptr);
        connect(innerSaveBtn, &QPushButton::clicked, this, &R9D01NvlMb3EcSmbHost::onSaveVroClicked);
    }
    if (QPushButton *innerLoadBtn = inner_->findChild<QPushButton *>(QStringLiteral("pushButton_4"))) {
        disconnect(innerLoadBtn, &QPushButton::clicked, inner_, nullptr);
        connect(innerLoadBtn, &QPushButton::clicked, this, &R9D01NvlMb3EcSmbHost::onLoadVroClicked);
    }

    root->addWidget(wrapInScrollArea(this, inner_), 1);

    connect(refreshBtn, &QPushButton::clicked, this, &R9D01NvlMb3EcSmbHost::onRefreshClicked);
    connect(saveVroBtn, &QPushButton::clicked, this, &R9D01NvlMb3EcSmbHost::onSaveVroClicked);
    connect(loadVroBtn, &QPushButton::clicked, this, &R9D01NvlMb3EcSmbHost::onLoadVroClicked);
    connect(loadJsonBtn, &QPushButton::clicked, this, &R9D01NvlMb3EcSmbHost::onLoadJsonClicked);
    connect(exportJsonBtn, &QPushButton::clicked, this, &R9D01NvlMb3EcSmbHost::onExportJsonClicked);
}

R9D01NvlMb3EcSmbHost::~R9D01NvlMb3EcSmbHost() {
    if (inner_) {
        delete inner_;
        inner_ = nullptr;
    }
}

int R9D01NvlMb3EcSmbHost::ensureVrmInitialized() {
    if (core::r9RequireIntelLiveHost(ctx_.transports) != 0) return -ENODEV;
    if (vrmInitialized_) return 0;
    core::R8NvlMb3Controller ctrl(0, ecProxy_.get(), nvlI2cProxy_.get(),
                                  mbSmbProxy_.get(), ecSmbusProxy_.get(),
                                  core::R8PanelPolicy::SafeHardwareWrite);
    if (!ctrl.isValid()) return ctrl.initError();
    int resumeErr = 0;
    const int rc = ctrl.initializeVrm(&resumeErr);
    if (rc == 0 && resumeErr == 0) {
        vrmInitialized_ = true;
        return 0;
    }
    return (rc != 0) ? rc : resumeErr;
}

void R9D01NvlMb3EcSmbHost::syncInnerConfirmPolicy() {
    if (!inner_) return;
    inner_->setConfirmWrites(true);
    inner_->setShowInfoDialogs(!r9DialogsSuppressed(suppressDialogs_));
    inner_->setConfirmCallback([this](const QString &title, const QString &message) -> bool {
        if (!r9ConfirmHardwareWrite(this, title, message, suppressDialogs_, true, confirmHook_)) {
            return false;
        }
        std::string cpuVendor;
        if (core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor) != 0) {
            const QString vendorText = cpuVendor.empty()
                ? QStringLiteral("non-Intel")
                : QString::fromStdString(cpuVendor);
            r9SetStatusBanner(
                statusBanner_,
                QStringLiteral("NVL MB3 (mode 0 EC-SMB) refused (-19 / -ENODEV): Intel-only live feature on non-Intel host (%1)")
                    .arg(vendorText),
                true);
            return false;
        }
        const int initRc = ensureVrmInitialized();
        if (initRc != 0) {
            r9SetStatusBanner(statusBanner_,
                              QStringLiteral("Mode 0 VRM3701 deferred init failed (%1)").arg(initRc),
                              true);
            return false;
        }
        return true;
    });
}

void R9D01NvlMb3EcSmbHost::setSuppressDialogs(bool suppress) {
    suppressDialogs_ = suppress;
    syncInnerConfirmPolicy();
}

void R9D01NvlMb3EcSmbHost::setConfirmHook(R9ConfirmHook hook) {
    confirmHook_ = std::move(hook);
    syncInnerConfirmPolicy();
}

bool R9D01NvlMb3EcSmbHost::refresh() {
    if (!inner_ || !inner_->isValidMode()) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Mode 0 EC-SMBus transport not bound"), true);
        return false;
    }
    std::string cpuVendor;
    if (core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor) != 0) {
        const QString vendorText = cpuVendor.empty()
            ? QStringLiteral("non-Intel")
            : QString::fromStdString(cpuVendor);
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("NVL MB3 (mode 0 EC-SMB) refresh refused (-19 / -ENODEV): Intel-only live feature on non-Intel host (%1)")
                .arg(vendorText),
            true);
        return false;
    }
    const int initRc = ensureVrmInitialized();
    if (initRc != 0) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Mode 0 VRM3701 deferred init failed (%1)").arg(initRc),
                          true);
        return false;
    }
    const bool ok = inner_->refresh();
    if (ok) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Refreshed NVL MB3 (mode 0 EC-SMB, Vcore=%1 mV, GT=%2 mV, VCCSA=%3 mV)")
                              .arg(inner_->lastSnapshot().vcoreMv)
                              .arg(inner_->lastSnapshot().gtMv)
                              .arg(inner_->lastSnapshot().vccsaMv),
                          false);
    } else {
        r9SetStatusBanner(statusBanner_, inner_->statusText(), true);
    }
    return ok;
}

bool R9D01NvlMb3EcSmbHost::saveVroToFile(const QString &directPath) {
    if (!inner_ || !inner_->isValidMode()) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Mode 0 transport not bound; cannot save .vro"), true);
        return false;
    }
    QString path, err;
    if (!resolveSavePath(this, QStringLiteral("Save NVL MB3 EC-SMB .vro Profile"),
                         QStringLiteral("volt_profile.vro"),
                         QStringLiteral("Profiles (*.vro);;All Files (*)"),
                         directPath, suppressDialogs_, path, err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    std::string cpuVendor;
    if (core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor) != 0) {
        const QString vendorText = cpuVendor.empty()
            ? QStringLiteral("non-Intel")
            : QString::fromStdString(cpuVendor);
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("NVL MB3 (mode 0 EC-SMB) save .vro refused (-19 / -ENODEV): Intel-only live feature on non-Intel host (%1)")
                .arg(vendorText),
            true);
        return false;
    }
    const int initRc = ensureVrmInitialized();
    if (initRc != 0) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Mode 0 VRM3701 deferred init failed (%1)").arg(initRc),
                          true);
        return false;
    }
    const bool ok = inner_->saveProfileToFile(path);
    r9SetStatusBanner(statusBanner_, ok ? QStringLiteral("Saved .vro profile") : inner_->statusText(), !ok);
    return ok;
}

bool R9D01NvlMb3EcSmbHost::loadVroFromFile(const QString &directPath) {
    if (!inner_ || !inner_->isValidMode()) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Mode 0 transport not bound; cannot load .vro"), true);
        return false;
    }
    QString path, err;
    if (!resolveOpenPath(this, QStringLiteral("Load NVL MB3 EC-SMB .vro Profile"),
                         QStringLiteral("Profiles (*.vro);;All Files (*)"),
                         directPath, suppressDialogs_, path, err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    std::string cpuVendor;
    if (core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor) != 0) {
        const QString vendorText = cpuVendor.empty()
            ? QStringLiteral("non-Intel")
            : QString::fromStdString(cpuVendor);
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("NVL MB3 (mode 0 EC-SMB) load .vro refused (-19 / -ENODEV): Intel-only live feature on non-Intel host (%1)")
                .arg(vendorText),
            true);
        return false;
    }
    const bool ok = inner_->loadProfileFromFile(path);
    r9SetStatusBanner(statusBanner_, ok ? QStringLiteral("Loaded and applied .vro profile") : inner_->statusText(), !ok);
    return ok;
}

QString R9D01NvlMb3EcSmbHost::exportJson() const {
    return exportNvlMb3PanelJson(inner_, QStringLiteral("r9.d01.nvl_mb3_ecsmb"),
                                 objectName(), 0, false, 0u);
}

bool R9D01NvlMb3EcSmbHost::exportJsonToFile(const QString &directPath) {
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this, QStringLiteral("Export NVL MB3 EC-SMB JSON"),
        QStringLiteral("JSON (*.json);;All Files (*)"),
        exportJson(), directPath, suppressDialogs_, &err);
    r9SetStatusBanner(statusBanner_, ok ? QStringLiteral("Exported NVL MB3 EC-SMB JSON") : err, !ok);
    return ok;
}

bool R9D01NvlMb3EcSmbHost::loadOfflineCaptureJsonText(const QString &jsonText) {
    QString status;
    const bool ok = loadNvlMb3OfflineJson(inner_, 0, jsonText, status);
    r9SetStatusBanner(statusBanner_, status, !ok);
    return ok;
}

bool R9D01NvlMb3EcSmbHost::loadOfflineCaptureJsonFile(const QString &directPath) {
    QString path, err;
    if (!resolveOpenPath(this, QStringLiteral("Load NVL MB3 EC-SMB Capture JSON"),
                         QStringLiteral("JSON (*.json);;All Files (*)"),
                         directPath, suppressDialogs_, path, err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    QString text;
    if (!r9ReadBoundedUtf8File(path, text, 4u * 1024u * 1024u, &err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    return loadOfflineCaptureJsonText(text);
}

void R9D01NvlMb3EcSmbHost::onRefreshClicked() { (void)refresh(); }
void R9D01NvlMb3EcSmbHost::onSaveVroClicked() { (void)saveVroToFile(); }
void R9D01NvlMb3EcSmbHost::onLoadVroClicked() { (void)loadVroFromFile(); }
void R9D01NvlMb3EcSmbHost::onLoadJsonClicked() { (void)loadOfflineCaptureJsonFile(); }
void R9D01NvlMb3EcSmbHost::onExportJsonClicked() { (void)exportJsonToFile(); }

// ============================================================================
// 4. R9D01MountCompassHost (8-Zone Mount Compass, ReadOnly)
// ============================================================================

R9D01MountCompassHost::R9D01MountCompassHost(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      suppressDialogs_(ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")),
      monitorBtn_(nullptr),
      statusBanner_(nullptr),
      inner_(nullptr) {
    setObjectName(QStringLiteral("r9D01MountCompassPanel"));
    setWindowTitle(QStringLiteral("Mount Compass 8-Zone Pressure Monitor (NVLPressureChart)"));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(6, 6, 6, 6);
    root->setSpacing(6);

    auto *toolbar = new QHBoxLayout();
    auto *pollBtn = makeToolBtn(QStringLiteral("r9D01MountCompassPollBtn"),
                                QStringLiteral("Poll Once"), this);
    monitorBtn_ = makeToolBtn(QStringLiteral("r9D01MountCompassMonitorBtn"),
                              QStringLiteral("Start Live Polling"), this);
    auto *specBtn = makeToolBtn(QStringLiteral("r9D01MountCompassSpecBtn"),
                                QStringLiteral("Spec"), this);
    auto *loadBtn = makeToolBtn(QStringLiteral("r9D01MountCompassLoadJsonBtn"),
                                QStringLiteral("Load Capture JSON"), this);
    auto *exportBtn = makeToolBtn(QStringLiteral("r9D01MountCompassExportJsonBtn"),
                                  QStringLiteral("Export JSON"), this);
    toolbar->addWidget(pollBtn);
    toolbar->addWidget(monitorBtn_);
    toolbar->addWidget(specBtn);
    toolbar->addWidget(loadBtn);
    toolbar->addWidget(exportBtn);
    toolbar->addStretch(1);
    root->addLayout(toolbar);

    statusBanner_ = r9MakeStatusBanner(
        this, QStringLiteral("r9D01MountCompassStatusBanner"),
        ctx_.hasEc()
            ? QStringLiteral("Mount Compass (Read-Only, EC bank 2 0x0b..0x12) idle. Click Poll Once or Start Live Polling.")
            : QStringLiteral("Mount Compass detached (no EC transport). Offline capture JSON load/export available."));
    r9SetStatusBanner(statusBanner_, statusBanner_->text(), false);
    root->addWidget(statusBanner_);

    // autoStart = false -> ZERO hardware/thread/timer I/O in ctor!
    inner_ = new R8NvlPressureChartWidget(ctx_.transports.ec, 100, 1000, false, this);
    root->addWidget(inner_, 1);

    connect(pollBtn, &QPushButton::clicked, this, &R9D01MountCompassHost::onPollClicked);
    connect(monitorBtn_, &QPushButton::clicked, this, &R9D01MountCompassHost::onToggleMonitorClicked);
    connect(specBtn, &QPushButton::clicked, this, &R9D01MountCompassHost::onSpecClicked);
    connect(loadBtn, &QPushButton::clicked, this, &R9D01MountCompassHost::onLoadJsonClicked);
    connect(exportBtn, &QPushButton::clicked, this, &R9D01MountCompassHost::onExportJsonClicked);
}

R9D01MountCompassHost::~R9D01MountCompassHost() {
    stopLiveMonitoring();
    if (inner_) {
        delete inner_;
        inner_ = nullptr;
    }
}

void R9D01MountCompassHost::setSuppressDialogs(bool suppress) {
    suppressDialogs_ = suppress;
}

void R9D01MountCompassHost::stopInnerStaleTimerIfIdle() {
    if (!inner_ || inner_->isMonitoring()) return;
    const QList<QTimer *> timers = inner_->findChildren<QTimer *>();
    for (int i = 0; i < timers.size(); ++i) {
        if (timers.at(i)->isActive()) timers.at(i)->stop();
    }
}

int R9D01MountCompassHost::pollOnce() {
    if (!inner_) return -ENODEV;
    if (!ctx_.transports.dmiBoardName.empty() &&
        !core::r8ForceSensorMenuVisible(core::R8ForceSensorEdition::LinuxElfR8,
                                        ctx_.transports.dmiBoardName)) {
        stopLiveMonitoring();
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("Mount Compass refused (-19 / -ENODEV): unsupported motherboard '%1' (requires Z990 APEX/EXTREME)")
                .arg(QString::fromStdString(ctx_.transports.dmiBoardName)),
            true);
        return -ENODEV;
    }
    if (!ctx_.transports.ec) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("No live EC transport bound for Mount Compass"), true);
        return -ENODEV;
    }
    const auto &offsets = core::r8NvlPressureEcOffsets();
    std::uint8_t rawBytes[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    for (std::size_t i = 0; i < 8u; ++i) {
        std::uint8_t raw = 0;
        const int rc = ctx_.transports.ec->readEcRamByte(core::R8NvlPressureEngine::kEcBank,
                                                         offsets[i], raw);
        if (rc != 0) {
            const bool invoked = QMetaObject::invokeMethod(
                inner_, "onReadFailed", Qt::DirectConnection, Q_ARG(int, rc));
            r9SetStatusBanner(statusBanner_,
                              invoked
                                  ? QStringLiteral("Mount Compass EC read failed (%1) at bank 2 offset %2")
                                        .arg(rc)
                                        .arg(formatHexU8(offsets[i]))
                                  : QStringLiteral("Mount Compass EC read failed (%1); internal slot dispatch failed")
                                        .arg(rc),
                              true);
            return rc;
        }
        rawBytes[i] = raw;
    }
    if (core::r8NvlPressureIsUnpopulatedSentinel(rawBytes)) {
        const bool invoked = QMetaObject::invokeMethod(
            inner_, "onReadFailed", Qt::DirectConnection, Q_ARG(int, -ENODEV));
        stopInnerStaleTimerIfIdle();
        r9SetStatusBanner(
            statusBanner_,
            invoked
                ? QStringLiteral("Mount Compass EC sensor unpopulated (-19 / -ENODEV: all 8 Bank-2 bytes read 0xFF)")
                : QStringLiteral("Mount Compass EC sensor unpopulated (-19 / -ENODEV); internal slot dispatch failed"),
            true);
        return -ENODEV;
    }
    for (int i = 0; i < 8; ++i) {
        inner_->pm0_monitor(i, static_cast<int>(rawBytes[i]));
    }
    stopInnerStaleTimerIfIdle();
    r9SetStatusBanner(statusBanner_,
                      QStringLiteral("Polled 8 Mount Compass zones (sweep #%1)")
                          .arg(static_cast<qulonglong>(inner_->frame().flushCount)),
                      false);
    return 0;
}

void R9D01MountCompassHost::startLiveMonitoring() {
    if (!inner_) return;
    if (!ctx_.transports.dmiBoardName.empty() &&
        !core::r8ForceSensorMenuVisible(core::R8ForceSensorEdition::LinuxElfR8,
                                        ctx_.transports.dmiBoardName)) {
        stopLiveMonitoring();
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("Cannot start Mount Compass live monitoring (-19 / -ENODEV): unsupported motherboard '%1' (requires Z990 APEX/EXTREME)")
                .arg(QString::fromStdString(ctx_.transports.dmiBoardName)),
            true);
        return;
    }
    if (!ctx_.transports.ec) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Cannot start live monitoring: no EC transport"), true);
        return;
    }
    inner_->startMonitoring();
    if (monitorBtn_) monitorBtn_->setText(QStringLiteral("Stop Live Polling"));
    r9SetStatusBanner(statusBanner_, QStringLiteral("Live Mount Compass polling active (100 ms)"), false);
}

void R9D01MountCompassHost::stopLiveMonitoring() {
    if (inner_) inner_->stopMonitoring();
    if (monitorBtn_) monitorBtn_->setText(QStringLiteral("Start Live Polling"));
}

bool R9D01MountCompassHost::isLiveMonitoring() const {
    return inner_ && inner_->isMonitoring();
}

QString R9D01MountCompassHost::specSummary() const {
    const auto &names = core::r8NvlPressureSensorNames();
    QStringList zoneList;
    for (std::size_t i = 0; i < names.size(); ++i) {
        zoneList.push_back(QString::fromLatin1(names[i]));
    }
    return QStringLiteral("Mount Compass (NVLPressureChart): 8 zones [%1], EC bank 2 offsets 0x0b..0x12, 100 ms poll, 1000 ms stale watchdog, Read-Only (no LED control).")
        .arg(zoneList.join(QStringLiteral(", ")));
}

void R9D01MountCompassHost::showSpec() {
    r9SetStatusBanner(statusBanner_, specSummary(), false);
}

QString R9D01MountCompassHost::exportJson() const {
    QJsonObject root;
    root.insert(QStringLiteral("feature_id"), QStringLiteral("r9.d01.mount_compass"));
    root.insert(QStringLiteral("object_name"), objectName());
    root.insert(QStringLiteral("safety"), QStringLiteral("read_only"));
    root.insert(QStringLiteral("ec_bank"), static_cast<int>(core::R8NvlPressureEngine::kEcBank));
    root.insert(QStringLiteral("monitoring"), isLiveMonitoring());

    const auto &names = core::r8NvlPressureSensorNames();
    const auto &offsets = core::r8NvlPressureEcOffsets();
    const auto &refs = core::r8NvlPressureRefLines();

    QJsonObject specObj;
    specObj.insert(QStringLiteral("zone_count"), 8);
    specObj.insert(QStringLiteral("poll_interval_ms"), 100);
    specObj.insert(QStringLiteral("supports_led_mode"), false);
    QJsonArray refArr;
    for (std::size_t i = 0; i < refs.size(); ++i) {
        QJsonObject rObj;
        rObj.insert(QStringLiteral("percent"), refs[i].percent);
        rObj.insert(QStringLiteral("label"), QString::fromLatin1(refs[i].label));
        refArr.append(rObj);
    }
    specObj.insert(QStringLiteral("ref_lines"), refArr);
    root.insert(QStringLiteral("spec"), specObj);

    QJsonArray zoneArr;
    if (inner_) {
        const auto &fr = inner_->frame();
        root.insert(QStringLiteral("stale"), fr.stale);
        root.insert(QStringLiteral("flush_count"), static_cast<qint64>(fr.flushCount));
        for (std::size_t i = 0; i < 8u; ++i) {
            QJsonObject z;
            z.insert(QStringLiteral("name"), QString::fromLatin1(names[i]));
            z.insert(QStringLiteral("ec_offset"), formatHexU8(offsets[i]));
            z.insert(QStringLiteral("percent"), fr.displayValues[i]);
            z.insert(QStringLiteral("valid"), fr.valid[i]);
            z.insert(QStringLiteral("color"), formatRgbHexQt(fr.colors[i].r, fr.colors[i].g, fr.colors[i].b));
            zoneArr.append(z);
        }
    }
    root.insert(QStringLiteral("zones"), zoneArr);
    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
}

bool R9D01MountCompassHost::exportJsonToFile(const QString &directPath) {
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this, QStringLiteral("Export Mount Compass JSON"),
        QStringLiteral("JSON (*.json);;All Files (*)"),
        exportJson(), directPath, suppressDialogs_, &err);
    r9SetStatusBanner(statusBanner_, ok ? QStringLiteral("Exported Mount Compass JSON") : err, !ok);
    return ok;
}

bool R9D01MountCompassHost::loadOfflineCaptureJsonText(const QString &jsonText) {
    QJsonObject root;
    QString err;
    if (!parseJsonObjectStrict(jsonText, root, err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    const QJsonObject inputs = root.contains(QStringLiteral("inputs")) &&
                                       root.value(QStringLiteral("inputs")).isObject()
                                   ? root.value(QStringLiteral("inputs")).toObject()
                                   : root;

    int vals[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    bool found = false;

    if (inputs.contains(QStringLiteral("ec_bank2_0x0b_0x12")) &&
        inputs.value(QStringLiteral("ec_bank2_0x0b_0x12")).isArray()) {
        const QJsonArray arr = inputs.value(QStringLiteral("ec_bank2_0x0b_0x12")).toArray();
        if (arr.size() != 8) {
            r9SetStatusBanner(statusBanner_, QStringLiteral("Expected 8 bytes in ec_bank2_0x0b_0x12"), true);
            return false;
        }
        for (int i = 0; i < 8; ++i) {
            std::uint64_t v = 0;
            if (!jsonToUInt64(arr.at(i), v, 255u)) {
                r9SetStatusBanner(statusBanner_, QStringLiteral("Invalid pressure byte at index %1").arg(i), true);
                return false;
            }
            vals[i] = static_cast<int>(v);
        }
        found = true;
    } else if (inputs.contains(QStringLiteral("zones")) &&
               inputs.value(QStringLiteral("zones")).isArray()) {
        const QJsonArray arr = inputs.value(QStringLiteral("zones")).toArray();
        if (arr.size() != 8) {
            r9SetStatusBanner(statusBanner_, QStringLiteral("Expected 8 entries in zones array"), true);
            return false;
        }
        for (int i = 0; i < 8; ++i) {
            const QJsonValue item = arr.at(i);
            const QJsonValue pctVal = item.isObject() ? item.toObject().value(QStringLiteral("percent")) : item;
            int v = 0;
            if (!jsonToInt(pctVal, v, 0, 255)) {
                r9SetStatusBanner(statusBanner_, QStringLiteral("Invalid zone percent at index %1").arg(i), true);
                return false;
            }
            vals[i] = v;
        }
        found = true;
    }

    if (!found) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Unrecognized Mount Compass capture JSON schema"), true);
        return false;
    }

    for (int i = 0; i < 8; ++i) {
        inner_->pm0_monitor(i, vals[i]);
    }
    stopInnerStaleTimerIfIdle();
    r9SetStatusBanner(statusBanner_, QStringLiteral("Loaded offline Mount Compass 8-zone capture (zero hardware I/O)"), false);
    return true;
}

bool R9D01MountCompassHost::loadOfflineCaptureJsonFile(const QString &directPath) {
    QString path, err;
    if (!resolveOpenPath(this, QStringLiteral("Load Mount Compass Capture JSON"),
                         QStringLiteral("JSON (*.json);;All Files (*)"),
                         directPath, suppressDialogs_, path, err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    QString text;
    if (!r9ReadBoundedUtf8File(path, text, 4u * 1024u * 1024u, &err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    return loadOfflineCaptureJsonText(text);
}

void R9D01MountCompassHost::closeEvent(QCloseEvent *event) {
    stopLiveMonitoring();
    QWidget::closeEvent(event);
}

void R9D01MountCompassHost::onPollClicked() { (void)pollOnce(); }
void R9D01MountCompassHost::onToggleMonitorClicked() {
    if (isLiveMonitoring()) {
        stopLiveMonitoring();
        r9SetStatusBanner(statusBanner_, QStringLiteral("Live Mount Compass polling stopped"), false);
    } else {
        startLiveMonitoring();
    }
}
void R9D01MountCompassHost::onSpecClicked() { showSpec(); }
void R9D01MountCompassHost::onLoadJsonClicked() { (void)loadOfflineCaptureJsonFile(); }
void R9D01MountCompassHost::onExportJsonClicked() { (void)exportJsonToFile(); }

// ============================================================================
// 5. R9D01ForceSensorHost (4-Zone Legacy Force Sensor + Gated LED Mode)
// ============================================================================

R9D01ForceSensorHost::R9D01ForceSensorHost(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      suppressDialogs_(ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")),
      confirmHook_(),
      lastLedMode_(0),
      lastZones_(),
      monitorBtn_(nullptr),
      statusBanner_(nullptr),
      inner_(nullptr) {
    setObjectName(QStringLiteral("r9D01ForceSensorPanel"));
    setWindowTitle(QStringLiteral("Force Sensor 4-Zone Legacy Compatibility"));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(6, 6, 6, 6);
    root->setSpacing(6);

    auto *toolbar = new QHBoxLayout();
    auto *pollBtn = makeToolBtn(QStringLiteral("r9D01ForceSensorPollBtn"),
                                QStringLiteral("Poll Once"), this);
    monitorBtn_ = makeToolBtn(QStringLiteral("r9D01ForceSensorMonitorBtn"),
                              QStringLiteral("Start Live Polling"), this);
    auto *ledGetBtn = makeToolBtn(QStringLiteral("r9D01ForceSensorLedGetBtn"),
                                  QStringLiteral("Read LED Mode"), this);
    auto *specBtn = makeToolBtn(QStringLiteral("r9D01ForceSensorSpecBtn"),
                                QStringLiteral("Spec"), this);
    auto *loadBtn = makeToolBtn(QStringLiteral("r9D01ForceSensorLoadJsonBtn"),
                                QStringLiteral("Load Capture JSON"), this);
    auto *exportBtn = makeToolBtn(QStringLiteral("r9D01ForceSensorExportJsonBtn"),
                                  QStringLiteral("Export JSON"), this);
    toolbar->addWidget(pollBtn);
    toolbar->addWidget(monitorBtn_);
    toolbar->addWidget(ledGetBtn);
    toolbar->addWidget(specBtn);
    toolbar->addWidget(loadBtn);
    toolbar->addWidget(exportBtn);
    toolbar->addStretch(1);
    root->addLayout(toolbar);

    statusBanner_ = r9MakeStatusBanner(
        this, QStringLiteral("r9D01ForceSensorStatusBanner"),
        ctx_.hasEc()
            ? QStringLiteral("Force Sensor (4-Zone EC page 3 + LED EC[1,0xA0]) idle. LED writes require confirmation.")
            : QStringLiteral("Force Sensor detached (no EC transport). Offline capture JSON load/export available."));
    r9SetStatusBanner(statusBanner_, statusBanner_->text(), false);
    root->addWidget(statusBanner_);

    // Constructor performs ZERO EC I/O and leaves pollTimer stopped!
    inner_ = new R8ForceSensorCompatWidget(ctx_.transports.ec.get(),
                                           core::R8ForceSensorEdition::LegacyLinuxElf, this);
    // Gate LED mode combo writes through explicit confirmation!
    if (QComboBox *combo = inner_->ledModeCombo()) {
        disconnect(combo, nullptr, inner_, nullptr);
        connect(combo, QOverload<int>::of(&QComboBox::activated),
                this, &R9D01ForceSensorHost::onGatedLedModeActivated);
    }
    root->addWidget(inner_, 1);

    connect(pollBtn, &QPushButton::clicked, this, &R9D01ForceSensorHost::onPollClicked);
    connect(monitorBtn_, &QPushButton::clicked, this, &R9D01ForceSensorHost::onToggleMonitorClicked);
    connect(ledGetBtn, &QPushButton::clicked, this, &R9D01ForceSensorHost::onLedGetClicked);
    connect(specBtn, &QPushButton::clicked, this, &R9D01ForceSensorHost::onSpecClicked);
    connect(loadBtn, &QPushButton::clicked, this, &R9D01ForceSensorHost::onLoadJsonClicked);
    connect(exportBtn, &QPushButton::clicked, this, &R9D01ForceSensorHost::onExportJsonClicked);
}

R9D01ForceSensorHost::~R9D01ForceSensorHost() {
    stopLivePolling();
    if (inner_) {
        delete inner_;
        inner_ = nullptr;
    }
}

void R9D01ForceSensorHost::setSuppressDialogs(bool suppress) {
    suppressDialogs_ = suppress;
}

void R9D01ForceSensorHost::setConfirmHook(R9ConfirmHook hook) {
    confirmHook_ = std::move(hook);
}

core::R8ForceSensorPollResult R9D01ForceSensorHost::pollOnce() {
    core::R8ForceSensorPollResult res;
    if (!inner_) {
        res.error = -ENODEV;
        return res;
    }
    if (!ctx_.transports.dmiBoardName.empty() &&
        !core::r8ForceSensorMenuVisible(core::R8ForceSensorEdition::LegacyLinuxElf,
                                        ctx_.transports.dmiBoardName)) {
        stopLivePolling();
        res.error = -ENODEV;
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("Force Sensor refused (-19 / -ENODEV): unsupported motherboard '%1' (requires EDITION 20)")
                .arg(QString::fromStdString(ctx_.transports.dmiBoardName)),
            true);
        return res;
    }
    res = inner_->pollNow();
    if (res.error == 0) {
        lastZones_ = res.zones;
        if (res.ledMode >= 0) lastLedMode_ = res.ledMode;
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Polled 4 Force Sensor corners (LED mode=%1)").arg(res.ledMode),
                          false);
    } else {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Force Sensor EC poll error (%1)").arg(res.error),
                          true);
    }
    return res;
}

int R9D01ForceSensorHost::readLedMode(int &modeOut) {
    modeOut = -1;
    if (!ctx_.transports.dmiBoardName.empty() &&
        !core::r8ForceSensorMenuVisible(core::R8ForceSensorEdition::LegacyLinuxElf,
                                        ctx_.transports.dmiBoardName)) {
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("Force Sensor LED read refused (-19 / -ENODEV): unsupported motherboard '%1' (requires EDITION 20)")
                .arg(QString::fromStdString(ctx_.transports.dmiBoardName)),
            true);
        return -ENODEV;
    }
    core::R8ForceSensorCompatController ctrl(ctx_.transports.ec.get(),
                                             core::R8ForceSensorEdition::LegacyLinuxElf);
    const int rc = ctrl.readLedMode(modeOut);
    if (rc == 0) {
        lastLedMode_ = modeOut;
        if (inner_ && inner_->ledModeCombo() &&
            modeOut >= 0 && modeOut < inner_->ledModeCombo()->count()) {
            inner_->ledModeCombo()->setCurrentIndex(modeOut);
        }
        const auto &names = core::r8ForceSensorLegacyLedModeNames();
        const QString modeName = (modeOut >= 0 && modeOut < 4)
                                     ? QString::fromLatin1(names[static_cast<std::size_t>(modeOut)])
                                     : QString::number(modeOut);
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Force Sensor LED mode (EC[1,0xA0]): %1 (%2)")
                              .arg(modeOut)
                              .arg(modeName),
                          false);
    } else {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Force Sensor LED read failed (%1)").arg(rc),
                          true);
    }
    return rc;
}

int R9D01ForceSensorHost::setLedMode(int mode) {
    if (mode < 0 || mode > 3) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Invalid LED mode (expected 0..3)"), true);
        return -EINVAL;
    }
    const auto &names = core::r8ForceSensorLegacyLedModeNames();
    const QString modeName = QString::fromLatin1(names[static_cast<std::size_t>(mode)]);
    if (!r9ConfirmHardwareWrite(
            this,
            QStringLiteral("Confirm Force Sensor LED Write"),
            QStringLiteral("Write LED mode %1 (%2) to EC bank 1 offset 0xA0?").arg(mode).arg(modeName),
            suppressDialogs_, true, confirmHook_)) {
        if (inner_ && inner_->ledModeCombo() &&
            lastLedMode_ >= 0 && lastLedMode_ < inner_->ledModeCombo()->count()) {
            inner_->ledModeCombo()->setCurrentIndex(lastLedMode_);
        }
        r9SetStatusBanner(statusBanner_, QStringLiteral("Force Sensor LED write cancelled"), false);
        return -ECANCELED;
    }
    if (!ctx_.transports.dmiBoardName.empty() &&
        !core::r8ForceSensorMenuVisible(core::R8ForceSensorEdition::LegacyLinuxElf,
                                        ctx_.transports.dmiBoardName)) {
        if (inner_ && inner_->ledModeCombo() &&
            lastLedMode_ >= 0 && lastLedMode_ < inner_->ledModeCombo()->count()) {
            inner_->ledModeCombo()->setCurrentIndex(lastLedMode_);
        }
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("Force Sensor LED write refused (-19 / -ENODEV): unsupported motherboard '%1' (requires EDITION 20)")
                .arg(QString::fromStdString(ctx_.transports.dmiBoardName)),
            true);
        return -ENODEV;
    }
    if (!inner_) return -ENODEV;
    const bool invoked = QMetaObject::invokeMethod(
        inner_, "onLedModeActivated", Qt::DirectConnection, Q_ARG(int, mode));
    if (!invoked) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Force Sensor LED write failed (internal slot dispatch error)"), true);
        return -ENOSYS;
    }
    const int rc = inner_->lastLedWriteError();
    if (rc == 0) {
        lastLedMode_ = mode;
        if (inner_->ledModeCombo() && mode < inner_->ledModeCombo()->count()) {
            inner_->ledModeCombo()->setCurrentIndex(mode);
        }
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Applied Force Sensor LED mode %1 (%2)").arg(mode).arg(modeName),
                          false);
    } else {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Force Sensor LED write failed (%1)").arg(rc),
                          true);
    }
    return rc;
}

void R9D01ForceSensorHost::startLivePolling() {
    if (!inner_) return;
    if (!ctx_.transports.dmiBoardName.empty() &&
        !core::r8ForceSensorMenuVisible(core::R8ForceSensorEdition::LegacyLinuxElf,
                                        ctx_.transports.dmiBoardName)) {
        stopLivePolling();
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("Cannot start Force Sensor live polling (-19 / -ENODEV): unsupported motherboard '%1' (requires EDITION 20)")
                .arg(QString::fromStdString(ctx_.transports.dmiBoardName)),
            true);
        return;
    }
    if (!ctx_.transports.ec) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Cannot start polling: no EC transport"), true);
        return;
    }
    inner_->startPolling();
    if (monitorBtn_) monitorBtn_->setText(QStringLiteral("Stop Live Polling"));
    r9SetStatusBanner(statusBanner_, QStringLiteral("Force Sensor live polling active"), false);
}

void R9D01ForceSensorHost::stopLivePolling() {
    if (inner_) inner_->stopPolling();
    if (monitorBtn_) monitorBtn_->setText(QStringLiteral("Start Live Polling"));
}

QString R9D01ForceSensorHost::specSummary() const {
    const core::R8ForceSensorDispatchSpec sp =
        core::r8ForceSensorDispatch(core::R8ForceSensorEdition::LegacyLinuxElf);
    QStringList names;
    for (std::size_t i = 0; i < sp.zoneNames.size(); ++i) {
        names.push_back(QString::fromStdString(sp.zoneNames[i]));
    }
    return QStringLiteral("%1 (%2): %3 zones [%4], EC bank 3 BE pairs (0x00/01, 0x02/03, 0x0C/0D, 0x26/27), LED EC[1,0xA0], %5 ms poll.")
        .arg(QString::fromLatin1(sp.windowTitle))
        .arg(QString::fromLatin1(sp.widgetClass))
        .arg(static_cast<qulonglong>(sp.zoneCount))
        .arg(names.join(QStringLiteral(", ")))
        .arg(sp.pollIntervalMs);
}

void R9D01ForceSensorHost::showSpec() {
    r9SetStatusBanner(statusBanner_, specSummary(), false);
}

QString R9D01ForceSensorHost::exportJson() const {
    const core::R8ForceSensorDispatchSpec sp =
        core::r8ForceSensorDispatch(core::R8ForceSensorEdition::LegacyLinuxElf);
    QJsonObject root;
    root.insert(QStringLiteral("feature_id"), QStringLiteral("r9.d01.force_sensor_4zone"));
    root.insert(QStringLiteral("object_name"), objectName());
    root.insert(QStringLiteral("led_mode"), lastLedMode_);
    const auto &ledNames = core::r8ForceSensorLegacyLedModeNames();
    root.insert(QStringLiteral("led_mode_name"),
                (lastLedMode_ >= 0 && lastLedMode_ < 4)
                    ? QString::fromLatin1(ledNames[static_cast<std::size_t>(lastLedMode_)])
                    : QStringLiteral("unknown"));

    QJsonObject specObj;
    specObj.insert(QStringLiteral("widget_class"), QString::fromLatin1(sp.widgetClass));
    specObj.insert(QStringLiteral("window_title"), QString::fromLatin1(sp.windowTitle));
    specObj.insert(QStringLiteral("zone_count"), static_cast<int>(sp.zoneCount));
    specObj.insert(QStringLiteral("supports_led_mode"), sp.supportsLedMode);
    specObj.insert(QStringLiteral("poll_interval_ms"), sp.pollIntervalMs);
    root.insert(QStringLiteral("spec"), specObj);

    QJsonArray zoneArr;
    for (std::size_t i = 0; i < lastZones_.size(); ++i) {
        QJsonObject z;
        z.insert(QStringLiteral("name"), QString::fromStdString(lastZones_[i].name));
        z.insert(QStringLiteral("percent"), lastZones_[i].percent);
        z.insert(QStringLiteral("millivolts"), lastZones_[i].millivolts);
        z.insert(QStringLiteral("gf_per_cm2"), static_cast<qint64>(lastZones_[i].gfPerCm2));
        z.insert(QStringLiteral("color"),
                 formatRgbHexQt(lastZones_[i].color.r, lastZones_[i].color.g, lastZones_[i].color.b));
        zoneArr.append(z);
    }
    root.insert(QStringLiteral("zones"), zoneArr);
    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
}

bool R9D01ForceSensorHost::exportJsonToFile(const QString &directPath) {
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this, QStringLiteral("Export Force Sensor JSON"),
        QStringLiteral("JSON (*.json);;All Files (*)"),
        exportJson(), directPath, suppressDialogs_, &err);
    r9SetStatusBanner(statusBanner_, ok ? QStringLiteral("Exported Force Sensor JSON") : err, !ok);
    return ok;
}

bool R9D01ForceSensorHost::loadOfflineCaptureJsonText(const QString &jsonText) {
    QJsonObject root;
    QString err;
    if (!parseJsonObjectStrict(jsonText, root, err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    const QJsonObject inputs = root.contains(QStringLiteral("inputs")) &&
                                       root.value(QStringLiteral("inputs")).isObject()
                                   ? root.value(QStringLiteral("inputs")).toObject()
                                   : root;

    const core::R8ForceSensorDispatchSpec sp =
        core::r8ForceSensorDispatch(core::R8ForceSensorEdition::LegacyLinuxElf);
    std::vector<core::R8ForceSensorZoneSample> samples;

    const QJsonValue rawArrVal = inputs.contains(QStringLiteral("ec_bank3_raw16"))
                                     ? inputs.value(QStringLiteral("ec_bank3_raw16"))
                                     : inputs.value(QStringLiteral("raw_adc16"));
    if (rawArrVal.isArray()) {
        const QJsonArray arr = rawArrVal.toArray();
        if (arr.size() != 4) {
            r9SetStatusBanner(statusBanner_, QStringLiteral("Expected 4 legacy ADC16 words"), true);
            return false;
        }
        samples.reserve(4u);
        for (int i = 0; i < 4; ++i) {
            std::uint64_t raw16 = 0;
            if (!jsonToUInt64(arr.at(i), raw16, 0xffffu)) {
                r9SetStatusBanner(statusBanner_, QStringLiteral("Invalid ADC16 word at index %1").arg(i), true);
                return false;
            }
            core::R8ForceSensorZoneSample zs;
            zs.name = sp.zoneNames[static_cast<std::size_t>(i)];
            core::r8ForceSensorLegacyConvert(static_cast<std::uint16_t>(raw16),
                                             zs.millivolts, zs.percent, zs.gfPerCm2);
            zs.color = core::r8ForceSensorWarmthColor(core::R8ForceSensorProtocol::Legacy4ZoneEcPage3,
                                                      zs.percent);
            samples.push_back(zs);
        }
    } else if (inputs.contains(QStringLiteral("zones")) &&
               inputs.value(QStringLiteral("zones")).isArray()) {
        const QJsonArray arr = inputs.value(QStringLiteral("zones")).toArray();
        if (arr.size() != 4) {
            r9SetStatusBanner(statusBanner_, QStringLiteral("Expected 4 zone objects"), true);
            return false;
        }
        samples.reserve(4u);
        for (int i = 0; i < 4; ++i) {
            if (!arr.at(i).isObject()) {
                r9SetStatusBanner(statusBanner_, QStringLiteral("Expected zone object at index %1").arg(i), true);
                return false;
            }
            const QJsonObject zo = arr.at(i).toObject();
            core::R8ForceSensorZoneSample zs;
            zs.name = zo.contains(QStringLiteral("name"))
                          ? zo.value(QStringLiteral("name")).toString().toStdString()
                          : sp.zoneNames[static_cast<std::size_t>(i)];
            int pct = 0;
            if (!jsonToInt(zo.value(QStringLiteral("percent")), pct, 0, 100)) {
                r9SetStatusBanner(statusBanner_, QStringLiteral("Invalid percent at zone %1").arg(i), true);
                return false;
            }
            zs.percent = pct;
            int mv = 2400;
            if (zo.contains(QStringLiteral("millivolts"))) {
                (void)jsonToInt(zo.value(QStringLiteral("millivolts")), mv, 0, 10000);
            }
            zs.millivolts = mv;
            int gf = 0;
            if (zo.contains(QStringLiteral("gf_per_cm2"))) {
                (void)jsonToInt(zo.value(QStringLiteral("gf_per_cm2")), gf, -1000000, 1000000);
            }
            zs.gfPerCm2 = static_cast<std::int64_t>(gf);
            zs.color = core::r8ForceSensorWarmthColor(core::R8ForceSensorProtocol::Legacy4ZoneEcPage3,
                                                      zs.percent);
            samples.push_back(zs);
        }
    } else {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Unrecognized Force Sensor capture JSON schema"), true);
        return false;
    }

    if (inputs.contains(QStringLiteral("led_mode"))) {
        int lm = 0;
        if (!jsonToInt(inputs.value(QStringLiteral("led_mode")), lm, 0, 3)) {
            r9SetStatusBanner(statusBanner_, QStringLiteral("Invalid led_mode in capture"), true);
            return false;
        }
        lastLedMode_ = lm;
        if (inner_ && inner_->ledModeCombo() && lm < inner_->ledModeCombo()->count()) {
            inner_->ledModeCombo()->setCurrentIndex(lm);
        }
    }

    lastZones_ = samples;
    if (inner_) {
        if (inner_->canvas()) inner_->canvas()->setSamples(samples);
        const auto &labels = inner_->zoneValueLabels();
        for (std::size_t i = 0; i < samples.size() && i < labels.size(); ++i) {
            labels[i]->setText(
                QStringLiteral("%1: %2% (%3 gf/cm2)")
                    .arg(QString::fromStdString(samples[i].name))
                    .arg(samples[i].percent)
                    .arg(static_cast<qlonglong>(samples[i].gfPerCm2)));
        }
    }
    r9SetStatusBanner(statusBanner_,
                      QStringLiteral("Loaded offline 4-zone Force Sensor capture (zero hardware I/O)"),
                      false);
    return true;
}

bool R9D01ForceSensorHost::loadOfflineCaptureJsonFile(const QString &directPath) {
    QString path, err;
    if (!resolveOpenPath(this, QStringLiteral("Load Force Sensor Capture JSON"),
                         QStringLiteral("JSON (*.json);;All Files (*)"),
                         directPath, suppressDialogs_, path, err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    QString text;
    if (!r9ReadBoundedUtf8File(path, text, 4u * 1024u * 1024u, &err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    return loadOfflineCaptureJsonText(text);
}

void R9D01ForceSensorHost::closeEvent(QCloseEvent *event) {
    stopLivePolling();
    QWidget::closeEvent(event);
}

void R9D01ForceSensorHost::onPollClicked() { (void)pollOnce(); }
void R9D01ForceSensorHost::onToggleMonitorClicked() {
    if (inner_ && inner_->pollTimer() && inner_->pollTimer()->isActive()) {
        stopLivePolling();
        r9SetStatusBanner(statusBanner_, QStringLiteral("Force Sensor live polling stopped"), false);
    } else {
        startLivePolling();
    }
}
void R9D01ForceSensorHost::onLedGetClicked() {
    int mode = -1;
    (void)readLedMode(mode);
}
void R9D01ForceSensorHost::onGatedLedModeActivated(int index) { (void)setLedMode(index); }
void R9D01ForceSensorHost::onSpecClicked() { showSpec(); }
void R9D01ForceSensorHost::onLoadJsonClicked() { (void)loadOfflineCaptureJsonFile(); }
void R9D01ForceSensorHost::onExportJsonClicked() { (void)exportJsonToFile(); }

// ============================================================================
// 6. R9D01DramRgbHost (ENE Aura DRAM RGB)
// ============================================================================

namespace {

bool isAmdHostPlatformD01(const core::R9LiveTransportBundle &bundle) {
    if (!bundle.lowLevel) return false;
    std::uint32_t idReg = 0u;
    if (bundle.lowLevel->pciRead(0u, 0u, 0u, 0x00u, 4, idReg) != 0) {
        return false;
    }
    const std::uint16_t vendor = static_cast<std::uint16_t>(idReg & 0xFFFFu);
    return (vendor == 0x1022u || vendor == 0x1002u);
}

#ifdef __linux__
bool hasLinuxPiix4I2cAdapterD01() {
    DIR *dir = ::opendir("/sys/bus/i2c/devices");
    if (!dir) return false;
    bool found = false;
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(dir)) != nullptr) {
        const std::string name(ent->d_name);
        if (name.size() <= 4u || name.compare(0u, 4u, "i2c-") != 0) continue;
        std::ifstream f(("/sys/bus/i2c/devices/" + name + "/name").c_str());
        std::string line;
        if (f && std::getline(f, line)) {
            for (std::size_t i = 0; i < line.size(); ++i) {
                line[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(line[i])));
            }
            if (line.find("piix4") != std::string::npos) {
                found = true;
                break;
            }
        }
    }
    ::closedir(dir);
    return found;
}
#endif

std::shared_ptr<core::R8SmbusI2cTransport> resolveDramRgbTransportLive(
    core::R9LiveTransportBundle &bundle,
    int busIndex,
    QString &resolvedBusNameOut) {
    resolvedBusNameOut = QStringLiteral("auto");
    if (busIndex == 0) { // Auto
        if (isAmdHostPlatformD01(bundle)) {
            if (bundle.i2cDev) {
#ifdef __linux__
                const bool i2cCandidate = hasLinuxPiix4I2cAdapterD01();
#else
                const bool i2cCandidate = true;
#endif
                if (i2cCandidate) {
                    core::R8BusStatus diag;
                    const core::R8BusProbeStatus st = bundle.i2cDev->probeAddress(0xA0u, &diag);
                    if (st == core::R8BusProbeStatus::Hit || st == core::R8BusProbeStatus::Miss) {
                        resolvedBusNameOut = QStringLiteral("i2c");
                        return bundle.i2cDev;
                    }
                }
            }
            if (!bundle.amdFchSmb) {
                (void)core::ensureAmdFchSmb(bundle);
            }
            resolvedBusNameOut = QStringLiteral("amd-fch-smb");
            return bundle.amdFchSmb; // NEVER fall back to Intel 0xefa0 on AMD!
        }
        if (bundle.mbSmb || bundle.lowLevel) {
            if (bundle.lowLevel && !bundle.mbSmbDiscovered &&
                (!bundle.mbSmb || bundle.mbSmbConcrete)) {
                (void)core::ensureMbSmb(bundle);
            }
            if (bundle.mbSmb) {
                resolvedBusNameOut = QStringLiteral("mbsmb");
                return bundle.mbSmb;
            }
        }
        if (bundle.amdFchSmb) {
            resolvedBusNameOut = QStringLiteral("amd-fch-smb");
            return bundle.amdFchSmb;
        }
        if (bundle.i2cDev) {
            resolvedBusNameOut = QStringLiteral("i2c");
            return bundle.i2cDev;
        }
        return std::shared_ptr<core::R8SmbusI2cTransport>();
    }
    if (busIndex == 1) { // AMD FCH-SMB
        resolvedBusNameOut = QStringLiteral("amd-fch-smb");
        if (!bundle.amdFchSmb) {
            (void)core::ensureAmdFchSmb(bundle);
        }
        return bundle.amdFchSmb;
    }
    if (busIndex == 2) {
        resolvedBusNameOut = QStringLiteral("mbsmb");
        if (bundle.lowLevel && !bundle.mbSmbDiscovered &&
            (!bundle.mbSmb || bundle.mbSmbConcrete)) {
            (void)core::ensureMbSmb(bundle);
        }
        return bundle.mbSmb;
    }
    if (busIndex == 3) {
        resolvedBusNameOut = QStringLiteral("ecsmb");
        return bundle.ecSmbus;
    }
    if (busIndex == 4) {
        resolvedBusNameOut = QStringLiteral("nvl-i2c");
        return bundle.nvlI2c;
    }
    if (busIndex == 5) {
        resolvedBusNameOut = QStringLiteral("i2c");
        return bundle.i2cDev;
    }
    return std::shared_ptr<core::R8SmbusI2cTransport>();
}

} // namespace

R9D01DramRgbHost::R9D01DramRgbHost(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      effectiveClock_(resolveClock(ctx)),
      busAdapter_(std::make_shared<detail::R9D01DramRgbBusAdapter>(
          ctx.transports.amdFchSmb
              ? ctx.transports.amdFchSmb
              : (ctx.transports.mbSmb ? ctx.transports.mbSmb : ctx.transports.i2cDev))),
      suppressDialogs_(ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")),
      confirmHook_(),
      lastProbe_(),
      lastApplyError_(0),
      busCombo_(nullptr),
      statusBanner_(nullptr),
      inner_(nullptr) {
    setObjectName(QStringLiteral("r9D01DramRgbPanel"));
    setWindowTitle(QStringLiteral("ENE Aura DRAM RGB Controller (dimm_rgb)"));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(6, 6, 6, 6);
    root->setSpacing(6);

    auto *toolbar = new QHBoxLayout();
    toolbar->addWidget(new QLabel(QStringLiteral("Bus:"), this));
    busCombo_ = new QComboBox(this);
    busCombo_->setObjectName(QStringLiteral("r9D01DramRgbBusCombo"));
    busCombo_->addItem(QStringLiteral("Auto"));
    busCombo_->addItem(QStringLiteral("AMD FCH-SMB"));
    busCombo_->addItem(QStringLiteral("mbsmb"));
    busCombo_->addItem(QStringLiteral("ecsmb"));
    busCombo_->addItem(QStringLiteral("nvl-i2c"));
    busCombo_->addItem(QStringLiteral("i2c"));
    auto *probeBtn = makeToolBtn(QStringLiteral("r9D01DramRgbProbeBtn"),
                                 QStringLiteral("Probe DIMMs"), this);
    auto *darkBtn = makeToolBtn(QStringLiteral("r9D01DramRgbDarkBtn"),
                                QStringLiteral("Dark (All Off)"), this);
    auto *stopBtn = makeToolBtn(QStringLiteral("r9D01DramRgbStopAnimBtn"),
                                QStringLiteral("Stop Animation"), this);
    auto *loadBtn = makeToolBtn(QStringLiteral("r9D01DramRgbLoadJsonBtn"),
                                QStringLiteral("Load Capture JSON"), this);
    auto *exportBtn = makeToolBtn(QStringLiteral("r9D01DramRgbExportJsonBtn"),
                                  QStringLiteral("Export JSON"), this);
    toolbar->addWidget(busCombo_);
    toolbar->addWidget(probeBtn);
    toolbar->addWidget(darkBtn);
    toolbar->addWidget(stopBtn);
    toolbar->addWidget(loadBtn);
    toolbar->addWidget(exportBtn);
    toolbar->addStretch(1);
    root->addLayout(toolbar);

    statusBanner_ = r9MakeStatusBanner(
        this, QStringLiteral("r9D01DramRgbStatusBanner"),
        hasSelectedBusTransport()
            ? QStringLiteral("DRAM RGB (SafeControllerAddress, bus '%1') bound (idle). Click Probe DIMMs first.")
                  .arg(selectedBusName())
            : QStringLiteral("DRAM RGB detached (no '%1' transport bound). Offline JSON load/export available.")
                  .arg(selectedBusName()));
    r9SetStatusBanner(statusBanner_, statusBanner_->text(), false);
    root->addWidget(statusBanner_);

    // ZERO hardware/timer I/O in ctor! Pass Send-Byte adapter owned by host;
    // ~R9D01DramRgbHost deletes inner_ BEFORE busAdapter_ is destroyed.
    inner_ = new R8DramRgbWidget(busAdapter_.get(), effectiveClock_.get(),
                                 core::R8DramRgbPreambleMode::SafeControllerAddress, this);
    inner_->setSuppressDialogs(suppressDialogs_);

    // Intercept inner Apply button so every SMBus write requires explicit confirmation!
    if (QPushButton *applyBtn = inner_->applyButton()) {
        disconnect(applyBtn, &QPushButton::clicked, inner_, nullptr);
        connect(applyBtn, &QPushButton::clicked, this, &R9D01DramRgbHost::onGatedApplyClicked);
    }

    root->addWidget(inner_, 1);

    connect(busCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &R9D01DramRgbHost::onBusIndexChanged);
    connect(probeBtn, &QPushButton::clicked, this, &R9D01DramRgbHost::onProbeClicked);
    connect(darkBtn, &QPushButton::clicked, this, &R9D01DramRgbHost::onDarkClicked);
    connect(stopBtn, &QPushButton::clicked, this, &R9D01DramRgbHost::onStopAnimClicked);
    connect(loadBtn, &QPushButton::clicked, this, &R9D01DramRgbHost::onLoadJsonClicked);
    connect(exportBtn, &QPushButton::clicked, this, &R9D01DramRgbHost::onExportJsonClicked);
}

R9D01DramRgbHost::~R9D01DramRgbHost() {
    stopAnimation();
    if (inner_) {
        delete inner_;
        inner_ = nullptr;
    }
}

std::shared_ptr<core::R8SmbusI2cTransport> R9D01DramRgbHost::transportForBusIndex(int index) const {
    // Purely passive lookup (ZERO hardware I/O in constructor or combo switch!).
    switch (index) {
    case 0:
        if (ctx_.transports.amdFchSmb) return ctx_.transports.amdFchSmb;
        if (ctx_.transports.mbSmb) return ctx_.transports.mbSmb;
        return ctx_.transports.i2cDev;
    case 1: return ctx_.transports.amdFchSmb;
    case 2: return ctx_.transports.mbSmb;
    case 3: return ctx_.transports.ecSmbus;
    case 4: return ctx_.transports.nvlI2c;
    case 5: return ctx_.transports.i2cDev;
    default: return std::shared_ptr<core::R8SmbusI2cTransport>();
    }
}

QString R9D01DramRgbHost::selectedBusName() const {
    if (!busCombo_) return QStringLiteral("auto");
    switch (busCombo_->currentIndex()) {
    case 0: return QStringLiteral("auto");
    case 1: return QStringLiteral("amd-fch-smb");
    case 2: return QStringLiteral("mbsmb");
    case 3: return QStringLiteral("ecsmb");
    case 4: return QStringLiteral("nvl-i2c");
    case 5: return QStringLiteral("i2c");
    default: return QStringLiteral("auto");
    }
}

bool R9D01DramRgbHost::selectBus(const QString &busName) {
    const QString low = busName.trimmed().toLower();
    int targetIdx = -1;
    if (low == QStringLiteral("auto")) {
        targetIdx = 0;
    } else if (low == QStringLiteral("amd") || low == QStringLiteral("amd-fch-smb") ||
               low == QStringLiteral("amd-fch") || low == QStringLiteral("fchsmb") ||
               low == QStringLiteral("fch-smb")) {
        targetIdx = 1;
    } else if (low == QStringLiteral("mbsmb") || low == QStringLiteral("mb-smb") ||
               low == QStringLiteral("pchsmb") || low == QStringLiteral("smbus") ||
               low == QStringLiteral("intel")) {
        targetIdx = 2;
    } else if (low == QStringLiteral("ecsmb") || low == QStringLiteral("ec-smbus") ||
               low == QStringLiteral("ec")) {
        targetIdx = 3;
    } else if (low == QStringLiteral("nvl-i2c") || low == QStringLiteral("nvli2c")) {
        targetIdx = 4;
    } else if (low == QStringLiteral("i2c") || low == QStringLiteral("i2c-dev")) {
        targetIdx = 5;
    } else {
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("Unknown DRAM RGB bus '%1' (expected auto|amd|amd-fch-smb|mbsmb|ecsmb|nvl-i2c|i2c)")
                .arg(busName),
            true);
        return false;
    }
    if (busCombo_) {
        busCombo_->blockSignals(true);
        busCombo_->setCurrentIndex(targetIdx);
        busCombo_->blockSignals(false);
    }
    onBusIndexChanged(targetIdx);
    return true;
}

bool R9D01DramRgbHost::hasSelectedBusTransport() const {
    const int idx = busCombo_ ? busCombo_->currentIndex() : 0;
    if (idx == 0) {
        return (busAdapter_ && busAdapter_->hasTarget()) ||
               ctx_.transports.hasLowLevel() ||
               static_cast<bool>(ctx_.transports.amdFchSmb) ||
               static_cast<bool>(ctx_.transports.mbSmb) ||
               static_cast<bool>(ctx_.transports.i2cDev);
    }
    if (idx == 1) {
        return static_cast<bool>(ctx_.transports.amdFchSmb) || ctx_.transports.hasLowLevel();
    }
    if (idx == 2) {
        return static_cast<bool>(ctx_.transports.mbSmb) || ctx_.transports.hasLowLevel();
    }
    return busAdapter_ && busAdapter_->hasTarget();
}

void R9D01DramRgbHost::onBusIndexChanged(int index) {
    stopAnimation();
    if (busAdapter_) {
        busAdapter_->setTarget(transportForBusIndex(index));
        busAdapter_->clearLastError();
    }
    lastApplyError_ = 0;
    const QString name = selectedBusName();
    if (hasSelectedBusTransport()) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Selected DRAM RGB bus '%1' (bound). Click Probe DIMMs.").arg(name),
                          false);
    } else {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Selected DRAM RGB bus '%1' (no transport bound).").arg(name),
                          true);
    }
}

void R9D01DramRgbHost::setSuppressDialogs(bool suppress) {
    suppressDialogs_ = suppress;
    if (inner_) inner_->setSuppressDialogs(r9DialogsSuppressed(suppress));
}

void R9D01DramRgbHost::setConfirmHook(R9ConfirmHook hook) {
    confirmHook_ = std::move(hook);
}

core::R8DramRgbProbeResult R9D01DramRgbHost::probe() {
    core::R8DramRgbProbeResult res;
    if (!inner_) {
        res.error = -ENODEV;
        return res;
    }
    const int idx = busCombo_ ? busCombo_->currentIndex() : 0;
    if (idx == 1) { // explicit amd-fch-smb (AMD-only)
        std::string cpuVendor;
        if (core::r9RequireAmdLiveHost(ctx_.transports, &cpuVendor) != 0) {
            res.error = -ENODEV;
            res.boundary = "amd_only";
            res.dialogMessage = "AMD-only DRAM RGB bus 'amd-fch-smb' refused on non-AMD host" +
                                (cpuVendor.empty() ? std::string() : (" (" + cpuVendor + ")"));
            lastProbe_ = res;
            const QString vendorText = cpuVendor.empty()
                ? QStringLiteral("non-AMD")
                : QString::fromStdString(cpuVendor);
            r9SetStatusBanner(
                statusBanner_,
                QStringLiteral("DRAM RGB probe refused (-19 / -ENODEV): AMD-only bus 'amd-fch-smb' on non-AMD host (%1)")
                    .arg(vendorText),
                true);
            return res;
        }
    }
    if (idx == 4) { // explicit nvl-i2c (Intel-only)
        std::string cpuVendor;
        if (core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor) != 0) {
            res.error = -ENODEV;
            res.boundary = "intel_only";
            res.dialogMessage = "Intel-only DRAM RGB bus 'nvl-i2c' refused on non-Intel host" +
                                (cpuVendor.empty() ? std::string() : (" (" + cpuVendor + ")"));
            lastProbe_ = res;
            const QString vendorText = cpuVendor.empty()
                ? QStringLiteral("non-Intel")
                : QString::fromStdString(cpuVendor);
            r9SetStatusBanner(
                statusBanner_,
                QStringLiteral("DRAM RGB probe refused (-19 / -ENODEV): Intel-only bus 'nvl-i2c' on non-Intel host (%1)")
                    .arg(vendorText),
                true);
            return res;
        }
    }
    QString activeBusName = selectedBusName();
    if (busAdapter_) {
        busAdapter_->setTarget(resolveDramRgbTransportLive(ctx_.transports, idx, activeBusName));
        busAdapter_->clearLastError();
    }
    if (!busAdapter_ || !busAdapter_->hasTarget()) {
        res.error = -ENODEV;
        res.boundary = "unsupported";
        lastProbe_ = res;
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("DRAM RGB probe failed (-19: no transport) on bus '%1'")
                              .arg(activeBusName),
                          true);
        return res;
    }
    res = inner_->probeAndPopulate();
    lastProbe_ = res;
    if (res.error == 0) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Probed %1 Aura DRAM RGB slot(s) on bus '%2'")
                              .arg(static_cast<qulonglong>(res.dimmSlots.size()))
                              .arg(activeBusName),
                          false);
    } else {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("DRAM RGB probe failed (%1: %2) on bus '%3'")
                              .arg(res.error)
                              .arg(QString::fromStdString(res.boundary))
                              .arg(activeBusName),
                          true);
    }
    return res;
}

bool R9D01DramRgbHost::runGatedInnerApply(const QString &actionDesc) {
    if (!inner_ || !busAdapter_) {
        lastApplyError_ = -ENODEV;
        return false;
    }
    const int idx = busCombo_ ? busCombo_->currentIndex() : 0;
    if (idx == 1) { // explicit amd-fch-smb (AMD-only)
        std::string cpuVendor;
        if (core::r9RequireAmdLiveHost(ctx_.transports, &cpuVendor) != 0) {
            lastApplyError_ = -ENODEV;
            const QString vendorText = cpuVendor.empty()
                ? QStringLiteral("non-AMD")
                : QString::fromStdString(cpuVendor);
            r9SetStatusBanner(
                statusBanner_,
                QStringLiteral("DRAM RGB %1 refused (-19 / -ENODEV): AMD-only bus 'amd-fch-smb' on non-AMD host (%2)")
                    .arg(actionDesc, vendorText),
                true);
            return false;
        }
    }
    if (idx == 4) { // explicit nvl-i2c (Intel-only)
        std::string cpuVendor;
        if (core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor) != 0) {
            lastApplyError_ = -ENODEV;
            const QString vendorText = cpuVendor.empty()
                ? QStringLiteral("non-Intel")
                : QString::fromStdString(cpuVendor);
            r9SetStatusBanner(
                statusBanner_,
                QStringLiteral("DRAM RGB %1 refused (-19 / -ENODEV): Intel-only bus 'nvl-i2c' on non-Intel host (%2)")
                    .arg(actionDesc, vendorText),
                true);
            return false;
        }
    }
    QString activeBusName = selectedBusName();
    if (idx == 0 || idx == 1 || idx == 2) {
        busAdapter_->setTarget(resolveDramRgbTransportLive(ctx_.transports, idx, activeBusName));
    }
    if (!busAdapter_->hasTarget()) {
        lastApplyError_ = -ENODEV;
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("DRAM RGB %1 failed: no live '%2' transport bound")
                              .arg(actionDesc, activeBusName),
                          true);
        return false;
    }
    busAdapter_->clearLastError();
    const bool invoked = QMetaObject::invokeMethod(inner_, "onApplyClicked", Qt::DirectConnection);
    if (!invoked) {
        lastApplyError_ = -ENOSYS;
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("DRAM RGB %1 failed on bus '%2': internal slot dispatch error")
                              .arg(actionDesc, activeBusName),
                          true);
        return false;
    }

    const int busErr = busAdapter_->lastError();
    QString innerErrText;
    const QList<QLabel *> childLabels = inner_->findChildren<QLabel *>();
    for (int i = 0; i < childLabels.size(); ++i) {
        const QString txt = childLabels.at(i)->text();
        if (txt.startsWith(QStringLiteral("Apply error"))) {
            innerErrText = txt;
            break;
        }
    }
    if (busErr != 0 || !innerErrText.isEmpty()) {
        lastApplyError_ = (busErr != 0) ? busErr : -EIO;
        const QString msg = !innerErrText.isEmpty()
                                ? QStringLiteral("DRAM RGB %1 failed on bus '%2': %3")
                                      .arg(actionDesc, activeBusName, innerErrText)
                                : QStringLiteral("DRAM RGB %1 failed (%2) on bus '%3'")
                                      .arg(actionDesc)
                                      .arg(lastApplyError_)
                                      .arg(activeBusName);
        r9SetStatusBanner(statusBanner_, msg, true);
        return false;
    }
    lastApplyError_ = 0;
    r9SetStatusBanner(statusBanner_,
                      QStringLiteral("Applied DRAM RGB %1 on bus '%2'").arg(actionDesc, activeBusName),
                      false);
    return true;
}

bool R9D01DramRgbHost::applyCurrentSelection() {
    if (!inner_) {
        lastApplyError_ = -ENODEV;
        return false;
    }
    if (!hasSelectedBusTransport()) {
        lastApplyError_ = -ENODEV;
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("DRAM RGB apply failed: no live '%1' transport bound").arg(selectedBusName()),
                          true);
        return false;
    }
    if (inner_->controller().dimmSlots().empty()) {
        lastApplyError_ = -ENODEV;
        r9SetStatusBanner(statusBanner_, QStringLiteral("No probed DRAM RGB slots (click Probe DIMMs first)"), true);
        return false;
    }
    const QString modeText = inner_->modeCombo() ? inner_->modeCombo()->currentText() : QStringLiteral("Mode");
    const QString targetLabel = inner_->targetCombo() ? inner_->targetCombo()->currentText() : QStringLiteral("All");
    if (!r9ConfirmHardwareWrite(
            this,
            QStringLiteral("Confirm DRAM RGB Write"),
            QStringLiteral("Write DRAM RGB mode '%1' to target '%2' on bus '%3'?")
                .arg(modeText, targetLabel, selectedBusName()),
            suppressDialogs_, true, confirmHook_)) {
        lastApplyError_ = -ECANCELED;
        r9SetStatusBanner(statusBanner_, QStringLiteral("DRAM RGB write cancelled"), false);
        return false;
    }
    return runGatedInnerApply(QStringLiteral("mode '%1' to '%2'").arg(modeText, targetLabel));
}

bool R9D01DramRgbHost::applyDarkAll() {
    if (!inner_) {
        lastApplyError_ = -ENODEV;
        return false;
    }
    if (!hasSelectedBusTransport()) {
        lastApplyError_ = -ENODEV;
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("DRAM RGB dark failed: no live '%1' transport bound").arg(selectedBusName()),
                          true);
        return false;
    }
    if (inner_->controller().dimmSlots().empty()) {
        lastApplyError_ = -ENODEV;
        r9SetStatusBanner(statusBanner_, QStringLiteral("No probed DRAM RGB slots (click Probe DIMMs first)"), true);
        return false;
    }
    if (!r9ConfirmHardwareWrite(
            this,
            QStringLiteral("Confirm DRAM RGB Dark"),
            QStringLiteral("Turn OFF (Dark) all probed DRAM RGB DIMMs on bus '%1'?").arg(selectedBusName()),
            suppressDialogs_, true, confirmHook_)) {
        lastApplyError_ = -ECANCELED;
        r9SetStatusBanner(statusBanner_, QStringLiteral("DRAM RGB dark cancelled"), false);
        return false;
    }
    inner_->stopAnimation();
    if (inner_->modeCombo()) inner_->modeCombo()->setCurrentIndex(0);
    if (inner_->targetCombo() && inner_->targetCombo()->count() > 0) {
        inner_->targetCombo()->setCurrentIndex(inner_->targetCombo()->count() - 1);
    }
    return runGatedInnerApply(QStringLiteral("Dark (all off)"));
}

void R9D01DramRgbHost::stopAnimation() {
    if (inner_) inner_->stopAnimation();
}

QString R9D01DramRgbHost::exportJson() const {
    QJsonObject root;
    root.insert(QStringLiteral("feature_id"), QStringLiteral("r9.d01.dram_rgb"));
    root.insert(QStringLiteral("object_name"), objectName());
    root.insert(QStringLiteral("bus"), selectedBusName());
    root.insert(QStringLiteral("bus_transport_bound"), hasSelectedBusTransport());
    root.insert(QStringLiteral("preamble_mode"), QStringLiteral("SafeControllerAddress"));

    QJsonArray slotsArr;
    if (inner_) {
        const auto &slotsVec = inner_->controller().dimmSlots();
        for (std::size_t i = 0; i < slotsVec.size(); ++i) {
            QJsonObject s;
            s.insert(QStringLiteral("slot_index"), static_cast<int>(slotsVec[i].slotIndex));
            s.insert(QStringLiteral("spd_addr"), formatHexU8(slotsVec[i].spdAddr));
            s.insert(QStringLiteral("rgb_addr"), formatHexU8(slotsVec[i].rgbAddr));
            s.insert(QStringLiteral("label"), QString::fromStdString(slotsVec[i].label));
            slotsArr.append(s);
        }
        root.insert(QStringLiteral("selected_target"),
                    inner_->targetCombo() ? inner_->targetCombo()->currentText() : QString());
        root.insert(QStringLiteral("mode"),
                    inner_->modeCombo() ? inner_->modeCombo()->currentIndex() : 0);
        root.insert(QStringLiteral("mode_name"),
                    inner_->modeCombo() ? inner_->modeCombo()->currentText() : QString());
        QJsonObject colorObj;
        colorObj.insert(QStringLiteral("r"), inner_->redSlider() ? inner_->redSlider()->value() : 0);
        colorObj.insert(QStringLiteral("g"), inner_->greenSlider() ? inner_->greenSlider()->value() : 0);
        colorObj.insert(QStringLiteral("b"), inner_->blueSlider() ? inner_->blueSlider()->value() : 0);
        root.insert(QStringLiteral("color"), colorObj);
        root.insert(QStringLiteral("animation_active"), inner_->controller().animationActive());
    }
    root.insert(QStringLiteral("probed_slots"), slotsArr);
    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
}

bool R9D01DramRgbHost::exportJsonToFile(const QString &directPath) {
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this, QStringLiteral("Export DRAM RGB JSON"),
        QStringLiteral("JSON (*.json);;All Files (*)"),
        exportJson(), directPath, suppressDialogs_, &err);
    r9SetStatusBanner(statusBanner_, ok ? QStringLiteral("Exported DRAM RGB JSON") : err, !ok);
    return ok;
}

bool R9D01DramRgbHost::loadOfflineCaptureJsonText(const QString &jsonText) {
    QJsonObject root;
    QString err;
    if (!parseJsonObjectStrict(jsonText, root, err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    const QJsonObject inputs = root.contains(QStringLiteral("inputs")) &&
                                       root.value(QStringLiteral("inputs")).isObject()
                                   ? root.value(QStringLiteral("inputs")).toObject()
                                   : root;

    bool matched = false;
    if (inner_ && inner_->targetCombo()) {
        if (inputs.contains(QStringLiteral("probed_slots")) &&
            inputs.value(QStringLiteral("probed_slots")).isArray()) {
            const QJsonArray arr = inputs.value(QStringLiteral("probed_slots")).toArray();
            inner_->targetCombo()->clear();
            for (int i = 0; i < arr.size(); ++i) {
                if (arr.at(i).isObject()) {
                    const QString lbl = arr.at(i).toObject().value(QStringLiteral("label")).toString();
                    if (!lbl.isEmpty()) inner_->targetCombo()->addItem(lbl);
                }
            }
            if (inner_->targetCombo()->count() > 0) {
                inner_->targetCombo()->addItem(QStringLiteral("Synch"));
            }
            matched = true;
        } else if (inputs.contains(QStringLiteral("aura_addrs")) &&
                   inputs.value(QStringLiteral("aura_addrs")).isArray()) {
            const QJsonArray arr = inputs.value(QStringLiteral("aura_addrs")).toArray();
            inner_->targetCombo()->clear();
            for (int i = 0; i < arr.size(); ++i) {
                std::uint64_t addr = 0;
                if (!jsonToUInt64(arr.at(i), addr, 0xffu)) {
                    r9SetStatusBanner(statusBanner_, QStringLiteral("Invalid aura_addrs byte"), true);
                    return false;
                }
                inner_->targetCombo()->addItem(
                    QStringLiteral("Dimm %1").arg(static_cast<unsigned>(addr), 0, 16));
            }
            if (inner_->targetCombo()->count() > 0) {
                inner_->targetCombo()->addItem(QStringLiteral("Synch"));
            }
            matched = true;
        }
    }

    if (inputs.contains(QStringLiteral("mode")) && inner_ && inner_->modeCombo()) {
        const QJsonValue mv = inputs.value(QStringLiteral("mode"));
        int modeIdx = -1;
        if (mv.isDouble()) {
            (void)jsonToInt(mv, modeIdx, 0, 3);
        } else if (mv.isString()) {
            const QString ms = mv.toString().trimmed().toLower();
            if (ms == QStringLiteral("dark") || ms == QStringLiteral("0")) modeIdx = 0;
            else if (ms == QStringLiteral("static") || ms == QStringLiteral("1")) modeIdx = 1;
            else if (ms == QStringLiteral("static_pulsate") || ms == QStringLiteral("static pulsate") || ms == QStringLiteral("2")) modeIdx = 2;
            else if (ms == QStringLiteral("running_random") || ms == QStringLiteral("running random") || ms == QStringLiteral("3")) modeIdx = 3;
        }
        if (modeIdx >= 0 && modeIdx < inner_->modeCombo()->count()) {
            inner_->modeCombo()->setCurrentIndex(modeIdx);
            matched = true;
        }
    }

    const QJsonObject colorSrc = inputs.contains(QStringLiteral("color")) &&
                                         inputs.value(QStringLiteral("color")).isObject()
                                     ? inputs.value(QStringLiteral("color")).toObject()
                                     : inputs;
    int r = 0, g = 0, b = 0;
    if (colorSrc.contains(QStringLiteral("r")) && jsonToInt(colorSrc.value(QStringLiteral("r")), r, 0, 255)) {
        if (inner_ && inner_->redSlider()) inner_->redSlider()->setValue(r);
        matched = true;
    }
    if (colorSrc.contains(QStringLiteral("g")) && jsonToInt(colorSrc.value(QStringLiteral("g")), g, 0, 255)) {
        if (inner_ && inner_->greenSlider()) inner_->greenSlider()->setValue(g);
        matched = true;
    }
    if (colorSrc.contains(QStringLiteral("b")) && jsonToInt(colorSrc.value(QStringLiteral("b")), b, 0, 255)) {
        if (inner_ && inner_->blueSlider()) inner_->blueSlider()->setValue(b);
        matched = true;
    }

    if (!matched) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Unrecognized DRAM RGB capture JSON schema"), true);
        return false;
    }
    r9SetStatusBanner(statusBanner_, QStringLiteral("Loaded offline DRAM RGB capture (zero SMBus I/O)"), false);
    return true;
}

bool R9D01DramRgbHost::loadOfflineCaptureJsonFile(const QString &directPath) {
    QString path, err;
    if (!resolveOpenPath(this, QStringLiteral("Load DRAM RGB Capture JSON"),
                         QStringLiteral("JSON (*.json);;All Files (*)"),
                         directPath, suppressDialogs_, path, err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    QString text;
    if (!r9ReadBoundedUtf8File(path, text, 4u * 1024u * 1024u, &err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    return loadOfflineCaptureJsonText(text);
}

void R9D01DramRgbHost::closeEvent(QCloseEvent *event) {
    stopAnimation();
    QWidget::closeEvent(event);
}

void R9D01DramRgbHost::onProbeClicked() { (void)probe(); }
void R9D01DramRgbHost::onGatedApplyClicked() { (void)applyCurrentSelection(); }
void R9D01DramRgbHost::onDarkClicked() { (void)applyDarkAll(); }
void R9D01DramRgbHost::onStopAnimClicked() {
    stopAnimation();
    r9SetStatusBanner(statusBanner_, QStringLiteral("DRAM RGB animation stopped"), false);
}
void R9D01DramRgbHost::onLoadJsonClicked() { (void)loadOfflineCaptureJsonFile(); }
void R9D01DramRgbHost::onExportJsonClicked() { (void)exportJsonToFile(); }

// ============================================================================
// 7. R9D01Am5TunersHost (AM5 / TRX50 Tuners)
// ============================================================================

R9D01Am5TunersHost::R9D01Am5TunersHost(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      effectiveClock_(resolveClock(ctx)),
      suppressDialogs_(ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")),
      confirmHook_(),
      statusBanner_(nullptr),
      inner_(nullptr) {
    setObjectName(QStringLiteral("r9D01Am5TunersPanel"));
    setWindowTitle(QStringLiteral("AM5 / TRX50 Tuners (am5_tuners)"));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(6, 6, 6, 6);
    root->setSpacing(6);

    auto *toolbar = new QHBoxLayout();
    auto *refreshBtn = makeToolBtn(QStringLiteral("r9D01Am5TunersRefreshBtn"),
                                   QStringLiteral("Refresh"), this);
    auto *metaBtn = makeToolBtn(QStringLiteral("r9D01Am5TunersMetaBtn"),
                                QStringLiteral("Metadata"), this);
    auto *loadBtn = makeToolBtn(QStringLiteral("r9D01Am5TunersLoadJsonBtn"),
                                QStringLiteral("Load Capture JSON"), this);
    auto *exportBtn = makeToolBtn(QStringLiteral("r9D01Am5TunersExportJsonBtn"),
                                  QStringLiteral("Export JSON"), this);
    toolbar->addWidget(refreshBtn);
    toolbar->addWidget(metaBtn);
    toolbar->addWidget(loadBtn);
    toolbar->addWidget(exportBtn);
    toolbar->addStretch(1);
    root->addLayout(toolbar);

    statusBanner_ = r9MakeStatusBanner(
        this, QStringLiteral("r9D01Am5TunersStatusBanner"),
        ctx_.hasEc()
            ? QStringLiteral("AM5 / TRX50 Tuners bound (idle). Click Refresh or load offline capture JSON.")
            : QStringLiteral("AM5 / TRX50 Tuners detached (no EC transport). Offline JSON load/export available."));
    r9SetStatusBanner(statusBanner_, statusBanner_->text(), false);
    root->addWidget(statusBanner_);

    // ZERO hardware I/O in ctor!
    inner_ = new R8Am5TunersWidget(ctx_.transports.ec.get(), effectiveClock_.get(), this);
    inner_->setSuppressDialogs(suppressDialogs_);

    if (QPushButton *applyBtn = inner_->applyButton()) {
        disconnect(applyBtn, &QPushButton::clicked, inner_, nullptr);
        connect(applyBtn, &QPushButton::clicked, this, &R9D01Am5TunersHost::onGatedApplyClicked);
    }

    root->addWidget(wrapInScrollArea(this, inner_), 1);

    connect(refreshBtn, &QPushButton::clicked, this, &R9D01Am5TunersHost::onRefreshClicked);
    connect(metaBtn, &QPushButton::clicked, this, &R9D01Am5TunersHost::onMetaClicked);
    connect(loadBtn, &QPushButton::clicked, this, &R9D01Am5TunersHost::onLoadJsonClicked);
    connect(exportBtn, &QPushButton::clicked, this, &R9D01Am5TunersHost::onExportJsonClicked);
}

R9D01Am5TunersHost::~R9D01Am5TunersHost() {
    if (inner_) {
        delete inner_;
        inner_ = nullptr;
    }
}

void R9D01Am5TunersHost::setSuppressDialogs(bool suppress) {
    suppressDialogs_ = suppress;
    if (inner_) inner_->setSuppressDialogs(r9DialogsSuppressed(suppress));
}

void R9D01Am5TunersHost::setConfirmHook(R9ConfirmHook hook) {
    confirmHook_ = std::move(hook);
}

core::R8Am5TunersOpResult R9D01Am5TunersHost::refresh() {
    core::R8Am5TunersOpResult res;
    if (!inner_) {
        res.error = -ENODEV;
        return res;
    }
    std::string cpuVendor;
    if (core::r9RequireAmdLiveHost(ctx_.transports, &cpuVendor) != 0) {
        const std::string vendorStr = cpuVendor.empty() ? std::string("non-AMD") : cpuVendor;
        res.error = -ENODEV;
        res.detail = "AMD-only live feature refused on non-AMD host (" + vendorStr + ")";
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("AM5 Tuners refresh refused (-19 / -ENODEV): AMD-only live feature on non-AMD host (%1)")
                .arg(QString::fromStdString(vendorStr)),
            true);
        return res;
    }
    res = inner_->refreshFromHardware();
    if (res.error == 0) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Refreshed 11 AM5 Tuner fields & 11 EC page-2 flags (EC[2,0x5C]=%1, EC[2,0x5D]=%2)")
                              .arg(formatHexU8(res.state.rawReg5c))
                              .arg(formatHexU8(res.state.rawReg5d)),
                          false);
    } else {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("AM5 Tuners refresh failed (%1): %2")
                              .arg(res.error)
                              .arg(QString::fromStdString(res.detail)),
                          true);
    }
    return res;
}

core::R8Am5TunersOpResult R9D01Am5TunersHost::applyToHardware() {
    core::R8Am5TunersOpResult res;
    if (!r9ConfirmHardwareWrite(
            this,
            QStringLiteral("Confirm AM5 Tuners Write"),
            QStringLiteral("Apply all 11 AM5 Tuner signed-magnitude values and EC page-2 flags to hardware?"),
            suppressDialogs_, true, confirmHook_)) {
        res.error = -ECANCELED;
        res.detail = "Cancelled by user";
        r9SetStatusBanner(statusBanner_, QStringLiteral("AM5 Tuners write cancelled"), false);
        return res;
    }
    std::string cpuVendor;
    if (core::r9RequireAmdLiveHost(ctx_.transports, &cpuVendor) != 0) {
        const std::string vendorStr = cpuVendor.empty() ? std::string("non-AMD") : cpuVendor;
        res.error = -ENODEV;
        res.detail = "AMD-only live feature refused on non-AMD host (" + vendorStr + ")";
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("AM5 Tuners apply refused (-19 / -ENODEV): AMD-only live feature on non-AMD host (%1)")
                .arg(QString::fromStdString(vendorStr)),
            true);
        return res;
    }
    if (!inner_) {
        res.error = -ENODEV;
        return res;
    }
    res = inner_->applyToHardware();
    if (res.error == 0) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Applied AM5 Tuners settings to hardware"), false);
    } else {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("AM5 Tuners apply failed (%1): %2")
                              .arg(res.error)
                              .arg(QString::fromStdString(res.detail)),
                          true);
    }
    return res;
}

QString R9D01Am5TunersHost::metadataSummary() const {
    const auto &fields = core::r8Am5TunerFieldsMeta();
    const auto &flags = core::r8Am5TunerFlagsMeta();
    int muxedCount = 0;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        if (fields[i].muxed) ++muxedCount;
    }
    int hiddenCount = 0;
    for (std::size_t i = 0; i < flags.size(); ++i) {
        if (flags[i].hiddenByDefault) ++hiddenCount;
    }
    return QStringLiteral("AM5 Tuners metadata: %1 signed-mag fields (%2 direct, %3 EC[0,0x28]-muxed, range -127..+127); %4 EC[2,0x5C/0x5D] flags (%5 hidden by default, Raise RComp inverted).")
        .arg(static_cast<int>(fields.size()))
        .arg(static_cast<int>(fields.size()) - muxedCount)
        .arg(muxedCount)
        .arg(static_cast<int>(flags.size()))
        .arg(hiddenCount);
}

void R9D01Am5TunersHost::showMetadata() {
    r9SetStatusBanner(statusBanner_, metadataSummary(), false);
}

QString R9D01Am5TunersHost::exportJson() const {
    QJsonObject root;
    root.insert(QStringLiteral("feature_id"), QStringLiteral("r9.d01.am5_tuners"));
    root.insert(QStringLiteral("object_name"), objectName());

    const auto &fMeta = core::r8Am5TunerFieldsMeta();
    QJsonArray fieldsArr;
    for (std::size_t i = 0; i < fMeta.size(); ++i) {
        QJsonObject f;
        f.insert(QStringLiteral("control"), QString::fromLatin1(fMeta[i].control));
        f.insert(QStringLiteral("label"), QString::fromLatin1(fMeta[i].label));
        f.insert(QStringLiteral("smb_addr"), formatHexU8(fMeta[i].smbAddr));
        f.insert(QStringLiteral("smb_reg"), formatHexU8(fMeta[i].smbReg));
        f.insert(QStringLiteral("muxed"), fMeta[i].muxed);
        const QLineEdit *ed = inner_ ? inner_->fieldLineEdit(i) : nullptr;
        f.insert(QStringLiteral("value"), ed ? ed->text().toInt() : 0);
        fieldsArr.append(f);
    }
    root.insert(QStringLiteral("fields"), fieldsArr);

    const auto &flMeta = core::r8Am5TunerFlagsMeta();
    QJsonArray flagsArr;
    for (std::size_t i = 0; i < flMeta.size(); ++i) {
        QJsonObject fl;
        fl.insert(QStringLiteral("control"), QString::fromLatin1(flMeta[i].control));
        fl.insert(QStringLiteral("label"), QString::fromLatin1(flMeta[i].label));
        fl.insert(QStringLiteral("hidden"), flMeta[i].hiddenByDefault);
        fl.insert(QStringLiteral("ec_page2_reg"), formatHexU8(flMeta[i].ecPage2Reg));
        fl.insert(QStringLiteral("bit_mask"), formatHexU8(flMeta[i].bitMask));
        fl.insert(QStringLiteral("inverted"), flMeta[i].inverted);
        const QCheckBox *cb = inner_ ? inner_->flagCheckBox(i) : nullptr;
        fl.insert(QStringLiteral("checked"), cb ? cb->isChecked() : false);
        flagsArr.append(fl);
    }
    root.insert(QStringLiteral("flags"), flagsArr);
    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
}

bool R9D01Am5TunersHost::exportJsonToFile(const QString &directPath) {
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this, QStringLiteral("Export AM5 Tuners JSON"),
        QStringLiteral("JSON (*.json);;All Files (*)"),
        exportJson(), directPath, suppressDialogs_, &err);
    r9SetStatusBanner(statusBanner_, ok ? QStringLiteral("Exported AM5 Tuners JSON") : err, !ok);
    return ok;
}

bool R9D01Am5TunersHost::loadOfflineCaptureJsonText(const QString &jsonText) {
    QJsonObject root;
    QString err;
    if (!parseJsonObjectStrict(jsonText, root, err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    const QJsonObject inputs = root.contains(QStringLiteral("inputs")) &&
                                       root.value(QStringLiteral("inputs")).isObject()
                                   ? root.value(QStringLiteral("inputs")).toObject()
                                   : root;

    int values[11] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    bool flags[11] = {false, false, false, false, false, false, false, false, false, false, false};
    bool hasValues = false;
    bool hasFlags = false;

    if (inputs.contains(QStringLiteral("raw_fields")) &&
        inputs.value(QStringLiteral("raw_fields")).isArray()) {
        const QJsonArray arr = inputs.value(QStringLiteral("raw_fields")).toArray();
        if (arr.size() != 11) {
            r9SetStatusBanner(statusBanner_, QStringLiteral("Expected 11 bytes in raw_fields"), true);
            return false;
        }
        for (int i = 0; i < 11; ++i) {
            std::uint64_t b = 0;
            if (!jsonToUInt64(arr.at(i), b, 255u)) {
                r9SetStatusBanner(statusBanner_, QStringLiteral("Invalid raw_fields byte at %1").arg(i), true);
                return false;
            }
            values[i] = core::r8Am5TunersDecodeSignedMag(static_cast<std::uint8_t>(b));
        }
        hasValues = true;
    } else if (inputs.contains(QStringLiteral("values")) &&
               inputs.value(QStringLiteral("values")).isArray()) {
        const QJsonArray arr = inputs.value(QStringLiteral("values")).toArray();
        if (arr.size() != 11) {
            r9SetStatusBanner(statusBanner_, QStringLiteral("Expected 11 integers in values"), true);
            return false;
        }
        for (int i = 0; i < 11; ++i) {
            if (!jsonToInt(arr.at(i), values[i], -127, 127)) {
                r9SetStatusBanner(statusBanner_, QStringLiteral("Invalid field value at %1").arg(i), true);
                return false;
            }
        }
        hasValues = true;
    } else if (inputs.contains(QStringLiteral("fields")) &&
               inputs.value(QStringLiteral("fields")).isArray()) {
        const QJsonArray arr = inputs.value(QStringLiteral("fields")).toArray();
        if (arr.size() != 11) {
            r9SetStatusBanner(statusBanner_, QStringLiteral("Expected 11 entries in fields"), true);
            return false;
        }
        for (int i = 0; i < 11; ++i) {
            if (!arr.at(i).isObject() ||
                !jsonToInt(arr.at(i).toObject().value(QStringLiteral("value")), values[i], -127, 127)) {
                r9SetStatusBanner(statusBanner_, QStringLiteral("Invalid fields[%1].value").arg(i), true);
                return false;
            }
        }
        hasValues = true;
    }

    if (inputs.contains(QStringLiteral("ec2_5c")) && inputs.contains(QStringLiteral("ec2_5d"))) {
        std::uint64_t b5c = 0, b5d = 0;
        if (!jsonToUInt64(inputs.value(QStringLiteral("ec2_5c")), b5c, 255u) ||
            !jsonToUInt64(inputs.value(QStringLiteral("ec2_5d")), b5d, 255u)) {
            r9SetStatusBanner(statusBanner_, QStringLiteral("Invalid ec2_5c / ec2_5d bytes"), true);
            return false;
        }
        const auto &flMeta = core::r8Am5TunerFlagsMeta();
        for (std::size_t i = 0; i < flMeta.size(); ++i) {
            const std::uint8_t regVal = (flMeta[i].ecPage2Reg == 0x5cu)
                                            ? static_cast<std::uint8_t>(b5c)
                                            : static_cast<std::uint8_t>(b5d);
            const bool bitSet = (regVal & flMeta[i].bitMask) != 0u;
            flags[i] = flMeta[i].inverted ? !bitSet : bitSet;
        }
        hasFlags = true;
    } else if (inputs.contains(QStringLiteral("flags")) &&
               inputs.value(QStringLiteral("flags")).isArray()) {
        const QJsonArray arr = inputs.value(QStringLiteral("flags")).toArray();
        if (arr.size() != 11) {
            r9SetStatusBanner(statusBanner_, QStringLiteral("Expected 11 entries in flags"), true);
            return false;
        }
        for (int i = 0; i < 11; ++i) {
            const QJsonValue item = arr.at(i);
            const QJsonValue bv = item.isObject() ? item.toObject().value(QStringLiteral("checked")) : item;
            if (!jsonToBool(bv, flags[i])) {
                r9SetStatusBanner(statusBanner_, QStringLiteral("Invalid flag entry at %1").arg(i), true);
                return false;
            }
        }
        hasFlags = true;
    }

    if (!hasValues && !hasFlags) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Unrecognized AM5 Tuners capture JSON schema"), true);
        return false;
    }

    if (inner_) {
        if (hasValues) {
            for (std::size_t i = 0; i < 11u; ++i) {
                if (QLineEdit *ed = inner_->fieldLineEdit(i)) {
                    ed->setText(QString::number(values[i]));
                }
            }
        }
        if (hasFlags) {
            for (std::size_t i = 0; i < 11u; ++i) {
                if (QCheckBox *cb = inner_->flagCheckBox(i)) {
                    cb->setChecked(flags[i]);
                }
            }
        }
    }
    r9SetStatusBanner(statusBanner_, QStringLiteral("Loaded offline AM5 Tuners capture (zero hardware I/O)"), false);
    return true;
}

bool R9D01Am5TunersHost::loadOfflineCaptureJsonFile(const QString &directPath) {
    QString path, err;
    if (!resolveOpenPath(this, QStringLiteral("Load AM5 Tuners Capture JSON"),
                         QStringLiteral("JSON (*.json);;All Files (*)"),
                         directPath, suppressDialogs_, path, err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    QString text;
    if (!r9ReadBoundedUtf8File(path, text, 4u * 1024u * 1024u, &err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    return loadOfflineCaptureJsonText(text);
}

void R9D01Am5TunersHost::onRefreshClicked() { (void)refresh(); }
void R9D01Am5TunersHost::onGatedApplyClicked() { (void)applyToHardware(); }
void R9D01Am5TunersHost::onMetaClicked() { showMetadata(); }
void R9D01Am5TunersHost::onLoadJsonClicked() { (void)loadOfflineCaptureJsonFile(); }
void R9D01Am5TunersHost::onExportJsonClicked() { (void)exportJsonToFile(); }

// ============================================================================
// 8. R9D01Tr5Vrm0Host (TR5 VCore0 VRM @ 0x84)
// ============================================================================

R9D01Tr5Vrm0Host::R9D01Tr5Vrm0Host(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      effectiveClock_(resolveClock(ctx)),
      suppressDialogs_(ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")),
      confirmHook_(),
      statusBanner_(nullptr),
      inner_(nullptr) {
    setObjectName(QStringLiteral("r9D01Tr5Vrm0Panel"));
    setWindowTitle(QStringLiteral("TR5 VCore0 VRM Module (am5_vrm_module @ 0x84)"));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(6, 6, 6, 6);
    root->setSpacing(6);

    auto *toolbar = new QHBoxLayout();
    auto *initBtn = makeToolBtn(QStringLiteral("r9D01Tr5Vrm0InitBtn"),
                                QStringLiteral("Init & Calibrate"), this);
    auto *refreshBtn = makeToolBtn(QStringLiteral("r9D01Tr5Vrm0RefreshBtn"),
                                   QStringLiteral("Refresh"), this);
    auto *loadBtn = makeToolBtn(QStringLiteral("r9D01Tr5Vrm0LoadJsonBtn"),
                                QStringLiteral("Load Capture JSON"), this);
    auto *exportBtn = makeToolBtn(QStringLiteral("r9D01Tr5Vrm0ExportJsonBtn"),
                                  QStringLiteral("Export JSON"), this);
    toolbar->addWidget(initBtn);
    toolbar->addWidget(refreshBtn);
    toolbar->addWidget(loadBtn);
    toolbar->addWidget(exportBtn);
    toolbar->addStretch(1);
    root->addLayout(toolbar);

    statusBanner_ = r9MakeStatusBanner(
        this, QStringLiteral("r9D01Tr5Vrm0StatusBanner"),
        ctx_.hasEc()
            ? QStringLiteral("TR5 VCore0 VRM @ 0x84 bound (idle). Click Init & Calibrate or Refresh.")
            : QStringLiteral("TR5 VCore0 VRM @ 0x84 detached (no EC transport). Offline JSON available."));
    r9SetStatusBanner(statusBanner_, statusBanner_->text(), false);
    root->addWidget(statusBanner_);

    // ZERO hardware I/O in ctor!
    inner_ = new R8Am5VrmModuleWidget(ctx_.transports.ec.get(), effectiveClock_.get(),
                                      core::r8Am5VrmVCore0Config(), this);
    inner_->setSuppressDialogs(suppressDialogs_);

    if (QPushButton *vcBtn = inner_->vcoreApplyButton()) {
        disconnect(vcBtn, &QPushButton::clicked, inner_, nullptr);
        connect(vcBtn, &QPushButton::clicked, this, &R9D01Tr5Vrm0Host::onGatedApplyVCoreClicked);
    }
    if (QPushButton *vsBtn = inner_->vsocApplyButton()) {
        disconnect(vsBtn, &QPushButton::clicked, inner_, nullptr);
        connect(vsBtn, &QPushButton::clicked, this, &R9D01Tr5Vrm0Host::onGatedApplyVSocClicked);
    }

    root->addWidget(wrapInScrollArea(this, inner_), 1);

    connect(initBtn, &QPushButton::clicked, this, &R9D01Tr5Vrm0Host::onInitClicked);
    connect(refreshBtn, &QPushButton::clicked, this, &R9D01Tr5Vrm0Host::onRefreshClicked);
    connect(loadBtn, &QPushButton::clicked, this, &R9D01Tr5Vrm0Host::onLoadJsonClicked);
    connect(exportBtn, &QPushButton::clicked, this, &R9D01Tr5Vrm0Host::onExportJsonClicked);
}

R9D01Tr5Vrm0Host::~R9D01Tr5Vrm0Host() {
    if (inner_) {
        delete inner_;
        inner_ = nullptr;
    }
}

void R9D01Tr5Vrm0Host::setSuppressDialogs(bool suppress) {
    suppressDialogs_ = suppress;
    if (inner_) inner_->setSuppressDialogs(r9DialogsSuppressed(suppress));
}

void R9D01Tr5Vrm0Host::setConfirmHook(R9ConfirmHook hook) {
    confirmHook_ = std::move(hook);
}

core::R8Am5VrmOpResult R9D01Tr5Vrm0Host::initializeVrm() {
    core::R8Am5VrmOpResult res;
    if (!inner_) {
        res.error = -ENODEV;
        return res;
    }
    std::string cpuVendor;
    if (core::r9RequireAmdLiveHost(ctx_.transports, &cpuVendor) != 0) {
        const std::string vendorStr = cpuVendor.empty() ? std::string("non-AMD") : cpuVendor;
        res.error = -ENODEV;
        res.detail = "AMD-only live feature refused on non-AMD host (" + vendorStr + ")";
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("TR5 VCore0 init refused (-19 / -ENODEV): AMD-only live feature on non-AMD host (%1)")
                .arg(QString::fromStdString(vendorStr)),
            true);
        return res;
    }
    res = inner_->initializeAndRefresh();
    if (res.error == 0 && res.resumeError == 0) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Initialized TR5 VCore0 @ 0x84 (exp=%1, VCore VMax=%2 mV)")
                              .arg(res.state.voutExponent)
                              .arg(res.state.vcore.vMaxMv),
                          false);
    } else {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("TR5 VCore0 init failed (%1): %2")
                              .arg(res.error != 0 ? res.error : res.resumeError)
                              .arg(QString::fromStdString(res.detail)),
                          true);
    }
    return res;
}

core::R8Am5VrmOpResult R9D01Tr5Vrm0Host::refresh() {
    core::R8Am5VrmOpResult res;
    if (!inner_) {
        res.error = -ENODEV;
        return res;
    }
    std::string cpuVendor;
    if (core::r9RequireAmdLiveHost(ctx_.transports, &cpuVendor) != 0) {
        const std::string vendorStr = cpuVendor.empty() ? std::string("non-AMD") : cpuVendor;
        res.error = -ENODEV;
        res.detail = "AMD-only live feature refused on non-AMD host (" + vendorStr + ")";
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("TR5 VCore0 refresh refused (-19 / -ENODEV): AMD-only live feature on non-AMD host (%1)")
                .arg(QString::fromStdString(vendorStr)),
            true);
        return res;
    }
    res = inner_->refreshFromHardware();
    if (res.error == 0 && res.resumeError == 0) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Refreshed TR5 VCore0 @ 0x84 (VCore=%1 kHz, VSOC=%2 kHz)")
                              .arg(res.state.vcore.frequencyKhz)
                              .arg(res.state.vsoc.frequencyKhz),
                          false);
    } else {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("TR5 VCore0 refresh failed (%1): %2")
                              .arg(res.error != 0 ? res.error : res.resumeError)
                              .arg(QString::fromStdString(res.detail)),
                          true);
    }
    return res;
}

core::R8Am5VrmOpResult R9D01Tr5Vrm0Host::applyRail(int railIndex) {
    core::R8Am5VrmOpResult res;
    if (railIndex != 0 && railIndex != 1) {
        res.error = -EINVAL;
        res.detail = "Invalid railIndex (expected 0=VCore or 1=VSOC)";
        r9SetStatusBanner(statusBanner_, QString::fromStdString(res.detail), true);
        return res;
    }
    const QString railName = (railIndex == 0) ? QStringLiteral("VCore (page 0)") : QStringLiteral("VSOC (page 1)");
    if (!r9ConfirmHardwareWrite(
            this,
            QStringLiteral("Confirm TR5 VCore0 VRM Write"),
            QStringLiteral("Apply %1 settings to TR5 VCore0 VRM @ 0x84?").arg(railName),
            suppressDialogs_, true, confirmHook_)) {
        res.error = -ECANCELED;
        res.detail = "Cancelled by user";
        r9SetStatusBanner(statusBanner_, QStringLiteral("TR5 VCore0 %1 write cancelled").arg(railName), false);
        return res;
    }
    std::string cpuVendor;
    if (core::r9RequireAmdLiveHost(ctx_.transports, &cpuVendor) != 0) {
        const std::string vendorStr = cpuVendor.empty() ? std::string("non-AMD") : cpuVendor;
        res.error = -ENODEV;
        res.detail = "AMD-only live feature refused on non-AMD host (" + vendorStr + ")";
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("TR5 VCore0 %1 apply refused (-19 / -ENODEV): AMD-only live feature on non-AMD host (%2)")
                .arg(railName, QString::fromStdString(vendorStr)),
            true);
        return res;
    }
    if (!inner_) {
        res.error = -ENODEV;
        return res;
    }
    res = inner_->applyRailFromUi(railIndex);
    if (res.error == 0 && res.resumeError == 0) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Applied TR5 VCore0 %1").arg(railName), false);
    } else {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("TR5 VCore0 %1 apply failed (%2): %3")
                              .arg(railName)
                              .arg(res.error != 0 ? res.error : res.resumeError)
                              .arg(QString::fromStdString(res.detail)),
                          true);
    }
    return res;
}

QString R9D01Tr5Vrm0Host::exportJson() const {
    return exportTr5VrmJson(inner_, QStringLiteral("r9.d01.tr5_vrm0"), objectName());
}

bool R9D01Tr5Vrm0Host::exportJsonToFile(const QString &directPath) {
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this, QStringLiteral("Export TR5 VCore0 VRM JSON"),
        QStringLiteral("JSON (*.json);;All Files (*)"),
        exportJson(), directPath, suppressDialogs_, &err);
    r9SetStatusBanner(statusBanner_, ok ? QStringLiteral("Exported TR5 VCore0 VRM JSON") : err, !ok);
    return ok;
}

bool R9D01Tr5Vrm0Host::loadOfflineCaptureJsonText(const QString &jsonText) {
    QString status;
    const bool ok = loadTr5VrmOfflineJson(inner_, jsonText, status);
    r9SetStatusBanner(statusBanner_, status, !ok);
    return ok;
}

bool R9D01Tr5Vrm0Host::loadOfflineCaptureJsonFile(const QString &directPath) {
    QString path, err;
    if (!resolveOpenPath(this, QStringLiteral("Load TR5 VCore0 VRM Capture JSON"),
                         QStringLiteral("JSON (*.json);;All Files (*)"),
                         directPath, suppressDialogs_, path, err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    QString text;
    if (!r9ReadBoundedUtf8File(path, text, 4u * 1024u * 1024u, &err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    return loadOfflineCaptureJsonText(text);
}

void R9D01Tr5Vrm0Host::onInitClicked() { (void)initializeVrm(); }
void R9D01Tr5Vrm0Host::onRefreshClicked() { (void)refresh(); }
void R9D01Tr5Vrm0Host::onGatedApplyVCoreClicked() { (void)applyRail(0); }
void R9D01Tr5Vrm0Host::onGatedApplyVSocClicked() { (void)applyRail(1); }
void R9D01Tr5Vrm0Host::onLoadJsonClicked() { (void)loadOfflineCaptureJsonFile(); }
void R9D01Tr5Vrm0Host::onExportJsonClicked() { (void)exportJsonToFile(); }

// ============================================================================
// 9. R9D01Tr5Vrm1Host (TR5 VCore1 VRM @ 0x90)
// ============================================================================

R9D01Tr5Vrm1Host::R9D01Tr5Vrm1Host(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      effectiveClock_(resolveClock(ctx)),
      suppressDialogs_(ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")),
      confirmHook_(),
      statusBanner_(nullptr),
      inner_(nullptr) {
    setObjectName(QStringLiteral("r9D01Tr5Vrm1Panel"));
    setWindowTitle(QStringLiteral("TR5 VCore1 VRM Module (am5_vrm_module @ 0x90)"));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(6, 6, 6, 6);
    root->setSpacing(6);

    auto *toolbar = new QHBoxLayout();
    auto *initBtn = makeToolBtn(QStringLiteral("r9D01Tr5Vrm1InitBtn"),
                                QStringLiteral("Init & Calibrate"), this);
    auto *refreshBtn = makeToolBtn(QStringLiteral("r9D01Tr5Vrm1RefreshBtn"),
                                   QStringLiteral("Refresh"), this);
    auto *loadBtn = makeToolBtn(QStringLiteral("r9D01Tr5Vrm1LoadJsonBtn"),
                                QStringLiteral("Load Capture JSON"), this);
    auto *exportBtn = makeToolBtn(QStringLiteral("r9D01Tr5Vrm1ExportJsonBtn"),
                                  QStringLiteral("Export JSON"), this);
    toolbar->addWidget(initBtn);
    toolbar->addWidget(refreshBtn);
    toolbar->addWidget(loadBtn);
    toolbar->addWidget(exportBtn);
    toolbar->addStretch(1);
    root->addLayout(toolbar);

    statusBanner_ = r9MakeStatusBanner(
        this, QStringLiteral("r9D01Tr5Vrm1StatusBanner"),
        ctx_.hasEc()
            ? QStringLiteral("TR5 VCore1 VRM @ 0x90 bound (idle). Click Init & Calibrate or Refresh.")
            : QStringLiteral("TR5 VCore1 VRM @ 0x90 detached (no EC transport). Offline JSON available."));
    r9SetStatusBanner(statusBanner_, statusBanner_->text(), false);
    root->addWidget(statusBanner_);

    // ZERO hardware I/O in ctor!
    inner_ = new R8Am5VrmModuleWidget(ctx_.transports.ec.get(), effectiveClock_.get(),
                                      core::r8Am5VrmVCore1Config(), this);
    inner_->setSuppressDialogs(suppressDialogs_);

    if (QPushButton *vcBtn = inner_->vcoreApplyButton()) {
        disconnect(vcBtn, &QPushButton::clicked, inner_, nullptr);
        connect(vcBtn, &QPushButton::clicked, this, &R9D01Tr5Vrm1Host::onGatedApplyVCoreClicked);
    }
    if (QPushButton *vsBtn = inner_->vsocApplyButton()) {
        disconnect(vsBtn, &QPushButton::clicked, inner_, nullptr);
        connect(vsBtn, &QPushButton::clicked, this, &R9D01Tr5Vrm1Host::onGatedApplyVSocClicked);
    }

    root->addWidget(wrapInScrollArea(this, inner_), 1);

    connect(initBtn, &QPushButton::clicked, this, &R9D01Tr5Vrm1Host::onInitClicked);
    connect(refreshBtn, &QPushButton::clicked, this, &R9D01Tr5Vrm1Host::onRefreshClicked);
    connect(loadBtn, &QPushButton::clicked, this, &R9D01Tr5Vrm1Host::onLoadJsonClicked);
    connect(exportBtn, &QPushButton::clicked, this, &R9D01Tr5Vrm1Host::onExportJsonClicked);
}

R9D01Tr5Vrm1Host::~R9D01Tr5Vrm1Host() {
    if (inner_) {
        delete inner_;
        inner_ = nullptr;
    }
}

void R9D01Tr5Vrm1Host::setSuppressDialogs(bool suppress) {
    suppressDialogs_ = suppress;
    if (inner_) inner_->setSuppressDialogs(r9DialogsSuppressed(suppress));
}

void R9D01Tr5Vrm1Host::setConfirmHook(R9ConfirmHook hook) {
    confirmHook_ = std::move(hook);
}

core::R8Am5VrmOpResult R9D01Tr5Vrm1Host::initializeVrm() {
    core::R8Am5VrmOpResult res;
    if (!inner_) {
        res.error = -ENODEV;
        return res;
    }
    std::string cpuVendor;
    if (core::r9RequireAmdLiveHost(ctx_.transports, &cpuVendor) != 0) {
        const std::string vendorStr = cpuVendor.empty() ? std::string("non-AMD") : cpuVendor;
        res.error = -ENODEV;
        res.detail = "AMD-only live feature refused on non-AMD host (" + vendorStr + ")";
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("TR5 VCore1 init refused (-19 / -ENODEV): AMD-only live feature on non-AMD host (%1)")
                .arg(QString::fromStdString(vendorStr)),
            true);
        return res;
    }
    res = inner_->initializeAndRefresh();
    if (res.error == 0 && res.resumeError == 0) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Initialized TR5 VCore1 @ 0x90 (exp=%1, VCore VMax=%2 mV)")
                              .arg(res.state.voutExponent)
                              .arg(res.state.vcore.vMaxMv),
                          false);
    } else {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("TR5 VCore1 init failed (%1): %2")
                              .arg(res.error != 0 ? res.error : res.resumeError)
                              .arg(QString::fromStdString(res.detail)),
                          true);
    }
    return res;
}

core::R8Am5VrmOpResult R9D01Tr5Vrm1Host::refresh() {
    core::R8Am5VrmOpResult res;
    if (!inner_) {
        res.error = -ENODEV;
        return res;
    }
    std::string cpuVendor;
    if (core::r9RequireAmdLiveHost(ctx_.transports, &cpuVendor) != 0) {
        const std::string vendorStr = cpuVendor.empty() ? std::string("non-AMD") : cpuVendor;
        res.error = -ENODEV;
        res.detail = "AMD-only live feature refused on non-AMD host (" + vendorStr + ")";
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("TR5 VCore1 refresh refused (-19 / -ENODEV): AMD-only live feature on non-AMD host (%1)")
                .arg(QString::fromStdString(vendorStr)),
            true);
        return res;
    }
    res = inner_->refreshFromHardware();
    if (res.error == 0 && res.resumeError == 0) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Refreshed TR5 VCore1 @ 0x90 (VCore=%1 kHz, VSOC=%2 kHz)")
                              .arg(res.state.vcore.frequencyKhz)
                              .arg(res.state.vsoc.frequencyKhz),
                          false);
    } else {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("TR5 VCore1 refresh failed (%1): %2")
                              .arg(res.error != 0 ? res.error : res.resumeError)
                              .arg(QString::fromStdString(res.detail)),
                          true);
    }
    return res;
}

core::R8Am5VrmOpResult R9D01Tr5Vrm1Host::applyRail(int railIndex) {
    core::R8Am5VrmOpResult res;
    if (railIndex != 0 && railIndex != 1) {
        res.error = -EINVAL;
        res.detail = "Invalid railIndex (expected 0=VCore or 1=VSOC)";
        r9SetStatusBanner(statusBanner_, QString::fromStdString(res.detail), true);
        return res;
    }
    const QString railName = (railIndex == 0) ? QStringLiteral("VCore (page 0)") : QStringLiteral("VSOC (page 1)");
    if (!r9ConfirmHardwareWrite(
            this,
            QStringLiteral("Confirm TR5 VCore1 VRM Write"),
            QStringLiteral("Apply %1 settings to TR5 VCore1 VRM @ 0x90?").arg(railName),
            suppressDialogs_, true, confirmHook_)) {
        res.error = -ECANCELED;
        res.detail = "Cancelled by user";
        r9SetStatusBanner(statusBanner_, QStringLiteral("TR5 VCore1 %1 write cancelled").arg(railName), false);
        return res;
    }
    std::string cpuVendor;
    if (core::r9RequireAmdLiveHost(ctx_.transports, &cpuVendor) != 0) {
        const std::string vendorStr = cpuVendor.empty() ? std::string("non-AMD") : cpuVendor;
        res.error = -ENODEV;
        res.detail = "AMD-only live feature refused on non-AMD host (" + vendorStr + ")";
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("TR5 VCore1 %1 apply refused (-19 / -ENODEV): AMD-only live feature on non-AMD host (%2)")
                .arg(railName, QString::fromStdString(vendorStr)),
            true);
        return res;
    }
    if (!inner_) {
        res.error = -ENODEV;
        return res;
    }
    res = inner_->applyRailFromUi(railIndex);
    if (res.error == 0 && res.resumeError == 0) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Applied TR5 VCore1 %1").arg(railName), false);
    } else {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("TR5 VCore1 %1 apply failed (%2): %3")
                              .arg(railName)
                              .arg(res.error != 0 ? res.error : res.resumeError)
                              .arg(QString::fromStdString(res.detail)),
                          true);
    }
    return res;
}

QString R9D01Tr5Vrm1Host::exportJson() const {
    return exportTr5VrmJson(inner_, QStringLiteral("r9.d01.tr5_vrm1"), objectName());
}

bool R9D01Tr5Vrm1Host::exportJsonToFile(const QString &directPath) {
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this, QStringLiteral("Export TR5 VCore1 VRM JSON"),
        QStringLiteral("JSON (*.json);;All Files (*)"),
        exportJson(), directPath, suppressDialogs_, &err);
    r9SetStatusBanner(statusBanner_, ok ? QStringLiteral("Exported TR5 VCore1 VRM JSON") : err, !ok);
    return ok;
}

bool R9D01Tr5Vrm1Host::loadOfflineCaptureJsonText(const QString &jsonText) {
    QString status;
    const bool ok = loadTr5VrmOfflineJson(inner_, jsonText, status);
    r9SetStatusBanner(statusBanner_, status, !ok);
    return ok;
}

bool R9D01Tr5Vrm1Host::loadOfflineCaptureJsonFile(const QString &directPath) {
    QString path, err;
    if (!resolveOpenPath(this, QStringLiteral("Load TR5 VCore1 VRM Capture JSON"),
                         QStringLiteral("JSON (*.json);;All Files (*)"),
                         directPath, suppressDialogs_, path, err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    QString text;
    if (!r9ReadBoundedUtf8File(path, text, 4u * 1024u * 1024u, &err)) {
        r9SetStatusBanner(statusBanner_, err, true);
        return false;
    }
    return loadOfflineCaptureJsonText(text);
}

void R9D01Tr5Vrm1Host::onInitClicked() { (void)initializeVrm(); }
void R9D01Tr5Vrm1Host::onRefreshClicked() { (void)refresh(); }
void R9D01Tr5Vrm1Host::onGatedApplyVCoreClicked() { (void)applyRail(0); }
void R9D01Tr5Vrm1Host::onGatedApplyVSocClicked() { (void)applyRail(1); }
void R9D01Tr5Vrm1Host::onLoadJsonClicked() { (void)loadOfflineCaptureJsonFile(); }
void R9D01Tr5Vrm1Host::onExportJsonClicked() { (void)exportJsonToFile(); }

// ============================================================================
// Domain D01 Tab Mounting Factory
// ============================================================================

void addR9D01Tabs(QTabWidget *tabs, const R9PanelLiveContext &ctx) {
    if (!tabs) return;
    tabs->addTab(new R9D01GptMbHost(ctx, tabs),
                 QStringLiteral("Strix Halo (gpt_mb)"));
    tabs->addTab(new R9D01NvlMb3I2cHost(ctx, tabs),
                 QStringLiteral("Nova Lake I2C (nvl_mb3)"));
    tabs->addTab(new R9D01NvlMb3EcSmbHost(ctx, tabs),
                 QStringLiteral("Nova Lake EC-SMB (nvl_mb3)"));
    tabs->addTab(new R9D01MountCompassHost(ctx, tabs),
                 QStringLiteral("Mount Compass (8-Zone)"));
    tabs->addTab(new R9D01ForceSensorHost(ctx, tabs),
                 QStringLiteral("Force Sensor (4-Zone)"));
    tabs->addTab(new R9D01DramRgbHost(ctx, tabs),
                 QStringLiteral("DRAM RGB"));
    tabs->addTab(new R9D01Am5TunersHost(ctx, tabs),
                 QStringLiteral("AM5 Tuners"));
    tabs->addTab(new R9D01Tr5Vrm0Host(ctx, tabs),
                 QStringLiteral("TR5 VCore0 VRM"));
    tabs->addTab(new R9D01Tr5Vrm1Host(ctx, tabs),
                 QStringLiteral("TR5 VCore1 VRM"));
}

} } // namespace octool::gui
