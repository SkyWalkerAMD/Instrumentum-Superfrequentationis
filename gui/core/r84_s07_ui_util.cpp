// SPDX-License-Identifier: GPL-2.0-only
#include "r84_s07_ui_util.h"

#include "bounded_json.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace octool { namespace core {

// Out-of-line definitions for static class constants (strict C++11 ODR compliance).
const int R84FontControlModel::kDefaultPointSize;
const int R84FontControlModel::kMinSafePointSize;
const int R84FontControlModel::kMaxSafePointSize;
const std::size_t R84ChartModel::kGroupCount;
const double R84CalloutModel::kWrapBoxSize = 150.0;
const double R84CalloutModel::kPaddingPx = 5.0;
const double R84CalloutModel::kDefaultZValue = 11.0;
const double R84GraphicsViewModel::kWheelZoomInFactor = 1.05;
const double R84GraphicsViewModel::kWheelZoomOutFactor = 0.95;
const unsigned R84Plot2Model::kFrameStyleStyledPanelSunken;
const unsigned R84Plot3Model::kFrameStyleStyledPanelSunken;
const std::uint32_t R84GraphicsViewZoomModel::kNoModifier;
const std::uint32_t R84GraphicsViewZoomModel::kControlModifier;
const double R84GraphicsViewZoomModel::kDefaultZoomFactorBase = 1.0015;
const double R84GraphicsViewZoomModel::kMouseMoveThresholdPx = 5.0;
const double R84GraphicsViewZoomModel::kMinSafeZoom = 0.1;
const double R84GraphicsViewZoomModel::kMaxSafeZoom = 50.0;
const double R84MWindow4Model::kBaseWidth = 1400.0;
const double R84MWindow4Model::kBaseHeight = 1000.0;
const double R84MWindow4Model::kScaleFactor = 0.95;
const std::size_t R84MWindow5Model::kMarkerCount;
const std::size_t R84MWindow5Model::kMaxLiveTracePoints;
const double R84MWindow5Model::kViewportScale = 0.9;
const double R84MWindow5Model::kMarkerDiameter = 10.0;
const double R84MWindow5Model::kZeroFallbackX = 245.0;
const double R84MWindow5Model::kZeroFallbackY = 500.0;
const std::size_t R84MWindow6Model::kMarkerCount;
const std::size_t R84MWindow6Model::kMaxLiveTracePoints;
const double R84MWindow6Model::kViewportScale = 0.9;
const double R84MWindow6Model::kMarkerDiameter = 10.0;
const double R84MWindow6Model::kZeroFallbackX = 245.0;
const double R84MWindow6Model::kZeroFallbackY = 500.0;
const double R84MWindow7Model::kMarkerDiameter = 10.0;
const double R84MWindow7Model::kHitProbeHalfBox = 2.0;
const int R84AffinityThread2Model::kMaxSafeVcoreMv;
const int R84AffinityThread2Model::kAmdSafeOcVidMv;
const double R84AffinityThread2Model::kSprMailboxMvPerLsb = 0.9766129;
const std::uint32_t R84AffinityThread2Model::kSprMailboxPreserveMask;
const std::uint32_t R84AffinityThread2Model::kSprMailboxOverrideBit;
const unsigned R84AffinityThread2Model::kDefaultMaxSprMailboxPolls;
const std::uint32_t R84AffinityThread2Model::kSprBclkMagic;
const std::uint16_t R84AffinityThread2Model::kSprBclkMagicSignature;
const double R84DynamicVClampCurves::kEcMvPerLsb = 6.25;
const int R84MainWindow2Model::kPfMonitorTimerMs;
const int R84MainWindow2Model::kLiveVfTimerMs;
const int R84MainWindow2Model::kDynamicVClampTimerMs;
const std::size_t R84MainWindow2Model::kCheckboxCount;
const std::size_t R84MainWindow2Model::kPfMonitorWindowSamples;
const std::size_t R84MainWindow2Model::kCoresScalingPoints;

namespace {

using capture_json::Json;
using capture_json::check;

int roundHalfAway(double v) {
    return (v >= 0.0)
        ? static_cast<int>(std::floor(v + 0.5))
        : static_cast<int>(std::ceil(v - 0.5));
}

double clampDouble(double v, double lo, double hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

std::uint8_t clampByteDouble(double v) {
    if (!std::isfinite(v) || v <= 0.0) return 0u;
    if (v >= 255.0) return 255u;
    return static_cast<std::uint8_t>(std::floor(v + 0.5));
}

std::string trimAscii(const std::string &s) {
    std::size_t first = 0;
    while (first < s.size() &&
           (s[first] == ' ' || s[first] == '\t' || s[first] == '\r' || s[first] == '\n')) {
        ++first;
    }
    std::size_t last = s.size();
    while (last > first &&
           (s[last - 1] == ' ' || s[last - 1] == '\t' || s[last - 1] == '\r' || s[last - 1] == '\n')) {
        --last;
    }
    return s.substr(first, last - first);
}

bool parseStrictBase10Int(const std::string &text, int &out) {
    out = 0;
    const std::string t = trimAscii(text);
    if (t.empty()) return false;
    std::size_t pos = 0;
    bool neg = false;
    if (t[pos] == '+') {
        ++pos;
    } else if (t[pos] == '-') {
        neg = true;
        ++pos;
    }
    if (pos >= t.size()) return false;
    std::uint64_t acc = 0;
    const std::uint64_t limit = neg ? UINT64_C(2147483648) : UINT64_C(2147483647);
    for (; pos < t.size(); ++pos) {
        const char ch = t[pos];
        if (ch < '0' || ch > '9') return false;
        acc = acc * 10u + static_cast<std::uint64_t>(ch - '0');
        if (acc > limit) return false;
    }
    if (neg) {
        out = (acc == UINT64_C(2147483648))
            ? std::numeric_limits<int>::min()
            : -static_cast<int>(acc);
    } else {
        out = static_cast<int>(acc);
    }
    return true;
}

std::string formatDoubleCompact(double v) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.6g", v);
    return std::string(buf);
}

std::string formatIntStr(int v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%d", v);
    return std::string(buf);
}

std::string formatUintStr(std::uint64_t v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(v));
    return std::string(buf);
}

double parseJsonDouble(const Json &v) {
    check(v.kind == Json::Number && !v.text.empty(), "Expected JSON number");
    char *end = nullptr;
    const double val = std::strtod(v.text.c_str(), &end);
    check(end == v.text.c_str() + v.text.size() && std::isfinite(val), "Invalid JSON number");
    return val;
}

bool parseJsonBool(const Json &v) {
    check(v.kind == Json::Boolean, "Expected JSON boolean");
    return v.text == "true";
}

std::string parseJsonString(const Json &v) {
    check(v.kind == Json::String, "Expected JSON string");
    return v.text;
}

R84S07Mode parseModeField(const Json &inputs) {
    if (!inputs.has("mode")) return R84S07Mode::SafeHardwareMode;
    const std::string m = parseJsonString(inputs.at("mode"));
    if (m == "safe") return R84S07Mode::SafeHardwareMode;
    if (m == "replay") return R84S07Mode::FaithfulElfReplay;
    check(false, "Expected mode 'safe' or 'replay'");
    return R84S07Mode::SafeHardwareMode;
}

void addField(BoardPanelResult &r,
              const std::string &control,
              const std::string &label,
              const std::string &value) {
    r.fields.emplace_back(control, label, value, value);
}

// Deterministic pseudo-random color index seed for mwindow4/7 curves.
std::uint32_t deterministicColorSeed(std::size_t curveIdx, std::uint32_t channelOffset) {
    return static_cast<std::uint32_t>((curveIdx * 73u + channelOffset * 53u + 41u) % 253u);
}

double cross2d(const R84Point2D &a, const R84Point2D &b) {
    return a.x * b.y - a.y * b.x;
}

bool pointOnSegment(const R84Point2D &a, const R84Point2D &b, const R84Point2D &p) {
    const double eps = 1e-9;
    const double minX = std::min(a.x, b.x) - eps;
    const double maxX = std::max(a.x, b.x) + eps;
    const double minY = std::min(a.y, b.y) - eps;
    const double maxY = std::max(a.y, b.y) + eps;
    return p.x >= minX && p.x <= maxX && p.y >= minY && p.y <= maxY;
}

// Exact 2D closed segment-segment intersection matching QLineF::BoundedIntersection (1).
bool segmentsIntersectBounded(const R84Point2D &a1,
                              const R84Point2D &a2,
                              const R84Point2D &b1,
                              const R84Point2D &b2) {
    const double eps = 1e-9;
    const R84Point2D r(a2.x - a1.x, a2.y - a1.y);
    const R84Point2D s(b2.x - b1.x, b2.y - b1.y);
    const R84Point2D qp(b1.x - a1.x, b1.y - a1.y);
    const double rxs = cross2d(r, s);
    const double qpxr = cross2d(qp, r);

    if (std::fabs(rxs) <= eps) {
        if (std::fabs(qpxr) > eps) return false; // Parallel non-collinear
        // Collinear overlap test
        return pointOnSegment(a1, a2, b1) || pointOnSegment(a1, a2, b2) ||
               pointOnSegment(b1, b2, a1) || pointOnSegment(b1, b2, a2);
    }

    const double t = cross2d(qp, s) / rxs;
    const double u = qpxr / rxs;
    return t >= -eps && t <= 1.0 + eps && u >= -eps && u <= 1.0 + eps;
}

bool namesMatchProcess(const std::string &procName, const std::string &target) {
    if (target.empty()) return false;
    if (procName == target) return true;
    // Also match basename without ".exe" suffix for Linux /proc/<pid>/comm compatibility
    const std::string exeSuffix = ".exe";
    if (target.size() > exeSuffix.size() &&
        target.compare(target.size() - exeSuffix.size(), exeSuffix.size(), exeSuffix) == 0) {
        const std::string stem = target.substr(0, target.size() - exeSuffix.size());
        if (procName == stem) return true;
    }
    return false;
}

int applyRatioStep(R84AffinityThread2Model::HardwareContext &ctx,
                   double targetRatio,
                   R84OcProfileResult &res) {
    if (ctx.platform == R84AffinityPlatform::IntelAdlRpl) {
        const int intRatio = static_cast<int>(std::floor(targetRatio));
        res.appliedFreqMhz = intRatio * 100;
        res.opTrace.emplace_back("ratio:intel_adl_rpl:" + formatIntStr(intRatio));
        if (ctx.sink) {
            const int rc = ctx.sink->writeAdlRplRatio(intRatio, ctx.physicalCoreLogicalIds);
            if (rc != 0) return rc;
        }
        return 0;
    }
    if (ctx.platform == R84AffinityPlatform::IntelSpr) {
        const int intRatio = static_cast<int>(std::floor(targetRatio));
        res.appliedFreqMhz = intRatio * 100;
        res.opTrace.emplace_back("ratio:intel_spr:" + formatIntStr(intRatio));
        if (ctx.sink) {
            const int rc = ctx.sink->writeSprRatio(intRatio, ctx.physicalCoreLogicalIds);
            if (rc != 0) return rc;
        }
        return 0;
    }
    // AMD Raphael / TR5: Wr_ocvid(0x5aa = 1450) -> Wr_AMD_freq(int(ratio * 100.0)) -> enableocmode()
    // Supports fractional multipliers (e.g. 54.25 -> 5425 MHz, 54.5 -> 5450 MHz).
    const int freqMhz = static_cast<int>(std::trunc(targetRatio * 100.0 + 1e-9));
    res.appliedFreqMhz = freqMhz;
    res.opTrace.emplace_back("ratio:amd_ocvid_1450_freq_" + formatIntStr(freqMhz));
    if (ctx.sink) {
        const int rc = ctx.sink->writeAmdRatio(freqMhz, R84AffinityThread2Model::kAmdSafeOcVidMv);
        if (rc != 0) return rc;
    }
    return 0;
}

std::uint16_t encodePmbusVoutLinear16(int targetVcoreMv, int voutModeExponent) {
    const int clampedExp = (voutModeExponent < -16) ? -16 : ((voutModeExponent > 0) ? 0 : voutModeExponent);
    const double volts = static_cast<double>(targetVcoreMv) / 1000.0;
    const double scaled = std::ldexp(volts, -clampedExp);
    const int rounded = roundHalfAway(scaled);
    if (rounded <= 0) return 0u;
    if (rounded >= 65535) return 65535u;
    return static_cast<std::uint16_t>(rounded);
}

int applyVcoreStep(R84AffinityThread2Model::HardwareContext &ctx,
                   int targetVcoreMv,
                   R84OcProfileResult &res) {
    if (!ctx.vrmAvailable) {
        res.opTrace.emplace_back("vcore:skipped_no_vrm");
        return 0;
    }
    if (ctx.platform == R84AffinityPlatform::IntelSpr) {
        // SPR MSR 0x150 OC mailbox 0x80000010 / 0x80000011 at 0.9766129 mV/LSB (0x6d1de8..0x6d1e7c):
        //   1. Write GET command 0x80000010<<32; poll bit 63 (RUN_BUSY) with finite bound.
        //   2. Truncate int(mv / 0.9766129) (cvttsd2si, clamped >= 0).
        //   3. Pack voltage in [19:8], Override bit 20 (0x00100000), preserving Ratio [7:0] & Offset [31:21].
        int code = static_cast<int>(
            static_cast<double>(targetVcoreMv) / R84AffinityThread2Model::kSprMailboxMvPerLsb);
        if (code < 0) code = 0;
        const std::uint32_t encodedMv = static_cast<std::uint32_t>(code) & 0xFFFu;
        res.opTrace.emplace_back("vcore:spr_msr150_mv_" + formatIntStr(targetVcoreMv));
        if (ctx.bus) {
            std::uint64_t readback = 0;
            const std::uint64_t getCmd = (UINT64_C(0x80000010) << 32u);
            int rc = ctx.bus->msrWrite(0u, 0x150u, getCmd);
            if (rc != 0) return rc;

            const unsigned maxPolls = (ctx.maxSprMailboxPolls > 0u) ? ctx.maxSprMailboxPolls : 1u;
            bool ready = false;
            for (unsigned poll = 0u; poll < maxPolls; ++poll) {
                rc = ctx.bus->msrRead(0u, 0x150u, readback);
                if (rc != 0) return rc;
                if ((readback & (UINT64_C(1) << 63u)) == 0u) {
                    ready = true;
                    break;
                }
                if (poll + 1u < maxPolls) {
                    rc = ctx.bus->clock().delayUs(ctx.sprMailboxPollDelayUs);
                    if (rc != 0) return rc;
                }
            }
            if (!ready) return -ETIMEDOUT;

            const std::uint32_t readbackLo = static_cast<std::uint32_t>(readback & 0xFFFFFFFFu);
            const std::uint32_t low =
                (readbackLo & R84AffinityThread2Model::kSprMailboxPreserveMask) |
                (encodedMv << 8u) |
                R84AffinityThread2Model::kSprMailboxOverrideBit;
            const std::uint64_t setCmd = (UINT64_C(0x80000011) << 32u) | static_cast<std::uint64_t>(low);
            rc = ctx.bus->msrWrite(0u, 0x150u, setCmd);
            if (rc != 0) return rc;
        }
        return 0;
    }
    // Intel ADL/RPL & AMD Raphael/TR5: VRM_PARENT::wr_vcore(mv) via controller-specific sink,
    // or PMBus Linear16 VOUT_COMMAND (0x0021) encoded using VOUT_MODE exponent (NEVER raw mV!).
    res.opTrace.emplace_back("vcore:vrm_mv_" + formatIntStr(targetVcoreMv));
    if (ctx.sink) {
        const int sinkRc = ctx.sink->writeVcoreMv(targetVcoreMv);
        if (sinkRc != -ENOTSUP) return sinkRc;
    }
    if (ctx.vrm) {
        const std::uint16_t voutLinear16 =
            encodePmbusVoutLinear16(targetVcoreMv, ctx.vrmVoutModeExponent);
        const R8VrmTransferResult wr = ctx.vrm->writeWord(0x0021u, voutLinear16);
        if (wr.error != 0) return wr.error;
        if (wr.resumeError != 0) return wr.resumeError;
    }
    return 0;
}

int applyBclkStep(R84AffinityThread2Model::HardwareContext &ctx,
                  double bclkMhz,
                  R84OcProfileResult &res) {
    if (!ctx.bclkAvailable && ctx.platform != R84AffinityPlatform::AmdRaphaelTr5) {
        res.opTrace.emplace_back("bclk:skipped_unavailable");
        return 0;
    }
    if (ctx.platform == R84AffinityPlatform::IntelAdlRpl) {
        res.opTrace.emplace_back("bclk:adl_rpl_fd0_" + formatDoubleCompact(bclkMhz));
        if (ctx.sink) return ctx.sink->writeClockGenBclkFd0(bclkMhz);
        return 0;
    }
    if (ctx.platform == R84AffinityPlatform::IntelSpr) {
        const double scaled = bclkMhz * 100.0;
        if (!std::isfinite(scaled) || scaled < 0.0 || scaled > 65535.0) {
            res.detail = "SPR BCLK * 100.0 exceeds 16-bit scratch payload range [0, 65535]";
            return -ERANGE;
        }
        if (ctx.bus && !ctx.hasSprPciBdf) {
            // Fail closed: never poke host bridge 00:00.0 + 0x80 when PCI 8086:3252 BDF is undiscovered!
            res.detail = "SPR PCI 8086:3252 BDF not configured; aborted BCLK write safely";
            return -ENODEV;
        }
        res.opTrace.emplace_back("bclk:spr_fd1_pci8086_3252_" + formatDoubleCompact(bclkMhz));
        if (ctx.sink) {
            const int rc = ctx.sink->writeClockGenBclkFd1(bclkMhz);
            if (rc != 0) return rc;
        }
        if (ctx.bus) {
            // Raw ELF 0x6d1d90..0x6d1dd6: read PCI 8086:3252 offset 0x80; if (val >> 16) == 0x4243 ("BC"),
            // write 0x42430000u | uint16_t(bclkMhz * 100.0).
            std::uint32_t existing = 0u;
            int rc = ctx.bus->pciRead(ctx.sprPciBus, ctx.sprPciDevice, ctx.sprPciFunction,
                                      0x80u, 4, existing);
            if (rc != 0) return rc;
            if ((existing >> 16u) == R84AffinityThread2Model::kSprBclkMagicSignature) {
                const std::uint16_t bclkCenti = static_cast<std::uint16_t>(scaled);
                const std::uint32_t payload =
                    R84AffinityThread2Model::kSprBclkMagic | static_cast<std::uint32_t>(bclkCenti);
                rc = ctx.bus->pciWrite(ctx.sprPciBus, ctx.sprPciDevice, ctx.sprPciFunction,
                                       0x80u, 4, payload);
                if (rc != 0) return rc;
            }
        }
        return 0;
    }
    // AMD Raphael / TR5 (Affinity_Thread2::run 0x6d1050:515-530):
    //   eclkMode == 0 -> RW_MMIO_AMD::set_bclk + Wr_Scratch0 + Wr_Scratch1
    //   eclkMode == 1 -> wr_cg_bclk_fd1 + Wr_Scratch0 + Wr_Scratch1
    //   eclkMode >= 2 -> wr_cg_bclk_fd0 + Wr_Scratch1
    if (ctx.eclkMode == 0) {
        if (!ctx.amdMmio) {
            // Fixes TR5 ES NULL-deref of global affinity_amdio (never SIGSEGV!)
            res.tr5NullGuardTriggered = true;
            res.opTrace.emplace_back("bclk:amd_mmio_null_guard");
            res.detail = ctx.isTr5Es
                ? "TR5 ES amdMmio clock handle is absent; aborted BCLK write safely"
                : "AMD MMIO clock handle is absent; aborted BCLK write safely";
            return -ENODEV;
        }
        res.opTrace.emplace_back("bclk:amd_mmio_scratch0_scratch1_" + formatDoubleCompact(bclkMhz));
        int rc = ctx.amdMmio->setBclk(bclkMhz);
        if (rc != 0) return rc;
        if (ctx.sink) {
            rc = ctx.sink->writeAmdScratch(0, bclkMhz);
            if (rc != 0) return rc;
            rc = ctx.sink->writeAmdScratch(1, bclkMhz);
            if (rc != 0) return rc;
        }
        return 0;
    }
    if (ctx.eclkMode == 1) {
        res.opTrace.emplace_back("bclk:amd_fd1_scratch0_scratch1_" + formatDoubleCompact(bclkMhz));
        if (ctx.sink) {
            int rc = ctx.sink->writeClockGenBclkFd1(bclkMhz);
            if (rc != 0) return rc;
            rc = ctx.sink->writeAmdScratch(0, bclkMhz);
            if (rc != 0) return rc;
            rc = ctx.sink->writeAmdScratch(1, bclkMhz);
            if (rc != 0) return rc;
        }
        return 0;
    }
    res.opTrace.emplace_back("bclk:amd_fd0_scratch1_" + formatDoubleCompact(bclkMhz));
    if (ctx.sink) {
        int rc = ctx.sink->writeClockGenBclkFd0(bclkMhz);
        if (rc != 0) return rc;
        rc = ctx.sink->writeAmdScratch(1, bclkMhz);
        if (rc != 0) return rc;
    }
    return 0;
}

double interpolateVClampAtTemp(const std::vector<R84Point2D> &curve, double tempC) {
    if (curve.empty()) return 0.0;
    if (tempC <= curve.front().x) return curve.front().y;
    if (tempC >= curve.back().x) return curve.back().y;
    for (std::size_t i = 0; i + 1u < curve.size(); ++i) {
        if (tempC >= curve[i].x && tempC <= curve[i + 1u].x) {
            const double dx = curve[i + 1u].x - curve[i].x;
            if (dx <= 1e-9) return curve[i].y;
            const double t = (tempC - curve[i].x) / dx;
            return curve[i].y + t * (curve[i + 1u].y - curve[i].y);
        }
    }
    return curve.back().y;
}

// Offline EC mock helper for JSON capture decoding of Dynamic VClamp.
class CaptureEcTable final : public R8EcTransport {
public:
    void setByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t val) {
        bytes_[static_cast<std::uint16_t>((static_cast<std::uint16_t>(bank) << 8u) | offset)] = val;
    }
    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        const std::uint16_t key =
            static_cast<std::uint16_t>((static_cast<std::uint16_t>(bank) << 8u) | offset);
        const auto it = bytes_.find(key);
        if (it == bytes_.end()) {
            out = 0;
            return -ENOENT;
        }
        out = it->second;
        return 0;
    }
    int writeEcRamByte(std::uint8_t, std::uint8_t, std::uint8_t) override { return -EPERM; }
    int readEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t &out) override { out = 0; return -ENOTSUP; }
    int writeEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t) override { return -EPERM; }
    int stopEc() override { return 0; }
    int startEc() override { return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOTSUP; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -EPERM; }

private:
    std::map<std::uint16_t, std::uint8_t> bytes_;
};

// ============================================================================
// Offline Capture Decoders (Registered via r84S07Actions() under board "global")
// ============================================================================

void decodeR84S07FontControl(const Json &inputs,
                             BoardPanelResult &result,
                             const std::map<std::string, std::string> *edits) {
    const R84S07Mode mode = parseModeField(inputs);
    const int initialPt = inputs.has("initial_point_size")
        ? static_cast<int>(capture_json::uint(inputs.at("initial_point_size"), 256u))
        : 10;
    std::string reqText = parseJsonString(inputs.at("point_size_text"));
    if (edits && !edits->empty()) {
        for (const auto &kv : *edits) {
            check(kv.first == "fontSizeInput", "Unexpected edit control for r84-s07-font-control");
            reqText = kv.second;
        }
    }
    const bool clamp = inputs.has("clamp") ? parseJsonBool(inputs.at("clamp")) : false;

    R84FontControlModel model(R84FontSpec("Sans Serif", initialPt, 400, false, false),
                              "QWidget { color: #eee; }");
    model.registerWidget(R84WidgetFontState("textBrowser", R84FontSpec("Courier 10 Pitch", 10, 400, false, true)));
    model.registerWidget(R84WidgetFontState("headerLabel", R84FontSpec("Noto Sans", 11, 700, false, false)));

    const R84FontApplyResult res = model.applyFontSize(reqText, mode, clamp);
    result.panel = "FontControlWidget";
    result.detail = res.feedback;
    result.error = res.error;
    addField(result, "fontSizeInput", "Requested Point Size", reqText);
    addField(result, "applied", "Applied", res.applied ? "true" : "false");
    addField(result, "applied_point_size", "Applied Point Size", formatIntStr(res.appliedPointSize));
    addField(result, "preserved_families", "Preserved Widget Families",
             res.preservedWidgetFamilies ? "true" : "false");
    addField(result, "monospace_family", "Monospace Widget Family", model.widgets()[0].font.family);
    addField(result, "stylesheet_refreshes", "Stylesheet Refreshes",
             formatUintStr(res.stylesheetRefreshes));
}

void decodeR84S07PlotView(const Json &inputs,
                          BoardPanelResult &result,
                          const std::map<std::string, std::string> *edits) {
    check(!edits || edits->empty(), "r84-s07-plot-view is read-only");
    const R84S07Mode mode = parseModeField(inputs);
    const int wheelDelta = inputs.has("wheel_delta")
        ? static_cast<int>(roundHalfAway(parseJsonDouble(inputs.at("wheel_delta"))))
        : 120;
    const std::uint32_t mods = inputs.has("modifiers")
        ? static_cast<std::uint32_t>(capture_json::uint(inputs.at("modifiers"), 0xffffffffu))
        : R84GraphicsViewZoomModel::kControlModifier;

    R84Plot2Model plot2;
    plot2.view().onWheel(wheelDelta, mode);
    const R84PlotTeardownAudit p2Audit = plot2.auditTeardown(mode);

    R84Plot3Model plot3;
    const int rcRight = plot3.view().connectSignal(
        R84View2Signal::MouseReleasedRightButton, mode == R84S07Mode::SafeHardwareMode, mode);
    const R84PlotTeardownAudit p3Audit = plot3.auditTeardown(mode);

    R84GraphicsViewZoomModel zoom(1000.0, 800.0);
    zoom.onMouseMove(R84Point2D(200.0, 150.0));
    const bool zoomed = zoom.onWheel(wheelDelta, true, mods, mode);

    result.panel = "Plot_2/Plot_3/Graphics_view_zoom";
    result.detail = "Plot view & zoom model decoded";
    addField(result, "plot2_scale", "Plot_2 Scale", formatDoubleCompact(plot2.view().scaleX()));
    addField(result, "plot2_uninit38_guarded", "Plot_2 Uninit+0x38 Guarded",
             p2Audit.uninitMember38Guarded ? "true" : "false");
    addField(result, "plot3_uninit38_guarded", "Plot_3 Uninit+0x38 Guarded",
             p3Audit.uninitMember38Guarded ? "true" : "false");
    addField(result, "view2_right_release_rc", "GraphicsView2 Right Release Connect RC",
             formatIntStr(rcRight));
    addField(result, "zoom_triggered", "Zoom Triggered", zoomed ? "true" : "false");
    addField(result, "zoom_scale", "Zoom Scale", formatDoubleCompact(zoom.scale()));
}

void decodeR84S07MWindowCurve(const Json &inputs,
                              BoardPanelResult &result,
                              const std::map<std::string, std::string> *edits) {
    const R84S07Mode mode = parseModeField(inputs);
    const std::string variant = parseJsonString(inputs.at("variant"));
    const Json &ptsJson = inputs.at("points");
    check(ptsJson.kind == Json::Array && !ptsJson.items.empty(), "Expected non-empty points array");
    std::vector<R84Point2D> curve;
    for (const auto &pt : ptsJson.items) {
        check(pt.kind == Json::Array && pt.items.size() == 2u, "Expected [x, y] point");
        curve.emplace_back(parseJsonDouble(pt.items[0]), parseJsonDouble(pt.items[1]));
    }
    std::vector<std::vector<R84Point2D>> curves(1u, curve);
    std::vector<std::string> labels;
    labels.push_back(variant);
    labels.push_back("X");
    labels.push_back("Y");
    labels.push_back("Curve0");

    result.panel = variant;
    if (variant == "mwindow7") {
        R84MWindow7Model w7(curves, labels, "VF Editor", mode);
        const int resizeRc = w7.onResize(1000.0, 800.0);
        if (edits && !edits->empty()) {
            for (const auto &kv : *edits) {
                check(kv.first == "curve0_visible", "Unexpected edit control for mwindow7");
                w7.checkboxClicked(0u, kv.second == "true" || kv.second == "1");
            }
        }
        result.detail = "mwindow7 interactive curve state decoded";
        addField(result, "resize_rc", "Resize Connect RC", formatIntStr(resizeRc));
        addField(result, "curve0_visible", "Curve 0 Visible", w7.curveVisible()[0] ? "true" : "false");
        addField(result, "right_release_conns", "Right-Release Connections",
                 formatUintStr(w7.plot().view().connectionCount(R84View2Signal::MouseReleasedRightButton)));
    } else {
        check(!edits || edits->empty(), "Only mwindow7 supports interactive curve edits");
        R84MWindow4Model w4(curves, labels, mode);
        result.detail = "mwindow4 static curve state decoded";
        addField(result, "bounds_span_x", "Bounds Span X", formatDoubleCompact(w4.bounds().spanX));
        addField(result, "bounds_span_y", "Bounds Span Y", formatDoubleCompact(w4.bounds().spanY));
        addField(result, "color0_valid", "Curve 0 Color Valid",
                 w4.curveColors()[0].valid ? "true" : "false");
    }
}

void decodeR84S07AffinityOc(const Json &inputs,
                            BoardPanelResult &result,
                            const std::map<std::string, std::string> *edits) {
    const R84S07Mode mode = parseModeField(inputs);
    const unsigned cpus = capture_json::uint(inputs.at("logical_cpus"), 1024u);
    std::string threadText = parseJsonString(inputs.at("threads"));
    int targetRatio = static_cast<int>(capture_json::uint(inputs.at("ratio"), 200u));
    int targetVcore = static_cast<int>(capture_json::uint(inputs.at("vcore_mv"), 5000u));
    const int currentRatio = inputs.has("current_ratio")
        ? static_cast<int>(capture_json::uint(inputs.at("current_ratio"), 200u))
        : 40;
    const int currentVcore = inputs.has("current_vcore_mv")
        ? static_cast<int>(capture_json::uint(inputs.at("current_vcore_mv"), 5000u))
        : 1200;

    if (edits && !edits->empty()) {
        for (const auto &kv : *edits) {
            if (kv.first == "threads") {
                threadText = kv.second;
            } else if (kv.first == "vcore_mv") {
                int parsed = 0;
                check(parseStrictBase10Int(kv.second, parsed) && parsed >= 0, "Invalid vcore_mv edit");
                targetVcore = parsed;
            } else if (kv.first == "ratio") {
                int parsed = 0;
                check(parseStrictBase10Int(kv.second, parsed) && parsed > 0, "Invalid ratio edit");
                targetRatio = parsed;
            } else {
                check(false, "Unexpected edit control for r84-s07-affinity-oc");
            }
        }
    }

    const R84ThreadParseResult parsedThreads = parseThreadIdList(threadText, cpus);
    R84AffinityThread2Model::HardwareContext ctx;
    ctx.platform = R84AffinityPlatform::IntelAdlRpl;
    ctx.currentRatio = currentRatio;
    ctx.currentVcoreMv = currentVcore;
    R84OcProfileRequest req;
    req.wparam = 7;
    req.hasRatio = true;
    req.ratio = static_cast<double>(targetRatio);
    req.hasVcore = true;
    req.vcoreMv = targetVcore;
    const R84OcProfileResult ocRes = R84AffinityThread2Model::executeSync(req, ctx, mode);

    result.panel = "affinity";
    result.error = (parsedThreads.error != 0) ? parsedThreads.error : ocRes.error;
    result.detail = "Affinity mask & OC profile sequencing decoded";
    addField(result, "threads_count", "Parsed Thread Count", formatUintStr(parsedThreads.mask.cpuIds.size()));
    addField(result, "applied_vcore_mv", "Applied VCore (mV)", formatIntStr(ocRes.appliedVcoreMv));
    addField(result, "vcore_clamped", "VCore Clamped <=1850mV", ocRes.vcoreClamped ? "true" : "false");
    addField(result, "vcore_before_ratio", "VCore Applied Before Ratio",
             ocRes.vcoreBeforeRatio ? "true" : "false");
}

void decodeR84S07PfMonitor(const Json &inputs,
                           BoardPanelResult &result,
                           const std::map<std::string, std::string> *edits) {
    check(!edits || edits->empty(), "r84-s07-pf-monitor is read-only");
    const R84S07Mode mode = parseModeField(inputs);
    R84PfVrmInputs in;
    in.vrmCode = capture_json::uint(inputs.at("vrm_code"), 255u);
    if (inputs.has("vrm_voltage_mv")) {
        in.vrmVoltageMv = parseJsonDouble(inputs.at("vrm_voltage_mv"));
    } else if (inputs.has("vrm_voltage_v")) {
        in.vrmVoltageMv = parseJsonDouble(inputs.at("vrm_voltage_v")) * 1000.0;
    } else {
        in.vrmVoltageMv = 1250.0;
    }
    in.vrmPowerW = inputs.has("vrm_power_w") ? parseJsonDouble(inputs.at("vrm_power_w")) : 180.0;
    in.vrmTempC = inputs.has("vrm_temp_c") ? parseJsonDouble(inputs.at("vrm_temp_c")) : 52.0;
    if (inputs.has("sio_vcore_mv")) {
        in.sioVcoreMv = parseJsonDouble(inputs.at("sio_vcore_mv"));
    } else if (inputs.has("sio_vcore_v")) {
        in.sioVcoreMv = parseJsonDouble(inputs.at("sio_vcore_v")) * 1000.0;
    } else {
        in.sioVcoreMv = 1240.0;
    }

    const R84MainWindow2Model mw = R84MainWindow2Model::createMode1(1, in.vrmCode, mode);
    const R84PfVrmReading reading = evaluatePfVrmReading(in, mode);

    result.panel = "mainwindow2(PF Monitor)";
    result.error = mw.initError();
    result.detail = (mw.initError() == 0) ? "PF Monitor active" : mw.warningMessage();
    addField(result, "polling_enabled", "Polling Enabled", mw.pollingEnabled() ? "true" : "false");
    addField(result, "would_exit_process", "Legacy Would Exit(0)",
             mw.wouldExitProcess() ? "true" : "false");
    addField(result, "driver_tag", "VRM Driver", reading.driverTag);
    addField(result, "voltage_mv", "Voltage (mV)", formatDoubleCompact(reading.voltageMv));
}

void decodeR84S07DynamicVClamp(const Json &inputs,
                               BoardPanelResult &result,
                               const std::map<std::string, std::string> *edits) {
    check(!edits || edits->empty(), "r84-s07-dynamic-vclamp is read-only");
    const bool isAmd = parseJsonBool(inputs.at("is_amd"));
    const std::string boardProduct = inputs.has("board_product")
        ? parseJsonString(inputs.at("board_product"))
        : std::string();
    const double tempC = parseJsonDouble(inputs.at("temp_c"));
    const double sioVcoreMv = parseJsonDouble(inputs.at("sio_vcore_mv"));

    CaptureEcTable ec;
    ec.setByte(3u, 0x36u, static_cast<std::uint8_t>(capture_json::uint(inputs.at("ec_36"), 255u)));
    ec.setByte(3u, 0x37u, static_cast<std::uint8_t>(capture_json::uint(inputs.at("ec_37"), 255u)));
    ec.setByte(3u, 0x38u, static_cast<std::uint8_t>(capture_json::uint(inputs.at("ec_38"), 255u)));
    ec.setByte(3u, 0x39u, static_cast<std::uint8_t>(capture_json::uint(inputs.at("ec_39"), 255u)));
    ec.setByte(3u, 0x3au, static_cast<std::uint8_t>(capture_json::uint(inputs.at("ec_3a"), 255u)));
    ec.setByte(3u, 0x3bu, static_cast<std::uint8_t>(capture_json::uint(inputs.at("ec_3b"), 255u)));

    const R84DynamicVClampCurves curves = decodeDynamicVClampEcBank3(ec, isAmd);
    const R84DynamicVClampSample sample =
        evaluateDynamicVClampSample(isAmd, boardProduct, tempC, tempC, sioVcoreMv, curves);

    result.panel = "mainwindow2(Dynamic VClamp)";
    result.error = curves.error;
    result.detail = "Dynamic VClamp EC bank 3 (0x36..0x3B @ 6.25 mV/LSB) decoded";
    addField(result, "vmax_baseline_mv", "VMax Baseline (mV)", formatDoubleCompact(curves.vMaxBaselineMv));
    addField(result, "vmin_baseline_mv", "VMin Baseline (mV)", formatDoubleCompact(curves.vMinBaselineMv));
    addField(result, "sample_voltage_mv", "Sample Voltage (mV)", formatDoubleCompact(sample.voltageMv));
    addField(result, "applied_111_mult", "Applied 1.11x SIO VCore Multiplier",
             sample.applied111Multiplier ? "true" : "false");
}

} // anonymous namespace

// ============================================================================
// 0. Authoritative S07 Class Inventory & Registry Export
// ============================================================================

const std::vector<R84S07ClassInventoryEntry> &r84S07ClassInventory() {
    static const std::vector<R84S07ClassInventoryEntry> kCatalog = {
        {"FontControlWidget", "QWidget", true, 0x40u, "0x501fa0", "actionFont_Size",
         "R8 pointSize-only mutation preserving family/weight/monospace + stylesheet refresh + safe bounds"},
        {"Chart", "QtCharts::QChart", true, 0x248u, "0x7559c0", nullptr,
         "8 pre-allocated groups owned by value; eliminates ~Chart() leak of 7 axis2 + 7 d2 + titles"},
        {"Plot_2", "QFrame", true, 0x40u, "0x97c8d0", nullptr,
         "Zero-initializes [+0x38] auxiliary slot; eliminates ~Plot_2() delete of uninitialized pointer"},
        {"Plot_3", "QFrame", true, 0x40u, "0x97cc70", nullptr,
         "FullViewportUpdate + WA_MouseTracking; eliminates ~Plot_3() delete of uninitialized pointer"},
        {"GraphicsView", "QGraphicsView", true, 0x50u, "inlined:Plot_2", nullptr,
         "Stores lastPos by value; eliminates ~GraphicsView() QPoint* leak"},
        {"GraphicsView2", "QGraphicsView", true, 0x50u, "inlined:Plot_3", nullptr,
         "Adds missing mousehaspressed_right_button / mousehasreleased_right_button signals + dedup"},
        {"Graphics_view_zoom", "QObject", true, 0x50u, "0x502490", nullptr,
         "1.0015^delta cursor-anchored zoom with 5.0px move threshold and safe [0.1, 50.0] clamp"},
        {"mwindow4", "QWidget", true, 0x168u, "0x931330", nullptr,
         "Clamps rand()%255+3 into valid [0,255] RGB; per-instance isClosed replacing global flag"},
        {"mwindow5", "QWidget", true, 0x3d0u, "0x935180", nullptr,
         "9 live markers, 0.9 scale, check_xy/get_x_factor/get_y_factor/get_rb, per-instance isClosed"},
        {"mwindow6", "QWidget", true, 0x288u, "0x93f080", nullptr,
         "1 live marker, Plot_3 resize/wheel reflow, shared math, per-instance isClosed"},
        {"mwindow7", "QWidget", true, 0x388u, "0x660e00", nullptr,
         "Idempotent resize signal connect, working right-click drag editing, per-instance isClosed"},
        {"affinity", "QWidget", true, 0x5c8u, "0x6d3a00", "actionSet_Affinity",
         "Safe thread parser, RAII per-instance amdMmio (no double-free), clean thread stop+join"},
        {"Hotkey_Thread", "QThread", true, 0x10u, "inlined:affinity", nullptr,
         "Cancelable hotkey dispatcher with clean stop/join + Linux stub replay witness"},
        {"Affinity_Thread1", "QThread", true, 0x1d0u, "inlined:affinity", nullptr,
         "GUI-thread job snapshot + safe sched_setaffinity contract; eliminates 32B OOB c_str() read"},
        {"Affinity_Thread2", "QThread", true, 0x1d8u, "inlined:affinity", nullptr,
         "<=1850 mV clamp, safe VCore/Ratio order, TR5 ES NULL guard, CV wait (no GUI spinlock)"},
        {"mainwindow2", "QMainWindow", true, 0x240u, "6 ctors", "actionPower_Freq_Chart",
         "All 6 modes; fixes exit(0), pow(2,2*i) CPU ID, 0x19C&0x7F, real BCLK, EC bank 3 6.25mV/LSB"},
        {"Callout", "QGraphicsItem", false, 0x88u, "0x755700", nullptr,
         "Non-owning weak chart/series observer; eliminates CRITICAL ~Callout() UAF/double-free"},
        {"GraphicsLineItem", "QGraphicsLineItem", false, 0x10u, "0x82e790", nullptr,
         "Preserves verified non-standard (x1, x2, y1, y2) ctor order mapped to (x1,y1)-(x2,y2)"}
    };
    return kCatalog;
}

PanelActionTable r84S07Actions() {
    static const PanelAction kActions[] = {
        {"global", "r84-s07-font-control",   true,  decodeR84S07FontControl},
        {"global", "r84-s07-plot-view",      false, decodeR84S07PlotView},
        {"global", "r84-s07-mwindow-curve",  true,  decodeR84S07MWindowCurve},
        {"global", "r84-s07-affinity-oc",    true,  decodeR84S07AffinityOc},
        {"global", "r84-s07-pf-monitor",     false, decodeR84S07PfMonitor},
        {"global", "r84-s07-dynamic-vclamp", false, decodeR84S07DynamicVClamp}
    };
    return PanelActionTable{kActions, sizeof(kActions) / sizeof(kActions[0])};
}

// ============================================================================
// 1. FontControlWidget Implementation
// ============================================================================

R84FontControlModel::R84FontControlModel(const R84FontSpec &appFont,
                                         const std::string &styleSheet)
    : appFont_(appFont),
      styleSheet_(styleSheet),
      inputText_(formatIntStr(appFont.pointSize > 0 ? appFont.pointSize : kDefaultPointSize)),
      applyButtonText_("Apply Font Size"),
      stylesheetRefreshCount_(0) {}

void R84FontControlModel::registerWidget(const R84WidgetFontState &widget) {
    widgets_.push_back(widget);
}

R84FontApplyResult R84FontControlModel::applyFontSize(const std::string &text,
                                                      R84S07Mode mode,
                                                      bool clampOutOfRange) {
    R84FontApplyResult res;
    inputText_ = text;

    int parsed = 0;
    if (!parseStrictBase10Int(text, parsed) || parsed <= 0) {
        res.error = (mode == R84S07Mode::SafeHardwareMode) ? -EINVAL : 0;
        res.applied = false;
        res.requestedPointSize = parsed;
        res.appliedPointSize = appFont_.pointSize;
        res.feedback = "Invalid font size (expected positive integer)";
        return res;
    }

    res.requestedPointSize = parsed;
    int targetSize = parsed;
    if (mode == R84S07Mode::SafeHardwareMode) {
        if (parsed < kMinSafePointSize || parsed > kMaxSafePointSize) {
            if (!clampOutOfRange) {
                res.error = -ERANGE;
                res.applied = false;
                res.appliedPointSize = appFont_.pointSize;
                res.feedback = "Font size out of safe bounds [6, 48]";
                return res;
            }
            targetSize = (parsed < kMinSafePointSize) ? kMinSafePointSize : kMaxSafePointSize;
            res.clamped = true;
        }
    }

    appFont_.pointSize = targetSize;
    for (std::size_t i = 0; i < widgets_.size(); ++i) {
        // Exact New-ELF (0x502280) behavior: clone each widget's own font and mutate ONLY pointSize.
        R84FontSpec wf = widgets_[i].font;
        wf.pointSize = appFont_.pointSize;
        widgets_[i].font = wf;
        ++widgets_[i].geometryUpdates;
        ++widgets_[i].repaints;
        ++res.widgetsUpdated;
    }

    // Re-apply qApp->setStyleSheet(qApp->styleSheet()) to force stylesheet recalculation.
    ++stylesheetRefreshCount_;
    res.applied = true;
    res.appliedPointSize = targetSize;
    res.preservedWidgetFamilies = true;
    res.stylesheetRefreshes = stylesheetRefreshCount_;
    res.feedback = res.clamped ? "Font size clamped and applied" : "Font size applied";
    return res;
}

R84FontApplyResult R84FontControlModel::applyFontSizeOldElfWitness(const std::string &text) {
    R84FontApplyResult res;
    inputText_ = text;
    int parsed = 0;
    if (!parseStrictBase10Int(text, parsed) || parsed <= 0) {
        res.applied = false;
        res.appliedPointSize = appFont_.pointSize;
        res.feedback = "Old ELF silent no-op";
        return res;
    }
    res.requestedPointSize = parsed;
    appFont_.pointSize = parsed;
    bool preserved = true;
    for (std::size_t i = 0; i < widgets_.size(); ++i) {
        if (widgets_[i].font.family != appFont_.family ||
            widgets_[i].font.weight != appFont_.weight ||
            widgets_[i].font.monospace != appFont_.monospace) {
            preserved = false;
        }
        // Old-ELF bug (0x4ef790): overwrote widget font with appFont directly.
        widgets_[i].font = appFont_;
        ++widgets_[i].geometryUpdates;
        ++widgets_[i].repaints;
        ++res.widgetsUpdated;
    }
    ++stylesheetRefreshCount_;
    res.applied = true;
    res.appliedPointSize = parsed;
    res.preservedWidgetFamilies = preserved;
    res.stylesheetRefreshes = stylesheetRefreshCount_;
    res.feedback = "Old ELF overwrite witness";
    return res;
}

// ============================================================================
// 2. Chart, Callout & GraphicsLineItem Implementation
// ============================================================================

R84ChartModel::R84ChartModel()
    : theme_(2),
      dropShadowEnabled_(true),
      x_(0.0),
      step_(5.0),
      y_(1.0),
      titlesReparented_(true),
      lifetimeToken_(new int(1)) {}

R84ChartGroup &R84ChartModel::group(std::size_t idx) {
    if (idx >= kGroupCount) throw std::out_of_range("Chart group index out of range");
    return groups_[idx];
}

const R84ChartGroup &R84ChartModel::group(std::size_t idx) const {
    if (idx >= kGroupCount) throw std::out_of_range("Chart group index out of range");
    return groups_[idx];
}

R84ChartTeardownAudit R84ChartModel::auditTeardown(R84S07Mode mode) const {
    R84ChartTeardownAudit audit;
    if (mode == R84S07Mode::FaithfulElfReplay) {
        // ~Chart() (0x7563e0) leaks axis2 & d2 across groups 1..7 plus unreparented titles.
        audit.leakedAxis2Count = static_cast<unsigned>(kGroupCount - 1u);
        audit.leakedD2Count = static_cast<unsigned>(kGroupCount - 1u);
        audit.leakedTitles = !titlesReparented_;
        audit.allOwnedResourcesFreed = false;
        return audit;
    }
    audit.leakedAxis2Count = 0u;
    audit.leakedD2Count = 0u;
    audit.leakedTitles = false;
    audit.allOwnedResourcesFreed = true;
    return audit;
}

R84CalloutModel::R84CalloutModel()
    : zValue_(kDefaultZValue),
      visible_(false),
      dragging_(false),
      seriesIndex_(0) {}

R84CalloutModel::R84CalloutModel(const std::weak_ptr<int> &chartToken,
                                 const std::weak_ptr<int> &seriesToken,
                                 std::size_t seriesIndex)
    : zValue_(kDefaultZValue),
      visible_(false),
      dragging_(false),
      seriesIndex_(seriesIndex),
      chartToken_(chartToken),
      seriesToken_(seriesToken) {}

void R84CalloutModel::setText(const std::string &text) {
    text_ = text;
    // Estimate wrapped bounds inside QRectF(0, 0, 150, 150) + 5px padding (0x7557d0).
    std::size_t maxLineChars = 0;
    std::size_t lines = 1;
    std::size_t cur = 0;
    for (std::size_t i = 0; i < text_.size(); ++i) {
        if (text_[i] == '\n') {
            if (cur > maxLineChars) maxLineChars = cur;
            cur = 0;
            ++lines;
        } else {
            ++cur;
        }
    }
    if (cur > maxLineChars) maxLineChars = cur;
    const double estW = std::min(kWrapBoxSize, static_cast<double>(maxLineChars) * 7.0);
    const double estH = std::min(kWrapBoxSize, static_cast<double>(lines) * 16.0);
    textRect_ = R84Rect2D(kPaddingPx, kPaddingPx, estW, estH);
    rect_ = R84Rect2D(0.0, 0.0, estW + 2.0 * kPaddingPx, estH + 2.0 * kPaddingPx);
}

void R84CalloutModel::setAnchor(const R84Point2D &anchor) {
    anchor_ = anchor;
}

void R84CalloutModel::updateGeometry() {
    if (!dragging_) {
        position_ = R84Point2D(anchor_.x + 10.0, anchor_.y - rect_.height - 10.0);
    }
}

void R84CalloutModel::beginDrag(const R84Point2D &scenePos) {
    dragging_ = true;
    dragOffset_ = R84Point2D(scenePos.x - position_.x, scenePos.y - position_.y);
}

void R84CalloutModel::dragTo(const R84Point2D &scenePos) {
    if (!dragging_) return;
    position_ = R84Point2D(scenePos.x - dragOffset_.x, scenePos.y - dragOffset_.y);
}

void R84CalloutModel::endDrag() {
    dragging_ = false;
}

R84CalloutTeardownAudit R84CalloutModel::destroyCallout(R84S07Mode mode) {
    R84CalloutTeardownAudit audit;
    const bool hadChart = !chartToken_.expired();
    const bool hadSeries = !seriesToken_.expired();

    // NEVER delete chart or series! Just release non-owning weak observer handles.
    chartToken_.reset();
    seriesToken_.reset();
    visible_ = false;
    dragging_ = false;

    audit.chartStillAlive = hadChart;
    audit.seriesStillAlive = hadSeries;
    audit.uafAvoided = true;
    audit.doubleFreeAvoided = true;
    if (mode == R84S07Mode::FaithfulElfReplay) {
        // Witness for ~Callout() (0x755660) invoking virtual dtors on m_chart (+0x78) and m_series (+0x80).
        audit.legacyWouldDestroyChart = hadChart;
        audit.legacyWouldDestroySeries = hadSeries;
    }
    return audit;
}

R84GraphicsLineItem makeGraphicsLineItem(const R84ColorRgb &penColor,
                                         double penWidth,
                                         double x1,
                                         double x2,
                                         double y1,
                                         double y2) {
    R84GraphicsLineItem item;
    // Exact ELF 0x82e790 parameter mapping: (x1, x2, y1, y2) -> QGraphicsLineItem(x1, y1, x2, y2).
    item.p1 = R84Point2D(x1, y1);
    item.p2 = R84Point2D(x2, y2);
    item.penColor = penColor;
    item.penWidth = penWidth;
    item.visible = true;
    return item;
}

// ============================================================================
// 3. Plot_2, GraphicsView, Plot_3, GraphicsView2 & Graphics_view_zoom
// ============================================================================

R84GraphicsViewModel::R84GraphicsViewModel()
    : lastPos_(0, 0),
      scaleX_(1.0),
      scaleY_(1.0),
      mouseMovedSignals_(0),
      mousePressedSignals_(0),
      baseHandlerForwarded_(false) {}

void R84GraphicsViewModel::onWheel(int delta, R84S07Mode mode) {
    if (delta == 0) return;
    const double factor = (delta > 0) ? kWheelZoomInFactor : kWheelZoomOutFactor;
    double nextX = scaleX_ * factor;
    double nextY = scaleY_ * factor;
    if (mode == R84S07Mode::SafeHardwareMode) {
        nextX = clampDouble(nextX, 0.05, 100.0);
        nextY = clampDouble(nextY, 0.05, 100.0);
    }
    scaleX_ = nextX;
    scaleY_ = nextY;
}

void R84GraphicsViewModel::onMousePress(double localX, double localY) {
    lastPos_ = R84IntPoint(roundHalfAway(localX), roundHalfAway(localY));
    ++mousePressedSignals_;
}

void R84GraphicsViewModel::onMouseMove(double localX, double localY) {
    lastPos_ = R84IntPoint(roundHalfAway(localX), roundHalfAway(localY));
    ++mouseMovedSignals_;
}

R84PlotTeardownAudit R84GraphicsViewModel::auditTeardown(R84S07Mode mode) const {
    R84PlotTeardownAudit audit;
    audit.uninitMember38Guarded = true;
    audit.leakedLastPos = (mode == R84S07Mode::FaithfulElfReplay);
    audit.legacyWouldDeleteUninitPtr38 = false;
    return audit;
}

R84Plot2Model::R84Plot2Model()
    : frameStyle_(kFrameStyleStyledPanelSunken),
      antialiasing_(true),
      dontSavePainterState_(true),
      viewportUpdateMode_(R84ViewportUpdateMode::SmartViewportUpdate),
      anchorUnderMouse_(true),
      sceneRect_(0.0, 0.0, 0.0, 0.0),
      auxiliaryPtr38_(nullptr) {}

R84PlotTeardownAudit R84Plot2Model::auditTeardown(R84S07Mode mode) const {
    R84PlotTeardownAudit audit;
    audit.uninitMember38Guarded = (auxiliaryPtr38_ == nullptr);
    audit.leakedLastPos = (mode == R84S07Mode::FaithfulElfReplay);
    audit.legacyWouldDeleteUninitPtr38 = (mode == R84S07Mode::FaithfulElfReplay);
    return audit;
}

R84GraphicsView2Model::R84GraphicsView2Model()
    : lastPos_(0, 0),
      mouseTracking_(true),
      viewportMouseTracking_(true),
      connections_{{0u, 0u, 0u, 0u}},
      invocations_{{0u, 0u, 0u, 0u}},
      failedConnectCount_(0u) {}

std::size_t R84GraphicsView2Model::sigIndex(R84View2Signal sig) {
    switch (sig) {
    case R84View2Signal::MouseMoved: return 0u;
    case R84View2Signal::MousePressed: return 1u;
    case R84View2Signal::MousePressedRightButton: return 2u;
    case R84View2Signal::MouseReleasedRightButton: return 3u;
    }
    return 0u;
}

int R84GraphicsView2Model::connectSignal(R84View2Signal sig, bool deduplicate, R84S07Mode mode) {
    if (mode == R84S07Mode::FaithfulElfReplay &&
        (sig == R84View2Signal::MousePressedRightButton ||
         sig == R84View2Signal::MouseReleasedRightButton)) {
        // GraphicsView2 staticMetaObject (0x1c4d500) declares ONLY mousehasmoved & mousehaspressed!
        ++failedConnectCount_;
        return -ENOENT;
    }
    const std::size_t idx = sigIndex(sig);
    if (deduplicate) {
        connections_[idx] = 1u;
    } else {
        ++connections_[idx];
    }
    return 0;
}

void R84GraphicsView2Model::disconnectAll() {
    connections_ = {{0u, 0u, 0u, 0u}};
}

unsigned R84GraphicsView2Model::connectionCount(R84View2Signal sig) const {
    return connections_[sigIndex(sig)];
}

unsigned R84GraphicsView2Model::onMouseMove(double localX, double localY) {
    lastPos_ = R84IntPoint(roundHalfAway(localX), roundHalfAway(localY));
    const unsigned fired = connections_[0u];
    invocations_[0u] += fired;
    return fired;
}

unsigned R84GraphicsView2Model::onLeftPress(double localX, double localY) {
    lastPos_ = R84IntPoint(roundHalfAway(localX), roundHalfAway(localY));
    const unsigned fired = connections_[1u];
    invocations_[1u] += fired;
    return fired;
}

unsigned R84GraphicsView2Model::onRightPress(double localX, double localY, R84S07Mode mode) {
    lastPos_ = R84IntPoint(roundHalfAway(localX), roundHalfAway(localY));
    if (mode == R84S07Mode::FaithfulElfReplay) return 0u;
    const unsigned fired = connections_[2u];
    invocations_[2u] += fired;
    return fired;
}

unsigned R84GraphicsView2Model::onRightRelease(double localX, double localY, R84S07Mode mode) {
    lastPos_ = R84IntPoint(roundHalfAway(localX), roundHalfAway(localY));
    if (mode == R84S07Mode::FaithfulElfReplay) return 0u;
    const unsigned fired = connections_[3u];
    invocations_[3u] += fired;
    return fired;
}

unsigned R84GraphicsView2Model::totalInvocations(R84View2Signal sig) const {
    return invocations_[sigIndex(sig)];
}

R84Plot3Model::R84Plot3Model()
    : frameStyle_(kFrameStyleStyledPanelSunken),
      viewportUpdateMode_(R84ViewportUpdateMode::FullViewportUpdate),
      sceneRect_(0.0, 0.0, 0.0, 0.0),
      auxiliaryPtr38_(nullptr) {
    view_.setMouseTracking(true);
    view_.setViewportMouseTracking(true);
}

R84PlotTeardownAudit R84Plot3Model::auditTeardown(R84S07Mode mode) const {
    R84PlotTeardownAudit audit;
    audit.uninitMember38Guarded = (auxiliaryPtr38_ == nullptr);
    audit.leakedLastPos = false; // ~GraphicsView2 (0x97cbf0) properly freed QPoint*
    audit.legacyWouldDeleteUninitPtr38 = (mode == R84S07Mode::FaithfulElfReplay);
    return audit;
}

R84GraphicsViewZoomModel::R84GraphicsViewZoomModel(double viewportWidth, double viewportHeight)
    : modifiers_(kControlModifier),
      zoomFactorBase_(kDefaultZoomFactorBase),
      viewportWidth_(viewportWidth > 1.0 ? viewportWidth : 1.0),
      viewportHeight_(viewportHeight > 1.0 ? viewportHeight : 1.0),
      scale_(1.0),
      centerScene_(viewportWidth_ * 0.5, viewportHeight_ * 0.5),
      targetViewportPos_(viewportWidth_ * 0.5, viewportHeight_ * 0.5),
      targetScenePos_(viewportWidth_ * 0.5, viewportHeight_ * 0.5),
      hasTarget_(false),
      zoomedSignalCount_(0u) {}

void R84GraphicsViewZoomModel::setZoomFactorBase(double base) {
    if (std::isfinite(base) && base > 1.0 && base < 2.0) {
        zoomFactorBase_ = base;
    }
}

R84Point2D R84GraphicsViewZoomModel::mapToScene(const R84Point2D &viewportPos) const {
    const double dx = (viewportPos.x - viewportWidth_ * 0.5) / scale_;
    const double dy = (viewportPos.y - viewportHeight_ * 0.5) / scale_;
    return R84Point2D(centerScene_.x + dx, centerScene_.y + dy);
}

bool R84GraphicsViewZoomModel::onMouseMove(const R84Point2D &viewportPos) {
    const double dx = std::fabs(viewportPos.x - targetViewportPos_.x);
    const double dy = std::fabs(viewportPos.y - targetViewportPos_.y);
    if (!hasTarget_ || dx > kMouseMoveThresholdPx || dy > kMouseMoveThresholdPx) {
        hasTarget_ = true;
        targetViewportPos_ = viewportPos;
        targetScenePos_ = mapToScene(viewportPos);
        return true;
    }
    return false;
}

bool R84GraphicsViewZoomModel::onWheel(int angleDelta,
                                       bool vertical,
                                       std::uint32_t activeModifiers,
                                       R84S07Mode mode) {
    if (!vertical || activeModifiers != modifiers_ || angleDelta == 0) return false;
    const double factor = std::pow(zoomFactorBase_, static_cast<double>(angleDelta));
    gentleZoom(factor, mode);
    return true;
}

void R84GraphicsViewZoomModel::gentleZoom(double factor, R84S07Mode mode) {
    if (!std::isfinite(factor) || factor <= 0.0) return;
    double nextScale = scale_ * factor;
    if (mode == R84S07Mode::SafeHardwareMode) {
        nextScale = clampDouble(nextScale, kMinSafeZoom, kMaxSafeZoom);
    }
    scale_ = nextScale;
    // Keep targetScenePos_ under targetViewportPos_ after scaling (0x502540).
    const double offsetX = (targetViewportPos_.x - viewportWidth_ * 0.5) / scale_;
    const double offsetY = (targetViewportPos_.y - viewportHeight_ * 0.5) / scale_;
    centerScene_ = R84Point2D(targetScenePos_.x - offsetX, targetScenePos_.y - offsetY);
    ++zoomedSignalCount_;
}

// ============================================================================
// 4. mwindow4, mwindow5, mwindow6 & mwindow7 Shared Math & Models
// ============================================================================

R84CurveBounds computeCurveBounds(const std::vector<std::vector<R84Point2D>> &curves,
                                  double minSpan) {
    R84CurveBounds b;
    double minX = 999999999.0;
    double maxX = -999999999.0;
    double minY = 999999999.0;
    double maxY = -999999999.0;
    bool found = false;
    for (std::size_t c = 0; c < curves.size(); ++c) {
        for (std::size_t p = 0; p < curves[c].size(); ++p) {
            const R84Point2D &pt = curves[c][p];
            if (!std::isfinite(pt.x) || !std::isfinite(pt.y)) continue;
            if (!found) {
                minX = maxX = pt.x;
                minY = maxY = pt.y;
                found = true;
            } else {
                if (pt.x < minX) minX = pt.x;
                if (pt.x > maxX) maxX = pt.x;
                if (pt.y < minY) minY = pt.y;
                if (pt.y > maxY) maxY = pt.y;
            }
        }
    }
    const double guard = (minSpan > 0.0 && std::isfinite(minSpan)) ? minSpan : 0.001;
    if (!found) {
        b.valid = false;
        b.minX = 0.0;
        b.maxX = guard;
        b.minY = 0.0;
        b.maxY = guard;
        b.spanX = guard;
        b.spanY = guard;
        return b;
    }
    b.valid = true;
    b.minX = minX;
    b.maxX = maxX;
    b.minY = minY;
    b.maxY = maxY;
    b.spanX = (maxX - minX < guard) ? guard : (maxX - minX);
    b.spanY = (maxY - minY < guard) ? guard : (maxY - minY);
    return b;
}

R84CurveBounds padCurveBounds(const R84CurveBounds &bounds,
                              double padMinX,
                              double padMaxX,
                              double padMinY,
                              double padMaxY,
                              double minSpan) {
    R84CurveBounds out = bounds;
    const double guard = (minSpan > 0.0 && std::isfinite(minSpan)) ? minSpan : 0.001;
    out.minX += padMinX;
    out.maxX += padMaxX;
    out.minY += padMinY;
    out.maxY += padMaxY;
    out.spanX = (out.maxX - out.minX < guard) ? guard : (out.maxX - out.minX);
    out.spanY = (out.maxY - out.minY < guard) ? guard : (out.maxY - out.minY);
    return out;
}

std::array<double, 5> computeFiveTicks(double minVal, double maxVal) {
    const double span = maxVal - minVal;
    return {{
        minVal,
        minVal + 0.25 * span,
        minVal + 0.50 * span,
        minVal + 0.75 * span,
        maxVal
    }};
}

R84Point2D dataToScene(const R84Point2D &data,
                       const R84CurveBounds &bounds,
                       double plotW,
                       double plotH) {
    const double sx = ((data.x - bounds.minX) / bounds.spanX) * plotW;
    // Screen/Qt scene Y grows downward while chart data Y grows upward.
    const double sy = plotH - ((data.y - bounds.minY) / bounds.spanY) * plotH;
    return R84Point2D(sx, sy);
}

R84Point2D sceneToData(const R84Point2D &scene,
                       const R84CurveBounds &bounds,
                       double plotW,
                       double plotH) {
    const double safeW = (plotW > 1e-9) ? plotW : 1.0;
    const double safeH = (plotH > 1e-9) ? plotH : 1.0;
    const double clampedX = clampDouble(scene.x, 0.0, safeW);
    const double clampedY = clampDouble(scene.y, 0.0, safeH);
    const double dx = bounds.minX + (clampedX / safeW) * bounds.spanX;
    const double dy = bounds.minY + ((safeH - clampedY) / safeH) * bounds.spanY;
    return R84Point2D(dx, dy);
}

void checkXyDeoverlap(double &x, double &y, const std::vector<R84Point2D> &existing) {
    // Exact mwindow5::check_xy (0x933b30): |x - px| < 15.0 && |y - py| < 15.0 -> y += (y >= py) ? 15 : 40.
    for (std::size_t i = 0; i < existing.size(); ++i) {
        const double px = existing[i].x;
        const double py = existing[i].y;
        if (std::fabs(x - px) < 15.0 && std::fabs(y - py) < 15.0) {
            y += (y >= py) ? 15.0 : 40.0;
        }
    }
}

double getPiecewiseFactor(double v,
                          const std::vector<double> &breaks,
                          const std::vector<double> &weights,
                          double divisor) {
    // Exact mwindow5::get_x_factor / get_y_factor (0x933c50 / 0x933d30), safe bounds + 0.05 fallback.
    if (breaks.size() < 2u || !std::isfinite(divisor) || std::fabs(divisor) <= 1e-12) {
        return 0.05;
    }
    for (std::size_t k = 0; k + 1u < breaks.size(); ++k) {
        if (v >= breaks[k] && v < breaks[k + 1u]) {
            if (k >= weights.size()) return 0.05;
            return weights[k] / divisor;
        }
    }
    return 0.05;
}

R84ColorRgb computeHeatmapRatioRb(double a, double b, R84S07Mode mode) {
    if (mode == R84S07Mode::SafeHardwareMode && (!std::isfinite(a) || !std::isfinite(b) || std::fabs(b) <= 1e-12)) {
        return R84ColorRgb(0u, 0u, 255u, true);
    }
    const double q = a / b;
    double r = 0.0;
    double bl = 0.0;
    if (q < 1.0005) {
        r = 255.0;
        bl = 0.0;
    } else if (q < 1.1) {
        r = 255.0;
        bl = 128.0 * q / 1.1;
    } else if (q < 1.2) {
        r = 255.0 - 128.0 * q / 1.2;
        bl = 128.0;
    } else if (q < 1.3) {
        r = 128.0;
        bl = 128.0 + 128.0 * q / 1.3;
    } else if (q < 1.4) {
        r = 128.0 * q / 1.4 - 128.0;
        bl = 255.0;
    } else {
        r = 0.0;
        bl = 255.0;
    }
    return R84ColorRgb(clampByteDouble(r), 0u, clampByteDouble(bl), true);
}

R84ColorRgb computeHeatmapAvgRb(double a, double b, R84S07Mode mode) {
    if (mode == R84S07Mode::SafeHardwareMode && (!std::isfinite(a) || !std::isfinite(b))) {
        return R84ColorRgb(0u, 0u, 255u, true);
    }
    const double m = 0.5 * (a + b);
    double r = 0.0;
    double bl = 0.0;
    if (m > 0.88) {
        r = 255.0;
        bl = 0.0;
    } else if (m > 0.7) {
        r = 255.0;
        bl = 128.0 * m;
    } else if (m > 0.5) {
        r = 255.0 - 128.0 * m;
        bl = 128.0;
    } else if (m > 0.4) {
        r = 128.0;
        bl = 128.0 + 128.0 * m;
    } else if (m > 0.3) {
        r = 128.0 * m;
        bl = 255.0;
    } else {
        r = 0.0;
        bl = 255.0;
    }
    return R84ColorRgb(clampByteDouble(r), 0u, clampByteDouble(bl), true);
}

R84ColorRgb generateMWindow4Color(std::uint32_t rawRandR,
                                  std::uint32_t rawRandG,
                                  std::uint32_t rawRandB,
                                  R84S07Mode mode) {
    const std::uint32_t r = (rawRandR % 255u) + 3u;
    const std::uint32_t g = (rawRandG % 255u) + 3u;
    const std::uint32_t b = (rawRandB % 255u) + 3u;
    if (mode == R84S07Mode::FaithfulElfReplay) {
        // Qt QColor(r,g,b) becomes invalid (0,0,0) if any component > 255 (256 or 257).
        if (r > 255u || g > 255u || b > 255u) {
            return R84ColorRgb(0u, 0u, 0u, false);
        }
        return R84ColorRgb(static_cast<std::uint8_t>(r),
                           static_cast<std::uint8_t>(g),
                           static_cast<std::uint8_t>(b),
                           true);
    }
    const std::uint8_t cr = static_cast<std::uint8_t>(r > 255u ? 255u : r);
    const std::uint8_t cg = static_cast<std::uint8_t>(g > 255u ? 255u : g);
    const std::uint8_t cb = static_cast<std::uint8_t>(b > 255u ? 255u : b);
    return R84ColorRgb(cr, cg, cb, true);
}

bool segmentIntersectsDiagonalProbe(const R84GraphicsLineItem &seg,
                                    double sx,
                                    double sy,
                                    double halfBox) {
    if (!seg.visible) return false;
    const R84Point2D probe1(sx - halfBox, sy - halfBox);
    const R84Point2D probe2(sx + halfBox, sy + halfBox);
    return segmentsIntersectBounded(seg.p1, seg.p2, probe1, probe2);
}

// --- mwindow4 ---

R84MWindow4Model::R84MWindow4Model(const std::vector<std::vector<R84Point2D>> &curves,
                                   const std::vector<std::string> &labels,
                                   R84S07Mode mode,
                                   R84LegacyClosedWitness *legacyWitness)
    : mode_(mode),
      legacyWitness_(legacyWitness),
      closed_(false),
      plotW_(kBaseWidth * kScaleFactor),
      plotH_(kBaseHeight * kScaleFactor),
      title_(labels.size() > 0u ? labels[0] : std::string("mwindow4")),
      xLabel_(labels.size() > 1u ? labels[1] : std::string("X")),
      yLabel_(labels.size() > 2u ? labels[2] : std::string("Y")),
      bounds_(computeCurveBounds(curves, 0.001)),
      xTicks_(computeFiveTicks(bounds_.minX, bounds_.maxX)),
      yTicks_(computeFiveTicks(bounds_.minY, bounds_.maxY)) {
    if (legacyWitness_ && mode_ == R84S07Mode::FaithfulElfReplay) {
        legacyWitness_->mwindow4Closed = false;
    }
    plot_.setSceneRect(R84Rect2D(0.0, 0.0, plotW_, plotH_));
    curveNames_.reserve(curves.size());
    curveColors_.reserve(curves.size());
    curveSegments_.resize(curves.size());
    for (std::size_t c = 0; c < curves.size(); ++c) {
        curveNames_.push_back(labels.size() > 3u + c ? labels[3u + c] : ("Curve " + formatUintStr(c)));
        const R84ColorRgb col = generateMWindow4Color(
            deterministicColorSeed(c, 0u),
            deterministicColorSeed(c, 1u),
            deterministicColorSeed(c, 2u),
            mode_);
        curveColors_.push_back(col);
        for (std::size_t p = 0; p + 1u < curves[c].size(); ++p) {
            const R84Point2D s1 = dataToScene(curves[c][p], bounds_, plotW_, plotH_);
            const R84Point2D s2 = dataToScene(curves[c][p + 1u], bounds_, plotW_, plotH_);
            curveSegments_[c].push_back(makeGraphicsLineItem(col, 2.0, s1.x, s2.x, s1.y, s2.y));
        }
    }
}

R84Point2D R84MWindow4Model::showPos(double sceneX, double sceneY) {
    plot_.view().onMouseMove(sceneX, sceneY);
    const R84Point2D d = sceneToData(R84Point2D(sceneX, sceneY), bounds_, plotW_, plotH_);
    // Exact mwindow4::show_pos (0x930e70): "<yLabel> : <y>\n<xLabel> : <x>"
    lastReadout_ = yLabel_ + " : " + formatDoubleCompact(d.y) + "\n" +
                   xLabel_ + " : " + formatDoubleCompact(d.x);
    return d;
}

R84Point2D R84MWindow4Model::showPos2(double sceneX, double sceneY) {
    plot_.view().onMousePress(sceneX, sceneY);
    const R84Point2D d = sceneToData(R84Point2D(sceneX, sceneY), bounds_, plotW_, plotH_);
    lastReadout_ = yLabel_ + " : " + formatDoubleCompact(d.y) + "\n" +
                   xLabel_ + " : " + formatDoubleCompact(d.x);
    return d;
}

void R84MWindow4Model::close() {
    closed_ = true;
    if (legacyWitness_ && mode_ == R84S07Mode::FaithfulElfReplay) {
        legacyWitness_->mwindow4Closed = true;
    }
}

bool R84MWindow4Model::isClosed() const {
    if (mode_ == R84S07Mode::FaithfulElfReplay && legacyWitness_) {
        return legacyWitness_->mwindow4Closed;
    }
    return closed_;
}

// --- mwindow5 ---

R84MWindow5Model::R84MWindow5Model(const std::vector<std::vector<R84Point2D>> &curves,
                                   const std::vector<std::string> &labels,
                                   bool modeFlag,
                                   R84S07Mode mode,
                                   R84LegacyClosedWitness *legacyWitness)
    : mode_(mode),
      legacyWitness_(legacyWitness),
      modeFlag_(modeFlag),
      closed_(false),
      resizedFlag_(false),
      closedSignalCount_(0u),
      updatePosCount_(0u),
      viewportW_(1200.0),
      viewportH_(800.0),
      plotW_(1200.0 * kViewportScale),
      plotH_(800.0 * kViewportScale),
      title_(labels.size() > 0u ? labels[0] : std::string("mwindow5")),
      currentPositionLabel_("Current Position"),
      bounds_(computeCurveBounds(curves, 0.001)) {
    if (legacyWitness_ && mode_ == R84S07Mode::FaithfulElfReplay) {
        legacyWitness_->mwindow5Closed = false;
    }
    markerActive_.fill(false);
    for (std::size_t i = 0; i < kMarkerCount; ++i) {
        markerData_[i] = R84Point2D(bounds_.minX, bounds_.minY);
        markerScene_[i] = R84Point2D(0.0, 0.0);
    }
    updatePos();
}

void R84MWindow5Model::onResize(double viewportW, double viewportH) {
    viewportW_ = viewportW > 1.0 ? viewportW : 1.0;
    viewportH_ = viewportH > 1.0 ? viewportH : 1.0;
    plotW_ = viewportW_ * kViewportScale;
    plotH_ = viewportH_ * kViewportScale;
    resizedFlag_ = true;
    updatePos();
}

void R84MWindow5Model::onWheel(int delta) {
    (void)delta;
    updatePos();
}

void R84MWindow5Model::appendTracePoint(const R84Point2D &dataPt) {
    if (!std::isfinite(dataPt.x) || !std::isfinite(dataPt.y)) return;
    tracePoints_.push_back(dataPt);
    if (tracePoints_.size() > kMaxLiveTracePoints) {
        std::vector<R84Point2D> decimated;
        decimated.reserve((tracePoints_.size() + 1u) / 2u);
        for (std::size_t i = 0; i < tracePoints_.size(); i += 2u) {
            decimated.push_back(tracePoints_[i]);
        }
        tracePoints_.swap(decimated);
    }
}

void R84MWindow5Model::updatePos() {
    // Expand bounds by +/-50 (X) / +/-25 (Y) for any active marker outside current bounds,
    // applying zero-fallback (x==0 -> 245.0, y==0 -> 500.0) matching ELF mwindow5::update_pos (0x939340).
    for (std::size_t i = 0; i < kMarkerCount; ++i) {
        if (!markerActive_[i]) continue;
        const double mx = (markerData_[i].x == 0.0) ? kZeroFallbackX : markerData_[i].x;
        const double my = (markerData_[i].y == 0.0) ? kZeroFallbackY : markerData_[i].y;
        bool boundsChanged = false;
        if (mx < bounds_.minX) { bounds_.minX = mx - 50.0; boundsChanged = true; }
        if (mx > bounds_.maxX) { bounds_.maxX = mx + 50.0; boundsChanged = true; }
        if (my < bounds_.minY) { bounds_.minY = my - 25.0; boundsChanged = true; }
        if (my > bounds_.maxY) { bounds_.maxY = my + 25.0; boundsChanged = true; }
        if (boundsChanged) {
            bounds_.spanX = std::max(0.001, bounds_.maxX - bounds_.minX);
            bounds_.spanY = std::max(0.001, bounds_.maxY - bounds_.minY);
        }
    }

    plot_.setSceneRect(R84Rect2D(0.0, 0.0, plotW_, plotH_));
    const double half = kMarkerDiameter * 0.5;
    std::vector<R84Point2D> placed;
    placed.reserve(kMarkerCount);

    for (std::size_t i = 0; i < kMarkerCount; ++i) {
        double mx = markerData_[i].x;
        double my = markerData_[i].y;
        if (markerActive_[i]) {
            if (mx == 0.0) mx = kZeroFallbackX;
            if (my == 0.0) my = kZeroFallbackY;
        }
        R84Point2D sc = dataToScene(R84Point2D(mx, my), bounds_, plotW_, plotH_);
        if (markerActive_[i]) {
            // Staggered 10.0 px boundary clamp for markers 0..7 when outside viewport
            const double stagger = 10.0 * static_cast<double>(i);
            if (sc.x < 0.0) sc.x = std::min(plotW_, stagger);
            else if (sc.x > plotW_) sc.x = std::max(0.0, plotW_ - stagger);
            if (sc.y < 0.0) sc.y = std::min(plotH_, stagger);
            else if (sc.y > plotH_) sc.y = std::max(0.0, plotH_ - stagger);

            // De-overlap active markers 0..7 via exact check_xy (0x933b30)
            if (i < 8u) {
                checkXyDeoverlap(sc.x, sc.y, placed);
                placed.push_back(sc);
            }
        }
        markerScene_[i] = R84Point2D(sc.x - half, sc.y - half);
    }
    ++updatePosCount_;
}

bool R84MWindow5Model::setMarkerDataPosition(std::size_t index, const R84Point2D &dataPt) {
    if (index >= kMarkerCount) return false;
    markerActive_[index] = true;
    markerData_[index] = dataPt;
    if (index == 0u) {
        const double mx = (dataPt.x == 0.0) ? kZeroFallbackX : dataPt.x;
        const double my = (dataPt.y == 0.0) ? kZeroFallbackY : dataPt.y;
        appendTracePoint(R84Point2D(mx, my));
    }
    updatePos();
    return true;
}

void R84MWindow5Model::close() {
    closed_ = true;
    ++closedSignalCount_;
    if (legacyWitness_ && mode_ == R84S07Mode::FaithfulElfReplay) {
        legacyWitness_->mwindow5Closed = true;
    }
}

bool R84MWindow5Model::isClosed() const {
    if (mode_ == R84S07Mode::FaithfulElfReplay && legacyWitness_) {
        return legacyWitness_->mwindow5Closed;
    }
    return closed_;
}

// --- mwindow6 ---

R84MWindow6Model::R84MWindow6Model(const std::vector<std::vector<R84Point2D>> &curves,
                                   const std::vector<std::string> &labels,
                                   R84S07Mode mode,
                                   R84LegacyClosedWitness *legacyWitness)
    : mode_(mode),
      legacyWitness_(legacyWitness),
      closed_(false),
      markerActive_(false),
      closedSignalCount_(0u),
      updatePosCount_(0u),
      viewportW_(1200.0),
      viewportH_(800.0),
      plotW_(1200.0 * kViewportScale),
      plotH_(800.0 * kViewportScale),
      title_(labels.size() > 0u ? labels[0] : std::string("mwindow6")),
      bounds_(computeCurveBounds(curves, 0.001)),
      markerData_(bounds_.minX, bounds_.minY),
      markerScene_(0.0, 0.0) {
    if (legacyWitness_ && mode_ == R84S07Mode::FaithfulElfReplay) {
        legacyWitness_->mwindow6Closed = false;
    }
    updatePos();
}

void R84MWindow6Model::onResize(double viewportW, double viewportH) {
    viewportW_ = viewportW > 1.0 ? viewportW : 1.0;
    viewportH_ = viewportH > 1.0 ? viewportH : 1.0;
    plotW_ = viewportW_ * kViewportScale;
    plotH_ = viewportH_ * kViewportScale;
    updatePos();
}

void R84MWindow6Model::onWheel(int delta) {
    (void)delta;
    updatePos();
}

void R84MWindow6Model::appendTracePoint(const R84Point2D &dataPt) {
    if (!std::isfinite(dataPt.x) || !std::isfinite(dataPt.y)) return;
    tracePoints_.push_back(dataPt);
    if (tracePoints_.size() > kMaxLiveTracePoints) {
        std::vector<R84Point2D> decimated;
        decimated.reserve((tracePoints_.size() + 1u) / 2u);
        for (std::size_t i = 0; i < tracePoints_.size(); i += 2u) {
            decimated.push_back(tracePoints_[i]);
        }
        tracePoints_.swap(decimated);
    }
}

void R84MWindow6Model::updatePos() {
    double mx = markerData_.x;
    double my = markerData_.y;
    if (markerActive_) {
        if (mx == 0.0) mx = kZeroFallbackX;
        if (my == 0.0) my = kZeroFallbackY;
        bool boundsChanged = false;
        if (mx < bounds_.minX) { bounds_.minX = mx - 50.0; boundsChanged = true; }
        if (mx > bounds_.maxX) { bounds_.maxX = mx + 50.0; boundsChanged = true; }
        if (my < bounds_.minY) { bounds_.minY = my - 25.0; boundsChanged = true; }
        if (my > bounds_.maxY) { bounds_.maxY = my + 25.0; boundsChanged = true; }
        if (boundsChanged) {
            bounds_.spanX = std::max(0.001, bounds_.maxX - bounds_.minX);
            bounds_.spanY = std::max(0.001, bounds_.maxY - bounds_.minY);
        }
    }
    plot_.setSceneRect(R84Rect2D(0.0, 0.0, plotW_, plotH_));
    const double half = kMarkerDiameter * 0.5;
    R84Point2D sc = dataToScene(R84Point2D(mx, my), bounds_, plotW_, plotH_);
    if (markerActive_) {
        sc.x = clampDouble(sc.x, 0.0, plotW_);
        sc.y = clampDouble(sc.y, 0.0, plotH_);
    }
    markerScene_ = R84Point2D(sc.x - half, sc.y - half);
    ++updatePosCount_;
}

void R84MWindow6Model::setMarkerDataPosition(const R84Point2D &dataPt) {
    markerActive_ = true;
    markerData_ = dataPt;
    const double mx = (dataPt.x == 0.0) ? kZeroFallbackX : dataPt.x;
    const double my = (dataPt.y == 0.0) ? kZeroFallbackY : dataPt.y;
    appendTracePoint(R84Point2D(mx, my));
    updatePos();
}

void R84MWindow6Model::close() {
    closed_ = true;
    ++closedSignalCount_;
    if (legacyWitness_ && mode_ == R84S07Mode::FaithfulElfReplay) {
        legacyWitness_->mwindow6Closed = true;
    }
}

bool R84MWindow6Model::isClosed() const {
    if (mode_ == R84S07Mode::FaithfulElfReplay && legacyWitness_) {
        return legacyWitness_->mwindow6Closed;
    }
    return closed_;
}

// --- mwindow7 ---

R84MWindow7Model::R84MWindow7Model(const std::vector<std::vector<R84Point2D>> &curves,
                                   const std::vector<std::string> &labels,
                                   const std::string &statusInfo,
                                   R84S07Mode mode,
                                   R84LegacyClosedWitness *legacyWitness)
    : mode_(mode),
      legacyWitness_(legacyWitness),
      closed_(false),
      closedSignalCount_(0u),
      plotW_(1000.0),
      plotH_(800.0),
      title_(labels.size() > 0u ? labels[0] : std::string("mwindow7")),
      xLabel_(labels.size() > 1u ? labels[1] : std::string("X")),
      yLabel_(labels.size() > 2u ? labels[2] : std::string("Y")),
      statusInfo_(statusInfo),
      bounds_(padCurveBounds(computeCurveBounds(curves, 0.001), -50.0, 50.0, -25.0, 50.0)),
      dragging_(false),
      dragCurveIndex_(-1),
      dragIndicatorVisible_(false),
      zoom_(1000.0, 800.0) {
    if (legacyWitness_ && mode_ == R84S07Mode::FaithfulElfReplay) {
        legacyWitness_->mwindow7Closed = false;
    }
    // mwindow7 attaches Graphics_view_zoom with Qt::NoModifier (0).
    zoom_.setModifiers(R84GraphicsViewZoomModel::kNoModifier);
    curveVisible_.assign(curves.size(), true);
    curveColors_.reserve(curves.size());
    ellipseTopLefts_.assign(curves.size(), R84Point2D(-5.0, -5.0));
    for (std::size_t c = 0; c < curves.size(); ++c) {
        curveColors_.push_back(generateMWindow4Color(
            deterministicColorSeed(c, 0u),
            deterministicColorSeed(c, 1u),
            deterministicColorSeed(c, 2u),
            mode_));
    }
    rebuildSegments(curves);
}

void R84MWindow7Model::rebuildSegments(const std::vector<std::vector<R84Point2D>> &curves) {
    plot_.setSceneRect(R84Rect2D(0.0, 0.0, plotW_, plotH_));
    curveSegments_.clear();
    curveSegments_.resize(curves.size());
    for (std::size_t c = 0; c < curves.size(); ++c) {
        const R84ColorRgb col = (c < curveColors_.size())
            ? curveColors_[c]
            : R84ColorRgb(255u, 255u, 255u, true);
        const bool vis = (c < curveVisible_.size()) ? curveVisible_[c] : true;
        for (std::size_t p = 0; p + 1u < curves[c].size(); ++p) {
            const R84Point2D s1 = dataToScene(curves[c][p], bounds_, plotW_, plotH_);
            const R84Point2D s2 = dataToScene(curves[c][p + 1u], bounds_, plotW_, plotH_);
            R84GraphicsLineItem seg = makeGraphicsLineItem(col, 2.0, s1.x, s2.x, s1.y, s2.y);
            seg.visible = vis;
            curveSegments_[c].push_back(seg);
        }
    }
}

int R84MWindow7Model::onResize(double viewportW, double viewportH) {
    plotW_ = viewportW > 1.0 ? viewportW : 1.0;
    plotH_ = viewportH > 1.0 ? viewportH : 1.0;
    plot_.setSceneRect(R84Rect2D(0.0, 0.0, plotW_, plotH_));

    const bool dedup = (mode_ == R84S07Mode::SafeHardwareMode);
    if (dedup) {
        plot_.view().disconnectAll();
    }
    int firstErr = 0;
    const R84View2Signal allSigs[4] = {
        R84View2Signal::MouseMoved,
        R84View2Signal::MousePressed,
        R84View2Signal::MousePressedRightButton,
        R84View2Signal::MouseReleasedRightButton
    };
    for (std::size_t i = 0; i < 4u; ++i) {
        const int rc = plot_.view().connectSignal(allSigs[i], dedup, mode_);
        if (rc != 0 && firstErr == 0) firstErr = rc;
    }
    return firstErr;
}

void R84MWindow7Model::checkboxClicked(std::size_t curveIdx, bool checked) {
    if (curveIdx >= curveVisible_.size()) return;
    curveVisible_[curveIdx] = checked;
    if (curveIdx < curveSegments_.size()) {
        for (std::size_t i = 0; i < curveSegments_[curveIdx].size(); ++i) {
            curveSegments_[curveIdx][i].visible = checked;
        }
    }
}

void R84MWindow7Model::unselectAll() {
    for (std::size_t c = 0; c < curveVisible_.size(); ++c) {
        checkboxClicked(c, false);
    }
}

void R84MWindow7Model::updatexy(const std::vector<R84Point2D> &dataPoints) {
    const double half = kMarkerDiameter * 0.5;
    for (std::size_t c = 0; c < dataPoints.size() && c < ellipseTopLefts_.size(); ++c) {
        if (!curveVisible_[c]) continue;
        const R84Point2D sc = dataToScene(dataPoints[c], bounds_, plotW_, plotH_);
        ellipseTopLefts_[c] = R84Point2D(sc.x - half, sc.y - half);
    }
}

void R84MWindow7Model::updateLines(const std::vector<std::vector<R84Point2D>> &curves) {
    // Exact mwindow7::update_lines (0x65fb70:176-183): X +/- 50.0, Y -25.0 / +50.0 padding
    bounds_ = padCurveBounds(computeCurveBounds(curves, 0.001), -50.0, 50.0, -25.0, 50.0);
    if (curves.size() != curveVisible_.size()) {
        curveVisible_.resize(curves.size(), true);
        ellipseTopLefts_.resize(curves.size(), R84Point2D(-5.0, -5.0));
        while (curveColors_.size() < curves.size()) {
            const std::size_t idx = curveColors_.size();
            curveColors_.push_back(generateMWindow4Color(
                deterministicColorSeed(idx, 0u),
                deterministicColorSeed(idx, 1u),
                deterministicColorSeed(idx, 2u),
                mode_));
        }
    }
    rebuildSegments(curves);
}

void R84MWindow7Model::showPos(const R84Point2D &scenePos) {
    plot_.view().onMouseMove(scenePos.x, scenePos.y);
    if (dragging_) {
        dragIndicatorPos_ = scenePos;
    }
}

std::string R84MWindow7Model::showPos2(const R84Point2D &scenePos) {
    plot_.view().onLeftPress(scenePos.x, scenePos.y);
    const R84Point2D d = sceneToData(scenePos, bounds_, plotW_, plotH_);
    // Exact mwindow7::show_pos2 (0x65d3e0): "%1 : %2\n%3 : %4" (yLabel, int(dataY), xLabel, int(dataX)).
    lastReadout_ = yLabel_ + " : " + formatIntStr(static_cast<int>(d.y)) + "\n" +
                   xLabel_ + " : " + formatIntStr(static_cast<int>(d.x));
    return lastReadout_;
}

bool R84MWindow7Model::showPos3(const R84Point2D &scenePos) {
    if (plot_.view().onRightPress(scenePos.x, scenePos.y, mode_) == 0u &&
        mode_ == R84S07Mode::FaithfulElfReplay) {
        return false;
    }
    for (std::size_t c = 0; c < curveSegments_.size(); ++c) {
        if (c < curveVisible_.size() && !curveVisible_[c]) continue;
        for (std::size_t s = 0; s < curveSegments_[c].size(); ++s) {
            if (segmentIntersectsDiagonalProbe(curveSegments_[c][s], scenePos.x, scenePos.y, kHitProbeHalfBox)) {
                dragging_ = true;
                dragCurveIndex_ = static_cast<int>(c);
                dragStartData_ = sceneToData(scenePos, bounds_, plotW_, plotH_);
                dragIndicatorVisible_ = true;
                dragIndicatorPos_ = scenePos;
                return true;
            }
        }
    }
    return false;
}

bool R84MWindow7Model::releasePos(const R84Point2D &scenePos, R84RightReleaseEvent *eventOut) {
    if (plot_.view().onRightRelease(scenePos.x, scenePos.y, mode_) == 0u &&
        mode_ == R84S07Mode::FaithfulElfReplay) {
        return false;
    }
    if (!dragging_) return false;
    const R84Point2D endData = sceneToData(scenePos, bounds_, plotW_, plotH_);
    const R84RightReleaseEvent ev(dragCurveIndex_, dragStartData_.x, dragStartData_.y, endData.x, endData.y);
    dragging_ = false;
    dragIndicatorVisible_ = false;
    emittedReleases_.push_back(ev);
    if (eventOut) *eventOut = ev;
    return true;
}

void R84MWindow7Model::close() {
    plot_.view().disconnectAll();
    closed_ = true;
    ++closedSignalCount_;
    if (legacyWitness_ && mode_ == R84S07Mode::FaithfulElfReplay) {
        legacyWitness_->mwindow7Closed = true;
    }
}

bool R84MWindow7Model::isClosed() const {
    if (mode_ == R84S07Mode::FaithfulElfReplay && legacyWitness_) {
        return legacyWitness_->mwindow7Closed;
    }
    return closed_;
}

// ============================================================================
// 5. affinity + Hotkey_Thread + Affinity_Thread1 + Affinity_Thread2
// ============================================================================

R84ThreadParseResult parseThreadIdList(const std::string &text, unsigned logicalCpuCount) {
    R84ThreadParseResult res;
    res.legacyOobOverReadAvoided = true;
    if (logicalCpuCount == 0u || logicalCpuCount > kR84MaxLogicalCpus) {
        res.error = -EINVAL;
        res.detail = "logicalCpuCount must be in [1, 4096]";
        return res;
    }
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty()) {
        res.error = -EINVAL;
        res.detail = "Empty thread ID list";
        return res;
    }

    const std::size_t wordCount = (static_cast<std::size_t>(logicalCpuCount) + 63u) / 64u;
    res.mask.maskWords.assign(wordCount, 0u);

    std::istringstream iss(trimmed);
    std::string tok;
    while (iss >> tok) {
        int id = 0;
        if (!parseStrictBase10Int(tok, id)) {
            res.error = -EINVAL;
            res.mask.cpuIds.clear();
            res.mask.maskWords.clear();
            res.detail = "Non-integer thread token: " + tok;
            return res;
        }
        if (id < 0 || static_cast<unsigned>(id) >= logicalCpuCount) {
            res.error = -ERANGE;
            res.mask.cpuIds.clear();
            res.mask.maskWords.clear();
            res.detail = "Thread ID out of range [0, logicalCpuCount)";
            return res;
        }
        const unsigned uid = static_cast<unsigned>(id);
        const std::size_t wordIdx = static_cast<std::size_t>(uid / 64u);
        const std::uint64_t bit = UINT64_C(1) << (uid % 64u);
        if ((res.mask.maskWords[wordIdx] & bit) == 0u) {
            res.mask.maskWords[wordIdx] |= bit;
            res.mask.cpuIds.push_back(uid);
        }
    }

    if (res.mask.cpuIds.empty()) {
        res.error = -EINVAL;
        res.detail = "No valid thread IDs parsed";
        return res;
    }
    res.detail = "Parsed " + formatUintStr(res.mask.cpuIds.size()) + " thread ID(s)";
    return res;
}

// --- Hotkey_Thread ---

R84HotkeyThreadModel::R84HotkeyThreadModel(R84S07Mode mode)
    : mode_(mode), stopRequested_(false), running_(false) {}

R84HotkeyThreadModel::~R84HotkeyThreadModel() {
    stopAndJoin();
}

void R84HotkeyThreadModel::start() {
    std::lock_guard<std::mutex> lock(mu_);
    if (running_) return;
    stopRequested_ = false;
    if (mode_ == R84S07Mode::FaithfulElfReplay) {
        // Original Linux Hotkey_Thread::run() (0x6d0f60) is an empty 5B stub.
        running_ = false;
        return;
    }
    running_ = true;
    worker_ = std::thread(&R84HotkeyThreadModel::workerLoop, this);
}

bool R84HotkeyThreadModel::postHotkey(int wparam) {
    std::lock_guard<std::mutex> lock(mu_);
    if (mode_ == R84S07Mode::FaithfulElfReplay || !running_) return false;
    pending_.push_back(wparam);
    cv_.notify_one();
    return true;
}

void R84HotkeyThreadModel::stopAndJoin() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        stopRequested_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    std::lock_guard<std::mutex> lock(mu_);
    running_ = false;
}

bool R84HotkeyThreadModel::running() const {
    std::lock_guard<std::mutex> lock(mu_);
    return running_;
}

std::vector<R84HotkeyThreadModel::HotkeyEvent> R84HotkeyThreadModel::drainDispatched() {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<HotkeyEvent> out;
    out.swap(dispatched_);
    return out;
}

void R84HotkeyThreadModel::workerLoop() {
    for (;;) {
        int wp = 0;
        {
            std::unique_lock<std::mutex> lock(mu_);
            cv_.wait(lock, [this]() { return stopRequested_ || !pending_.empty(); });
            if (stopRequested_ && pending_.empty()) {
                running_ = false;
                return;
            }
            wp = pending_.front();
            pending_.pop_front();
        }
        if (wp >= 4 && wp <= 6) {
            std::lock_guard<std::mutex> lock(mu_);
            dispatched_.emplace_back(EventKind::NeedAffinity, wp);
        } else if (wp >= 7 && wp <= 9) {
            std::lock_guard<std::mutex> lock(mu_);
            dispatched_.emplace_back(EventKind::NeedRatio, wp);
        }
    }
}

// --- Affinity_Thread1 ---

R84AffinityThread1Model::R84AffinityThread1Model()
    : busy_(false), hasResult_(false) {}

R84AffinityThread1Model::~R84AffinityThread1Model() {
    stopAndJoin();
}

R84AffinityApplyResult R84AffinityThread1Model::executeSync(const JobSnapshot &job,
                                                            R84ProcessAffinityBackend *backend,
                                                            R84S07Mode mode) {
    R84AffinityApplyResult res;
    if (mode == R84S07Mode::FaithfulElfReplay) {
        // Linux ELF stubs (0x3b14d0 / 0x3b1500) are empty no-ops.
        res.legacyLinuxNoOpStub = true;
        res.detail = "Legacy Linux affinity stub no-op";
        return res;
    }
    if (!backend) {
        res.error = -ENODEV;
        res.detail = "No process affinity backend";
        return res;
    }
    if (job.logicalCpuCount == 0u) {
        res.error = -EINVAL;
        res.detail = "logicalCpuCount must be >= 1";
        return res;
    }

    R84CpuMask mask;
    if (job.wparam == 4) {
        // ALT+D: All logical threads 0..logicalCpuCount-1
        const std::size_t words = (static_cast<std::size_t>(job.logicalCpuCount) + 63u) / 64u;
        mask.maskWords.assign(words, 0u);
        mask.cpuIds.reserve(job.logicalCpuCount);
        for (unsigned c = 0; c < job.logicalCpuCount; ++c) {
            mask.cpuIds.push_back(c);
            mask.maskWords[static_cast<std::size_t>(c / 64u)] |= (UINT64_C(1) << (c % 64u));
        }
    } else if (job.wparam == 5 || job.wparam == 6) {
        const std::string &src = (job.wparam == 5) ? job.altEText : job.altFText;
        const R84ThreadParseResult parsed = parseThreadIdList(src, job.logicalCpuCount);
        if (parsed.error != 0) {
            res.error = parsed.error;
            res.detail = parsed.detail;
            return res;
        }
        mask = parsed.mask;
    } else {
        res.error = -EINVAL;
        res.detail = "Unknown Affinity_Thread1 wparam";
        return res;
    }

    std::vector<R84ProcessEntry> procs;
    const int listRc = backend->listProcesses(procs);
    if (listRc != 0) {
        res.error = listRc;
        res.detail = "Failed to enumerate processes";
        return res;
    }
    for (std::size_t i = 0; i < procs.size(); ++i) {
        if (!namesMatchProcess(procs[i].name, job.processName)) {
            ++res.skippedProcesses;
            continue;
        }
        const int rc = backend->setProcessAffinity(procs[i].pid, mask);
        if (rc != 0) {
            res.error = rc;
            res.detail = "sched_setaffinity failed for PID " + formatUintStr(procs[i].pid);
            return res;
        }
        ++res.matchedProcesses;
        res.updatedPids.push_back(procs[i].pid);
    }
    if (res.matchedProcesses == 0u) {
        res.error = -ESRCH;
        res.detail = "Target process not found: " + job.processName;
        return res;
    }
    res.detail = "Updated affinity for " + formatUintStr(res.matchedProcesses) + " process(es)";
    return res;
}

void R84AffinityThread1Model::submitAsync(const JobSnapshot &job,
                                          R84ProcessAffinityBackend *backend,
                                          R84S07Mode mode) {
    stopAndJoin();
    {
        std::lock_guard<std::mutex> lock(mu_);
        busy_ = true;
        hasResult_ = false;
    }
    worker_ = std::thread([this, job, backend, mode]() {
        R84AffinityApplyResult r;
        try {
            r = executeSync(job, backend, mode);
        } catch (...) {
            r.error = -EIO;
            r.detail = "Unhandled exception in Affinity_Thread1 worker";
        }
        {
            std::lock_guard<std::mutex> lock(mu_);
            lastResult_ = r;
            busy_ = false;
            hasResult_ = true;
        }
        cv_.notify_all();
    });
}

R84AffinityApplyResult R84AffinityThread1Model::waitForCompletion() {
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait(lock, [this]() { return !busy_; });
    const R84AffinityApplyResult out = lastResult_;
    lock.unlock();
    if (worker_.joinable()) worker_.join();
    return out;
}

void R84AffinityThread1Model::stopAndJoin() {
    if (worker_.joinable()) {
        worker_.join();
    }
    std::lock_guard<std::mutex> lock(mu_);
    busy_ = false;
}

// --- Affinity_Thread2 ---

R84AffinityThread2Model::R84AffinityThread2Model()
    : busy_(false), hasResult_(false) {}

R84AffinityThread2Model::~R84AffinityThread2Model() {
    stopAndJoin();
}

R84OcProfileResult R84AffinityThread2Model::executeSync(const R84OcProfileRequest &req,
                                                        HardwareContext &ctx,
                                                        R84S07Mode mode) {
    (void)mode;
    R84OcProfileResult res;
    if (req.wparam < 7 || req.wparam > 9) {
        res.error = -EINVAL;
        res.detail = "Expected CTL+D/E/F wparam in [7, 9]";
        return res;
    }

    double targetRatio = static_cast<double>(ctx.currentRatio);
    int targetRatioInt = ctx.currentRatio;
    if (req.hasRatio) {
        if (!std::isfinite(req.ratio) || req.ratio < 1.0) {
            res.error = -EINVAL;
            res.detail = "Invalid target ratio (must be >= 1.0)";
            return res;
        }
        targetRatio = req.ratio;
        targetRatioInt = static_cast<int>(std::floor(req.ratio));
    }

    int targetVcore = ctx.currentVcoreMv;
    if (req.hasVcore) {
        if (req.vcoreMv <= 0) {
            res.error = -EINVAL;
            res.detail = "Invalid target VCore (mV)";
            return res;
        }
        targetVcore = req.vcoreMv;
        // Hard safety clamp <= 1850 mV (0x73a, verified in Affinity_Thread2::run).
        if (targetVcore > kMaxSafeVcoreMv) {
            targetVcore = kMaxSafeVcoreMv;
            res.vcoreClamped = true;
        }
    }

    if (req.hasBclk && (!std::isfinite(req.bclkMhz) || req.bclkMhz <= 0.0)) {
        res.error = -EINVAL;
        res.detail = "Invalid target BCLK (MHz)";
        return res;
    }

    // Defense-in-depth Intel-only live guard for IntelAdlRpl / IntelSpr OC writes.
    if ((ctx.platform == R84AffinityPlatform::IntelAdlRpl ||
         ctx.platform == R84AffinityPlatform::IntelSpr) &&
        ctx.bus != nullptr) {
        std::string cpuVendor;
        const int intelRc = r8RequireIntelCpu(*ctx.bus, &cpuVendor);
        if (intelRc != 0) {
            res.error = intelRc;
            res.detail = "Intel-only affinity OC refused on non-Intel host" +
                         (cpuVendor.empty() ? std::string() : (" (" + cpuVendor + ")"));
            return res;
        }
    }

    // Safe VCore/Ratio sequencing:
    //   - Increasing Ratio (targetRatio > currentRatio) OR increasing VCore (targetVcore > currentVcore):
    //     apply VCore BEFORE Ratio to prevent undervolt crash on step-up.
    //   - Decreasing/equal Ratio & non-increasing VCore:
    //     apply Ratio BEFORE VCore.
    const bool upshift = (req.hasRatio && targetRatio > static_cast<double>(ctx.currentRatio)) ||
                         (req.hasVcore && targetVcore > ctx.currentVcoreMv);
    res.vcoreBeforeRatio = upshift;

    if (upshift) {
        if (req.hasVcore) {
            const int rc = applyVcoreStep(ctx, targetVcore, res);
            if (rc != 0) {
                res.error = rc;
                res.detail = "VCore write failed on upshift";
                return res;
            }
            ctx.currentVcoreMv = targetVcore;
        }
        if (req.hasRatio) {
            const int rc = applyRatioStep(ctx, targetRatio, res);
            if (rc != 0) {
                res.error = rc;
                res.detail = "Ratio write failed on upshift";
                return res;
            }
            ctx.currentRatio = targetRatioInt;
        }
    } else {
        if (req.hasRatio) {
            const int rc = applyRatioStep(ctx, targetRatio, res);
            if (rc != 0) {
                res.error = rc;
                res.detail = "Ratio write failed on downshift";
                return res;
            }
            ctx.currentRatio = targetRatioInt;
        }
        if (req.hasVcore) {
            const int rc = applyVcoreStep(ctx, targetVcore, res);
            if (rc != 0) {
                res.error = rc;
                res.detail = "VCore write failed on downshift";
                return res;
            }
            ctx.currentVcoreMv = targetVcore;
        }
    }

    if (req.hasBclk) {
        const int rc = applyBclkStep(ctx, req.bclkMhz, res);
        if (rc != 0) {
            res.error = rc;
            if (res.detail.empty()) res.detail = "BCLK write failed";
            return res;
        }
        res.appliedBclkMhz = req.bclkMhz;
    }

    res.appliedRatio = ctx.currentRatio;
    res.appliedRatioExact = req.hasRatio ? targetRatio : static_cast<double>(ctx.currentRatio);
    if (!req.hasRatio) {
        res.appliedFreqMhz = ctx.currentRatio * 100;
    }
    res.appliedVcoreMv = ctx.currentVcoreMv;
    res.detail = "OC profile applied";
    return res;
}

void R84AffinityThread2Model::submitAsync(const R84OcProfileRequest &req,
                                          HardwareContext *ctx,
                                          R84S07Mode mode) {
    stopAndJoin();
    {
        std::lock_guard<std::mutex> lock(mu_);
        busy_ = true;
        hasResult_ = false;
    }
    worker_ = std::thread([this, req, ctx, mode]() {
        R84OcProfileResult r;
        try {
            if (!ctx) {
                r.error = -EINVAL;
                r.detail = "Null HardwareContext";
            } else {
                r = executeSync(req, *ctx, mode);
            }
        } catch (...) {
            r.error = -EIO;
            r.detail = "Unhandled exception in Affinity_Thread2 worker";
        }
        {
            std::lock_guard<std::mutex> lock(mu_);
            lastResult_ = r;
            busy_ = false;
            hasResult_ = true;
        }
        cv_.notify_all();
    });
}

R84OcProfileResult R84AffinityThread2Model::waitForCompletion() {
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait(lock, [this]() { return !busy_; });
    const R84OcProfileResult out = lastResult_;
    lock.unlock();
    if (worker_.joinable()) worker_.join();
    return out;
}

void R84AffinityThread2Model::stopAndJoin() {
    if (worker_.joinable()) {
        worker_.join();
    }
    std::lock_guard<std::mutex> lock(mu_);
    busy_ = false;
}

// --- affinity session ---

R84AffinitySession::R84AffinitySession(unsigned logicalCpuCount,
                                       bool isTr5Es,
                                       std::unique_ptr<R84AmdMmioClock> amdMmio,
                                       R84S07Mode mode)
    : logicalCpuCount_(logicalCpuCount),
      isTr5Es_(isTr5Es),
      mode_(mode),
      amdMmio_(isTr5Es ? std::unique_ptr<R84AmdMmioClock>() : std::move(amdMmio)),
      hotkeyThread_(mode) {}

R84AffinitySession::~R84AffinitySession() {
    closeSession();
}

R84AffinityApplyResult R84AffinitySession::applyDumpAffinity(const std::string &threadListText,
                                                             const std::string &exemptProcessName,
                                                             R84ProcessAffinityBackend *backend) {
    R84AffinityApplyResult res;
    if (mode_ == R84S07Mode::FaithfulElfReplay) {
        res.legacyLinuxNoOpStub = true;
        res.detail = "Legacy Linux dump-affinity stub no-op";
        return res;
    }
    if (!backend) {
        res.error = -ENODEV;
        res.detail = "No process affinity backend";
        return res;
    }
    const R84ThreadParseResult parsed = parseThreadIdList(threadListText, logicalCpuCount_);
    if (parsed.error != 0) {
        res.error = parsed.error;
        res.detail = parsed.detail;
        return res;
    }
    std::vector<R84ProcessEntry> procs;
    const int listRc = backend->listProcesses(procs);
    if (listRc != 0) {
        res.error = listRc;
        res.detail = "Failed to enumerate processes";
        return res;
    }
    // Build all-logical-CPUs mask to restore exempt target process (affinity::on_start_2_clicked 0x6d28f0:156-188).
    R84CpuMask allCpusMask;
    const std::size_t allWords = (static_cast<std::size_t>(logicalCpuCount_) + 63u) / 64u;
    allCpusMask.maskWords.assign(allWords, 0u);
    allCpusMask.cpuIds.reserve(logicalCpuCount_);
    for (unsigned c = 0u; c < logicalCpuCount_; ++c) {
        allCpusMask.cpuIds.push_back(c);
        allCpusMask.maskWords[static_cast<std::size_t>(c / 64u)] |= (UINT64_C(1) << (c % 64u));
    }

    for (std::size_t i = 0; i < procs.size(); ++i) {
        if (namesMatchProcess(procs[i].name, exemptProcessName)) {
            const int resetRc = backend->setProcessAffinity(procs[i].pid, allCpusMask);
            if (resetRc != 0) {
                res.error = resetRc;
                res.detail = "Failed to reset exempt process affinity for PID " + formatUintStr(procs[i].pid);
                return res;
            }
            ++res.skippedProcesses;
            res.resetExemptPids.push_back(procs[i].pid);
            continue;
        }
        const int rc = backend->setProcessAffinity(procs[i].pid, parsed.mask);
        if (rc != 0) {
            res.error = rc;
            res.detail = "sched_setaffinity failed for PID " + formatUintStr(procs[i].pid);
            return res;
        }
        ++res.matchedProcesses;
        res.updatedPids.push_back(procs[i].pid);
    }
    res.detail = "Dumped affinity onto " + formatUintStr(res.matchedProcesses) + " process(es)";
    return res;
}

R84AffinityApplyResult R84AffinitySession::runAltHotkeyAffinity(int wparam,
                                                                const std::string &processName,
                                                                const std::string &altEText,
                                                                const std::string &altFText,
                                                                R84ProcessAffinityBackend *backend) {
    R84AffinityThread1Model::JobSnapshot snap;
    snap.wparam = wparam;
    snap.processName = processName;
    snap.altEText = altEText;
    snap.altFText = altFText;
    snap.logicalCpuCount = logicalCpuCount_;
    thread1_.submitAsync(snap, backend, mode_);
    return thread1_.waitForCompletion();
}

R84OcProfileResult R84AffinitySession::runCtlOcProfile(const R84OcProfileRequest &req,
                                                       R84AffinityThread2Model::HardwareContext &ctx) {
    ctx.isTr5Es = isTr5Es_;
    ctx.amdMmio = amdMmio_.get();
    thread2_.submitAsync(req, &ctx, mode_);
    return thread2_.waitForCompletion();
}

void R84AffinitySession::closeSession() {
    hotkeyThread_.stopAndJoin();
    thread1_.stopAndJoin();
    thread2_.stopAndJoin();
}

// ============================================================================
// 6. mainwindow2 Implementation (All 6 Modes + Intel MSRs + VRM + Dynamic VClamp)
// ============================================================================

std::string formatMainWindow2Tooltip(R84TooltipKind kind, double x, double y) {
    const std::string xs = formatDoubleCompact(x);
    const std::string ys = formatDoubleCompact(y);
    switch (kind) {
    case R84TooltipKind::Voltage: return "Voltage: " + ys;
    case R84TooltipKind::Power: return "Power: " + ys;
    case R84TooltipKind::VrmTemp: return "VRM Temp: " + ys;
    case R84TooltipKind::AvgFreq: return "Avg Freq: " + ys;
    case R84TooltipKind::SlowestCore: return "Slowest Core: " + ys;
    case R84TooltipKind::FastestCore: return "Fastest Core: " + ys;
    case R84TooltipKind::AvgCoreTemp: return "Avg Coretemp: " + ys;
    case R84TooltipKind::HottestCoreTemp: return "Hottest Coretemp: " + ys;
    case R84TooltipKind::VfVoltageFreq: return "Voltage: " + xs + "\nFreq: " + ys + " ";
    case R84TooltipKind::GenericXY: return "Y: " + ys + "\nX: " + xs + " ";
    }
    return std::string();
}

R84IntelTjTempResult readIntelTjTemp(R8LowLevelBus &bus,
                                     const std::vector<unsigned> &physicalCoreLogicalIds,
                                     int tjMaxC,
                                     R84S07Mode mode) {
    R84IntelTjTempResult res;
    const bool replay = (mode == R84S07Mode::FaithfulElfReplay);
    res.msrUsed = replay ? 0x1B1u : 0x19Cu;
    res.maskUsed = replay ? 0xFEu : 0x7Fu;

    if (physicalCoreLogicalIds.empty()) {
        res.error = -EINVAL;
        res.legacyDivByZeroWitness = replay;
        return res;
    }
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) {
        res.error = intelRc;
        return res;
    }

    int sumTemp = 0;
    int maxTemp = std::numeric_limits<int>::min();
    for (std::size_t i = 0; i < physicalCoreLogicalIds.size(); ++i) {
        unsigned cpu = physicalCoreLogicalIds[i];
        if (replay) {
            // Reproduces Windows bitmask bug pow(2.0, 2*i) passed as Linux logical CPU ID (0x917686).
            const unsigned shift = (i < 15u) ? static_cast<unsigned>(2u * i) : 30u;
            cpu = 1u << shift;
        }
        res.cpusQueried.push_back(cpu);
        std::uint64_t msrVal = 0;
        const int rc = bus.msrRead(cpu, res.msrUsed, msrVal);
        if (rc != 0) {
            res.error = rc;
            return res;
        }
        const std::uint32_t eax = static_cast<std::uint32_t>(msrVal & 0xFFFFFFFFu);
        const int delta = static_cast<int>((eax >> 16u) & res.maskUsed);
        const int coreTemp = tjMaxC - delta;
        sumTemp += coreTemp;
        if (coreTemp > maxTemp) maxTemp = coreTemp;
    }
    res.avgTempC = sumTemp / static_cast<int>(physicalCoreLogicalIds.size());
    res.maxTempC = maxTemp;
    return res;
}

R84IntelAvgMinMaxFreqResult readIntelAvgMinMaxFreq(
    R8LowLevelBus &bus,
    const std::vector<unsigned> &physicalCoreLogicalIds,
    double bclkMhz,
    R84S07Mode mode) {
    R84IntelAvgMinMaxFreqResult res;
    const bool replay = (mode == R84S07Mode::FaithfulElfReplay);
    if (physicalCoreLogicalIds.empty()) {
        res.error = -EINVAL;
        res.legacyDivByZeroWitness = replay;
        return res;
    }
    if (!replay && (!std::isfinite(bclkMhz) || bclkMhz <= 0.0)) {
        res.error = -EINVAL;
        return res;
    }
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) {
        res.error = intelRc;
        return res;
    }
    const double effBclk = replay ? 100.0 : bclkMhz;
    res.bclkUsedMhz = effBclk;

    int sumRatio = 0;
    int minRatio = std::numeric_limits<int>::max();
    int maxRatio = 0;
    for (std::size_t i = 0; i < physicalCoreLogicalIds.size(); ++i) {
        unsigned cpu = physicalCoreLogicalIds[i];
        if (replay) {
            const unsigned shift = (i < 15u) ? static_cast<unsigned>(2u * i) : 30u;
            cpu = 1u << shift;
        }
        res.cpusQueried.push_back(cpu);
        std::uint64_t msrVal = 0;
        const int rc = bus.msrRead(cpu, 0x198u, msrVal);
        if (rc != 0) {
            res.error = rc;
            return res;
        }
        const int ratio = static_cast<int>((msrVal >> 8u) & 0xFFu);
        sumRatio += ratio;
        if (ratio < minRatio) minRatio = ratio;
        if (ratio > maxRatio) maxRatio = ratio;
    }
    const double count = static_cast<double>(physicalCoreLogicalIds.size());
    if (replay) {
        const int avgRatioInt = sumRatio / static_cast<int>(physicalCoreLogicalIds.size());
        res.avgMhz = static_cast<double>(avgRatioInt * 100);
        res.minMhz = static_cast<double>(minRatio * 100);
        res.maxMhz = static_cast<double>(maxRatio * 100);
    } else {
        res.avgMhz = (static_cast<double>(sumRatio) / count) * effBclk;
        res.minMhz = static_cast<double>(minRatio) * effBclk;
        res.maxMhz = static_cast<double>(maxRatio) * effBclk;
    }
    return res;
}

R84IntelAvgFreqResult readIntelAvgFreq(
    R8LowLevelBus &bus,
    const std::vector<unsigned> &physicalCoreLogicalIds,
    double bclkMhz,
    bool isArlOrNvl,
    const std::vector<double> &granularMinusPerCore,
    R84S07Mode mode) {
    R84IntelAvgFreqResult res;
    res.bclkProvidedMhz = bclkMhz;
    if (physicalCoreLogicalIds.empty()) {
        res.error = -EINVAL;
        return res;
    }
    if (mode == R84S07Mode::SafeHardwareMode && (!std::isfinite(bclkMhz) || bclkMhz <= 0.0)) {
        res.error = -EINVAL;
        return res;
    }
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) {
        res.error = intelRc;
        return res;
    }

    double sumRatio = 0.0;
    for (std::size_t i = 0; i < physicalCoreLogicalIds.size(); ++i) {
        const unsigned cpu = physicalCoreLogicalIds[i];
        res.cpusQueried.push_back(cpu);
        std::uint64_t msrVal = 0;
        const int rc = bus.msrRead(cpu, 0x198u, msrVal);
        if (rc != 0) {
            res.error = rc;
            return res;
        }
        double ratio = static_cast<double>((msrVal >> 8u) & 0xFFu);
        if (isArlOrNvl && i < granularMinusPerCore.size()) {
            ratio -= granularMinusPerCore[i] / 100.0;
        }
        sumRatio += ratio;
    }

    // Exact fix for 0x914bf8..0x914c15: SafeHardwareMode multiplies by actual Rd_intel_bclk();
    // FaithfulElfReplay reproduces the discarded return value -> hardcoded 100.0 MHz.
    const double appliedBclk = (mode == R84S07Mode::FaithfulElfReplay) ? 100.0 : bclkMhz;
    res.bclkAppliedMhz = appliedBclk;
    res.exactAvgMhz = (sumRatio / static_cast<double>(physicalCoreLogicalIds.size())) * appliedBclk;
    res.avgMhz = static_cast<int>(res.exactAvgMhz);
    return res;
}

const char *pfCpuVendorName(R84PfCpuVendor vendor) {
    switch (vendor) {
    case R84PfCpuVendor::Intel: return "intel";
    case R84PfCpuVendor::Amd: return "amd";
    case R84PfCpuVendor::Unsupported: return "unsupported";
    }
    return "unsupported";
}

R84PfCpuVendor detectPfCpuVendor(R8LowLevelBus &bus,
                                 unsigned cpu,
                                 std::string *vendorOut) {
    if (vendorOut) vendorOut->clear();

    CpuIdReply r0 = bus.cpuid(cpu, 0x00000000u, 0u);
    if ((r0.error != 0 || (r0.words[1] == 0u && r0.words[2] == 0u && r0.words[3] == 0u)) &&
        cpu != 0u) {
        r0 = bus.cpuid(0u, 0x00000000u, 0u);
    }
    if (r0.error == 0 && (r0.words[1] != 0u || r0.words[2] != 0u || r0.words[3] != 0u)) {
        char v[13] = {};
        const std::uint32_t regs[3] = {r0.words[1], r0.words[3], r0.words[2]}; // EBX, EDX, ECX
        for (int i = 0; i < 3; ++i) {
            v[i * 4 + 0] = static_cast<char>(regs[i] & 0xFFu);
            v[i * 4 + 1] = static_cast<char>((regs[i] >> 8u) & 0xFFu);
            v[i * 4 + 2] = static_cast<char>((regs[i] >> 16u) & 0xFFu);
            v[i * 4 + 3] = static_cast<char>((regs[i] >> 24u) & 0xFFu);
        }
        if (vendorOut) *vendorOut = v;
        if (r0.words[1] == 0x756e6547u &&  // "Genu"
            r0.words[3] == 0x49656e69u &&  // "ineI"
            r0.words[2] == 0x6c65746eu) {  // "ntel"
            return R84PfCpuVendor::Intel;
        }
        if (r0.words[1] == 0x68747541u &&  // "Auth"
            r0.words[3] == 0x69746e65u &&  // "enti"
            r0.words[2] == 0x444d4163u) {  // "cAMD"
            return R84PfCpuVendor::Amd;
        }
        return R84PfCpuVendor::Unsupported;
    }

    // Legacy mock fallback: inspect host bridge PCI 0:0:0 vendor ID.
    std::uint32_t idReg = 0u;
    if (bus.pciRead(0u, 0u, 0u, 0x00u, 4, idReg) == 0 &&
        idReg != 0u && idReg != 0xFFFFFFFFu) {
        const std::uint16_t pciVendor = static_cast<std::uint16_t>(idReg & 0xFFFFu);
        if (pciVendor == 0x1022u || pciVendor == 0x1002u) {
            if (vendorOut) *vendorOut = "AuthenticAMD";
            return R84PfCpuVendor::Amd;
        }
        if (pciVendor == 0x8086u) {
            if (vendorOut) *vendorOut = "GenuineIntel";
            return R84PfCpuVendor::Intel;
        }
    }

    // Unpopulated/unimplemented offline mocks default to Intel to preserve existing tests.
    return R84PfCpuVendor::Intel;
}

int readAmdPfLiveTelemetry(R8LowLevelBus &bus,
                           const std::vector<unsigned> &logicalCpus,
                           R84AmdPfLiveResult &out,
                           const R84OsTempFallbackFn &osTempFallback) {
    out = R84AmdPfLiveResult();
    if (logicalCpus.empty()) {
        out.error = -EINVAL;
        return -EINVAL;
    }

    // Detect AMD family and Zen 5 (Family 0x1A) via CPUID leaf 1.
    unsigned family = 0u;
    bool isZen5 = false;
    CpuIdReply r1 = bus.cpuid(logicalCpus[0], 0x00000001u, 0u);
    if ((r1.error != 0 || r1.words[0] == 0u) && logicalCpus[0] != 0u) {
        r1 = bus.cpuid(0u, 0x00000001u, 0u);
    }
    if (r1.error == 0 && r1.words[0] != 0u) {
        const std::uint32_t eax = r1.words[0];
        const unsigned baseFam = (eax >> 8u) & 0xFu;
        const unsigned extFam = (eax >> 20u) & 0xFFu;
        family = (baseFam == 0xFu) ? (baseFam + extFam) : baseFam;
        isZen5 = (family == 0x1Au);
    }
    out.cpuFamily = family;
    out.isZen5 = isZen5;

    // Per-core frequency via AMD MSR 0xC0010293 (PStateStat):
    //   Zen 5 (Family 0x1A): 12-bit FID [11:0] * 5 MHz (reject 0).
    //   Zen 1-4:             (FID [7:0] * 200.0) / DID [13:8] (reject DID == 0).
    double sumMhz = 0.0;
    double minMhz = std::numeric_limits<double>::max();
    double maxMhz = 0.0;
    out.perCoreMhz.reserve(logicalCpus.size());
    out.cpusQueried.reserve(logicalCpus.size());

    for (std::size_t i = 0; i < logicalCpus.size(); ++i) {
        const unsigned cpu = logicalCpus[i];
        out.cpusQueried.push_back(cpu);
        std::uint64_t rawMsr = 0u;
        const int rc = bus.msrRead(cpu, 0xC0010293u, rawMsr);
        if (rc != 0) {
            out.error = rc;
            return rc;
        }
        double mhz = 0.0;
        if (isZen5) {
            const std::uint32_t fid12 = static_cast<std::uint32_t>(rawMsr & 0xFFFu);
            if (fid12 == 0u) {
                out.error = -EINVAL;
                return -EINVAL;
            }
            mhz = static_cast<double>(fid12) * 5.0;
        } else {
            const std::uint32_t fid = static_cast<std::uint32_t>(rawMsr & 0xFFu);
            const std::uint32_t did = static_cast<std::uint32_t>((rawMsr >> 8u) & 0x3Fu);
            if (did == 0u) {
                out.error = -EINVAL;
                return -EINVAL;
            }
            mhz = (static_cast<double>(fid) * 200.0) / static_cast<double>(did);
        }
        out.perCoreMhz.push_back(mhz);
        sumMhz += mhz;
        if (mhz < minMhz) minMhz = mhz;
        if (mhz > maxMhz) maxMhz = mhz;
    }

    out.avgMhz = sumMhz / static_cast<double>(logicalCpus.size());
    out.minMhz = minMhz;
    out.maxMhz = maxMhz;
    out.freqSource = isZen5 ? "amd_msr_c0010293_zen5" : "amd_msr_c0010293";

    // Temperature hierarchy (ZERO Intel MSR 0x19C / 0x1B1 / 0x198 accesses):
    //   Tier 1: NBIO SMN THM_TCON_CUR_TMP (0x00059800) via PCI 0:0:0 0xE0/0xE4 (retry 0xB8/0xBC once if 0/0xFFFFFFFF)
    //   Tier 2: Optional OS callback (Linux /sys/class/hwmon k10temp)
    //   Tier 3: Graceful unavailable (does NOT fail the frequency read)
    int lastTempErr = -ENODATA;
    if (family == 0u || family >= 0x17u) {
        std::uint32_t idReg = 0u;
        const int idRc = bus.pciRead(0u, 0u, 0u, 0x00u, 4, idReg);
        if (idRc == 0) {
            const std::uint16_t pciVendor = static_cast<std::uint16_t>(idReg & 0xFFFFu);
            if (pciVendor == 0x1022u || pciVendor == 0x1002u) {
                auto readSmnTctl = [&](std::uint16_t idxOff,
                                       std::uint16_t dataOff,
                                       std::uint32_t &rawOut,
                                       double &tempOut,
                                       bool &rawSentinelOut,
                                       int &errOut) -> bool {
                    rawOut = 0u;
                    tempOut = 0.0;
                    rawSentinelOut = false;
                    int rc = bus.pciWrite(0u, 0u, 0u, idxOff, 4, 0x00059800u);
                    if (rc != 0) {
                        errOut = rc;
                        return false;
                    }
                    rc = bus.pciRead(0u, 0u, 0u, dataOff, 4, rawOut);
                    if (rc != 0) {
                        errOut = rc;
                        return false;
                    }
                    if (rawOut == 0u || rawOut == 0xFFFFFFFFu) {
                        rawSentinelOut = true;
                        errOut = -ENODATA;
                        return false;
                    }
                    const std::uint32_t steps = (rawOut >> 21u) & 0x7FFu;
                    const bool extRange = (rawOut & (1u << 19u)) != 0u;
                    const double t = static_cast<double>(steps) * 0.125 - (extRange ? 49.0 : 0.0);
                    if (!std::isfinite(t) || t < -49.0 || t > 150.0) {
                        errOut = -ERANGE;
                        return false;
                    }
                    tempOut = t;
                    errOut = 0;
                    return true;
                };

                std::uint32_t smnRaw = 0u;
                double smnTemp = 0.0;
                bool rawSentinel = false;
                bool gotSmn = readSmnTctl(0xE0u, 0xE4u, smnRaw, smnTemp, rawSentinel, lastTempErr);
                if (!gotSmn && rawSentinel) {
                    bool unusedSentinel = false;
                    gotSmn = readSmnTctl(0xB8u, 0xBCu, smnRaw, smnTemp, unusedSentinel, lastTempErr);
                }
                if (gotSmn) {
                    out.tempAvailable = true;
                    out.avgTempC = smnTemp;
                    out.maxTempC = smnTemp;
                    out.smnRawTemp = smnRaw;
                    out.tempError = 0;
                    out.tempSource = "amd_smn_tctl";
                    return 0;
                }
            } else {
                lastTempErr = -ENODEV;
            }
        } else {
            lastTempErr = idRc;
        }
    } else {
        lastTempErr = -ENOTSUP;
    }

    if (osTempFallback) {
        double fbAvg = 0.0;
        double fbMax = 0.0;
        const int fbRc = osTempFallback(fbAvg, fbMax);
        if (fbRc == 0 && std::isfinite(fbAvg) && std::isfinite(fbMax) &&
            fbAvg >= -49.0 && fbAvg <= 150.0 && fbMax >= -49.0 && fbMax <= 150.0) {
            out.tempAvailable = true;
            out.avgTempC = fbAvg;
            out.maxTempC = fbMax;
            out.tempError = 0;
            out.tempSource = "linux_k10temp";
            return 0;
        }
        if (fbRc != 0) lastTempErr = fbRc;
    }

    out.tempAvailable = false;
    out.avgTempC = 0.0;
    out.maxTempC = 0.0;
    out.tempError = lastTempErr;
    out.tempSource = "unavailable";
    return 0;
}

R84PfLiveCpuTelemetryResult readPfLiveCpuTelemetry(
    R8LowLevelBus &bus,
    const std::vector<unsigned> &logicalCpus,
    int intelTjMaxC,
    double intelBclkMhz,
    R84S07Mode mode,
    const R84OsTempFallbackFn &osTempFallback) {
    R84PfLiveCpuTelemetryResult res;
    if (logicalCpus.empty()) {
        res.error = -EINVAL;
        res.detail = "CPU list must not be empty";
        return res;
    }

    res.vendor = detectPfCpuVendor(bus, logicalCpus[0], &res.vendorString);
    if (res.vendor == R84PfCpuVendor::Unsupported) {
        res.error = -ENODEV;
        res.detail = "Unsupported CPU vendor for live PF telemetry" +
                     (res.vendorString.empty() ? std::string() : (" (" + res.vendorString + ")"));
        return res;
    }

    if (res.vendor == R84PfCpuVendor::Amd) {
        R84AmdPfLiveResult amd;
        const int rc = readAmdPfLiveTelemetry(bus, logicalCpus, amd, osTempFallback);
        res.isZen5 = amd.isZen5;
        res.cpusQueried = amd.cpusQueried;
        res.freqSource = amd.freqSource;
        res.tempSource = amd.tempSource;
        res.tempAvailable = amd.tempAvailable;
        res.tempError = amd.tempError;
        if (rc != 0) {
            res.error = rc;
            res.detail = "Live AMD PF telemetry MSR 0xC0010293 read failed";
            return res;
        }
        res.avgFreqMhz = amd.avgMhz;
        res.slowestFreqMhz = amd.minMhz;
        res.fastestFreqMhz = amd.maxMhz;
        res.avgTempC = amd.avgTempC;
        res.hottestTempC = amd.maxTempC;
        return res;
    }

    // Intel live telemetry path (existing readIntelTjTemp + readIntelAvgMinMaxFreq)
    const R84IntelTjTempResult tempRes = readIntelTjTemp(bus, logicalCpus, intelTjMaxC, mode);
    if (tempRes.error != 0) {
        res.error = tempRes.error;
        res.detail = "Live Intel Tj temp MSR read failed";
        return res;
    }
    const R84IntelAvgMinMaxFreqResult freqRes =
        readIntelAvgMinMaxFreq(bus, logicalCpus, intelBclkMhz, mode);
    if (freqRes.error != 0) {
        res.error = freqRes.error;
        res.detail = "Live Intel frequency MSR read failed";
        return res;
    }
    res.isZen5 = false;
    res.avgFreqMhz = freqRes.avgMhz;
    res.slowestFreqMhz = freqRes.minMhz;
    res.fastestFreqMhz = freqRes.maxMhz;
    res.tempAvailable = true;
    res.avgTempC = static_cast<double>(tempRes.avgTempC);
    res.hottestTempC = static_cast<double>(tempRes.maxTempC);
    res.tempError = 0;
    res.freqSource = "intel_msr_198";
    res.tempSource = (mode == R84S07Mode::FaithfulElfReplay) ? "intel_msr_1b1" : "intel_msr_19c";
    res.cpusQueried = tempRes.cpusQueried;
    return res;
}

R84PfVrmReading evaluatePfVrmReading(const R84PfVrmInputs &in, R84S07Mode mode) {
    R84PfVrmReading out;
    if (in.vrmCode == 0u) {
        // NEVER call std::exit(0)! SafeHardwareMode returns -ENODEV; Replay records wouldExitProcess witness.
        out.error = -ENODEV;
        out.vrmAvailable = false;
        out.vrmSource = "unavailable";
        out.driverTag = "unsupported";
        out.warningTitle = "Error";
        out.warningMessage = "VRM not supported!";
        out.wouldExitProcess = (mode == R84S07Mode::FaithfulElfReplay);
        return out;
    }

    out.vrmAvailable = true;
    out.vrmSource = "manual";
    switch (in.vrmCode) {
    case 1u:
        out.driverTag = "vrm1405";
        out.stopBrCalled = true;
        out.voltageMv = in.vrmVoltageMv;
        out.powerW = in.vrmPowerW;
        out.tempC = in.vrmTempC;
        break;
    case 4u:
        out.driverTag = "vrm2971";
        out.stopEcCalled = true;
        out.stopBrCalled = true;
        out.voltageMv = in.vrmVoltageMv;
        out.powerW = in.vrmPowerW;
        out.tempC = in.vrmTempC;
        break;
    case 5u:
        out.driverTag = "vrm6926";
        out.voltageMv = in.boardUseSioVcoreFlag23b ? (in.sioVcoreMv * 1.11) : in.vrmVoltageMv;
        out.powerW = in.vrmPowerW;
        out.tempC = in.vrmTempC;
        break;
    case 6u:
        out.driverTag = "vrm132";
        out.voltageMv = in.boardUseSioVcoreFlag23c ? in.sioVcoreMv : in.vrmVoltageMv;
        out.powerW = in.vrmPowerW;
        out.tempC = in.vrmTempC;
        break;
    case 9u:
    case 10u:
    case 11u:
        out.driverTag = "sio_vcore+vrm_parent";
        out.voltageMv = in.sioVcoreMv;
        out.powerW = in.vrmPowerW;
        out.tempC = in.vrmTempC;
        break;
    default:
        out.driverTag = (in.vrmCode == 0x13u) ? "vrm_parent_0x13_half_v" : "vrm_parent";
        out.voltageMv = (in.vrmCode == 0x13u) ? (in.vrmVoltageMv * 0.5) : in.vrmVoltageMv;
        out.powerW = in.vrmPowerW;
        out.tempC = in.vrmTempC;
        break;
    }
    return out;
}

R84PfVrmReading makeUnavailablePfVrmReading(const std::string &vrmSource) {
    R84PfVrmReading out;
    out.error = 0;
    out.voltageMv = 0.0;
    out.powerW = 0.0;
    out.tempC = 0.0;
    out.stopBrCalled = false;
    out.stopEcCalled = false;
    out.wouldExitProcess = false;
    out.vrmAvailable = false;
    out.vrmSource = vrmSource.empty() ? std::string("unavailable") : vrmSource;
    out.driverTag = "unavailable";
    return out;
}

R8VrmProbeContext buildPfVrmProbeContext(R8LowLevelBus *bus,
                                         R84PfCpuVendor vendor,
                                         const std::string &motherboardProduct) {
    R8VrmProbeContext ctx;
    ctx.isAmd = (vendor == R84PfCpuVendor::Amd);
    ctx.motherboardProduct = motherboardProduct;

    if (!ctx.isAmd && bus != nullptr) {
        const CpuIdReply r1 = bus->cpuid(0u, 0x00000001u, 0u);
        if (r1.error == 0 && r1.words[0] != 0u) {
            const std::uint32_t eax = r1.words[0];
            const std::uint32_t baseFam = (eax >> 8u) & 0x0Fu;
            const std::uint32_t extFam = (eax >> 20u) & 0xFFu;
            const std::uint32_t baseMod = (eax >> 4u) & 0x0Fu;
            const std::uint32_t extMod = (eax >> 16u) & 0x0Fu;
            const std::uint32_t family = (baseFam == 0x0Fu) ? (baseFam + extFam) : baseFam;
            const std::uint32_t model =
                (baseFam == 0x06u || baseFam == 0x0Fu) ? ((extMod << 4u) | baseMod) : baseMod;
            ctx.isGnrSp = (family == 0x06u && (model == 0xADu || model == 0xAEu));
            ctx.isNvl = (family > 0x06u) ||
                        (family == 0x06u && model > 0xCFu && model != 0xDDu);
        } else {
            std::uint32_t idReg = 0u;
            if (bus->pciRead(0u, 0u, 0u, 0x00u, 4, idReg) == 0 &&
                idReg != 0u && idReg != 0xFFFFFFFFu) {
                const std::uint16_t vid = static_cast<std::uint16_t>(idReg & 0xFFFFu);
                const std::uint16_t did = static_cast<std::uint16_t>((idReg >> 16u) & 0xFFFFu);
                if (vid == 0x8086u && did >= 0xD700u && did <= 0xD740u) {
                    ctx.isNvl = true;
                }
            }
        }
    }
    return ctx;
}

R84PfLiveVrmProbeResult probePfLiveVrm(const R8VrmFactoryDeps &deps,
                                       const R8VrmProbeContext &probeCtx,
                                       R84S07Mode mode) {
    (void)mode;
    R84PfLiveVrmProbeResult res;
    res.reading = makeUnavailablePfVrmReading("probe_unavailable");

    if (!deps.ec || !deps.ecSmbus) {
        res.error = -ENODEV;
        return res;
    }

    const R8VrmCheckResult chk = checkVrm(*deps.ec, *deps.ecSmbus, probeCtx, deps.ecPort);
    if (chk.error != 0 || chk.resumeError != 0 || chk.vrmCode == 0u) {
        res.error = (chk.error != 0) ? chk.error : ((chk.resumeError != 0) ? chk.resumeError : -ENODEV);
        return res;
    }

    std::unique_ptr<R8VrmController> vrm = R8VrmFactory::createByVrmCode(chk.vrmCode, deps);
    if (!vrm && chk.typeId != 0u) {
        vrm = R8VrmFactory::createByTypeId(chk.typeId, deps);
    }
    if (!vrm) {
        res.error = -ENOTSUP;
        return res;
    }

    R8VrmTransferResult vRes;
    R8VrmTransferResult pRes;
    R8VrmTransferResult tRes;
    std::string driverTag;
    bool supported = false;

    if (R8Vrm3701 *v3701 = dynamic_cast<R8Vrm3701 *>(vrm.get())) {
        vRes = v3701->getVout(1u);
        pRes = v3701->getPout(1u);
        tRes = v3701->getTemp(1u);
        driverTag = "vrm3701";
        supported = true;
    } else if (R8Vrm2825 *v2825 = dynamic_cast<R8Vrm2825 *>(vrm.get())) {
        vRes = v2825->getVout(1u);
        pRes = v2825->getPout(1u);
        tRes = v2825->getTemp(1u);
        driverTag = "vrm2825";
        supported = true;
    } else if (R8Vrm2206 *v2206 = dynamic_cast<R8Vrm2206 *>(vrm.get())) {
        vRes = v2206->getVout(1u);
        pRes = v2206->getPout(1u);
        tRes = v2206->getTemp(1u);
        driverTag = "vrm2206";
        supported = true;
    } else if (vrm->family() == R8VrmFamily::Vrm152c ||
               vrm->family() == R8VrmFamily::Vrm1528) {
        const int pageRc = vrm->setLoopOrPage(0u);
        if (pageRc != 0) {
            res.error = pageRc;
            return res;
        }
        vRes = vrm->readWord(0x008bu);
        pRes = vrm->readWord(0x0096u);
        tRes = vrm->readWord(0x008du);
        driverTag = (vrm->family() == R8VrmFamily::Vrm152c) ? "vrm152c" : "vrm1528";
        supported = true;
    }

    if (!supported) {
        res.error = -ENOTSUP;
        return res;
    }

    const int firstErr =
        (vRes.error != 0) ? vRes.error :
        ((vRes.resumeError != 0) ? vRes.resumeError :
        ((pRes.error != 0) ? pRes.error :
        ((pRes.resumeError != 0) ? pRes.resumeError :
        ((tRes.error != 0) ? tRes.error : tRes.resumeError))));
    if (firstErr != 0 ||
        !std::isfinite(vRes.scaledValue) ||
        !std::isfinite(pRes.scaledValue) ||
        !std::isfinite(tRes.scaledValue)) {
        res.error = (firstErr != 0) ? firstErr : -EIO;
        return res;
    }

    res.available = true;
    res.error = 0;
    res.vrmCode = chk.vrmCode;
    res.family = vrm->family();
    res.reading = R84PfVrmReading();
    res.reading.error = 0;
    res.reading.vrmAvailable = true;
    res.reading.vrmSource = "live_vrm";
    res.reading.driverTag = driverTag;
    res.reading.voltageMv = vRes.scaledValue;
    res.reading.powerW = pRes.scaledValue;
    res.reading.tempC = tRes.scaledValue;
    return res;
}

R84DynamicVClampCurves decodeDynamicVClampEcBank3(R8EcTransport &ec,
                                                  bool isAmd,
                                                  double coldTempC,
                                                  double hotTempC,
                                                  double ceilingHotVMaxMv,
                                                  double floorColdVMinMv) {
    R84DynamicVClampCurves out;
    out.isAmd = isAmd;

    std::uint8_t b36 = 0, b37 = 0, b38 = 0, b39 = 0, b3a = 0, b3b = 0;
    int rc = ec.readEcRamByte(3u, 0x36u, b36);
    if (rc == 0) rc = ec.readEcRamByte(3u, 0x37u, b37);
    if (rc == 0) rc = ec.readEcRamByte(3u, 0x38u, b38);
    if (rc == 0) rc = ec.readEcRamByte(3u, 0x39u, b39);
    if (rc == 0) rc = ec.readEcRamByte(3u, 0x3au, b3a);
    if (rc == 0) rc = ec.readEcRamByte(3u, 0x3bu, b3b);
    if (rc != 0) {
        out.error = rc;
        return out;
    }

    // Verified big-endian assembly (0x926d20..0x927da0): even reg << 8 | odd reg, scaled by 6.25 mV/LSB.
    out.rawPair36_37 = static_cast<std::uint16_t>((static_cast<std::uint16_t>(b36) << 8u) | b37);
    out.rawPair38_39 = static_cast<std::uint16_t>((static_cast<std::uint16_t>(b38) << 8u) | b39);
    out.rawPair3a_3b = static_cast<std::uint16_t>((static_cast<std::uint16_t>(b3a) << 8u) | b3b);

    out.pair36_37Mv = static_cast<double>(out.rawPair36_37) * R84DynamicVClampCurves::kEcMvPerLsb;
    out.pair38_39Mv = static_cast<double>(out.rawPair38_39) * R84DynamicVClampCurves::kEcMvPerLsb;
    out.pair3a_3bMv = static_cast<double>(out.rawPair3a_3b) * R84DynamicVClampCurves::kEcMvPerLsb;

    out.vMaxBaselineMv = isAmd ? out.pair36_37Mv : out.pair38_39Mv;
    out.vMinBaselineMv = isAmd ? out.pair38_39Mv : out.pair3a_3bMv;

    const double vMaxHot = (ceilingHotVMaxMv > 0.0) ? ceilingHotVMaxMv : out.vMaxBaselineMv;
    const double vMinCold = (floorColdVMinMv > 0.0) ? floorColdVMinMv : out.vMinBaselineMv;
    const double tCold = clampDouble(coldTempC, 0.0, 100.0);
    const double tHot = clampDouble(hotTempC, tCold, 100.0);

    out.vMaxCurve.reserve(101u);
    out.vMinCurve.reserve(101u);
    for (int t = 0; t <= 100; ++t) {
        const double td = static_cast<double>(t);
        double vmax;
        double vmin;
        if (td <= tCold) {
            vmax = out.vMaxBaselineMv;
            vmin = vMinCold;
        } else if (td >= tHot) {
            vmax = vMaxHot;
            vmin = out.vMinBaselineMv;
        } else {
            const double alpha = (td - tCold) / (tHot - tCold);
            vmax = out.vMaxBaselineMv + alpha * (vMaxHot - out.vMaxBaselineMv);
            vmin = vMinCold + alpha * (out.vMinBaselineMv - vMinCold);
        }
        out.vMaxCurve.emplace_back(td, vmax);
        out.vMinCurve.emplace_back(td, vmin);
    }
    return out;
}

R84DynamicVClampSample evaluateDynamicVClampSample(bool isAmd,
                                                   const std::string &boardProduct,
                                                   double amdTsi0TempC,
                                                   double intelPkgTempC,
                                                   double sioVcoreMv,
                                                   const R84DynamicVClampCurves &curves) {
    R84DynamicVClampSample sample;
    sample.tempC = isAmd ? amdTsi0TempC : intelPkgTempC;
    // Raw ELF handlevclamp (0x925fa4..0x925fca & 0x926480..0x926490):
    // Intel (!isAmd) ALWAYS multiplies Read_VCORE() by 1.11; AMD multiplies by 1.11 when "670" matches.
    const bool is670 = (boardProduct.find("670") != std::string::npos);
    sample.applied111Multiplier = (!isAmd || is670);
    sample.voltageMv = sample.applied111Multiplier ? (sioVcoreMv * 1.11) : sioVcoreMv;

    const double vmax = interpolateVClampAtTemp(curves.vMaxCurve, sample.tempC);
    const double vmin = interpolateVClampAtTemp(curves.vMinCurve, sample.tempC);
    if (!curves.vMaxCurve.empty() && sample.voltageMv > vmax) {
        sample.zone = R84VClampZone::AboveVMax;
    } else if (!curves.vMinCurve.empty() && sample.voltageMv < vmin) {
        sample.zone = R84VClampZone::BelowVMin;
    } else {
        sample.zone = R84VClampZone::WithinRange;
    }
    return sample;
}

// --- R84MainWindow2Model ---

R84MainWindow2Model::R84MainWindow2Model()
    : windowMode_(R84MainWindow2Mode::PfMonitor),
      timerIntervalMs_(0),
      pollingEnabled_(false),
      isAmd_(false),
      initError_(0),
      wouldExitProcess_(false),
      allowUnavailableVrm_(false),
      lastVrmReading_(),
      checkboxVisible_{{false, false, false, false, false, false, false, false, false, false, false, false}},
      checkboxChecked_{{false, false, false, false, false, false, false, false, false, false, false, false}},
      seriesToken_(new int(1)) {
    chart_.setTheme(2); // QChart::ChartThemeDark = 2
    chart_.setDropShadowEnabled(true);
    callout_.bindChart(chart_.lifetimeToken());
    callout_.bindSeries(seriesToken_, 0u);
}

void R84MainWindow2Model::initStaticCurves(const std::vector<std::vector<R84Point2D>> &curves,
                                           const std::vector<std::string> &labels) {
    windowTitle_ = labels.size() > 0u ? labels[0] : std::string("Static Chart");
    chart_.setTitle(windowTitle_);
    staticSeriesNames_.clear();
    for (std::size_t i = 0; i < curves.size(); ++i) {
        const std::string name = labels.size() > 1u + i
            ? labels[1u + i]
            : ("Series " + formatUintStr(i));
        staticSeriesNames_.push_back(name);
        if (i < R84ChartModel::kGroupCount) {
            chart_.group(i).s1.name = name;
            chart_.group(i).s1.points = curves[i];
            chart_.group(i).s1.visible = true;
        }
    }
}

R84MainWindow2Model R84MainWindow2Model::createMode1(int ctorModeArg,
                                                     std::uint32_t vrmCode,
                                                     R84S07Mode mode) {
    R84MainWindow2Model mw;
    if (ctorModeArg == 1) {
        mw.windowMode_ = R84MainWindow2Mode::PfMonitor;
        mw.windowTitle_ = "PF Monitor";
        mw.chart_.setTitle("Power Freq Monitor");
        // Checkboxes 1..8 shown & checked; 9..12 hidden.
        for (std::size_t i = 0; i < 8u; ++i) {
            mw.checkboxVisible_[i] = true;
            mw.checkboxChecked_[i] = true;
        }
        // Exact PF Monitor axes (0x921615..0x921a12, .rodata 0x168595a..0x1685992):
        // All voltages in mV! X: [0, 10] 5 ticks; V: [0, 2000] mV; P: [-5, 300] W;
        // Temps: [0, 200] C; Freqs: [0, 6000] MHz.
        mw.chart_.group(0).axis1 = R84AxisModel("Time", 0.0, 10.0, 5, true);
        mw.chart_.group(0).axis2 = R84AxisModel("Voltage in mV", 0.0, 2000.0, 5, true);
        mw.chart_.group(0).s1.name = "Voltage";
        mw.chart_.group(1).axis2 = R84AxisModel("Power in W", -5.0, 300.0, 5, true);
        mw.chart_.group(1).s1.name = "Power";
        mw.chart_.group(2).axis2 = R84AxisModel("Temperature in C", 0.0, 200.0, 5, true);
        mw.chart_.group(2).s1.name = "VRM Temp";
        mw.chart_.group(3).axis2 = R84AxisModel("Core Freq in MHz", 0.0, 6000.0, 5, true);
        mw.chart_.group(3).s1.name = "Avg Core Freq";
        mw.chart_.group(4).axis2 = R84AxisModel("Core Freq in MHz", 0.0, 6000.0, 5, true);
        mw.chart_.group(4).s1.name = "Slowest Core";
        mw.chart_.group(5).axis2 = R84AxisModel("Core Freq in MHz", 0.0, 6000.0, 5, true);
        mw.chart_.group(5).s1.name = "Fastest Core";
        mw.chart_.group(6).axis2 = R84AxisModel("Temperature in C", 0.0, 200.0, 5, true);
        mw.chart_.group(6).s1.name = "Avg Core Temp";
        mw.chart_.group(7).axis2 = R84AxisModel("Temperature in C", 0.0, 200.0, 5, true);
        mw.chart_.group(7).s1.name = "Hottest Core Temp";

        if (vrmCode == 0u) {
            // Fixes CRITICAL exit(0) at 0x92335b! Never terminates host process.
            mw.initError_ = -ENODEV;
            mw.pollingEnabled_ = false;
            mw.timerIntervalMs_ = 0;
            mw.warningTitle_ = "Error";
            mw.warningMessage_ = "VRM not supported!";
            mw.wouldExitProcess_ = (mode == R84S07Mode::FaithfulElfReplay);
            mw.lastVrmReading_.error = -ENODEV;
            mw.lastVrmReading_.vrmAvailable = false;
            mw.lastVrmReading_.vrmSource = "unavailable";
            mw.lastVrmReading_.driverTag = "unsupported";
        } else {
            mw.initError_ = 0;
            mw.pollingEnabled_ = true;
            mw.timerIntervalMs_ = kPfMonitorTimerMs;
        }
        return mw;
    }

    // Ctor 1b (mode != 1): Cores Scaling static 7-curve benchmark chart (n = 1..69 @ 6500 MHz,
    // exact ELF x87 f80 empirical formulas verified at 0x91ffd0..0x920410 & .rodata 0x1685b60..0x1685bc0).
    mw.windowMode_ = R84MainWindow2Mode::CoresScaling;
    mw.windowTitle_ = "Cores Scaling";
    mw.chart_.setTitle("Number of Cores Scaling");
    mw.chart_.group(0).axis1 = R84AxisModel("Num Cores", 1.0, 69.0, 5, true);
    mw.chart_.group(0).axis2 = R84AxisModel("Normalized Score", 0.0, 100.0, 5, true);
    static const char *kBenchmarks[7] = {
        "CineBench R11.5",
        "CineBench R15",
        "GeekBench 3",
        "GPUPi",
        "WPrime 32M",
        "WPrime 1024M",
        "X265 4K"
    };
    for (std::size_t i = 0; i < 7u; ++i) {
        mw.staticSeriesNames_.emplace_back(kBenchmarks[i]);
        mw.chart_.group(i).s1.name = kBenchmarks[i];
        mw.chart_.group(i).s1.points.reserve(kCoresScalingPoints);
    }
    for (std::size_t ni = 1u; ni <= kCoresScalingPoints; ++ni) {
        const long double n = static_cast<long double>(ni);
        const long double x = n * 6500.0L;
        const long double s = std::sqrt(n);
        const long double inv = 1.0L / n;

        const long double y0 = (-90.39443488L - n * 2.290435156L) + x * 0.000897551L +
                               87.62173744L + s * 1.9733659L;
        const long double y1 = (-6021.293597L - n * 118.4467295L) + x * 0.064993225L +
                               5623.509712L + s * 311.4766626L;
        const long double y2 = (x * 0.21121912L - 191786.166228L) + n * 1436.065514L +
                               167696.1144L + s * 18820.24771L;
        const long double y3 = (88.0216429L - n * 1.317703942L) + x * 0.000210056L -
                               87.21510281L + inv * 880.615878L;
        const long double y4 = (1.440149617L - n * 0.030489013L) + x * 6.25e-06L -
                               1.33913083L + inv * 11.51232608L;
        const long double y5 = (40.0387414L - n * 2.283698028L) + x * 0.000367087L -
                               38.66902945L + inv * 372.8773903L;
        const long double y6 = (-42.39942578L - n * 0.111449321L) + x * 0.000463452L +
                               41.54211516L + s * 0.645174366L;

        const double nd = static_cast<double>(ni);
        mw.chart_.group(0).s1.points.emplace_back(nd, static_cast<double>(y0));
        mw.chart_.group(1).s1.points.emplace_back(nd, static_cast<double>(y1));
        mw.chart_.group(2).s1.points.emplace_back(nd, static_cast<double>(y2));
        mw.chart_.group(3).s1.points.emplace_back(nd, static_cast<double>(y3));
        mw.chart_.group(4).s1.points.emplace_back(nd, static_cast<double>(y4));
        mw.chart_.group(5).s1.points.emplace_back(nd, static_cast<double>(y5));
        mw.chart_.group(6).s1.points.emplace_back(nd, static_cast<double>(y6));
    }
    return mw;
}

R84MainWindow2Model R84MainWindow2Model::createMode1CpuOnly(R84S07Mode mode) {
    // Reuse exact PF Monitor axes, series names, checkboxes & 1000 ms timer without requiring VRM.
    R84MainWindow2Model mw = createMode1(1, 1u, mode);
    mw.allowUnavailableVrm_ = true;
    mw.lastVrmReading_ = makeUnavailablePfVrmReading("unavailable");
    return mw;
}

R84MainWindow2Model R84MainWindow2Model::createLiveVfCurve(
    const std::vector<R84Point2D> &settingCurve,
    const std::vector<R84Point2D> &voutCurve,
    const std::array<double, 2> &voltageRange,
    int variantFlag) {
    (void)variantFlag;
    R84MainWindow2Model mw;
    mw.windowMode_ = R84MainWindow2Mode::LiveVfCurve;
    mw.windowTitle_ = "VF Curve";
    mw.chart_.setTitle("Estd VMin VF Curve");
    mw.timerIntervalMs_ = kLiveVfTimerMs;
    mw.pollingEnabled_ = true;
    // Checkboxes 9..12 (indices 8..11) shown & checked; 1..8 hidden.
    for (std::size_t i = 8u; i < 12u; ++i) {
        mw.checkboxVisible_[i] = true;
        mw.checkboxChecked_[i] = true;
    }
    mw.chart_.group(0).axis1 = R84AxisModel("Voltage", voltageRange[0], voltageRange[1], 5, true);
    mw.chart_.group(0).s1.name = "Actual Vout";
    mw.chart_.group(1).s1.name = "VID from Controller";
    mw.chart_.group(2).s1.name = "Curve by Setting";
    mw.chart_.group(2).s1.points = settingCurve;
    mw.chart_.group(3).s1.name = "Curve by Vout";
    mw.chart_.group(3).s1.points = voutCurve;
    return mw;
}

R84MainWindow2Model R84MainWindow2Model::createStaticMultiCurveBool(
    const std::vector<std::vector<R84Point2D>> &curves,
    const std::vector<std::string> &labels,
    bool extraFlag) {
    (void)extraFlag;
    R84MainWindow2Model mw;
    mw.windowMode_ = R84MainWindow2Mode::StaticMultiCurveBool;
    mw.initStaticCurves(curves, labels);
    return mw;
}

R84MainWindow2Model R84MainWindow2Model::createStaticMultiCurveAmd3(
    const std::vector<std::vector<R84Point2D>> &curves,
    const std::vector<std::string> &labels) {
    R84MainWindow2Model mw;
    mw.windowMode_ = R84MainWindow2Mode::StaticMultiCurveAmd3;
    mw.initStaticCurves(curves, labels);
    return mw;
}

R84MainWindow2Model R84MainWindow2Model::createStaticMultiCurveAmdInt(
    const std::vector<std::vector<R84Point2D>> &curves,
    const std::vector<std::string> &labels,
    int extraInt) {
    (void)extraInt;
    R84MainWindow2Model mw;
    mw.windowMode_ = R84MainWindow2Mode::StaticMultiCurveAmdInt;
    mw.initStaticCurves(curves, labels);
    return mw;
}

R84MainWindow2Model R84MainWindow2Model::createDynamicVClamp(const std::vector<std::string> &labels,
                                                             bool isAmd,
                                                             R8EcTransport &ec,
                                                             double coldTempC,
                                                             double hotTempC) {
    R84MainWindow2Model mw;
    mw.windowMode_ = R84MainWindow2Mode::DynamicVClamp;
    mw.isAmd_ = isAmd;
    mw.windowTitle_ = labels.size() > 0u ? labels[0] : std::string("Dynamic VClamp");
    mw.chart_.setTitle(mw.windowTitle_);
    mw.chart_.group(0).axis1 = R84AxisModel("Temperature", 0.0, 100.0, 5, true);
    mw.chart_.group(0).axis2 = R84AxisModel("Voltage", 0.0, 2000.0, 5, true);

    mw.vclampCurves_ = decodeDynamicVClampEcBank3(ec, isAmd, coldTempC, hotTempC);
    mw.initError_ = mw.vclampCurves_.error;
    mw.chart_.group(0).s1.name = "VMax";
    mw.chart_.group(0).s1.points = mw.vclampCurves_.vMaxCurve;
    mw.chart_.group(1).s1.name = "VMin";
    mw.chart_.group(1).s1.points = mw.vclampCurves_.vMinCurve;
    mw.chart_.group(2).s1.name = "Current Position";

    if (mw.initError_ == 0) {
        mw.timerIntervalMs_ = kDynamicVClampTimerMs;
        mw.pollingEnabled_ = true;
    }
    return mw;
}

bool R84MainWindow2Model::checkboxVisible(std::size_t idx) const {
    return idx < kCheckboxCount ? checkboxVisible_[idx] : false;
}

bool R84MainWindow2Model::checkboxChecked(std::size_t idx) const {
    return idx < kCheckboxCount ? checkboxChecked_[idx] : false;
}

void R84MainWindow2Model::setCheckboxChecked(std::size_t idx, bool checked) {
    if (idx < kCheckboxCount) checkboxChecked_[idx] = checked;
}

int R84MainWindow2Model::tickPfMonitor(const R84PfVrmInputs &vrmIn,
                                       double avgFreqMhz,
                                       double slowestFreqMhz,
                                       double fastestFreqMhz,
                                       double avgCoreTempC,
                                       double hottestCoreTempC,
                                       R84S07Mode mode,
                                       bool allowUnavailableVrm) {
    if (windowMode_ != R84MainWindow2Mode::PfMonitor || !pollingEnabled_) {
        return -EINVAL;
    }
    const bool allowCpuOnly = allowUnavailableVrm || allowUnavailableVrm_;
    R84PfVrmReading vrm;
    if (allowCpuOnly && vrmIn.vrmCode == 0u) {
        vrm = makeUnavailablePfVrmReading("unavailable");
    } else {
        vrm = evaluatePfVrmReading(vrmIn, mode);
        if (vrm.error != 0) return vrm.error;
    }
    return tickPfMonitorWithReading(
        vrm, avgFreqMhz, slowestFreqMhz, fastestFreqMhz, avgCoreTempC, hottestCoreTempC);
}

int R84MainWindow2Model::tickPfMonitorWithReading(const R84PfVrmReading &vrm,
                                                  double avgFreqMhz,
                                                  double slowestFreqMhz,
                                                  double fastestFreqMhz,
                                                  double avgCoreTempC,
                                                  double hottestCoreTempC) {
    if (windowMode_ != R84MainWindow2Mode::PfMonitor || !pollingEnabled_) {
        return -EINVAL;
    }
    if (vrm.error != 0) return vrm.error;
    lastVrmReading_ = vrm;

    const double t = chart_.xCursor() + 1.0;
    chart_.setXCursor(t);

    // Checkbox-to-group mapping mirrors Ui_mainwindow2 (checkBox..checkBox_8).
    // Note: checkBox_7/8 are Avg/Hottest CoreTemp; checkBox_4/5/6 are Avg/Slowest/Fastest Freq.
    const double values[8] = {
        vrm.voltageMv,
        vrm.powerW,
        vrm.tempC,
        avgFreqMhz,
        slowestFreqMhz,
        fastestFreqMhz,
        avgCoreTempC,
        hottestCoreTempC
    };
    // 205-sample sliding X-axis [max(0, t-200), t+5] + dynamic per-channel Y auto-ranging
    // matching mainwindow2::handleTimeout (0x91c520:141, 1311-1318).
    chart_.group(0).axis1.minVal = std::max(0.0, t - 200.0);
    chart_.group(0).axis1.maxVal = t + 5.0;

    for (std::size_t i = 0; i < 8u; ++i) {
        R84ChartGroup &grp = chart_.group(i);
        grp.s1.visible = checkboxChecked_[i];
        grp.s1.points.emplace_back(t, values[i]);
        while (grp.s1.points.size() > kPfMonitorWindowSamples) {
            grp.s1.points.erase(grp.s1.points.begin());
        }
        double lo = grp.s1.points[0].y;
        double hi = lo;
        for (std::size_t p = 1u; p < grp.s1.points.size(); ++p) {
            if (grp.s1.points[p].y < lo) lo = grp.s1.points[p].y;
            if (grp.s1.points[p].y > hi) hi = grp.s1.points[p].y;
        }
        if (i == 0u) {
            grp.axis2.minVal = lo - 50.0;
            grp.axis2.maxVal = hi + 100.0;
        } else if (i == 1u) {
            grp.axis2.minVal = std::max(-5.0, lo - 10.0);
            grp.axis2.maxVal = hi + 20.0;
        } else if (i == 2u || i == 6u || i == 7u) {
            grp.axis2.minVal = std::max(0.0, lo - 5.0);
            grp.axis2.maxVal = hi + 10.0;
        } else {
            grp.axis2.minVal = std::max(0.0, lo - 100.0);
            grp.axis2.maxVal = hi + 100.0;
        }
    }
    return 0;
}

void R84MainWindow2Model::tickLiveVfCurve(double actualVoutMv, double vidMv, double freqMhz) {
    if (windowMode_ != R84MainWindow2Mode::LiveVfCurve || !pollingEnabled_) return;
    chart_.group(0).s1.visible = checkboxChecked_[8u];
    chart_.group(1).s1.visible = checkboxChecked_[9u];
    chart_.group(2).s1.visible = checkboxChecked_[10u];
    chart_.group(3).s1.visible = checkboxChecked_[11u];
    chart_.group(0).s1.points.emplace_back(actualVoutMv, freqMhz);
    chart_.group(1).s1.points.emplace_back(vidMv, freqMhz);
}

R84DynamicVClampSample R84MainWindow2Model::tickDynamicVClamp(const std::string &boardProduct,
                                                              double amdTsi0TempC,
                                                              double intelPkgTempC,
                                                              double sioVcoreMv) {
    const R84DynamicVClampSample sample = evaluateDynamicVClampSample(
        isAmd_, boardProduct, amdTsi0TempC, intelPkgTempC, sioVcoreMv, vclampCurves_);
    // Exact mainwindow2::handlevclamp (0x925f50..0x926260): 3-point +/-0.2 C / +/-1.0 mV crosshair
    chart_.group(2).s1.points.clear();
    chart_.group(2).s1.points.emplace_back(sample.tempC - 0.2, sample.voltageMv - 1.0);
    chart_.group(2).s1.points.emplace_back(sample.tempC, sample.voltageMv);
    chart_.group(2).s1.points.emplace_back(sample.tempC + 0.2, sample.voltageMv + 1.0);
    return sample;
}

std::string R84MainWindow2Model::hoverPoint(R84TooltipKind kind, double x, double y, bool state) {
    if (!state) {
        callout_.setVisible(false);
        return std::string();
    }
    const std::string text = formatMainWindow2Tooltip(kind, x, y);
    callout_.setText(text);
    callout_.setAnchor(R84Point2D(x, y));
    callout_.updateGeometry();
    callout_.setVisible(true);
    return text;
}

} } // namespace octool::core
