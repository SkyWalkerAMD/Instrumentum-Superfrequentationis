// SPDX-License-Identifier: GPL-2.0-only
#include "r8_unported_panels.h"

#include "board_panel.h"
#include "bounded_json.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <limits>
#include <sstream>

namespace octool { namespace core {

namespace {

bool parseStrictInt(const std::string &text, int &out) {
    if (text.empty()) return false;
    std::size_t i = 0;
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
    std::size_t end = text.size();
    while (end > i && (text[end - 1] == ' ' || text[end - 1] == '\t')) --end;
    if (i >= end) return false;
    const std::string trimmed = text.substr(i, end - i);
    char *ep = nullptr;
    errno = 0;
    const long v = std::strtol(trimmed.c_str(), &ep, 10);
    if (errno != 0 || ep != trimmed.c_str() + trimmed.size()) return false;
    if (v < std::numeric_limits<int>::min() || v > std::numeric_limits<int>::max()) return false;
    out = static_cast<int>(v);
    return true;
}

bool parseStrictUint32(const std::string &text, std::uint32_t &out) {
    if (text.empty()) return false;
    std::size_t i = 0;
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
    std::size_t end = text.size();
    while (end > i && (text[end - 1] == ' ' || text[end - 1] == '\t')) --end;
    if (i >= end || text[i] == '-') return false;
    const std::string trimmed = text.substr(i, end - i);
    char *ep = nullptr;
    errno = 0;
    const unsigned long long v = std::strtoull(trimmed.c_str(), &ep, 10);
    if (errno != 0 || ep != trimmed.c_str() + trimmed.size()) return false;
    if (v > std::numeric_limits<std::uint32_t>::max()) return false;
    out = static_cast<std::uint32_t>(v);
    return true;
}

bool parseStrictDouble(const std::string &text, double &out) {
    if (text.empty()) return false;
    std::size_t i = 0;
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
    std::size_t end = text.size();
    while (end > i && (text[end - 1] == ' ' || text[end - 1] == '\t')) --end;
    if (i >= end) return false;
    const std::string trimmed = text.substr(i, end - i);
    char *ep = nullptr;
    errno = 0;
    const double v = std::strtod(trimmed.c_str(), &ep);
    if (errno != 0 || ep != trimmed.c_str() + trimmed.size()) return false;
    if (!std::isfinite(v)) return false;
    out = v;
    return true;
}

std::string formatHexByte(std::uint8_t value) {
    std::ostringstream oss;
    oss << std::hex << std::nouppercase << static_cast<unsigned>(value);
    return oss.str();
}

std::string formatHexByte2(std::uint8_t value) {
    std::ostringstream oss;
    oss << std::hex << std::nouppercase << std::setw(2) << std::setfill('0')
        << static_cast<unsigned>(value);
    return oss.str();
}

std::string formatHex32(std::uint32_t value) {
    std::ostringstream oss;
    oss << "0x" << std::hex << std::nouppercase << std::setw(8) << std::setfill('0') << value;
    return oss.str();
}

std::string formatFixed(double value, int prec) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(prec) << value;
    return oss.str();
}

double jsonDouble(const capture_json::Json &v) {
    capture_json::check(v.kind == capture_json::Json::Number, "Expected JSON number");
    double out = 0.0;
    capture_json::check(parseStrictDouble(v.text, out), "Invalid JSON floating-point number");
    return out;
}

int jsonSignedInt(const capture_json::Json &v, int minVal, int maxVal) {
    capture_json::check(v.kind == capture_json::Json::Number, "Expected JSON integer");
    int out = 0;
    capture_json::check(parseStrictInt(v.text, out), "Invalid JSON signed integer");
    capture_json::check(out >= minVal && out <= maxVal, "JSON integer out of range");
    return out;
}

bool jsonBool(const capture_json::Json &v) {
    capture_json::check(v.kind == capture_json::Json::Boolean, "Expected JSON boolean");
    return v.text == "true";
}

std::string jsonString(const capture_json::Json &v) {
    capture_json::check(v.kind == capture_json::Json::String, "Expected JSON string");
    return v.text;
}

class ReplayEcTransport final : public R8EcTransport {
public:
    std::array<std::array<std::uint8_t, 256>, 8> pages;
    bool failStop = false;
    bool failStart = false;
    int readFailError = 0;
    int writeFailError = 0;
    unsigned stopCount = 0;
    unsigned startCount = 0;
    bool ecStopped = false;
    std::vector<std::uint8_t> smbStatusSeq;
    std::size_t smbStatusCursor = 0;
    std::map<std::uint32_t, std::array<std::uint8_t, 4>> smbDeviceRegs;
    std::map<std::uint32_t, std::uint16_t> vrmMfrSubs;
    std::uint8_t currentVrmPage = 0;
    std::uint8_t lastMfrSub = 0;
    bool lastMfrWrite = false;

    ReplayEcTransport() {
        for (std::size_t p = 0; p < pages.size(); ++p) pages[p].fill(0);
    }

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        out = 0;
        if (readFailError) return readFailError;
        if (bank >= pages.size()) return -EINVAL;
        if (bank == 0 && offset == 0x01) {
            if (smbStatusCursor < smbStatusSeq.size()) {
                out = smbStatusSeq[smbStatusCursor++];
            } else {
                out = 0x80;
            }
            return 0;
        }
        out = pages[bank][offset];
        return 0;
    }

    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        if (writeFailError) return writeFailError;
        if (bank >= pages.size()) return -EINVAL;
        pages[bank][offset] = value;
        if (bank == 0 && offset == 0x00) {
            handleSmbTrigger(value);
        }
        return 0;
    }

    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override {
        out = 0;
        if (offset == 0xFF) return -EINVAL;
        std::uint8_t lo = 0, hi = 0;
        int rc = readEcRamByte(bank, offset, lo);
        if (rc) return rc;
        rc = readEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), hi);
        if (rc) return rc;
        out = static_cast<std::uint16_t>(static_cast<unsigned>(lo) | (static_cast<unsigned>(hi) << 8));
        return 0;
    }

    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override {
        if (offset == 0xFF) return -EINVAL;
        int rc = writeEcRamByte(bank, offset, static_cast<std::uint8_t>(value & 0xFFu));
        if (rc) return rc;
        return writeEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u),
                              static_cast<std::uint8_t>((value >> 8) & 0xFFu));
    }

    int stopEc() override {
        if (failStop) return -EIO;
        ++stopCount;
        ecStopped = true;
        pages[4][0x00] = 0x00;
        return 0;
    }

    int startEc() override {
        if (failStart) return -EIO;
        ++startCount;
        ecStopped = false;
        pages[4][0x00] = 0x02;
        return 0;
    }

    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override {
        return -ENOSYS;
    }

    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override {
        return -ENOSYS;
    }

private:
    void handleSmbTrigger(std::uint8_t op) {
        const std::uint8_t addr = pages[0][0x02];
        const std::uint8_t reg = pages[0][0x03];
        const std::uint8_t mux = pages[0][0x28];
        const std::uint8_t bank = (mux != 0) ? mux : currentVrmPage;
        const std::uint32_t key = (static_cast<std::uint32_t>(bank) << 16) |
                                  (static_cast<std::uint32_t>(addr) << 8) | reg;
        if (op == 0x06) {
            if (reg == 0x00) currentVrmPage = pages[0][0x04];
            smbDeviceRegs[key][0] = pages[0][0x04];
        } else if (op == 0x07) {
            auto it = smbDeviceRegs.find(key);
            pages[0][0x04] = (it != smbDeviceRegs.end()) ? it->second[0] : 0;
        } else if (op == 0x08) {
            smbDeviceRegs[key][0] = pages[0][0x04];
            smbDeviceRegs[key][1] = pages[0][0x05];
        } else if (op == 0x09) {
            auto it = smbDeviceRegs.find(key);
            if (it != smbDeviceRegs.end()) {
                pages[0][0x04] = it->second[0];
                pages[0][0x05] = it->second[1];
            } else {
                pages[0][0x04] = 0;
                pages[0][0x05] = 0;
            }
        } else if (op == 0x0A) {
            if (reg == 0xCD) {
                const std::uint8_t mode = pages[0][0x04];
                const std::uint8_t sub = pages[0][0x05];
                const std::uint16_t val = static_cast<std::uint16_t>(
                    static_cast<unsigned>(pages[0][0x06]) |
                    (static_cast<unsigned>(pages[0][0x07]) << 8));
                if (mode == 0x01) {
                    const std::uint32_t mkey = (static_cast<std::uint32_t>(currentVrmPage) << 16) |
                                               (static_cast<std::uint32_t>(addr) << 8) | sub;
                    vrmMfrSubs[mkey] = val;
                    lastMfrWrite = true;
                } else if (mode == 0x00 && sub != 0x00) {
                    lastMfrSub = sub;
                    lastMfrWrite = false;
                }
            }
        } else if (op == 0x0B) {
            if (reg == 0xCD) {
                const std::uint32_t mkey = (static_cast<std::uint32_t>(currentVrmPage) << 16) |
                                           (static_cast<std::uint32_t>(addr) << 8) | lastMfrSub;
                const auto it = vrmMfrSubs.find(mkey);
                const std::uint16_t val = (it != vrmMfrSubs.end()) ? it->second : 0;
                pages[0][0x04] = 0x00;
                pages[0][0x05] = lastMfrSub;
                pages[0][0x06] = static_cast<std::uint8_t>(val & 0xFFu);
                pages[0][0x07] = static_cast<std::uint8_t>((val >> 8) & 0xFFu);
            }
        }
    }
};

class VirtualClock final : public R8Clock {
public:
    std::uint64_t now = 0;
    std::uint64_t nowUs() const override { return now; }
    int delayUs(std::uint32_t us) override {
        now += us;
        return 0;
    }
};

class Am5TunersMuxGuard {
public:
    explicit Am5TunersMuxGuard(R8EcTransport *ec, bool *restoredOut)
        : ec_(ec), restoredOut_(restoredOut), active_(false) {}
    ~Am5TunersMuxGuard() { restore(); }
    Am5TunersMuxGuard(const Am5TunersMuxGuard &) = delete;
    Am5TunersMuxGuard &operator=(const Am5TunersMuxGuard &) = delete;

    int engage() {
        if (!ec_) return -EINVAL;
        const int rc = ec_->writeEcRamByte(0, 0x28, 1);
        if (rc == 0) {
            active_ = true;
            if (restoredOut_) *restoredOut_ = false;
        }
        return rc;
    }

    int restore() {
        if (!active_ || !ec_) return 0;
        active_ = false;
        const int rc = ec_->writeEcRamByte(0, 0x28, 0);
        if (restoredOut_) *restoredOut_ = (rc == 0);
        return rc;
    }

private:
    R8EcTransport *ec_;
    bool *restoredOut_;
    bool active_;
};

int pollEcSmbReady(R8EcTransport &ec, R8Clock &clock,
                   bool &retriedAt50Out, unsigned &pollsOut) {
    retriedAt50Out = false;
    unsigned polls = 0;
    for (;;) {
        std::uint8_t status = 0;
        const int rc = ec.readEcRamByte(0, 0x01, status);
        if (rc != 0) {
            pollsOut += polls;
            return rc;
        }
        if ((status & 0x80u) != 0u) {
            pollsOut += polls + 1u;
            if ((status & 0x1Fu) != 0u) {
                return ((status & 0x10u) != 0u) ? -ENXIO : -EIO;
            }
            if (polls == 50u) {
                retriedAt50Out = true;
                return 1;
            }
            return 0;
        }
        if (polls == 51u) {
            pollsOut += polls + 1u;
            return -ETIMEDOUT;
        }
        const int drc = clock.delayUs(100);
        if (drc != 0) {
            pollsOut += polls + 1u;
            return drc;
        }
        ++polls;
    }
}

} // namespace

// ===========================================================================
// Body 1: arc_pm0 (ARC Monitor)
// ===========================================================================
const char *r8ArcMemoryTypeName(R8ArcMemoryType type) {
    switch (type) {
    case R8ArcMemoryType::Hbm: return "HBM";
    case R8ArcMemoryType::Ddr: return "DDR";
    case R8ArcMemoryType::Ddr3: return "DDR3";
    case R8ArcMemoryType::Ddr4: return "DDR4";
    case R8ArcMemoryType::Ddr5: return "DDR5";
    case R8ArcMemoryType::Lpddr: return "LPDDR";
    case R8ArcMemoryType::Lpddr3: return "LPDDR3";
    case R8ArcMemoryType::Lpddr4: return "LPDDR4";
    case R8ArcMemoryType::Lpddr5: return "LPDDR5";
    case R8ArcMemoryType::Gddr4: return "GDDR4";
    case R8ArcMemoryType::Gddr5: return "GDDR5";
    case R8ArcMemoryType::Gddr5x: return "GDDR5X";
    case R8ArcMemoryType::Gddr6: return "GDDR6";
    case R8ArcMemoryType::Gddr6x: return "GDDR6X";
    case R8ArcMemoryType::Gddr7: return "GDDR7";
    case R8ArcMemoryType::Unknown:
    default: return "UNKNOWN";
    }
}

R8ArcMonitorController::R8ArcMonitorController(R8IgclBackend *backend)
    : backend_(backend),
      initSucceeded_(false),
      open_(false),
      closed_(false),
      hasPrevGpu_(false),
      hasPrevVram_(false),
      prevGpuEnergyJ_(0.0),
      prevGpuTimeNs_(0),
      prevVramEnergyJ_(0.0),
      prevVramTimeNs_(0) {}

R8ArcMonitorController::~R8ArcMonitorController() {
    close();
}

R8ArcOpenResult R8ArcMonitorController::open() {
    R8ArcOpenResult res;
    if (!backend_) {
        res.error = -ENODEV;
        res.ctlResult = 0x40000026u;
        res.processExitAvoided = true;
        res.status = "no_device";
        res.dialogTitle = "Error";
        res.dialogMessage = "No Device!";
        return res;
    }

    std::uint32_t ctlRc = 0;
    const int initErr = backend_->init(ctlRc);
    res.ctlResult = ctlRc;
    if (initErr != 0 || ctlRc != 0) {
        res.error = initErr != 0 ? initErr : -ENODEV;
        res.processExitAvoided = true;
        res.status = (ctlRc == 0x40000026u) ? "igcl_load_error" : "no_device";
        res.dialogTitle = "Error";
        res.dialogMessage = "No Device!";
        return res;
    }

    initSucceeded_ = true;
    closed_ = false;

    std::vector<R8ArcAdapterInfo> allAdapters;
    const int enumErr = backend_->enumerateAdapters(allAdapters);
    if (enumErr != 0 || allAdapters.empty()) {
        close();
        res.error = enumErr != 0 ? enumErr : -ENODEV;
        res.processExitAvoided = true;
        res.status = "no_device";
        res.dialogTitle = "Error";
        res.dialogMessage = "No Device!";
        return res;
    }

    graphicsAdapters_.clear();
    for (std::size_t i = 0; i < allAdapters.size(); ++i) {
        if (allAdapters[i].deviceType == 1u) {
            backend_->setOverclockWaiver(allAdapters[i].index);
            graphicsAdapters_.push_back(allAdapters[i]);
        }
    }

    if (graphicsAdapters_.empty()) {
        close();
        res.error = -ENODEV;
        res.processExitAvoided = true;
        res.status = "no_device";
        res.dialogTitle = "Error";
        res.dialogMessage = "No Device!";
        return res;
    }

    open_ = true;
    res.error = 0;
    res.status = "ok";
    res.graphicsAdapters = graphicsAdapters_;
    return res;
}

double R8ArcMonitorController::computeGpuPowerW(double energyJ, std::int64_t nowNs) {
    if (!hasPrevGpu_) {
        hasPrevGpu_ = true;
        prevGpuEnergyJ_ = energyJ;
        prevGpuTimeNs_ = nowNs;
        return 0.0;
    }
    const std::int64_t dtNs = nowNs - prevGpuTimeNs_;
    const double dE = energyJ - prevGpuEnergyJ_;
    prevGpuEnergyJ_ = energyJ;
    prevGpuTimeNs_ = nowNs;
    if (dtNs <= 0 || dE < 0.0 || !std::isfinite(dE)) return 0.0;
    const double dtSec = static_cast<double>(dtNs) / 1e9;
    const double watts = dE / dtSec;
    return std::isfinite(watts) ? watts : 0.0;
}

double R8ArcMonitorController::computeVramPowerW(double energyJ, std::int64_t nowNs) {
    if (!hasPrevVram_) {
        hasPrevVram_ = true;
        prevVramEnergyJ_ = energyJ;
        prevVramTimeNs_ = nowNs;
        return 0.0;
    }
    const std::int64_t dtNs = nowNs - prevVramTimeNs_;
    const double dE = energyJ - prevVramEnergyJ_;
    prevVramEnergyJ_ = energyJ;
    prevVramTimeNs_ = nowNs;
    if (dtNs <= 0 || dE < 0.0 || !std::isfinite(dE)) return 0.0;
    const double dtSec = static_cast<double>(dtNs) / 1e9;
    const double watts = dE / dtSec;
    return std::isfinite(watts) ? watts : 0.0;
}

std::string R8ArcMonitorController::formatReport(const R8ArcTelemetrySnapshot &snap,
                                                 double gpuPowerW, double vramPowerW) {
    std::ostringstream oss;
    const std::string eqBar(148, '=');
    const std::string dashBar(119, '-');

    const auto vramUnitStr = [](std::uint32_t unit) -> const char * {
        if (unit == 1u) return " GT/s";
        if (unit == 2u) return " MT/s";
        return "";
    };

    oss << "Gpu\n";
    if (snap.power.valid) {
        oss << std::left << std::setw(18) << "Gpu Power" << std::setw(14) << (formatFixed(gpuPowerW, 2) + " W")
            << std::setw(18) << "VRAM Power" << std::setw(14) << (formatFixed(vramPowerW, 2) + " W")
            << std::setw(18) << "GPU Activity" << formatFixed(snap.power.gpuActivityPct, 1) << " %\n";
        oss << std::setw(18) << "Gpu Voltage" << std::setw(14) << (formatFixed(snap.power.gpuVoltageV, 3) + " V")
            << std::setw(18) << "VRAM Voltage" << std::setw(14) << (formatFixed(snap.power.vramVoltageV, 3) + " V")
            << std::setw(18) << "Render Activity" << formatFixed(snap.power.renderActivityPct, 1) << " %\n";
        oss << std::setw(18) << "Gpu Freq" << std::setw(14) << (formatFixed(snap.power.gpuFreqMhz, 1) + " MHz")
            << std::setw(18) << "VRAM Freq" << std::setw(14)
            << (formatFixed(snap.power.vramFreqMts, 1) + vramUnitStr(snap.power.vramFreqUnit))
            << std::setw(18) << "Media Activity" << formatFixed(snap.power.mediaActivityPct, 1) << " %\n";
        oss << std::setw(18) << "Gpu Temp" << std::setw(14) << (formatFixed(snap.power.gpuTempC, 1) + " C")
            << std::setw(18) << "VRAM Eff Freq" << std::setw(14)
            << (formatFixed(snap.power.vramEffFreqMts, 1) + vramUnitStr(snap.power.vramEffFreqUnit))
            << std::setw(18) << "Fan Speed" << formatFixed(snap.power.fanSpeedRpm, 0) << " RPM\n";
        oss << std::setw(18) << "VRAM Rd B/W" << std::setw(14) << (formatFixed(snap.power.vramReadBwGibs, 2) + " GiB/s")
            << std::setw(18) << "VRAM Wr B/W" << std::setw(14) << (formatFixed(snap.power.vramWriteBwGibs, 2) + " GiB/s")
            << std::setw(18) << "VRAM Temp" << formatFixed(snap.power.vramTempC, 1) << " C\n";
    } else {
        oss << "Power Telemetry: N/A\n";
    }
    oss << eqBar << " \n";

    oss << std::left << std::setw(16) << "Domain"
        << std::setw(10) << "Freq"
        << std::setw(10) << "Eff Freq"
        << std::setw(10) << "Req Freq"
        << std::setw(10) << "TDP"
        << std::setw(10) << "Min"
        << std::setw(10) << "Max"
        << std::setw(9) << "Control"
        << std::setw(11) << "Throt time"
        << std::setw(10) << "Voltage"
        << std::setw(10) << "Range Max"
        << std::setw(10) << "Range Min"
        << "Throttle Reasons\n";
    oss << dashBar << "\n";
    for (std::size_t i = 0; i < snap.frequencies.size(); ++i) {
        const auto &f = snap.frequencies[i];
        oss << std::setw(16) << f.handleName;
        if (!f.available) {
            oss << "N/A\n";
        } else {
            static const char *const kThrCols[7] = {
                "PL1", "PL2", "PL4", "TjMax", "PSU", "SW Range", "HW Range"
            };
            std::string thrActive;
            for (unsigned bit = 0u; bit < 7u; ++bit) {
                if (((f.throttleReasons >> bit) & 1u) != 0u) {
                    if (!thrActive.empty()) thrActive += '|';
                    thrActive += kThrCols[bit];
                }
            }
            oss << std::setw(10) << formatFixed(f.currentMhz, 1)
                << std::setw(10) << formatFixed(f.effFreqMhz, 1)
                << std::setw(10) << formatFixed(f.requestedMhz, 1)
                << std::setw(10) << formatFixed(f.tdpMhz, 1)
                << std::setw(10) << formatFixed(f.minMhz, 1)
                << std::setw(10) << formatFixed(f.maxMhz, 1)
                << std::setw(9) << (f.canControl ? "Yes" : "No")
                << std::setw(11) << f.throttleTime
                << std::setw(10) << formatFixed(f.voltage, 3)
                << std::setw(10) << formatFixed(f.rangeMaxMhz, 1)
                << std::setw(10) << formatFixed(f.rangeMinMhz, 1)
                << "0x" << std::hex << f.throttleReasons << std::dec;
            if (!thrActive.empty()) {
                oss << " (" << thrActive << ")";
            }
            oss << "\n";
        }
    }

    oss << dashBar << "\n";
    oss << std::setw(16) << "Location" << std::setw(12) << "Width"
        << std::setw(14) << "PhySize" << std::setw(12) << "Type" << "VirtSize\n";
    for (std::size_t i = 0; i < snap.memoryModules.size(); ++i) {
        const auto &m = snap.memoryModules[i];
        oss << std::setw(16) << m.location;
        if (!m.available) {
            oss << "N/A\n";
        } else {
            const double phyGib = static_cast<double>(m.physicalBytes) / 1073741824.0;
            const double virtGib = static_cast<double>(m.virtualBytes) / 1073741824.0;
            oss << std::setw(12) << m.busWidthBits
                << std::setw(14) << (formatFixed(phyGib, 2) + " GiB")
                << std::setw(12) << r8ArcMemoryTypeName(m.type)
                << formatFixed(virtGib, 2) << " GiB\n";
        }
    }

    oss << dashBar << "\n";
    for (std::size_t i = 0; i < snap.engines.size(); ++i) {
        const auto &e = snap.engines[i];
        oss << std::setw(18) << e.name;
        if (!e.available) oss << "N/A\n";
        else oss << formatFixed(e.activePct, 1) << " %\n";
    }

    oss << dashBar << "\n";
    oss << std::setw(14) << "PwrHandle"
        << std::setw(11) << "Max PLim"
        << std::setw(11) << "Min PLim"
        << std::setw(11) << "PL1"
        << std::setw(10) << "PL1 Tau"
        << std::setw(8) << "PL2 En"
        << std::setw(11) << "PL2"
        << std::setw(11) << "PL4 AC"
        << "PL4 DC\n";
    for (std::size_t i = 0; i < snap.powerDomains.size(); ++i) {
        const auto &p = snap.powerDomains[i];
        oss << std::setw(14) << p.handleName;
        if (!p.available) oss << "N/A\n";
        else oss << std::setw(11) << (formatFixed(p.maxPowerLimitMw / 1000.0, 1) + " W")
                 << std::setw(11) << (formatFixed(p.minPowerLimitMw / 1000.0, 1) + " W")
                 << std::setw(11) << (formatFixed(p.pl1Mw / 1000.0, 1) + " W")
                 << std::setw(10) << formatFixed(p.pl1Tau, 1)
                 << std::setw(8) << (p.pl2Enabled ? "Yes" : "No")
                 << std::setw(11) << (formatFixed(p.pl2Mw / 1000.0, 1) + " W")
                 << std::setw(11) << (formatFixed(p.pl4AcMw / 1000.0, 1) + " W")
                 << formatFixed(p.pl4DcMw / 1000.0, 1) << " W\n";
    }

    if (snap.pci.available) {
        oss << dashBar << "\n";
        oss << std::setw(14) << "PCIe"
            << std::setw(8) << "Gen"
            << std::setw(8) << "Width"
            << std::setw(14) << "Max BW"
            << std::setw(13) << "Current Gen"
            << std::setw(15) << "Current Width"
            << "Current Max BW\n";
        oss << std::setw(14) << ("Domain" + std::to_string(snap.pci.domain))
            << std::setw(8) << snap.pci.maxGen
            << std::setw(8) << snap.pci.maxWidth
            << std::setw(14) << (formatFixed(snap.pci.maxBwGibs, 2) + " GiB/s")
            << std::setw(13) << snap.pci.currentGen
            << std::setw(15) << snap.pci.currentWidth
            << formatFixed(snap.pci.currentMaxBwGibs, 2) << " GiB/s\n";
    }

    oss << dashBar << "\n";
    for (std::size_t i = 0; i < snap.temperatures.size(); ++i) {
        const auto &t = snap.temperatures[i];
        oss << std::setw(18) << t.name;
        if (!t.available) oss << "N/A\n";
        else oss << formatFixed(t.tempC, 1) << " C\n";
    }

    oss << dashBar << "\n";
    for (std::size_t i = 0; i < snap.fans.size(); ++i) {
        const auto &fn = snap.fans[i];
        oss << std::setw(18) << fn.name;
        if (!fn.available) oss << "N/A\n";
        else oss << formatFixed(fn.rpm, 0) << " RPM\n";
    }

    return oss.str();
}

R8ArcRefreshResult R8ArcMonitorController::refresh(std::uint32_t adapterIndex, std::int64_t nowNs) {
    R8ArcRefreshResult res;
    if (!open_ || !backend_) {
        res.error = -ENODEV;
        return res;
    }
    res.error = backend_->readTelemetrySample(adapterIndex, res.snapshot);
    if (res.error != 0) return res;
    if (res.snapshot.power.valid) {
        res.gpuPowerW = computeGpuPowerW(res.snapshot.power.gpuEnergyJ, nowNs);
        res.vramPowerW = computeVramPowerW(res.snapshot.power.vramEnergyJ, nowNs);
    }
    res.formattedText = formatReport(res.snapshot, res.gpuPowerW, res.vramPowerW);
    return res;
}

void R8ArcMonitorController::close() {
    if (initSucceeded_ && backend_ && !closed_) {
        backend_->close();
    }
    open_ = false;
    initSucceeded_ = false;
    closed_ = true;
}

// ===========================================================================
// Body 2: intel_cryo_cooler + INTEL_CRYO_COOLER (Cryo Cooler)
// ===========================================================================
std::uint16_t r8CryoCrc16Ccitt(const std::uint8_t *data, std::size_t len,
                               R8CryoCrcMode mode, std::uint32_t *rawAccumulatorOut) {
    if (!data || len == 0) {
        if (rawAccumulatorOut) *rawAccumulatorOut = 0;
        return 0;
    }
    std::uint32_t crc = 0;
    for (std::size_t i = 0; i < len; ++i) {
        if (mode == R8CryoCrcMode::LegacySignedCharQuirk) {
            const std::int32_t signedByte = static_cast<std::int8_t>(data[i]);
            const std::uint32_t ext = static_cast<std::uint32_t>(signedByte);
            crc ^= (ext << 8);
            for (int b = 0; b < 8; ++b) {
                const bool msb = (crc & 0x8000u) != 0;
                crc <<= 1;
                if (msb) crc ^= 0x1021u;
            }
        } else {
            crc ^= static_cast<std::uint32_t>(data[i]) << 8;
            for (int b = 0; b < 8; ++b) {
                const bool msb = (crc & 0x8000u) != 0;
                crc = (crc << 1) & 0xFFFFu;
                if (msb) crc ^= 0x1021u;
            }
        }
    }
    if (rawAccumulatorOut) *rawAccumulatorOut = crc;
    return static_cast<std::uint16_t>(crc & 0xFFFFu);
}

std::uint32_t r8CryoFloatToBits(float v) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

float r8CryoBitsToFloat(std::uint32_t bits) {
    float v = 0.0f;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

void r8CryoEncodeFrame(std::uint8_t cmd, std::uint32_t payload,
                       std::uint8_t tx[8], R8CryoCrcMode crcMode,
                       std::uint8_t headerByte) {
    if (!tx) return;
    tx[0] = headerByte;
    tx[1] = cmd;
    tx[2] = static_cast<std::uint8_t>(payload & 0xFFu);
    tx[3] = static_cast<std::uint8_t>((payload >> 8) & 0xFFu);
    tx[4] = static_cast<std::uint8_t>((payload >> 16) & 0xFFu);
    tx[5] = static_cast<std::uint8_t>((payload >> 24) & 0xFFu);
    const std::uint16_t crc = r8CryoCrc16Ccitt(tx, 6, crcMode);
    tx[6] = static_cast<std::uint8_t>(crc & 0xFFu);
    tx[7] = static_cast<std::uint8_t>((crc >> 8) & 0xFFu);
}

int r8CryoDecodeReply(std::uint8_t expectedCmd, const std::uint8_t rx[8],
                      std::uint32_t &payloadOut, bool verifyCrc,
                      R8CryoCrcMode crcMode) {
    payloadOut = 0;
    if (!rx) return -EINVAL;
    if (rx[0] != 0xAAu) return -EBADMSG;
    if (expectedCmd != 0x00u) {
        const std::uint8_t expectedReply = static_cast<std::uint8_t>((expectedCmd + 0x7Fu) & 0xFFu);
        if (rx[1] != expectedReply) return -EBADMSG;
    }
    if (verifyCrc) {
        const std::uint16_t expectedCrc = r8CryoCrc16Ccitt(rx, 6, crcMode);
        const std::uint16_t rxCrc = static_cast<std::uint16_t>(
            static_cast<unsigned>(rx[6]) | (static_cast<unsigned>(rx[7]) << 8));
        if (rxCrc != expectedCrc) return -EBADMSG;
    }
    payloadOut = static_cast<std::uint32_t>(rx[2]) |
                 (static_cast<std::uint32_t>(rx[3]) << 8) |
                 (static_cast<std::uint32_t>(rx[4]) << 16) |
                 (static_cast<std::uint32_t>(rx[5]) << 24);
    return 0;
}

double r8CryoDecodeTecVoltage(std::uint32_t payload) {
    const std::uint8_t raw = static_cast<std::uint8_t>(payload & 0xFFu);
    return static_cast<double>(raw) / 21.1;
}

double r8CryoDecodeTecCurrent(std::uint32_t payload) {
    const std::uint8_t raw = static_cast<std::uint8_t>(payload & 0xFFu);
    return static_cast<double>(raw) / 4.6545;
}

std::string r8CryoFormatFwVersion(std::uint32_t payload) {
    const unsigned major = payload & 0xFFu;
    const unsigned minor = (payload >> 8) & 0xFFu;
    std::ostringstream oss;
    oss << major << '.' << std::setw(3) << std::setfill('0') << minor;
    return oss.str();
}

const std::array<const char *, 16> &r8CryoTelemetryFieldNames() {
    static const std::array<const char *, 16> kNames = {{
        "HW Version", "FW Version", "TEC Temp", "PCB Temp",
        "Humidity", "Dew_Pt_Temp", "TEC Voltage", "TEC Current",
        "Thermistor Coef", "TEC Power Level", "Low Power Mode", "Temp Sensor Mode",
        "PID Point Offset", "P Coef", "I Coef", "D Coef"
    }};
    return kNames;
}

const std::array<const char *, 18> &r8CryoHeartbeatFlagNames() {
    static const std::array<const char *, 18> kNames = {{
        "Init Complete",
        "PSU Ok",
        "TEC Therm Read in Range",
        "Humidity Sensor Reading in Range",
        "Last Received Cmd Ok",
        "Last Received Cmd Bad CRC",
        "Last Received Cmd Incomplete",
        "Failsafe Activated",
        "PID Loaded Accepted",
        "PID Rejected",
        "Setpoint PID Out of Range",
        "Default Set Point Loaded",
        "PID Running",
        "OCP Triggered",
        "PCB Temp in Range",
        "TEC Connection Ok",
        "Low Power Mode Enabled",
        "Input Temperature Mode"
    }};
    return kNames;
}

std::array<bool, 18> r8CryoDecodeHeartbeatFlags(std::uint32_t bits) {
    std::array<bool, 18> flags = {{
        false, false, false, false, false, false,
        false, false, false, false, false, false,
        false, false, false, false, false, false
    }};
    for (std::size_t i = 0; i < 18; ++i) {
        flags[i] = ((bits >> i) & 1u) != 0;
    }
    return flags;
}

R8CryoSettings r8CryoUnregulatedPreset() {
    R8CryoSettings s;
    s.setpointOffset = -30.0f;
    s.pCoef = 100.0f;
    s.iCoef = 1.0f;
    s.dCoef = 0.0f;
    s.lowPowerMode = 0;
    s.targetCpuTemp = -50.0f;
    s.thermistorCoef = 1.0f;
    s.tempSensorMode = 0;
    s.powerLevel = 255;
    return s;
}

R8CryoCoolerController::R8CryoCoolerController(R8CryoTransport *transport,
                                               R8CryoCrcMode crcMode,
                                               bool verifyRxCrc)
    : transport_(transport),
      crcMode_(crcMode),
      verifyRxCrc_(verifyRxCrc),
      connected_(false),
      realtimeTelemetry_(false),
      cryoEnabled_(false),
      unregulated_(false),
      cachedLowPowerMode_(0),
      cachedTempSensorMode_(0) {}

R8CryoCoolerController::~R8CryoCoolerController() {
    disconnect();
}

int R8CryoCoolerController::connect(const std::string &port) {
    if (!transport_) {
        connected_ = false;
        return -ENODEV;
    }
    const int rc = transport_->openDevice(port);
    connected_ = (rc == 0);
    return rc;
}

void R8CryoCoolerController::disconnect() {
    if (connected_ && transport_) {
        transport_->closeDevice();
    }
    connected_ = false;
    realtimeTelemetry_ = false;
    cryoEnabled_ = false;
    unregulated_ = false;
}

int R8CryoCoolerController::sendCommand(R8CryoCmd cmd, std::uint32_t txPayload,
                                        std::uint32_t &rxPayloadOut) {
    rxPayloadOut = 0;
    if (!connected_ || !transport_) return -ENODEV;
    std::uint8_t tx[8] = {0};
    std::uint8_t rx[8] = {0};
    const std::uint8_t opcode = static_cast<std::uint8_t>(cmd);
    r8CryoEncodeFrame(opcode, txPayload, tx, crcMode_);
    const int ioRc = transport_->exchangeFrame(tx, rx);
    if (ioRc != 0) return ioRc;
    return r8CryoDecodeReply(opcode, rx, rxPayloadOut, verifyRxCrc_, crcMode_);
}

int R8CryoCoolerController::pollHeartbeat(std::uint32_t &bitsOut,
                                          std::array<bool, 18> &flagsOut) {
    bitsOut = 0;
    const int rc = sendCommand(R8CryoCmd::HeartBeat, 0, bitsOut);
    if (rc != 0) return rc;
    flagsOut = r8CryoDecodeHeartbeatFlags(bitsOut);
    cachedLowPowerMode_ = flagsOut[16] ? 1u : 0u;
    cachedTempSensorMode_ = flagsOut[17] ? 1u : 0u;
    return 0;
}

int R8CryoCoolerController::pollTelemetry(R8CryoTelemetry &out) {
    if (!connected_ || !transport_) return -ENODEV;
    R8CryoTelemetry snap;
    std::uint32_t raw = 0;
    int rc = pollHeartbeat(snap.heartbeatBits, snap.heartbeatFlags);
    if (rc != 0) return rc;
    snap.lowPowerMode = cachedLowPowerMode_;
    snap.tempSensorMode = cachedTempSensorMode_;

    if ((rc = sendCommand(R8CryoCmd::GetHwVersion, 1, raw)) != 0) return rc;
    snap.hwVersion = raw;
    if ((rc = sendCommand(R8CryoCmd::GetFwVersion, 1, raw)) != 0) return rc;
    snap.fwVersion = r8CryoFormatFwVersion(raw);
    if ((rc = sendCommand(R8CryoCmd::GetTecTemp, 1, raw)) != 0) return rc;
    snap.tecTempC = r8CryoBitsToFloat(raw);
    if ((rc = sendCommand(R8CryoCmd::GetBoardTemp, 1, raw)) != 0) return rc;
    snap.pcbTempC = r8CryoBitsToFloat(raw);
    if ((rc = sendCommand(R8CryoCmd::GetHumidity, 1, raw)) != 0) return rc;
    snap.humidityPct = r8CryoBitsToFloat(raw);
    if ((rc = sendCommand(R8CryoCmd::GetDewPoint, 1, raw)) != 0) return rc;
    snap.dewPointTempC = r8CryoBitsToFloat(raw);
    if ((rc = sendCommand(R8CryoCmd::GetTecVoltage, 1, raw)) != 0) return rc;
    snap.tecVoltageV = r8CryoDecodeTecVoltage(raw);
    if ((rc = sendCommand(R8CryoCmd::GetTecCurrent, 1, raw)) != 0) return rc;
    snap.tecCurrentA = r8CryoDecodeTecCurrent(raw);
    if ((rc = sendCommand(R8CryoCmd::GetNtcCoef, 1, raw)) != 0) return rc;
    snap.thermistorCoef = r8CryoBitsToFloat(raw);
    if ((rc = sendCommand(R8CryoCmd::GetPowerLevel, 1, raw)) != 0) return rc;
    snap.powerLevel = raw & 0xFFu;
    if ((rc = sendCommand(R8CryoCmd::GetSetpointOffset, 1, raw)) != 0) return rc;
    snap.pidPointOffset = r8CryoBitsToFloat(raw);
    if ((rc = sendCommand(R8CryoCmd::GetPCoef, 1, raw)) != 0) return rc;
    snap.pCoef = r8CryoBitsToFloat(raw);
    if ((rc = sendCommand(R8CryoCmd::GetICoef, 1, raw)) != 0) return rc;
    snap.iCoef = r8CryoBitsToFloat(raw);
    if ((rc = sendCommand(R8CryoCmd::GetDCoef, 1, raw)) != 0) return rc;
    snap.dCoef = r8CryoBitsToFloat(raw);

    if (!std::isfinite(snap.tecTempC) || !std::isfinite(snap.pcbTempC) ||
        !std::isfinite(snap.humidityPct) || !std::isfinite(snap.dewPointTempC) ||
        !std::isfinite(snap.thermistorCoef) || !std::isfinite(snap.pidPointOffset) ||
        !std::isfinite(snap.pCoef) || !std::isfinite(snap.iCoef) ||
        !std::isfinite(snap.dCoef)) {
        return -EBADMSG;
    }

    out = snap;
    return 0;
}

int R8CryoCoolerController::setRealtimeTelemetry(bool enabled) {
    if (!connected_) return -ENODEV;
    realtimeTelemetry_ = enabled;
    return 0;
}

int R8CryoCoolerController::setEnableCryo(bool enabled) {
    if (!connected_) return -ENODEV;
    std::uint32_t dummy = 0;
    const float p = enabled ? 100.0f : 0.0f;
    const float i = enabled ? 1.0f : 0.0f;
    const float d = 0.0f;
    int rc = sendCommand(R8CryoCmd::SetPCoef, r8CryoFloatToBits(p), dummy);
    if (rc != 0) return rc;
    rc = sendCommand(R8CryoCmd::SetICoef, r8CryoFloatToBits(i), dummy);
    if (rc != 0) return rc;
    rc = sendCommand(R8CryoCmd::SetDCoef, r8CryoFloatToBits(d), dummy);
    if (rc != 0) return rc;
    cryoEnabled_ = enabled;
    return 0;
}

int R8CryoCoolerController::setUnregulated(bool enabled) {
    if (!connected_) return -ENODEV;
    if (!enabled) {
        unregulated_ = false;
        return 0;
    }
    const R8CryoSettings preset = r8CryoUnregulatedPreset();
    std::uint32_t dummy = 0;
    int rc = 0;
    if ((rc = sendCommand(R8CryoCmd::SetSetpointOffset, r8CryoFloatToBits(preset.setpointOffset), dummy)) != 0) return rc;
    if ((rc = sendCommand(R8CryoCmd::SetPCoef, r8CryoFloatToBits(preset.pCoef), dummy)) != 0) return rc;
    if ((rc = sendCommand(R8CryoCmd::SetICoef, r8CryoFloatToBits(preset.iCoef), dummy)) != 0) return rc;
    if ((rc = sendCommand(R8CryoCmd::SetDCoef, r8CryoFloatToBits(preset.dCoef), dummy)) != 0) return rc;
    if ((rc = sendCommand(R8CryoCmd::SetLowPowerMode, preset.lowPowerMode, dummy)) != 0) return rc;
    if ((rc = sendCommand(R8CryoCmd::SetCpuTemp, r8CryoFloatToBits(preset.targetCpuTemp), dummy)) != 0) return rc;
    if ((rc = sendCommand(R8CryoCmd::SetNtcCoef, r8CryoFloatToBits(preset.thermistorCoef), dummy)) != 0) return rc;
    if ((rc = sendCommand(R8CryoCmd::SetTempSensorMode, preset.tempSensorMode, dummy)) != 0) return rc;
    if ((rc = sendCommand(R8CryoCmd::SetPowerLevel, preset.powerLevel, dummy)) != 0) return rc;
    cachedLowPowerMode_ = preset.lowPowerMode;
    cachedTempSensorMode_ = preset.tempSensorMode;
    unregulated_ = true;
    return 0;
}

int R8CryoCoolerController::validateSettings(const R8CryoSettings &s, std::string &detailOut) {
    if (s.powerLevel > 255u) {
        detailOut = "PowerLevel out of range (0..255)";
        return -EINVAL;
    }
    if (s.lowPowerMode > 1u || s.tempSensorMode > 1u) {
        detailOut = "Mode selector out of range (0..1)";
        return -EINVAL;
    }
    if (!std::isfinite(s.setpointOffset) || !std::isfinite(s.pCoef) ||
        !std::isfinite(s.iCoef) || !std::isfinite(s.dCoef) ||
        !std::isfinite(s.targetCpuTemp) || !std::isfinite(s.thermistorCoef)) {
        detailOut = "Non-finite Cryo setting value";
        return -EINVAL;
    }
    detailOut.clear();
    return 0;
}

int R8CryoCoolerController::applySettings(const R8CryoSettings &s) {
    std::string why;
    int rc = validateSettings(s, why);
    if (rc != 0) return rc;
    if (!connected_) return -ENODEV;
    std::uint32_t dummy = 0;
    // Exact ELF intel_cryo_cooler::on_pushButton_clicked / initialize_cryo sequence:
    // program setpoint, PID, low-power mode, CPU temp, NTC coef, sensor mode BEFORE
    // energizing TEC with SetPowerLevel (0x1D) LAST.
    if ((rc = sendCommand(R8CryoCmd::SetSetpointOffset, r8CryoFloatToBits(s.setpointOffset), dummy)) != 0) return rc;
    if ((rc = sendCommand(R8CryoCmd::SetPCoef, r8CryoFloatToBits(s.pCoef), dummy)) != 0) return rc;
    if ((rc = sendCommand(R8CryoCmd::SetICoef, r8CryoFloatToBits(s.iCoef), dummy)) != 0) return rc;
    if ((rc = sendCommand(R8CryoCmd::SetDCoef, r8CryoFloatToBits(s.dCoef), dummy)) != 0) return rc;
    if ((rc = sendCommand(R8CryoCmd::SetLowPowerMode, s.lowPowerMode, dummy)) != 0) return rc;
    if ((rc = sendCommand(R8CryoCmd::SetCpuTemp, r8CryoFloatToBits(s.targetCpuTemp), dummy)) != 0) return rc;
    if ((rc = sendCommand(R8CryoCmd::SetNtcCoef, r8CryoFloatToBits(s.thermistorCoef), dummy)) != 0) return rc;
    if ((rc = sendCommand(R8CryoCmd::SetTempSensorMode, s.tempSensorMode, dummy)) != 0) return rc;
    if ((rc = sendCommand(R8CryoCmd::SetPowerLevel, s.powerLevel, dummy)) != 0) return rc;
    cachedLowPowerMode_ = s.lowPowerMode;
    cachedTempSensorMode_ = s.tempSensorMode;
    unregulated_ = false;
    return 0;
}

int R8CryoCoolerController::resetBoard() {
    std::uint32_t dummy = 0;
    return sendCommand(R8CryoCmd::ResetBoard, 1, dummy);
}

// ===========================================================================
// Body 3: dimm_rgb + DRAM_RGB (ENE Aura DRAM RGB)
// ===========================================================================
void r8DramRgbPackLedsRbg(const std::array<R8DramRgbLed, 8> &leds,
                          std::array<std::uint8_t, 24> &out) {
    for (std::size_t i = 0; i < 8; ++i) {
        out[i * 3 + 0] = leds[i].r;
        out[i * 3 + 1] = leds[i].b; // ENE Aura wire order: R, B, G!
        out[i * 3 + 2] = leds[i].g;
    }
}

R8DramRgbController::R8DramRgbController(R8SmbusI2cTransport *bus, R8Clock *clock,
                                         R8DramRgbPreambleMode preambleMode)
    : bus_(bus),
      clock_(clock),
      preambleMode_(preambleMode),
      animationActive_(false),
      activeMode_(R8DramRgbMode::Dark),
      activeTargetIndex_(-1),
      pulseStep_(255),
      pulseDirection_(-15),
      prngState_(0xA5A51234u) {
    baseColor_.r = 255;
    baseColor_.g = 0;
    baseColor_.b = 0;
}

R8DramRgbProbeResult R8DramRgbController::probeSlots() {
    R8DramRgbProbeResult res;
    slots_.clear();
    if (!bus_ || !clock_) {
        res.error = -ENODEV;
        res.boundary = "unsupported";
        res.dialogTitle = "Error";
        res.dialogMessage = "Not Supported!";
        return res;
    }

    std::uint8_t slotIdx = 0;
    for (std::uint8_t spd = 0xA0u; spd <= 0xAEu; spd = static_cast<std::uint8_t>(spd + 2u)) {
        R8BusStatus diag;
        const R8BusProbeStatus st = bus_->probeAddress(spd, &diag);
        if (st == R8BusProbeStatus::BusError) {
            slots_.clear();
            res.error = diag.error != 0 ? diag.error : -EIO;
            res.busFault = true;
            res.boundary = "bus_fault";
            return res;
        }
        if (st != R8BusProbeStatus::Hit) continue;

        const std::uint8_t rgbAddr = static_cast<std::uint8_t>(spd | 0x40u);
        if (bus_->writeWord(rgbAddr, 0x00u, 0xA180u) != 0) continue;
        if (clock_->delayUs(100) != 0) {
            slots_.clear();
            res.error = -ECANCELED;
            res.busFault = true;
            res.boundary = "bus_fault";
            return res;
        }
        const std::uint8_t sendCmd = 0x81u;
        if (bus_->writeBlock(rgbAddr, &sendCmd, 1, nullptr, 0) != 0) continue;
        if (clock_->delayUs(100) != 0) {
            slots_.clear();
            res.error = -ECANCELED;
            res.busFault = true;
            res.boundary = "bus_fault";
            return res;
        }
        std::uint8_t probeByte = 0;
        if (bus_->readByte(rgbAddr, 0x01u, probeByte) != 0) continue;

        R8DramRgbSlot slot;
        slot.slotIndex = slotIdx;
        slot.spdAddr = spd;
        slot.rgbAddr = rgbAddr;
        const std::uint8_t labelVal =
            (preambleMode_ == R8DramRgbPreambleMode::LegacySlotIndexQuirk) ? slotIdx : rgbAddr;
        slot.label = "Dimm " + formatHexByte(labelVal);
        slots_.push_back(slot);
        ++slotIdx;
    }

    if (slots_.empty()) {
        res.error = -ENODEV;
        res.boundary = "unsupported";
        res.dialogTitle = "Error";
        res.dialogMessage = "Not Supported!";
        return res;
    }

    res.error = 0;
    res.boundary = "ok";
    res.dimmSlots = slots_;
    return res;
}

std::vector<std::string> R8DramRgbController::targetLabels() const {
    std::vector<std::string> labels;
    labels.reserve(slots_.size() + 1u);
    for (std::size_t i = 0; i < slots_.size(); ++i) labels.push_back(slots_[i].label);
    labels.push_back("Synch");
    return labels;
}

int R8DramRgbController::sendPreamble(const R8DramRgbSlot &slot) {
    const std::uint8_t targetAddr =
        (preambleMode_ == R8DramRgbPreambleMode::LegacySlotIndexQuirk)
            ? slot.slotIndex
            : slot.rgbAddr;
    int rc = bus_->writeByte(targetAddr, 0x0Bu, 0x00u);
    if (rc != 0) return rc;
    const std::uint8_t sendCmd = 0x80u;
    return bus_->writeBlock(targetAddr, &sendCmd, 1, nullptr, 0);
}

int R8DramRgbController::clearLedRamAndEnableDirectMode(const R8DramRgbSlot &slot) {
    int rc = bus_->writeWord(slot.rgbAddr, 0x00u, 0x0081u);
    if (rc != 0) return rc;
    for (int i = 0; i < 24; ++i) {
        rc = bus_->writeByte(slot.rgbAddr, 0x01u, 0x00u);
        if (rc != 0) return rc;
    }
    rc = bus_->writeWord(slot.rgbAddr, 0x00u, 0x2080u);
    if (rc != 0) return rc;
    for (int i = 0; i < 16; ++i) {
        const std::uint8_t byteVal = (i == 0 || i == 15) ? 0x01u : 0x00u;
        rc = bus_->writeByte(slot.rgbAddr, 0x01u, byteVal);
        if (rc != 0) return rc;
    }
    return 0;
}

int R8DramRgbController::writeLedRamRbg(const R8DramRgbSlot &slot,
                                        const std::array<R8DramRgbLed, 8> &leds) {
    std::array<std::uint8_t, 24> packed;
    r8DramRgbPackLedsRbg(leds, packed);
    int rc = bus_->writeWord(slot.rgbAddr, 0x00u, 0x0081u);
    if (rc != 0) return rc;
    for (std::size_t i = 0; i < packed.size(); ++i) {
        rc = bus_->writeByte(slot.rgbAddr, 0x01u, packed[i]);
        if (rc != 0) return rc;
    }
    return 0;
}

int R8DramRgbController::applyDark(const R8DramRgbSlot &slot) {
    if (!bus_) return -ENODEV;
    int rc = sendPreamble(slot);
    if (rc != 0) return rc;
    rc = clearLedRamAndEnableDirectMode(slot);
    if (rc != 0) return rc;
    // Real ELF DRAM_RGB::set_dark (0x2437f0): emit second 0x0081 + 24-zero flush AFTER 0x2080.
    rc = bus_->writeWord(slot.rgbAddr, 0x00u, 0x0081u);
    if (rc != 0) return rc;
    for (int i = 0; i < 24; ++i) {
        rc = bus_->writeByte(slot.rgbAddr, 0x01u, 0x00u);
        if (rc != 0) return rc;
    }
    return 0;
}

int R8DramRgbController::applyStatic(const R8DramRgbSlot &slot, R8DramRgbLed color) {
    std::array<R8DramRgbLed, 8> strip;
    strip.fill(color);
    return applyLedArray(slot, strip, false);
}

int R8DramRgbController::applyLedArray(const R8DramRgbSlot &slot,
                                       const std::array<R8DramRgbLed, 8> &leds,
                                       bool continuationOnly) {
    if (!bus_) return -ENODEV;
    if (!continuationOnly) {
        int rc = sendPreamble(slot);
        if (rc != 0) return rc;
        rc = clearLedRamAndEnableDirectMode(slot);
        if (rc != 0) return rc;
    }
    return writeLedRamRbg(slot, leds);
}

std::uint8_t R8DramRgbController::nextRandByte() {
    std::uint32_t x = prngState_;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    prngState_ = x;
    return static_cast<std::uint8_t>(x & 0xFFu);
}

int R8DramRgbController::applyMode(int targetIndex, R8DramRgbMode mode, R8DramRgbLed color) {
    if (!bus_ || slots_.empty()) return -ENODEV;
    const bool synch = (targetIndex < 0 || static_cast<std::size_t>(targetIndex) >= slots_.size());
    stopAnimation();
    activeMode_ = mode;
    activeTargetIndex_ = synch ? -1 : targetIndex;
    baseColor_ = color;

    const std::size_t first = synch ? 0u : static_cast<std::size_t>(targetIndex);
    const std::size_t last = synch ? slots_.size() : (first + 1u);

    if (mode == R8DramRgbMode::Dark) {
        for (std::size_t i = first; i < last; ++i) {
            const int rc = applyDark(slots_[i]);
            if (rc != 0) return rc;
        }
        return 0;
    }
    if (mode == R8DramRgbMode::Static) {
        for (std::size_t i = first; i < last; ++i) {
            const int rc = applyStatic(slots_[i], color);
            if (rc != 0) return rc;
        }
        return 0;
    }
    if (mode == R8DramRgbMode::StaticPulsate) {
        pulseStep_ = 255;
        pulseDirection_ = -15;
        std::array<R8DramRgbLed, 8> strip;
        strip.fill(color);
        for (std::size_t i = first; i < last; ++i) {
            const int rc = applyLedArray(slots_[i], strip, false);
            if (rc != 0) return rc;
        }
        animationActive_ = true;
        return 0;
    }
    for (std::size_t k = 0; k < 8; ++k) {
        runningStrip_[k].r = nextRandByte();
        runningStrip_[k].g = nextRandByte();
        runningStrip_[k].b = nextRandByte();
    }
    for (std::size_t i = first; i < last; ++i) {
        const int rc = applyLedArray(slots_[i], runningStrip_, false);
        if (rc != 0) return rc;
    }
    animationActive_ = true;
    return 0;
}

int R8DramRgbController::stepAnimation() {
    if (!animationActive_ || !bus_ || slots_.empty()) return 0;
    const bool synch = (activeTargetIndex_ < 0 ||
                        static_cast<std::size_t>(activeTargetIndex_) >= slots_.size());
    const std::size_t first = synch ? 0u : static_cast<std::size_t>(activeTargetIndex_);
    const std::size_t last = synch ? slots_.size() : (first + 1u);

    std::array<R8DramRgbLed, 8> frame;
    if (activeMode_ == R8DramRgbMode::StaticPulsate) {
        pulseStep_ += pulseDirection_;
        if (pulseStep_ <= 0) {
            pulseStep_ = 0;
            pulseDirection_ = 15;
        } else if (pulseStep_ >= 255) {
            pulseStep_ = 255;
            pulseDirection_ = -15;
        }
        R8DramRgbLed scaled;
        scaled.r = static_cast<std::uint8_t>((static_cast<int>(baseColor_.r) * pulseStep_) / 255);
        scaled.g = static_cast<std::uint8_t>((static_cast<int>(baseColor_.g) * pulseStep_) / 255);
        scaled.b = static_cast<std::uint8_t>((static_cast<int>(baseColor_.b) * pulseStep_) / 255);
        frame.fill(scaled);
    } else if (activeMode_ == R8DramRgbMode::RunningRandom) {
        for (std::size_t k = 7; k > 0; --k) runningStrip_[k] = runningStrip_[k - 1];
        runningStrip_[0].r = nextRandByte();
        runningStrip_[0].g = nextRandByte();
        runningStrip_[0].b = nextRandByte();
        frame = runningStrip_;
    } else {
        stopAnimation();
        return 0;
    }

    for (std::size_t i = first; i < last; ++i) {
        const int rc = applyLedArray(slots_[i], frame, true);
        if (rc != 0) {
            stopAnimation();
            return rc;
        }
    }
    return 0;
}

void R8DramRgbController::stopAnimation() {
    animationActive_ = false;
}

// ===========================================================================
// Body 4: serial_mon + usb_recorder + svi_decoder (Serial Mon)
// ===========================================================================
namespace {

std::uint8_t mirrorBits8(std::uint8_t v, int bits) {
    unsigned out = 0u;
    unsigned cur = static_cast<unsigned>(v);
    for (int i = 0; i < bits; ++i) {
        out = (out << 1u) | (cur & 1u);
        cur >>= 1u;
    }
    return static_cast<std::uint8_t>(out & 0xFFu);
}

std::uint16_t mirrorBits16(std::uint16_t v, int bits) {
    unsigned out = 0u;
    unsigned cur = static_cast<unsigned>(v);
    for (int i = 0; i < bits; ++i) {
        out = (out << 1u) | (cur & 1u);
        cur >>= 1u;
    }
    return static_cast<std::uint16_t>(out & 0xFFFFu);
}

bool isWhitespaceOnly(const std::string &s) {
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char ch = s[i];
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') return false;
    }
    return true;
}

} // namespace

const char *r8Svi3RegisterName(std::uint8_t regIndex) {
    switch (regIndex) {
    case 0x01u: return "SVI3 Ver";
    case 0x02u: return "Type ID";
    case 0x03u: return "Model ID";
    case 0x04u: return "10bit Tel";
    case 0x05u: return "16bit Tel";
    case 0x06u: return "CRC EN";
    case 0x07u: return "VID";
    case 0x08u: return "VID Default";
    case 0x09u: return "VIN Scale";
    case 0x0Au: return "Max VOUT";
    case 0x10u: return "Fault Status";
    case 0x11u: return "Nack Satus";
    case 0x20u: return "DECAY_CONDITION";
    case 0x21u: return "LL_ADJUST";
    case 0x22u: return "VOUT_OFFSET";
    case 0x23u: return "VID_MAX";
    case 0x24u: return "VID_MIN";
    case 0x25u: return "TEN_BIT_TEL_EN";
    case 0x26u: return "SIXTEEN_BIT_TEL_EN";
    case 0x27u: return "OCP_THRESH";
    case 0x28u: return "OCP_WARN_THRESH";
    case 0x29u: return "OCP_WARN_MIN_PULSE";
    case 0x2Au: return "VRHOT_THRESH";
    case 0x2Bu: return "OTP_THRESH";
    case 0x2Cu: return "OVP_REF";
    case 0x2Du: return "PHASE_SHED_1";
    case 0x40u: return "DEBUG_ENABLED";
    case 0x41u: return "DEBUG_TEMP1_OVERRIDE";
    case 0x42u: return "DEBUG_VOUT_OVERRIDE";
    case 0x43u: return "DEBUG_VOUT_OVERRIDE";
    case 0x44u: return "DEBUG_IOUT_OVERRIDE";
    case 0x45u: return "DEBUG_IOUT_OVERRIDE";
    case 0x46u: return "DEBUG_OUTPUT_OVERRIDE";
    case 0x50u: return "GEN_PURPOSE_0";
    case 0x51u: return "GEN_PURPOSE_1";
    case 0x52u: return "GEN_PURPOSE_2";
    case 0x53u: return "GEN_PURPOSE_3";
    case 0x54u: return "GEN_PURPOSE_4";
    case 0x55u: return "GEN_PURPOSE_5";
    case 0x56u: return "GEN_PURPOSE_6";
    case 0x57u: return "GEN_PURPOSE_7";
    default: return "";
    }
}

R8SerialSviResult r8DecodeSviCsv(const std::string &decodeCsvContent) {
    R8SerialSviResult res;
    if (decodeCsvContent.empty() || decodeCsvContent.find('\0') != std::string::npos) {
        res.error = -ENODATA;
        return res;
    }

    std::vector<int> samples;
    std::istringstream iss(decodeCsvContent);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::size_t start = 0;
        while (start < line.size()) {
            std::size_t comma = line.find(',', start);
            if (comma == std::string::npos) comma = line.size();
            const std::string token = line.substr(start, comma - start);
            if (!isWhitespaceOnly(token)) {
                int val = 0;
                if (!parseStrictInt(token, val)) {
                    res.error = -ENODATA;
                    return res;
                }
                samples.push_back(val);
            }
            start = (comma < line.size()) ? (comma + 1u) : line.size();
        }
    }

    if (samples.empty()) {
        res.error = -ENODATA;
        return res;
    }

    std::ostringstream dbg;
    std::ostringstream csv;
    dbg << "SVI Decode Samples: " << samples.size() << "\n";

    auto emitEvent = [&](const std::string &msg) {
        dbg << msg << "\n";
        csv << msg << ",\n";
    };

    enum class Svi3Phase {
        Idle,
        CmdByte,
        WritePayload,
        ReadPayload,
        VidPayload,
        Crc,
        EndPacket,
        WaitSlaveAck,
        ReadAckStatus,
        TelemetryWait,
        SlaveEnumWaitStart,
        SlaveEnumCount
    };

    Svi3Phase phase = Svi3Phase::Idle;
    bool sawStartLow = false;
    int idleHighCount = 0;

    int bitIdx = 0;
    std::uint8_t rawCmd = 0;
    std::uint8_t rawReg = 0;
    std::uint8_t rawData = 0;
    std::uint16_t rawVid = 0;
    std::uint8_t rawCrc = 0;
    std::uint8_t rawEnd = 0;
    std::uint8_t rawAck = 0;

    bool pendingSlaveEnum = false;
    bool pendingTelemetry = false;
    bool isTelemetryAck = false;
    int ackZeroCount = 0;
    int ackWaitCount = 0;
    int teleWaitCount = 0;
    bool sawEnumZero = false;
    int slaveCount = 0;
    bool hasActivePacket = false;
    R8SviDecodedPacket curPkt;

    auto resetFsm = [&]() {
        phase = Svi3Phase::Idle;
        sawStartLow = false;
        idleHighCount = 0;
        bitIdx = 0;
        rawCmd = 0;
        rawReg = 0;
        rawData = 0;
        rawVid = 0;
        rawCrc = 0;
        rawEnd = 0;
        rawAck = 0;
        pendingSlaveEnum = false;
        pendingTelemetry = false;
        isTelemetryAck = false;
        ackZeroCount = 0;
        ackWaitCount = 0;
        teleWaitCount = 0;
        sawEnumZero = false;
        slaveCount = 0;
        hasActivePacket = false;
        curPkt = R8SviDecodedPacket();
    };

    // Exact ELF 3-wire mapping (svi_decoder::decode, 0x4f45d2..0x4f466b):
    // bit 2 = SVC (clock), bit 0 = SVD (data), bit 1 = SVT (telemetry / slave ack).
    std::uint32_t prevSvc = (static_cast<std::uint32_t>(samples[0]) >> 2u) & 1u;

    for (std::size_t i = 0; i < samples.size(); ++i) {
        const std::uint32_t u = static_cast<std::uint32_t>(samples[i]);
        const std::uint32_t svc = (u >> 2u) & 1u;
        const std::uint32_t svd = u & 1u;
        const std::uint32_t svt = (u >> 1u) & 1u;
        const bool rising = (prevSvc == 0u && svc == 1u);

        // 501-cycle (0x1f5) all-high bus idle reset.
        if (svc == 1u && svd == 1u && svt == 1u) {
            ++idleHighCount;
            if (idleHighCount >= 501) {
                resetFsm();
                prevSvc = svc;
                continue;
            }
        } else {
            idleHighCount = 0;
        }

        if (!rising) {
            prevSvc = svc;
            continue;
        }

        switch (phase) {
        case Svi3Phase::Idle:
            if (svd == 0u) {
                sawStartLow = true;
            } else if (sawStartLow && svd == 1u) {
                emitEvent("Start bit");
                sawStartLow = false;
                curPkt = R8SviDecodedPacket();
                hasActivePacket = true;
                rawCmd = 0;
                rawReg = 0;
                rawData = 0;
                rawVid = 0;
                rawCrc = 0;
                rawEnd = 0;
                rawAck = 0;
                pendingSlaveEnum = false;
                pendingTelemetry = false;
                isTelemetryAck = false;
                bitIdx = 0;
                phase = Svi3Phase::CmdByte;
            }
            break;

        case Svi3Phase::CmdByte:
            rawCmd = static_cast<std::uint8_t>(
                static_cast<unsigned>(rawCmd) | (static_cast<unsigned>(svd) << static_cast<unsigned>(bitIdx)));
            if (bitIdx < 7) {
                ++bitIdx;
                break;
            }
            bitIdx = 0;
            if ((rawCmd & 1u) != 0u) {
                // IS_VID_CMD: 6-bit address at bits [6:1], MSB of 9-bit VID at bit 7
                const std::uint8_t addr = mirrorBits8(static_cast<std::uint8_t>((rawCmd >> 1u) & 0x3Fu), 6);
                curPkt.cmdType = "VID Cmd";
                curPkt.address = addr;
                emitEvent("VID Cmd : Address :0x" + formatHexByte(addr));
                rawVid = static_cast<std::uint16_t>((rawCmd >> 7u) & 1u);
                bitIdx = 1;
                phase = Svi3Phase::VidPayload;
            } else if (((rawCmd >> 1u) & 1u) != 0u) {
                // IS_ADR_SEL: 6-bit address at bits [7:2]
                const std::uint8_t addr = mirrorBits8(static_cast<std::uint8_t>((rawCmd >> 2u) & 0x3Fu), 6);
                curPkt.cmdType = "ADR_SEL";
                curPkt.address = addr;
                curPkt.summary = "ADR_SEL : Address :0x" + formatHexByte(addr);
                emitEvent(curPkt.summary);
                phase = Svi3Phase::Crc;
            } else {
                const std::uint8_t cmdTypeCode =
                    mirrorBits8(static_cast<std::uint8_t>((rawCmd >> 2u) & 0x07u), 3);
                if (cmdTypeCode == 2u) {
                    curPkt.cmdType = "Write Cmd";
                    emitEvent("Write Cmd");
                    phase = Svi3Phase::WritePayload;
                } else if (cmdTypeCode == 3u) {
                    curPkt.cmdType = "Read Cmd";
                    emitEvent("Read Cmd");
                    phase = Svi3Phase::ReadPayload;
                } else {
                    const std::uint8_t cmdVal =
                        mirrorBits8(static_cast<std::uint8_t>((rawCmd >> 5u) & 0x07u), 3);
                    curPkt.data = cmdVal;
                    if (cmdTypeCode == 7u) {
                        curPkt.cmdType = "Global Command";
                        emitEvent("Global Command");
                        std::string desc;
                        switch (cmdVal) {
                        case 0u:
                            desc = "Initialization";
                            pendingSlaveEnum = true;
                            break;
                        case 1u:
                            desc = "Telemetry Request";
                            pendingTelemetry = true;
                            break;
                        case 2u:
                            desc = "Enable CRC Verification";
                            break;
                        case 3u:
                            desc = "Disable CRC Verification";
                            break;
                        case 6u:
                            desc = "Return VID/PSI to Default";
                            break;
                        case 7u:
                            desc = "Return All SVI3 Registers to Default";
                            break;
                        default:
                            desc = "Unknown Cmd Value: 0x" + formatHexByte(cmdVal);
                            break;
                        }
                        emitEvent(desc);
                        curPkt.summary = "Global Command: " + desc;
                    } else {
                        curPkt.cmdType = "Unknown Cmd";
                        if (cmdTypeCode != 1u) {
                            emitEvent("Unknown Cmd Type: 0x" + formatHexByte(cmdTypeCode));
                        }
                        emitEvent("Cmd Value: 0x" + formatHexByte(cmdVal));
                        curPkt.summary = "Unknown Cmd Type: 0x" + formatHexByte(cmdTypeCode) +
                                         " , Cmd Value: 0x" + formatHexByte(cmdVal);
                    }
                    phase = Svi3Phase::Crc;
                }
            }
            break;

        case Svi3Phase::WritePayload:
            if (bitIdx < 8) {
                rawReg = static_cast<std::uint8_t>(
                    static_cast<unsigned>(rawReg) | (static_cast<unsigned>(svd) << static_cast<unsigned>(bitIdx)));
                ++bitIdx;
            } else {
                rawData = static_cast<std::uint8_t>(
                    static_cast<unsigned>(rawData) |
                    (static_cast<unsigned>(svd) << static_cast<unsigned>(bitIdx - 8)));
                if (bitIdx < 15) {
                    ++bitIdx;
                } else {
                    curPkt.regIndex = mirrorBits8(rawReg, 8);
                    curPkt.data = mirrorBits8(rawData, 8);
                    curPkt.regName = r8Svi3RegisterName(curPkt.regIndex);
                    curPkt.summary = "Reg Indx: 0x" + formatHexByte(curPkt.regIndex) +
                                     " , Data : 0x" + formatHexByte(curPkt.data);
                    emitEvent(curPkt.summary);
                    if (!curPkt.regName.empty()) {
                        emitEvent(curPkt.regName);
                    }
                    bitIdx = 0;
                    phase = Svi3Phase::Crc;
                }
            }
            break;

        case Svi3Phase::ReadPayload:
            rawReg = static_cast<std::uint8_t>(
                static_cast<unsigned>(rawReg) | (static_cast<unsigned>(svd) << static_cast<unsigned>(bitIdx)));
            if (bitIdx < 7) {
                ++bitIdx;
            } else {
                curPkt.regIndex = mirrorBits8(rawReg, 8);
                curPkt.regName = r8Svi3RegisterName(curPkt.regIndex);
                curPkt.summary = "Reg Indx: 0x" + formatHexByte(curPkt.regIndex);
                emitEvent(curPkt.summary);
                if (!curPkt.regName.empty()) {
                    emitEvent(curPkt.regName);
                }
                bitIdx = 0;
                phase = Svi3Phase::Crc;
            }
            break;

        case Svi3Phase::VidPayload:
            rawVid = static_cast<std::uint16_t>(
                static_cast<unsigned>(rawVid) | (static_cast<unsigned>(svd) << static_cast<unsigned>(bitIdx)));
            if (bitIdx < 8) {
                ++bitIdx;
            } else {
                // Full 9-bit VID (0..511), fixing ELF mirror_word 8-bit truncation.
                curPkt.vid = mirrorBits16(rawVid, 9);
                const std::string vLine = "Voltage: " + std::to_string(curPkt.vid);
                emitEvent(vLine);
                curPkt.summary = "VID Cmd : Address :0x" + formatHexByte(curPkt.address) +
                                 " , " + vLine;
                bitIdx = 0;
                phase = Svi3Phase::Crc;
            }
            break;

        case Svi3Phase::Crc:
            rawCrc = static_cast<std::uint8_t>(
                static_cast<unsigned>(rawCrc) | (static_cast<unsigned>(svd) << static_cast<unsigned>(bitIdx)));
            if (bitIdx < 2) {
                ++bitIdx;
            } else {
                curPkt.crc = mirrorBits8(rawCrc, 3);
                emitEvent("CRC: 0x" + formatHexByte(curPkt.crc));
                bitIdx = 0;
                phase = Svi3Phase::EndPacket;
            }
            break;

        case Svi3Phase::EndPacket:
            rawEnd = static_cast<std::uint8_t>(
                static_cast<unsigned>(rawEnd) | (static_cast<unsigned>(svd) << static_cast<unsigned>(bitIdx)));
            if (bitIdx < 1) {
                ++bitIdx;
            } else {
                curPkt.endPacket = mirrorBits8(rawEnd, 2);
                emitEvent("Endpacket: 0x" + formatHexByte(curPkt.endPacket));
                res.packets.push_back(curPkt);
                hasActivePacket = true;
                bitIdx = 0;
                if (pendingSlaveEnum) {
                    sawEnumZero = false;
                    slaveCount = 0;
                    phase = Svi3Phase::SlaveEnumWaitStart;
                } else {
                    isTelemetryAck = pendingTelemetry;
                    ackZeroCount = 0;
                    ackWaitCount = 0;
                    phase = Svi3Phase::WaitSlaveAck;
                }
            }
            break;

        case Svi3Phase::WaitSlaveAck:
            if (svt == 0u) {
                if (ackWaitCount > 50000) {
                    emitEvent("Ack Timeout");
                    if (hasActivePacket && !res.packets.empty()) {
                        res.packets.back().slaveAck = false;
                        res.packets.back().ackStatus = "Ack Timeout";
                    }
                    hasActivePacket = false;
                    sawStartLow = false;
                    phase = Svi3Phase::Idle;
                } else {
                    ++ackZeroCount;
                    if (ackZeroCount == 2) {
                        emitEvent("Slave Ack");
                        if (hasActivePacket && !res.packets.empty()) {
                            res.packets.back().slaveAck = true;
                        }
                        ackZeroCount = 0;
                        ackWaitCount = 0;
                        rawAck = 0;
                        bitIdx = 0;
                        phase = Svi3Phase::ReadAckStatus;
                    }
                }
            } else {
                ackZeroCount = 0;
                ++ackWaitCount;
                if (ackWaitCount > 50000) {
                    emitEvent("Ack Timeout");
                    if (hasActivePacket && !res.packets.empty()) {
                        res.packets.back().slaveAck = false;
                        res.packets.back().ackStatus = "Ack Timeout";
                    }
                    hasActivePacket = false;
                    ackWaitCount = 0;
                    sawStartLow = false;
                    phase = Svi3Phase::Idle;
                }
            }
            break;

        case Svi3Phase::ReadAckStatus:
            rawAck = static_cast<std::uint8_t>(
                static_cast<unsigned>(rawAck) | (static_cast<unsigned>(svt) << static_cast<unsigned>(bitIdx)));
            if (bitIdx < 1) {
                ++bitIdx;
            } else {
                const std::uint8_t ackCode = mirrorBits8(rawAck, 2);
                const char *ackStr = "";
                bool ackOk = false;
                switch (ackCode) {
                case 0u: ackStr = "Incomplete Ack"; ackOk = false; break;
                case 1u: ackStr = "Completed Ack"; ackOk = true; break;
                case 2u: ackStr = "Nack Invalid Cmd"; ackOk = false; break;
                case 3u: ackStr = "Nack Comm Error"; ackOk = false; break;
                default: break;
                }
                if (ackStr[0] != '\0') emitEvent(ackStr);
                if (hasActivePacket && !res.packets.empty()) {
                    res.packets.back().slaveAck = ackOk;
                    res.packets.back().ackStatus = ackStr;
                }
                bitIdx = 0;
                if (isTelemetryAck && ackCode == 1u) {
                    teleWaitCount = 0;
                    phase = Svi3Phase::TelemetryWait;
                } else {
                    hasActivePacket = false;
                    sawStartLow = false;
                    phase = Svi3Phase::Idle;
                }
            }
            break;

        case Svi3Phase::TelemetryWait:
            ++teleWaitCount;
            if (teleWaitCount == 9 && svt == 0u) {
                hasActivePacket = false;
                sawStartLow = false;
                phase = Svi3Phase::Idle;
            } else if (teleWaitCount > 8) {
                emitEvent("TELE_TIMEOUT");
                if (hasActivePacket && !res.packets.empty()) {
                    res.packets.back().ackStatus = "TELE_TIMEOUT";
                }
                hasActivePacket = false;
                sawStartLow = false;
                phase = Svi3Phase::Idle;
            }
            break;

        case Svi3Phase::SlaveEnumWaitStart:
            if (svt == 0u) {
                sawEnumZero = true;
            } else if (sawEnumZero && svt == 1u) {
                emitEvent("SLAVE_START_PACKET");
                slaveCount = 0;
                phase = Svi3Phase::SlaveEnumCount;
            }
            break;

        case Svi3Phase::SlaveEnumCount:
            if (svt == 0u) {
                ++slaveCount;
            } else {
                const std::string sMsg = "Number of Slaves " + std::to_string(slaveCount);
                emitEvent(sMsg);
                if (hasActivePacket && !res.packets.empty()) {
                    res.packets.back().data = static_cast<std::uint8_t>(slaveCount & 0xFF);
                    res.packets.back().summary = sMsg;
                }
                hasActivePacket = false;
                sawStartLow = false;
                phase = Svi3Phase::Idle;
            }
            break;
        }

        prevSvc = svc;
    }

    res.error = 0;
    res.debugMessageTxt = dbg.str();
    res.sviResultsCsv = csv.str();
    res.dialogTitle = "Apply";
    res.dialogMessage = "svi_d Saved!";
    return res;
}

R8SerialSlewResult r8DecodeSlewRateBytes(const std::vector<std::uint8_t> &rawBytes,
                                        bool dropTrailingWord) {
    R8SerialSlewResult res;
    res.plotTitle = "Slew Rate";
    res.xAxisLabel = "Time in ns";
    res.yAxisLabel = "Voltage";

    const std::size_t minBytes = dropTrailingWord ? 4u : 2u;
    if (rawBytes.size() < minBytes) {
        res.error = -ENODATA;
        res.detail = dropTrailingWord
                         ? "Insufficient slew-rate samples (< 4 bytes with trailing word)"
                         : "Insufficient slew-rate samples (< 2 bytes)";
        return res;
    }

    const std::size_t usableBytes = dropTrailingWord ? (rawBytes.size() - 2u) : rawBytes.size();
    const std::size_t pairCount = usableBytes / 2u;
    res.samples.reserve(pairCount);
    double timeNs = 0.0;
    for (std::size_t i = 0; i < pairCount; ++i) {
        timeNs += R8SerialSlewStepNs;
        const std::uint16_t lo = rawBytes[i * 2u];
        const std::uint16_t hi = rawBytes[i * 2u + 1u];
        const std::uint16_t val16 = static_cast<std::uint16_t>(
            static_cast<unsigned>(lo) | (static_cast<unsigned>(hi) << 8u));
        R8SlewRateSample pt;
        pt.timeNs = timeNs;
        pt.rawCode = static_cast<double>(val16);
        res.samples.push_back(pt);
    }

    res.error = 0;
    return res;
}

R8SerialMonController::R8SerialMonController(R8SerialTransport *transport)
    : transport_(transport),
      activePortIndex_(0xFFu),
      txBaud_(2000000u),
      rxBaud_(8000000u),
      paused_(false) {}

R8SerialMonController::~R8SerialMonController() {
    shutdown();
}

int R8SerialMonController::initialize() {
    ports_.clear();
    activePortIndex_ = 0xFFu;
    if (!transport_) return 0;
    ports_ = transport_->enumeratePorts();
    if (ports_.empty()) {
        return 0;
    }
    activePortIndex_ = 0;
    return reconfigureActivePort();
}

void R8SerialMonController::shutdown() {
    if (transport_ && activePortIndex_ != 0xFFu) {
        transport_->closePort();
    }
    activePortIndex_ = 0xFFu;
}

int R8SerialMonController::reconfigureActivePort() {
    if (!transport_ || activePortIndex_ == 0xFFu || activePortIndex_ >= ports_.size()) {
        return 0;
    }
    return transport_->openPort(ports_[activePortIndex_], txBaud_, rxBaud_);
}

int R8SerialMonController::selectPort(int index) {
    if (index < 0 || static_cast<std::size_t>(index) >= ports_.size()) {
        activePortIndex_ = 0xFFu;
        return -EINVAL;
    }
    activePortIndex_ = static_cast<std::uint8_t>(index);
    return reconfigureActivePort();
}

int R8SerialMonController::setTxBaudText(const std::string &text) {
    std::uint32_t v = 0;
    if (!parseStrictUint32(text, v) || v == 0u) return -EINVAL;
    txBaud_ = v;
    return reconfigureActivePort();
}

int R8SerialMonController::setRxBaudText(const std::string &text) {
    std::uint32_t v = 0;
    if (!parseStrictUint32(text, v) || v == 0u) return -EINVAL;
    rxBaud_ = v;
    return reconfigureActivePort();
}

int R8SerialMonController::sendText(const std::string &text) {
    if (paused_ || !transport_ || activePortIndex_ == 0xFFu) return -ENODEV;
    if (text.empty()) return 0;
    return transport_->writeBytes(reinterpret_cast<const std::uint8_t *>(text.data()), text.size());
}

int R8SerialMonController::pollReceive() {
    if (paused_ || !transport_ || activePortIndex_ == 0xFFu) return 0;
    std::vector<std::uint8_t> rx;
    const int rc = transport_->readAvailable(rx);
    if (rc != 0) return rc;
    if (!rx.empty()) {
        logText_.append(reinterpret_cast<const char *>(rx.data()), rx.size());
    }
    return 0;
}

std::string R8SerialMonController::buildSaveLogContent(std::string &dialogMessageOut) const {
    dialogMessageOut = "log.txt Saved!";
    return logText_;
}

R8SerialRecordResult R8SerialMonController::runRecord(std::size_t packSize) {
    R8SerialRecordResult res;
    if (!transport_) {
        res.error = -ENODEV;
        return res;
    }
    std::vector<std::uint8_t> captured;
    res.error = transport_->captureBound(packSize, captured);
    if (res.error != 0) return res;

    std::ostringstream oss;
    for (std::size_t i = 0; i < captured.size(); ++i) {
        oss << static_cast<unsigned>(captured[i]) << ",\n";
    }
    res.sampleCount = captured.size();
    res.recordCsv = oss.str();
    res.dialogTitle = "Apply";
    res.dialogMessage = "record.csv Saved!";
    return res;
}

R8SerialSviResult R8SerialMonController::runSviDecode(const std::string &decodeCsvContent) const {
    return r8DecodeSviCsv(decodeCsvContent);
}

R8SerialSlewResult R8SerialMonController::runSlewRate(std::size_t packSize) {
    R8SerialSlewResult res;
    res.plotTitle = "Slew Rate";
    res.xAxisLabel = "Time in ns";
    res.yAxisLabel = "Voltage";
    if (!transport_) {
        res.error = -ENODEV;
        res.detail = "No serial transport";
        return res;
    }
    std::vector<std::uint8_t> captured;
    const int rc = transport_->captureBound(packSize, captured);
    if (rc != 0) {
        res.error = rc;
        res.detail = "Serial capture failed";
        return res;
    }
    return r8DecodeSlewRateBytes(captured);
}

// ===========================================================================
// Body 5: whea_monitor (WHEA Monitor)
// ===========================================================================
bool r8WheaParseSystemTime(const std::string &line, R8WheaTimestamp &out) {
    out = R8WheaTimestamp();
    const std::string key = "SystemTime='";
    const std::size_t pos = line.find(key);
    if (pos == std::string::npos) return false;
    const std::size_t valStart = pos + key.size();
    const std::size_t tPos = line.find('T', valStart);
    if (tPos == std::string::npos) return false;
    std::size_t zPos = line.find('Z', tPos + 1u);
    if (zPos == std::string::npos) zPos = line.find('\'', tPos + 1u);
    if (zPos == std::string::npos || zPos <= tPos + 1u) return false;

    const std::string datePart = line.substr(valStart, tPos - valStart);
    const std::string timePart = line.substr(tPos + 1u, zPos - (tPos + 1u));
    if (datePart.size() != 10u || datePart[4] != '-' || datePart[7] != '-') return false;
    if (timePart.size() < 8u || timePart[2] != ':' || timePart[5] != ':') return false;

    int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0;
    double sc = 0.0;
    if (!parseStrictInt(datePart.substr(0, 4), yr) ||
        !parseStrictInt(datePart.substr(5, 2), mo) ||
        !parseStrictInt(datePart.substr(8, 2), dy) ||
        !parseStrictInt(timePart.substr(0, 2), hr) ||
        !parseStrictInt(timePart.substr(3, 2), mn) ||
        !parseStrictDouble(timePart.substr(6), sc)) {
        return false;
    }
    if (mo < 1 || mo > 12 || dy < 1 || dy > 31 ||
        hr < 0 || hr > 23 || mn < 0 || mn > 59 || sc < 0.0 || sc >= 60.0) {
        return false;
    }

    out.valid = true;
    out.year = yr;
    out.month = mo;
    out.day = dy;
    out.hour = hr;
    out.minute = mn;
    out.second = sc;
    out.dateStr = datePart;
    out.timeStr = timePart;
    return true;
}

bool r8WheaIsAfter(const R8WheaTimestamp &a, const R8WheaTimestamp &b) {
    if (!a.valid || !b.valid) return false;
    if (a.year != b.year) return a.year > b.year;
    if (a.month != b.month) return a.month > b.month;
    if (a.day != b.day) return a.day > b.day;
    if (a.hour != b.hour) return a.hour > b.hour;
    if (a.minute != b.minute) return a.minute > b.minute;
    return a.second > b.second;
}

bool r8WheaIsAfterOrEqual(const R8WheaTimestamp &a, const R8WheaTimestamp &b) {
    if (!a.valid || !b.valid) return false;
    if (a.year != b.year) return a.year > b.year;
    if (a.month != b.month) return a.month > b.month;
    if (a.day != b.day) return a.day > b.day;
    if (a.hour != b.hour) return a.hour > b.hour;
    if (a.minute != b.minute) return a.minute > b.minute;
    return a.second >= b.second;
}

namespace {

bool extractEventId(const std::string &line, int &eventIdOut) {
    const std::size_t tag = line.find("<EventID");
    if (tag == std::string::npos) return false;
    const std::size_t gt = line.find('>', tag);
    if (gt == std::string::npos) return false;
    const std::size_t close = line.find("</EventID>", gt + 1u);
    if (close == std::string::npos) return false;
    return parseStrictInt(line.substr(gt + 1u, close - (gt + 1u)), eventIdOut);
}

bool extractApicId(const std::string &line, std::uint32_t &apicOut) {
    const std::string key = "'ApicId'>";
    const std::size_t pos = line.find(key);
    if (pos == std::string::npos) return false;
    const std::size_t start = pos + key.size();
    const std::size_t lt = line.find('<', start);
    if (lt == std::string::npos || lt <= start) return false;
    return parseStrictUint32(line.substr(start, lt - start), apicOut);
}

bool extractProcessId(const std::string &line, std::uint32_t &pidOut) {
    const std::string key = "Execution ProcessID";
    const std::size_t pos = line.find(key);
    if (pos == std::string::npos) return false;
    std::size_t p = pos + key.size();
    while (p < line.size() && (line[p] == '=' || line[p] == '\'' || line[p] == '"' || line[p] == ' ')) ++p;
    std::size_t end = p;
    while (end < line.size() && std::isdigit(static_cast<unsigned char>(line[end]))) ++end;
    if (end <= p) return false;
    return parseStrictUint32(line.substr(p, end - p), pidOut);
}

std::string formatWheaReportText(const R8WheaReport &rep) {
    std::ostringstream oss;
    oss << "Total WHEA Errors this boot: " << rep.totalRecentBootErrors << "\n";
    oss << "=================================\n";
    oss << "Recent Boot WHEA Loggers:\n";
    for (std::size_t i = 0; i < rep.recentBoot.size(); ++i) {
        const auto &e = rep.recentBoot[i];
        oss << e.timestamp.dateStr << " " << e.timestamp.timeStr
            << " | ApicId: " << e.apicId
            << " | Thread: " << e.threadId
            << " | Process: " << e.processName << "\n";
    }
    oss << "=================================\n";
    oss << "Previous Boot WHEA Loggers: \n";
    for (std::size_t i = 0; i < rep.previousBoot.size(); ++i) {
        const auto &e = rep.previousBoot[i];
        oss << e.timestamp.dateStr << " " << e.timestamp.timeStr
            << " | ApicId: " << e.apicId
            << " | Thread: " << e.threadId
            << " | Process: " << e.processName << "\n";
    }
    return oss.str();
}

constexpr std::size_t kMaxRasRecentEvents = 32u;
constexpr std::size_t kMaxRasOpenApeiBlocks = 8u;
constexpr std::size_t kMaxRasDimmLabels = 64u;
constexpr std::size_t kMaxRasRawLineLen = 320u;

std::string rasTrimAscii(const std::string &s) {
    const std::size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string();
    const std::size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1u);
}

std::string rasToLowerAscii(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(s[i]))));
    }
    return out;
}

bool rasStartsWithIgnoreCase(const std::string &s, const char *prefix) {
    const std::size_t n = std::strlen(prefix);
    if (s.size() < n) return false;
    for (std::size_t i = 0; i < n; ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

bool rasParseStrictUint64(const std::string &s, std::uint64_t &out) {
    out = 0u;
    if (s.empty()) return false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(s[i]))) return false;
    }
    char *ep = nullptr;
    errno = 0;
    const unsigned long long v = std::strtoull(s.c_str(), &ep, 10);
    if (errno != 0 || ep != s.c_str() + s.size()) return false;
    out = static_cast<std::uint64_t>(v);
    return true;
}

bool rasParseHexUint64(const std::string &s, std::uint64_t &out) {
    out = 0u;
    std::size_t pos = 0u;
    if (s.size() >= 2u && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) pos = 2u;
    if (pos >= s.size()) return false;
    for (std::size_t i = pos; i < s.size(); ++i) {
        if (!std::isxdigit(static_cast<unsigned char>(s[i]))) return false;
    }
    char *ep = nullptr;
    errno = 0;
    const unsigned long long v = std::strtoull(s.c_str() + pos, &ep, 16);
    if (errno != 0 || ep != s.c_str() + s.size()) return false;
    out = static_cast<std::uint64_t>(v);
    return true;
}

std::uint64_t rasSatAdd(std::uint64_t a, std::uint64_t b) {
    const std::uint64_t mx = std::numeric_limits<std::uint64_t>::max();
    return (a > mx - b) ? mx : (a + b);
}

std::string rasCapRawLine(const std::string &s) {
    std::string out;
    const std::size_t limit = std::min<std::size_t>(s.size(), kMaxRasRawLineLen);
    out.reserve(limit);
    for (std::size_t i = 0; i < limit; ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == '\r' || c == '\n') break;
        if (c == '\t') {
            out.push_back(' ');
        } else if (c >= 0x20u && c != 0x7Fu) {
            out.push_back(static_cast<char>(c));
        }
    }
    return rasTrimAscii(out);
}

void rasRecordDimmLabel(R8LinuxRasSummary &summary, const std::string &label) {
    const std::string clean = rasTrimAscii(label);
    if (clean.empty()) return;
    for (std::size_t i = 0; i < summary.dimmLabelsWithErrors.size(); ++i) {
        if (summary.dimmLabelsWithErrors[i] == clean) return;
    }
    if (summary.dimmLabelsWithErrors.size() < kMaxRasDimmLabels) {
        summary.dimmLabelsWithErrors.push_back(clean);
    }
}

void rasPushRecentEvent(R8LinuxKmsgParseState &state,
                        std::uint64_t order,
                        const R8LinuxHwErrorEvent &ev) {
    R8LinuxKmsgParseState::OrderedEvent entry;
    entry.order = order;
    entry.event = ev;
    if (state.recentRing.size() < kMaxRasRecentEvents) {
        state.recentRing.push_back(entry);
        return;
    }
    std::size_t minIdx = 0u;
    for (std::size_t i = 1u; i < state.recentRing.size(); ++i) {
        if (state.recentRing[i].order < state.recentRing[minIdx].order) {
            minIdx = i;
        }
    }
    if (order > state.recentRing[minIdx].order) {
        state.recentRing[minIdx] = entry;
    }
}

std::string rasNormalizeSeverity(const std::string &raw) {
    const std::string lower = rasToLowerAscii(rasTrimAscii(raw));
    if (lower.empty()) return std::string();
    if (lower.find("fatal") != std::string::npos) return "fatal";
    if (lower.find("uncorrected") != std::string::npos) return "uncorrected";
    if (lower.find("recoverable") != std::string::npos) return "recoverable";
    if (lower.find("corrected") != std::string::npos) return "corrected";
    if (lower.find("informational") != std::string::npos || lower == "info") return "info";
    return lower;
}

void rasFlushApeiBlock(R8LinuxKmsgParseState::PendingApeiBlock &block,
                       R8LinuxRasSummary &summary,
                       R8LinuxKmsgParseState &state) {
    if (!block.hasDimmLocation && !block.fruText.empty()) {
        block.event.dimmLabel = block.fruText;
    }
    if (block.event.errorType.empty() && !block.sectionType.empty()) {
        block.event.errorType = block.sectionType;
    }
    if (!block.hasSeverity) {
        const std::string inferred = rasNormalizeSeverity(block.event.errorType);
        if (!inferred.empty() &&
            (inferred == "corrected" || inferred == "uncorrected" ||
             inferred == "fatal" || inferred == "recoverable" || inferred == "info")) {
            block.event.severity = inferred;
        } else {
            block.event.severity = "unknown";
        }
    }

    if (block.event.severity == "corrected") {
        summary.kmsgApeiCorrectedCount = rasSatAdd(summary.kmsgApeiCorrectedCount, 1u);
    } else if (block.event.severity == "uncorrected" ||
               block.event.severity == "fatal" ||
               block.event.severity == "recoverable") {
        summary.kmsgApeiUncorrectedCount = rasSatAdd(summary.kmsgApeiUncorrectedCount, 1u);
    }

    rasRecordDimmLabel(summary, block.event.dimmLabel);
    rasPushRecentEvent(state, block.order, block.event);
}

bool rasStripKmsgCsvPrefix(const std::string &line,
                           std::uint64_t &seqOut,
                           std::uint64_t &tsUsOut,
                           std::string &msgOut) {
    const std::size_t scanLimit = std::min<std::size_t>(line.size(), 96u);
    const std::size_t semi = line.find(';', 0u);
    if (semi == std::string::npos || semi >= scanLimit) return false;

    const std::string hdr = line.substr(0u, semi);
    std::vector<std::string> fields;
    std::size_t start = 0u;
    while (start <= hdr.size()) {
        const std::size_t comma = hdr.find(',', start);
        if (comma == std::string::npos) {
            fields.push_back(hdr.substr(start));
            break;
        }
        fields.push_back(hdr.substr(start, comma - start));
        start = comma + 1u;
        if (fields.size() > 8u) return false;
    }
    if (fields.size() < 4u) return false;

    std::uint64_t prio = 0u;
    std::uint64_t seq = 0u;
    std::uint64_t tsUs = 0u;
    if (!rasParseStrictUint64(fields[0], prio) ||
        !rasParseStrictUint64(fields[1], seq) ||
        !rasParseStrictUint64(fields[2], tsUs)) {
        return false;
    }
    seqOut = seq;
    tsUsOut = tsUs;
    msgOut = line.substr(semi + 1u);
    return true;
}

bool rasStripDmesgBracketPrefix(const std::string &line,
                                std::uint64_t &tsUsOut,
                                std::string &msgOut) {
    if (line.empty() || line[0] != '[') return false;
    const std::size_t scanLimit = std::min<std::size_t>(line.size(), 32u);
    const std::size_t close = line.find(']', 1u);
    if (close == std::string::npos || close >= scanLimit) return false;

    const std::string inner = rasTrimAscii(line.substr(1u, close - 1u));
    if (inner.empty()) return false;
    const std::size_t dot = inner.find('.');
    std::uint64_t sec = 0u;
    std::uint64_t usec = 0u;
    if (dot == std::string::npos) {
        if (!rasParseStrictUint64(inner, sec)) return false;
    } else {
        const std::string secPart = inner.substr(0u, dot);
        std::string fracPart = inner.substr(dot + 1u);
        if (!rasParseStrictUint64(secPart, sec) || fracPart.empty()) return false;
        for (std::size_t i = 0; i < fracPart.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(fracPart[i]))) return false;
        }
        if (fracPart.size() > 6u) fracPart.resize(6u);
        while (fracPart.size() < 6u) fracPart.push_back('0');
        if (!rasParseStrictUint64(fracPart, usec)) return false;
    }
    tsUsOut = rasSatAdd(sec * 1000000ULL, usec);
    std::size_t pos = close + 1u;
    while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) ++pos;
    msgOut = line.substr(pos);
    return true;
}

std::string rasExtractHexTokenAfterKey(const std::string &text, const char *key) {
    const std::size_t keyLen = std::strlen(key);
    const std::size_t pos = text.find(key);
    if (pos == std::string::npos) return std::string();
    std::size_t start = pos + keyLen;
    while (start < text.size() && (text[start] == ' ' || text[start] == '\t')) ++start;
    std::size_t end = start;
    while (end < text.size()) {
        const char ch = text[end];
        if (std::isxdigit(static_cast<unsigned char>(ch)) || ch == 'x' || ch == 'X') {
            ++end;
        } else {
            break;
        }
    }
    if (end <= start) return std::string();
    const std::string tok = text.substr(start, end - start);
    std::uint64_t parsed = 0u;
    if (!rasParseHexUint64(tok, parsed)) return std::string();
    return tok;
}

std::string formatLinuxRasSummaryText(const R8WheaReport &rep) {
    const R8LinuxRasSummary &ras = rep.linuxRas;
    std::ostringstream oss;
    oss << "Linux RAS / EDAC / kmsg Summary:\n";
    oss << "  Total Errors: " << rep.totalRecentBootErrors
        << " (CE: " << ras.totalCeErrors
        << ", UE: " << ras.totalUeErrors
        << ", MCE: " << ras.kmsgMceEvents << ")\n";
    oss << "  EDAC Sysfs: " << ras.memoryControllers.size()
        << " MCs (CE: " << ras.edacSysfsCeTotal
        << ", UE: " << ras.edacSysfsUeTotal << ")\n";
    oss << "  kmsg: " << (ras.kmsgAccessible ? "accessible" : "inaccessible");
    if (!ras.kmsgAccessible && ras.kmsgError != 0) {
        oss << " (err=" << ras.kmsgError << ")";
    }
    oss << ", records_scanned=" << ras.kmsgRecordsScanned;
    if (ras.kmsgTruncated) oss << " (truncated)";
    oss << ", APEI(CE=" << ras.kmsgApeiCorrectedCount
        << ", UE=" << ras.kmsgApeiUncorrectedCount
        << "), EDAC(CE=" << ras.kmsgEdacCeEvents << "/" << ras.kmsgEdacCeCountSum
        << ", UE=" << ras.kmsgEdacUeEvents << "/" << ras.kmsgEdacUeCountSum
        << "), MCE=" << ras.kmsgMceEvents << "\n";

    if (!ras.dimmLabelsWithErrors.empty()) {
        oss << "  Affected DIMMs: ";
        for (std::size_t i = 0; i < ras.dimmLabelsWithErrors.size(); ++i) {
            if (i > 0u) oss << ", ";
            oss << ras.dimmLabelsWithErrors[i];
        }
        oss << "\n";
    }

    if (!ras.memoryControllers.empty()) {
        oss << "  Memory Controllers:\n";
        for (std::size_t i = 0; i < ras.memoryControllers.size(); ++i) {
            const R8LinuxEdacMcInfo &mc = ras.memoryControllers[i];
            oss << "    " << mc.id;
            if (!mc.mcName.empty()) oss << " (" << mc.mcName << ")";
            oss << " size_mb=" << mc.sizeMb
                << " ce=" << mc.ceCount
                << " ue=" << mc.ueCount;
            if (mc.ceNoinfoCount > 0u || mc.ueNoinfoCount > 0u) {
                oss << " ce_noinfo=" << mc.ceNoinfoCount
                    << " ue_noinfo=" << mc.ueNoinfoCount;
            }
            oss << " reset_s=" << mc.secondsSinceReset << "\n";
            for (std::size_t d = 0; d < mc.dimms.size(); ++d) {
                const R8LinuxEdacDimmInfo &dimm = mc.dimms[d];
                oss << "      " << dimm.id << ": "
                    << (dimm.label.empty() ? std::string("(unlabeled)") : dimm.label)
                    << " size_mb=" << dimm.sizeMb
                    << " ce=" << dimm.ceCount
                    << " ue=" << dimm.ueCount;
                if (!dimm.memType.empty()) oss << " type=" << dimm.memType;
                if (!dimm.edacMode.empty()) oss << " edac=" << dimm.edacMode;
                oss << "\n";
            }
        }
    }

    if (!ras.recentEvents.empty()) {
        oss << "  Recent Hardware Error Events (" << ras.recentEvents.size() << " newest-first):\n";
        for (std::size_t i = 0; i < ras.recentEvents.size(); ++i) {
            const R8LinuxHwErrorEvent &ev = ras.recentEvents[i];
            oss << "    [" << ev.source << "/" << ev.severity << "]";
            if (ev.kmsgSeq > 0u) oss << " seq=" << ev.kmsgSeq;
            if (ev.timestampUs > 0u) oss << " ts_us=" << ev.timestampUs;
            if (ev.errorCount > 1u) oss << " count=" << ev.errorCount;
            if (ev.mcId >= 0) oss << " mc=" << ev.mcId;
            if (ev.cpu >= 0) oss << " cpu=" << ev.cpu;
            if (!ev.dimmLabel.empty()) oss << " dimm=" << ev.dimmLabel;
            if (!ev.errorType.empty()) oss << " type=" << ev.errorType;
            if (!ev.physAddr.empty()) oss << " addr=" << ev.physAddr;
            oss << "\n";
        }
    }
    return oss.str();
}

} // namespace

void r8ParseLinuxKmsgLine(const std::string &line,
                          R8LinuxRasSummary &summary,
                          R8LinuxKmsgParseState &state) {
    if (line.empty()) return;
    // Strip embedded NUL if any.
    std::string cleanLine = line;
    const std::size_t nulPos = cleanLine.find('\0');
    if (nulPos != std::string::npos) cleanLine.resize(nulPos);
    while (!cleanLine.empty() && (cleanLine.back() == '\r' || cleanLine.back() == '\n')) {
        cleanLine.pop_back();
    }
    if (cleanLine.empty()) return;

    // Skip /dev/kmsg continuation dictionary lines (leading ASCII space per dev-kmsg ABI).
    if (cleanLine[0] == ' ') return;

    std::uint64_t seq = 0u;
    std::uint64_t tsUs = 0u;
    std::string msg;
    if (!rasStripKmsgCsvPrefix(cleanLine, seq, tsUs, msg)) {
        if (!rasStripDmesgBracketPrefix(cleanLine, tsUs, msg)) {
            msg = cleanLine;
        }
    }
    summary.kmsgRecordsScanned += 1u;

    const std::string trimmedMsg = rasTrimAscii(msg);
    if (trimmedMsg.empty()) return;

    // 1. APEI/GHES correlated multi-line blocks: "{N}[Hardware Error]: ..."
    if (trimmedMsg[0] == '{') {
        const std::size_t closeBrace = trimmedMsg.find('}', 1u);
        static const char kHwErrTag[] = "[Hardware Error]:";
        const std::size_t kHwErrTagLen = sizeof(kHwErrTag) - 1u;
        if (closeBrace != std::string::npos &&
            closeBrace > 1u &&
            trimmedMsg.compare(closeBrace + 1u, kHwErrTagLen, kHwErrTag) == 0) {
            std::uint64_t tag = 0u;
            if (rasParseStrictUint64(trimmedMsg.substr(1u, closeBrace - 1u), tag)) {
                const std::string body = rasTrimAscii(trimmedMsg.substr(closeBrace + 1u + kHwErrTagLen));
                const bool isNewHeader = rasStartsWithIgnoreCase(body, "Hardware error from APEI");

                std::size_t foundIdx = state.openApeiBlocks.size();
                for (std::size_t i = 0; i < state.openApeiBlocks.size(); ++i) {
                    if (state.openApeiBlocks[i].tag == tag) {
                        foundIdx = i;
                        break;
                    }
                }
                if (foundIdx < state.openApeiBlocks.size() && isNewHeader &&
                    state.openApeiBlocks[foundIdx].hasHeader) {
                    rasFlushApeiBlock(state.openApeiBlocks[foundIdx], summary, state);
                    state.openApeiBlocks.erase(state.openApeiBlocks.begin() +
                                               static_cast<std::ptrdiff_t>(foundIdx));
                    foundIdx = state.openApeiBlocks.size();
                }
                if (foundIdx == state.openApeiBlocks.size()) {
                    if (state.openApeiBlocks.size() >= kMaxRasOpenApeiBlocks) {
                        rasFlushApeiBlock(state.openApeiBlocks.front(), summary, state);
                        state.openApeiBlocks.erase(state.openApeiBlocks.begin());
                    }
                    R8LinuxKmsgParseState::PendingApeiBlock blk;
                    blk.tag = tag;
                    blk.order = ++state.nextOrder;
                    blk.event.source = "apei_ghes";
                    blk.event.kmsgSeq = seq;
                    blk.event.timestampUs = tsUs;
                    blk.event.errorCount = 1u;
                    blk.event.rawLine = rasCapRawLine(trimmedMsg);
                    state.openApeiBlocks.push_back(blk);
                    foundIdx = state.openApeiBlocks.size() - 1u;
                }

                R8LinuxKmsgParseState::PendingApeiBlock &blk = state.openApeiBlocks[foundIdx];
                blk.order = ++state.nextOrder;
                if (isNewHeader) {
                    blk.hasHeader = true;
                    blk.event.rawLine = rasCapRawLine(trimmedMsg);
                } else if (rasStartsWithIgnoreCase(body, "It has been corrected by h/w")) {
                    if (!blk.hasSeverity) {
                        blk.event.severity = "corrected";
                        blk.hasSeverity = true;
                    }
                } else if (rasStartsWithIgnoreCase(body, "event severity:")) {
                    const std::string val = rasNormalizeSeverity(body.substr(15u));
                    if (!val.empty()) {
                        blk.event.severity = val;
                        blk.hasSeverity = true;
                    }
                } else if (rasStartsWithIgnoreCase(body, "Error ")) {
                    const std::size_t typePos = rasToLowerAscii(body).find("type:");
                    if (typePos != std::string::npos && !blk.hasSeverity) {
                        const std::string val = rasNormalizeSeverity(body.substr(typePos + 5u));
                        if (!val.empty()) {
                            blk.event.severity = val;
                            blk.hasSeverity = true;
                        }
                    }
                } else if (rasStartsWithIgnoreCase(body, "fru_text:")) {
                    const std::string val = rasTrimAscii(body.substr(9u));
                    if (!val.empty() && val != "-") blk.fruText = val;
                } else if (rasStartsWithIgnoreCase(body, "section_type:")) {
                    const std::string val = rasTrimAscii(body.substr(13u));
                    if (!val.empty()) blk.sectionType = val;
                } else if (rasStartsWithIgnoreCase(body, "physical_address:")) {
                    const std::string addr = rasExtractHexTokenAfterKey(body, ":");
                    if (!addr.empty()) blk.event.physAddr = addr;
                } else if (rasStartsWithIgnoreCase(body, "error_type:")) {
                    std::string val = rasTrimAscii(body.substr(11u));
                    const std::size_t comma = val.find(',');
                    if (comma != std::string::npos) {
                        std::uint64_t codeNum = 0u;
                        if (rasParseStrictUint64(rasTrimAscii(val.substr(0u, comma)), codeNum)) {
                            const std::string desc = rasTrimAscii(val.substr(comma + 1u));
                            if (!desc.empty()) val = desc;
                        }
                    }
                    if (!val.empty()) blk.event.errorType = val;
                } else if (rasStartsWithIgnoreCase(body, "DIMM location:")) {
                    const std::string val = rasTrimAscii(body.substr(14u));
                    if (!val.empty()) {
                        blk.event.dimmLabel = val;
                        blk.hasDimmLocation = true;
                    }
                }
                return;
            }
        }
    }

    // 2. EDAC lines: parse "EDAC MC<idx>: <K> <CE|UE> ..." and skip verbose sub-lines
    //    (e.g., "EDAC skx MC0: HANDLING MCE MEMORY ERROR / CPU 0: Machine Check Event / TSC / ADDR / MISC / PROCESSOR").
    if (trimmedMsg.compare(0u, 5u, "EDAC ") == 0) {
        if (trimmedMsg.compare(0u, 7u, "EDAC MC") != 0) {
            return;
        }
        std::size_t p = 7u;
        const std::size_t mcStart = p;
        while (p < trimmedMsg.size() && std::isdigit(static_cast<unsigned char>(trimmedMsg[p]))) ++p;
        if (p == mcStart || p >= trimmedMsg.size() || trimmedMsg[p] != ':') return;
        int mcId = -1;
        if (!parseStrictInt(trimmedMsg.substr(mcStart, p - mcStart), mcId) || mcId < 0) return;

        ++p; // skip ':'
        while (p < trimmedMsg.size() && (trimmedMsg[p] == ' ' || trimmedMsg[p] == '\t')) ++p;
        const std::size_t cntStart = p;
        while (p < trimmedMsg.size() && std::isdigit(static_cast<unsigned char>(trimmedMsg[p]))) ++p;
        if (p == cntStart) return;
        std::uint64_t rawCount = 0u;
        if (!rasParseStrictUint64(trimmedMsg.substr(cntStart, p - cntStart), rawCount)) return;

        if (p >= trimmedMsg.size() || (trimmedMsg[p] != ' ' && trimmedMsg[p] != '\t')) return;
        while (p < trimmedMsg.size() && (trimmedMsg[p] == ' ' || trimmedMsg[p] == '\t')) ++p;

        bool isCe = false;
        if (trimmedMsg.compare(p, 2u, "CE") == 0 &&
            (p + 2u == trimmedMsg.size() || trimmedMsg[p + 2u] == ' ' || trimmedMsg[p + 2u] == '\t')) {
            isCe = true;
        } else if (trimmedMsg.compare(p, 2u, "UE") == 0 &&
                   (p + 2u == trimmedMsg.size() || trimmedMsg[p + 2u] == ' ' || trimmedMsg[p + 2u] == '\t')) {
            isCe = false;
        } else {
            return;
        }
        p += 2u;

        // EL8 skx_edac logs synthetic APEI scrub CEs with "0 CE"; count max(1, K).
        const std::uint64_t effectiveCount = (rawCount > 0u) ? rawCount : 1u;
        if (isCe) {
            summary.kmsgEdacCeEvents = rasSatAdd(summary.kmsgEdacCeEvents, 1u);
            summary.kmsgEdacCeCountSum = rasSatAdd(summary.kmsgEdacCeCountSum, effectiveCount);
        } else {
            summary.kmsgEdacUeEvents = rasSatAdd(summary.kmsgEdacUeEvents, 1u);
            summary.kmsgEdacUeCountSum = rasSatAdd(summary.kmsgEdacUeCountSum, effectiveCount);
        }

        R8LinuxHwErrorEvent ev;
        ev.source = "edac";
        ev.severity = isCe ? "corrected" : "uncorrected";
        ev.kmsgSeq = seq;
        ev.timestampUs = tsUs;
        ev.errorCount = effectiveCount;
        ev.mcId = mcId;
        ev.rawLine = rasCapRawLine(trimmedMsg);

        const std::string rest = rasTrimAscii(trimmedMsg.substr(p));
        const std::size_t parenOpen = rest.find('(');
        const std::string head = rasTrimAscii(
            parenOpen == std::string::npos ? rest : rest.substr(0u, parenOpen));
        const std::string paren =
            (parenOpen == std::string::npos) ? std::string() : rest.substr(parenOpen + 1u);

        const std::size_t onPos = head.find(" on ");
        if (onPos != std::string::npos) {
            ev.errorType = rasTrimAscii(head.substr(0u, onPos));
            ev.dimmLabel = rasTrimAscii(head.substr(onPos + 4u));
        } else {
            ev.errorType = head;
        }

        if (!paren.empty()) {
            std::string sysAddr = rasExtractHexTokenAfterKey(paren, "SystemAddress:");
            if (!sysAddr.empty()) {
                ev.physAddr = sysAddr;
            } else {
                const std::string pageTok = rasExtractHexTokenAfterKey(paren, "page:");
                std::uint64_t pageVal = 0u;
                if (!pageTok.empty() && rasParseHexUint64(pageTok, pageVal) && pageVal > 0u) {
                    std::uint64_t offVal = 0u;
                    const std::string offTok = rasExtractHexTokenAfterKey(paren, "offset:");
                    if (!offTok.empty()) (void)rasParseHexUint64(offTok, offVal);
                    const std::uint64_t phys = (pageVal << 12u) | (offVal & 0xFFFu);
                    std::ostringstream aoss;
                    aoss << "0x" << std::hex << std::nouppercase << phys;
                    ev.physAddr = aoss.str();
                }
            }
        }

        rasRecordDimmLabel(summary, ev.dimmLabel);
        rasPushRecentEvent(state, ++state.nextOrder, ev);
        return;
    }

    // 3. MCE lines: "Machine check events logged" or "mce: [Hardware Error]: CPU <N>: ... Bank <B>: ..."
    const bool isMceLogged = (trimmedMsg.find("Machine check events logged") != std::string::npos);
    const bool isMceCpuBank =
        (trimmedMsg.find("[Hardware Error]:") != std::string::npos &&
         trimmedMsg.find("CPU ") != std::string::npos &&
         trimmedMsg.find("Bank ") != std::string::npos);
    if (isMceLogged || isMceCpuBank) {
        summary.kmsgMceEvents = rasSatAdd(summary.kmsgMceEvents, 1u);

        R8LinuxHwErrorEvent ev;
        ev.source = "mce";
        ev.kmsgSeq = seq;
        ev.timestampUs = tsUs;
        ev.errorCount = 1u;
        ev.rawLine = rasCapRawLine(trimmedMsg);

        const std::string lowerMsg = rasToLowerAscii(trimmedMsg);
        if (lowerMsg.find("fatal") != std::string::npos) {
            ev.severity = "fatal";
        } else if (lowerMsg.find("exception") != std::string::npos ||
                   lowerMsg.find("uncorrected") != std::string::npos) {
            ev.severity = "uncorrected";
        } else if (lowerMsg.find("corrected") != std::string::npos) {
            ev.severity = "corrected";
        } else {
            ev.severity = "unknown";
        }

        if (isMceCpuBank) {
            const std::size_t cpuPos = trimmedMsg.find("CPU ");
            if (cpuPos != std::string::npos) {
                std::size_t p = cpuPos + 4u;
                const std::size_t s = p;
                while (p < trimmedMsg.size() && std::isdigit(static_cast<unsigned char>(trimmedMsg[p]))) ++p;
                int cpuNum = -1;
                if (p > s && parseStrictInt(trimmedMsg.substr(s, p - s), cpuNum) && cpuNum >= 0) {
                    ev.cpu = cpuNum;
                }
            }
            ev.errorType = "Machine check error";
        } else {
            ev.errorType = "Machine check events logged";
        }

        rasPushRecentEvent(state, ++state.nextOrder, ev);
    }
}

void r8FinalizeLinuxRasSummary(R8LinuxRasSummary &summary) {
    std::uint64_t computedSysfsCe = 0u;
    std::uint64_t computedSysfsUe = 0u;

    for (std::size_t i = 0; i < summary.memoryControllers.size(); ++i) {
        const R8LinuxEdacMcInfo &mc = summary.memoryControllers[i];
        std::uint64_t dimmCeSum = 0u;
        std::uint64_t dimmUeSum = 0u;
        for (std::size_t d = 0; d < mc.dimms.size(); ++d) {
            const R8LinuxEdacDimmInfo &dimm = mc.dimms[d];
            dimmCeSum = rasSatAdd(dimmCeSum, dimm.ceCount);
            dimmUeSum = rasSatAdd(dimmUeSum, dimm.ueCount);
            if (dimm.ceCount > 0u || dimm.ueCount > 0u) {
                rasRecordDimmLabel(summary, dimm.label);
            }
        }
        const std::uint64_t mcCe = std::max(mc.ceCount, rasSatAdd(mc.ceNoinfoCount, dimmCeSum));
        const std::uint64_t mcUe = std::max(mc.ueCount, rasSatAdd(mc.ueNoinfoCount, dimmUeSum));
        computedSysfsCe = rasSatAdd(computedSysfsCe, mcCe);
        computedSysfsUe = rasSatAdd(computedSysfsUe, mcUe);
    }

    summary.edacSysfsCeTotal = std::max(summary.edacSysfsCeTotal, computedSysfsCe);
    summary.edacSysfsUeTotal = std::max(summary.edacSysfsUeTotal, computedSysfsUe);

    for (std::size_t i = 0; i < summary.recentEvents.size(); ++i) {
        rasRecordDimmLabel(summary, summary.recentEvents[i].dimmLabel);
    }
    if (summary.recentEvents.size() > kMaxRasRecentEvents) {
        summary.recentEvents.resize(kMaxRasRecentEvents);
    }

    // No double-counting across EDAC sysfs, kmsg EDAC lines, and kmsg APEI blocks.
    summary.totalCeErrors = std::max(
        summary.edacSysfsCeTotal,
        std::max(summary.kmsgEdacCeCountSum, summary.kmsgApeiCorrectedCount));
    summary.totalUeErrors = std::max(
        summary.edacSysfsUeTotal,
        std::max(summary.kmsgEdacUeCountSum, summary.kmsgApeiUncorrectedCount));

    summary.populated = summary.populated ||
                        !summary.memoryControllers.empty() ||
                        summary.kmsgAccessible ||
                        summary.kmsgRecordsScanned > 0u ||
                        summary.totalCeErrors > 0u ||
                        summary.totalUeErrors > 0u ||
                        summary.kmsgMceEvents > 0u ||
                        !summary.recentEvents.empty();
}

void r8FinalizeLinuxRasSummary(R8LinuxRasSummary &summary,
                               R8LinuxKmsgParseState &state) {
    for (std::size_t i = 0; i < state.openApeiBlocks.size(); ++i) {
        rasFlushApeiBlock(state.openApeiBlocks[i], summary, state);
    }
    state.openApeiBlocks.clear();

    if (!state.recentRing.empty()) {
        std::sort(state.recentRing.begin(), state.recentRing.end(),
                  [](const R8LinuxKmsgParseState::OrderedEvent &a,
                     const R8LinuxKmsgParseState::OrderedEvent &b) {
                      return a.order > b.order;
                  });
        summary.recentEvents.clear();
        const std::size_t n = std::min<std::size_t>(state.recentRing.size(), kMaxRasRecentEvents);
        summary.recentEvents.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            summary.recentEvents.push_back(state.recentRing[i].event);
        }
    }

    r8FinalizeLinuxRasSummary(summary);
}

R8WheaMonitorController::R8WheaMonitorController(R8WheaLogSource *source)
    : source_(source) {}

R8WheaReport R8WheaMonitorController::parseLines(const std::vector<std::string> &xmlLines,
                                                 R8WheaLogSource *resolver) {
    R8WheaReport rep;

    for (std::size_t i = 0; i < xmlLines.size(); ++i) {
        int eventId = -1;
        if (extractEventId(xmlLines[i], eventId) && eventId == 12) {
            R8WheaTimestamp ts;
            if (r8WheaParseSystemTime(xmlLines[i], ts)) {
                if (!rep.hasBootEvent || r8WheaIsAfterOrEqual(ts, rep.bootTimestamp)) {
                    rep.hasBootEvent = true;
                    rep.bootTimestamp = ts;
                }
            } else {
                ++rep.malformedRecordsSkipped;
            }
        }
    }

    if (!rep.hasBootEvent) {
        rep.status = "no_boot_event";
        rep.formattedText = "No WHEA / EventID 12 records available";
        return rep;
    }

    std::vector<R8WheaEventRecord> preAll;
    std::vector<R8WheaEventRecord> postAll;

    for (std::size_t i = 0; i < xmlLines.size(); ++i) {
        const std::string &line = xmlLines[i];
        if (line.find("Microsoft-Windows-WHEA-Logger") == std::string::npos) continue;

        R8WheaTimestamp ts;
        std::uint32_t apicId = 0;
        if (!r8WheaParseSystemTime(line, ts) || !extractApicId(line, apicId)) {
            ++rep.malformedRecordsSkipped;
            continue;
        }
        std::uint32_t pid = 0;
        const bool hasPid = extractProcessId(line, pid);

        R8WheaEventRecord rec;
        rec.timestamp = ts;
        rec.apicId = apicId;
        rec.pid = hasPid ? pid : 0u;
        rec.threadId = -1;
        if (resolver) {
            int tid = -1;
            if (resolver->resolveApicToThread(apicId, tid) == 0) rec.threadId = tid;
            if (hasPid) {
                std::string pname;
                if (resolver->resolvePidToName(pid, pname) == 0 && !pname.empty()) {
                    rec.processName = pname;
                }
            }
        }
        if (rec.processName.empty()) {
            rec.processName = hasPid ? ("Unknown (" + std::to_string(pid) + ")") : "Unknown";
        }

        // Exact ELF whea_monitor::is_it_new() strict '>' boot boundary.
        if (r8WheaIsAfter(ts, rep.bootTimestamp)) {
            postAll.push_back(rec);
        } else {
            preAll.push_back(rec);
        }
    }

    rep.totalRecentBootErrors = postAll.size();
    // Exact ELF backwards scan order: newest-first (up to 10 recentBoot, up to 3 deduped previousBoot).
    for (std::size_t idx = postAll.size(); idx > 0u && rep.recentBoot.size() < 10u; --idx) {
        rep.recentBoot.push_back(postAll[idx - 1u]);
    }

    for (std::size_t idx = preAll.size(); idx > 0u && rep.previousBoot.size() < 3u; --idx) {
        const R8WheaEventRecord &cand = preAll[idx - 1u];
        const std::string key = cand.timestamp.dateStr + "T" + cand.timestamp.timeStr;
        bool dup = false;
        for (std::size_t j = 0; j < rep.previousBoot.size(); ++j) {
            const std::string prevKey =
                rep.previousBoot[j].timestamp.dateStr + "T" + rep.previousBoot[j].timestamp.timeStr;
            if (prevKey == key) {
                dup = true;
                break;
            }
        }
        if (!dup) rep.previousBoot.push_back(cand);
    }

    rep.status = "ok";
    rep.formattedText = formatWheaReportText(rep);
    return rep;
}

R8WheaReport R8WheaMonitorController::poll() {
    R8WheaReport rep;
    if (!source_) {
        rep.status = "no_boot_event";
        rep.formattedText = "No WHEA / EventID 12 records available";
        return rep;
    }
    std::vector<std::string> lines;
    const int rc = source_->fetchEventXmlLines(lines);
    if (rc != 0) {
        rep.error = rc;
        rep.status = "no_boot_event";
        rep.formattedText = "No WHEA / EventID 12 records available";
        return rep;
    }
    if (lines.empty()) {
        R8LinuxRasSummary ras;
        const int rasRc = source_->fetchLinuxRasSummary(ras);
        const bool hasRas = (rasRc == 0 && ras.populated);

        std::vector<std::string> mce;
        const int mceRc = source_->fetchLinuxMceFallback(mce);
        const bool hasMce = (mceRc == 0 && !mce.empty());

        if (hasRas || hasMce) {
            rep.linuxMceFallbackUsed = true;
            rep.status = "linux_mce_fallback";
            if (hasRas) {
                r8FinalizeLinuxRasSummary(ras);
                rep.linuxRas = ras;
                const std::uint64_t ceUeSum = rasSatAdd(ras.totalCeErrors, ras.totalUeErrors);
                const std::uint64_t totalErr = std::max(ceUeSum, ras.kmsgMceEvents);
                const std::uint64_t maxSizeT =
                    static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max());
                rep.totalRecentBootErrors =
                    static_cast<std::size_t>(std::min(totalErr, maxSizeT));
            }

            std::ostringstream oss;
            if (hasRas) {
                oss << formatLinuxRasSummaryText(rep);
                if (hasMce) oss << "\n";
            }
            if (hasMce) {
                oss << "Linux MCE Fallback (" << mce.size() << " entries):\n";
                for (std::size_t i = 0; i < mce.size(); ++i) oss << mce[i] << "\n";
            }
            rep.formattedText = oss.str();
            return rep;
        }
    }
    return parseLines(lines, source_);
}

// ===========================================================================
// Body 6: Force Sensor Compatibility Summary & Dispatch
// ===========================================================================
bool r8ForceSensorMenuVisible(R8ForceSensorEdition edition,
                              const std::string &baseboardProduct) {
    if (edition == R8ForceSensorEdition::LegacyLinuxElf) {
        return baseboardProduct.find("EDITION 20") != std::string::npos;
    }
    if (edition == R8ForceSensorEdition::LinuxElfR8) {
        const bool hasZ990 = baseboardProduct.find("Z990") != std::string::npos;
        const bool hasApexOrExtreme =
            (baseboardProduct.find("APEX") != std::string::npos) ||
            (baseboardProduct.find("EXTREME") != std::string::npos);
        return hasZ990 && hasApexOrExtreme;
    }
    return baseboardProduct.find("Z990") != std::string::npos ||
           baseboardProduct.find("EDITION 20") != std::string::npos;
}

R8ForceSensorDispatchSpec r8ForceSensorDispatch(R8ForceSensorEdition edition) {
    R8ForceSensorDispatchSpec spec;
    spec.edition = edition;
    if (edition == R8ForceSensorEdition::LegacyLinuxElf) {
        spec.protocol = R8ForceSensorProtocol::Legacy4ZoneEcPage3;
        spec.widgetClass = "PressureChartWidget";
        spec.windowTitle = "Mounting Pressure";
        spec.windowWidth = 800;
        spec.windowHeight = 600;
        spec.zoneCount = 4;
        spec.overlayVectorSize = 4;
        spec.pollIntervalMs = 300;
        spec.supportsLedMode = true;
        spec.unitSuffix = "gf/cm2";
        spec.zoneNames = {"NW", "NE", "SW", "SE"};
        spec.guideLines = {{
            {100, "Max Tight"},
            {64, "Optimal-High"},
            {44, "Optimal"},
            {24, "Optimal-Low"},
            {5, "Loose"}
        }};
    } else {
        spec.protocol = R8ForceSensorProtocol::Nvl8ZoneEcPage2;
        spec.widgetClass = "NVLPressureChartWidget";
        spec.windowTitle = "Mount Compass";
        spec.windowWidth = 1000;
        spec.windowHeight = 600;
        spec.zoneCount = 8;
        spec.overlayVectorSize = 8;
        spec.pollIntervalMs = 100;
        spec.supportsLedMode = false;
        spec.unitSuffix = "%";
        spec.zoneNames = {
            "Inner_NW", "Inner_NE", "Inner_SW", "Inner_SE",
            "Outer_NW", "Outer_NE", "Outer_SW", "Outer_SE"
        };
        spec.guideLines = {{
            {100, "Max Tight"},
            {75, "High"},
            {50, "Mid"},
            {25, "Low"},
            {3, "Loose"}
        }};
    }
    return spec;
}

void r8ForceSensorLegacyConvert(std::uint16_t rawAdc16, int &mvOut,
                                int &percentOut, std::int64_t &gfPerCm2Out) {
    // Verified directly against Old ELF EC_FORCE_SENSOR::get_gram_force_per_cm2 (0x4bf570)
    // and red-team check #57: 0x4a2efe44fe5 = 5097855930341LL, unclamped signed division.
    std::int64_t u = static_cast<std::int64_t>(rawAdc16) * 3225LL;
    if (u > 3200000LL) u = 3200000LL;
    if (u < 2400000LL) u = 2400000LL;
    mvOut = static_cast<int>(u / 1000LL);
    percentOut = static_cast<int>(100.0 - (static_cast<double>(mvOut) - 2400.0) * 0.125);
    const std::int64_t term2 = (u * u * 533325LL) / 1000000LL;
    const std::int64_t num = term2 - 3298000LL * u + 5097855930341LL;
    gfPerCm2Out = num / 520000LL;
}

R8ForceSensorRgb r8ForceSensorWarmthColor(R8ForceSensorProtocol protocol, int percent) {
    const int bpLow = (protocol == R8ForceSensorProtocol::Legacy4ZoneEcPage3) ? 24 : 25;
    const int bpHigh = (protocol == R8ForceSensorProtocol::Legacy4ZoneEcPage3) ? 64 : 75;

    R8ForceSensorRgb c1 = {0, 0, 255};
    R8ForceSensorRgb c2 = {0, 170, 255};
    double t = 0.0;

    if (percent <= 0) {
        t = 0.0;
    } else if (percent > 100) {
        c1 = {240, 144, 153};
        c2 = {255, 0, 0};
        t = 1.0;
    } else if (percent < bpLow) {
        t = static_cast<double>(percent) / static_cast<double>(bpLow);
    } else if (percent < bpHigh) {
        c1 = {0, 170, 255};
        c2 = {240, 144, 153};
        t = static_cast<double>(percent - bpLow) / static_cast<double>(bpHigh - bpLow);
    } else {
        c1 = {240, 144, 153};
        c2 = {255, 0, 0};
        t = static_cast<double>(percent - bpHigh) / static_cast<double>(100 - bpHigh);
    }

    auto lerpByte = [](std::uint8_t a, std::uint8_t b, double f) -> std::uint8_t {
        const int v = static_cast<int>(static_cast<double>(a) +
                                       (static_cast<double>(b) - static_cast<double>(a)) * f);
        if (v < 0) return 0;
        if (v > 255) return 255;
        return static_cast<std::uint8_t>(v);
    };

    const R8ForceSensorRgb base(
        lerpByte(c1.r, c2.r, t),
        lerpByte(c1.g, c2.g, t),
        lerpByte(c1.b, c2.b, t));

    // Real ELF NVLPressureChartWidget::warmthColor (0x6656d0..0x6658ef):
    // applies QColor::lighter(108) via 16-bit HSV value scaling & overflow desaturation.
    const double r = static_cast<double>(base.r) / 255.0;
    const double g = static_cast<double>(base.g) / 255.0;
    const double b = static_cast<double>(base.b) / 255.0;
    const double maxC = std::max(r, std::max(g, b));
    const double minC = std::min(r, std::min(g, b));
    const double delta = maxC - minC;

    double h = -1.0;
    const double s = (maxC > 0.0) ? (delta / maxC) : 0.0;
    const double v = maxC;
    if (delta > 0.0) {
        if (maxC == r) {
            h = 60.0 * ((g - b) / delta);
            if (h < 0.0) h += 360.0;
        } else if (maxC == g) {
            h = 60.0 * (((b - r) / delta) + 2.0);
        } else {
            h = 60.0 * (((r - g) / delta) + 4.0);
        }
        // Qt 5.15 QColor::toHsv() quantizes hue to centidegrees [0..35999].
        const int hue100 = static_cast<int>(std::floor(h * 100.0 + 0.5)) % 36000;
        h = static_cast<double>(hue100 < 0 ? hue100 + 36000 : hue100) / 100.0;
    }

    int s16 = static_cast<int>(std::floor(s * 65535.0 + 0.5));
    int v16 = (108 * static_cast<int>(std::floor(v * 65535.0 + 0.5))) / 100;
    if (v16 > 65535) {
        s16 -= (v16 - 65535);
        if (s16 < 0) s16 = 0;
        v16 = 65535;
    }

    const double sn = static_cast<double>(s16) / 65535.0;
    const double vn = static_cast<double>(v16) / 65535.0;
    double rr = vn;
    double gg = vn;
    double bb = vn;
    if (h >= 0.0 && sn > 0.0) {
        const double sector = h / 60.0;
        const int idx = static_cast<int>(std::floor(sector)) % 6;
        const double f = sector - std::floor(sector);
        const double p = vn * (1.0 - sn);
        const double q = vn * (1.0 - sn * f);
        const double u = vn * (1.0 - sn * (1.0 - f));
        switch (idx) {
        case 0: rr = vn; gg = u;  bb = p;  break;
        case 1: rr = q;  gg = vn; bb = p;  break;
        case 2: rr = p;  gg = vn; bb = u;  break;
        case 3: rr = p;  gg = q;  bb = vn; break;
        case 4: rr = u;  gg = p;  bb = vn; break;
        default: rr = vn; gg = p; bb = q;  break;
        }
    }

    auto toByte = [](double c) -> std::uint8_t {
        const int byteVal = static_cast<int>(std::floor(c * 255.0 + 0.5));
        if (byteVal < 0) return 0;
        if (byteVal > 255) return 255;
        return static_cast<std::uint8_t>(byteVal);
    };
    return R8ForceSensorRgb(toByte(rr), toByte(gg), toByte(bb));
}

const std::array<const char *, 4> &r8ForceSensorLegacyLedModeNames() {
    static const std::array<const char *, 4> kModes = {{
        "LED Mode Combined",
        "LED Mode Blinking",
        "LED Mode Brightness",
        "LED Disabled"
    }};
    return kModes;
}

R8ForceSensorCompatController::R8ForceSensorCompatController(R8EcTransport *ec,
                                                             R8ForceSensorEdition edition)
    : ec_(ec), spec_(r8ForceSensorDispatch(edition)) {}

R8ForceSensorPollResult R8ForceSensorCompatController::poll() {
    R8ForceSensorPollResult res;
    res.protocol = spec_.protocol;
    if (!ec_) {
        res.error = -ENODEV;
        return res;
    }

    if (spec_.protocol == R8ForceSensorProtocol::Legacy4ZoneEcPage3) {
        static const std::uint8_t kMsbOffsets[4] = {0x00u, 0x02u, 0x0Cu, 0x26u};
        res.zones.reserve(4);
        bool allFloating = true;
        for (std::size_t i = 0; i < 4; ++i) {
            std::uint8_t msb = 0, lsb = 0;
            int rc = ec_->readEcRamByte(3, kMsbOffsets[i], msb);
            if (rc != 0) {
                res.error = rc;
                res.zones.clear();
                return res;
            }
            rc = ec_->readEcRamByte(3, static_cast<std::uint8_t>(kMsbOffsets[i] + 1u), lsb);
            if (rc != 0) {
                res.error = rc;
                res.zones.clear();
                return res;
            }
            const std::uint16_t raw16 = static_cast<std::uint16_t>(
                (static_cast<unsigned>(msb) << 8) | static_cast<unsigned>(lsb));
            if (raw16 != 0xFFFFu) allFloating = false;
            R8ForceSensorZoneSample zs;
            zs.name = spec_.zoneNames[i];
            r8ForceSensorLegacyConvert(raw16, zs.millivolts, zs.percent, zs.gfPerCm2);
            zs.color = r8ForceSensorWarmthColor(spec_.protocol, zs.percent);
            res.zones.push_back(zs);
        }
        if (allFloating) {
            res.error = -ENODEV;
            res.zones.clear();
            res.ledMode = -1;
            return res;
        }
        int mode = 0;
        const int mrc = readLedMode(mode);
        if (mrc != 0) {
            res.error = mrc;
            res.zones.clear();
            return res;
        }
        res.ledMode = mode;
        return res;
    }

    res.zones.reserve(8);
    bool allFloating = true;
    for (std::size_t i = 0; i < 8; ++i) {
        std::uint8_t pctByte = 0;
        const int rc = ec_->readEcRamByte(2, static_cast<std::uint8_t>(0x0Bu + i), pctByte);
        if (rc != 0) {
            res.error = rc;
            res.zones.clear();
            return res;
        }
        if (pctByte != 0xFFu) allFloating = false;
        R8ForceSensorZoneSample zs;
        zs.name = spec_.zoneNames[i];
        zs.percent = static_cast<int>(pctByte);
        zs.color = r8ForceSensorWarmthColor(spec_.protocol, zs.percent);
        res.zones.push_back(zs);
    }
    if (allFloating) {
        res.error = -ENODEV;
        res.zones.clear();
        res.ledMode = -1;
        return res;
    }
    res.ledMode = -1;
    return res;
}

int R8ForceSensorCompatController::readLedMode(int &modeOut) {
    modeOut = -1;
    if (!spec_.supportsLedMode) return -EOPNOTSUPP;
    if (!ec_) return -ENODEV;
    std::uint8_t raw = 0;
    const int rc = ec_->readEcRamByte(1, 0xA0u, raw);
    if (rc != 0) return rc;
    modeOut = (raw > 3u) ? 2 : static_cast<int>(raw);
    return 0;
}

int R8ForceSensorCompatController::writeLedMode(int mode) {
    if (!spec_.supportsLedMode) return -EOPNOTSUPP;
    if (!ec_) return -ENODEV;
    if (mode < 0 || mode > 3) return -EINVAL;
    return ec_->writeEcRamByte(1, 0xA0u, static_cast<std::uint8_t>(mode));
}

// ===========================================================================
// Shared EC Page 0 SMBus Mailbox Helpers (Bodies 7 & 8)
// ===========================================================================
int r8EcSmbReadByte(R8EcTransport &ec, R8Clock &clock,
                    std::uint8_t addr, std::uint8_t reg,
                    std::uint8_t &out, R8EcSmbStats *stats) {
    out = 0;
    unsigned launches = 0;
    unsigned polls = 0;
    bool retried = false;
    for (int attempt = 0; attempt < 2; ++attempt) {
        ++launches;
        int rc = ec.writeEcRamByte(0, 0x02, addr);
        if (rc != 0) return rc;
        rc = ec.writeEcRamByte(0, 0x03, reg);
        if (rc != 0) return rc;
        rc = ec.writeEcRamByte(0, 0x00, 0x07);
        if (rc != 0) return rc;

        bool hit50 = false;
        rc = pollEcSmbReady(ec, clock, hit50, polls);
        if (rc == 1) {
            retried = true;
            if (attempt == 0) continue;
            rc = -ETIMEDOUT;
        }
        if (stats) {
            stats->launches = launches;
            stats->polls = polls;
            stats->retriedAtPoll50 = retried;
        }
        if (rc != 0) return rc;
        rc = ec.readEcRamByte(0, 0x04, out);
        if (rc != 0) {
            out = 0;
            return rc;
        }
        return 0;
    }
    return -ETIMEDOUT;
}

int r8EcSmbWriteByte(R8EcTransport &ec, R8Clock &clock,
                     std::uint8_t addr, std::uint8_t reg, std::uint8_t value,
                     R8EcSmbStats *stats) {
    unsigned launches = 0;
    unsigned polls = 0;
    bool retried = false;
    for (int attempt = 0; attempt < 2; ++attempt) {
        ++launches;
        int rc = ec.writeEcRamByte(0, 0x02, addr);
        if (rc != 0) return rc;
        rc = ec.writeEcRamByte(0, 0x03, reg);
        if (rc != 0) return rc;
        rc = ec.writeEcRamByte(0, 0x04, value);
        if (rc != 0) return rc;
        rc = ec.writeEcRamByte(0, 0x00, 0x06);
        if (rc != 0) return rc;

        bool hit50 = false;
        rc = pollEcSmbReady(ec, clock, hit50, polls);
        if (rc == 1) {
            retried = true;
            if (attempt == 0) continue;
            rc = -ETIMEDOUT;
        }
        if (stats) {
            stats->launches = launches;
            stats->polls = polls;
            stats->retriedAtPoll50 = retried;
        }
        return rc;
    }
    return -ETIMEDOUT;
}

int r8EcSmbReadWord(R8EcTransport &ec, R8Clock &clock,
                    std::uint8_t addr, std::uint8_t reg,
                    std::uint16_t &out, R8EcSmbStats *stats) {
    out = 0;
    unsigned launches = 0;
    unsigned polls = 0;
    bool retried = false;
    for (int attempt = 0; attempt < 2; ++attempt) {
        ++launches;
        int rc = ec.writeEcRamByte(0, 0x02, addr);
        if (rc != 0) return rc;
        rc = ec.writeEcRamByte(0, 0x03, reg);
        if (rc != 0) return rc;
        rc = ec.writeEcRamByte(0, 0x00, 0x09);
        if (rc != 0) return rc;

        bool hit50 = false;
        rc = pollEcSmbReady(ec, clock, hit50, polls);
        if (rc == 1) {
            retried = true;
            if (attempt == 0) continue;
            rc = -ETIMEDOUT;
        }
        if (stats) {
            stats->launches = launches;
            stats->polls = polls;
            stats->retriedAtPoll50 = retried;
        }
        if (rc != 0) return rc;
        std::uint8_t lo = 0, hi = 0;
        rc = ec.readEcRamByte(0, 0x04, lo);
        if (rc != 0) return rc;
        rc = ec.readEcRamByte(0, 0x05, hi);
        if (rc != 0) return rc;
        out = static_cast<std::uint16_t>(static_cast<unsigned>(lo) | (static_cast<unsigned>(hi) << 8));
        return 0;
    }
    return -ETIMEDOUT;
}

int r8EcSmbWriteWord(R8EcTransport &ec, R8Clock &clock,
                     std::uint8_t addr, std::uint8_t reg, std::uint16_t value,
                     R8EcSmbStats *stats) {
    unsigned launches = 0;
    unsigned polls = 0;
    bool retried = false;
    for (int attempt = 0; attempt < 2; ++attempt) {
        ++launches;
        int rc = ec.writeEcRamByte(0, 0x02, addr);
        if (rc != 0) return rc;
        rc = ec.writeEcRamByte(0, 0x03, reg);
        if (rc != 0) return rc;
        rc = ec.writeEcRamByte(0, 0x04, static_cast<std::uint8_t>(value & 0xFFu));
        if (rc != 0) return rc;
        rc = ec.writeEcRamByte(0, 0x05, static_cast<std::uint8_t>((value >> 8) & 0xFFu));
        if (rc != 0) return rc;
        rc = ec.writeEcRamByte(0, 0x00, 0x08);
        if (rc != 0) return rc;

        bool hit50 = false;
        rc = pollEcSmbReady(ec, clock, hit50, polls);
        if (rc == 1) {
            retried = true;
            if (attempt == 0) continue;
            rc = -ETIMEDOUT;
        }
        if (stats) {
            stats->launches = launches;
            stats->polls = polls;
            stats->retriedAtPoll50 = retried;
        }
        return rc;
    }
    return -ETIMEDOUT;
}

int r8EcSmbReadBlock(R8EcTransport &ec, R8Clock &clock,
                     std::uint8_t addr, std::uint8_t reg,
                     std::uint8_t *buf, std::size_t len,
                     R8EcSmbStats *stats) {
    if (!buf || len == 0 || len > 32u) return -EINVAL;
    std::memset(buf, 0, len);
    unsigned launches = 0;
    unsigned polls = 0;
    bool retried = false;
    for (int attempt = 0; attempt < 2; ++attempt) {
        ++launches;
        int rc = ec.writeEcRamByte(0, 0x24, static_cast<std::uint8_t>(len));
        if (rc != 0) return rc;
        rc = ec.writeEcRamByte(0, 0x02, addr);
        if (rc != 0) return rc;
        rc = ec.writeEcRamByte(0, 0x03, reg);
        if (rc != 0) return rc;
        rc = ec.writeEcRamByte(0, 0x00, 0x0B);
        if (rc != 0) return rc;

        bool hit50 = false;
        rc = pollEcSmbReady(ec, clock, hit50, polls);
        if (rc == 1) {
            retried = true;
            if (attempt == 0) continue;
            rc = -ETIMEDOUT;
        }
        if (stats) {
            stats->launches = launches;
            stats->polls = polls;
            stats->retriedAtPoll50 = retried;
        }
        if (rc != 0) return rc;
        for (std::size_t i = 0; i < len; ++i) {
            rc = ec.readEcRamByte(0, static_cast<std::uint8_t>(0x04u + i), buf[i]);
            if (rc != 0) {
                std::memset(buf, 0, len);
                return rc;
            }
        }
        return 0;
    }
    return -ETIMEDOUT;
}

int r8EcSmbWriteBlock(R8EcTransport &ec, R8Clock &clock,
                      std::uint8_t addr, std::uint8_t reg,
                      const std::uint8_t *buf, std::size_t len,
                      R8EcSmbStats *stats) {
    if (!buf || len == 0 || len > 32u) return -EINVAL;
    unsigned launches = 0;
    unsigned polls = 0;
    bool retried = false;
    for (int attempt = 0; attempt < 2; ++attempt) {
        ++launches;
        int rc = ec.writeEcRamByte(0, 0x24, static_cast<std::uint8_t>(len));
        if (rc != 0) return rc;
        rc = ec.writeEcRamByte(0, 0x02, addr);
        if (rc != 0) return rc;
        rc = ec.writeEcRamByte(0, 0x03, reg);
        if (rc != 0) return rc;
        for (std::size_t i = 0; i < len; ++i) {
            rc = ec.writeEcRamByte(0, static_cast<std::uint8_t>(0x04u + i), buf[i]);
            if (rc != 0) return rc;
        }
        rc = ec.writeEcRamByte(0, 0x00, 0x0A);
        if (rc != 0) return rc;

        bool hit50 = false;
        rc = pollEcSmbReady(ec, clock, hit50, polls);
        if (rc == 1) {
            retried = true;
            if (attempt == 0) continue;
            rc = -ETIMEDOUT;
        }
        if (stats) {
            stats->launches = launches;
            stats->polls = polls;
            stats->retriedAtPoll50 = retried;
        }
        return rc;
    }
    return -ETIMEDOUT;
}

// ===========================================================================
// Body 7: TRX50 am5_tuners (AM5 Tuners)
// ===========================================================================
int r8Am5TunersDecodeSignedMag(std::uint8_t raw) {
    const int mag = static_cast<int>(raw & 0x7Fu);
    return (raw & 0x80u) ? mag : -mag;
}

std::uint8_t r8Am5TunersEncodeSignedMag(int value) {
    if (value > 127) value = 127;
    if (value < -127) value = -127;
    // Verified against raw ELF 0x6d8716..0x6d8723 (#57):
    // v == 0 -> 0x00; strictly positive v > 0 -> 0x80 | v; negative v < 0 -> (-v).
    if (value > 0) return static_cast<std::uint8_t>(0x80u | static_cast<unsigned>(value));
    return static_cast<std::uint8_t>(-value);
}

const std::array<R8Am5TunerFieldMeta, 11> &r8Am5TunerFieldsMeta() {
    static const std::array<R8Am5TunerFieldMeta, 11> kFields = {{
        {"lineEdit",    "D5_A_TEST",  0x28u, 0x01u, false},
        {"lineEdit_2",  "D5_B_TEST",  0x28u, 0x02u, false},
        {"lineEdit_3",  "SMU_R0",     0x24u, 0x01u, false},
        {"lineEdit_4",  "SMU_R1",     0x24u, 0x02u, false},
        {"lineEdit_5",  "SMU_R2",     0x24u, 0x03u, false},
        {"lineEdit_6",  "AT14",       0x22u, 0x01u, false},
        {"lineEdit_7",  "AT16",       0x22u, 0x02u, false},
        {"lineEdit_8",  "AT17",       0x22u, 0x03u, false},
        {"lineEdit_9",  "P_25_TEST",  0x28u, 0x01u, true},
        {"lineEdit_10", "P_25_TEST2", 0x28u, 0x02u, true},
        {"lineEdit_11", "P_25_TEST3", 0x28u, 0x03u, true}
    }};
    return kFields;
}

const std::array<R8Am5TunerFlagMeta, 11> &r8Am5TunerFlagsMeta() {
    static const std::array<R8Am5TunerFlagMeta, 11> kFlags = {{
        {"checkBox_4",  "EC_TEST1",      true,  0x5Cu, 0x01u, false, false},
        {"checkBox",    "P_25_TEST_EN",  false, 0x5Cu, 0x02u, false, true},
        {"checkBox_2",  "P_25_TEST2_EN", false, 0x5Cu, 0x04u, false, false},
        {"checkBox_3",  "P_25_TEST3_EN", false, 0x5Cu, 0x08u, false, false},
        {"checkBox_5",  "EC_A_DIO",      false, 0x5Cu, 0x10u, false, false},
        {"checkBox_6",  "EC_Control",    false, 0x5Cu, 0x20u, false, false},
        {"checkBox_7",  "EC_Control_2",  false, 0x5Cu, 0x40u, false, false},
        {"checkBox_8",  "EC_Control_3",  false, 0x5Cu, 0x80u, false, false},
        {"checkBox_9",  "EC_A_VSS_40",   true,  0x5Du, 0x02u, false, false},
        {"checkBox_10", "ZX_BW_EC",      true,  0x5Du, 0x04u, false, false},
        {"checkBox_11", "Raise RComp",   false, 0x5Du, 0x10u, true,  false}
    }};
    return kFlags;
}

namespace {

std::string formatAm5TunerSmbDetail(const char *opDesc,
                                    const R8Am5TunerFieldMeta &field,
                                    int rc) {
    if (rc == -ENXIO) {
        return std::string("ECSMB ") + opDesc + " NACK (device absent at 0x" +
               formatHexByte2(field.smbAddr) + ") on " + field.label;
    }
    return std::string("ECSMB ") + opDesc + " failed on " + field.label;
}

} // namespace

R8Am5TunersController::R8Am5TunersController(R8EcTransport *ec, R8Clock *clock)
    : ec_(ec), clock_(clock) {}

R8Am5TunersOpResult R8Am5TunersController::refresh() {
    R8Am5TunersOpResult res;
    if (!ec_ || !clock_) {
        res.error = -ENODEV;
        res.detail = "Missing EC transport";
        return res;
    }

    R8Am5TunersState state;
    const auto &fields = r8Am5TunerFieldsMeta();
    for (std::size_t i = 0; i < 8; ++i) {
        std::uint8_t raw = 0;
        const int rc = r8EcSmbReadByte(*ec_, *clock_, fields[i].smbAddr, fields[i].smbReg, raw);
        if (rc != 0) {
            res.error = rc;
            res.detail = formatAm5TunerSmbDetail("read", fields[i], rc);
            return res;
        }
        state.values[i] = r8Am5TunersDecodeSignedMag(raw);
    }

    {
        Am5TunersMuxGuard mux(ec_, &res.muxRestored);
        int rc = mux.engage();
        if (rc != 0) {
            res.error = rc;
            res.detail = "Failed to engage EC[0,0x28] mux";
        } else {
            for (std::size_t i = 8; i < 11; ++i) {
                std::uint8_t raw = 0;
                rc = r8EcSmbReadByte(*ec_, *clock_, fields[i].smbAddr, fields[i].smbReg, raw);
                if (rc != 0) {
                    res.error = rc;
                    res.detail = formatAm5TunerSmbDetail("muxed read", fields[i], rc);
                    break;
                }
                state.values[i] = r8Am5TunersDecodeSignedMag(raw);
            }
            if (res.error == 0) {
                rc = mux.restore();
                if (rc != 0) {
                    res.error = rc;
                    res.detail = "Failed to restore EC[0,0x28] mux";
                }
            }
        }
    }
    if (res.error != 0) {
        return res;
    }

    std::uint8_t b5c = 0, b5d = 0;
    int rc = ec_->readEcRamByte(2, 0x5Cu, b5c);
    if (rc != 0) {
        res.error = rc;
        res.detail = "Failed to read EC[2,0x5C]";
        return res;
    }
    rc = ec_->readEcRamByte(2, 0x5Du, b5d);
    if (rc != 0) {
        res.error = rc;
        res.detail = "Failed to read EC[2,0x5D]";
        return res;
    }
    state.rawReg5c = b5c;
    state.rawReg5d = b5d;

    const auto &flags = r8Am5TunerFlagsMeta();
    for (std::size_t i = 0; i < flags.size(); ++i) {
        const std::uint8_t regVal = (flags[i].ecPage2Reg == 0x5Cu) ? b5c : b5d;
        const bool bitSet = (regVal & flags[i].bitMask) != 0;
        state.flags[i] = flags[i].inverted ? !bitSet : bitSet;
    }

    res.state = state;
    res.error = 0;
    return res;
}

R8Am5TunersOpResult R8Am5TunersController::apply(const R8Am5TunersState &desired,
                                                 bool strictRange) {
    R8Am5TunersOpResult res;
    if (!ec_ || !clock_) {
        res.error = -ENODEV;
        res.detail = "Missing EC transport";
        return res;
    }

    const auto &fields = r8Am5TunerFieldsMeta();
    if (strictRange) {
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (desired.values[i] < -127 || desired.values[i] > 127) {
                res.error = -ERANGE;
                res.detail = std::string("Value out of range [-127,127] for ") + fields[i].label;
                return res;
            }
        }
    }

    res.writeAttempted = true;
    for (std::size_t i = 0; i < 8; ++i) {
        const std::uint8_t enc = r8Am5TunersEncodeSignedMag(desired.values[i]);
        const int rc = r8EcSmbWriteByte(*ec_, *clock_, fields[i].smbAddr, fields[i].smbReg, enc);
        if (rc != 0) {
            res.error = rc;
            res.detail = formatAm5TunerSmbDetail("write", fields[i], rc);
            return res;
        }
    }

    {
        Am5TunersMuxGuard mux(ec_, &res.muxRestored);
        int rc = mux.engage();
        if (rc != 0) {
            res.error = rc;
            res.detail = "Failed to engage EC[0,0x28] mux";
        } else {
            for (std::size_t i = 8; i < 11; ++i) {
                const std::uint8_t enc = r8Am5TunersEncodeSignedMag(desired.values[i]);
                rc = r8EcSmbWriteByte(*ec_, *clock_, fields[i].smbAddr, fields[i].smbReg, enc);
                if (rc != 0) {
                    res.error = rc;
                    res.detail = formatAm5TunerSmbDetail("muxed write", fields[i], rc);
                    break;
                }
            }
            if (res.error == 0) {
                rc = mux.restore();
                if (rc != 0) {
                    res.error = rc;
                    res.detail = "Failed to restore EC[0,0x28] mux";
                }
            }
        }
    }
    if (res.error != 0) {
        return res;
    }

    std::uint8_t cur5d = 0;
    int rc = ec_->readEcRamByte(2, 0x5Du, cur5d);
    if (rc != 0) {
        res.error = rc;
        res.detail = "Failed to read EC[2,0x5D] before apply";
        return res;
    }

    std::uint8_t new5c = 0;
    std::uint8_t new5d = cur5d;
    bool checkBoxEnabled = false;
    const auto &flags = r8Am5TunerFlagsMeta();
    for (std::size_t i = 0; i < flags.size(); ++i) {
        const bool wantBit = flags[i].inverted ? !desired.flags[i] : desired.flags[i];
        if (flags[i].ecPage2Reg == 0x5Cu) {
            if (wantBit) new5c = static_cast<std::uint8_t>(new5c | flags[i].bitMask);
            if (flags[i].hasReg59SideEffect) checkBoxEnabled = desired.flags[i];
        } else {
            if (wantBit) new5d = static_cast<std::uint8_t>(new5d | flags[i].bitMask);
            else new5d = static_cast<std::uint8_t>(new5d & ~flags[i].bitMask);
        }
    }
    if (checkBoxEnabled) {
        new5d = static_cast<std::uint8_t>(new5d & ~0x08u);
    }

    if ((rc = ec_->writeEcRamByte(2, 0x58u, 0xFEu)) != 0) {
        res.error = rc;
        return res;
    }
    if ((rc = ec_->writeEcRamByte(2, 0x5Cu, new5c)) != 0) {
        res.error = rc;
        return res;
    }
    if ((rc = ec_->writeEcRamByte(2, 0x59u, checkBoxEnabled ? 0x18u : 0x10u)) != 0) {
        res.error = rc;
        return res;
    }
    if ((rc = ec_->writeEcRamByte(2, 0x5Du, new5d)) != 0) {
        res.error = rc;
        return res;
    }

    R8Am5TunersOpResult rb = refresh();
    rb.writeAttempted = true;
    return rb;
}

// ===========================================================================
// Body 8: TRX50 am5_vrm_module + vrm192c
// ===========================================================================
R8Am5VrmInstanceConfig r8Am5VrmVCore0Config() {
    R8Am5VrmInstanceConfig cfg;
    cfg.address = 0x84u;
    cfg.title = "TR5 VCore0 Tuners";
    return cfg;
}

R8Am5VrmInstanceConfig r8Am5VrmVCore1Config() {
    R8Am5VrmInstanceConfig cfg;
    cfg.address = 0x90u;
    cfg.title = "TR5 VCore1 Tuners";
    return cfg;
}

const std::array<const char *, 4> &r8Am5VrmIoutScaleItems() {
    static const std::array<const char *, 4> kItems = {{"100%", "75%", "50%", "25%"}};
    return kItems;
}

const std::array<const char *, 2> &r8Am5VrmTempScaleItems() {
    static const std::array<const char *, 2> kItems = {{"100%", "50%"}};
    return kItems;
}

const std::array<const char *, 16> &r8Am5VrmSlewUpItems() {
    static const std::array<const char *, 16> kItems = {{
        "2.5 mV/uS", "5 mV/uS", "7.5 mV/uS", "10 mV/uS",
        "12.5 mV/uS", "15 mV/uS", "17.5 mV/uS", "20 mV/uS",
        "22.5 mV/uS", "25 mV/uS", "27.5 mV/uS", "30 mV/uS",
        "32.5 mV/uS", "35 mV/uS", "37.5 mV/uS", "40 mV/uS"
    }};
    return kItems;
}

const std::array<const char *, 16> &r8Am5VrmSlewDownItems() {
    static const std::array<const char *, 16> kItems = {{
        "Same as Up", "0.25 of Up", "0.5 of Up", "0.75 of Up",
        "1 of Up", "1.25 of Up", "1.5 of Up", "1.75 of Up",
        "2 of Up", "2.25 of Up", "2.5 of Up", "2.75 of Up",
        "3 of Up", "3.25 of Up", "3.5 of Up", "3.75 of Up"
    }};
    return kItems;
}

int r8Vrm192cDecodeExponent(std::uint8_t voutMode) {
    const int raw5 = static_cast<int>(voutMode & 0x1Fu);
    return (raw5 & 0x10) ? (raw5 - 32) : raw5;
}

int r8Vrm192cDecodeLinear16Mv(std::uint16_t raw, int exponent) {
    // Exact ELF vrm192c::rd_vmin/rd_vmax float32 cvttss2si truncation (R10 D-01).
    const float scale = static_cast<float>(std::ldexp(1.0, exponent));
    const float mv = static_cast<float>(raw) * scale * 1000.0f;
    return static_cast<int>(mv);
}

std::uint16_t r8Vrm192cEncodeLinear16Mv(int mv, int exponent) {
    if (mv <= 0) return 0;
    const double step = std::ldexp(1.0, exponent);
    const double raw = (static_cast<double>(mv) / 1000.0) / step;
    if (raw <= 0.0) return 0;
    if (raw >= 65535.0) return 65535u;
    return static_cast<std::uint16_t>(raw);
}

double r8Vrm192cDecodeGamerLl(std::uint16_t raw) {
    const double v = static_cast<double>(raw) * 5.0 / 256.0;
    return (v > 19.98) ? 19.98 : v;
}

std::uint16_t r8Vrm192cEncodeGamerLl(double mohms) {
    if (mohms <= 0.0) return 0;
    if (mohms > 19.98) return 0x03FEu;
    return static_cast<std::uint16_t>(mohms * 256.0 / 5.0);
}

int r8Vrm192cDecodeFrequencyKhz(std::uint16_t raw) {
    return 2 * static_cast<int>(raw) - 4096;
}

std::uint16_t r8Vrm192cEncodeFrequencyKhz(int khz) {
    if (khz < 250) khz = 250;
    return static_cast<std::uint16_t>(((khz - 250) / 2) + 0x087D);
}

R8Am5VrmController::R8Am5VrmController(R8EcTransport *ec, R8Clock *clock,
                                       const R8Am5VrmInstanceConfig &config)
    : ec_(ec),
      clock_(clock),
      config_(config),
      calibrated_(false),
      voutModeRaw_(0x17u),
      voutExponent_(-9) {}

int R8Am5VrmController::readMfrSubBlock(std::uint8_t sub, std::uint16_t &outVal) {
    outVal = 0;
    const std::uint8_t tx[4] = {0x00u, sub, 0x00u, 0x00u};
    int rc = r8EcSmbWriteBlock(*ec_, *clock_, config_.address, 0xCDu, tx, 4);
    if (rc != 0) return rc;
    std::uint8_t rx[4] = {0};
    rc = r8EcSmbReadBlock(*ec_, *clock_, config_.address, 0xCDu, rx, 4);
    if (rc != 0) return rc;
    // Real ELF vrm192c::rd_{gamer_ll,slew_rate,...}: trailing {0,0,0,0} write releases MFR reg 0xCD latch.
    const std::uint8_t clearBuf[4] = {0u, 0u, 0u, 0u};
    rc = r8EcSmbWriteBlock(*ec_, *clock_, config_.address, 0xCDu, clearBuf, 4);
    if (rc != 0) return rc;
    outVal = static_cast<std::uint16_t>(static_cast<unsigned>(rx[2]) |
                                        (static_cast<unsigned>(rx[3]) << 8));
    return 0;
}

int R8Am5VrmController::writeMfrSubBlock(std::uint8_t sub, std::uint16_t val) {
    const std::uint8_t tx[4] = {
        0x01u, sub,
        static_cast<std::uint8_t>(val & 0xFFu),
        static_cast<std::uint8_t>((val >> 8) & 0xFFu)
    };
    int rc = r8EcSmbWriteBlock(*ec_, *clock_, config_.address, 0xCDu, tx, 4);
    if (rc != 0) return rc;
    const std::uint8_t clearBuf[4] = {0, 0, 0, 0};
    return r8EcSmbWriteBlock(*ec_, *clock_, config_.address, 0xCDu, clearBuf, 4);
}

int R8Am5VrmController::readSingleRail(std::uint8_t page, R8Am5VrmRailState &out) {
    int rc = r8EcSmbWriteByte(*ec_, *clock_, config_.address, 0x00u, page);
    if (rc != 0) return rc;

    std::uint16_t w = 0;
    if ((rc = r8EcSmbReadWord(*ec_, *clock_, config_.address, 0x2Bu, w)) != 0) return rc;
    out.vMinMv = r8Vrm192cDecodeLinear16Mv(w, voutExponent_);

    if ((rc = r8EcSmbReadWord(*ec_, *clock_, config_.address, 0x24u, w)) != 0) return rc;
    out.vMaxMv = r8Vrm192cDecodeLinear16Mv(w, voutExponent_);

    if ((rc = readMfrSubBlock(0x07u, w)) != 0) return rc;
    out.gamerLlMOhms = r8Vrm192cDecodeGamerLl(w);

    if ((rc = readMfrSubBlock(0x01u, w)) != 0) return rc;
    out.ioutScaleIdx = static_cast<int>(w > 3u ? 3u : w);

    if ((rc = readMfrSubBlock(0x02u, w)) != 0) return rc;
    out.tempScaleIdx = static_cast<int>(w > 1u ? 1u : w);

    if ((rc = readMfrSubBlock(0x05u, w)) != 0) return rc;
    out.slewUpIdx = static_cast<int>(w & 0x0Fu);
    out.slewDownIdx = static_cast<int>((w >> 4) & 0x0Fu);

    if ((rc = r8EcSmbReadWord(*ec_, *clock_, config_.address, 0x33u, w)) != 0) return rc;
    out.frequencyKhz = r8Vrm192cDecodeFrequencyKhz(w);
    return 0;
}

R8Am5VrmOpResult R8Am5VrmController::initialize() {
    R8Am5VrmOpResult res;
    res.state.address = config_.address;
    res.state.title = config_.title;
    if (!ec_ || !clock_) {
        res.error = -ENODEV;
        res.detail = "Missing EC transport";
        return res;
    }

    std::uint8_t rawVoutMode = voutModeRaw_;
    {
        R8EcArbitrationGuard guard(ec_, &res.resumeError);
        if (guard.acquireError() != 0) {
            res.error = guard.acquireError();
            res.detail = "stopEc() failed before VOUT_MODE calibration";
            return res;
        }
        int rc = r8EcSmbWriteByte(*ec_, *clock_, config_.address, 0x00u, 0x00u);
        if (rc == 0) {
            rc = r8EcSmbReadByte(*ec_, *clock_, config_.address, 0x20u, rawVoutMode);
        }
        res.error = rc;
    }
    if (res.error != 0) {
        res.detail = (res.error == -ENXIO)
            ? ("VRM192C NACK (device absent at 0x" + formatHexByte2(config_.address) +
               ") during VOUT_MODE read")
            : "VOUT_MODE read failed";
        return res;
    }
    if (res.resumeError != 0) {
        res.error = res.resumeError;
        res.detail = "startEc() failed after VOUT_MODE calibration";
        return res;
    }

    voutModeRaw_ = rawVoutMode;
    voutExponent_ = r8Vrm192cDecodeExponent(voutModeRaw_);
    calibrated_ = true;
    return refresh();
}

R8Am5VrmOpResult R8Am5VrmController::refresh() {
    R8Am5VrmOpResult res;
    res.state.address = config_.address;
    res.state.title = config_.title;
    res.state.voutModeRaw = voutModeRaw_;
    res.state.voutExponent = voutExponent_;
    if (!ec_ || !clock_) {
        res.error = -ENODEV;
        res.detail = "Missing EC transport";
        return res;
    }

    R8Am5VrmRailState vcore;
    R8Am5VrmRailState vsoc;
    {
        R8EcArbitrationGuard guard(ec_, &res.resumeError);
        if (guard.acquireError() != 0) {
            res.error = guard.acquireError();
            res.detail = "stopEc() failed before refresh";
            return res;
        }
        int rc = readSingleRail(0x00u, vcore);
        if (rc == 0) rc = readSingleRail(0x01u, vsoc);
        res.error = rc;
    }

    if (res.error != 0) {
        res.detail = (res.error == -ENXIO)
            ? ("VRM192C NACK (device absent at 0x" + formatHexByte2(config_.address) +
               ") during refresh")
            : "VRM192C refresh failed";
        return res;
    }
    if (res.resumeError != 0) {
        res.error = res.resumeError;
        res.detail = "startEc() failed after refresh";
        return res;
    }
    res.state.vcore = vcore;
    res.state.vsoc = vsoc;
    return res;
}

R8Am5VrmOpResult R8Am5VrmController::applyRail(int railIndex, const R8Am5VrmRailState &desired) {
    R8Am5VrmOpResult res;
    res.state.address = config_.address;
    res.state.title = config_.title;
    res.state.voutModeRaw = voutModeRaw_;
    res.state.voutExponent = voutExponent_;

    if (railIndex != 0 && railIndex != 1) {
        res.error = -EINVAL;
        res.detail = "Invalid rail index (expected 0=VCore or 1=VSOC)";
        return res;
    }
    if (desired.vMinMv < 0 || desired.vMaxMv < 0 ||
        !std::isfinite(desired.gamerLlMOhms) || desired.gamerLlMOhms < 0.0 ||
        desired.ioutScaleIdx < 0 || desired.ioutScaleIdx > 3 ||
        desired.tempScaleIdx < 0 || desired.tempScaleIdx > 1 ||
        desired.slewUpIdx < 0 || desired.slewUpIdx > 15 ||
        desired.slewDownIdx < 0 || desired.slewDownIdx > 15 ||
        desired.frequencyKhz < 250) {
        res.error = -EINVAL;
        res.detail = "Out-of-range VRM192C rail parameter";
        return res;
    }
    if (!ec_ || !clock_) {
        res.error = -ENODEV;
        res.detail = "Missing EC transport";
        return res;
    }

    const std::uint8_t page = static_cast<std::uint8_t>(railIndex);
    {
        R8EcArbitrationGuard guard(ec_, &res.resumeError);
        if (guard.acquireError() != 0) {
            res.error = guard.acquireError();
            res.detail = "stopEc() failed before applyRail";
            return res;
        }
        res.writeAttempted = true;
        int rc = r8EcSmbWriteByte(*ec_, *clock_, config_.address, 0x00u, page);
        if (rc == 0) {
            rc = r8EcSmbWriteWord(*ec_, *clock_, config_.address, 0x2Bu,
                                  r8Vrm192cEncodeLinear16Mv(desired.vMinMv, voutExponent_));
        }
        if (rc == 0) {
            rc = r8EcSmbWriteWord(*ec_, *clock_, config_.address, 0x24u,
                                  r8Vrm192cEncodeLinear16Mv(desired.vMaxMv, voutExponent_));
        }
        if (rc == 0) {
            rc = writeMfrSubBlock(0x07u, r8Vrm192cEncodeGamerLl(desired.gamerLlMOhms));
        }
        if (rc == 0) {
            rc = writeMfrSubBlock(0x01u, static_cast<std::uint16_t>(desired.ioutScaleIdx));
        }
        if (rc == 0) {
            rc = writeMfrSubBlock(0x02u, static_cast<std::uint16_t>(desired.tempScaleIdx));
        }
        if (rc == 0) {
            const std::uint16_t packedSlew = static_cast<std::uint16_t>(
                (static_cast<unsigned>(desired.slewUpIdx) & 0x0Fu) |
                ((static_cast<unsigned>(desired.slewDownIdx) & 0x0Fu) << 4));
            rc = writeMfrSubBlock(0x05u, packedSlew);
        }
        if (rc == 0) {
            rc = r8EcSmbWriteWord(*ec_, *clock_, config_.address, 0x33u,
                                  r8Vrm192cEncodeFrequencyKhz(desired.frequencyKhz));
        }
        res.error = rc;
    }

    if (res.error != 0) {
        res.detail = (res.error == -ENXIO)
            ? ("VRM192C NACK (device absent at 0x" + formatHexByte2(config_.address) +
               ") during rail write")
            : "VRM192C rail write failed";
        return res;
    }
    if (res.resumeError != 0) {
        res.error = res.resumeError;
        res.detail = "startEc() failed after VRM192C write";
        return res;
    }

    R8Am5VrmOpResult rb = refresh();
    rb.writeAttempted = true;
    rb.readbackVerified = (rb.error == 0 && rb.resumeError == 0);
    return rb;
}

// ===========================================================================
// Offline Capture Decoders for board_panel_registry.h (r8UnportedActions())
// ===========================================================================
namespace {

using capture_json::Json;
using capture_json::check;

void decodeR8ArcMonitor(const Json &inputs, BoardPanelResult &result,
                        const std::map<std::string, std::string> *) {
    result.panel = "arc_pm0";
    const std::uint32_t ctlInitRc =
        inputs.has("ctl_init_result") ? capture_json::uint(inputs.at("ctl_init_result"), 0xFFFFFFFFu) : 0u;
    if (ctlInitRc != 0u) {
        result.fields.emplace_back("status", "ARC Monitor status", formatHex32(ctlInitRc),
                                   ctlInitRc == 0x40000026u ? "igcl_load_error" : "no_device");
        result.fields.emplace_back("dialog", "Error dialog", "No Device!", "No Device!");
        result.fields.emplace_back("process_exit_avoided", "Process exit(0) avoided", "true", "true");
        return;
    }

    const double eGpu0 = jsonDouble(inputs.at("gpu_energy_0_j"));
    const double eGpu1 = jsonDouble(inputs.at("gpu_energy_1_j"));
    const double eVram0 = jsonDouble(inputs.at("vram_energy_0_j"));
    const double eVram1 = jsonDouble(inputs.at("vram_energy_1_j"));
    const std::int64_t dtNs = static_cast<std::int64_t>(capture_json::uint(inputs.at("dt_ns"), 0xFFFFFFFFu));

    R8ArcMonitorController ctrl(nullptr);
    (void)ctrl.computeGpuPowerW(eGpu0, 0);
    const double gpuW = ctrl.computeGpuPowerW(eGpu1, dtNs);
    (void)ctrl.computeVramPowerW(eVram0, 0);
    const double vramW = ctrl.computeVramPowerW(eVram1, dtNs);

    result.fields.emplace_back("status", "ARC Monitor status", "0x00000000", "ok");
    result.fields.emplace_back("gpu_power_w", "Gpu Power", formatFixed(gpuW, 3), formatFixed(gpuW, 2) + " W");
    result.fields.emplace_back("vram_power_w", "VRAM Power", formatFixed(vramW, 3), formatFixed(vramW, 2) + " W");
    if (inputs.has("gpu_temp_c")) {
        const double t = jsonDouble(inputs.at("gpu_temp_c"));
        result.fields.emplace_back("gpu_temp_c", "Gpu Temp", formatFixed(t, 1), formatFixed(t, 1) + " C");
    }
    result.fields.emplace_back("ctl_close_called", "ctlClose cleanup", "true", "true");
}

void decodeR8CryoPoll(const Json &inputs, BoardPanelResult &result,
                      const std::map<std::string, std::string> *) {
    result.panel = "intel_cryo_cooler";
    if (inputs.has("connected") && !jsonBool(inputs.at("connected"))) {
        result.fields.emplace_back("status", "Cryo Cooler status", "-ENODEV", "Device not connected");
        result.fields.emplace_back("sigsegv_avoided", "Uninitialized pointer avoided", "true", "true");
        return;
    }

    const std::uint32_t hbBits = capture_json::uint(inputs.at("heartbeat_bits"), 0xFFFFFFFFu);
    const std::uint32_t vRaw = capture_json::uint(inputs.at("tec_voltage_raw"), 255u);
    const std::uint32_t aRaw = capture_json::uint(inputs.at("tec_current_raw"), 255u);
    const std::uint32_t fwRaw = capture_json::uint(inputs.at("fw_version_raw"), 0xFFFFu);
    const auto flags = r8CryoDecodeHeartbeatFlags(hbBits);

    result.fields.emplace_back("fw_version", "FW Version", formatHex32(fwRaw), r8CryoFormatFwVersion(fwRaw));
    result.fields.emplace_back("tec_voltage", "TEC Voltage", std::to_string(vRaw),
                               formatFixed(r8CryoDecodeTecVoltage(vRaw), 3) + " V");
    result.fields.emplace_back("tec_current", "TEC Current", std::to_string(aRaw),
                               formatFixed(r8CryoDecodeTecCurrent(aRaw), 3) + " A");
    const auto &names = r8CryoHeartbeatFlagNames();
    for (std::size_t i = 0; i < 18; ++i) {
        result.fields.emplace_back("hb_" + std::to_string(i), names[i],
                                   flags[i] ? "1" : "0", flags[i] ? "true" : "false");
    }
}

void decodeR8CryoApply(const Json &inputs, BoardPanelResult &result,
                       const std::map<std::string, std::string> *edits) {
    result.panel = "intel_cryo_cooler";
    const std::string mode = inputs.has("mode") ? jsonString(inputs.at("mode")) : "custom";
    R8CryoSettings s = (mode == "unregulated") ? r8CryoUnregulatedPreset() : R8CryoSettings();
    if (mode != "unregulated") {
        if (inputs.has("power_level")) s.powerLevel = capture_json::uint(inputs.at("power_level"), 1000u);
        if (inputs.has("setpoint_offset")) s.setpointOffset = static_cast<float>(jsonDouble(inputs.at("setpoint_offset")));
        if (inputs.has("p_coef")) s.pCoef = static_cast<float>(jsonDouble(inputs.at("p_coef")));
        if (inputs.has("i_coef")) s.iCoef = static_cast<float>(jsonDouble(inputs.at("i_coef")));
        if (inputs.has("d_coef")) s.dCoef = static_cast<float>(jsonDouble(inputs.at("d_coef")));
        if (inputs.has("target_cpu_temp")) s.targetCpuTemp = static_cast<float>(jsonDouble(inputs.at("target_cpu_temp")));
        if (inputs.has("thermistor_coef")) s.thermistorCoef = static_cast<float>(jsonDouble(inputs.at("thermistor_coef")));
        if (inputs.has("low_power_mode")) s.lowPowerMode = capture_json::uint(inputs.at("low_power_mode"), 1u);
        if (inputs.has("temp_sensor_mode")) s.tempSensorMode = capture_json::uint(inputs.at("temp_sensor_mode"), 1u);
    }
    if (edits) {
        const auto it = edits->find("lineEdit");
        if (it != edits->end()) {
            std::uint32_t pl = 0;
            check(parseStrictUint32(it->second, pl), "Invalid TEC Power Level");
            s.powerLevel = pl;
        }
    }
    std::string why;
    check(R8CryoCoolerController::validateSettings(s, why) == 0, why.c_str());

    std::uint8_t tx[8] = {0};
    r8CryoEncodeFrame(static_cast<std::uint8_t>(R8CryoCmd::SetPowerLevel), s.powerLevel, tx);
    result.fields.emplace_back("mode", "Cryo apply mode", mode, mode);
    result.fields.emplace_back("lineEdit", "TEC Power Level", std::to_string(s.powerLevel),
                               std::to_string(s.powerLevel));
    result.fields.emplace_back("lineEdit_2", "PID Point Offset ", formatFixed(s.setpointOffset, 3),
                               formatFixed(s.setpointOffset, 3));
    result.fields.emplace_back("tx_power_crc", "SetPowerLevel CRC16",
                               formatHexByte2(tx[7]) + formatHexByte2(tx[6]),
                               "0x" + formatHexByte2(tx[7]) + formatHexByte2(tx[6]));
}

void decodeR8DramRgbProbe(const Json &inputs, BoardPanelResult &result,
                          const std::map<std::string, std::string> *) {
    result.panel = "dimm_rgb";
    const auto &spds = inputs.at("spd_hits");
    check(spds.kind == Json::Array, "Expected spd_hits array");
    if (inputs.has("bus_error") && jsonBool(inputs.at("bus_error"))) {
        result.fields.emplace_back("boundary", "DRAM RGB boundary", "bus_fault", "bus_fault");
        return;
    }
    if (spds.items.empty()) {
        result.fields.emplace_back("boundary", "DRAM RGB boundary", "unsupported", "Not Supported!");
        return;
    }
    result.fields.emplace_back("boundary", "DRAM RGB boundary", "ok", "ok");
    for (std::size_t i = 0; i < spds.items.size(); ++i) {
        const std::uint8_t spd = static_cast<std::uint8_t>(capture_json::uint(spds.items[i], 255u));
        const std::uint8_t rgb = static_cast<std::uint8_t>(spd | 0x40u);
        result.fields.emplace_back("slot_" + std::to_string(i), "DRAM RGB slot",
                                   "0x" + formatHexByte(rgb), "Dimm " + formatHexByte(rgb));
    }
}

void decodeR8DramRgbApply(const Json &inputs, BoardPanelResult &result,
                          const std::map<std::string, std::string> *edits) {
    result.panel = "dimm_rgb";
    int r = static_cast<int>(capture_json::uint(inputs.at("red"), 255u));
    int g = static_cast<int>(capture_json::uint(inputs.at("green"), 255u));
    int b = static_cast<int>(capture_json::uint(inputs.at("blue"), 255u));
    if (edits) {
        if (edits->count("horizontalSlider")) check(parseStrictInt(edits->at("horizontalSlider"), r) && r >= 0 && r <= 255, "Invalid red");
        if (edits->count("horizontalSlider_2")) check(parseStrictInt(edits->at("horizontalSlider_2"), g) && g >= 0 && g <= 255, "Invalid green");
        if (edits->count("horizontalSlider_3")) check(parseStrictInt(edits->at("horizontalSlider_3"), b) && b >= 0 && b <= 255, "Invalid blue");
    }
    std::array<R8DramRgbLed, 8> leds;
    leds.fill(R8DramRgbLed{static_cast<std::uint8_t>(r), static_cast<std::uint8_t>(g),
                           static_cast<std::uint8_t>(b)});
    std::array<std::uint8_t, 24> packed;
    r8DramRgbPackLedsRbg(leds, packed);
    const std::string rbgTriple = formatHexByte2(packed[0]) + formatHexByte2(packed[1]) + formatHexByte2(packed[2]);
    result.fields.emplace_back("rbg_order_led0", "LED 0 wire bytes (R,B,G)", rbgTriple, rbgTriple);
    result.fields.emplace_back("direct_mode_ptr", "ENE Direct Mode ptr", "0x2080", "0x2080");
    result.fields.emplace_back("led_ram_ptr", "ENE LED RAM ptr", "0x0081", "0x0081");
}

void decodeR8SerialRecord(const Json &inputs, BoardPanelResult &result,
                          const std::map<std::string, std::string> *) {
    result.panel = "serial_mon";
    const auto &arr = inputs.at("samples");
    check(arr.kind == Json::Array, "Expected samples array");
    std::ostringstream csv;
    for (std::size_t i = 0; i < arr.items.size(); ++i) {
        csv << capture_json::uint(arr.items[i], 255u) << ",\n";
    }
    result.fields.emplace_back("pack_size", "Record pack size",
                               std::to_string(R8SerialRecordPackSize),
                               std::to_string(R8SerialRecordPackSize));
    result.fields.emplace_back("sample_count", "Captured samples",
                               std::to_string(arr.items.size()),
                               std::to_string(arr.items.size()));
    result.fields.emplace_back("dialog", "Completion dialog", "record.csv Saved!", "record.csv Saved!");
}

void decodeR8SerialSviDecode(const Json &inputs, BoardPanelResult &result,
                             const std::map<std::string, std::string> *) {
    result.panel = "serial_mon";
    const std::string csvIn = jsonString(inputs.at("decode_csv"));
    const R8SerialSviResult out = r8DecodeSviCsv(csvIn);
    if (out.error != 0) {
        result.fields.emplace_back("status", "SVI Decode status", "-ENODATA", "empty_input");
        return;
    }
    result.fields.emplace_back("status", "SVI Decode status", "0", "ok");
    result.fields.emplace_back("packet_count", "Decoded SVI packets",
                               std::to_string(out.packets.size()),
                               std::to_string(out.packets.size()));
    result.fields.emplace_back("dialog", "Completion dialog", out.dialogMessage, out.dialogMessage);
}

void decodeR8SerialSlewRate(const Json &inputs, BoardPanelResult &result,
                            const std::map<std::string, std::string> *) {
    result.panel = "serial_mon";
    const auto &arr = inputs.at("bytes");
    check(arr.kind == Json::Array, "Expected bytes array");
    std::vector<std::uint8_t> raw;
    raw.reserve(arr.items.size());
    for (std::size_t i = 0; i < arr.items.size(); ++i) {
        raw.push_back(static_cast<std::uint8_t>(capture_json::uint(arr.items[i], 255u)));
    }
    const R8SerialSlewResult out = r8DecodeSlewRateBytes(raw);
    if (out.error != 0) {
        result.fields.emplace_back("status", "Slew Rate status", "-ENODATA", out.detail);
        return;
    }
    result.fields.emplace_back("status", "Slew Rate status", "0", "ok");
    result.fields.emplace_back("sample_count", "Slew Rate points",
                               std::to_string(out.samples.size()),
                               std::to_string(out.samples.size()));
    result.fields.emplace_back("step_ns", "Sample interval", "440", "440 ns");
    result.fields.emplace_back("first_point", "First LE16 sample",
                               formatFixed(out.samples[0].rawCode, 0),
                               formatFixed(out.samples[0].timeNs, 0) + " ns: " +
                                   formatFixed(out.samples[0].rawCode, 0));
}

void decodeR8WheaMonitor(const Json &inputs, BoardPanelResult &result,
                         const std::map<std::string, std::string> *) {
    result.panel = "whea_monitor";
    const auto &arr = inputs.at("xml_lines");
    check(arr.kind == Json::Array, "Expected xml_lines array");
    std::vector<std::string> lines;
    lines.reserve(arr.items.size());
    for (std::size_t i = 0; i < arr.items.size(); ++i) lines.push_back(jsonString(arr.items[i]));
    const R8WheaReport rep = R8WheaMonitorController::parseLines(lines, nullptr);
    result.fields.emplace_back("status", "WHEA status", rep.status, rep.status);
    result.fields.emplace_back("total_recent", "Total WHEA Errors this boot",
                               std::to_string(rep.totalRecentBootErrors),
                               std::to_string(rep.totalRecentBootErrors));
    result.fields.emplace_back("recent_displayed", "Recent Boot rows (max 10)",
                               std::to_string(rep.recentBoot.size()),
                               std::to_string(rep.recentBoot.size()));
    result.fields.emplace_back("previous_displayed", "Previous Boot rows (max 3 dedup)",
                               std::to_string(rep.previousBoot.size()),
                               std::to_string(rep.previousBoot.size()));
    result.fields.emplace_back("malformed_skipped", "Malformed records skipped",
                               std::to_string(rep.malformedRecordsSkipped),
                               std::to_string(rep.malformedRecordsSkipped));
}

void decodeR8ForceSensorCompat(const Json &inputs, BoardPanelResult &result,
                               const std::map<std::string, std::string> *) {
    result.panel = "force_sensor_compat";
    const std::string ed = jsonString(inputs.at("edition"));
    R8ForceSensorEdition edition = R8ForceSensorEdition::LinuxElfR8;
    if (ed == "linux") edition = R8ForceSensorEdition::LegacyLinuxElf;
    else if (ed == "linux-r8") edition = R8ForceSensorEdition::LinuxElfR8;
    else if (ed == "windows") edition = R8ForceSensorEdition::WindowsPe;
    else check(false, "Unknown Force Sensor edition");

    const R8ForceSensorDispatchSpec spec = r8ForceSensorDispatch(edition);
    result.fields.emplace_back("widget_class", "Target widget class", spec.widgetClass, spec.widgetClass);
    result.fields.emplace_back("window_title", "Window title", spec.windowTitle, spec.windowTitle);
    result.fields.emplace_back("zone_count", "Zone count",
                               std::to_string(spec.zoneCount), std::to_string(spec.zoneCount));
    result.fields.emplace_back("overlay_size", "Overlay vector size",
                               std::to_string(spec.overlayVectorSize), std::to_string(spec.overlayVectorSize));
    result.fields.emplace_back("led_supported", "LED mode supported",
                               spec.supportsLedMode ? "true" : "false",
                               spec.supportsLedMode ? "true" : "false");
    if (inputs.has("baseboard_product")) {
        const bool vis = r8ForceSensorMenuVisible(edition, jsonString(inputs.at("baseboard_product")));
        result.fields.emplace_back("menu_visible", "Menu visible",
                                   vis ? "true" : "false", vis ? "true" : "false");
    }
}

void decodeR8ForceSensorLegacyPoll(const Json &inputs, BoardPanelResult &result,
                                   const std::map<std::string, std::string> *) {
    result.panel = "PressureChartWidget";
    const auto &raws = inputs.at("raw_adc16");
    check(raws.kind == Json::Array && raws.items.size() == 4u, "Expected 4 legacy ADC16 words");
    const auto spec = r8ForceSensorDispatch(R8ForceSensorEdition::LegacyLinuxElf);
    for (std::size_t i = 0; i < 4; ++i) {
        const std::uint16_t raw16 = static_cast<std::uint16_t>(capture_json::uint(raws.items[i], 65535u));
        int mv = 0, pct = 0;
        std::int64_t gf = 0;
        r8ForceSensorLegacyConvert(raw16, mv, pct, gf);
        result.fields.emplace_back("zone_" + std::to_string(i), spec.zoneNames[i],
                                   std::to_string(raw16),
                                   std::to_string(pct) + "% (" + std::to_string(gf) + "gf/cm2)");
    }
}

void decodeR8ForceSensorLegacyLed(const Json &inputs, BoardPanelResult &result,
                                  const std::map<std::string, std::string> *edits) {
    result.panel = "PressureChartWidget";
    const std::string ed = inputs.has("edition") ? jsonString(inputs.at("edition")) : "linux";
    int mode = static_cast<int>(capture_json::uint(inputs.at("led_mode"), 3u));
    if (edits && edits->count("led_mode")) {
        check(parseStrictInt(edits->at("led_mode"), mode) && mode >= 0 && mode <= 3, "Invalid LED mode");
    }
    if (ed == "linux-r8") {
        result.fields.emplace_back("status", "LED write status", "-EOPNOTSUPP", "Rejected on LinuxElfR8");
        return;
    }
    const auto &names = r8ForceSensorLegacyLedModeNames();
    result.fields.emplace_back("led_mode", "EC[1,0xA0] LED mode",
                               std::to_string(mode), names[static_cast<std::size_t>(mode)]);
}

void decodeR8Am5TunersRefresh(const Json &inputs, BoardPanelResult &result,
                              const std::map<std::string, std::string> *) {
    result.panel = "am5_tuners";
    ReplayEcTransport ec;
    VirtualClock clk;
    const auto &rawBytes = inputs.at("raw_fields");
    check(rawBytes.kind == Json::Array && rawBytes.items.size() == 11u, "Expected 11 raw_fields bytes");
    const auto &meta = r8Am5TunerFieldsMeta();
    for (std::size_t i = 0; i < 11; ++i) {
        const std::uint8_t b = static_cast<std::uint8_t>(capture_json::uint(rawBytes.items[i], 255u));
        const std::uint32_t key = (static_cast<std::uint32_t>(meta[i].muxed ? 1u : 0u) << 16) |
                                  (static_cast<std::uint32_t>(meta[i].smbAddr) << 8) | meta[i].smbReg;
        ec.smbDeviceRegs[key][0] = b;
    }
    ec.pages[2][0x5Cu] = static_cast<std::uint8_t>(capture_json::uint(inputs.at("ec2_5c"), 255u));
    ec.pages[2][0x5Du] = static_cast<std::uint8_t>(capture_json::uint(inputs.at("ec2_5d"), 255u));

    R8Am5TunersController ctrl(&ec, &clk);
    const R8Am5TunersOpResult op = ctrl.refresh();
    check(op.error == 0, op.detail.c_str());
    for (std::size_t i = 0; i < 11; ++i) {
        result.fields.emplace_back(meta[i].control, meta[i].label,
                                   std::to_string(op.state.values[i]),
                                   std::to_string(op.state.values[i]));
    }
    const auto &fmeta = r8Am5TunerFlagsMeta();
    for (std::size_t i = 0; i < 11; ++i) {
        result.fields.emplace_back(fmeta[i].control, fmeta[i].label,
                                   op.state.flags[i] ? "1" : "0",
                                   op.state.flags[i] ? "true" : "false",
                                   !fmeta[i].hiddenByDefault);
    }
}

void decodeR8Am5TunersApply(const Json &inputs, BoardPanelResult &result,
                            const std::map<std::string, std::string> *edits) {
    result.panel = "am5_tuners";
    ReplayEcTransport ec;
    VirtualClock clk;
    R8Am5TunersState desired;
    const auto &vals = inputs.at("values");
    check(vals.kind == Json::Array && vals.items.size() == 11u, "Expected 11 signed values");
    const auto &meta = r8Am5TunerFieldsMeta();
    for (std::size_t i = 0; i < 11; ++i) {
        desired.values[i] = jsonSignedInt(vals.items[i], -127, 127);
        if (edits && edits->count(meta[i].control)) {
            int ov = 0;
            check(parseStrictInt(edits->at(meta[i].control), ov), "Invalid am5_tuners edit");
            desired.values[i] = ov;
        }
    }
    const auto &fl = inputs.at("flags");
    check(fl.kind == Json::Array && fl.items.size() == 11u, "Expected 11 boolean flags");
    for (std::size_t i = 0; i < 11; ++i) desired.flags[i] = jsonBool(fl.items[i]);
    if (inputs.has("initial_ec2_5d")) {
        ec.pages[2][0x5Du] = static_cast<std::uint8_t>(capture_json::uint(inputs.at("initial_ec2_5d"), 255u));
    }

    R8Am5TunersController ctrl(&ec, &clk);
    const R8Am5TunersOpResult op = ctrl.apply(desired, true);
    check(op.error == 0, op.detail.c_str());
    result.fields.emplace_back("ec2_58", "Unlock strobe EC[2,0x58]",
                               "0x" + formatHexByte2(ec.pages[2][0x58u]),
                               "0x" + formatHexByte2(ec.pages[2][0x58u]));
    result.fields.emplace_back("ec2_59", "Side-effect EC[2,0x59]",
                               "0x" + formatHexByte2(ec.pages[2][0x59u]),
                               "0x" + formatHexByte2(ec.pages[2][0x59u]));
    result.fields.emplace_back("ec2_5c", "Commit EC[2,0x5C]",
                               "0x" + formatHexByte2(ec.pages[2][0x5Cu]),
                               "0x" + formatHexByte2(ec.pages[2][0x5Cu]));
    result.fields.emplace_back("ec2_5d", "Commit EC[2,0x5D]",
                               "0x" + formatHexByte2(ec.pages[2][0x5Du]),
                               "0x" + formatHexByte2(ec.pages[2][0x5Du]));
    result.fields.emplace_back("mux_restored", "Mux EC[0,0x28] restored",
                               op.muxRestored ? "true" : "false",
                               op.muxRestored ? "true" : "false");
}

void seedReplayVrmRail(ReplayEcTransport &ec, std::uint8_t addr, std::uint8_t page,
                       const Json &railObj) {
    const auto putWord = [&](std::uint8_t reg, std::uint16_t val) {
        const std::uint32_t k = (static_cast<std::uint32_t>(page) << 16) |
                                (static_cast<std::uint32_t>(addr) << 8) | reg;
        ec.smbDeviceRegs[k][0] = static_cast<std::uint8_t>(val & 0xFFu);
        ec.smbDeviceRegs[k][1] = static_cast<std::uint8_t>((val >> 8) & 0xFFu);
    };
    const auto putSub = [&](std::uint8_t sub, std::uint16_t val) {
        const std::uint32_t k = (static_cast<std::uint32_t>(page) << 16) |
                                (static_cast<std::uint32_t>(addr) << 8) | sub;
        ec.vrmMfrSubs[k] = val;
    };
    putWord(0x2Bu, static_cast<std::uint16_t>(capture_json::uint(railObj.at("vmin_raw"), 65535u)));
    putWord(0x24u, static_cast<std::uint16_t>(capture_json::uint(railObj.at("vmax_raw"), 65535u)));
    putWord(0x33u, static_cast<std::uint16_t>(capture_json::uint(railObj.at("freq_raw"), 65535u)));
    putSub(0x07u, static_cast<std::uint16_t>(capture_json::uint(railObj.at("gamer_ll_raw"), 65535u)));
    putSub(0x01u, static_cast<std::uint16_t>(capture_json::uint(railObj.at("iout_scale"), 3u)));
    putSub(0x02u, static_cast<std::uint16_t>(capture_json::uint(railObj.at("temp_scale"), 1u)));
    putSub(0x05u, static_cast<std::uint16_t>(capture_json::uint(railObj.at("slew_raw"), 255u)));
}

void emitVrmRailFields(const std::string &prefix, const R8Am5VrmRailState &r,
                       BoardPanelResult &result) {
    result.fields.emplace_back(prefix + "_vmin", prefix + " VMin",
                               std::to_string(r.vMinMv), std::to_string(r.vMinMv) + " mV");
    result.fields.emplace_back(prefix + "_vmax", prefix + " VMax",
                               std::to_string(r.vMaxMv), std::to_string(r.vMaxMv) + " mV");
    result.fields.emplace_back(prefix + "_gamer_ll", prefix + " Gamer LL",
                               formatFixed(r.gamerLlMOhms, 4), formatFixed(r.gamerLlMOhms, 3) + " mOhms");
    result.fields.emplace_back(prefix + "_iout_scale", prefix + " IOut Scale",
                               std::to_string(r.ioutScaleIdx),
                               r8Am5VrmIoutScaleItems()[static_cast<std::size_t>(r.ioutScaleIdx)]);
    result.fields.emplace_back(prefix + "_temp_scale", prefix + " Temp Scale",
                               std::to_string(r.tempScaleIdx),
                               r8Am5VrmTempScaleItems()[static_cast<std::size_t>(r.tempScaleIdx)]);
    result.fields.emplace_back(prefix + "_slew_up", prefix + " DVID Slew Up",
                               std::to_string(r.slewUpIdx),
                               r8Am5VrmSlewUpItems()[static_cast<std::size_t>(r.slewUpIdx)]);
    result.fields.emplace_back(prefix + "_slew_down", prefix + " DVID Slew Down",
                               std::to_string(r.slewDownIdx),
                               r8Am5VrmSlewDownItems()[static_cast<std::size_t>(r.slewDownIdx)]);
    result.fields.emplace_back(prefix + "_freq", prefix + " Frequency",
                               std::to_string(r.frequencyKhz), std::to_string(r.frequencyKhz) + " kHz");
}

void decodeR8Am5VrmRefresh(const Json &inputs, BoardPanelResult &result,
                           const std::map<std::string, std::string> *) {
    result.panel = "am5_vrm_module";
    const std::uint8_t addr = static_cast<std::uint8_t>(capture_json::uint(inputs.at("address"), 255u));
    R8Am5VrmInstanceConfig cfg;
    cfg.address = addr;
    cfg.title = inputs.has("title") ? jsonString(inputs.at("title"))
                                    : (addr == 0x84u ? "TR5 VCore0 Tuners"
                                                     : (addr == 0x90u ? "TR5 VCore1 Tuners" : "AM5 VRM Tuners"));

    ReplayEcTransport ec;
    VirtualClock clk;
    const std::uint8_t voutMode = static_cast<std::uint8_t>(capture_json::uint(inputs.at("vout_mode"), 255u));
    ec.smbDeviceRegs[(static_cast<std::uint32_t>(addr) << 8) | 0x20u][0] = voutMode;
    seedReplayVrmRail(ec, addr, 0, inputs.at("vcore"));
    seedReplayVrmRail(ec, addr, 1, inputs.at("vsoc"));

    R8Am5VrmController ctrl(&ec, &clk, cfg);
    const R8Am5VrmOpResult op = ctrl.initialize();
    check(op.error == 0 && op.resumeError == 0, op.detail.c_str());

    result.fields.emplace_back("title", "Window title", cfg.title, cfg.title);
    result.fields.emplace_back("address", "VRM192C address", "0x" + formatHexByte2(addr), "0x" + formatHexByte2(addr));
    result.fields.emplace_back("vout_exponent", "VOUT_MODE exponent",
                               std::to_string(op.state.voutExponent),
                               std::to_string(op.state.voutExponent));
    emitVrmRailFields("vcore", op.state.vcore, result);
    emitVrmRailFields("vsoc", op.state.vsoc, result);
}

void decodeR8Am5VrmApplyRail(int railIndex, const Json &inputs, BoardPanelResult &result,
                             const std::map<std::string, std::string> *edits) {
    result.panel = "am5_vrm_module";
    const std::uint8_t addr = static_cast<std::uint8_t>(capture_json::uint(inputs.at("address"), 255u));
    R8Am5VrmInstanceConfig cfg;
    cfg.address = addr;
    cfg.title = (addr == 0x84u) ? "TR5 VCore0 Tuners"
                                : (addr == 0x90u ? "TR5 VCore1 Tuners" : "AM5 VRM Tuners");

    ReplayEcTransport ec;
    VirtualClock clk;
    const std::uint8_t voutMode = static_cast<std::uint8_t>(capture_json::uint(inputs.at("vout_mode"), 255u));
    ec.smbDeviceRegs[(static_cast<std::uint32_t>(addr) << 8) | 0x20u][0] = voutMode;

    R8Am5VrmController ctrl(&ec, &clk, cfg);
    const R8Am5VrmOpResult initOp = ctrl.initialize();
    check(initOp.error == 0, initOp.detail.c_str());

    R8Am5VrmRailState desired;
    desired.vMinMv = jsonSignedInt(inputs.at("vmin_mv"), 0, 5000);
    desired.vMaxMv = jsonSignedInt(inputs.at("vmax_mv"), 0, 5000);
    desired.gamerLlMOhms = jsonDouble(inputs.at("gamer_ll_mohms"));
    desired.ioutScaleIdx = jsonSignedInt(inputs.at("iout_scale"), 0, 3);
    desired.tempScaleIdx = jsonSignedInt(inputs.at("temp_scale"), 0, 1);
    desired.slewUpIdx = jsonSignedInt(inputs.at("slew_up"), 0, 15);
    desired.slewDownIdx = jsonSignedInt(inputs.at("slew_down"), 0, 15);
    desired.frequencyKhz = jsonSignedInt(inputs.at("frequency_khz"), 250, 2000);

    if (edits) {
        const char *llCtrl = (railIndex == 0) ? "lineEdit_3" : "lineEdit_6";
        if (edits->count(llCtrl)) {
            double ll = 0.0;
            check(parseStrictDouble(edits->at(llCtrl), ll), "Invalid Gamer LL edit");
            desired.gamerLlMOhms = ll;
        }
    }

    const R8Am5VrmOpResult op = ctrl.applyRail(railIndex, desired);
    check(op.error == 0 && op.resumeError == 0 && op.readbackVerified, op.detail.c_str());
    result.fields.emplace_back("title", "Window title", cfg.title, cfg.title);
    result.fields.emplace_back("address", "VRM192C address", "0x" + formatHexByte2(addr), "0x" + formatHexByte2(addr));
    emitVrmRailFields(railIndex == 0 ? "vcore" : "vsoc",
                      railIndex == 0 ? op.state.vcore : op.state.vsoc, result);
}

void decodeR8Am5VrmApplyVcore(const Json &inputs, BoardPanelResult &result,
                              const std::map<std::string, std::string> *edits) {
    decodeR8Am5VrmApplyRail(0, inputs, result, edits);
}

void decodeR8Am5VrmApplyVsoc(const Json &inputs, BoardPanelResult &result,
                             const std::map<std::string, std::string> *edits) {
    decodeR8Am5VrmApplyRail(1, inputs, result, edits);
}

} // namespace

octool::core::PanelActionTable r8UnportedActions() {
    static const PanelAction kActions[] = {
        {"global", "arc-monitor-refresh", false, decodeR8ArcMonitor},
        {"global", "cryo-cooler-poll", false, decodeR8CryoPoll},
        {"global", "cryo-cooler-apply", true, decodeR8CryoApply},
        {"global", "dram-rgb-probe", false, decodeR8DramRgbProbe},
        {"global", "dram-rgb-apply", true, decodeR8DramRgbApply},
        {"global", "serial-mon-record", true, decodeR8SerialRecord},
        {"global", "serial-mon-svi-decode", true, decodeR8SerialSviDecode},
        {"global", "serial-mon-slew-rate", true, decodeR8SerialSlewRate},
        {"global", "whea-monitor-parse", false, decodeR8WheaMonitor},
        {"global", "force-sensor-compat-dispatch", false, decodeR8ForceSensorCompat},
        {"global", "force-sensor-legacy-poll", false, decodeR8ForceSensorLegacyPoll},
        {"global", "force-sensor-legacy-led", true, decodeR8ForceSensorLegacyLed},
        {"trx50", "am5-tuners-refresh", false, decodeR8Am5TunersRefresh},
        {"trx50", "am5-tuners-apply", true, decodeR8Am5TunersApply},
        {"trx50", "am5-vrm-refresh", false, decodeR8Am5VrmRefresh},
        {"trx50", "am5-vrm-apply-vcore", true, decodeR8Am5VrmApplyVcore},
        {"trx50", "am5-vrm-apply-vsoc", true, decodeR8Am5VrmApplyVsoc}
    };
    return {kActions, sizeof(kActions) / sizeof(kActions[0])};
}

} }
