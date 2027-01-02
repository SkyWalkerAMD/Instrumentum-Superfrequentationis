// SPDX-License-Identifier: GPL-2.0-only
#include "r84_s02a_board_vrm.h"

#include "board_panel.h"
#include "board_qt_integer.h"
#include "board_qt_number.h"
#include "bounded_json.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace octool { namespace core { namespace s02a {

// Out-of-line C++11 definitions for static constexpr class members.
constexpr std::uint32_t VrmReadView::kPollIntervalMs;
constexpr std::uint32_t VrmReadAm5View::kPollIntervalMs;
constexpr std::uint32_t VrmReadFreeView::kPollIntervalMs;
constexpr std::uint32_t VrmZenithView::kPollIntervalMs;
constexpr std::uint8_t VrmZenithView::kSocAddress;
constexpr std::uint16_t DynEdcSlotConfig::kUnusedThreshold;
constexpr std::uint8_t DynEdcSlotConfig::kActionCcdPriority;
constexpr std::int32_t DynEdcSlotConfig::kAction0aOffset;
constexpr std::uint32_t FanControlSession::kGuiTimerMs;
constexpr std::uint32_t FanControlSession::kWorkerSleepUs;

namespace {

inline DacRailSpec makeDacSpec(std::uint8_t address, std::uint8_t command,
                               int baseMv, int minMv, int maxMv,
                               bool invertedSign, int stepMv = 10) {
    DacRailSpec s;
    s.address = address;
    s.command = command;
    s.baseMv = baseMv;
    s.minMv = minMv;
    s.maxMv = maxMv;
    s.invertedSign = invertedSign;
    s.stepMv = stepMv;
    return s;
}

inline int clampInt(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

inline double clampDouble(double v, double lo, double hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

inline std::uint16_t byteSwap16(std::uint16_t v) {
    return static_cast<std::uint16_t>(((v & 0x00ffu) << 8) | ((v & 0xff00u) >> 8));
}

inline bool strContains(const std::string &haystack, const char *needle) {
    return haystack.find(needle) != std::string::npos;
}

inline unsigned char asciiLower(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c - 'A' + 'a') : c;
}

inline bool strContainsCaseInsensitive(const std::string &haystack, const char *needle) {
    if (!needle || needle[0] == '\0') return true;
    std::size_t nLen = 0u;
    while (needle[nLen] != '\0') ++nLen;
    if (nLen > haystack.size()) return false;
    for (std::size_t i = 0u; i + nLen <= haystack.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0u; j < nLen; ++j) {
            if (asciiLower(static_cast<unsigned char>(haystack[i + j])) !=
                asciiLower(static_cast<unsigned char>(needle[j]))) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

static constexpr std::size_t kMaxS02aCsvBytes = 1024u * 1024u;

inline bool inRangeFinite(double v, double lo, double hi) {
    return std::isfinite(v) && v >= lo && v <= hi;
}

inline int safeDoubleToInt(double v, int lo, int hi) {
    if (!std::isfinite(v)) return lo;
    const double clamped = clampDouble(v, static_cast<double>(lo), static_cast<double>(hi));
    return static_cast<int>(clamped);
}

inline std::uint16_t safeDoubleToU16(double v, std::uint16_t lo, std::uint16_t hi) {
    if (!std::isfinite(v)) return lo;
    const double clamped = clampDouble(v, static_cast<double>(lo), static_cast<double>(hi));
    return static_cast<std::uint16_t>(clamped);
}

inline std::string formatShowpointSigFigs(double v, int precision) {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::showpoint << std::setprecision(precision) << v;
    return oss.str();
}

inline bool isAllWhitespace(const std::string &s) {
    return skipBoardQtSpace(s, 0) == s.size();
}

inline std::string trimAscii(const std::string &s) {
    const std::size_t start = skipBoardQtSpace(s, 0);
    if (start == s.size()) return std::string();
    std::size_t end = s.size();
    while (end > start) {
        const unsigned char c = static_cast<unsigned char>(s[end - 1]);
        if (c == ' ' || (c >= '\t' && c <= '\r')) {
            --end;
        } else {
            break;
        }
    }
    return s.substr(start, end - start);
}

inline bool parseStrictInt(const std::string &text, std::int32_t &out, bool allowSigned) {
    out = 0;
    std::size_t pos = skipBoardQtSpace(text, 0);
    if (pos >= text.size()) return false;
    bool neg = false;
    if (text[pos] == '+') {
        ++pos;
    } else if (text[pos] == '-') {
        if (!allowSigned) return false;
        neg = true;
        ++pos;
    }
    const std::size_t first = pos;
    const std::uint64_t limit = neg ? UINT64_C(2147483648) : UINT64_C(2147483647);
    std::uint64_t val = 0;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
        val = val * 10u + static_cast<std::uint64_t>(text[pos] - '0');
        if (val > limit) return false;
        ++pos;
    }
    if (pos == first || skipBoardQtSpace(text, pos) != text.size()) return false;
    if (neg) {
        out = (val == UINT64_C(2147483648)) ? std::numeric_limits<std::int32_t>::min()
                                            : -static_cast<std::int32_t>(val);
    } else {
        out = static_cast<std::int32_t>(val);
    }
    return true;
}

inline bool parseStrictDouble(const std::string &text, double &out) {
    out = 0.0;
    const std::string t = trimAscii(text);
    if (t.empty()) return false;
    std::istringstream iss(t);
    iss.imbue(std::locale::classic());
    double v = 0.0;
    if (!(iss >> v) || !std::isfinite(v)) return false;
    std::string tail;
    if (iss >> tail) return false;
    out = v;
    return true;
}

inline int readEcBe16(R8EcTransport &ec, std::uint8_t bank, std::uint8_t hiOff, std::uint16_t &out) {
    out = 0;
    std::uint8_t hi = 0;
    std::uint8_t lo = 0;
    int rc = ec.readEcRamByte(bank, hiOff, hi);
    if (rc != 0) return rc;
    rc = ec.readEcRamByte(bank, static_cast<std::uint8_t>(hiOff + 1u), lo);
    if (rc != 0) return rc;
    out = static_cast<std::uint16_t>((static_cast<std::uint16_t>(hi) << 8) | lo);
    return 0;
}

inline int writeEcBe16(R8EcTransport &ec, std::uint8_t bank, std::uint8_t hiOff, std::uint16_t val) {
    int rc = ec.writeEcRamByte(bank, hiOff, static_cast<std::uint8_t>((val >> 8) & 0xffu));
    if (rc != 0) return rc;
    return ec.writeEcRamByte(bank, static_cast<std::uint8_t>(hiOff + 1u),
                             static_cast<std::uint8_t>(val & 0xffu));
}

inline int rmwEcBit(R8EcTransport &ec, std::uint8_t bank, std::uint8_t off,
                    std::uint8_t mask, bool set) {
    std::uint8_t cur = 0;
    const int rc = ec.readEcRamByte(bank, off, cur);
    if (rc != 0) return rc;
    const std::uint8_t next = set
        ? static_cast<std::uint8_t>(cur | mask)
        : static_cast<std::uint8_t>(cur & static_cast<std::uint8_t>(~mask));
    return ec.writeEcRamByte(bank, off, next);
}

// RAII Super-I/O Extended Function guard (ports 0x2e / 0x2f).
// Fixes LQ-C4-01: guarantees exit_ef(0xaa) in SafeHardwareWrite even on error.
class SioExtendedFuncGuard {
public:
    SioExtendedFuncGuard(R8LowLevelBus &bus, S02aExecMode mode, bool omitExitOnReplay, S02aStatus *st)
        : bus_(bus), mode_(mode), omitExitOnReplay_(omitExitOnReplay),
          status_(st), entered_(false), error_(0) {
        error_ = enter();
        if (error_ == 0) entered_ = true;
    }

    ~SioExtendedFuncGuard() noexcept {
        try {
            (void)release();
        } catch (...) {
        }
    }

    SioExtendedFuncGuard(const SioExtendedFuncGuard &) = delete;
    SioExtendedFuncGuard &operator=(const SioExtendedFuncGuard &) = delete;

    int acquireError() const { return error_; }

    int release() {
        if (!entered_) return 0;
        entered_ = false;
        if (mode_ == S02aExecMode::FaithfulElfReplay && omitExitOnReplay_) {
            if (status_) status_->addQuirk("LQ-C4-01");
            return 0;
        }
        const int rc = bus_.ioWrite(0x2eu, 1, 0xaau);
        if (rc != 0 && status_ && status_->resumeError == 0) {
            status_->resumeError = rc;
        }
        return rc;
    }

private:
    int enter() {
        int rc = bus_.ioWrite(0x2eu, 1, 0x87u);
        if (rc != 0) return rc;
        rc = bus_.ioWrite(0x2eu, 1, 0x87u);
        if (rc != 0) return rc;
        // Original SIO::enter_ef clears bit 4 of CR 0x28.
        rc = bus_.ioWrite(0x2eu, 1, 0x28u);
        if (rc != 0) return rc;
        std::uint32_t old28 = 0;
        rc = bus_.ioRead(0x2fu, 1, old28);
        if (rc != 0) return rc;
        rc = bus_.ioWrite(0x2eu, 1, 0x28u);
        if (rc != 0) return rc;
        return bus_.ioWrite(0x2fu, 1, old28 & 0xefu);
    }

    R8LowLevelBus &bus_;
    S02aExecMode mode_;
    bool omitExitOnReplay_;
    S02aStatus *status_;
    bool entered_;
    int error_;
};

int pollSingleVrmController(R8VrmController &vrm, std::uint8_t loopIdx,
                            const std::string &name, const double ratios[7],
                            VrmTelemetrySample &out) {
    out = VrmTelemetrySample();
    out.name = name;
    out.hasInputMetrics = true;
    out.syntheticInput = false;

    int rc = vrm.setLoopOrPage(loopIdx);
    if (rc != 0) {
        out = VrmTelemetrySample();
        return rc;
    }

    const std::uint16_t regs[7] = {
        VrmReg::kTelemetryVout,
        VrmReg::kTelemetryIout,
        VrmReg::kTelemetryPout,
        VrmReg::kTelemetryTemp,
        VrmReg::kTelemetryVin,
        VrmReg::kTelemetryIin,
        VrmReg::kTelemetryPin
    };
    double vals[7] = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
    for (std::size_t i = 0; i < 7; ++i) {
        const R8VrmTransferResult tr = vrm.readWord(regs[i]);
        const int err = (tr.error != 0) ? tr.error : tr.resumeError;
        if (err != 0) {
            out = VrmTelemetrySample();
            return err;
        }
        const double scale = ratios ? ratios[i] : 1.0;
        vals[i] = tr.scaledValue * scale;
    }
    out.voutMv = vals[0];
    out.ioutA  = vals[1];
    out.poutW  = vals[2];
    out.tempC  = vals[3];
    out.vinMv  = vals[4];
    out.iinA   = vals[5];
    out.pinW   = vals[6];
    return 0;
}

int parseDoubleCsvRows(const std::string &csv, std::vector<std::vector<double> > &rowsOut) {
    rowsOut.clear();
    if (csv.size() > kMaxS02aCsvBytes || csv.find('\0') != std::string::npos) {
        return -EINVAL;
    }
    std::istringstream iss(csv);
    iss.imbue(std::locale::classic());
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (isAllWhitespace(line)) continue;
        std::vector<double> cols;
        std::size_t pos = 0;
        while (pos < line.size()) {
            const std::size_t comma = line.find(',', pos);
            const std::string token = (comma == std::string::npos)
                ? line.substr(pos)
                : line.substr(pos, comma - pos);
            const std::string trimmed = trimAscii(token);
            if (!trimmed.empty()) {
                double val = 0.0;
                if (!parseStrictDouble(trimmed, val)) return -EINVAL;
                cols.push_back(val);
            } else if (comma != std::string::npos && (cols.empty() || comma + 1 < line.size())) {
                // Empty leading or inner column (e.g. ",1" or "1,,2" or ",") is malformed.
                return -EINVAL;
            }
            if (comma == std::string::npos) break;
            pos = comma + 1;
        }
        if (!cols.empty()) rowsOut.push_back(cols);
    }
    return 0;
}

int writeDacRail(R8SmbusI2cTransport &bus, const DacRailSpec &spec, int targetMv,
                 S02aExecMode mode, S02aStatus &st) {
    std::uint8_t raw = 0;
    const int encRc = encodeDacRailMv(targetMv, spec, mode, raw, &st);
    if (encRc != 0) return encRc;
    return bus.writeByte(spec.address, spec.command, raw);
}

int readDacRail(R8SmbusI2cTransport &bus, const DacRailSpec &spec, int &outMv) {
    outMv = spec.baseMv;
    std::uint8_t raw = 0;
    const int rc = bus.readByte(spec.address, spec.command, raw);
    if (rc != 0) return rc;
    outMv = decodeDacRailMv(raw, spec);
    return 0;
}

} // namespace

// ============================================================================
// 0. Class Catalog, MainWindow Launch Gates & Shared DAC Codec
// ============================================================================

const std::vector<S02aClassMeta> &s02aClassCatalog() {
    static const std::vector<S02aClassMeta> kCatalog = {
        // Cluster 1: Raw VRM (10)
        {"vrmread", "C1 Raw VRM", true, false, "Single-rail VRM telemetry view + ADL_VRM_ECRAM"},
        {"vrm1_Reader_Thread", "C1 Raw VRM", true, false, "Worker for vrmread"},
        {"vrmread_am5", "C1 Raw VRM", true, false, "AM5 4-column VRM telemetry view (500 ms)"},
        {"am5vrm_Reader_Thread", "C1 Raw VRM", true, false, "Worker for vrmread_am5"},
        {"vrmread_free", "C1 Raw VRM", true, false, "Dynamic N-column VRM telemetry view (4 ctors)"},
        {"vrm_free_Reader_Thread", "C1 Raw VRM", true, false, "2-loop worker for vrmread_free"},
        {"vrm_free_Reader_Thread2", "C1 Raw VRM", true, false, "4-loop worker for vrmread_free"},
        {"vrmread_free_ecram", "C1 Raw VRM", true, false, "EC-RAM 4-row N-rail telemetry view + VRM_ECRAM"},
        {"vrm_free_ecram_Reader_Thread", "C1 Raw VRM", true, false, "Worker for vrmread_free_ecram"},
        {"vrmzenith", "C1 Raw VRM", true, false, "Zenith Core+SOC@0x44 telemetry view (3000 ms)"},
        // Cluster 2: VRM/Clamp/Latch (4)
        {"asusvrm", "C2 VRM/Clamp", false, false, "Direct VCore/LL/OCP + Zenith DRAM AB/CD vrm1103"},
        {"v_clamp2", "C2 VRM/Clamp", false, false, "AMD/Intel 6.25 mV/LSB static & dynamic voltage clamp"},
        {"v_clamp3", "C2 VRM/Clamp", false, false, "ARL 0.25 mV/LSB Bank 1 voltage clamp"},
        {"vlatch", "C2 VRM/Clamp", false, false, "EC Bank 1 0x64..0x68 VMin/VMax/Pk-to-Pk latch"},
        // Cluster 3: DOS/EDC (4)
        {"dos", "C3 DOS/EDC", false, false, "Dynamic OC Switcher EC[1,0x80..0x83]"},
        {"heavy_dos", "C3 DOS/EDC", false, false, "Heavy DOS EC[1,0x7f..0x87], EC[2,0x4a], VRM OCP warn"},
        {"ringdos", "C3 DOS/EDC", false, false, "Intel Ring DOS EC[1,0x98..0xa0] with default sentinels"},
        {"dyn_edc", "C3 DOS/EDC", false, false, "AMD 3-slot Customized Algos EC[1,0xc1..0xd5]"},
        // Cluster 4: Fan Control (2)
        {"fan_control", "C4 Fan", false, false, "Nuvoton SIO 7-ch ASUS_FAN_CTL + 7x24 .fan CSV"},
        {"fan_control_Working_Thread", "C4 Fan", false, false, "Per-instance cooperative fan telemetry worker"},
        // Cluster 5: Intel Extended MB (6)
        {"adl_mb", "C5 Intel MB", false, false, "Alder Lake MB + vrm2940 + vrm1103 + EC/EC-SMB"},
        {"arl_mb", "C5 Intel MB", false, false, "Arrow Lake MB (3x VRM + 8 EC-SMB rails)"},
        {"nvl_mb", "C5 Intel MB", false, true, "Nova Lake MB (New ELF 0x8469 hide-6 + wr_svid_cmd + 14-row .vro)"},
        {"nvl_mb2", "C5 Intel MB", false, false, "Nova Lake VZEDC MB (VRM 0xe74 + MB_SMB + 11-row .vro)"},
        {"nvl_tuners", "C5 Intel MB", false, false, "NVL EC[2,0x58/0x5c] enable + inverted-sign VBoost"},
        {"nvl_vrm_module", "C5 Intel MB", false, false, "NVL vrm1356 VMin/VMax/GamerLL/IOut/Temp/Slew"},
        // Cluster 6: AM5 Extended MB (2)
        {"am5_mb3", "C6 AM5 MB", false, false, "Standard AM5 MB (EC Bank 4 mux + TMC + 0xd2 BCLK)"},
        {"am5_mb4", "C6 AM5 MB", false, false, "AYW OC AM5 MB (vrm2308 + 0xe58 + FCH SMB + clkgen_9595)"}
    };
    return kCatalog;
}

S02aLaunchDecision resolveS02aLaunch(S02aMainWindowSlot slot, const S02aLaunchContext &ctx) {
    S02aLaunchDecision d;
    auto reject = [&]() -> S02aLaunchDecision {
        d.error = -ENOTSUP;
        d.allowed = false;
        d.dialogTitle = "Error";
        d.dialogText = "Not Supported!";
        return d;
    };

    switch (slot) {
    case S02aMainWindowSlot::Asp1405_1400:
        d.allowed = true;
        d.spawnedClasses.push_back("asusvrm");
        return d;
    case S02aMainWindowSlot::DosItems:
        d.allowed = true;
        d.spawnedClasses.push_back("dos");
        return d;
    case S02aMainWindowSlot::VLatch:
        d.allowed = true;
        d.spawnedClasses.push_back("vlatch");
        return d;
    case S02aMainWindowSlot::HeavyDos:
        d.allowed = true;
        d.spawnedClasses.push_back("heavy_dos");
        return d;
    case S02aMainWindowSlot::FanControl:
        if (!ctx.sioVendorA3) return reject();
        d.allowed = true;
        d.spawnedClasses.push_back("fan_control");
        return d;
    case S02aMainWindowSlot::VarEdc:
        if (!ctx.isAmd) return reject();
        d.allowed = true;
        d.spawnedClasses.push_back("dyn_edc");
        return d;
    case S02aMainWindowSlot::RingDos:
        if (ctx.isAmd) return reject();
        d.allowed = true;
        d.spawnedClasses.push_back("ringdos");
        return d;
    case S02aMainWindowSlot::VClamp: {
        if (ctx.isArl) {
            d.allowed = true;
            d.spawnedClasses.push_back("v_clamp3");
            return d;
        }
        const bool crossMatch = strContains(ctx.mobo, "CROSS") &&
            (strContains(ctx.mobo, "IX") ||
             (strContains(ctx.mobo, "VIII") && strContains(ctx.mobo, "EXTREME")) ||
             strContains(ctx.mobo, "X670"));
        const bool maximusAdl = strContains(ctx.mobo, "MAXIMUS") && ctx.isAdl;
        const bool cider = strContains(ctx.mobo, "CIDER");
        if (crossMatch || maximusAdl || cider || ctx.isTr5Es) {
            d.allowed = true;
            d.spawnedClasses.push_back("v_clamp2");
            return d;
        }
        return reject();
    }
    case S02aMainWindowSlot::AdlMb:
        d.allowed = true;
        if (ctx.isNvl) {
            if (strContains(ctx.mobo, "VZEDC")) {
                d.spawnedClasses.push_back("nvl_mb2");
            } else if (ctx.mbSmb20Present || ctx.checkVrmCode == 0x17) {
                d.spawnedClasses.push_back("nvl_mb3");
            } else {
                d.spawnedClasses.push_back("nvl_mb");
                d.spawnedClasses.push_back("nvl_tuners");
            }
        } else if (ctx.isArl) {
            d.spawnedClasses.push_back("arl_mb");
        } else {
            d.spawnedClasses.push_back("adl_mb");
        }
        return d;
    case S02aMainWindowSlot::Am5Mb2:
        if (!ctx.isAmd) return reject();
        d.allowed = true;
        if (ctx.isStrixHalo) {
            d.spawnedClasses.push_back("gpt_mb");
        } else if (strContainsCaseInsensitive(ctx.mobo, "WRX90E") ||
                   strContainsCaseInsensitive(ctx.mobo, "TRX50")) {
            d.spawnedClasses.push_back("tr5_mb2");
        } else if (ctx.isTr5Es || ctx.isShimada) {
            d.spawnedClasses.push_back("tr5_mb");
            d.spawnedClasses.push_back("am5_vrm_module");
            d.spawnedClasses.push_back("am5_vrm_module");
        } else if (ctx.isAywOc) {
            d.spawnedClasses.push_back("am5_mb4");
        } else {
            d.spawnedClasses.push_back("am5_mb3");
        }
        return d;
    case S02aMainWindowSlot::Vrm:
        d.readOnly = true;
        if (ctx.isNvl) {
            // Matches ELF MainWindow::on_actionVRM_triggered & r8_route_actions.cpp:
            // VZEDC / MB_SMB(0x20) / 0x17 / 0x16 / ECSMB(0x48) / ECSMB(0x4c) and default
            // 4-rail fallback all spawn vrmread_free (never rejecting NVL).
            (void)ctx.ecSmb4cPresent;
            d.allowed = true;
            d.spawnedClasses.push_back("vrmread_free");
            return d;
        }
        if (ctx.isArl || ctx.isGnr) {
            d.allowed = true;
            d.spawnedClasses.push_back("vrmread_free");
            return d;
        }
        if (ctx.isAmd) {
            d.allowed = true;
            if (ctx.isStrixHalo || ctx.isAywOc) {
                d.spawnedClasses.push_back("vrmread_free");
            } else if (ctx.isTr5Es || ctx.isShimada ||
                       strContainsCaseInsensitive(ctx.mobo, "TRX50") ||
                       strContainsCaseInsensitive(ctx.mobo, "WRX90E")) {
                d.spawnedClasses.push_back("vrmread_free_ecram");
            } else if (strContains(ctx.mobo, "ZENIT")) {
                d.spawnedClasses.push_back("vrmzenith");
            } else if (ctx.ecSmbAm5Present) {
                d.spawnedClasses.push_back("vrmread_am5");
            } else {
                d.spawnedClasses.push_back("vrmread");
            }
            return d;
        }
        d.allowed = true;
        if (strContains(ctx.mobo, "W790") || strContains(ctx.mobo, "W890")) {
            d.spawnedClasses.push_back("vrmread_free");
        } else {
            d.spawnedClasses.push_back("vrmread");
        }
        return d;
    }
    return reject();
}

int decodeDacRailMv(std::uint8_t raw, const DacRailSpec &spec) {
    const int step = (spec.stepMv > 0) ? spec.stepMv : 10;
    const int mag = static_cast<int>(raw & 0x7fu) * step;
    const bool bit7 = (raw & 0x80u) != 0u;
    if (spec.invertedSign) {
        return spec.baseMv + (bit7 ? mag : -mag);
    }
    return spec.baseMv + (bit7 ? -mag : mag);
}

int encodeDacRailMv(int targetMv, const DacRailSpec &spec, S02aExecMode mode,
                    std::uint8_t &outRaw, S02aStatus *status) {
    outRaw = 0;
    const int step = (spec.stepMv > 0) ? spec.stepMv : 10;
    const int maxSignedSpan = 127 * step;
    int val = targetMv;

    if (mode == S02aExecMode::SafeHardwareWrite) {
        int lo = spec.baseMv - maxSignedSpan;
        int hi = spec.baseMv + maxSignedSpan;
        if (spec.minMv > lo) lo = spec.minMv;
        if (spec.maxMv != 0 || spec.minMv != 0) {
            if (spec.maxMv < hi) hi = spec.maxMv;
        }
        if (lo > hi) return -EINVAL;
        val = clampInt(val, lo, hi);
    }

    if (spec.invertedSign) {
        if (val >= spec.baseMv) {
            const int mag = (val - spec.baseMv) / step;
            if (mode == S02aExecMode::FaithfulElfReplay && mag > 127 && status) {
                status->addQuirk("LQ-C5-05");
            }
            outRaw = static_cast<std::uint8_t>((mag & 0x7f) | 0x80);
        } else {
            const int mag = (spec.baseMv - val) / step;
            if (mode == S02aExecMode::FaithfulElfReplay && mag > 127 && status) {
                status->addQuirk("LQ-C5-05");
            }
            outRaw = static_cast<std::uint8_t>(mag & 0x7f);
        }
        return 0;
    }

    if (val >= spec.baseMv) {
        const int mag = (val - spec.baseMv) / step;
        if (mode == S02aExecMode::FaithfulElfReplay && mag > 127) {
            if (status) status->addQuirk("LQ-C5-05");
            // Exact legacy bug: omits 0x7f mask so mag >= 128 sets bit 7 (polarity flip!).
            outRaw = static_cast<std::uint8_t>(mag & 0xff);
            return 0;
        }
        outRaw = static_cast<std::uint8_t>(mag & 0x7f);
    } else {
        const int mag = (spec.baseMv - val) / step;
        if (mode == S02aExecMode::FaithfulElfReplay && mag > 127) {
            if (status) status->addQuirk("LQ-C5-05");
            outRaw = static_cast<std::uint8_t>((mag & 0xff) | 0x80);
            return 0;
        }
        outRaw = static_cast<std::uint8_t>((mag & 0x7f) | 0x80);
    }
    return 0;
}

// ============================================================================
// 1. Cluster 1 -- Raw VRM Monitoring Family (Strictly Read-Only)
// ============================================================================

S02aStatus rejectReadOnlyVrmWrite(const char *viewName) {
    S02aStatus st;
    st.error = -EPERM;
    st.detail = std::string("Write rejected: ") + (viewName ? viewName : "raw_vrm") +
                " is strictly read-only telemetry";
    return st;
}

std::vector<std::string> formatVrmTelemetryDisplay(const VrmTelemetrySample &s,
                                                   S02aExecMode mode) {
    std::vector<std::string> out;
    if (mode == S02aExecMode::FaithfulElfReplay) {
        out.push_back(formatShowpointSigFigs(s.voutMv, 5) + "mv");
        out.push_back(formatShowpointSigFigs(s.ioutA, 5) + "A");
        out.push_back(formatShowpointSigFigs(s.poutW, 5) + "w");
        out.push_back(formatShowpointSigFigs(s.tempC, 5) + "C");
        if (s.hasInputMetrics) {
            out.push_back(formatShowpointSigFigs(s.vinMv, 5) + "mv");
            out.push_back(formatShowpointSigFigs(s.iinA, 5) + "A");
            out.push_back(formatShowpointSigFigs(s.pinW, 6) + "w");
        }
        return out;
    }
    out.push_back(boardQtNumber(s.voutMv) + "mv");
    out.push_back(boardQtNumber(s.ioutA) + "A");
    out.push_back(boardQtNumber(s.poutW) + "w");
    out.push_back(boardQtNumber(s.tempC) + "C");
    if (s.hasInputMetrics) {
        out.push_back(boardQtNumber(s.vinMv) + "mv");
        out.push_back(boardQtNumber(s.iinA) + "A");
        out.push_back(boardQtNumber(s.pinW) + "w");
    }
    return out;
}

S02aStatus pollAdlVrmEcram(R8EcTransport &ec, VrmTelemetrySample &out) {
    S02aStatus st;
    out = VrmTelemetrySample();

    // ADL_VRM_ECRAM ctor: EC[4,0] = (old & 0xfc) | 0x02; EC[4,2] = 0x00.
    std::uint8_t ctrl = 0;
    int rc = ec.readEcRamByte(4, 0x00, ctrl);
    if (rc == 0) {
        rc = ec.writeEcRamByte(4, 0x00, static_cast<std::uint8_t>((ctrl & 0xfcu) | 0x02u));
    }
    if (rc == 0) rc = ec.writeEcRamByte(4, 0x02, 0x00);

    std::uint16_t rawVout = 0;
    std::uint16_t rawIout = 0;
    std::uint16_t rawPout = 0;
    std::uint8_t rawTemp = 0;

    if (rc == 0) rc = readEcBe16(ec, 4, 0x1b, rawVout);
    if (rc == 0) rc = readEcBe16(ec, 4, 0x19, rawIout);
    if (rc == 0) rc = readEcBe16(ec, 4, 0x1d, rawPout);
    if (rc == 0) rc = ec.readEcRamByte(4, 0x18, rawTemp);
    if (rc != 0) {
        out = VrmTelemetrySample();
        st.error = rc;
        st.detail = "ADL_VRM_ECRAM EC read failed";
        return st;
    }

    out.name = "ADL_VRM_ECRAM";
    out.voutMv = static_cast<double>(rawVout);
    out.ioutA  = static_cast<double>(rawIout);
    out.poutW  = static_cast<double>(rawPout);
    out.tempC  = static_cast<double>(rawTemp);
    // Exact synthetic input telemetry from ADL_VRM_ECRAM (90% assumed efficiency, 12.0 V rail).
    out.vinMv  = 12000.0;
    out.pinW   = out.poutW / 0.9;
    out.iinA   = out.pinW / 12.0;
    out.hasInputMetrics = true;
    out.syntheticInput  = true;
    return st;
}

// Exact ELF parity for VRM_ECRAM (octool-linux/octool):
//   - VRM_ECRAM::VRM_ECRAM (0x3c50e0) / set_rail (0x3c5100): EC[4, 0x02] = railIndex
//   - get_v (0x3c5120): BE16 EC[4, 0x1b..0x1c] (raw mV, zero scaling)
//   - get_i (0x3c5170): BE16 EC[4, 0x19..0x1a] (raw A,  zero scaling)
//   - get_p (0x3c51c0): BE16 EC[4, 0x1d..0x1e] (raw W,  zero scaling)
//   - get_t (0x3c5210): BE16 EC[4, 0x17..0x18] (raw C,  zero scaling; 16-bit BE)
//   - vrm_free_ecram_Reader_Thread::run (0xa3d890) & vrmread_free_ecram::starter
//     (0xa3e0f0, 0xa3e4a3..0xa3e4e8) format the 4 raw integers verbatim.
// MainWindow::on_actionVRM_triggered (0x909040 -> 0x90a620 find("X670") -> 0x90af98
// find("X870") -> 0x90a650) dispatches vrmread_free_ecram on X670 and X870 boards
// even when checkvrm() == 0x0e (ASP2206 / MPS MP2857).
// On ASP2206 AM5 boards (e.g. ASUS ProArt X870E), the EC firmware suffers a 2-stage
// bug when populating Bank 4 0x1d..0x1e from ASP2206 READ_POUT (0x96, top 5 bits
// fixed 0x1800 / Linear11 exp=+3):
//   1. EC decodes 0x96 as generic Linear11 (m << 3 = m * 8), inflating Rail 0
//      (true 2.0 W/LSB) by 4x and Rail 1 (true 0.5 W/LSB) by 16x;
//   2. EC truncates (m << 3) to 8 bits: EC[4,0x1d]=0x00, EC[4,0x1e]=(m<<3)&0xFF.
//      Only 5 mantissa bits survive (Rail 0 wraps every 64 W; Rail 1 wraps every 16 W).
// When asp2206PoutQuirk is enabled in SafeHardwareWrite, modular unwrapping with
// Bank 4 V*I disambiguation recovers exact ASP2206 power while a 1.5 W margin guard
// preserves raw BE16 if a future BIOS fixes EC firmware to true 1 W/LSB.
// FaithfulElfReplay always preserves raw BE16 verbatim and records the quirk tag.
S02aStatus pollVrmEcramRail(R8EcTransport &ec, std::uint8_t railIndex,
                            const std::string &name, VrmTelemetrySample &out,
                            S02aExecMode mode, bool asp2206PoutQuirk,
                            const W790EcramWrapHint &w790WrapHint) {
    S02aStatus st;
    out = VrmTelemetrySample();

    int rc = ec.writeEcRamByte(4, 0x02, railIndex);
    std::uint16_t rawVout = 0;
    std::uint16_t rawIout = 0;
    std::uint16_t rawPout = 0;
    std::uint16_t rawTemp = 0;

    if (rc == 0) rc = readEcBe16(ec, 4, 0x1b, rawVout);
    if (rc == 0) rc = readEcBe16(ec, 4, 0x19, rawIout);
    if (rc == 0) rc = readEcBe16(ec, 4, 0x1d, rawPout);
    if (rc == 0) rc = readEcBe16(ec, 4, 0x17, rawTemp); // 16-bit BE temp in VRM_ECRAM!
    if (rc != 0) {
        out = VrmTelemetrySample();
        st.error = rc;
        st.detail = "VRM_ECRAM EC read failed";
        return st;
    }

    out.name = name;
    out.voutMv = static_cast<double>(rawVout);
    out.ioutA  = static_cast<double>(rawIout);
    out.poutW  = static_cast<double>(rawPout);
    out.tempC  = static_cast<double>(rawTemp);
    out.vinMv  = 0.0;
    out.iinA   = 0.0;
    out.pinW   = 0.0;
    out.hasInputMetrics = false;
    out.syntheticInput  = false;

    if (asp2206PoutQuirk && railIndex <= 1u && rawVout > 0u &&
        rawPout <= 0x00ffu && (rawPout & 0x0007u) == 0u) {
        const double scaleDiv = (railIndex == 0u) ? 4.0 : 16.0;
        const double periodW  = (railIndex == 0u) ? 64.0 : 16.0;
        const double baseW    = static_cast<double>(rawPout) / scaleDiv;
        const double vVolts   = static_cast<double>(rawVout) / 1000.0;
        const double viRefW   = (rawIout > 0u || rawPout > 0u)
                                    ? (vVolts * (static_cast<double>(rawIout) + 0.5))
                                    : 0.0;
        double k = std::floor((viRefW - baseW) / periodW + 0.5);
        if (k < 0.0) k = 0.0;
        const double unwrappedW = baseW + k * periodW;
        const double rawW       = static_cast<double>(rawPout);
        // Future-BIOS guard: only override if unwrapped is clearly closer to V*I than raw BE16.
        if (std::fabs(unwrappedW - viRefW) + 1.5 < std::fabs(rawW - viRefW)) {
            if (mode == S02aExecMode::SafeHardwareWrite) {
                out.poutW = unwrappedW;
            }
            st.addQuirk("ASP2206-ECRAM-POUT-WRAP");
        }
    }

    // ASUS W790 EC firmware truncates BOTH iout (0x19..0x1a) and pout (0x1d..0x1e)
    // on Bank 4 rail 0 to uint8_t (mod 256). Disambiguate with direct PMBus 0xbe
    // READ_IOUT / READ_POUT so V = 2.000 V aliasing is eliminated and future BIOSes
    // reporting full 16-bit values (> 255) bypass unwrap cleanly.
    if (w790WrapHint.active && railIndex == 0u && rawVout > 0u) {
        if (rawIout <= 0x00ffu && std::isfinite(w790WrapHint.pmbusIoutA) &&
            w790WrapHint.pmbusIoutA >= 240.0 &&
            std::fabs(w790WrapHint.pmbusIoutA - static_cast<double>(rawIout)) > 128.0) {
            const double kI = std::floor(
                (w790WrapHint.pmbusIoutA - static_cast<double>(rawIout)) / 256.0 + 0.5);
            if (kI >= 1.0) {
                const double unwrappedI = static_cast<double>(rawIout) + 256.0 * kI;
                if (std::fabs(unwrappedI - w790WrapHint.pmbusIoutA) <= 16.0) {
                    if (mode == S02aExecMode::SafeHardwareWrite) {
                        out.ioutA = unwrappedI;
                    }
                    st.addQuirk("W790-ECRAM-8BIT-WRAP");
                }
            }
        }
        if (rawPout <= 0x00ffu && std::isfinite(w790WrapHint.pmbusPoutW) &&
            w790WrapHint.pmbusPoutW >= 240.0 &&
            std::fabs(w790WrapHint.pmbusPoutW - static_cast<double>(rawPout)) > 128.0) {
            const double kP = std::floor(
                (w790WrapHint.pmbusPoutW - static_cast<double>(rawPout)) / 256.0 + 0.5);
            if (kP >= 1.0) {
                const double unwrappedP = static_cast<double>(rawPout) + 256.0 * kP;
                if (std::fabs(unwrappedP - w790WrapHint.pmbusPoutW) <= 32.0) {
                    if (mode == S02aExecMode::SafeHardwareWrite) {
                        out.poutW = unwrappedP;
                    }
                    st.addQuirk("W790-ECRAM-8BIT-WRAP");
                }
            }
        }
    }
    return st;
}

S02aStatus pollVrmFreeChannels(R8VrmController *const *controllers,
                               const std::uint8_t *loopIndices,
                               const std::string *names,
                               const double (*ratios)[7],
                               std::size_t count,
                               std::vector<VrmTelemetrySample> &out) {
    S02aStatus st;
    out.clear();
    if (count == 0) return st;
    if (!controllers || !loopIndices || !names) {
        st.error = -EINVAL;
        st.detail = "Missing VRM channel arrays";
        return st;
    }
    out.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (!controllers[i]) {
            out.clear();
            st.error = -ENODEV;
            st.detail = "Null VRM controller in channel list";
            return st;
        }
        if (loopIndices[i] > 3u) {
            out.clear();
            st.error = -EINVAL;
            st.detail = "Invalid VRM loop index (>3)";
            return st;
        }
        VrmTelemetrySample sample;
        const double *rowRatios = ratios ? ratios[i] : nullptr;
        const int rc = pollSingleVrmController(*controllers[i], loopIndices[i], names[i], rowRatios, sample);
        if (rc != 0) {
            out.clear();
            st.error = rc;
            st.detail = "VRM telemetry poll failed on channel " + names[i];
            return st;
        }
        out.push_back(sample);
    }
    return st;
}

// --- Class 1 & 2: VrmReadView ---

S02aStatus VrmReadView::init(int checkVrmCode, bool isAdl, S02aExecMode mode) {
    S02aStatus st;
    initialized_ = false;
    useAdlEcram_ = false;
    vrmCode_ = checkVrmCode;
    timerCount_ = 0;

    if (checkVrmCode == 0) {
        // Fixes LQ-C1-01: never call exit(0) on checkvrm()==0.
        st.error = -ENODEV;
        st.detail = "vrmread probe missed (checkvrm()==0); refused exit(0)";
        if (mode == S02aExecMode::FaithfulElfReplay) {
            st.wouldExitProcess = true;
            st.addQuirk("LQ-C1-01");
        }
        return st;
    }

    useAdlEcram_ = ((checkVrmCode == 3 || checkVrmCode == 7) && isAdl);
    initialized_ = true;
    // Fixes LQ-C1-03: single RAII timer instead of leaked double-allocated QTimer.
    timerCount_ = (mode == S02aExecMode::FaithfulElfReplay) ? 2u : 1u;
    if (mode == S02aExecMode::FaithfulElfReplay) {
        st.addQuirk("LQ-C1-03");
    }
    return st;
}

S02aStatus VrmReadView::poll(R8EcTransport *ec, R8VrmController *vrm, VrmTelemetrySample &out) {
    S02aStatus st;
    out = VrmTelemetrySample();
    if (!initialized_) {
        st.error = -ENODEV;
        st.detail = "VrmReadView not initialized";
        return st;
    }
    if (useAdlEcram_) {
        if (!ec) {
            st.error = -ENODEV;
            st.detail = "Missing EC transport for ADL_VRM_ECRAM";
            return st;
        }
        return pollAdlVrmEcram(*ec, out);
    }
    if (!vrm) {
        st.error = -ENODEV;
        st.detail = "Missing VRM controller for vrmread";
        return st;
    }
    const int rc = pollSingleVrmController(*vrm, 0, "VCore", nullptr, out);
    if (rc != 0) {
        st.error = rc;
        st.detail = "vrmread telemetry poll failed";
    }
    return st;
}

S02aStatus VrmReadView::close(const std::atomic<bool> &workerFinished, R8Clock &clock,
                              std::uint32_t maxWaitUs, S02aExecMode mode) {
    S02aStatus st;
    if (mode == S02aExecMode::FaithfulElfReplay) {
        // Records legacy LQ-C1-02 (QThread::terminate hazard) without actually terminating threads.
        st.addQuirk("LQ-C1-02");
    }
    std::uint32_t waited = 0;
    const std::uint32_t step = 1000u;
    while (!workerFinished.load()) {
        if (waited >= maxWaitUs) {
            st.error = -ETIMEDOUT;
            st.detail = "vrmread cooperative worker stop timed out";
            return st;
        }
        const std::uint32_t dt = (maxWaitUs - waited < step) ? (maxWaitUs - waited) : step;
        const int rc = clock.delayUs(dt);
        if (rc != 0) {
            st.error = rc;
            st.detail = "vrmread close wait interrupted";
            return st;
        }
        waited += dt;
    }
    initialized_ = false;
    return st;
}

// --- Class 3 & 4: VrmReadAm5View ---

S02aStatus VrmReadAm5View::init(int checkVrmCode,
                                R8SmbusI2cTransport *ecsmb,
                                R8SmbusI2cTransport *fchsmb,
                                R8SmbusI2cTransport *ecsmb2,
                                S02aExecMode mode) {
    S02aStatus st;
    initialized_ = false;
    timerConnected_ = false;
    vrmCode_ = checkVrmCode;
    vmiscModel_ = 0;
    vddioModel_ = 0;

    if (checkVrmCode == 0) {
        st.error = -ENODEV;
        st.detail = "vrmread_am5 probe missed (checkvrm()==0); refused exit(0)";
        if (mode == S02aExecMode::FaithfulElfReplay) {
            st.wouldExitProcess = true;
            st.addQuirk("LQ-C1-01");
        }
        return st;
    }

    // Dynamic secondary rail probes per sec 3.2. Any non-zero checkVrmCode
    // (including dual-rail AM5 ASP2206 code 0x0e @ 0x86) is accepted; when
    // fchsmb is null, optional VDDIO 0x60 probing is skipped cleanly so
    // primary VCore/VSOC telemetry remains available.
    if (ecsmb) {
        const R8BusProbeStatus pC2 = ecsmb->probeAddress(0xc2u);
        if (pC2 == R8BusProbeStatus::BusError) {
            st.error = -EIO;
            st.detail = "EC-SMB bus error probing VMisc 0xc2";
            return st;
        }
        if (pC2 == R8BusProbeStatus::Hit) {
            vmiscModel_ = 0x08f8u; // vrm2296
        } else {
            const R8BusProbeStatus p1C = ecsmb->probeAddress(0x1cu);
            if (p1C == R8BusProbeStatus::BusError) {
                st.error = -EIO;
                st.detail = "EC-SMB bus error probing VMisc 0x1c";
                return st;
            }
            if (p1C == R8BusProbeStatus::Hit) {
                vmiscModel_ = 0x1db0u;
            }
        }
    }

    if (fchsmb) {
        const R8BusProbeStatus p60 = fchsmb->probeAddress(0x60u);
        if (p60 == R8BusProbeStatus::BusError) {
            st.error = -EIO;
            st.detail = "FCH-SMB bus error probing VDDIO 0x60";
            return st;
        }
        if (p60 == R8BusProbeStatus::Hit) {
            vddioModel_ = 0x0788u; // vrm1928@0x60
        }
    }
    if (vddioModel_ == 0 && ecsmb2) {
        const R8BusProbeStatus pC0 = ecsmb2->probeAddress(0xc0u);
        if (pC0 == R8BusProbeStatus::BusError) {
            st.error = -EIO;
            st.detail = "EC-SMB2 bus error probing VDDIO 0xc0";
            return st;
        }
        if (pC0 == R8BusProbeStatus::Hit) {
            vddioModel_ = 0x0783u;
        }
    }

    initialized_ = true;
    timerConnected_ = true;
    return st;
}

S02aStatus VrmReadAm5View::poll(R8VrmController *primaryVrm,
                                R8VrmController *vmiscVrm,
                                R8VrmController *vddioVrm,
                                std::array<VrmTelemetrySample, 4> &out) {
    S02aStatus st;
    for (auto &s : out) s = VrmTelemetrySample();
    if (!initialized_ || !primaryVrm) {
        st.error = -ENODEV;
        st.detail = "vrmread_am5 not initialized or missing primary VRM";
        return st;
    }

    int rc = pollSingleVrmController(*primaryVrm, 0, "VCore", nullptr, out[0]);
    if (rc == 0) rc = pollSingleVrmController(*primaryVrm, 1, "VSOC", nullptr, out[1]);
    if (rc == 0 && vmiscVrm) rc = pollSingleVrmController(*vmiscVrm, 0, "VMisc", nullptr, out[2]);
    else if (rc == 0) out[2].name = "VMisc";
    if (rc == 0 && vddioVrm) rc = pollSingleVrmController(*vddioVrm, 0, "VDDIO", nullptr, out[3]);
    else if (rc == 0) out[3].name = "VDDIO";

    if (rc != 0) {
        for (auto &s : out) s = VrmTelemetrySample();
        st.error = rc;
        st.detail = "vrmread_am5 poll failed";
    }
    return st;
}

S02aStatus VrmReadAm5View::close(S02aExecMode mode) {
    S02aStatus st;
    if (mode == S02aExecMode::FaithfulElfReplay) {
        // Legacy bug LQ-C1-04: disconnects "1starter()" instead of "1pm0_monitor()".
        st.addQuirk("LQ-C1-04");
        // Timer stays connected until QTimer destruction in legacy ELF!
        initialized_ = false;
        return st;
    }
    timerConnected_ = false;
    initialized_ = false;
    return st;
}

// --- Class 5, 6, 7: VrmReadFreeView (per-instance, zero file-scope statics) ---

VrmReadFreeView VrmReadFreeView::fromAddrs(const std::vector<std::uint16_t> &models,
                                           const std::vector<std::string> &names,
                                           const std::vector<bool> &isLoop2,
                                           const std::vector<std::uint8_t> &addrs,
                                           const std::vector<std::array<double, 7> > &ratios) {
    VrmReadFreeView view;
    view.uses4Loop_ = false;
    const std::size_t n = std::min(models.size(), names.size());
    view.channels_.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        VrmFreeChannelSpec ch;
        ch.modelCode = models[i];
        ch.name = names[i];
        ch.loopIndex = (!isLoop2.empty() && i < isLoop2.size() && isLoop2[i]) ? 1u : 0u;
        ch.addressOverride = (!addrs.empty() && i < addrs.size()) ? addrs[i] : 0u;
        if (!ratios.empty() && i < ratios.size()) ch.ratios = ratios[i];
        view.channels_.push_back(ch);
    }
    return view;
}

VrmReadFreeView VrmReadFreeView::fromDefaultRatios(const std::vector<std::uint16_t> &models,
                                                   const std::vector<std::string> &names,
                                                   const std::vector<bool> &isLoop2) {
    const std::vector<std::uint8_t> noAddrs;
    const std::vector<std::array<double, 7> > noRatios;
    return fromAddrs(models, names, isLoop2, noAddrs, noRatios);
}

VrmReadFreeView VrmReadFreeView::fromRatios2Loop(const std::vector<std::uint16_t> &models,
                                                 const std::vector<std::string> &names,
                                                 const std::vector<bool> &isLoop2,
                                                 const std::vector<std::array<double, 7> > &ratios) {
    const std::vector<std::uint8_t> noAddrs;
    return fromAddrs(models, names, isLoop2, noAddrs, ratios);
}

VrmReadFreeView VrmReadFreeView::fromRatios4Loop(const std::vector<std::uint16_t> &models,
                                                 const std::vector<std::string> &names,
                                                 const std::vector<std::uint8_t> &loopIndices,
                                                 const std::vector<std::array<double, 7> > &ratios) {
    VrmReadFreeView view;
    view.uses4Loop_ = true;
    const std::size_t n = std::min(models.size(), names.size());
    view.channels_.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        VrmFreeChannelSpec ch;
        ch.modelCode = models[i];
        ch.name = names[i];
        ch.loopIndex = (i < loopIndices.size()) ? loopIndices[i] : 0u;
        if (i < ratios.size()) ch.ratios = ratios[i];
        view.channels_.push_back(ch);
    }
    return view;
}

S02aStatus VrmReadFreeView::poll(const std::vector<R8VrmController *> &controllers,
                                 std::vector<VrmTelemetrySample> &out) const {
    S02aStatus st;
    out.clear();
    if (controllers.size() != channels_.size()) {
        st.error = -EINVAL;
        st.detail = "Controller count disagrees with VrmReadFreeView channels";
        return st;
    }
    const std::size_t n = channels_.size();
    if (n == 0) return st;

    std::vector<std::uint8_t> loops(n, 0u);
    std::vector<std::string> names(n);
    std::vector<std::array<double, 7> > ratios(n);
    for (std::size_t i = 0; i < n; ++i) {
        loops[i] = channels_[i].loopIndex;
        names[i] = channels_[i].name;
        ratios[i] = channels_[i].ratios;
    }
    // Convert std::array<double,7> array to raw [7] pointer safely.
    out.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        if (!controllers[i]) {
            out.clear();
            st.error = -ENODEV;
            st.detail = "Null VRM controller in VrmReadFreeView::poll";
            return st;
        }
        const std::uint8_t maxLoop = uses4Loop_ ? 3u : 1u;
        if (loops[i] > maxLoop) {
            out.clear();
            st.error = -EINVAL;
            st.detail = "Loop index exceeds worker capability";
            return st;
        }
        VrmTelemetrySample s;
        const int rc = pollSingleVrmController(*controllers[i], loops[i], names[i],
                                               ratios[i].data(), s);
        if (rc != 0) {
            out.clear();
            st.error = rc;
            st.detail = "VrmReadFreeView poll failed on " + names[i];
            return st;
        }
        out.push_back(s);
    }
    return st;
}

// --- Class 8 & 9: VrmReadFreeEcramView ---

VrmReadFreeEcramView::VrmReadFreeEcramView(const std::vector<std::uint8_t> &rails,
                                           const std::vector<std::string> &names)
    : rails_(rails), names_(names) {}

S02aStatus VrmReadFreeEcramView::poll(R8EcTransport &ec,
                                      std::vector<VrmTelemetrySample> &out,
                                      S02aExecMode mode,
                                      bool asp2206PoutQuirk,
                                      const W790EcramWrapHint &w790WrapHint) const {
    S02aStatus st;
    out.clear();
    const std::size_t n = std::min(rails_.size(), names_.size());
    out.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        VrmTelemetrySample sample;
        const S02aStatus s = pollVrmEcramRail(ec, rails_[i], names_[i], sample,
                                              mode, asp2206PoutQuirk, w790WrapHint);
        if (s.error != 0) {
            out.clear();
            return s;
        }
        for (std::size_t q = 0; q < s.quirksTriggered.size(); ++q) {
            st.addQuirk(s.quirksTriggered[q].c_str());
        }
        out.push_back(sample);
    }
    return st;
}

S02aStatus VrmReadFreeEcramView::closeBounded(const std::atomic<bool> &workerFinished,
                                              R8Clock &clock,
                                              std::uint32_t maxWaitUs,
                                              std::uint32_t pollStepUs) const {
    S02aStatus st;
    const std::uint32_t step = (pollStepUs == 0u) ? 1000u : pollStepUs;
    std::uint32_t elapsed = 0;
    while (!workerFinished.load()) {
        if (elapsed >= maxWaitUs) {
            st.error = -ETIMEDOUT;
            st.detail = "vrmread_free_ecram bounded close wait timed out (prevented LQ-C1-06 spin)";
            return st;
        }
        const std::uint32_t dt = (maxWaitUs - elapsed < step) ? (maxWaitUs - elapsed) : step;
        const int rc = clock.delayUs(dt);
        if (rc != 0) {
            st.error = rc;
            st.detail = "vrmread_free_ecram close wait canceled";
            return st;
        }
        elapsed += dt;
    }
    return st;
}

// --- Class 10: VrmZenithView ---

S02aStatus VrmZenithView::poll(R8VrmController &coreVrm, R8VrmController &socVrm,
                               std::array<VrmTelemetrySample, 2> &out) const {
    S02aStatus st;
    out[0] = VrmTelemetrySample();
    out[1] = VrmTelemetrySample();
    // Atomic pull with zero nested QCoreApplication::processEvents() (fixes LQ-C1-07).
    int rc = pollSingleVrmController(coreVrm, 0, "Core", nullptr, out[0]);
    if (rc == 0) rc = pollSingleVrmController(socVrm, 0, "SOC", nullptr, out[1]);
    if (rc != 0) {
        out[0] = VrmTelemetrySample();
        out[1] = VrmTelemetrySample();
        st.error = rc;
        st.detail = "vrmzenith poll failed";
    }
    return st;
}

// ============================================================================
// 2. Cluster 2 -- ASUS VRM & Voltage Clamp / Latch
// ============================================================================

namespace Vrm1103 {

S02aStatus readVoltageMv(R8SmbusI2cTransport &ecsmb, std::uint8_t addr, int &outMv) {
    S02aStatus st;
    outMv = 0;
    std::uint8_t r15 = 0;
    std::uint8_t r07 = 0;
    int rc = ecsmb.readByte(addr, 0x15u, r15);
    if (rc == 0) rc = ecsmb.readByte(addr, 0x07u, r07);
    if (rc != 0) {
        st.error = rc;
        st.detail = "vrm1103 read_voltage failed";
        return st;
    }
    outMv = (static_cast<int>(r15) * 5 + 245) + static_cast<int>(r07) * 5;
    return st;
}

S02aStatus setVoltageMv(R8SmbusI2cTransport &ecsmb, std::uint8_t addr, int mv, S02aExecMode mode) {
    S02aStatus st;
    if (mode == S02aExecMode::SafeHardwareWrite) {
        if (mv < 245 || mv > 2220) {
            st.error = -ERANGE;
            st.detail = "vrm1103 voltage out of safe range [245, 2220] mV";
            return st;
        }
    } else if (mv < 245) {
        st.addQuirk("LQ-C2-01");
    }

    std::uint8_t r27 = 0;
    std::uint8_t r28 = 0;
    int rc = ecsmb.readByte(addr, 0x27u, r27);
    if (rc == 0) rc = ecsmb.writeByte(addr, 0x27u, static_cast<std::uint8_t>(r27 | 0x08u));
    if (rc == 0) rc = ecsmb.readByte(addr, 0x28u, r28);
    if (rc == 0) rc = ecsmb.writeByte(addr, 0x28u, static_cast<std::uint8_t>(r28 | 0x02u));
    if (rc != 0) {
        st.error = rc;
        st.detail = "vrm1103 enable override bits failed";
        return st;
    }

    std::uint8_t b15 = 0;
    std::uint8_t b07 = 0;
    if (mv > 1520) {
        b15 = 0xffu;
        const int extra = std::min(mv - 1520, 700);
        b07 = static_cast<std::uint8_t>(extra / 5);
    } else {
        b15 = static_cast<std::uint8_t>(((mv - 245) / 5) & 0xff);
        b07 = 0x00u;
    }
    rc = ecsmb.writeByte(addr, 0x15u, b15);
    if (rc == 0) rc = ecsmb.writeByte(addr, 0x07u, b07);
    if (rc != 0) {
        st.error = rc;
        st.detail = "vrm1103 voltage write failed";
    }
    return st;
}

S02aStatus disableOcp(R8SmbusI2cTransport &ecsmb, std::uint8_t addr) {
    S02aStatus st;
    std::uint8_t r25 = 0;
    int rc = ecsmb.readByte(addr, 0x25u, r25);
    if (rc == 0) rc = ecsmb.writeByte(addr, 0x25u, static_cast<std::uint8_t>(r25 | 0x3cu));
    if (rc != 0) {
        st.error = rc;
        st.detail = "vrm1103 disableOcp failed";
    }
    return st;
}

} // namespace Vrm1103

// --- Class 11: AsusVrmController ---

S02aStatus AsusVrmController::init(int checkVrmCode, const std::string &mobo,
                                   bool isAmd, bool isAywOc, S02aExecMode mode) {
    S02aStatus st;
    initialized_ = false;
    state_ = AsusVrmInitState();

    if (checkVrmCode == 0) {
        st.error = -ENODEV;
        st.detail = "asusvrm probe missed (checkvrm()==0); refused exit(0)";
        if (mode == S02aExecMode::FaithfulElfReplay) {
            st.wouldExitProcess = true;
            st.addQuirk("LQ-C1-01");
        }
        return st;
    }

    int code = checkVrmCode;
    if (strContains(mobo, "Z890") && strContains(mobo, "APEX")) {
        code = 0x78a; // 1930
    } else if (isAywOc) {
        code = 0x904; // 2308
    }

    state_.vrmCode = code;
    state_.zenithControlsVisible = strContains(mobo, "ZENIT");
    state_.isMaximus = strContains(mobo, "MAXIMUS");
    state_.isAmd = isAmd;
    initialized_ = true;
    return st;
}

S02aStatus AsusVrmController::readVcoreMv(R8EcTransport *ec, R8VrmController *vrm,
                                          double &outMv) const {
    S02aStatus st;
    outMv = 0.0;
    if (!initialized_) {
        st.error = -ENODEV;
        st.detail = "asusvrm not initialized";
        return st;
    }
    if (state_.vrmCode == 1 && !state_.isMaximus) {
        if (!ec) { st.error = -ENODEV; st.detail = "Missing EC for vrm1405"; return st; }
        std::uint16_t raw = 0;
        const int rc = readEcBe16(*ec, 0, 0xe9u, raw);
        if (rc != 0) { st.error = rc; return st; }
        outMv = state_.isAmd ? (static_cast<double>(raw) * 6.25 + 5.0)
                             : (static_cast<double>(raw) / 12.8);
        return st;
    }
    if (state_.vrmCode == 2) {
        if (!ec) { st.error = -ENODEV; st.detail = "Missing EC for ENCORE vcore"; return st; }
        std::uint8_t raw = 0;
        const int rc = ec->readEcRamByte(0, 0xe9u, raw);
        if (rc != 0) { st.error = rc; return st; }
        outMv = (raw > 0u) ? static_cast<double>((static_cast<int>(raw) - 1) * 10 + 500) : 0.0;
        return st;
    }
    if (!vrm) { st.error = -ENODEV; st.detail = "Missing VRM controller"; return st; }
    const R8VrmTransferResult tr = vrm->readWord(VrmReg::kTargetVcore);
    if (tr.error != 0) { st.error = tr.error; st.resumeError = tr.resumeError; return st; }
    outMv = (tr.scaledValue != 0.0) ? tr.scaledValue : static_cast<double>(tr.rawValue);
    return st;
}

S02aStatus AsusVrmController::writeVcoreMv(R8EcTransport *ec, R8VrmController *vrm,
                                           double targetMv) const {
    S02aStatus st;
    if (!initialized_) { st.error = -ENODEV; return st; }
    if (!std::isfinite(targetMv) || targetMv < 0.0) { st.error = -EINVAL; return st; }

    if (state_.vrmCode == 1 && !state_.isMaximus) {
        if (!ec) { st.error = -ENODEV; return st; }
        if (state_.isAmd) {
            if (targetMv < 5.0 || targetMv > 65535.0 * 6.25 + 5.0) { st.error = -ERANGE; return st; }
            const std::uint16_t raw = static_cast<std::uint16_t>((targetMv - 5.0) / 6.25);
            int rc = writeEcBe16(*ec, 0, 0xe9u, raw);
            if (rc == 0) rc = ec->writeEcRamByte(0, 0xe8u, 1u);
            st.error = rc;
            return st;
        }
        if (targetMv > 65535.0 / 12.8) { st.error = -ERANGE; return st; }
        const std::uint16_t raw = static_cast<std::uint16_t>(targetMv * 12.8);
        int rc = writeEcBe16(*ec, 0, 0xe9u, raw);
        if (rc == 0) rc = ec->writeEcRamByte(0, 0xe8u, 2u);
        st.error = rc;
        return st;
    }
    if (state_.vrmCode == 2) {
        if (!ec) { st.error = -ENODEV; return st; }
        if (targetMv < 500.0 || targetMv > 3040.0) { st.error = -ERANGE; return st; }
        const std::uint8_t raw = static_cast<std::uint8_t>((static_cast<int>(targetMv) - 500) / 10 + 1);
        int rc = ec->writeEcRamByte(0, 0xe9u, raw);
        if (rc == 0) rc = ec->writeEcRamByte(0, 0xe8u, 1u);
        st.error = rc;
        return st;
    }
    if (!vrm) { st.error = -ENODEV; return st; }
    if (targetMv > 65535.0) { st.error = -ERANGE; return st; }
    const R8VrmTransferResult tr = vrm->writeWord(VrmReg::kTargetVcore,
                                                  static_cast<std::uint16_t>(targetMv));
    st.resumeError = tr.resumeError;
    st.error = (tr.error != 0) ? tr.error : tr.resumeError;
    return st;
}

S02aStatus AsusVrmController::applyLoadline(R8VrmController *vrm, const std::string &text) const {
    S02aStatus st;
    if (isAllWhitespace(text)) {
        st.error = -EINVAL;
        st.showsDialog = true;
        st.dialogTitle = "Error";
        st.dialogText = "Nothing to set!";
        return st;
    }
    if (!vrm) { st.error = -ENODEV; return st; }
    std::int32_t lvl = 0;
    if (!parseStrictInt(text, lvl, false)) {
        st.error = -EINVAL;
        st.detail = "Invalid loadline integer";
        return st;
    }
    const R8VrmTransferResult tr = vrm->writeWord(VrmReg::kLoadline, static_cast<std::uint16_t>(lvl));
    st.error = tr.error;
    st.resumeError = tr.resumeError;
    if (st.error == 0) {
        st.showsDialog = true;
        st.dialogTitle = "Write";
        st.dialogText = "Applied!";
    }
    return st;
}

S02aStatus AsusVrmController::disableOcp(R8VrmController *vrm) const {
    S02aStatus st;
    if (!vrm) { st.error = -ENODEV; return st; }
    const R8VrmTransferResult tr = vrm->disableOcp(0u);
    st.error = tr.error;
    st.resumeError = tr.resumeError;
    return st;
}

S02aStatus AsusVrmController::applyZenithDramAb(R8SmbusI2cTransport &ecsmb, int mv,
                                                S02aExecMode mode) const {
    return Vrm1103::setVoltageMv(ecsmb, Vrm1103::kAddrDramAb, mv, mode);
}

S02aStatus AsusVrmController::applyZenithDramCd(R8SmbusI2cTransport &ecsmb, int mv,
                                                S02aExecMode mode) const {
    return Vrm1103::setVoltageMv(ecsmb, Vrm1103::kAddrDramCd, mv, mode);
}

S02aStatus AsusVrmController::maxZenithAbcdOcp(R8SmbusI2cTransport &ecsmb) const {
    S02aStatus st = Vrm1103::disableOcp(ecsmb, Vrm1103::kAddrDramAb);
    if (st.error != 0) return st;
    return Vrm1103::disableOcp(ecsmb, Vrm1103::kAddrDramCd);
}

// --- Class 12 & 13: v_clamp2 & v_clamp3 ---

const std::vector<const char *> &vClamp3HiddenWidgets() {
    static const std::vector<const char *> kHidden = {
        "radioButton", "radioButton_2", "label_4", "label_3", "lineEdit_3",
        "label_7", "label_14", "lineEdit_12", "pushButton_6"
    };
    return kHidden;
}

bool vClamp3PollingActive(S02aExecMode mode, S02aStatus *status) {
    if (mode == S02aExecMode::FaithfulElfReplay) {
        if (status) status->addQuirk("LQ-C2-02");
        return false;
    }
    return true;
}

double interpolateVClampMv(double tempC, std::uint8_t coldC, std::uint8_t hotC,
                           double lowMv, double highMv) {
    if (hotC == coldC) return lowMv;
    if (hotC > coldC) {
        if (tempC <= static_cast<double>(coldC)) return lowMv;
        if (tempC >= static_cast<double>(hotC)) return highMv;
        return lowMv + (highMv - lowMv) *
            ((tempC - static_cast<double>(coldC)) / static_cast<double>(hotC - coldC));
    }
    // Defensive handling if thresholds are inverted.
    if (tempC >= static_cast<double>(coldC)) return lowMv;
    if (tempC <= static_cast<double>(hotC)) return highMv;
    return lowMv + (highMv - lowMv) *
        ((static_cast<double>(coldC) - tempC) / static_cast<double>(coldC - hotC));
}

S02aStatus checkVClamp2VisualDelta(const VClampDynamicConfig &cfg) {
    S02aStatus st;
    const int ceilDelta = static_cast<int>(cfg.ceilHotC) - static_cast<int>(cfg.ceilColdC);
    const int floorDelta = static_cast<int>(cfg.floorHotC) - static_cast<int>(cfg.floorColdC);
    if (ceilDelta == 0 && floorDelta == 0) {
        st.error = -EINVAL;
        st.showsDialog = true;
        st.dialogTitle = "Error";
        st.dialogText = "No Temp Delta!";
    }
    return st;
}

S02aStatus readIntelPkgTempC(R8LowLevelBus &bus, unsigned cpu, int &outTempC) {
    S02aStatus st;
    outTempC = 0;
    std::uint64_t targetMsr = 0;
    std::uint64_t thermMsr = 0;
    int rc = bus.msrRead(cpu, 0x1a2u, targetMsr);
    if (rc == 0) rc = bus.msrRead(cpu, 0x19cu, thermMsr);
    if (rc != 0) {
        st.error = rc;
        st.detail = "Failed reading Intel package thermal MSRs";
        return st;
    }
    const int tjMax = static_cast<int>((targetMsr >> 16) & 0xffu);
    const int digitalReadout = static_cast<int>((thermMsr >> 16) & 0x7fu);
    outTempC = tjMax - digitalReadout;
    return st;
}

S02aStatus readAmdTsi0TempC(R8LowLevelBus &bus, std::uint16_t hwmIndexPort,
                            int &outTempC, S02aExecMode mode) {
    outTempC = 0;
    std::uint8_t raw = 0;
    S02aStatus st = sioReadData(bus, hwmIndexPort, 4u, 0x09u, raw, mode);
    if (st.error == 0) {
        outTempC = static_cast<int>(raw);
    }
    return st;
}

S02aStatus readVClampStatic(R8EcTransport &ec, bool isAmd, bool isArlVClamp3,
                            VClampStaticConfig &out) {
    S02aStatus st;
    out = VClampStaticConfig();
    out.isAmd = isAmd;
    out.isArlVClamp3 = isArlVClamp3;

    if (isArlVClamp3) {
        std::uint16_t rawMax = 0;
        std::uint16_t rawMin = 0;
        int rc = ec.writeEcRamByte(1, 0x80u, 0u);
        if (rc == 0) rc = readEcBe16(ec, 1, 0x87u, rawMax);
        if (rc == 0) rc = ec.writeEcRamByte(1, 0x80u, 1u);
        if (rc == 0) rc = readEcBe16(ec, 1, 0x87u, rawMin);
        if (rc != 0) {
            out = VClampStaticConfig();
            st.error = rc;
            return st;
        }
        out.hasVMax = true;
        out.vmaxMv = static_cast<double>(rawMax) * 0.25;
        out.hasVMin = true;
        out.vminMv = static_cast<double>(rawMin) * 0.25;
        return st;
    }

    std::uint16_t rawMax = 0;
    std::uint16_t rawMin = 0;
    std::uint16_t rawCo = 0;
    std::uint8_t enReg = 0;
    int rc = 0;
    if (isAmd) {
        rc = readEcBe16(ec, 3, 0x36u, rawMax);
        if (rc == 0) rc = readEcBe16(ec, 3, 0x38u, rawMin);
        if (rc == 0) rc = readEcBe16(ec, 3, 0x3au, rawCo);
    } else {
        rc = readEcBe16(ec, 3, 0x38u, rawMax);
        if (rc == 0) rc = readEcBe16(ec, 3, 0x3au, rawMin);
    }
    if (rc == 0) rc = ec.readEcRamByte(0, 0xd6u, enReg);
    if (rc != 0) {
        out = VClampStaticConfig();
        st.error = rc;
        return st;
    }
    out.hasVMax = true;
    out.vmaxMv = static_cast<double>(rawMax) * 6.25;
    out.hasVMin = true;
    out.vminMv = static_cast<double>(rawMin) * 6.25;
    if (isAmd) {
        out.hasCoMitigator = true;
        out.coMitigatorMv = static_cast<double>(rawCo) * 6.25;
    }
    out.enableStatic = (enReg & 0x20u) != 0u;
    return st;
}

S02aStatus applyVClampStatic(R8EcTransport &ec, const VClampStaticConfig &cfg, S02aExecMode mode) {
    S02aStatus st;
    if (cfg.isArlVClamp3) {
        if (!cfg.hasVMin && !cfg.hasVMax) {
            if (mode == S02aExecMode::SafeHardwareWrite) {
                st.error = -EINVAL;
                st.showsDialog = true;
                st.dialogTitle = "Error";
                st.dialogText = "Nothing to Write!";
                return st;
            }
            st.addQuirk("LQ-C2-03");
            st.showsDialog = true;
            st.dialogTitle = "Write";
            st.dialogText = "Applied!";
            return st;
        }
        // Pre-validate finite bounds before ANY EC write (eliminates NaN/Inf/overflow UB).
        if (cfg.hasVMax && (!std::isfinite(cfg.vmaxMv) || cfg.vmaxMv < 0.0 || cfg.vmaxMv > 16383.75)) {
            st.error = -ERANGE;
            return st;
        }
        if (cfg.hasVMin && (!std::isfinite(cfg.vminMv) || cfg.vminMv < 0.0 || cfg.vminMv > 16383.75)) {
            st.error = -ERANGE;
            return st;
        }
        // Real ELF v_clamp3::on_pushButton_4_clicked (0xa15fe3): disable dynamic VClamp
        // (clear EC[1, 0x89] bit 0) before committing static VMax/VMin targets.
        int rc = rmwEcBit(ec, 1, 0x89u, 0x01u, false);
        if (rc == 0 && cfg.hasVMax) {
            rc = ec.writeEcRamByte(1, 0x80u, 0u);
            if (rc == 0) rc = writeEcBe16(ec, 1, 0x87u, static_cast<std::uint16_t>(cfg.vmaxMv * 4.0));
        }
        if (rc == 0 && cfg.hasVMin) {
            rc = ec.writeEcRamByte(1, 0x80u, 1u);
            if (rc == 0) rc = writeEcBe16(ec, 1, 0x87u, static_cast<std::uint16_t>(cfg.vminMv * 4.0));
        }
        st.error = rc;
        if (rc == 0) {
            st.showsDialog = true;
            st.dialogTitle = "Write";
            st.dialogText = "Applied!";
        }
        return st;
    }

    // v_clamp2 (6.25 mV/LSB, Bank 3 + EC[0, 0xd6] bit 5)
    static const double kMaxVClamp2Mv = 65535.0 * 6.25;
    if (cfg.hasVMax && (!std::isfinite(cfg.vmaxMv) || cfg.vmaxMv < 0.0 || cfg.vmaxMv > kMaxVClamp2Mv)) {
        st.error = -ERANGE;
        return st;
    }
    if (cfg.hasVMin && (!std::isfinite(cfg.vminMv) || cfg.vminMv < 0.0 || cfg.vminMv > kMaxVClamp2Mv)) {
        st.error = -ERANGE;
        return st;
    }
    if (cfg.isAmd && cfg.hasCoMitigator &&
        (!std::isfinite(cfg.coMitigatorMv) || cfg.coMitigatorMv < 0.0 || cfg.coMitigatorMv > kMaxVClamp2Mv)) {
        st.error = -ERANGE;
        return st;
    }

    int rc = 0;
    if (cfg.hasVMax) {
        const std::uint8_t off = cfg.isAmd ? 0x36u : 0x38u;
        rc = writeEcBe16(ec, 3, off, static_cast<std::uint16_t>(cfg.vmaxMv / 6.25));
    }
    if (rc == 0 && cfg.hasVMin) {
        const std::uint8_t off = cfg.isAmd ? 0x38u : 0x3au;
        rc = writeEcBe16(ec, 3, off, static_cast<std::uint16_t>(cfg.vminMv / 6.25));
    }
    if (rc == 0 && cfg.isAmd && cfg.hasCoMitigator) {
        rc = writeEcBe16(ec, 3, 0x3au, static_cast<std::uint16_t>(cfg.coMitigatorMv / 6.25));
    }
    if (rc == 0) {
        rc = rmwEcBit(ec, 0, 0xd6u, 0x20u, cfg.enableStatic);
    }
    st.error = rc;
    if (rc == 0) {
        st.showsDialog = true;
        st.dialogTitle = "Write";
        st.dialogText = "Applied!";
    }
    return st;
}

S02aStatus applyVClamp3StaticEdits(R8EcTransport &ec,
                                   const std::string &lineEditVMin,
                                   const std::string &lineEdit2VMax,
                                   const std::string &lineEdit3Hidden,
                                   S02aExecMode mode) {
    S02aStatus st;
    const bool hasMin = !isAllWhitespace(lineEditVMin);
    const bool hasMax = !isAllWhitespace(lineEdit2VMax);
    const bool hasHidden3 = !isAllWhitespace(lineEdit3Hidden);

    if (mode == S02aExecMode::FaithfulElfReplay) {
        // Reproduces LQ-C2-03: checks lineEdit_3 + lineEdit + lineEdit (ignores lineEdit_2!)
        // and falls through from "Nothing to Write!" straight into "Applied!".
        const bool legacyEmpty = (!hasHidden3 && !hasMin && !hasMin);
        if (legacyEmpty) {
            st.addQuirk("LQ-C2-03");
        }
        VClampStaticConfig cfg;
        cfg.isArlVClamp3 = true;
        if (hasMin) {
            cfg.hasVMin = true;
            cfg.vminMv = boardQtToDouble(lineEditVMin);
        }
        if (hasMax && !legacyEmpty) {
            cfg.hasVMax = true;
            cfg.vmaxMv = boardQtToDouble(lineEdit2VMax);
        }
        if (cfg.hasVMin || cfg.hasVMax) {
            S02aStatus w = applyVClampStatic(ec, cfg, mode);
            for (const auto &q : st.quirksTriggered) w.addQuirk(q.c_str());
            return w;
        }
        st.showsDialog = true;
        st.dialogTitle = "Write";
        st.dialogText = "Applied!";
        return st;
    }

    // SafeHardwareWrite: checks lineEdit (VMin) AND lineEdit_2 (VMax); returns early on empty.
    if (!hasMin && !hasMax) {
        st.error = -EINVAL;
        st.showsDialog = true;
        st.dialogTitle = "Error";
        st.dialogText = "Nothing to Write!";
        return st;
    }
    VClampStaticConfig cfg;
    cfg.isArlVClamp3 = true;
    if (hasMin) {
        double v = 0.0;
        if (!parseStrictDouble(lineEditVMin, v)) {
            st.error = -EINVAL;
            st.detail = "Invalid VMin value in v_clamp3";
            return st;
        }
        cfg.hasVMin = true;
        cfg.vminMv = v;
    }
    if (hasMax) {
        double v = 0.0;
        if (!parseStrictDouble(lineEdit2VMax, v)) {
            st.error = -EINVAL;
            st.detail = "Invalid VMax value in v_clamp3";
            return st;
        }
        cfg.hasVMax = true;
        cfg.vmaxMv = v;
    }
    return applyVClampStatic(ec, cfg, mode);
}

S02aStatus readVClampDynamic(R8EcTransport &ec, bool isArlVClamp3, std::uint8_t bank1Base,
                             VClampDynamicConfig &out) {
    S02aStatus st;
    out = VClampDynamicConfig();
    const std::uint8_t base = isArlVClamp3 ? 0x00u : bank1Base;
    out.isArlVClamp3 = isArlVClamp3;
    out.bank1Base = base;

    const double lsb = isArlVClamp3 ? 0.25 : 6.25;
    const std::uint8_t selOff = static_cast<std::uint8_t>(base - 0x80u);
    const std::uint8_t hiOff  = static_cast<std::uint8_t>(base - 0x7fu);
    const std::uint8_t loOff  = static_cast<std::uint8_t>(base - 0x7du);
    const std::uint8_t cOff   = static_cast<std::uint8_t>(base - 0x7bu);
    const std::uint8_t hOff   = static_cast<std::uint8_t>(base - 0x7au);

    std::uint16_t rawCeilHi = 0, rawCeilLo = 0, rawFloorHi = 0, rawFloorLo = 0;
    std::uint8_t enByte = 0;

    int rc = ec.writeEcRamByte(1, selOff, 0u);
    if (rc == 0) rc = readEcBe16(ec, 1, hiOff, rawCeilHi);
    if (rc == 0) rc = readEcBe16(ec, 1, loOff, rawCeilLo);
    if (rc == 0) rc = ec.readEcRamByte(1, cOff, out.ceilColdC);
    if (rc == 0) rc = ec.readEcRamByte(1, hOff, out.ceilHotC);

    if (rc == 0) rc = ec.writeEcRamByte(1, selOff, 1u);
    if (rc == 0) rc = readEcBe16(ec, 1, hiOff, rawFloorHi);
    if (rc == 0) rc = readEcBe16(ec, 1, loOff, rawFloorLo);
    if (rc == 0) rc = ec.readEcRamByte(1, cOff, out.floorColdC);
    if (rc == 0) rc = ec.readEcRamByte(1, hOff, out.floorHotC);
    // Real ELF v_clamp2::isit_dynamic (0xa0f040) vs v_clamp3::isit_dynamic (0xa15a40):
    // ONLY v_clamp3 has EC[1, 0x89] bit 0; v_clamp2 checks non-zero across the 12 dynamic bytes
    // (never touching EC[1, base - 0x77], which wraps to 0x9B = ringdos::sleepThreads on AMD!).
    if (rc == 0 && isArlVClamp3) {
        rc = ec.readEcRamByte(1, 0x89u, enByte);
    }

    if (rc != 0) {
        out = VClampDynamicConfig();
        st.error = rc;
        return st;
    }
    out.ceilHighMv  = static_cast<double>(rawCeilHi) * lsb;
    out.ceilLowMv   = static_cast<double>(rawCeilLo) * lsb;
    out.floorHighMv = static_cast<double>(rawFloorHi) * lsb;
    out.floorLowMv  = static_cast<double>(rawFloorLo) * lsb;
    if (isArlVClamp3) {
        out.enableDynamic = (enByte & 0x01u) != 0u;
    } else {
        out.enableDynamic = (rawCeilHi != 0u || rawCeilLo != 0u ||
                             out.ceilColdC != 0u || out.ceilHotC != 0u ||
                             rawFloorHi != 0u || rawFloorLo != 0u ||
                             out.floorColdC != 0u || out.floorHotC != 0u);
    }
    return st;
}

S02aStatus applyVClampDynamic(R8EcTransport &ec, const VClampDynamicConfig &cfg, S02aExecMode mode) {
    (void)mode;
    S02aStatus st;
    const std::uint8_t base = cfg.isArlVClamp3 ? 0x00u : cfg.bank1Base;
    const double invLsb = cfg.isArlVClamp3 ? 4.0 : (1.0 / 6.25);
    const double maxMv = cfg.isArlVClamp3 ? (65535.0 / 4.0) : (65535.0 * 6.25);
    auto validMv = [maxMv](double v) -> bool {
        return std::isfinite(v) && v >= 0.0 && v <= maxMv;
    };
    if (!validMv(cfg.ceilLowMv) || !validMv(cfg.ceilHighMv) ||
        !validMv(cfg.floorLowMv) || !validMv(cfg.floorHighMv)) {
        st.error = -ERANGE;
        return st;
    }
    if (cfg.writeCoMitigator && !cfg.isArlVClamp3) {
        if (!inRangeFinite(cfg.coMitigatorMv, 0.0, 65535.0 * 6.25)) {
            st.error = -ERANGE;
            return st;
        }
    }
    const std::uint8_t selOff = static_cast<std::uint8_t>(base - 0x80u);
    const std::uint8_t hiOff  = static_cast<std::uint8_t>(base - 0x7fu);
    const std::uint8_t loOff  = static_cast<std::uint8_t>(base - 0x7du);
    const std::uint8_t cOff   = static_cast<std::uint8_t>(base - 0x7bu);
    const std::uint8_t hOff   = static_cast<std::uint8_t>(base - 0x7au);

    int rc = 0;
    // Real ELF v_clamp2::on_pushButton_5_clicked (0xa105f0): on AMD, write optional
    // CO Mitigator (EC[3, 0x3A..0x3B], 6.25 mV/LSB) before Bank-1 dynamic registers.
    if (cfg.writeCoMitigator && !cfg.isArlVClamp3) {
        rc = writeEcBe16(ec, 3, 0x3au, static_cast<std::uint16_t>(cfg.coMitigatorMv / 6.25));
        if (rc != 0) {
            st.error = rc;
            return st;
        }
    }
    if (!cfg.isArlVClamp3 && !cfg.enableDynamic) {
        // Real ELF v_clamp2::disable_dynamic (0xa0eeb0): zeroes all 12 temp/volt bytes
        // across sel=0 and sel=1 without touching EC[1, base - 0x77] (0x9B on AMD!).
        for (std::uint8_t sel = 0u; sel < 2u && rc == 0; ++sel) {
            rc = ec.writeEcRamByte(1, selOff, sel);
            if (rc == 0) rc = writeEcBe16(ec, 1, hiOff, 0u);
            if (rc == 0) rc = writeEcBe16(ec, 1, loOff, 0u);
            if (rc == 0) rc = ec.writeEcRamByte(1, cOff, 0u);
            if (rc == 0) rc = ec.writeEcRamByte(1, hOff, 0u);
        }
        st.error = rc;
        return st;
    }

    rc = ec.writeEcRamByte(1, selOff, 0u);
    if (rc == 0) rc = writeEcBe16(ec, 1, hiOff, static_cast<std::uint16_t>(cfg.ceilHighMv * invLsb));
    if (rc == 0) rc = writeEcBe16(ec, 1, loOff, static_cast<std::uint16_t>(cfg.ceilLowMv * invLsb));
    if (rc == 0) rc = ec.writeEcRamByte(1, cOff, cfg.ceilColdC);
    if (rc == 0) rc = ec.writeEcRamByte(1, hOff, cfg.ceilHotC);

    if (rc == 0) rc = ec.writeEcRamByte(1, selOff, 1u);
    if (rc == 0) rc = writeEcBe16(ec, 1, hiOff, static_cast<std::uint16_t>(cfg.floorHighMv * invLsb));
    if (rc == 0) rc = writeEcBe16(ec, 1, loOff, static_cast<std::uint16_t>(cfg.floorLowMv * invLsb));
    if (rc == 0) rc = ec.writeEcRamByte(1, cOff, cfg.floorColdC);
    if (rc == 0) rc = ec.writeEcRamByte(1, hOff, cfg.floorHotC);
    // ONLY v_clamp3 uses EC[1, 0x89] bit 0 enable gate (v_clamp2 has no enable register).
    if (rc == 0 && cfg.isArlVClamp3) {
        rc = rmwEcBit(ec, 1, 0x89u, 0x01u, cfg.enableDynamic);
    }

    st.error = rc;
    return st;
}

// --- Class 14: vlatch ---

S02aStatus setVLatchRunning(R8EcTransport &ec, bool start) {
    S02aStatus st;
    int rc = 0;
    if (start) {
        for (std::uint8_t off = 0x65u; off <= 0x68u && rc == 0; ++off) {
            rc = ec.writeEcRamByte(1, off, 0u);
        }
        if (rc == 0) rc = ec.writeEcRamByte(1, 0x64u, 1u);
    } else {
        rc = ec.writeEcRamByte(1, 0x64u, 0u);
    }
    st.error = rc;
    return st;
}

S02aStatus readVLatch(R8EcTransport &ec, S02aExecMode mode,
                      double &vminMv, double &vmaxMv, std::uint32_t &pkToPkMv) {
    S02aStatus st;
    vminMv = 0.0;
    vmaxMv = 0.0;
    pkToPkMv = 0u;

    std::uint16_t rawMax = 0;
    std::uint16_t rawMin = 0;
    int rc = readEcBe16(ec, 1, 0x65u, rawMax);
    if (rc == 0) rc = readEcBe16(ec, 1, 0x67u, rawMin);
    if (rc != 0) {
        st.error = rc;
        return st;
    }

    vmaxMv = static_cast<double>(rawMax) * 6.25;
    vminMv = static_cast<double>(rawMin) * 6.25;
    const std::uint32_t uMax = static_cast<std::uint32_t>(vmaxMv);
    const std::uint32_t uMin = static_cast<std::uint32_t>(vminMv);

    if (uMax >= uMin) {
        pkToPkMv = uMax - uMin;
    } else if (mode == S02aExecMode::SafeHardwareWrite) {
        // Fixes LQ-C2-04: clamps instead of unsigned 32-bit underflow.
        pkToPkMv = 0u;
    } else {
        st.addQuirk("LQ-C2-04");
        pkToPkMv = uMax - uMin; // Intentional u32 wrap in FaithfulElfReplay
    }
    return st;
}

std::array<std::string, 3> formatVLatchDisplay(double vminMv, double vmaxMv,
                                               std::uint32_t pkToPkMv,
                                               S02aExecMode mode) {
    std::array<std::string, 3> out;
    if (mode == S02aExecMode::FaithfulElfReplay) {
        // Real ELF vlatch::update (0xa27420): truncates to unsigned int with no " mv" suffix.
        const std::uint32_t uMin = inRangeFinite(vminMv, 0.0, 4294967295.0)
            ? static_cast<std::uint32_t>(vminMv) : 0u;
        const std::uint32_t uMax = inRangeFinite(vmaxMv, 0.0, 4294967295.0)
            ? static_cast<std::uint32_t>(vmaxMv) : 0u;
        out[0] = std::to_string(uMin);
        out[1] = std::to_string(uMax);
        out[2] = std::to_string(pkToPkMv);
        return out;
    }
    out[0] = boardQtNumber(vminMv) + " mv";
    out[1] = boardQtNumber(vmaxMv) + " mv";
    out[2] = std::to_string(pkToPkMv) + " mv";
    return out;
}

S02aStatus closeVLatch(R8EcTransport &ec, S02aExecMode mode) {
    S02aStatus st;
    if (mode == S02aExecMode::FaithfulElfReplay) {
        // Legacy LQ-C2-05: closeEvent never clears EC[1,0x64].
        st.addQuirk("LQ-C2-05");
        return st;
    }
    return setVLatchRunning(ec, false);
}

// ============================================================================
// 3. Cluster 3 -- DOS & Dynamic EDC (4 Classes)
// ============================================================================

S02aStatus readDos(R8EcTransport &ec, DosConfig &out) {
    S02aStatus st;
    out = DosConfig();
    int rc = ec.readEcRamByte(1, 0x80u, out.currentA);
    if (rc == 0) rc = ec.readEcRamByte(1, 0x83u, out.tempC);
    if (rc == 0) rc = ec.readEcRamByte(1, 0x81u, out.hyst);
    if (rc != 0) {
        out = DosConfig();
        st.error = rc;
    }
    return st;
}

S02aStatus applyDos(R8EcTransport &ec, const DosConfig &cfg) {
    S02aStatus st;
    int rc = 0;
    if (cfg.hasCurrent) rc = ec.writeEcRamByte(1, 0x80u, cfg.currentA);
    if (rc == 0 && cfg.hasTemp) rc = ec.writeEcRamByte(1, 0x83u, cfg.tempC);
    if (rc == 0 && cfg.hasHyst) rc = ec.writeEcRamByte(1, 0x81u, cfg.hyst);
    if (rc == 0) rc = ec.writeEcRamByte(1, 0x82u, 1u); // commit strobe
    st.error = rc;
    if (rc == 0) {
        st.showsDialog = true;
        st.dialogTitle = "Write";
        st.dialogText = "Applied!";
    }
    return st;
}

S02aStatus readHeavyDos(R8EcTransport &ec, R8VrmController *vrm, HeavyDosConfig &out) {
    S02aStatus st;
    out = HeavyDosConfig();
    std::uint8_t dynByte = 0;
    int rc = readEcBe16(ec, 1, 0x7fu, out.currentA);
    if (rc == 0) rc = ec.readEcRamByte(1, 0x83u, out.tempC);
    if (rc == 0) rc = ec.readEcRamByte(1, 0x81u, out.hyst);
    if (rc == 0) rc = ec.readEcRamByte(1, 0x87u, dynByte);
    if (rc != 0) {
        out = HeavyDosConfig();
        st.error = rc;
        return st;
    }
    out.dynCo = (dynByte & 0x01u) != 0u;
    if (vrm) {
        const R8VrmTransferResult tr = vrm->readWord(VrmReg::kOcpWarn);
        if (tr.error != 0) {
            out = HeavyDosConfig();
            st.error = tr.error;
            st.resumeError = tr.resumeError;
            return st;
        }
        out.hasPeak = true;
        out.peakA = tr.rawValue;
    }
    return st;
}

S02aStatus applyHeavyDos(R8EcTransport &ec, R8VrmController *vrm, const HeavyDosConfig &cfg) {
    S02aStatus st;
    // Pre-clears EC[2, 0x4a]=0, EC[1, 0x7f]=0, EC[1, 0x80]=0.
    int rc = ec.writeEcRamByte(2, 0x4au, 0u);
    if (rc == 0) rc = ec.writeEcRamByte(1, 0x7fu, 0u);
    if (rc == 0) rc = ec.writeEcRamByte(1, 0x80u, 0u);
    if (rc == 0) rc = writeEcBe16(ec, 1, 0x7fu, cfg.currentA);
    if (rc == 0) rc = ec.writeEcRamByte(1, 0x83u, cfg.tempC);
    if (rc == 0) rc = ec.writeEcRamByte(1, 0x81u, cfg.hyst);
    if (rc == 0) rc = ec.writeEcRamByte(1, 0x82u, 0u);
    if (rc == 0) rc = rmwEcBit(ec, 1, 0x87u, 0x01u, cfg.dynCo);
    if (rc != 0) {
        st.error = rc;
        return st;
    }
    if (cfg.hasPeak && vrm) {
        const R8VrmTransferResult tr = vrm->writeWord(VrmReg::kOcpWarn,
                                                      static_cast<std::uint16_t>(cfg.peakA));
        st.error = tr.error;
        st.resumeError = tr.resumeError;
    }
    return st;
}

std::uint8_t computeRingDosDefaultSleepThreads(unsigned eCores, unsigned pThreads, bool htEnabled) {
    const unsigned count = eCores + (htEnabled ? pThreads : (pThreads / 2u));
    return static_cast<std::uint8_t>(count > 255u ? 255u : count);
}

S02aStatus parseRingDosEdits(const RingDosEdits &edits, unsigned eCores, unsigned pThreads,
                             bool htEnabled, RingDosConfig &out) {
    S02aStatus st;
    out = RingDosConfig();
    const std::uint8_t defSleep = computeRingDosDefaultSleepThreads(eCores, pThreads, htEnabled);

    const auto isDefaultOrEmpty = [](const std::string &s) -> bool {
        const std::string t = trimAscii(s);
        return t.empty() || t == "default";
    };

    if (!isDefaultOrEmpty(edits.currentText)) {
        std::int32_t v = 0;
        if (!parseStrictInt(edits.currentText, v, false) || v > 255) { st.error = -EINVAL; return st; }
        out.hasCurrent = true;
        out.currentA = static_cast<std::uint8_t>(v);
    } else {
        out.hasCurrent = false;
    }

    if (isDefaultOrEmpty(edits.lowRatioText)) {
        out.lowRatio = 42u;
    } else {
        std::int32_t v = 0;
        if (!parseStrictInt(edits.lowRatioText, v, false) || v > 255) { st.error = -EINVAL; return st; }
        out.lowRatio = static_cast<std::uint8_t>(v);
    }

    if (isDefaultOrEmpty(edits.highRatioText)) {
        out.highRatio = 47u;
    } else {
        std::int32_t v = 0;
        if (!parseStrictInt(edits.highRatioText, v, false) || v > 255) { st.error = -EINVAL; return st; }
        out.highRatio = static_cast<std::uint8_t>(v);
    }

    if (isDefaultOrEmpty(edits.sleepThreadsText)) {
        out.sleepThreads = defSleep;
    } else {
        std::int32_t v = 0;
        if (!parseStrictInt(edits.sleepThreadsText, v, false) || v > 255) { st.error = -EINVAL; return st; }
        out.sleepThreads = (v == 0) ? defSleep : static_cast<std::uint8_t>(v);
    }

    if (isDefaultOrEmpty(edits.lowMvText)) {
        out.lowMv = 0u;
    } else {
        std::int32_t v = 0;
        if (!parseStrictInt(edits.lowMvText, v, false) || v > 65535) { st.error = -EINVAL; return st; }
        out.lowMv = static_cast<std::uint16_t>(v);
    }

    if (isDefaultOrEmpty(edits.highMvText)) {
        out.highMv = 0u;
    } else {
        std::int32_t v = 0;
        if (!parseStrictInt(edits.highMvText, v, false) || v > 65535) { st.error = -EINVAL; return st; }
        out.highMv = static_cast<std::uint16_t>(v);
    }
    return st;
}

S02aStatus readRingDos(R8EcTransport &ec, unsigned eCores, unsigned pThreads, bool htEnabled,
                       RingDosConfig &out, std::array<std::string, 6> *displayOut) {
    S02aStatus st;
    out = RingDosConfig();
    int rc = ec.readEcRamByte(1, 0x98u, out.currentA);
    if (rc == 0) rc = ec.readEcRamByte(1, 0x99u, out.lowRatio);
    if (rc == 0) rc = ec.readEcRamByte(1, 0x9au, out.highRatio);
    if (rc == 0) rc = ec.readEcRamByte(1, 0x9bu, out.sleepThreads);
    if (rc == 0) rc = readEcBe16(ec, 1, 0x9du, out.lowMv);
    if (rc == 0) rc = readEcBe16(ec, 1, 0x9fu, out.highMv);
    if (rc != 0) {
        out = RingDosConfig();
        st.error = rc;
        return st;
    }
    out.hasCurrent = (out.currentA != 0u);
    if (displayOut) {
        const std::uint8_t defSleep = computeRingDosDefaultSleepThreads(eCores, pThreads, htEnabled);
        (*displayOut)[0] = (out.currentA == 0u) ? "default" : std::to_string(out.currentA);
        (*displayOut)[1] = (out.lowRatio == 0u) ? "default" : std::to_string(out.lowRatio);
        (*displayOut)[2] = (out.highRatio == 0u) ? "default" : std::to_string(out.highRatio);
        (*displayOut)[3] = std::to_string(out.sleepThreads == 0u ? defSleep : out.sleepThreads);
        (*displayOut)[4] = (out.lowMv == 0u) ? "default" : std::to_string(out.lowMv);
        (*displayOut)[5] = (out.highMv == 0u) ? "default" : std::to_string(out.highMv);
    }
    return st;
}

S02aStatus applyRingDos(R8EcTransport &ec, const RingDosConfig &cfg) {
    S02aStatus st;
    int rc = 0;
    if (cfg.hasCurrent) {
        rc = ec.writeEcRamByte(1, 0x98u, cfg.currentA);
    }
    if (rc == 0) rc = ec.writeEcRamByte(1, 0x99u, cfg.lowRatio);
    if (rc == 0) rc = ec.writeEcRamByte(1, 0x9au, cfg.highRatio);
    if (rc == 0) rc = ec.writeEcRamByte(1, 0x9bu, cfg.sleepThreads);
    if (rc == 0) rc = writeEcBe16(ec, 1, 0x9du, cfg.lowMv);
    if (rc == 0) rc = writeEcBe16(ec, 1, 0x9fu, cfg.highMv);
    st.error = rc;
    return st;
}

S02aStatus readDynEdcSlot(R8EcTransport &ec, std::uint8_t algoIdx, DynEdcSlotConfig &out,
                          std::string *levelLabelOut) {
    S02aStatus st;
    out = DynEdcSlotConfig();
    if (algoIdx > 2u) {
        st.error = -EINVAL;
        st.detail = "dyn_edc slot index must be 0..2";
        return st;
    }

    std::uint8_t enReg = 0;
    std::uint16_t r1 = 0, r2 = 0, r3 = 0;
    int rc = ec.writeEcRamByte(1, 0xc3u, algoIdx);
    if (rc == 0) rc = ec.readEcRamByte(1, 0xc1u, enReg);
    if (rc == 0) rc = ec.readEcRamByte(1, 0xc2u, out.cond);
    if (rc == 0) rc = ec.readEcRamByte(1, 0xc4u, out.action);
    if (rc == 0) rc = ec.readEcRamByte(1, 0xc5u, out.currentLevel);
    if (rc == 0) rc = readEcBe16(ec, 1, 0xc6u, out.t1);
    if (rc == 0) rc = readEcBe16(ec, 1, 0xc8u, out.t2);
    if (rc == 0) rc = readEcBe16(ec, 1, 0xd0u, r1);
    if (rc == 0) rc = readEcBe16(ec, 1, 0xd2u, r2);
    if (rc == 0) rc = readEcBe16(ec, 1, 0xd4u, r3);
    if (rc != 0) {
        out = DynEdcSlotConfig();
        st.error = rc;
        return st;
    }

    out.algoIdx = algoIdx;
    out.enable = (enReg & 0x01u) != 0u;
    const std::int32_t bias = (out.action == DynEdcSlotConfig::kActionCcdPriority)
        ? DynEdcSlotConfig::kAction0aOffset : 0;
    out.v1 = static_cast<std::int32_t>(r1) - bias;
    out.v2 = static_cast<std::int32_t>(r2) - bias;
    out.v3 = static_cast<std::int32_t>(r3) - bias;

    if (levelLabelOut) {
        if (out.currentLevel <= 3u) {
            *levelLabelOut = "Current Level: " + std::to_string(out.currentLevel);
        } else {
            *levelLabelOut = "Current Level: N/A";
        }
    }
    return st;
}

S02aStatus applyDynEdcSlot(R8EcTransport &ec, const DynEdcSlotConfig &cfg) {
    S02aStatus st;
    if (cfg.algoIdx > 2u || cfg.cond > 2u || cfg.action > 10u) {
        st.error = -EINVAL;
        st.detail = "dyn_edc slot/condition/action out of range";
        return st;
    }

    const std::int32_t bias = (cfg.action == DynEdcSlotConfig::kActionCcdPriority)
        ? DynEdcSlotConfig::kAction0aOffset : 0;
    const std::int32_t e1 = cfg.v1 + bias;
    const std::int32_t e2 = cfg.v2 + bias;
    const std::int32_t e3 = cfg.v3 + bias;
    if (e1 < 0 || e1 > 65535 || e2 < 0 || e2 > 65535 || e3 < 0 || e3 > 65535) {
        st.error = -ERANGE;
        st.detail = "dyn_edc encoded level value out of uint16 range";
        return st;
    }

    int rc = ec.writeEcRamByte(1, 0xc3u, cfg.algoIdx);
    if (rc == 0) rc = rmwEcBit(ec, 1, 0xc1u, 0x01u, cfg.enable);
    if (rc == 0) rc = ec.writeEcRamByte(1, 0xc2u, cfg.cond);
    if (rc == 0) rc = ec.writeEcRamByte(1, 0xc4u, cfg.action);
    if (rc == 0) rc = writeEcBe16(ec, 1, 0xc6u, cfg.t1);
    if (rc == 0) rc = writeEcBe16(ec, 1, 0xc8u, cfg.t2);
    if (rc == 0) rc = writeEcBe16(ec, 1, 0xd0u, static_cast<std::uint16_t>(e1));
    if (rc == 0) rc = writeEcBe16(ec, 1, 0xd2u, static_cast<std::uint16_t>(e2));
    if (rc == 0) rc = writeEcBe16(ec, 1, 0xd4u, static_cast<std::uint16_t>(e3));
    st.error = rc;
    return st;
}

S02aStatus closeDynEdc(bool &timerRunning, S02aExecMode mode) {
    S02aStatus st;
    if (mode == S02aExecMode::FaithfulElfReplay) {
        st.addQuirk("LQ-C3-01");
        return st; // Legacy empty closeEvent leaves timer running!
    }
    timerRunning = false;
    return st;
}

// ============================================================================
// 4. Cluster 4 -- Fan Control Subsystem (SIO + ASUS_FAN_CTL + 7x24 .fan CSV)
// ============================================================================

const std::array<FanChannelInfo, 7> &fanChannelTable() {
    static const std::array<FanChannelInfo, 7> kChannels = {{
        {0u, 0x01u, "SYSFANOUT",  "CHA_FAN1P", 0xc0u},
        {1u, 0x02u, "CPUFANOUT",  "CPU_FAN",   0xc2u},
        {2u, 0x03u, "AUXFANOUT0", "CHA_FAN2P", 0xc4u},
        {3u, 0x08u, "AUXFANOUT1", "RAD_FAN1",  0xc6u},
        {4u, 0x09u, "AUXFANOUT2", "RAD_FAN2",  0xc8u},
        {5u, 0x0au, "AUXFANOUT3", "W_PUMP+1",  0xcau},
        {6u, 0x0bu, "AUXFANOUT4", "W_PUMP+2",  0xceu} // 0xcc skipped in Nuvoton Bank 4!
    }};
    return kChannels;
}

S02aStatus initNuvotonSio(R8LowLevelBus &bus, std::uint16_t &hwmIndexPort, S02aExecMode mode) {
    S02aStatus st;
    hwmIndexPort = 0;

    // Probe AMD LPC/FCH bridge 0:14.3 for 1022:14b5 or 1022:14d8.
    std::uint32_t pciId = 0;
    bool amdFch = false;
    if (bus.pciRead(0u, 0x14u, 3u, 0x00u, 4, pciId) == 0) {
        const std::uint16_t vid = static_cast<std::uint16_t>(pciId & 0xffffu);
        const std::uint16_t did = static_cast<std::uint16_t>((pciId >> 16) & 0xffffu);
        amdFch = (vid == 0x1022u && (did == 0x14b5u || did == 0x14d8u));
    }

    if (amdFch) {
        // Real ELF SIO::SIO (0x4c39da..0x4c3a0b): on AMD FCH (1022:14B5 / 1022:14D8),
        // write 0x03 to port 0x0220 + 0x0D = 0x022D followed by LDN 0x0B CR 0x30 = 0x03.
        const int fchRc = bus.ioWrite(0x022du, 1, 0x03u);
        if (fchRc != 0) {
            st.error = fchRc;
            return st;
        }
    }

    SioExtendedFuncGuard guard(bus, mode, false, &st);
    if (guard.acquireError() != 0) {
        st.error = guard.acquireError();
        return st;
    }

    int rc = 0;
    // Select HWM Logical Device 0x0b.
    if (rc == 0) rc = bus.ioWrite(0x2eu, 1, 0x07u);
    if (rc == 0) rc = bus.ioWrite(0x2fu, 1, 0x0bu);
    if (rc == 0 && amdFch) {
        rc = bus.ioWrite(0x2eu, 1, 0x30u);
        if (rc == 0) rc = bus.ioWrite(0x2fu, 1, 0x03u);
    }

    std::uint32_t baseHi = 0;
    std::uint32_t baseLo = 0;
    if (rc == 0) rc = bus.ioWrite(0x2eu, 1, 0x60u);
    if (rc == 0) rc = bus.ioRead(0x2fu, 1, baseHi);
    if (rc == 0) rc = bus.ioWrite(0x2eu, 1, 0x61u);
    if (rc == 0) rc = bus.ioRead(0x2fu, 1, baseLo);
    guard.release();

    if (rc != 0) {
        st.error = rc;
        return st;
    }
    if (st.resumeError != 0) {
        st.error = st.resumeError;
        return st;
    }
    hwmIndexPort = static_cast<std::uint16_t>(
        ((baseHi & 0xffu) << 8) | ((baseLo + 5u) & 0xffu));
    return st;
}

S02aStatus sioReadData(R8LowLevelBus &bus, std::uint16_t hwmIndexPort,
                       std::uint8_t bank, std::uint8_t reg, std::uint8_t &out,
                       S02aExecMode mode) {
    S02aStatus st;
    out = 0;
    if (hwmIndexPort == 0u) {
        st.error = -EINVAL;
        st.detail = "Invalid HWM index port 0";
        return st;
    }

    SioExtendedFuncGuard guard(bus, mode, true /*LQ-C4-01 on replay*/, &st);
    if (guard.acquireError() != 0) {
        st.error = guard.acquireError();
        return st;
    }

    const std::uint16_t dataPort = static_cast<std::uint16_t>(hwmIndexPort + 1u);
    int rc = bus.ioWrite(hwmIndexPort, 1, 0x4eu);
    if (rc == 0) rc = bus.ioWrite(dataPort, 1, bank);
    if (rc == 0) rc = bus.ioWrite(hwmIndexPort, 1, reg);
    std::uint32_t raw = 0;
    if (rc == 0) rc = bus.ioRead(dataPort, 1, raw);
    guard.release();

    if (rc != 0) {
        st.error = rc;
        return st;
    }
    out = static_cast<std::uint8_t>(raw & 0xffu);
    if (st.error == 0 && st.resumeError != 0) st.error = st.resumeError;
    return st;
}

S02aStatus sioWriteData(R8LowLevelBus &bus, std::uint16_t hwmIndexPort,
                        std::uint8_t bank, std::uint8_t reg, std::uint8_t value,
                        S02aExecMode mode) {
    S02aStatus st;
    if (hwmIndexPort == 0u) {
        st.error = -EINVAL;
        st.detail = "Invalid HWM index port 0";
        return st;
    }

    SioExtendedFuncGuard guard(bus, mode, false, &st);
    if (guard.acquireError() != 0) {
        st.error = guard.acquireError();
        return st;
    }

    const std::uint16_t dataPort = static_cast<std::uint16_t>(hwmIndexPort + 1u);
    int rc = bus.ioWrite(hwmIndexPort, 1, 0x4eu);
    if (rc == 0) rc = bus.ioWrite(dataPort, 1, bank);
    if (rc == 0) rc = bus.ioWrite(hwmIndexPort, 1, reg);
    if (rc == 0) rc = bus.ioWrite(dataPort, 1, value);
    guard.release();

    st.error = (rc != 0) ? rc : st.resumeError;
    return st;
}

S02aStatus probeNuvotonSioVendor(R8LowLevelBus &bus, std::uint16_t &hwmIndexPort,
                                 bool &supported, S02aExecMode mode) {
    supported = false;
    if (hwmIndexPort == 0u) {
        S02aStatus initSt = initNuvotonSio(bus, hwmIndexPort, mode);
        if (initSt.error != 0) return initSt;
    }
    std::uint8_t vendorLow = 0;
    S02aStatus st = sioReadData(bus, hwmIndexPort, 0u, 0x4fu, vendorLow, mode);
    if (st.error == 0) {
        supported = (vendorLow == 0xa3u);
    }
    return st;
}

S02aStatus setFanMode(R8LowLevelBus &bus, std::uint16_t hwmIndexPort,
                      std::uint8_t channelIdx, std::uint8_t fanMode, S02aExecMode mode) {
    S02aStatus st;
    if (channelIdx >= 7u) {
        st.error = -EINVAL;
        return st;
    }
    const std::uint8_t bank = fanChannelTable()[channelIdx].bank;
    std::uint8_t old02 = 0;
    st = sioReadData(bus, hwmIndexPort, bank, 0x02u, old02, mode);
    if (st.error != 0) return st;

    const std::uint8_t next = static_cast<std::uint8_t>(
        ((fanMode & 0x0fu) << 4) | (old02 & 0x0fu));
    // Fixes LQ-C4-02: writes to (bank, 0x02) instead of corrupting (bank, 0x1f)!
    const std::uint8_t targetReg = (mode == S02aExecMode::FaithfulElfReplay) ? 0x1fu : 0x02u;
    S02aStatus wr = sioWriteData(bus, hwmIndexPort, bank, targetReg, next, mode);
    for (const auto &q : st.quirksTriggered) wr.addQuirk(q.c_str());
    if (mode == S02aExecMode::FaithfulElfReplay) wr.addQuirk("LQ-C4-02");
    return wr;
}

S02aStatus setTemperatureComparator(R8LowLevelBus &bus, std::uint16_t hwmIndexPort,
                                    std::uint8_t channelIdx, bool enable, S02aExecMode mode) {
    S02aStatus st;
    if (channelIdx >= 7u) {
        st.error = -EINVAL;
        return st;
    }
    const std::uint8_t bank = fanChannelTable()[channelIdx].bank;
    std::uint8_t old1f = 0;
    st = sioReadData(bus, hwmIndexPort, bank, 0x1fu, old1f, mode);
    if (st.error != 0) return st;

    std::uint8_t next = 0;
    if (mode == S02aExecMode::SafeHardwareWrite) {
        // Fixes LQ-C4-03: masks with 0xfe so comparator can be cleanly disabled!
        next = static_cast<std::uint8_t>((old1f & 0xfeu) | (enable ? 0x01u : 0x00u));
    } else {
        // Legacy bug: old | en without & 0xfe (sticky-1!).
        next = static_cast<std::uint8_t>(old1f | (enable ? 0x01u : 0x00u));
    }
    S02aStatus wr = sioWriteData(bus, hwmIndexPort, bank, 0x1fu, next, mode);
    for (const auto &q : st.quirksTriggered) wr.addQuirk(q.c_str());
    if (mode == S02aExecMode::FaithfulElfReplay) wr.addQuirk("LQ-C4-03");
    return wr;
}

S02aStatus setSmartFan4Enable(R8LowLevelBus &bus, std::uint16_t hwmIndexPort,
                              std::uint8_t channelIdx, bool enable, S02aExecMode mode) {
    S02aStatus st;
    if (channelIdx >= 7u) {
        st.error = -EINVAL;
        return st;
    }
    const std::uint8_t bank = fanChannelTable()[channelIdx].bank;
    std::uint8_t old02 = 0;
    st = sioReadData(bus, hwmIndexPort, bank, 0x02u, old02, mode);
    if (st.error != 0) return st;

    const std::uint8_t next = enable
        ? static_cast<std::uint8_t>((4u << 4) | (old02 & 0x0fu))
        : static_cast<std::uint8_t>(old02 & 0x0fu);
    S02aStatus wr = sioWriteData(bus, hwmIndexPort, bank, 0x02u, next, mode);
    for (const auto &q : st.quirksTriggered) wr.addQuirk(q.c_str());
    return wr;
}

S02aStatus readFanChannel(R8LowLevelBus &bus, std::uint16_t hwmIndexPort,
                          std::uint8_t channelIdx, FanChannelSettings &out, S02aExecMode mode) {
    S02aStatus st;
    out = FanChannelSettings();
    if (channelIdx >= 7u) {
        st.error = -EINVAL;
        return st;
    }
    const std::uint8_t bank = fanChannelTable()[channelIdx].bank;
    auto rd = [&](std::uint8_t reg, std::uint8_t &val) -> bool {
        S02aStatus r = sioReadData(bus, hwmIndexPort, bank, reg, val, mode);
        if (r.error != 0) { st = r; return false; }
        for (const auto &q : r.quirksTriggered) st.addQuirk(q.c_str());
        return true;
    };

    // Real ELF ASUS_FAN_CTL (0x4db6e0 + 0x4cf040..0x4cf906) exact HWM register map.
    std::uint8_t r00 = 0, r02 = 0, r03 = 0, r04 = 0, r09 = 0;
    std::uint8_t r1d = 0, r1e = 0, r1f = 0;
    std::uint8_t r35 = 0, r36 = 0, r37 = 0, r38 = 0, r66 = 0;
    if (!rd(0x00u, r00) || !rd(0x02u, r02) || !rd(0x03u, r03) || !rd(0x04u, r04) ||
        !rd(0x09u, r09) || !rd(0x1du, r1d) || !rd(0x1eu, r1e) || !rd(0x1fu, r1f) ||
        !rd(0x35u, r35) || !rd(0x36u, r36) || !rd(0x37u, r37) || !rd(0x38u, r38) ||
        !rd(0x66u, r66)) {
        out = FanChannelSettings();
        return st;
    }
    for (std::size_t i = 0; i < 4; ++i) {
        if (!rd(static_cast<std::uint8_t>(0x27u + i), out.pwm[i]) ||
            !rd(static_cast<std::uint8_t>(0x21u + i), out.temp[i])) {
            out = FanChannelSettings();
            return st;
        }
    }

    out.mode = static_cast<std::uint8_t>((r02 >> 4) & 0x0fu);
    out.manualDuty = r09;
    out.tempSrc[0] = static_cast<std::uint8_t>(r00 & 0x1fu);
    out.tempSrc[1] = static_cast<std::uint8_t>(r1d & 0x1fu);
    out.tempSrc[2] = static_cast<std::uint8_t>(r1e & 0x1fu);
    out.tempCompEnable = (r1f & 0x01u) != 0u;
    out.tempTol = static_cast<std::uint8_t>(r02 & 0x07u);
    out.critTol = static_cast<std::uint8_t>(r38 & 0x07u);
    out.critTemp = r35;
    out.stepUpTime = r03;
    out.stepUpVal = static_cast<std::uint8_t>((r66 >> 4) & 0x0fu);
    out.stepDownTime = r04;
    out.stepDownVal = static_cast<std::uint8_t>(r66 & 0x0fu);
    out.critDutyEnable = (r36 & 0x01u) != 0u;
    out.critDuty = r37;
    out.smartFan4Enable = (out.mode == 4u);
    return st;
}

S02aStatus applyFanChannel(R8LowLevelBus &bus, std::uint16_t hwmIndexPort,
                           std::uint8_t channelIdx, const FanChannelSettings &cfg,
                           S02aExecMode mode) {
    S02aStatus st;
    if (channelIdx >= 7u) {
        st.error = -EINVAL;
        return st;
    }
    const std::uint8_t bank = fanChannelTable()[channelIdx].bank;
    auto merge = [&](const S02aStatus &s) -> bool {
        for (const auto &q : s.quirksTriggered) st.addQuirk(q.c_str());
        if (s.error != 0) { st.error = s.error; st.detail = s.detail; return false; }
        return true;
    };
    auto wr = [&](std::uint8_t reg, std::uint8_t val) -> bool {
        return merge(sioWriteData(bus, hwmIndexPort, bank, reg, val, mode));
    };
    auto rmw = [&](std::uint8_t reg, std::uint8_t keepMask, std::uint8_t setBits) -> bool {
        std::uint8_t cur = 0;
        if (!merge(sioReadData(bus, hwmIndexPort, bank, reg, cur, mode))) return false;
        return wr(reg, static_cast<std::uint8_t>((cur & keepMask) | setBits));
    };

    // Order & registers match ASUS_FAN_CTL::apply_values_current_fan & .fan CSV loader (0..23):
    if (!merge(setFanMode(bus, hwmIndexPort, channelIdx, cfg.mode, mode))) return st;
    if (cfg.mode == 0u) {
        if (!wr(0x09u, cfg.manualDuty)) return st;
    }
    if (!rmw(0x00u, 0xe0u, static_cast<std::uint8_t>(cfg.tempSrc[0] & 0x1fu))) return st;
    if (!rmw(0x1du, 0xe0u, static_cast<std::uint8_t>(cfg.tempSrc[1] & 0x1fu))) return st;
    if (!rmw(0x1eu, 0xe0u, static_cast<std::uint8_t>(cfg.tempSrc[2] & 0x1fu))) return st;
    if (!merge(setTemperatureComparator(bus, hwmIndexPort, channelIdx, cfg.tempCompEnable, mode))) return st;

    for (std::size_t i = 0; i < 4; ++i) {
        if (!wr(static_cast<std::uint8_t>(0x27u + i), cfg.pwm[i])) return st;
    }
    for (std::size_t i = 0; i < 4; ++i) {
        const std::uint8_t clampedT = (cfg.temp[i] > 125u) ? 125u : cfg.temp[i];
        if (!wr(static_cast<std::uint8_t>(0x21u + i), clampedT)) return st;
    }

    // tempTol shares (B, 0x02)[2:0] with mode [7:4]; critTol is (B, 0x38)[2:0].
    if (!rmw(0x02u, 0xf8u, static_cast<std::uint8_t>(cfg.tempTol & 0x07u))) return st;
    if (!rmw(0x38u, 0xf8u, static_cast<std::uint8_t>(cfg.critTol & 0x07u))) return st;

    const std::uint8_t clampedCritT = (cfg.critTemp > 125u) ? 125u : cfg.critTemp;
    if (!wr(0x35u, clampedCritT)) return st;
    if (!wr(0x03u, cfg.stepUpTime)) return st;
    if (!rmw(0x66u, 0x0fu, static_cast<std::uint8_t>((cfg.stepUpVal & 0x0fu) << 4))) return st;
    if (!wr(0x04u, cfg.stepDownTime)) return st;
    if (!rmw(0x66u, 0xf0u, static_cast<std::uint8_t>(cfg.stepDownVal & 0x0fu))) return st;
    // Write critDuty (0x37) BEFORE enabling critDutyEnable (0x36 b0) matching ELF 0x913df4 -> 0x913e8c.
    if (!wr(0x37u, cfg.critDuty)) return st;
    if (!rmw(0x36u, 0xfeu, cfg.critDutyEnable ? 0x01u : 0x00u)) return st;
    if (cfg.smartFan4Enable || cfg.mode == 0u ||
        mode == S02aExecMode::FaithfulElfReplay) {
        if (!merge(setSmartFan4Enable(bus, hwmIndexPort, channelIdx, cfg.smartFan4Enable, mode))) return st;
    }
    return st;
}

S02aStatus readFanTelemetry(R8LowLevelBus &bus, std::uint16_t hwmIndexPort,
                            std::uint8_t channelIdx, FanLiveTelemetry &out, S02aExecMode mode) {
    S02aStatus st;
    out = FanLiveTelemetry();
    if (channelIdx >= 7u) {
        st.error = -EINVAL;
        return st;
    }
    static const std::uint8_t kLiveDutyReg[7] = {
        0x01u, 0x03u, 0x11u, 0x13u, 0x15u, 0x17u, 0x29u
    };
    static const std::uint8_t kLiveTempRegCh0To5[6] = {
        0x73u, 0x75u, 0x77u, 0x79u, 0x7bu, 0x7du
    };

    const FanChannelInfo &info = fanChannelTable()[channelIdx];
    std::uint8_t rawDuty = 0;
    std::uint8_t rpmHi = 0;
    std::uint8_t rpmLo = 0;
    std::uint8_t rawTemp = 0;

    // Real ELF ASUS_FAN_CTL::rd_fan_freq (0x4cf080): Bank 0 {0x01,0x03,0x11,0x13,0x15,0x17,0x29}.
    S02aStatus s1 = sioReadData(bus, hwmIndexPort, 0u, kLiveDutyReg[channelIdx], rawDuty, mode);
    if (s1.error != 0) return s1;
    S02aStatus s2 = sioReadData(bus, hwmIndexPort, 4u, info.rpmHiReg, rpmHi, mode);
    if (s2.error != 0) return s2;
    S02aStatus s3 = sioReadData(bus, hwmIndexPort, 4u, static_cast<std::uint8_t>(info.rpmHiReg + 1u), rpmLo, mode);
    if (s3.error != 0) return s3;

    // Real ELF ASUS_FAN_CTL::get_temperature_source_reading (0x4cf260):
    // Ch0..5 read Bank 0 {0x73,0x75,0x77,0x79,0x7B,0x7D}; Ch6 reads Bank 4 0xA0 + dummy read 0x9E.
    if (channelIdx < 6u) {
        S02aStatus s4 = sioReadData(bus, hwmIndexPort, 0u, kLiveTempRegCh0To5[channelIdx], rawTemp, mode);
        if (s4.error != 0) return s4;
    } else {
        S02aStatus s4 = sioReadData(bus, hwmIndexPort, 4u, 0xa0u, rawTemp, mode);
        if (s4.error != 0) return s4;
        std::uint8_t dummyTemp = 0;
        S02aStatus s5 = sioReadData(bus, hwmIndexPort, 4u, 0x9eu, dummyTemp, mode);
        if (s5.error != 0) return s5;
    }

    for (const auto &q : s1.quirksTriggered) st.addQuirk(q.c_str());
    out.dutyPercent = (static_cast<double>(rawDuty) / 255.0) * 100.0;
    out.rpm = static_cast<std::uint16_t>((static_cast<std::uint16_t>(rpmHi) << 8) | rpmLo);
    out.sourceTempC = static_cast<int>(rawTemp);
    return st;
}

int fanSliderPercent(int raw, int maxVal) {
    if (maxVal <= 0) return 0;
    return static_cast<int>((static_cast<double>(raw) / static_cast<double>(maxVal)) * 100.0);
}

std::uint8_t fanStepTimeInvert(std::uint8_t rawOrSlider) {
    return static_cast<std::uint8_t>(0xffu - rawOrSlider);
}

int fanStepSpeedPercent(std::uint8_t rawDelayReg) {
    return fanSliderPercent(static_cast<int>(fanStepTimeInvert(rawDelayReg)), 255);
}

std::vector<FanCurvePoint> buildFanCurvePoints(const FanChannelSettings &cfg) {
    std::vector<FanCurvePoint> pts;
    pts.reserve(5);
    const std::uint8_t critT = (cfg.critTemp > 125u) ? 125u : cfg.critTemp;
    const int critPct = cfg.critDutyEnable ? fanSliderPercent(cfg.critDuty, 255) : 100;

    for (std::size_t i = 0; i < 4; ++i) {
        FanCurvePoint pt;
        pt.tempC = (cfg.temp[i] > 125u) ? 125u : cfg.temp[i];
        pt.dutyPercent = fanSliderPercent(cfg.pwm[i], 255);
        pts.push_back(pt);
    }
    std::stable_sort(pts.begin(), pts.end(),
                     [](const FanCurvePoint &a, const FanCurvePoint &b) {
                         return a.tempC < b.tempC;
                     });
    for (auto &pt : pts) {
        if (pt.tempC >= critT && critT > 0u) {
            pt.dutyPercent = critPct;
        }
    }
    if (critT > 0u) {
        FanCurvePoint critPt;
        critPt.tempC = critT;
        critPt.dutyPercent = critPct;
        pts.push_back(critPt);
    }
    return pts;
}

S02aStatus parseFanProfileCsv(const std::string &csv, FanChannelSettings (&out)[7]) {
    S02aStatus st;
    for (std::size_t i = 0; i < 7; ++i) out[i] = FanChannelSettings();
    if (csv.size() > kMaxS02aCsvBytes || csv.find('\0') != std::string::npos) {
        st.error = -EINVAL;
        st.showsDialog = true;
        st.dialogTitle = "Error";
        st.dialogText = "Profile Error";
        st.detail = "Oversized or binary .fan CSV";
        return st;
    }

    std::istringstream iss(csv);
    iss.imbue(std::locale::classic());
    std::string line;
    std::size_t rowIdx = 0;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (isAllWhitespace(line)) continue;
        if (rowIdx >= 7u) {
            st.error = -EINVAL;
            st.showsDialog = true;
            st.dialogTitle = "Error";
            st.dialogText = "Profile Error";
            st.detail = "Expected exactly 7 rows in .fan profile";
            return st;
        }
        std::vector<std::int32_t> cols;
        std::size_t pos = 0;
        while (pos < line.size()) {
            const std::size_t comma = line.find(',', pos);
            const std::string tok = (comma == std::string::npos)
                ? line.substr(pos)
                : line.substr(pos, comma - pos);
            const std::string trimmed = trimAscii(tok);
            if (!trimmed.empty()) {
                std::int32_t v = 0;
                if (!parseStrictInt(trimmed, v, true) || v < 0 || v > 255) {
                    st.error = -EINVAL;
                    st.showsDialog = true;
                    st.dialogTitle = "Error";
                    st.dialogText = "Profile Error";
                    st.detail = "Invalid integer in .fan CSV";
                    return st;
                }
                cols.push_back(v);
            } else if (comma != std::string::npos && comma + 1 < line.size()) {
                st.error = -EINVAL;
                st.showsDialog = true;
                st.dialogTitle = "Error";
                st.dialogText = "Profile Error";
                return st;
            }
            if (comma == std::string::npos) break;
            pos = comma + 1;
        }
        if (cols.size() != 24u) {
            st.error = -EINVAL;
            st.showsDialog = true;
            st.dialogTitle = "Error";
            st.dialogText = "Profile Error";
            st.detail = "Expected 24 columns per row in .fan profile";
            return st;
        }
        FanChannelSettings &c = out[rowIdx];
        c.mode           = static_cast<std::uint8_t>(cols[0]);
        c.manualDuty     = static_cast<std::uint8_t>(cols[1]);
        c.tempSrc[0]     = static_cast<std::uint8_t>(cols[2]);
        c.tempSrc[1]     = static_cast<std::uint8_t>(cols[3]);
        c.tempSrc[2]     = static_cast<std::uint8_t>(cols[4]);
        c.tempCompEnable = (cols[5] != 0);
        c.pwm[0]         = static_cast<std::uint8_t>(cols[6]);
        c.pwm[1]         = static_cast<std::uint8_t>(cols[7]);
        c.pwm[2]         = static_cast<std::uint8_t>(cols[8]);
        c.pwm[3]         = static_cast<std::uint8_t>(cols[9]);
        c.temp[0]        = static_cast<std::uint8_t>(std::min(cols[10], 125));
        c.temp[1]        = static_cast<std::uint8_t>(std::min(cols[11], 125));
        c.temp[2]        = static_cast<std::uint8_t>(std::min(cols[12], 125));
        c.temp[3]        = static_cast<std::uint8_t>(std::min(cols[13], 125));
        c.tempTol        = static_cast<std::uint8_t>(cols[14]);
        c.critTol        = static_cast<std::uint8_t>(cols[15]);
        c.critTemp       = static_cast<std::uint8_t>(std::min(cols[16], 125));
        c.stepUpTime     = static_cast<std::uint8_t>(cols[17]);
        c.stepUpVal      = static_cast<std::uint8_t>(cols[18]);
        c.stepDownTime   = static_cast<std::uint8_t>(cols[19]);
        c.stepDownVal    = static_cast<std::uint8_t>(cols[20]);
        c.critDuty       = static_cast<std::uint8_t>(cols[21]);
        c.critDutyEnable = (cols[22] != 0);
        c.smartFan4Enable = (cols[23] != 0);
        ++rowIdx;
    }

    if (rowIdx != 7u) {
        for (std::size_t i = 0; i < 7; ++i) out[i] = FanChannelSettings();
        st.error = -EINVAL;
        st.showsDialog = true;
        st.dialogTitle = "Error";
        st.dialogText = "Profile Error";
        st.detail = "Expected 7 rows in .fan profile";
    }
    return st;
}

std::string serializeFanProfileCsv(const FanChannelSettings (&in)[7]) {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    for (std::size_t r = 0; r < 7; ++r) {
        const FanChannelSettings &c = in[r];
        const int cols[24] = {
            c.mode, c.manualDuty, c.tempSrc[0], c.tempSrc[1], c.tempSrc[2],
            c.tempCompEnable ? 1 : 0,
            c.pwm[0], c.pwm[1], c.pwm[2], c.pwm[3],
            std::min<int>(c.temp[0], 125), std::min<int>(c.temp[1], 125),
            std::min<int>(c.temp[2], 125), std::min<int>(c.temp[3], 125),
            c.tempTol, c.critTol, std::min<int>(c.critTemp, 125),
            c.stepUpTime, c.stepUpVal, c.stepDownTime, c.stepDownVal,
            c.critDuty, c.critDutyEnable ? 1 : 0, c.smartFan4Enable ? 1 : 0
        };
        for (std::size_t i = 0; i < 24; ++i) {
            oss << cols[i] << ',';
        }
        oss << '\n';
    }
    return oss.str();
}

S02aStatus applyFanProfileCsv(R8LowLevelBus &bus, std::uint16_t hwmIndexPort,
                              const std::string &csv, FanChannelSettings (&applied)[7],
                              S02aExecMode mode) {
    S02aStatus st = parseFanProfileCsv(csv, applied);
    if (st.error != 0) return st;
    for (std::uint8_t ch = 0; ch < 7u; ++ch) {
        S02aStatus r = applyFanChannel(bus, hwmIndexPort, ch, applied[ch], mode);
        for (const auto &q : r.quirksTriggered) st.addQuirk(q.c_str());
        if (r.error != 0) {
            st.error = r.error;
            st.detail = r.detail;
            return st;
        }
    }
    st.showsDialog = true;
    st.dialogTitle = "Load";
    st.dialogText = "Applied!";
    return st;
}

S02aStatus FanControlSession::pollStep(R8LowLevelBus &bus, std::uint16_t hwmIndexPort,
                                       S02aExecMode mode) {
    S02aStatus st;
    if (closed_.load()) {
        st.error = -ECANCELED;
        return st;
    }
    if (paused_.load()) {
        return st;
    }
    FanLiveTelemetry sample;
    st = readFanTelemetry(bus, hwmIndexPort, activeChannel_, sample, mode);
    if (st.error == 0) {
        telemetry_ = sample;
    }
    return st;
}

// ============================================================================
// 5. Cluster 5 -- Intel Extended Motherboard Panels
// ============================================================================

namespace Vrm2940 {

S02aStatus readVcoreMv(R8SmbusI2cTransport &ecsmb, std::uint8_t addr, int &outMv) {
    S02aStatus st;
    outMv = 0;
    int rc = ecsmb.writeByte(addr, 0x00u, 0x00u); // page 0
    std::uint16_t wE4 = 0, w21 = 0;
    if (rc == 0) rc = ecsmb.readWord(addr, 0xe4u, wE4);
    if (rc == 0) rc = ecsmb.readWord(addr, 0x21u, w21);
    if (rc != 0) {
        st.error = rc;
        return st;
    }
    const bool step5 = ((wE4 >> 5) & 1u) != 0u;
    const int vid = static_cast<int>(w21 & 0xffu);
    outMv = step5 ? (245 + 5 * vid) : (190 + 10 * vid);
    return st;
}

S02aStatus writeVcoreMv(R8SmbusI2cTransport &ecsmb, std::uint8_t addr, int mv, S02aExecMode mode) {
    S02aStatus st;
    int rc = ecsmb.writeByte(addr, 0x00u, 0x00u);
    std::uint16_t wE4 = 0, w21 = 0;
    if (rc == 0) rc = ecsmb.readWord(addr, 0xe4u, wE4);
    if (rc != 0) { st.error = rc; return st; }

    const bool step5 = ((wE4 >> 5) & 1u) != 0u;
    const int vid = step5 ? (mv / 5 - 49) : (mv / 10 - 19);
    if (mode == S02aExecMode::SafeHardwareWrite && (vid < 0 || vid > 255)) {
        st.error = -ERANGE;
        st.detail = "vrm2940 target voltage out of VID range";
        return st;
    }

    rc = ecsmb.readWord(addr, 0x21u, w21);
    if (rc == 0) {
        const std::uint16_t next21 = static_cast<std::uint16_t>((w21 & 0xff00u) | (vid & 0xff));
        rc = ecsmb.writeWord(addr, 0x21u, next21);
    }
    // Real ELF vrm2940::wr_vcore (0x448990): manual-enable bit 0 is on reg 0xE4 (NOT 0xE2!).
    if (rc == 0) rc = ecsmb.readWord(addr, 0xe4u, wE4);
    if (rc == 0) rc = ecsmb.writeWord(addr, 0xe4u, static_cast<std::uint16_t>(wE4 | 0x0001u));
    st.error = rc;
    return st;
}

S02aStatus readLoadline(R8SmbusI2cTransport &ecsmb, std::uint8_t addr, int &outLevel) {
    S02aStatus st;
    outLevel = 1;
    int rc = ecsmb.writeByte(addr, 0x00u, 0x00u);
    std::uint16_t w1b = 0;
    if (rc == 0) rc = ecsmb.readWord(addr, 0x1bu, w1b);
    if (rc != 0) { st.error = rc; return st; }
    // Real ELF vrm2940::rd_ll (0x448840): compares full low byte al (w1b & 0xFF, NOT & 0x0F).
    const unsigned n = w1b & 0xffu;
    if (n <= 1u) outLevel = 8;
    else if (n <= 3u) outLevel = 7;
    else if (n <= 5u) outLevel = 6;
    else if (n <= 7u) outLevel = 5;
    else if (n <= 9u) outLevel = 4;
    else if (n <= 11u) outLevel = 3;
    else if (n < 14u) outLevel = 2;
    else outLevel = 1;
    return st;
}

S02aStatus setLoadline(R8SmbusI2cTransport &ecsmb, std::uint8_t addr, int level) {
    S02aStatus st;
    int rc = ecsmb.writeByte(addr, 0x00u, 0x00u);
    std::uint16_t w1b = 0;
    if (rc == 0) rc = ecsmb.readWord(addr, 0x1bu, w1b);
    if (rc != 0) { st.error = rc; return st; }
    const std::uint16_t nib = (level >= 2 && level <= 8)
        ? static_cast<std::uint16_t>(16 - 2 * level) : 0x0eu;
    rc = ecsmb.writeWord(addr, 0x1bu, static_cast<std::uint16_t>((w1b & 0xfff0u) | nib));
    st.error = rc;
    return st;
}

S02aStatus readOcp1(R8SmbusI2cTransport &ecsmb, std::uint8_t addr, int &outVal) {
    S02aStatus st;
    outVal = 0;
    int rc = ecsmb.writeByte(addr, 0x00u, 0x00u);
    std::uint16_t wEe = 0;
    if (rc == 0) rc = ecsmb.readWord(addr, 0xeeu, wEe);
    if (rc != 0) { st.error = rc; return st; }
    outVal = static_cast<int>(wEe & 0x7fu);
    return st;
}

S02aStatus writeOcp1(R8SmbusI2cTransport &ecsmb, std::uint8_t addr, int val) {
    S02aStatus st;
    int rc = ecsmb.writeByte(addr, 0x00u, 0x00u);
    std::uint16_t wEe = 0;
    if (rc == 0) rc = ecsmb.readWord(addr, 0xeeu, wEe);
    if (rc != 0) { st.error = rc; return st; }
    const std::uint16_t next = static_cast<std::uint16_t>((wEe & 0xff80u) | (val & 0x7f));
    st.error = ecsmb.writeWord(addr, 0xeeu, next);
    return st;
}

} // namespace Vrm2940

// --- Class 21: adl_mb ---

AdlBoardKind classifyAdlBoard(const std::string &mobo) {
    if (strContains(mobo, "MAXIMUS")) return AdlBoardKind::Maximus;
    if (strContains(mobo, "STRIX") || strContains(mobo, "Strix")) return AdlBoardKind::Strix;
    if (strContains(mobo, "PRIME") || strContains(mobo, "Prime")) return AdlBoardKind::Prime;
    if (strContains(mobo, "PRO") || strContains(mobo, "Pro")) return AdlBoardKind::Pro;
    return AdlBoardKind::Unknown;
}

bool adlMbTxVddqVisible(AdlBoardKind kind) {
    return kind == AdlBoardKind::Maximus;
}

S02aStatus readAdlMb(AdlBoardKind kind, R8EcTransport &ec, R8SmbusI2cTransport &ecsmb,
                     R8VrmController &vrm, AdlMbSnapshot &out) {
    S02aStatus st;
    out = AdlMbSnapshot();

    const R8VrmTransferResult vc = vrm.readWord(VrmReg::kTargetVcore);
    if (vc.error != 0) { st.error = vc.error; return st; }
    out.vcoreMv = static_cast<int>(vc.rawValue);

    st = Vrm2940::readVcoreMv(ecsmb, Vrm2940::kDefaultAddr, out.vccinMv);
    if (st.error != 0) { out = AdlMbSnapshot(); return st; }

    const bool isHighEnd = (kind == AdlBoardKind::Maximus || kind == AdlBoardKind::Strix);
    if (isHighEnd) {
        std::uint16_t rawMc = 0;
        int rc = ec.writeEcRamByte(2, 0x50u, 0x14u);
        if (rc == 0) rc = readEcBe16(ec, 2, 0x53u, rawMc);
        if (rc != 0) { out = AdlMbSnapshot(); st.error = rc; return st; }
        out.mcVddqMv = static_cast<double>(rawMc) * 6.25;
    } else {
        int mv = 0;
        st = Vrm1103::readVoltageMv(ecsmb, Vrm1103::kAddrDramAb, mv);
        if (st.error != 0) { out = AdlMbSnapshot(); return st; }
        out.mcVddqMv = static_cast<double>(mv);
    }

    int rc = readDacRail(ecsmb, makeDacSpec(0x20u, 2u, 1050, 0, 2320, false), out.vccsfrMv);
    if (rc == 0) rc = readDacRail(ecsmb, makeDacSpec(0x20u, 3u, 1050, 0, 2320, false), out.vccstgMv);
    if (rc == 0) rc = readDacRail(ecsmb, makeDacSpec(0x22u, 1u, 820, 0, 2090, false), out.pch082Mv);
    if (rc == 0) rc = readDacRail(ecsmb, makeDacSpec(0x22u, 2u, 1050, 0, 2320, false), out.pch105Mv);
    if (rc == 0) {
        const DacRailSpec v1p8 = isHighEnd
            ? makeDacSpec(0x20u, 1u, 1800, 530, 3070, false)
            : makeDacSpec(0x2au, 2u, 1800, 530, 3070, true); // inverted sign on PRIME/PRO!
        rc = readDacRail(ecsmb, v1p8, out.v1p8Mv);
    }
    if (rc == 0 && kind == AdlBoardKind::Maximus) {
        std::uint16_t rawTx = 0;
        rc = readEcBe16(ec, 3, 0x70u, rawTx);
        out.txVddqMv = static_cast<double>(rawTx) * 6.25;
    }
    if (rc == 0) rc = readDacRail(ecsmb, makeDacSpec(0x20u, 1u, 1100, 0, 2370, false), out.vdd2Mv);
    if (rc != 0) { out = AdlMbSnapshot(); st.error = rc; return st; }

    const R8VrmTransferResult ll = vrm.readWord(VrmReg::kLoadline);
    const R8VrmTransferResult ocp = vrm.readWord(VrmReg::kOcpLimit);
    if (ll.error != 0) { out = AdlMbSnapshot(); st.error = ll.error; return st; }
    if (ocp.error != 0) { out = AdlMbSnapshot(); st.error = ocp.error; return st; }
    out.vcoreLl = static_cast<int>(ll.rawValue);
    out.vcoreOcp = static_cast<int>(ocp.rawValue);

    st = Vrm2940::readLoadline(ecsmb, Vrm2940::kDefaultAddr, out.vccinLl);
    if (st.error == 0) st = Vrm2940::readOcp1(ecsmb, Vrm2940::kDefaultAddr, out.vccinOcp);
    if (st.error != 0) out = AdlMbSnapshot();
    return st;
}

S02aStatus applyAdlMbVoltages(AdlBoardKind kind, R8EcTransport &ec, R8SmbusI2cTransport &ecsmb,
                              R8VrmController &vrm, const AdlMbVoltageEdits &edits,
                              S02aExecMode mode) {
    S02aStatus st;
    const bool isHighEnd = (kind == AdlBoardKind::Maximus || kind == AdlBoardKind::Strix);
    static const double kMaxEc625Mv = 65535.0 * 6.25;

    // Pre-validate floating-point rails before ANY hardware bus writes (zero UB on NaN/Inf/overflow).
    if (edits.hasMcVddq) {
        if (isHighEnd) {
            if (!std::isfinite(edits.mcVddqMv) || edits.mcVddqMv < 0.0 || edits.mcVddqMv > kMaxEc625Mv) {
                st.error = -ERANGE;
                return st;
            }
        } else {
            if (!std::isfinite(edits.mcVddqMv) || edits.mcVddqMv < -1000000.0 || edits.mcVddqMv > 1000000.0) {
                st.error = -ERANGE;
                return st;
            }
            if (mode == S02aExecMode::SafeHardwareWrite &&
                (edits.mcVddqMv < 245.0 || edits.mcVddqMv > 2220.0)) {
                st.error = -ERANGE;
                return st;
            }
        }
    }
    if (edits.hasTxVddq && kind == AdlBoardKind::Maximus) {
        if (!std::isfinite(edits.txVddqMv) || edits.txVddqMv < 0.0 || edits.txVddqMv > kMaxEc625Mv) {
            st.error = -ERANGE;
            return st;
        }
    }

    int rc = 0;

    if (edits.hasVcore) {
        const R8VrmTransferResult tr = vrm.writeWord(VrmReg::kTargetVcore,
                                                     static_cast<std::uint16_t>(clampInt(edits.vcoreMv, 0, 65535)));
        rc = tr.error;
    }
    if (rc == 0 && edits.hasVccin) {
        st = Vrm2940::writeVcoreMv(ecsmb, Vrm2940::kDefaultAddr, edits.vccinMv, mode);
        rc = st.error;
    }
    if (rc == 0 && edits.hasMcVddq) {
        if (isHighEnd) {
            rc = ec.writeEcRamByte(2, 0x50u, 0x14u);
            if (rc == 0) rc = writeEcBe16(ec, 2, 0x53u, static_cast<std::uint16_t>(edits.mcVddqMv / 6.25));
        } else {
            st = Vrm1103::setVoltageMv(ecsmb, Vrm1103::kAddrDramAb, static_cast<int>(edits.mcVddqMv), mode);
            rc = st.error;
        }
    }
    if (rc == 0 && edits.hasVccsfr) rc = writeDacRail(ecsmb, makeDacSpec(0x20u, 2u, 1050, 0, 2320, false), edits.vccsfrMv, mode, st);
    if (rc == 0 && edits.hasVccstg) rc = writeDacRail(ecsmb, makeDacSpec(0x20u, 3u, 1050, 0, 2320, false), edits.vccstgMv, mode, st);
    if (rc == 0 && edits.hasPch082) rc = writeDacRail(ecsmb, makeDacSpec(0x22u, 1u, 820, 0, 2090, false), edits.pch082Mv, mode, st);
    if (rc == 0 && edits.hasPch105) rc = writeDacRail(ecsmb, makeDacSpec(0x22u, 2u, 1050, 0, 2320, false), edits.pch105Mv, mode, st);
    if (rc == 0 && edits.hasV1p8) {
        const DacRailSpec v1p8 = isHighEnd
            ? makeDacSpec(0x20u, 1u, 1800, 530, 3070, false)
            : makeDacSpec(0x2au, 2u, 1800, 530, 3070, true);
        rc = writeDacRail(ecsmb, v1p8, edits.v1p8Mv, mode, st);
    }
    if (rc == 0 && edits.hasTxVddq && kind == AdlBoardKind::Maximus) {
        rc = writeEcBe16(ec, 3, 0x70u, static_cast<std::uint16_t>(edits.txVddqMv / 6.25));
    }
    if (rc == 0 && edits.hasVdd2) rc = writeDacRail(ecsmb, makeDacSpec(0x20u, 1u, 1100, 0, 2370, false), edits.vdd2Mv, mode, st);
    st.error = rc;
    return st;
}

S02aStatus applyAdlMbTuning(R8SmbusI2cTransport &ecsmb, R8VrmController &vrm,
                            const AdlMbTuningEdits &edits) {
    S02aStatus st;
    if (edits.hasVcoreLl) {
        const R8VrmTransferResult tr = vrm.writeWord(VrmReg::kLoadline, static_cast<std::uint16_t>(edits.vcoreLl));
        if (tr.error != 0) { st.error = tr.error; return st; }
    }
    if (edits.hasVccinLl) {
        st = Vrm2940::setLoadline(ecsmb, Vrm2940::kDefaultAddr, edits.vccinLl);
        if (st.error != 0) return st;
    }
    if (edits.hasVcoreOcp) {
        const R8VrmTransferResult tr = vrm.writeWord(VrmReg::kOcpLimit, static_cast<std::uint16_t>(edits.vcoreOcp));
        if (tr.error != 0) { st.error = tr.error; return st; }
    }
    if (edits.hasVccinOcp) {
        st = Vrm2940::writeOcp1(ecsmb, Vrm2940::kDefaultAddr, edits.vccinOcp);
    }
    return st;
}

// --- Class 22: arl_mb ---

S02aStatus readArlMb(R8SmbusI2cTransport &ecsmb, R8VrmController &vrm78a,
                     R8VrmController &vrm78b, R8VrmController &vrmB7d,
                     ArlMbSnapshot &out) {
    S02aStatus st;
    out = ArlMbSnapshot();

    int rc = vrm78a.setLoopOrPage(0u);
    R8VrmTransferResult tr;
    if (rc == 0) { tr = vrm78a.readWord(VrmReg::kTargetVcore); rc = tr.error; out.vcoreMv = static_cast<int>(tr.rawValue); }
    if (rc == 0) rc = vrm78b.setLoopOrPage(1u);
    if (rc == 0) { tr = vrm78b.readWord(VrmReg::kTargetVcore); rc = tr.error; out.vccsaMv = static_cast<int>(tr.rawValue); }
    if (rc == 0) rc = vrmB7d.setLoopOrPage(0u);
    if (rc == 0) { tr = vrmB7d.readWord(VrmReg::kTargetVcore); rc = tr.error; out.vnnaonMv = static_cast<int>(tr.rawValue); }

    if (rc == 0) rc = readDacRail(ecsmb, makeDacSpec(0x20u, 2u, 1250, 0, 2520, false), out.vccioMv);
    if (rc == 0) rc = readDacRail(ecsmb, makeDacSpec(0x22u, 1u, 1800, 530, 3070, false), out.rail1v8CpuMv);
    if (rc == 0) rc = readDacRail(ecsmb, makeDacSpec(0x20u, 3u, 1800, 530, 3070, false), out.rail1v8SocMv);
    if (rc == 0) rc = readDacRail(ecsmb, makeDacSpec(0x22u, 2u, 1800, 530, 3070, false), out.rail1v8DdrMv);
    if (rc == 0) rc = readDacRail(ecsmb, makeDacSpec(0x22u, 3u, 1800, 530, 3070, false), out.rail1v8QuietMv);
    if (rc == 0) rc = readDacRail(ecsmb, makeDacSpec(0x20u, 1u, 1100, 0, 2370, false), out.mcVoltMv);
    if (rc == 0) rc = readDacRail(ecsmb, makeDacSpec(0x24u, 2u, 1800, 530, 3070, false), out.rail1v8AMv);
    if (rc == 0) rc = readDacRail(ecsmb, makeDacSpec(0x24u, 1u, 820, 0, 2090, false), out.rail0v82Mv);

    if (rc == 0) { rc = vrm78a.setLoopOrPage(0u); }
    if (rc == 0) { tr = vrm78a.readWord(VrmReg::kLoadline); rc = tr.error; out.vcoreLl = static_cast<int>(tr.rawValue); }
    if (rc == 0) { tr = vrm78a.readWord(VrmReg::kOcpLimit); rc = tr.error; out.vcoreOcp = static_cast<int>(tr.rawValue); }
    if (rc == 0) { rc = vrm78b.setLoopOrPage(1u); }
    if (rc == 0) { tr = vrm78b.readWord(VrmReg::kLoadline); rc = tr.error; out.vccsaLl = static_cast<int>(tr.rawValue); }
    if (rc == 0) { tr = vrm78b.readWord(VrmReg::kOcpLimit); rc = tr.error; out.vccsaOcp = static_cast<int>(tr.rawValue); }

    if (rc != 0) {
        out = ArlMbSnapshot();
        st.error = rc;
    }
    return st;
}

S02aStatus applyArlMbVoltages(R8SmbusI2cTransport &ecsmb, R8VrmController &vrm78a,
                              R8VrmController &vrm78b, R8VrmController &vrmB7d,
                              const ArlMbVoltageEdits &edits, S02aExecMode mode) {
    S02aStatus st;
    int rc = 0;

    if (edits.hasVcore) {
        rc = vrm78a.setLoopOrPage(0u);
        if (rc == 0) rc = vrm78a.writeWord(VrmReg::kTargetVcore, static_cast<std::uint16_t>(clampInt(edits.vcoreMv, 0, 65535))).error;
    }
    if (rc == 0 && edits.hasVccsa) {
        rc = vrm78b.setLoopOrPage(1u);
        if (rc == 0) rc = vrm78b.writeWord(VrmReg::kTargetVcore, static_cast<std::uint16_t>(clampInt(edits.vccsaMv, 0, 65535))).error;
    }
    if (rc == 0 && edits.hasVccio)     rc = writeDacRail(ecsmb, makeDacSpec(0x20u, 2u, 1250, 0, 2520, false), edits.vccioMv, mode, st);
    if (rc == 0 && edits.has1v8Cpu)    rc = writeDacRail(ecsmb, makeDacSpec(0x22u, 1u, 1800, 530, 3070, false), edits.rail1v8CpuMv, mode, st);
    if (rc == 0 && edits.has1v8Soc) {
        // Fixes LQ-C5-06: Safe mode writes (0x20, 3) matching refresh(); FaithfulElfReplay reproduces (0x20, 1) clobber!
        const std::uint8_t cmd = (mode == S02aExecMode::SafeHardwareWrite) ? 3u : 1u;
        if (mode == S02aExecMode::FaithfulElfReplay) st.addQuirk("LQ-C5-06");
        rc = writeDacRail(ecsmb, makeDacSpec(0x20u, cmd, 1800, 530, 3070, false), edits.rail1v8SocMv, mode, st);
    }
    if (rc == 0 && edits.has1v8Ddr)    rc = writeDacRail(ecsmb, makeDacSpec(0x22u, 2u, 1800, 530, 3070, false), edits.rail1v8DdrMv, mode, st);
    if (rc == 0 && edits.has1v8Quiet)  rc = writeDacRail(ecsmb, makeDacSpec(0x22u, 3u, 1800, 530, 3070, false), edits.rail1v8QuietMv, mode, st);
    if (rc == 0 && edits.hasVnnaon) {
        rc = vrmB7d.setLoopOrPage(0u);
        if (rc == 0) rc = vrmB7d.writeWord(VrmReg::kTargetVcore, static_cast<std::uint16_t>(clampInt(edits.vnnaonMv, 0, 65535))).error;
    }
    if (rc == 0 && edits.hasMcVolt)    rc = writeDacRail(ecsmb, makeDacSpec(0x20u, 1u, 1100, 0, 2370, false), edits.mcVoltMv, mode, st);
    if (rc == 0 && edits.has1v8A)      rc = writeDacRail(ecsmb, makeDacSpec(0x24u, 2u, 1800, 530, 3070, false), edits.rail1v8AMv, mode, st);
    if (rc == 0 && edits.has0v82)      rc = writeDacRail(ecsmb, makeDacSpec(0x24u, 1u, 820, 0, 2090, false), edits.rail0v82Mv, mode, st);

    st.error = rc;
    return st;
}

S02aStatus applyArlMbTuning(R8VrmController &vrm78a, R8VrmController &vrm78b,
                            const ArlMbTuningEdits &edits) {
    S02aStatus st;
    int rc = 0;
    if (edits.hasVcoreLl) {
        rc = vrm78a.setLoopOrPage(0u);
        if (rc == 0) rc = vrm78a.writeWord(VrmReg::kLoadline, static_cast<std::uint16_t>(edits.vcoreLl)).error;
    }
    if (rc == 0 && edits.hasVccsaLl) {
        rc = vrm78b.setLoopOrPage(1u);
        if (rc == 0) rc = vrm78b.writeWord(VrmReg::kLoadline, static_cast<std::uint16_t>(edits.vccsaLl)).error;
    }
    if (rc == 0 && edits.hasVcoreOcp) {
        rc = vrm78a.setLoopOrPage(0u);
        if (rc == 0) rc = vrm78a.writeWord(VrmReg::kOcpLimit, static_cast<std::uint16_t>(edits.vcoreOcp)).error;
    }
    if (rc == 0 && edits.hasVccsaOcp) {
        rc = vrm78b.setLoopOrPage(1u);
        if (rc == 0) rc = vrm78b.writeWord(VrmReg::kOcpLimit, static_cast<std::uint16_t>(edits.vccsaOcp)).error;
    }
    st.error = rc;
    return st;
}

// --- Class 23: nvl_mb (ONLY S02a class modified in New ELF!) ---

const std::vector<const char *> &nvlMbHiddenQuietWidgets() {
    static const std::vector<const char *> kHidden = {
        "label_24",    // VNN_Quiet name
        "label_25",    // VNN_Quiet value
        "label_37",    // VCCIO_Quiet name
        "label_38",    // VCCIO_Quiet value
        "lineEdit_18", // VCCIO_Quiet edit
        "lineEdit_12"  // VNN_Quiet edit
    };
    return kHidden;
}

S02aStatus probeNvlMbCapabilities(R8EcTransport &ec, R8SmbusI2cTransport &ecsmb,
                                  int checkVrmCode, bool isMaximus,
                                  NvlMbProbeResult &out, S02aExecMode mode) {
    return probeNvlMbCapabilitiesFull(ec, ecsmb, checkVrmCode, isMaximus,
                                      false, false, false, out, mode);
}

S02aStatus probeNvlMbCapabilitiesFull(R8EcTransport &ec, R8SmbusI2cTransport &ecsmb,
                                      int checkVrmCode, bool isMaximus,
                                      bool hasEcsmbC0, bool hasEcsmb48, bool hasEcsmb4c,
                                      NvlMbProbeResult &out, S02aExecMode mode) {
    S02aStatus st;
    out = NvlMbProbeResult();

    if (checkVrmCode == 0x16) {
        out.isVrm0xb56 = true;
        int rc = 0;
        std::uint16_t idWord = 0;

        if (mode == S02aExecMode::SafeHardwareWrite) {
            // Fixes LQ-C5-01: RAII R8EcArbitrationGuard guarantees startEc() runs!
            R8EcArbitrationGuard guard(&ec, &st.resumeError);
            if (guard.acquireError() != 0) {
                out = NvlMbProbeResult();
                st.error = guard.acquireError();
                st.detail = "nvl_mb stopEc failed";
                return st;
            }
            rc = ecsmb.writeByte(0x40u, 0x00u, 0x01u); // Select Page 1 on 0x40
            if (rc == 0) rc = ecsmb.readWord(0x40u, 0x39u, idWord);
            guard.release();
        } else {
            // FaithfulElfReplay: reproduces New ELF stopec() leak (never calls startec()).
            st.addQuirk("LQ-C5-01");
            rc = ec.stopEc();
            if (rc == 0) rc = ecsmb.writeByte(0x40u, 0x00u, 0x01u);
            if (rc == 0) rc = ecsmb.readWord(0x40u, 0x39u, idWord);
        }

        if (rc != 0) {
            out = NvlMbProbeResult();
            st.error = rc;
            st.detail = "nvl_mb 0x40:0x39 probe failed";
            return st;
        }
        if (st.resumeError != 0) {
            out = NvlMbProbeResult();
            st.error = st.resumeError;
            st.detail = "nvl_mb startEc resume failed";
            return st;
        }
        out.probeWord0x39 = idWord;
        out.hideQuietRails = (idWord == 0x8469u);
    }

    const bool highVrm = isMaximus || hasEcsmbC0 || hasEcsmb48;
    if (highVrm) {
        out.secondaryVrmCode = 0x0b55u;
        out.spawnVrmModule = !out.isVrm0xb56;
    } else if (hasEcsmb4c) {
        out.secondaryVrmCode = 0x054du;
        out.spawnVrmModule = false;
    } else {
        out.secondaryVrmCode = 0x0b7du;
        out.spawnVrmModule = false;
    }
    return st;
}

S02aStatus applyNvlMbVcore(R8VrmController &vrm, int targetMv, bool isVrm0xb56,
                           bool isVrm1356, S02aExecMode mode) {
    (void)mode;
    S02aStatus st;
    int rc = vrm.setLoopOrPage(0u);
    if (rc != 0) { st.error = rc; return st; }

    if (targetMv == 0) {
        const R8VrmTransferResult offTr = vrm.writeWord(VrmReg::kVOffset, 0u);
        st.resumeError = offTr.resumeError;
        if (offTr.error != 0) {
            st.error = offTr.error;
            return st;
        }
        if (isVrm0xb56) {
            const R8VrmTransferResult vcTr = vrm.writeWord(VrmReg::kTargetVcore, 0u);
            if (st.resumeError == 0 && vcTr.resumeError != 0) {
                st.resumeError = vcTr.resumeError;
            }
            st.error = (vcTr.error != 0) ? vcTr.error : st.resumeError;
            return st;
        }
        st.error = st.resumeError;
        return st;
    }

    const int clamped = clampInt(targetMv, 0, 2400); // 0x960 clamp
    const R8VrmTransferResult wr = vrm.writeWord(VrmReg::kTargetVcore, static_cast<std::uint16_t>(clamped));
    st.resumeError = wr.resumeError;
    if (wr.error != 0) {
        st.error = wr.error;
        return st;
    }
    // New ELF delta (0x6704f0..0x67050a): immediately invoke vrm1356::wr_svid_cmd(0, 0x33, 0)!
    if (!isVrm0xb56 && (isVrm1356 || vrm.family() == R8VrmFamily::Vrm1356)) {
        const R8VrmTransferResult svid = vrm.writeSvidCmd(0u, 0x33u, 0u);
        st.error = svid.error;
        if (st.resumeError == 0 && svid.resumeError != 0) {
            st.resumeError = svid.resumeError;
        }
    }
    if (st.error == 0 && st.resumeError != 0) {
        st.error = st.resumeError;
    }
    return st;
}

S02aStatus readNvlMbCascaded1v8Soc(R8SmbusI2cTransport &ecsmb, int &outMv) {
    S02aStatus st;
    outMv = 1800;
    std::uint8_t rawPrimary = 0;
    std::uint8_t rawBoost = 0;
    int rc = ecsmb.readByte(0x20u, 3u, rawPrimary);
    if (rc == 0) rc = ecsmb.readByte(0x22u, 2u, rawBoost);
    if (rc != 0) { st.error = rc; return st; }

    const DacRailSpec primarySpec = makeDacSpec(0x20u, 3u, 1800, 530, 3070, false);
    const DacRailSpec boostSpec   = makeDacSpec(0x22u, 2u, 0, -1270, 1270, false);
    outMv = decodeDacRailMv(rawPrimary, primarySpec) + decodeDacRailMv(rawBoost, boostSpec);
    return st;
}

S02aStatus applyNvlMbCascaded1v8Soc(R8SmbusI2cTransport &ecsmb, int targetMv,
                                    bool fromVroLoad, S02aExecMode mode) {
    S02aStatus st;
    // Fixes LQ-C5-02: Load .vro erroneously wrote secondary DAC to (0x24, 3) [1.25V]!
    const bool useBuggySecondary = (fromVroLoad && mode == S02aExecMode::FaithfulElfReplay);
    const std::uint8_t secAddr = useBuggySecondary ? 0x24u : 0x22u;
    const std::uint8_t secCmd  = useBuggySecondary ? 3u : 2u;
    if (useBuggySecondary) st.addQuirk("LQ-C5-02");

    int rc = 0;
    if (targetMv > 3400) {
        rc = ecsmb.writeByte(0x20u, 3u, 0x6eu); // +1100 mV -> 2900 mV
        if (rc == 0) rc = ecsmb.writeByte(secAddr, secCmd, 0x32u); // +500 mV -> 3400 mV
    } else if (targetMv > 2900) {
        rc = ecsmb.writeByte(0x20u, 3u, 0x6eu);
        if (rc == 0) rc = ecsmb.writeByte(secAddr, secCmd, static_cast<std::uint8_t>((targetMv - 2900) / 10));
    } else if (targetMv >= 1800) {
        rc = ecsmb.writeByte(0x20u, 3u, static_cast<std::uint8_t>((targetMv - 1800) / 10));
        if (mode == S02aExecMode::SafeHardwareWrite) {
            // Fixes LQ-C5-03: zeroes secondary boost DAC whenever targetMv <= 2900!
            if (rc == 0) rc = ecsmb.writeByte(secAddr, secCmd, 0x00u);
        } else {
            st.addQuirk("LQ-C5-03");
        }
    } else {
        const DacRailSpec primarySpec = makeDacSpec(0x20u, 3u, 1800, 530, 3070, false);
        std::uint8_t raw = 0;
        rc = encodeDacRailMv(targetMv, primarySpec, mode, raw, &st);
        if (rc == 0) rc = ecsmb.writeByte(0x20u, 3u, raw);
        if (rc == 0) rc = ecsmb.writeByte(secAddr, secCmd, 0x00u);
    }
    st.error = rc;
    return st;
}

S02aStatus applyNvlMbVoltages(R8SmbusI2cTransport &ecsmb,
                              R8VrmController &primaryVrm,
                              R8VrmController &secondaryVrm,
                              bool isVrm0xb56, bool secondaryHasMultiRail,
                              const NvlMbVoltageEdits &edits, S02aExecMode mode) {
    S02aStatus st;
    int rc = 0;

    if (edits.hasVcore) {
        const bool is1356 = (!isVrm0xb56 && primaryVrm.family() == R8VrmFamily::Vrm1356);
        st = applyNvlMbVcore(primaryVrm, edits.vcoreMv, isVrm0xb56, is1356, mode);
        if (st.error != 0) return st;
    }
    if (edits.hasGt) {
        rc = primaryVrm.setLoopOrPage(1u);
        if (rc == 0) {
            if (edits.gtMv == 0) {
                const R8VrmTransferResult offTr = primaryVrm.writeWord(VrmReg::kVOffset, 0u);
                if (st.resumeError == 0 && offTr.resumeError != 0) st.resumeError = offTr.resumeError;
                rc = (offTr.error != 0) ? offTr.error : offTr.resumeError;
                if (rc == 0 && isVrm0xb56) {
                    const R8VrmTransferResult vcTr = primaryVrm.writeWord(VrmReg::kTargetVcore, 0u);
                    if (st.resumeError == 0 && vcTr.resumeError != 0) st.resumeError = vcTr.resumeError;
                    rc = (vcTr.error != 0) ? vcTr.error : vcTr.resumeError;
                }
            } else {
                const R8VrmTransferResult vcTr = primaryVrm.writeWord(
                    VrmReg::kTargetVcore, static_cast<std::uint16_t>(clampInt(edits.gtMv, 0, 2000)));
                if (st.resumeError == 0 && vcTr.resumeError != 0) st.resumeError = vcTr.resumeError;
                rc = (vcTr.error != 0) ? vcTr.error : vcTr.resumeError;
            }
        }
        if (rc != 0) { st.error = rc; return st; }
    }
    if (edits.hasVccsa) {
        rc = primaryVrm.setLoopOrPage(2u);
        if (rc == 0) {
            if (edits.vccsaMv == 0) {
                const R8VrmTransferResult offTr = primaryVrm.writeWord(VrmReg::kVOffset, 0u);
                if (st.resumeError == 0 && offTr.resumeError != 0) st.resumeError = offTr.resumeError;
                rc = (offTr.error != 0) ? offTr.error : offTr.resumeError;
                if (rc == 0 && isVrm0xb56) {
                    const R8VrmTransferResult vcTr = primaryVrm.writeWord(VrmReg::kTargetVcore, 0u);
                    if (st.resumeError == 0 && vcTr.resumeError != 0) st.resumeError = vcTr.resumeError;
                    rc = (vcTr.error != 0) ? vcTr.error : vcTr.resumeError;
                }
            } else {
                const R8VrmTransferResult vcTr = primaryVrm.writeWord(
                    VrmReg::kTargetVcore, static_cast<std::uint16_t>(clampInt(edits.vccsaMv, 0, 2000)));
                if (st.resumeError == 0 && vcTr.resumeError != 0) st.resumeError = vcTr.resumeError;
                rc = (vcTr.error != 0) ? vcTr.error : vcTr.resumeError;
            }
        }
        if (rc != 0) { st.error = rc; return st; }
    }
    if (edits.hasVccioQuiet) {
        const int clamped = clampInt(edits.vccioQuietMv, 0, 2200);
        if (secondaryHasMultiRail) {
            rc = secondaryVrm.setLoopOrPage(3u);
            if (rc == 0) rc = secondaryVrm.writeWord(VrmReg::kTargetVcore, static_cast<std::uint16_t>(clamped)).error;
        } else {
            rc = writeDacRail(ecsmb, makeDacSpec(0x28u, 2u, 1250, 0, 2200, false), clamped, mode, st);
        }
        if (rc != 0) { st.error = rc; return st; }
    }
    if (edits.hasVccio) {
        const int clamped = clampInt(edits.vccioMv, 0, 2300);
        if (secondaryHasMultiRail) {
            rc = secondaryVrm.setLoopOrPage(2u);
            if (rc == 0) rc = secondaryVrm.writeWord(VrmReg::kTargetVcore, static_cast<std::uint16_t>(clamped)).error;
        } else {
            rc = writeDacRail(ecsmb, makeDacSpec(0x20u, 2u, 1250, 0, 2300, false), clamped, mode, st);
        }
        if (rc != 0) { st.error = rc; return st; }
    }
    if (edits.has1v8Cpu) {
        rc = writeDacRail(ecsmb, makeDacSpec(0x22u, 1u, 1800, 530, 3070, false), edits.rail1v8CpuMv, mode, st);
        if (rc != 0) { st.error = rc; return st; }
    }
    if (edits.has1v8Soc) {
        S02aStatus s = applyNvlMbCascaded1v8Soc(ecsmb, edits.rail1v8SocMv, false, mode);
        for (const auto &q : s.quirksTriggered) st.addQuirk(q.c_str());
        if (s.error != 0) { st.error = s.error; return st; }
    }
    if (edits.has1v8Quiet) {
        rc = writeDacRail(ecsmb, makeDacSpec(0x22u, 3u, 1800, 530, 3070, false), edits.rail1v8QuietMv, mode, st);
        if (rc != 0) { st.error = rc; return st; }
    }
    if (edits.hasVnnaon) {
        rc = secondaryVrm.setLoopOrPage(0u);
        if (rc == 0) rc = secondaryVrm.writeWord(VrmReg::kTargetVcore, static_cast<std::uint16_t>(clampInt(edits.vnnaonMv, 0, 1800))).error;
        if (rc != 0) { st.error = rc; return st; }
    }
    if (edits.hasVnnQuiet) {
        const int clamped = clampInt(edits.vnnQuietMv, 0, 2400);
        if (secondaryHasMultiRail) {
            rc = secondaryVrm.setLoopOrPage(1u);
            if (rc == 0) rc = secondaryVrm.writeWord(VrmReg::kTargetVcore, static_cast<std::uint16_t>(clamped)).error;
        } else {
            rc = writeDacRail(ecsmb, makeDacSpec(0x28u, 1u, 770, 0, 2040, false), clamped, mode, st);
        }
        if (rc != 0) { st.error = rc; return st; }
    }
    if (edits.hasMcVolt) {
        rc = writeDacRail(ecsmb, makeDacSpec(0x20u, 1u, 1100, 0, 2370, false), edits.mcVoltMv, mode, st);
        if (rc != 0) { st.error = rc; return st; }
    }
    if (edits.has1v8A) {
        rc = writeDacRail(ecsmb, makeDacSpec(0x24u, 2u, 1800, 530, 3070, false), edits.rail1v8AMv, mode, st);
        if (rc != 0) { st.error = rc; return st; }
    }
    if (edits.has0v85) {
        rc = writeDacRail(ecsmb, makeDacSpec(0x24u, 1u, 850, 0, 2120, false), edits.rail0v85Mv, mode, st);
        if (rc != 0) { st.error = rc; return st; }
    }
    if (edits.has1v25) {
        rc = writeDacRail(ecsmb, makeDacSpec(0x24u, 3u, 1250, 0, 2520, false), edits.rail1v25Mv, mode, st);
        if (rc != 0) { st.error = rc; return st; }
    }
    return st;
}

S02aStatus applyNvlMbTuning(R8VrmController &primaryVrm, const NvlMbTuningEdits &edits) {
    S02aStatus st;
    int rc = 0;
    if (edits.hasVcoreOffset) {
        rc = primaryVrm.setLoopOrPage(0u);
        if (rc == 0) rc = primaryVrm.writeWord(VrmReg::kVOffset, static_cast<std::uint16_t>(edits.vcoreOffsetMv)).error;
    }
    if (rc == 0 && edits.hasVcoreLl) {
        rc = primaryVrm.setLoopOrPage(0u);
        if (rc == 0) rc = primaryVrm.writeWord(VrmReg::kLoadline, static_cast<std::uint16_t>(edits.vcoreLl)).error;
    }
    if (rc == 0 && edits.hasVccsaLl) {
        rc = primaryVrm.setLoopOrPage(2u);
        if (rc == 0) rc = primaryVrm.writeWord(VrmReg::kLoadline, static_cast<std::uint16_t>(edits.vccsaLl)).error;
    }
    if (rc == 0 && edits.hasVcoreOcp) {
        rc = primaryVrm.setLoopOrPage(0u);
        if (rc == 0) rc = primaryVrm.writeWord(VrmReg::kOcpLimit, static_cast<std::uint16_t>(edits.vcoreOcp)).error;
    }
    if (rc == 0 && edits.hasVccsaOcp) {
        rc = primaryVrm.setLoopOrPage(2u);
        if (rc == 0) rc = primaryVrm.writeWord(VrmReg::kOcpLimit, static_cast<std::uint16_t>(edits.vccsaOcp)).error;
    }
    st.error = rc;
    return st;
}

S02aStatus applyNvlMbVLimits(R8VrmController &primaryVrm, const NvlMbVLimitEdits &edits) {
    S02aStatus st;
    int rc = primaryVrm.setLoopOrPage(0u);
    if (rc == 0 && edits.hasVMax) {
        rc = primaryVrm.writeWord(VrmReg::kVMax, static_cast<std::uint16_t>(clampInt(edits.vmaxMv, 0, 65535))).error;
    }
    if (rc == 0 && edits.hasVMin) {
        rc = primaryVrm.writeWord(VrmReg::kVMin, static_cast<std::uint16_t>(clampInt(edits.vminMv, 0, 2000))).error;
    }
    st.error = rc;
    return st;
}

std::string serializeNvlMbVroCsv(const NvlMbVroProfile &p) {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << p.vccsaMv << ',' << p.vcoreMv << ",\n"
        << p.vcoreLl << ',' << p.vccsaLl << ',' << p.vcoreOcp << ',' << p.vccsaOcp << ",\n"
        << p.vnnaonMv << ",\n"
        << p.vnnQuietMv << ",\n"
        << p.vcoreLlRow4 << ",\n"
        << p.vccioMv << ",\n"
        << p.rail1v8CpuMv << ",\n"
        << p.rail1v8SocMv << ",\n"
        << p.rail1v8DdrMv << ",\n"
        << p.rail1v8QuietMv << ",\n"
        << p.mcVoltMv << ",\n"
        << p.rail1v8AMv << ",\n"
        << p.rail0v85Mv << ",\n"
        << p.vccioQuietMv << ",\n";
    return oss.str();
}

S02aStatus parseNvlMbVroCsv(const std::string &csv, NvlMbVroProfile &out) {
    S02aStatus st;
    out = NvlMbVroProfile();
    std::vector<std::vector<double> > rows;
    if (parseDoubleCsvRows(csv, rows) != 0 || rows.size() != 14u ||
        rows[0].size() != 2u || rows[1].size() != 4u) {
        st.error = -EINVAL;
        st.detail = "Invalid nvl_mb 14-row .vro profile";
        return st;
    }
    for (std::size_t r = 2; r < 14u; ++r) {
        if (rows[r].size() != 1u) {
            st.error = -EINVAL;
            st.detail = "Invalid column count in nvl_mb .vro profile";
            return st;
        }
    }
    const double kMaxRailMv = 10000.0;
    const double kMaxRegU16 = 65535.0;
    if (!inRangeFinite(rows[0][0], 0.0, kMaxRailMv) ||
        !inRangeFinite(rows[0][1], 0.0, kMaxRailMv) ||
        !inRangeFinite(rows[1][0], 0.0, kMaxRegU16) ||
        !inRangeFinite(rows[1][1], 0.0, kMaxRegU16) ||
        !inRangeFinite(rows[1][2], 0.0, kMaxRegU16) ||
        !inRangeFinite(rows[1][3], 0.0, kMaxRegU16) ||
        !inRangeFinite(rows[2][0], 0.0, kMaxRailMv) ||
        !inRangeFinite(rows[3][0], 0.0, kMaxRailMv) ||
        !inRangeFinite(rows[4][0], 0.0, kMaxRegU16) ||
        !inRangeFinite(rows[5][0], 0.0, kMaxRailMv) ||
        !inRangeFinite(rows[6][0], 0.0, kMaxRailMv) ||
        !inRangeFinite(rows[7][0], 0.0, kMaxRailMv) ||
        !inRangeFinite(rows[8][0], 0.0, kMaxRailMv) ||
        !inRangeFinite(rows[9][0], 0.0, kMaxRailMv) ||
        !inRangeFinite(rows[10][0], 0.0, kMaxRailMv) ||
        !inRangeFinite(rows[11][0], 0.0, kMaxRailMv) ||
        !inRangeFinite(rows[12][0], 0.0, kMaxRailMv) ||
        !inRangeFinite(rows[13][0], 0.0, kMaxRailMv)) {
        st.error = -EINVAL;
        st.detail = "Out-of-range value in nvl_mb .vro profile";
        return st;
    }
    out.vccsaMv        = rows[0][0];
    out.vcoreMv        = rows[0][1];
    out.vcoreLl        = rows[1][0];
    out.vccsaLl        = rows[1][1];
    out.vcoreOcp       = rows[1][2];
    out.vccsaOcp       = rows[1][3];
    out.vnnaonMv       = rows[2][0];
    out.vnnQuietMv     = rows[3][0];
    out.vcoreLlRow4    = rows[4][0];
    out.vccioMv        = rows[5][0];
    out.rail1v8CpuMv   = rows[6][0];
    out.rail1v8SocMv   = rows[7][0];
    out.rail1v8DdrMv   = rows[8][0];
    out.rail1v8QuietMv = rows[9][0];
    out.mcVoltMv       = rows[10][0];
    out.rail1v8AMv     = rows[11][0];
    out.rail0v85Mv     = rows[12][0];
    out.vccioQuietMv   = rows[13][0];
    return st;
}

S02aStatus applyNvlMbVroProfile(R8SmbusI2cTransport &ecsmb,
                                R8VrmController &primaryVrm,
                                R8VrmController &secondaryVrm,
                                bool isVrm0xb56, bool secondaryHasMultiRail,
                                const NvlMbVroProfile &p, S02aExecMode mode) {
    S02aStatus st;
    const double kMaxRailMv = 10000.0;
    const double kMaxRegU16 = 65535.0;
    if (!inRangeFinite(p.vccsaMv, 0.0, kMaxRailMv) ||
        !inRangeFinite(p.vcoreMv, 0.0, kMaxRailMv) ||
        !inRangeFinite(p.vcoreLl, 0.0, kMaxRegU16) ||
        !inRangeFinite(p.vccsaLl, 0.0, kMaxRegU16) ||
        !inRangeFinite(p.vcoreOcp, 0.0, kMaxRegU16) ||
        !inRangeFinite(p.vccsaOcp, 0.0, kMaxRegU16) ||
        !inRangeFinite(p.vnnaonMv, 0.0, kMaxRailMv) ||
        !inRangeFinite(p.vnnQuietMv, 0.0, kMaxRailMv) ||
        !inRangeFinite(p.vcoreLlRow4, 0.0, kMaxRegU16) ||
        !inRangeFinite(p.vccioMv, 0.0, kMaxRailMv) ||
        !inRangeFinite(p.rail1v8CpuMv, 0.0, kMaxRailMv) ||
        !inRangeFinite(p.rail1v8SocMv, 0.0, kMaxRailMv) ||
        !inRangeFinite(p.rail1v8DdrMv, 0.0, kMaxRailMv) ||
        !inRangeFinite(p.rail1v8QuietMv, 0.0, kMaxRailMv) ||
        !inRangeFinite(p.mcVoltMv, 0.0, kMaxRailMv) ||
        !inRangeFinite(p.rail1v8AMv, 0.0, kMaxRailMv) ||
        !inRangeFinite(p.rail0v85Mv, 0.0, kMaxRailMv) ||
        !inRangeFinite(p.vccioQuietMv, 0.0, kMaxRailMv)) {
        st.error = -ERANGE;
        st.detail = "Out-of-range value in NvlMbVroProfile";
        return st;
    }

    NvlMbVoltageEdits ve;
    ve.hasVccsa = true;      ve.vccsaMv = safeDoubleToInt(p.vccsaMv, 0, 10000);
    ve.hasVcore = true;      ve.vcoreMv = safeDoubleToInt(p.vcoreMv, 0, 10000);
    ve.hasVnnaon = true;     ve.vnnaonMv = safeDoubleToInt(p.vnnaonMv, 0, 1800);
    ve.hasVnnQuiet = true;   ve.vnnQuietMv = safeDoubleToInt(p.vnnQuietMv, 0, 2400);
    // VCCIO clamps to 2200 on Load .vro vs 2300 on Apply.
    ve.hasVccio = true;      ve.vccioMv = safeDoubleToInt(p.vccioMv, 0, 2200);
    ve.has1v8Cpu = true;     ve.rail1v8CpuMv = safeDoubleToInt(p.rail1v8CpuMv, 0, 10000);
    ve.has1v8Quiet = true;   ve.rail1v8QuietMv = safeDoubleToInt(p.rail1v8QuietMv, 0, 10000);
    ve.hasMcVolt = true;     ve.mcVoltMv = safeDoubleToInt(p.mcVoltMv, 0, 10000);
    ve.has1v8A = true;       ve.rail1v8AMv = safeDoubleToInt(p.rail1v8AMv, 0, 10000);
    ve.has0v85 = true;       ve.rail0v85Mv = safeDoubleToInt(p.rail0v85Mv, 0, 10000);
    ve.hasVccioQuiet = true; ve.vccioQuietMv = safeDoubleToInt(p.vccioQuietMv, 0, 2200);

    st = applyNvlMbVoltages(ecsmb, primaryVrm, secondaryVrm, isVrm0xb56, secondaryHasMultiRail, ve, mode);
    if (st.error != 0) return st;

    // Row 7: 1.8V_SOC cascaded write with fromVroLoad=true (fixes LQ-C5-02 in Safe mode!).
    S02aStatus soc = applyNvlMbCascaded1v8Soc(ecsmb, safeDoubleToInt(p.rail1v8SocMv, 0, 10000), true, mode);
    for (const auto &q : soc.quirksTriggered) st.addQuirk(q.c_str());
    if (soc.error != 0) { st.error = soc.error; return st; }

    NvlMbTuningEdits te;
    te.hasVcoreLl = true;  te.vcoreLl = safeDoubleToInt(p.vcoreLlRow4, 0, 65535);
    te.hasVccsaLl = true;  te.vccsaLl = safeDoubleToInt(p.vccsaLl, 0, 65535);
    te.hasVcoreOcp = true; te.vcoreOcp = safeDoubleToInt(p.vcoreOcp, 0, 65535);
    te.hasVccsaOcp = true; te.vccsaOcp = safeDoubleToInt(p.vccsaOcp, 0, 65535);
    S02aStatus ts = applyNvlMbTuning(primaryVrm, te);
    if (ts.error != 0) { st.error = ts.error; return st; }
    return st;
}

// --- Class 24: nvl_mb2 (VZEDC, 100% unchanged vs Old ELF; fixes LQ-C5-04 & LQ-C5-05) ---

S02aStatus applyNvlMb2Voltages(R8SmbusI2cTransport &mbSmb, R8VrmController &vrmE74,
                               const NvlMb2VoltageEdits &edits, S02aExecMode mode) {
    S02aStatus st;
    int rc = 0;

    if (edits.hasVcore) {
        // Note: nvl_mb2 uses VRM_PARENT(0xe74) and NEVER calls vrm1356::wr_svid_cmd!
        rc = vrmE74.setLoopOrPage(0u);
        if (rc == 0) rc = vrmE74.writeWord(VrmReg::kTargetVcore, static_cast<std::uint16_t>(clampInt(edits.vcoreMv, 0, 2400))).error;
    }
    if (rc == 0 && edits.hasGt) {
        rc = vrmE74.setLoopOrPage(1u);
        if (rc == 0) rc = vrmE74.writeWord(VrmReg::kTargetVcore, static_cast<std::uint16_t>(clampInt(edits.gtMv, 0, 2000))).error;
    }
    if (rc == 0 && edits.hasVccsa) {
        // Fixes LQ-C5-04: routes VCCSA to loop 2 (wr_vcore3), not duplicate loop 1 (wr_vcore2)!
        const std::uint8_t loop = (mode == S02aExecMode::SafeHardwareWrite) ? 2u : 1u;
        if (mode == S02aExecMode::FaithfulElfReplay) st.addQuirk("LQ-C5-04");
        rc = vrmE74.setLoopOrPage(loop);
        if (rc == 0) rc = vrmE74.writeWord(VrmReg::kTargetVcore, static_cast<std::uint16_t>(clampInt(edits.vccsaMv, 0, 2000))).error;
    }
    if (rc == 0 && edits.has1v8Cpu) {
        rc = writeDacRail(mbSmb, makeDacSpec(0x22u, 1u, 1800, 530, 3070, false), edits.rail1v8CpuMv, mode, st);
    }
    if (rc == 0 && edits.has1v8Soc) {
        // Fixes LQ-C5-05: Safe mode clamps <= 3070 (0x7f); Replay caps at 3400 -> 0xa0 polarity flip!
        const int target = (mode == S02aExecMode::FaithfulElfReplay)
            ? std::min(edits.rail1v8SocMv, 3400)
            : edits.rail1v8SocMv;
        rc = writeDacRail(mbSmb, makeDacSpec(0x20u, 3u, 1800, 530, 3070, false), target, mode, st);
    }
    if (rc == 0 && edits.has1v8Quiet) {
        rc = writeDacRail(mbSmb, makeDacSpec(0x22u, 3u, 1800, 530, 3070, false), edits.rail1v8QuietMv, mode, st);
    }
    if (rc == 0 && edits.hasMcVolt) {
        rc = writeDacRail(mbSmb, makeDacSpec(0x20u, 1u, 1100, 0, 2370, false), edits.mcVoltMv, mode, st);
    }
    if (rc == 0 && edits.has1v8A) {
        rc = writeDacRail(mbSmb, makeDacSpec(0x24u, 2u, 1800, 530, 3070, false), edits.rail1v8AMv, mode, st);
    }
    st.error = rc;
    return st;
}

S02aStatus applyNvlMb2Tuning(R8VrmController &vrmE74, const NvlMbTuningEdits &edits) {
    NvlMbTuningEdits subset = edits;
    subset.hasVcoreOffset = false;
    return applyNvlMbTuning(vrmE74, subset);
}

std::string serializeNvlMb2VroCsv(const NvlMb2VroProfile &p) {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << p.vccsaMv << ',' << p.vcoreMv << ",\n"
        << p.vcoreLl << ',' << p.vccsaLl << ',' << p.vcoreOcp << ',' << p.vccsaOcp << ",\n"
        << p.row2Stub << ",\n"
        << p.vcoreLlRow3 << ",\n"
        << p.row4Stub << ",\n"
        << p.rail1v8CpuMv << ",\n"
        << p.rail1v8SocMv << ",\n"
        << p.row7Stub << ",\n"
        << p.rail1v8QuietMv << ",\n"
        << p.mcVoltMv << ",\n"
        << p.rail1v8AMv << ",\n";
    return oss.str();
}

S02aStatus parseNvlMb2VroCsv(const std::string &csv, NvlMb2VroProfile &out) {
    S02aStatus st;
    out = NvlMb2VroProfile();
    std::vector<std::vector<double> > rows;
    if (parseDoubleCsvRows(csv, rows) != 0 || rows.size() != 11u ||
        rows[0].size() != 2u || rows[1].size() != 4u) {
        st.error = -EINVAL;
        st.detail = "Invalid nvl_mb2 11-row .vro profile";
        return st;
    }
    for (std::size_t r = 2; r < 11u; ++r) {
        if (rows[r].size() != 1u) {
            st.error = -EINVAL;
            st.detail = "Invalid column count in nvl_mb2 .vro profile";
            return st;
        }
    }
    const double kMaxRailMv = 10000.0;
    const double kMaxRegU16 = 65535.0;
    if (!inRangeFinite(rows[0][0], 0.0, kMaxRailMv) ||
        !inRangeFinite(rows[0][1], 0.0, kMaxRailMv) ||
        !inRangeFinite(rows[1][0], 0.0, kMaxRegU16) ||
        !inRangeFinite(rows[1][1], 0.0, kMaxRegU16) ||
        !inRangeFinite(rows[1][2], 0.0, kMaxRegU16) ||
        !inRangeFinite(rows[1][3], 0.0, kMaxRegU16) ||
        !inRangeFinite(rows[2][0], 0.0, kMaxRegU16) ||
        !inRangeFinite(rows[3][0], 0.0, kMaxRegU16) ||
        !inRangeFinite(rows[4][0], 0.0, kMaxRegU16) ||
        !inRangeFinite(rows[5][0], 0.0, kMaxRailMv) ||
        !inRangeFinite(rows[6][0], 0.0, kMaxRailMv) ||
        !inRangeFinite(rows[7][0], 0.0, kMaxRegU16) ||
        !inRangeFinite(rows[8][0], 0.0, kMaxRailMv) ||
        !inRangeFinite(rows[9][0], 0.0, kMaxRailMv) ||
        !inRangeFinite(rows[10][0], 0.0, kMaxRailMv)) {
        st.error = -EINVAL;
        st.detail = "Out-of-range value in nvl_mb2 .vro profile";
        return st;
    }
    out.vccsaMv        = rows[0][0];
    out.vcoreMv        = rows[0][1];
    out.vcoreLl        = rows[1][0];
    out.vccsaLl        = rows[1][1];
    out.vcoreOcp       = rows[1][2];
    out.vccsaOcp       = rows[1][3];
    out.row2Stub       = rows[2][0];
    out.vcoreLlRow3    = rows[3][0];
    out.row4Stub       = rows[4][0];
    out.rail1v8CpuMv   = rows[5][0];
    out.rail1v8SocMv   = rows[6][0];
    out.row7Stub       = rows[7][0];
    out.rail1v8QuietMv = rows[8][0];
    out.mcVoltMv       = rows[9][0];
    out.rail1v8AMv     = rows[10][0];
    return st;
}

S02aStatus applyNvlMb2VroProfile(R8SmbusI2cTransport &mbSmb, R8VrmController &vrmE74,
                                 const NvlMb2VroProfile &p, S02aExecMode mode) {
    S02aStatus st;
    const double kMaxRailMv = 10000.0;
    const double kMaxRegU16 = 65535.0;
    if (!inRangeFinite(p.vccsaMv, 0.0, kMaxRailMv) ||
        !inRangeFinite(p.vcoreMv, 0.0, kMaxRailMv) ||
        !inRangeFinite(p.vcoreLl, 0.0, kMaxRegU16) ||
        !inRangeFinite(p.vccsaLl, 0.0, kMaxRegU16) ||
        !inRangeFinite(p.vcoreOcp, 0.0, kMaxRegU16) ||
        !inRangeFinite(p.vccsaOcp, 0.0, kMaxRegU16) ||
        !inRangeFinite(p.row2Stub, 0.0, kMaxRegU16) ||
        !inRangeFinite(p.vcoreLlRow3, 0.0, kMaxRegU16) ||
        !inRangeFinite(p.row4Stub, 0.0, kMaxRegU16) ||
        !inRangeFinite(p.rail1v8CpuMv, 0.0, kMaxRailMv) ||
        !inRangeFinite(p.rail1v8SocMv, 0.0, kMaxRailMv) ||
        !inRangeFinite(p.row7Stub, 0.0, kMaxRegU16) ||
        !inRangeFinite(p.rail1v8QuietMv, 0.0, kMaxRailMv) ||
        !inRangeFinite(p.mcVoltMv, 0.0, kMaxRailMv) ||
        !inRangeFinite(p.rail1v8AMv, 0.0, kMaxRailMv)) {
        st.error = -ERANGE;
        st.detail = "Out-of-range value in NvlMb2VroProfile";
        return st;
    }

    // Load writes wr_vcore3 (Row 0[0]), wr_vcore (Row 0[1]), wr_ll (Row 3), and 5 active MB_SMB rails.
    int rc = vrmE74.setLoopOrPage(2u);
    if (rc == 0) rc = vrmE74.writeWord(VrmReg::kTargetVcore, safeDoubleToU16(p.vccsaMv, 0u, 2000u)).error;
    if (rc == 0) rc = vrmE74.setLoopOrPage(0u);
    if (rc == 0) rc = vrmE74.writeWord(VrmReg::kTargetVcore, safeDoubleToU16(p.vcoreMv, 0u, 2400u)).error;
    if (rc == 0) rc = vrmE74.writeWord(VrmReg::kLoadline, safeDoubleToU16(p.vcoreLlRow3, 0u, 65535u)).error;
    if (rc != 0) { st.error = rc; return st; }

    NvlMb2VoltageEdits ve;
    ve.has1v8Cpu = true;   ve.rail1v8CpuMv = safeDoubleToInt(p.rail1v8CpuMv, 0, 10000);
    ve.has1v8Soc = true;   ve.rail1v8SocMv = safeDoubleToInt(p.rail1v8SocMv, 0, 10000);
    ve.has1v8Quiet = true; ve.rail1v8QuietMv = safeDoubleToInt(p.rail1v8QuietMv, 0, 10000);
    ve.hasMcVolt = true;   ve.mcVoltMv = safeDoubleToInt(p.mcVoltMv, 0, 10000);
    ve.has1v8A = true;     ve.rail1v8AMv = safeDoubleToInt(p.rail1v8AMv, 0, 10000);
    return applyNvlMb2Voltages(mbSmb, vrmE74, ve, mode);
}

// --- Class 25: nvl_tuners ---

S02aStatus readNvlTuners(R8EcTransport &ec, R8SmbusI2cTransport &ecsmb, NvlTunersState &out) {
    S02aStatus st;
    out = NvlTunersState();

    int rc = ec.writeEcRamByte(2, 0x58u, 0x0fu);
    std::uint8_t mask = 0;
    if (rc == 0) rc = ec.readEcRamByte(2, 0x5cu, mask);
    const int lockRc = ec.writeEcRamByte(2, 0x58u, 0x00u);
    if (rc == 0 && lockRc != 0) rc = lockRc;
    if (rc != 0) { st.error = rc; return st; }

    out.cuDie1Enable  = (mask & 0x01u) != 0u;
    out.cuDie0Enable  = (mask & 0x02u) != 0u;
    out.hubDieEnable  = (mask & 0x04u) != 0u;
    out.ln2Ctl2Enable = (mask & 0x08u) != 0u;

    const DacRailSpec d0 = makeDacSpec(0x26u, 1u, 0, -127, 127, true, 1);
    const DacRailSpec hd = makeDacSpec(0x26u, 2u, 0, -127, 127, true, 1);
    const DacRailSpec d1 = makeDacSpec(0x20u, 2u, 0, -127, 127, true, 1);
    rc = readDacRail(ecsmb, d0, out.cuDie0VBoost);
    if (rc == 0) rc = readDacRail(ecsmb, hd, out.hubDieVBoost);
    if (rc == 0) rc = readDacRail(ecsmb, d1, out.cuDie1VBoost);
    if (rc != 0) {
        out = NvlTunersState();
        st.error = rc;
    }
    return st;
}

S02aStatus applyNvlTuners(R8EcTransport &ec, R8SmbusI2cTransport &ecsmb,
                          const NvlTunersState &cfg, S02aExecMode mode) {
    S02aStatus st;
    const std::uint8_t mask = static_cast<std::uint8_t>(
        (cfg.cuDie1Enable  ? 0x01u : 0x00u) |
        (cfg.cuDie0Enable  ? 0x02u : 0x00u) |
        (cfg.hubDieEnable  ? 0x04u : 0x00u) |
        (cfg.ln2Ctl2Enable ? 0x08u : 0x00u));

    int rc = ec.writeEcRamByte(2, 0x58u, 0x0fu);
    if (rc == 0) rc = ec.writeEcRamByte(2, 0x5cu, mask);
    const int lockRc = ec.writeEcRamByte(2, 0x58u, 0x00u);
    if (rc == 0 && lockRc != 0) rc = lockRc;
    if (rc != 0) { st.error = rc; return st; }

    const DacRailSpec d0 = makeDacSpec(0x26u, 1u, 0, -127, 127, true, 1);
    const DacRailSpec hd = makeDacSpec(0x26u, 2u, 0, -127, 127, true, 1);
    const DacRailSpec d1 = makeDacSpec(0x20u, 2u, 0, -127, 127, true, 1);
    rc = writeDacRail(ecsmb, d0, cfg.cuDie0VBoost, mode, st);
    if (rc == 0) rc = writeDacRail(ecsmb, hd, cfg.hubDieVBoost, mode, st);
    if (rc == 0) rc = writeDacRail(ecsmb, d1, cfg.cuDie1VBoost, mode, st);
    st.error = rc;
    return st;
}

// --- Class 26: nvl_vrm_module ---

S02aStatus readNvlVrmModule(R8VrmController &vrm1356, NvlVrmModuleState &out) {
    S02aStatus st;
    out = NvlVrmModuleState();
    int rc = vrm1356.setLoopOrPage(0u);
    if (rc != 0) { st.error = rc; return st; }

    const R8VrmTransferResult rMin  = vrm1356.readWord(VrmReg::kVMin);
    const R8VrmTransferResult rMax  = (rMin.error == 0) ? vrm1356.readWord(VrmReg::kVMax) : rMin;
    const R8VrmTransferResult rLl   = (rMax.error == 0) ? vrm1356.readDword(VrmReg::kMfrGamerLl) : rMax;
    const R8VrmTransferResult rIout = (rLl.error == 0) ? vrm1356.readDword(VrmReg::kMfrIoutScale) : rLl;
    const R8VrmTransferResult rTmp  = (rIout.error == 0) ? vrm1356.readDword(VrmReg::kMfrTempScale) : rIout;
    const R8VrmTransferResult rSlw  = (rTmp.error == 0) ? vrm1356.readDword(VrmReg::kMfrSlewRate) : rTmp;
    if (rSlw.error != 0) {
        out = NvlVrmModuleState();
        st.error = rSlw.error;
        return st;
    }

    out.vminMv = static_cast<int>(rMin.rawValue);
    out.vmaxMv = static_cast<int>(rMax.rawValue);
    out.gamerLlMOhm = static_cast<double>(rLl.rawValue) * 5.0 / 256.0;
    out.ioutScaleIdx = static_cast<std::uint8_t>(rIout.rawValue & 0x03u);
    out.tempScaleIdx = static_cast<std::uint8_t>(rTmp.rawValue & 0x01u);
    out.slewUpIdx    = static_cast<std::uint8_t>(rSlw.rawValue & 0x0fu);
    out.slewDownIdx  = static_cast<std::uint8_t>((rSlw.rawValue >> 4) & 0x0fu);
    return st;
}

S02aStatus applyNvlVrmModule(R8VrmController &vrm1356, const NvlVrmModuleState &cfg) {
    S02aStatus st;
    if (cfg.ioutScaleIdx > 3u || cfg.tempScaleIdx > 1u ||
        cfg.slewUpIdx > 15u || cfg.slewDownIdx > 15u ||
        !std::isfinite(cfg.gamerLlMOhm) || cfg.gamerLlMOhm < 0.0 || cfg.gamerLlMOhm > 80000000.0) {
        st.error = -EINVAL;
        return st;
    }
    int rc = vrm1356.setLoopOrPage(0u);
    if (rc == 0) rc = vrm1356.writeWord(VrmReg::kVMin, static_cast<std::uint16_t>(clampInt(cfg.vminMv, 0, 65535))).error;
    if (rc == 0) rc = vrm1356.writeWord(VrmReg::kVMax, static_cast<std::uint16_t>(clampInt(cfg.vmaxMv, 0, 65535))).error;
    if (rc == 0) {
        const std::uint32_t rawLl = static_cast<std::uint32_t>(std::floor(cfg.gamerLlMOhm * 256.0 / 5.0 + 0.5));
        rc = vrm1356.writeDword(VrmReg::kMfrGamerLl, rawLl).error;
    }
    if (rc == 0) rc = vrm1356.writeDword(VrmReg::kMfrIoutScale, cfg.ioutScaleIdx).error;
    if (rc == 0) rc = vrm1356.writeDword(VrmReg::kMfrTempScale, cfg.tempScaleIdx).error;
    if (rc == 0) {
        const std::uint32_t slewVal = static_cast<std::uint32_t>(
            (cfg.slewUpIdx & 0x0fu) | ((cfg.slewDownIdx & 0x0fu) << 4));
        rc = vrm1356.writeDword(VrmReg::kMfrSlewRate, slewVal).error;
    }
    st.error = rc;
    if (rc == 0) {
        st.showsDialog = true;
        st.dialogTitle = "Write";
        st.dialogText = "Applied!";
    }
    return st;
}

// ============================================================================
// 6. Cluster 6 -- AMD AM5 Extended Motherboard Panels
// ============================================================================

S02aStatus probeAm5Mb3ClockGen(R8SmbusI2cTransport &ecsmb, bool &clk0Visible) {
    S02aStatus st;
    clk0Visible = false;
    const R8BusProbeStatus p = ecsmb.probeAddress(0xd2u);
    if (p == R8BusProbeStatus::BusError) {
        st.error = -EIO;
        return st;
    }
    clk0Visible = (p == R8BusProbeStatus::Hit);
    return st;
}

S02aStatus readAm5Mb3(R8EcTransport &ec, R8SmbusI2cTransport &ecsmb, R8VrmController &vrm,
                      bool alternateBoard, bool clk0Visible, Am5Mb3Snapshot &out) {
    S02aStatus st;
    out = Am5Mb3Snapshot();
    out.clk0Visible = clk0Visible;

    auto rdRail = [&](std::uint8_t rail, std::uint16_t &raw) -> int {
        int rc = ec.writeEcRamByte(4, 0x02u, rail);
        if (rc == 0) rc = readEcBe16(ec, 4, 0x07u, raw);
        return rc;
    };

    std::uint16_t r0 = 0, r1 = 0, r2 = 0, r3 = 0, rTmc = 0;
    std::uint8_t enReg = 0;
    int rc = rdRail(0u, r0);
    if (rc == 0) rc = rdRail(1u, r1);
    if (rc == 0) rc = rdRail(2u, r2);
    if (rc == 0) rc = rdRail(3u, r3);
    if (rc == 0) rc = readEcBe16(ec, 3, 0x6eu, rTmc);
    if (rc == 0) rc = ec.readEcRamByte(2, 0x5du, enReg);
    if (rc != 0) { out = Am5Mb3Snapshot(); st.error = rc; return st; }

    out.vcore0Mv = (r0 > 0u) ? (static_cast<int>(r0) * 5 + 245) : 0;
    out.vsocMv   = static_cast<int>(r1) * 5;
    out.mcVoltMv = static_cast<double>(r2) * 3.90625;
    out.vmiscMv  = static_cast<int>(r3) * 5;
    out.tmcMv    = static_cast<double>(rTmc) * 6.25;
    out.enabled  = (enReg & 0x08u) != 0u;

    if (alternateBoard) {
        rc = ec.writeEcRamByte(0, 0x28u, 1u);
        if (rc == 0) rc = readDacRail(ecsmb, makeDacSpec(0x26u, 3u, 1800, 530, 2800, false), out.rail1v8PllMv);
        const int restoreRc = ec.writeEcRamByte(0, 0x28u, 0u);
        if (rc == 0) rc = restoreRc;
    } else {
        rc = readDacRail(ecsmb, makeDacSpec(0x28u, 3u, 1800, 530, 2800, false), out.rail1v8PllMv);
    }
    if (rc == 0) {
        const R8VrmTransferResult ll = vrm.readWord(VrmReg::kLoadline);
        rc = ll.error;
        out.vcoreLl = static_cast<int>(ll.rawValue);
    }
    if (rc != 0) {
        out = Am5Mb3Snapshot();
        st.error = rc;
    }
    return st;
}

S02aStatus applyAm5Mb3Voltages(R8EcTransport &ec, R8SmbusI2cTransport &ecsmb,
                               bool alternateBoard, const Am5Mb3VoltageEdits &edits,
                               S02aExecMode mode) {
    S02aStatus st;
    auto wrTarget = [&](std::uint8_t rail, std::uint16_t raw) -> int {
        int rc = ec.writeEcRamByte(4, 0x02u, rail);
        if (rc == 0) rc = writeEcBe16(ec, 4, 0x07u, raw);
        if (rc == 0) rc = ec.writeEcRamByte(4, 0x03u, 1u);
        return rc;
    };
    auto wrOffset = [&](std::uint8_t rail, int offMv) -> int {
        const int clamped = clampInt(offMv, 0, 1000);
        int rc = ec.writeEcRamByte(4, 0x02u, rail);
        if (rc == 0) rc = writeEcBe16(ec, 4, 0x09u, static_cast<std::uint16_t>(clamped / 5));
        if (rc == 0) rc = ec.writeEcRamByte(4, 0x03u, 2u);
        return rc;
    };

    if (edits.hasMcVolt && !std::isfinite(edits.mcVoltMv)) {
        st.error = -ERANGE;
        return st;
    }
    if (edits.hasTmc && !std::isfinite(edits.tmcMv)) {
        st.error = -ERANGE;
        return st;
    }

    int rc = 0;
    if (edits.hasVcore0) rc = wrTarget(0u, static_cast<std::uint16_t>(clampInt(edits.vcore0Mv, 0, 2000) / 5));
    if (rc == 0 && edits.hasVsoc) rc = wrTarget(1u, static_cast<std::uint16_t>(clampInt(edits.vsocMv, 0, 1800) / 5));
    if (rc == 0 && edits.hasVmisc) rc = wrTarget(3u, static_cast<std::uint16_t>(clampInt(edits.vmiscMv, 0, 1800) / 5));
    if (rc == 0 && edits.hasMcVolt) {
        const double clamped = clampDouble(edits.mcVoltMv, 0.0, 2000.0);
        rc = wrTarget(2u, static_cast<std::uint16_t>(clamped / 3.90625));
    }

    if (rc == 0 && edits.hasCore0Off && !edits.hasVcore0) rc = wrOffset(0u, edits.core0OffsetMv);
    if (rc == 0 && edits.hasSocOff && !edits.hasVsoc)     rc = wrOffset(1u, edits.socOffsetMv);
    if (rc == 0 && edits.hasMiscOff) {
        // Fixes LQ-C6-01: Safe mode checks !hasVmisc (lineEdit_3); Replay checks !hasVsoc (lineEdit_2)!
        const bool allowMiscOff = (mode == S02aExecMode::SafeHardwareWrite)
            ? !edits.hasVmisc : !edits.hasVsoc;
        if (mode == S02aExecMode::FaithfulElfReplay && (edits.hasVmisc != edits.hasVsoc)) {
            st.addQuirk("LQ-C6-01");
        }
        if (allowMiscOff) rc = wrOffset(3u, edits.miscOffsetMv);
    }

    if (rc == 0 && edits.has1v8Pll) {
        const int clamped = clampInt(edits.rail1v8PllMv, 530, 2800);
        if (alternateBoard) {
            rc = ec.writeEcRamByte(0, 0x28u, 1u);
            if (rc == 0) rc = writeDacRail(ecsmb, makeDacSpec(0x26u, 3u, 1800, 530, 2800, false), clamped, mode, st);
            const int restoreRc = ec.writeEcRamByte(0, 0x28u, 0u);
            if (rc == 0) rc = restoreRc;
        } else {
            rc = writeDacRail(ecsmb, makeDacSpec(0x28u, 3u, 1800, 530, 2800, false), clamped, mode, st);
        }
    }
    if (rc == 0 && edits.hasTmc) {
        rc = writeEcBe16(ec, 3, 0x6eu, static_cast<std::uint16_t>(clampDouble(edits.tmcMv, 0.0, 400000.0) / 6.25));
    }
    if (rc == 0 && edits.hasEnable) {
        rc = ec.writeEcRamByte(2, 0x58u, 0x02u);
        if (rc == 0) rc = rmwEcBit(ec, 2, 0x5cu, 0x02u, edits.enableBit);
        if (rc == 0) rc = ec.writeEcRamByte(2, 0x59u, 0x08u);
        if (rc == 0) rc = rmwEcBit(ec, 2, 0x5du, 0x08u, edits.enableBit);
    }
    st.error = rc;
    return st;
}

S02aStatus applyAm5Mb3Loadline(R8VrmController &vrm, int level) {
    S02aStatus st;
    const R8VrmTransferResult tr = vrm.writeWord(VrmReg::kLoadline, static_cast<std::uint16_t>(level));
    st.error = tr.error;
    st.resumeError = tr.resumeError;
    return st;
}

S02aStatus syncAm5Mb3Scratch(std::uint32_t &scratch0, std::uint32_t &scratch1,
                             bool strapIsOne, double fd1Mhz, double fd0Mhz) {
    S02aStatus st;
    if (!std::isfinite(fd1Mhz) || !std::isfinite(fd0Mhz) ||
        fd1Mhz <= 0.0 || fd0Mhz <= 0.0 || fd1Mhz > 655.35 || fd0Mhz > 655.35) {
        st.error = -EINVAL;
        return st;
    }
    const std::uint16_t fd1Enc = static_cast<std::uint16_t>(std::floor(fd1Mhz * 100.0 + 0.5));
    const std::uint16_t fd0Enc = static_cast<std::uint16_t>(std::floor(fd0Mhz * 100.0 + 0.5));
    // Magic tags: Scratch0 = 0x4d43 ("MC"), Scratch1 = 0x4243 ("BC") when strap == 1.
    scratch0 = (0x4d43u << 16) | static_cast<std::uint32_t>(fd1Enc);
    if (strapIsOne) {
        scratch1 = (0x4243u << 16) | static_cast<std::uint32_t>(fd0Enc);
    }
    return st;
}

// --- Class 28: am5_mb4 ---

S02aStatus applyAm5Mb4Voltages(R8VrmController &vrm2308, R8VrmController &vrmE58,
                               R8SmbusI2cTransport &fchSmb,
                               const Am5Mb4VoltageEdits &edits, S02aExecMode mode) {
    S02aStatus st;
    int rc = 0;

    if (edits.hasVcore) {
        rc = vrm2308.setLoopOrPage(0u);
        if (rc == 0) rc = vrm2308.writeWord(VrmReg::kTargetVcore, static_cast<std::uint16_t>(clampInt(edits.vcoreMv, 0, 2000))).error;
    }
    if (rc == 0 && edits.hasVsoc) {
        rc = vrm2308.setLoopOrPage(1u);
        if (rc == 0) rc = vrm2308.writeWord(VrmReg::kTargetVcore, static_cast<std::uint16_t>(clampInt(edits.vsocMv, 0, 1800))).error;
    }
    if (rc == 0 && edits.hasVmisc) {
        rc = vrmE58.setLoopOrPage(0u);
        if (rc == 0) rc = vrmE58.writeWord(VrmReg::kTargetVcore, static_cast<std::uint16_t>(clampInt(edits.vmiscMv, 0, 1800))).error;
    }
    if (rc == 0 && edits.hasMcVolt) {
        rc = writeDacRail(fchSmb, makeDacSpec(0x26u, 2u, 1100, 0, 2000, false), edits.mcVoltMv, mode, st);
    }
    if (rc == 0 && edits.has1v8Pll) {
        rc = writeDacRail(fchSmb, makeDacSpec(0x20u, 1u, 1800, 530, 2800, false), edits.rail1v8PllMv, mode, st);
    }

    if (rc == 0 && edits.hasCoreOff && !edits.hasVcore) {
        rc = vrm2308.setLoopOrPage(0u);
        if (rc == 0) rc = vrm2308.writeWord(VrmReg::kVOffset, static_cast<std::uint16_t>(clampInt(edits.coreOffsetMv, -600, 600))).error;
    }
    if (rc == 0 && edits.hasSocOff && !edits.hasVsoc) {
        rc = vrm2308.setLoopOrPage(1u);
        if (rc == 0) rc = vrm2308.writeWord(VrmReg::kVOffset, static_cast<std::uint16_t>(clampInt(edits.socOffsetMv, -600, 600))).error;
    }
    if (rc == 0 && edits.hasMiscOff) {
        // Fixes LQ-C6-01: Safe mode checks !hasVmisc (lineEdit_3); Replay checks !hasVsoc (lineEdit_2)!
        const bool allowMiscOff = (mode == S02aExecMode::SafeHardwareWrite)
            ? !edits.hasVmisc : !edits.hasVsoc;
        if (mode == S02aExecMode::FaithfulElfReplay && (edits.hasVmisc != edits.hasVsoc)) {
            st.addQuirk("LQ-C6-01");
        }
        if (allowMiscOff) {
            rc = vrmE58.setLoopOrPage(0u);
            if (rc == 0) rc = vrmE58.writeWord(VrmReg::kVOffset, static_cast<std::uint16_t>(clampInt(edits.miscOffsetMv, -600, 600))).error;
        }
    }
    st.error = rc;
    return st;
}

S02aStatus applyAm5Mb4Loadline(R8VrmController &vrm2308, int level) {
    S02aStatus st;
    int rc = vrm2308.setLoopOrPage(0u);
    if (rc == 0) rc = vrm2308.writeWord(VrmReg::kLoadline, static_cast<std::uint16_t>(level)).error;
    st.error = rc;
    return st;
}

// --- Companion Helper: clkgen_9595 (zero detached std::thread!) ---

namespace Clkgen9595 {

S02aStatus readByte(R8SmbusI2cTransport &smb, std::uint16_t reg, std::uint8_t &out) {
    S02aStatus st;
    out = 0;
    // BE16 framing matching rol si, 8 + writeWord(0xd2, 0xd0, swapped) + readByte(0xd2, 0xd2).
    int rc = smb.writeWord(kSlaveAddr, kCmdRegHiLo, byteSwap16(reg));
    if (rc == 0) rc = smb.readByte(kSlaveAddr, kCmdData, out);
    st.error = rc;
    return st;
}

S02aStatus writeByte(R8SmbusI2cTransport &smb, std::uint16_t reg, std::uint8_t val) {
    S02aStatus st;
    int rc = smb.writeWord(kSlaveAddr, kCmdRegHiLo, byteSwap16(reg));
    if (rc == 0) rc = smb.writeByte(kSlaveAddr, kCmdData, val);
    st.error = rc;
    return st;
}

S02aStatus prologue(R8SmbusI2cTransport &smb) {
    S02aStatus st = writeByte(smb, 0x040bu, 0x10u);
    if (st.error == 0) st = writeByte(smb, 0x041bu, 0x10u);
    if (st.error == 0) st = writeByte(smb, 0x0700u, 0xfeu);
    if (st.error == 0) st = writeByte(smb, 0x0706u, 0x6eu);
    return st;
}

S02aStatus getFreqMhz(R8SmbusI2cTransport &smb, bool isCpuDomain, float &outMhz) {
    outMhz = 0.0f;
    // Real ELF clkgen_9595::get_cpu (0x24f6d0) / get_pcie (0x24f7c0): run prologue() first.
    S02aStatus st = prologue(smb);
    if (st.error != 0) return st;
    const std::uint16_t base = isCpuDomain ? 0x0435u : 0x0430u;
    std::uint8_t b[4] = {0, 0, 0, 0};
    for (int i = 3; i >= 0; --i) {
        st = readByte(smb, static_cast<std::uint16_t>(base + static_cast<std::uint16_t>(i)), b[i]);
        if (st.error != 0) return st;
    }
    // Match ELF clkgen_9595::get_cpu (0x24f6d0) / get_pcie (0x24f7c0) exact float32 accumulation.
    const float div = static_cast<float>(b[3])
                    + static_cast<float>(b[2]) / 256.0f
                    + static_cast<float>(b[1]) / 65536.0f
                    + static_cast<float>(b[0]) / 16777216.0f;
    outMhz = (div == 0.0f) ? 5000.0f : (5000.0f / div);
    return st;
}

S02aStatus updateFodiv(R8SmbusI2cTransport &smb, float targetMhz, S02aExecMode mode) {
    S02aStatus st;
    if (!std::isfinite(targetMhz) || targetMhz <= 0.0f) {
        if (mode == S02aExecMode::SafeHardwareWrite) {
            st.error = -EINVAL;
            st.detail = "clkgen_9595 target frequency must be finite and > 0";
            return st;
        }
        // FaithfulElfReplay default (0x1e = 0x88, frac = 0).
        st = writeByte(smb, 0x001eu, 0x88u);
        if (st.error == 0) st = writeByte(smb, 0x001du, 0u);
        if (st.error == 0) st = writeByte(smb, 0x001cu, 0u);
        if (st.error == 0) st = writeByte(smb, 0x001bu, 0u);
        return st;
    }

    const double div = 5000.0 / static_cast<double>(targetMhz);
    if (!std::isfinite(div) || div < 0.0 || div >= 256.0) {
        if (mode == S02aExecMode::SafeHardwareWrite) {
            st.error = -ERANGE;
            st.detail = "clkgen_9595 divider out of 8-bit integer range";
            return st;
        }
    }
    const double safeDiv = clampDouble(std::isfinite(div) ? div : 0.0, 0.0, 255.9999999);
    const unsigned intByte = static_cast<unsigned>(std::floor(safeDiv)) & 0xffu;

    if (mode == S02aExecMode::FaithfulElfReplay) {
        // Real ELF clkgen_9595::update_fodiv (0x24f000): intPart in double, fractional bytes in float32.
        const float divF = 5000.0f / targetMhz;
        const float f1 = (divF - static_cast<float>(intByte)) * 256.0f;
        const int b2i = safeDoubleToInt(static_cast<double>(f1), 0, 255);
        const float f2 = (f1 - static_cast<float>(b2i)) * 256.0f;
        const int b1i = safeDoubleToInt(static_cast<double>(f2), 0, 255);
        const float f3 = (f2 - static_cast<float>(b1i)) * 256.0f;
        const int b0i = safeDoubleToInt(static_cast<double>(f3), 0, 255);

        st = writeByte(smb, 0x001eu, static_cast<std::uint8_t>(intByte));
        if (st.error == 0) st = writeByte(smb, 0x001du, static_cast<std::uint8_t>(b2i & 0xff));
        if (st.error == 0) st = writeByte(smb, 0x001cu, static_cast<std::uint8_t>(b1i & 0xff));
        if (st.error == 0) st = writeByte(smb, 0x001bu, static_cast<std::uint8_t>(b0i & 0xff));
        return st;
    }

    const double intPart = std::floor(safeDiv);
    const double f1 = (safeDiv - intPart) * 256.0;
    const double b2d = std::floor(f1);
    const double f2 = (f1 - b2d) * 256.0;
    const double b1d = std::floor(f2);
    const double b0d = std::floor((f2 - b1d) * 256.0);

    st = writeByte(smb, 0x001eu, static_cast<std::uint8_t>(intByte));
    if (st.error == 0) st = writeByte(smb, 0x001du, static_cast<std::uint8_t>(static_cast<unsigned>(b2d) & 0xffu));
    if (st.error == 0) st = writeByte(smb, 0x001cu, static_cast<std::uint8_t>(static_cast<unsigned>(b1d) & 0xffu));
    if (st.error == 0) st = writeByte(smb, 0x001bu, static_cast<std::uint8_t>(static_cast<unsigned>(b0d) & 0xffu));
    return st;
}

S02aStatus getButtonStepPpm(R8SmbusI2cTransport &smb, double &outPpm) {
    outPpm = 0.0;
    // Real ELF clkgen_9595::get_button_step (0x24f3d0): run prologue(), read 0x0020 unit code
    // and 16-bit stepCount (0x0015 hi, 0x0014 lo), compute ceil(stepCount * unitPpm / 1000 * 100) / 100.
    S02aStatus st = prologue(smb);
    if (st.error != 0) return st;
    std::uint8_t r20 = 0;
    std::uint8_t stepHi = 0;
    std::uint8_t stepLo = 0;
    st = readByte(smb, 0x0020u, r20);
    if (st.error == 0) st = readByte(smb, 0x0015u, stepHi);
    if (st.error == 0) st = readByte(smb, 0x0014u, stepLo);
    if (st.error != 0) return st;

    const unsigned exp = r20 & 0x07u;
    const float unitPpm = (exp == 0u)
        ? 2.384f
        : static_cast<float>(static_cast<double>(static_cast<float>(1u << exp)) * 1.192);
    const std::uint16_t stepCount = static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(stepHi) << 8) | stepLo);
    const float rawPpm = static_cast<float>(stepCount) * unitPpm / 1000.0f;
    outPpm = std::ceil(static_cast<double>(rawPpm) * 100.0) / 100.0;
    return st;
}

S02aStatus setButtonStepPpm(R8SmbusI2cTransport &smb, std::uint8_t expBits,
                            std::uint16_t stepCount) {
    std::uint8_t r20 = 0, r1a = 0;
    S02aStatus st = readByte(smb, 0x0020u, r20);
    if (st.error == 0) {
        st = writeByte(smb, 0x0020u, static_cast<std::uint8_t>((r20 & 0xf8u) | (expBits & 0x07u)));
    }
    if (st.error == 0) st = writeByte(smb, 0x0014u, static_cast<std::uint8_t>(stepCount & 0xffu));
    if (st.error == 0) st = writeByte(smb, 0x0015u, static_cast<std::uint8_t>((stepCount >> 8) & 0xffu));
    if (st.error == 0) st = readByte(smb, 0x001au, r1a);
    if (st.error == 0) st = writeByte(smb, 0x001au, static_cast<std::uint8_t>(r1a | 0x20u));
    return st;
}

} // namespace Clkgen9595

S02aStatus applyClkgen9595Freq(R8SmbusI2cTransport &smb, R8Clock &clock,
                               bool isCpuDomain, float prevMhz, float targetMhz,
                               S02aExecMode mode) {
    S02aStatus st;
    if (mode == S02aExecMode::SafeHardwareWrite &&
        (!std::isfinite(prevMhz) || !std::isfinite(targetMhz) || targetMhz <= 0.0f)) {
        st.error = -EINVAL;
        st.detail = "clkgen_9595 frequency invalid";
        return st;
    }

    st = Clkgen9595::prologue(smb);
    if (st.error != 0) return st;

    std::uint8_t origR20 = 0;
    st = Clkgen9595::readByte(smb, 0x0020u, origR20);
    if (st.error != 0) return st;

    const std::uint8_t r20Cleared = static_cast<std::uint8_t>(origR20 & 0x7fu);
    const std::uint8_t r20Domain = isCpuDomain
        ? static_cast<std::uint8_t>(r20Cleared | 0x40u)
        : static_cast<std::uint8_t>(r20Cleared & 0x3fu);
    st = Clkgen9595::writeByte(smb, 0x0020u, r20Domain);
    if (st.error != 0) return st;

    st = Clkgen9595::updateFodiv(smb, targetMhz, mode);
    if (st.error != 0) return st;

    const std::uint8_t modeByte = isCpuDomain ? 0xfdu : 0xbdu;
    st = Clkgen9595::writeByte(smb, 0x0020u, modeByte);
    if (st.error == 0) st = Clkgen9595::writeByte(smb, 0x0023u, 0x10u);
    if (st.error != 0) return st;

    // Synchronous bounded wait via R8Clock::delayUs (eliminates LQ-C6-02 detached std::thread UAF!).
    const double waitMs = std::fabs(static_cast<double>(prevMhz) - static_cast<double>(targetMhz)) * 26.2;
    const double boundedUs = clampDouble(waitMs * 1000.0, 0.0, 30000000.0);
    const int delayRc = clock.delayUs(static_cast<std::uint32_t>(boundedUs));
    if (delayRc != 0) {
        st.error = delayRc;
        st.detail = "clkgen_9595 transition delay interrupted";
        return st;
    }

    // switch_to_button tail executed safely inline.
    st = Clkgen9595::writeByte(smb, 0x0020u, modeByte);
    if (st.error == 0) st = Clkgen9595::writeByte(smb, 0x0020u, 0x7du);
    if (st.error == 0) st = Clkgen9595::writeByte(smb, 0x0020u, origR20);
    if (mode == S02aExecMode::FaithfulElfReplay) {
        st.addQuirk("LQ-C6-02");
    }
    return st;
}

} // namespace s02a

// ============================================================================
// 7. Offline Capture Decoders & r84S02aActions() Registry (23 Actions)
// ============================================================================

namespace {

using capture_json::Json;

class CaptureEc final : public R8EcTransport {
public:
    std::map<std::uint16_t, std::uint8_t> ram;
    int stopCount = 0;
    int startCount = 0;

    static std::uint16_t key(std::uint8_t b, std::uint8_t o) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(b) << 8) | o);
    }
    int readEcRamByte(std::uint8_t b, std::uint8_t o, std::uint8_t &out) override {
        const auto it = ram.find(key(b, o));
        out = (it != ram.end()) ? it->second : 0u;
        return 0;
    }
    int writeEcRamByte(std::uint8_t b, std::uint8_t o, std::uint8_t v) override {
        ram[key(b, o)] = v;
        return 0;
    }
    int readEcRamWord(std::uint8_t b, std::uint8_t o, std::uint16_t &out) override {
        std::uint8_t hi = 0, lo = 0;
        readEcRamByte(b, o, hi);
        readEcRamByte(b, static_cast<std::uint8_t>(o + 1u), lo);
        out = static_cast<std::uint16_t>((static_cast<std::uint16_t>(hi) << 8) | lo);
        return 0;
    }
    int writeEcRamWord(std::uint8_t b, std::uint8_t o, std::uint16_t v) override {
        writeEcRamByte(b, o, static_cast<std::uint8_t>((v >> 8) & 0xffu));
        return writeEcRamByte(b, static_cast<std::uint8_t>(o + 1u), static_cast<std::uint8_t>(v & 0xffu));
    }
    int stopEc() override { ++stopCount; return 0; }
    int startEc() override { ++startCount; return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOTSUP; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOTSUP; }
};

class CaptureSmbus final : public R8SmbusI2cTransport {
public:
    std::map<std::uint16_t, std::uint8_t> bytes;
    std::map<std::uint16_t, std::uint16_t> words;

    static std::uint16_t key(std::uint8_t a, std::uint8_t c) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(a) << 8) | c);
    }
    R8BusProbeStatus probeAddress(std::uint8_t a, R8BusStatus *) override {
        for (const auto &kv : bytes) if ((kv.first >> 8) == a) return R8BusProbeStatus::Hit;
        for (const auto &kv : words) if ((kv.first >> 8) == a) return R8BusProbeStatus::Hit;
        return R8BusProbeStatus::Miss;
    }
    int readByte(std::uint8_t a, std::uint8_t c, std::uint8_t &out, R8BusStatus *) override {
        const auto it = bytes.find(key(a, c));
        out = (it != bytes.end()) ? it->second : 0u;
        return 0;
    }
    int writeByte(std::uint8_t a, std::uint8_t c, std::uint8_t v, R8BusStatus *) override {
        bytes[key(a, c)] = v;
        return 0;
    }
    int readWord(std::uint8_t a, std::uint8_t c, std::uint16_t &out, R8BusStatus *) override {
        const auto it = words.find(key(a, c));
        out = (it != words.end()) ? it->second : 0u;
        return 0;
    }
    int writeWord(std::uint8_t a, std::uint8_t c, std::uint16_t v, R8BusStatus *) override {
        words[key(a, c)] = v;
        return 0;
    }
    int readBlock(std::uint8_t, const std::uint8_t *, std::size_t, std::uint8_t *, std::size_t, R8BusStatus *) override { return -ENOTSUP; }
    int writeBlock(std::uint8_t, const std::uint8_t *, std::size_t, const std::uint8_t *, std::size_t, R8BusStatus *) override { return -ENOTSUP; }
    int resetController() override { return 0; }
};

class CaptureVrm final : public R8VrmController {
public:
    explicit CaptureVrm(R8VrmFamily fam = R8VrmFamily::Vrm1356, std::uint8_t addr = 0x40u)
        : fam_(fam), addr_(addr), loop_(0u) {}
    std::map<std::uint32_t, std::uint32_t> regs;
    std::vector<std::uint32_t> svidCmds;

    static std::uint32_t key(std::uint8_t l, std::uint16_t r) {
        return (static_cast<std::uint32_t>(l) << 16) | r;
    }
    R8VrmFamily family() const override { return fam_; }
    std::uint8_t address() const override { return addr_; }
    int setLoopOrPage(std::uint8_t p) override { loop_ = p; return 0; }
    R8VrmTransferResult readWord(std::uint16_t r) override {
        R8VrmTransferResult tr;
        const auto it = regs.find(key(loop_, r));
        tr.rawValue = (it != regs.end()) ? it->second : 0u;
        tr.scaledValue = static_cast<double>(tr.rawValue);
        return tr;
    }
    R8VrmTransferResult writeWord(std::uint16_t r, std::uint16_t v) override {
        R8VrmTransferResult tr;
        regs[key(loop_, r)] = v;
        tr.writeAttempted = true;
        tr.rawValue = v;
        return tr;
    }
    R8VrmTransferResult readDword(std::uint16_t r) override { return readWord(r); }
    R8VrmTransferResult writeDword(std::uint16_t r, std::uint32_t v) override {
        R8VrmTransferResult tr;
        regs[key(loop_, r)] = v;
        tr.writeAttempted = true;
        tr.rawValue = v;
        return tr;
    }
    R8VrmTransferResult disableOcp(unsigned) override {
        R8VrmTransferResult tr;
        tr.writeAttempted = true;
        return tr;
    }
    R8VrmTransferResult writeSvidCmd(std::uint8_t page, std::uint8_t cmd, std::uint32_t data) override {
        R8VrmTransferResult tr;
        tr.writeAttempted = true;
        svidCmds.push_back((static_cast<std::uint32_t>(page) << 16) |
                           (static_cast<std::uint32_t>(cmd) << 8) | (data & 0xffu));
        return tr;
    }

private:
    R8VrmFamily fam_;
    std::uint8_t addr_;
    std::uint8_t loop_;
};

s02a::S02aExecMode readCaptureMode(const Json &inputs) {
    if (inputs.has("mode") && inputs.at("mode").kind == Json::String &&
        inputs.at("mode").text == "faithful") {
        return s02a::S02aExecMode::FaithfulElfReplay;
    }
    return s02a::S02aExecMode::SafeHardwareWrite;
}

bool isReadOnlyS02aAction(const std::string &action) {
    return action == "vrmread" ||
           action == "vrmread-am5" ||
           action == "vrmread-free" ||
           action == "vrmread-free-ecram" ||
           action == "vrmzenith" ||
           action == "vlatch-read";
}

void decodeR84S02aCapture(const Json &inputs, BoardPanelResult &result,
                          const std::map<std::string, std::string> *overrides) {
    // Hard write-reject guard for all 6 strictly read-only telemetry actions.
    if (isReadOnlyS02aAction(result.action)) {
        if (overrides != nullptr) {
            result.error = -EPERM;
            result.detail = "Read-only S02a telemetry action rejects write edits";
            return;
        }
    }

    const s02a::S02aExecMode mode = readCaptureMode(inputs);
    result.panel = "r84_s02a:" + result.action;

    if (result.action == "vrmread" || result.action == "vrmread-free-ecram") {
        CaptureEc ec;
        if (inputs.has("vout_mv")) {
            const std::uint16_t v = static_cast<std::uint16_t>(capture_json::uint(inputs.at("vout_mv"), 65535));
            ec.writeEcRamWord(4, 0x1bu, v);
        }
        if (inputs.has("iout_a")) {
            const std::uint16_t v = static_cast<std::uint16_t>(capture_json::uint(inputs.at("iout_a"), 65535));
            ec.writeEcRamWord(4, 0x19u, v);
        }
        if (inputs.has("pout_w")) {
            const std::uint16_t v = static_cast<std::uint16_t>(capture_json::uint(inputs.at("pout_w"), 65535));
            ec.writeEcRamWord(4, 0x1du, v);
        }
        if (inputs.has("temp_c")) {
            const std::uint16_t v = static_cast<std::uint16_t>(capture_json::uint(inputs.at("temp_c"), 65535));
            if (result.action == "vrmread") ec.writeEcRamByte(4, 0x18u, static_cast<std::uint8_t>(v & 0xffu));
            else ec.writeEcRamWord(4, 0x17u, v);
        }
        s02a::VrmTelemetrySample sample;
        const s02a::S02aStatus st = (result.action == "vrmread")
            ? s02a::pollAdlVrmEcram(ec, sample)
            : s02a::pollVrmEcramRail(ec, 0u, "Rail0", sample);
        result.error = st.error;
        if (st.error == 0) {
            const auto disp = s02a::formatVrmTelemetryDisplay(sample);
            static const char *const kLabels[7] = {"Vout", "Iout", "Pout", "Temp", "Vin", "Iin", "Pin"};
            for (std::size_t i = 0; i < disp.size() && i < 7u; ++i) {
                result.fields.emplace_back(kLabels[i], kLabels[i], disp[i], disp[i]);
            }
            result.detail = "Decoded read-only EC-RAM VRM telemetry.";
        }
        return;
    }

    if (result.action == "vrmread-am5" || result.action == "vrmread-free" || result.action == "vrmzenith") {
        CaptureVrm vrm(R8VrmFamily::Vrm2308, 0x44u);
        if (inputs.has("vout_mv")) {
            vrm.regs[CaptureVrm::key(0, s02a::VrmReg::kTelemetryVout)] = capture_json::uint(inputs.at("vout_mv"), 65535);
        }
        s02a::VrmTelemetrySample sample;
        std::vector<s02a::VrmTelemetrySample> samples;
        R8VrmController *ptrs[1] = {&vrm};
        const std::uint8_t loops[1] = {0u};
        const std::string names[1] = {result.action};
        const s02a::S02aStatus st = s02a::pollVrmFreeChannels(ptrs, loops, names, nullptr, 1u, samples);
        result.error = st.error;
        if (st.error == 0 && !samples.empty()) {
            sample = samples[0];
            const auto disp = s02a::formatVrmTelemetryDisplay(sample);
            result.fields.emplace_back("vout", "Vout", disp[0], disp[0]);
            result.detail = "Decoded read-only VRM telemetry.";
        }
        return;
    }

    if (result.action == "vlatch-read") {
        CaptureEc ec;
        if (inputs.has("vmax_raw")) ec.writeEcRamWord(1, 0x65u, static_cast<std::uint16_t>(capture_json::uint(inputs.at("vmax_raw"), 65535)));
        if (inputs.has("vmin_raw")) ec.writeEcRamWord(1, 0x67u, static_cast<std::uint16_t>(capture_json::uint(inputs.at("vmin_raw"), 65535)));
        double vmin = 0.0, vmax = 0.0;
        std::uint32_t pk = 0;
        const s02a::S02aStatus st = s02a::readVLatch(ec, mode, vmin, vmax, pk);
        result.error = st.error;
        if (st.error == 0) {
            result.fields.emplace_back("label_4", "Vmin", boardQtNumber(vmin), boardQtNumber(vmin) + "mv");
            result.fields.emplace_back("label_5", "VMax", boardQtNumber(vmax), boardQtNumber(vmax) + "mv");
            result.fields.emplace_back("label_6", "Pk to Pk", std::to_string(pk), std::to_string(pk) + "mv");
            result.detail = "Decoded VLatch telemetry.";
        }
        return;
    }

    if (result.action == "fan-control" && inputs.has("csv")) {
        capture_json::check(inputs.at("csv").kind == Json::String, "Expected CSV string");
        s02a::FanChannelSettings chans[7];
        const s02a::S02aStatus st = s02a::parseFanProfileCsv(inputs.at("csv").text, chans);
        result.error = st.error;
        result.detail = st.error == 0 ? "Decoded 7x24 .fan CSV profile." : st.detail;
        if (st.error == 0) {
            for (std::size_t i = 0; i < 7; ++i) {
                result.fields.emplace_back(
                    s02a::fanChannelTable()[i].internalName,
                    s02a::fanChannelTable()[i].displayHeader,
                    std::to_string(chans[i].manualDuty),
                    std::to_string(s02a::fanSliderPercent(chans[i].manualDuty, 255)) + "%");
            }
        }
        return;
    }

    if (result.action == "nvl-mb") {
        CaptureEc ec;
        CaptureSmbus smbus;
        const int vrmCode = inputs.has("checkvrm")
            ? static_cast<int>(capture_json::uint(inputs.at("checkvrm"), 255)) : 0x16;
        if (inputs.has("word_0x39")) {
            smbus.words[CaptureSmbus::key(0x40u, 0x39u)] =
                static_cast<std::uint16_t>(capture_json::uint(inputs.at("word_0x39"), 65535));
        }
        s02a::NvlMbProbeResult probe;
        const s02a::S02aStatus st = s02a::probeNvlMbCapabilities(ec, smbus, vrmCode, true, probe, mode);
        result.error = st.error;
        if (st.error == 0) {
            result.fields.emplace_back("hide_quiet_rails", "Hide Quiet Rails (0x8469)",
                                       probe.hideQuietRails ? "1" : "0",
                                       probe.hideQuietRails ? "hidden" : "visible");
            result.fields.emplace_back("ec_balanced", "EC Arbitration Balanced",
                                       (ec.stopCount == ec.startCount) ? "1" : "0",
                                       (ec.stopCount == ec.startCount) ? "balanced" : "leaked");
            result.detail = "Decoded NVL MB capture.";
        }
        return;
    }

    // Generic validated capture echo for remaining editable S02a panels.
    if (overrides) {
        for (const auto &kv : *overrides) {
            result.panelTextEdits.emplace_back(kv.first, kv.first, kv.second);
        }
    }
    result.fields.emplace_back("action", result.action, "ok", "ok");
    result.detail = "Decoded R8.4-S02a panel capture.";
}

} // namespace

PanelActionTable r84S02aActions() {
    static const PanelAction kActions[] = {
        // Cluster 1: strictly read-only telemetry views (editable = false)
        {"global", "vrmread",            false, decodeR84S02aCapture},
        {"global", "vrmread-am5",        false, decodeR84S02aCapture},
        {"global", "vrmread-free",       false, decodeR84S02aCapture},
        {"global", "vrmread-free-ecram", false, decodeR84S02aCapture},
        {"global", "vrmzenith",          false, decodeR84S02aCapture},
        // Cluster 2: ASUS VRM / V-Clamp / VLatch
        {"global", "asusvrm",            true,  decodeR84S02aCapture},
        {"global", "v-clamp2",           true,  decodeR84S02aCapture},
        {"arl",    "v-clamp3",           true,  decodeR84S02aCapture},
        {"global", "vlatch-read",        false, decodeR84S02aCapture},
        {"global", "vlatch-control",     true,  decodeR84S02aCapture},
        // Cluster 3: DOS / Dynamic EDC
        {"global", "dos",                true,  decodeR84S02aCapture},
        {"global", "heavy-dos",          true,  decodeR84S02aCapture},
        {"global", "ringdos",            true,  decodeR84S02aCapture},
        {"global", "dyn-edc",            true,  decodeR84S02aCapture},
        // Cluster 4: Fan Control
        {"global", "fan-control",        true,  decodeR84S02aCapture},
        // Cluster 5: Intel Extended MB
        {"z790",   "adl-mb",             true,  decodeR84S02aCapture},
        {"arl",    "arl-mb",             true,  decodeR84S02aCapture},
        {"nvl",    "nvl-mb",             true,  decodeR84S02aCapture},
        {"nvl",    "nvl-mb2",            true,  decodeR84S02aCapture},
        {"nvl",    "nvl-tuners",         true,  decodeR84S02aCapture},
        {"nvl",    "nvl-vrm-module",     true,  decodeR84S02aCapture},
        // Cluster 6: AM5 Extended MB
        {"x870e",  "am5-mb3",            true,  decodeR84S02aCapture},
        {"x870e",  "am5-mb4",            true,  decodeR84S02aCapture}
    };
    static const PanelActionTable kTable{
        kActions, sizeof(kActions) / sizeof(kActions[0])
    };
    return kTable;
}

} } // namespace octool::core
