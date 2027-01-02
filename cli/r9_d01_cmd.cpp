// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d01_cmd.h"

#include "json.h"
#include "r9_cli_common.h"
#include "core/board_panel.h"
#include "core/r8_new_panels.h"
#include "core/r8_unported_panels.h"

#ifdef __linux__
#include "platform/linux_r9_devices.h"
#include <dirent.h>
#endif

#include <array>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <locale>
#include <map>
#include <memory>
#include <ostream>
#include <sstream>
#include <string>
#include <vector>

namespace octool { namespace cli {
namespace {

std::string lowerAscii(const std::string &s) {
    std::string out(s);
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(out[i])));
    }
    return out;
}

std::string trimAscii(const std::string &s) {
    const std::size_t first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return std::string();
    const std::size_t last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1u);
}

std::vector<std::string> splitComma(const std::string &text) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t comma = text.find(',', start);
        if (comma == std::string::npos) {
            parts.push_back(trimAscii(text.substr(start)));
            break;
        }
        parts.push_back(trimAscii(text.substr(start, comma - start)));
        start = comma + 1u;
    }
    return parts;
}

std::string formatRgbHex(std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    static const char kHex[] = "0123456789abcdef";
    std::string out("#000000");
    out[1] = kHex[(r >> 4) & 0x0fu];
    out[2] = kHex[r & 0x0fu];
    out[3] = kHex[(g >> 4) & 0x0fu];
    out[4] = kHex[g & 0x0fu];
    out[5] = kHex[(b >> 4) & 0x0fu];
    out[6] = kHex[b & 0x0fu];
    return out;
}

std::string formatByteHex2(std::uint8_t b) {
    return r9HexString(static_cast<std::uint64_t>(b), 1u);
}

const char *probeStatusString(core::R8BusProbeStatus st) {
    switch (st) {
    case core::R8BusProbeStatus::Hit: return "hit";
    case core::R8BusProbeStatus::Miss: return "miss";
    case core::R8BusProbeStatus::BusError: return "bus_error";
    }
    return "bus_error";
}

bool listContains(const std::vector<std::string> &items, const std::string &needle) {
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (items[i] == needle) return true;
    }
    return false;
}

int emitUsageError(std::ostream &out, const std::string &cmd, const std::string &detail) {
    return r9EmitEnvelope(out, cmd, 2, -EINVAL, detail, {});
}

int emitOpError(std::ostream &out,
                const std::string &cmd,
                int err,
                const std::string &detail,
                const Fields &data = {}) {
    const int codeErr = (err != 0) ? err : -EIO;
    const std::string msg = detail.empty() ? r9ErrnoMessage(codeErr) : detail;
    return r9EmitEnvelope(out, cmd, 3, codeErr, msg, data);
}

bool checkAmdLiveHostOrEmit(const core::R9LiveTransportBundle &bundle,
                            std::ostream &out,
                            const std::string &cmd,
                            const Fields &baseData,
                            int &rcOut,
                            const std::string &subject = std::string()) {
    std::string cpuVendor;
    if (core::r9RequireAmdLiveHost(bundle, &cpuVendor) == 0) {
        rcOut = 0;
        return true;
    }
    const std::string vendorLabel = cpuVendor.empty() ? std::string("non-AMD") : cpuVendor;
    const std::string desc = subject.empty()
        ? ("AMD-only command refused on non-AMD host (" + vendorLabel + ")")
        : (subject + " refused on non-AMD host (" + vendorLabel + ")");
    Fields data = baseData;
    data.push_back(std::make_pair(std::string("cpu_vendor"), quote(cpuVendor)));
    rcOut = emitOpError(out, cmd, -ENODEV, desc, data);
    return false;
}

int parseCommandOptions(const std::vector<std::string> &args,
                        const std::vector<std::string> &allowedFlags,
                        const std::vector<std::string> &allowedKeys,
                        R9CliOptions &opts,
                        std::string &errorOut) {
    const int rc = opts.parse(args, 2u, allowedFlags, allowedKeys, errorOut);
    if (rc != 0) return rc;
    if (!opts.positionals().empty()) {
        errorOut = "Unexpected positional argument: " + opts.positionals().front();
        return -EINVAL;
    }
    return 0;
}

int runOfflineCapture(const std::string &cmd,
                      const std::string &subcommand,
                      const std::string &capturePath,
                      const std::vector<std::string> &allowedActions,
                      const std::map<std::string, std::string> *edits,
                      std::ostream &out) {
    std::string jsonText;
    std::string readErr;
    const int readRc = r9ReadCaptureFileText(capturePath, jsonText, readErr);
    if (readRc != 0) {
        if (readRc == -EINVAL) return emitUsageError(out, cmd, readErr);
        return emitOpError(out, cmd, readRc, readErr, {
            {"subcommand", quote(subcommand)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"capture_path", quote(capturePath)}
        });
    }

    const core::BoardPanelResult result =
        (edits && !edits->empty())
            ? core::simulateBoardPanelEdit(jsonText, *edits)
            : core::decodeBoardPanelCapture(jsonText);

    std::vector<std::string> fieldItems;
    fieldItems.reserve(result.fields.size());
    for (std::size_t i = 0; i < result.fields.size(); ++i) {
        const core::BoardPanelField &f = result.fields[i];
        fieldItems.push_back(object({
            {"control", quote(f.control)},
            {"label", quote(f.label)},
            {"raw", quote(f.raw)},
            {"display", quote(f.display)},
            {"visible", boolean(f.visible)}
        }));
    }

    const Fields data = {
        {"subcommand", quote(subcommand)},
        {"offline", boolean(true)},
        {"hardware_accessed", boolean(false)},
        {"capture_path", quote(capturePath)},
        {"board", quote(result.board)},
        {"panel", quote(result.panel)},
        {"action", quote(result.action)},
        {"detail", quote(result.detail)},
        {"fields", array(fieldItems)}
    };

    if (result.error != 0) {
        return emitOpError(out, cmd, result.error, result.detail, data);
    }
    if (!allowedActions.empty() && !listContains(allowedActions, result.action)) {
        return r9EmitEnvelope(
            out, cmd, 2, -EINVAL,
            "Capture action '" + result.action + "' does not match command '" + cmd + "'",
            data);
    }
    return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
}

// ===========================================================================
// 1. r9-gpt-mb (Strix Halo Motherboard Tuning)
// ===========================================================================
std::string serializeGptMbSnapshot(const core::R8GptMbSnapshot &s) {
    return object({
        {"strix_halo", boolean(s.strixHalo)},
        {"error", number(static_cast<double>(s.error))},
        {"resume_error", number(static_cast<double>(s.resumeError))},
        {"failed_step", quote(s.failedStep)},
        {"vcore_mv", number(static_cast<double>(s.vcoreMv))},
        {"vccd_mv", number(static_cast<double>(s.vccdMv))},
        {"vsoc_mv", number(static_cast<double>(s.vsocMv))},
        {"vddio_a_mv", number(static_cast<double>(s.vddioAMv))},
        {"vddio_b_mv", number(static_cast<double>(s.vddioBMv))},
        {"mem_vddq_a_mv", number(static_cast<double>(s.memVddqAMv))},
        {"mem_vddq_b_mv", number(static_cast<double>(s.memVddqBMv))},
        {"vmin_mv", number(static_cast<double>(s.vminMv))},
        {"vmax_mv", number(static_cast<double>(s.vmaxMv))},
        {"vcore_ocp_a", number(static_cast<double>(s.vcoreOcpA))},
        {"vccd_ocp_a", number(static_cast<double>(s.vccdOcpA))},
        {"vsoc_ocp_a", number(static_cast<double>(s.vsocOcpA))},
        {"dram_vdd_a_offset_mv", number(static_cast<double>(s.dramVddAOffsetMv))},
        {"dram_vdd_b_offset_mv", number(static_cast<double>(s.dramVddBOffsetMv))},
        {"rail_1v8_mv", number(static_cast<double>(s.rail1v8Mv))},
        {"raw_dram_vdd_a", quote(formatByteHex2(s.rawDramVddA))},
        {"raw_dram_vdd_b", quote(formatByteHex2(s.rawDramVddB))},
        {"raw_1v8", quote(formatByteHex2(s.raw1v8))},
        {"vrm2901_vddio_a_inactive", boolean(s.vrm2901VddioAInactive)},
        {"vrm2901_vddio_b_inactive", boolean(s.vrm2901VddioBInactive)}
    });
}

int runGptMb(const std::vector<std::string> &args,
             std::ostream &out,
             const BackendFactory &factory) {
    const std::string &cmd = args[0];
    if (args.size() < 2u) {
        return emitUsageError(
            out, cmd,
            "Missing subcommand for r9-gpt-mb (expected: probe, refresh, apply-voltages, apply-ocp, apply-vlimits)");
    }
    const std::string &sub = args[1];
    const std::vector<std::string> captureActions = {"gpt-mb-refresh", "gpt-mb-apply"};

    if (sub == "probe" || sub == "refresh") {
        R9CliOptions opts;
        std::string err;
        if (parseCommandOptions(args, {"--json"}, {"--capture", "--strix-halo"}, opts, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        bool strixHalo = true;
        if (!opts.getBool("--strix-halo", strixHalo, err, false, true)) {
            return emitUsageError(out, cmd, err);
        }
        if (opts.hasValue("--capture")) {
            return runOfflineCapture(cmd, sub, opts.getString("--capture"), captureActions, nullptr, out);
        }

        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        if (hw.acquire(bundle, &err) != 0) {
            return emitOpError(out, cmd, hw.openError(), err, {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        int amdGuardRc = 0;
        if (!checkAmdLiveHostOrEmit(bundle, out, cmd, {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            }, amdGuardRc)) {
            return amdGuardRc;
        }
        core::R8GptMbController ctrl(bundle.ec.get(), bundle.ecSmbus.get(),
                                     strixHalo, core::R8PanelPolicy::SafeHardwareWrite);

        if (sub == "probe") {
            core::R8BusStatus diag;
            const core::R8BusProbeStatus st = ctrl.probeVrm1Presence(&diag);
            const Fields data = {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"strix_halo", boolean(strixHalo)},
                {"vrm2825_addr", quote(formatByteHex2(core::R8GptMbController::kVrm2825Addr))},
                {"status", quote(probeStatusString(st))},
                {"present", boolean(st == core::R8BusProbeStatus::Hit)},
                {"polls", number(static_cast<double>(diag.polls))},
                {"raw_status", quote(r9HexString(diag.rawStatus, 1u))}
            };
            if (st == core::R8BusProbeStatus::BusError) {
                const int busErr = (diag.error != 0) ? diag.error : -EIO;
                return emitOpError(out, cmd, busErr, r9ErrnoMessage(busErr), data);
            }
            return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
        }

        const core::R8GptMbSnapshot snap = ctrl.refresh();
        const Fields data = {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"snapshot", serializeGptMbSnapshot(snap)}
        };
        if (snap.error != 0) {
            return emitOpError(out, cmd, snap.error,
                               "GPT MB refresh failed at " + snap.failedStep, data);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    if (sub == "apply-voltages") {
        R9CliOptions opts;
        std::string err;
        const std::vector<std::string> allowedFlags = {"--json", "--apply"};
        const std::vector<std::string> allowedKeys = {
            "--capture", "--strix-halo",
            "--vcore", "--vccd", "--vsoc",
            "--vddio-a", "--vddio-b", "--mem-vddq-a", "--mem-vddq-b",
            "--dram-vdd-a-offset", "--dram-vdd-b-offset", "--rail-1v8"
        };
        if (parseCommandOptions(args, allowedFlags, allowedKeys, opts, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        bool strixHalo = true;
        if (!opts.getBool("--strix-halo", strixHalo, err, false, true)) {
            return emitUsageError(out, cmd, err);
        }

        const int vrm2901Min = strixHalo ? 245 : 490;
        core::R8GptMbVoltageEdits edits;
        std::map<std::string, std::string> captureEdits;
        unsigned editCount = 0u;

        struct VoltOptSpec {
            const char *opt;
            const char *control;
            std::int64_t minVal;
            std::int64_t maxVal;
            std::string *target;
        };
        const VoltOptSpec specs[10] = {
            {"--vcore",             "lineEdit",    0,          1550, &edits.vcore},
            {"--vccd",              "lineEdit_2",  0,          1550, &edits.vccd},
            {"--vsoc",              "lineEdit_3",  0,          1550, &edits.vsoc},
            {"--vddio-a",           "lineEdit_4",  vrm2901Min, 1700, &edits.vddioA},
            {"--vddio-b",           "lineEdit_5",  vrm2901Min, 1700, &edits.vddioB},
            {"--mem-vddq-a",        "lineEdit_6",  vrm2901Min, 2000, &edits.memVddqA},
            {"--mem-vddq-b",        "lineEdit_7",  vrm2901Min, 2000, &edits.memVddqB},
            {"--dram-vdd-a-offset", "lineEdit_8",  -1270,      1270, &edits.dramVddAOffset},
            {"--dram-vdd-b-offset", "lineEdit_9",  -1270,      1270, &edits.dramVddBOffset},
            {"--rail-1v8",          "lineEdit_15", 530,        3070, &edits.rail1v8}
        };
        for (std::size_t i = 0; i < 10u; ++i) {
            if (!opts.hasValue(specs[i].opt)) continue;
            std::int64_t val = 0;
            if (!opts.getInt64(specs[i].opt, val, err, specs[i].minVal, specs[i].maxVal, true)) {
                return emitUsageError(out, cmd, err);
            }
            const std::string dec = std::to_string(val);
            *(specs[i].target) = dec;
            captureEdits[specs[i].control] = dec;
            ++editCount;
        }

        if (opts.hasValue("--capture")) {
            return runOfflineCapture(cmd, sub, opts.getString("--capture"), captureActions,
                                     captureEdits.empty() ? nullptr : &captureEdits, out);
        }
        if (r9RequireApplyFlag(opts, cmd + " " + sub, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        if (editCount == 0u) {
            return emitUsageError(out, cmd, "At least one voltage option is required for apply-voltages");
        }

        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        if (hw.acquire(bundle, &err) != 0) {
            return emitOpError(out, cmd, hw.openError(), err, {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        int amdGuardRc = 0;
        if (!checkAmdLiveHostOrEmit(bundle, out, cmd, {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            }, amdGuardRc)) {
            return amdGuardRc;
        }
        core::R8GptMbController ctrl(bundle.ec.get(), bundle.ecSmbus.get(),
                                     strixHalo, core::R8PanelPolicy::SafeHardwareWrite);
        const core::R8GptMbApplyResult ar = ctrl.applyVoltages(edits);
        const Fields data = {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"writes_attempted", number(static_cast<double>(ar.writesAttempted))},
            {"invalid_control", quote(ar.invalidControl)},
            {"detail", quote(ar.detail)},
            {"resume_error", number(static_cast<double>(ar.resumeError))},
            {"snapshot", serializeGptMbSnapshot(ar.snapshot)}
        };
        if (ar.error != 0) {
            return emitOpError(out, cmd, ar.error, ar.detail, data);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    if (sub == "apply-ocp") {
        R9CliOptions opts;
        std::string err;
        const std::vector<std::string> allowedFlags = {"--json", "--apply"};
        const std::vector<std::string> allowedKeys = {
            "--capture", "--strix-halo", "--vcore-ocp", "--vccd-ocp", "--vsoc-ocp"
        };
        if (parseCommandOptions(args, allowedFlags, allowedKeys, opts, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        bool strixHalo = true;
        if (!opts.getBool("--strix-halo", strixHalo, err, false, true)) {
            return emitUsageError(out, cmd, err);
        }

        core::R8GptMbOcpEdits edits;
        std::map<std::string, std::string> captureEdits;
        unsigned editCount = 0u;
        struct OcpOptSpec {
            const char *opt;
            const char *control;
            std::int64_t maxVal;
            std::string *target;
        };
        const OcpOptSpec specs[3] = {
            {"--vcore-ocp", "lineEdit_12", 1000, &edits.vcoreOcp},
            {"--vccd-ocp",  "lineEdit_13", 1000, &edits.vccdOcp},
            {"--vsoc-ocp",  "lineEdit_14", 1000, &edits.vsocOcp}
        };
        for (std::size_t i = 0; i < 3u; ++i) {
            if (!opts.hasValue(specs[i].opt)) continue;
            std::int64_t val = 0;
            if (!opts.getInt64(specs[i].opt, val, err, 0, specs[i].maxVal, true)) {
                return emitUsageError(out, cmd, err);
            }
            const std::string dec = std::to_string(val);
            *(specs[i].target) = dec;
            captureEdits[specs[i].control] = dec;
            ++editCount;
        }

        if (opts.hasValue("--capture")) {
            return runOfflineCapture(cmd, sub, opts.getString("--capture"), captureActions,
                                     captureEdits.empty() ? nullptr : &captureEdits, out);
        }
        if (r9RequireApplyFlag(opts, cmd + " " + sub, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        if (editCount == 0u) {
            return emitUsageError(out, cmd, "At least one OCP option is required for apply-ocp");
        }

        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        if (hw.acquire(bundle, &err) != 0) {
            return emitOpError(out, cmd, hw.openError(), err, {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        int amdGuardRc = 0;
        if (!checkAmdLiveHostOrEmit(bundle, out, cmd, {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            }, amdGuardRc)) {
            return amdGuardRc;
        }
        core::R8GptMbController ctrl(bundle.ec.get(), bundle.ecSmbus.get(),
                                     strixHalo, core::R8PanelPolicy::SafeHardwareWrite);
        const core::R8GptMbApplyResult ar = ctrl.applyOcp(edits);
        const Fields data = {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"writes_attempted", number(static_cast<double>(ar.writesAttempted))},
            {"invalid_control", quote(ar.invalidControl)},
            {"detail", quote(ar.detail)},
            {"resume_error", number(static_cast<double>(ar.resumeError))},
            {"snapshot", serializeGptMbSnapshot(ar.snapshot)}
        };
        if (ar.error != 0) {
            return emitOpError(out, cmd, ar.error, ar.detail, data);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    if (sub == "apply-vlimits") {
        R9CliOptions opts;
        std::string err;
        const std::vector<std::string> allowedFlags = {"--json", "--apply"};
        const std::vector<std::string> allowedKeys = {
            "--capture", "--strix-halo", "--vmax", "--vmin"
        };
        if (parseCommandOptions(args, allowedFlags, allowedKeys, opts, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        bool strixHalo = true;
        if (!opts.getBool("--strix-halo", strixHalo, err, false, true)) {
            return emitUsageError(out, cmd, err);
        }

        core::R8GptMbVLimitEdits edits;
        std::map<std::string, std::string> captureEdits;
        bool hasVmax = false;
        bool hasVmin = false;
        std::int64_t vmaxVal = 0;
        std::int64_t vminVal = 0;
        if (opts.hasValue("--vmax")) {
            if (!opts.getInt64("--vmax", vmaxVal, err, 0, 5100, true)) {
                return emitUsageError(out, cmd, err);
            }
            edits.vmax = std::to_string(vmaxVal);
            captureEdits["lineEdit_20"] = edits.vmax;
            hasVmax = true;
        }
        if (opts.hasValue("--vmin")) {
            if (!opts.getInt64("--vmin", vminVal, err, 0, 1275, true)) {
                return emitUsageError(out, cmd, err);
            }
            edits.vmin = std::to_string(vminVal);
            captureEdits["lineEdit_19"] = edits.vmin;
            hasVmin = true;
        }
        if (hasVmax && hasVmin && vminVal > vmaxVal) {
            return emitUsageError(out, cmd, "--vmin cannot exceed --vmax");
        }

        if (opts.hasValue("--capture")) {
            return runOfflineCapture(cmd, sub, opts.getString("--capture"), captureActions,
                                     captureEdits.empty() ? nullptr : &captureEdits, out);
        }
        if (r9RequireApplyFlag(opts, cmd + " " + sub, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        if (!hasVmax && !hasVmin) {
            return emitUsageError(out, cmd, "At least one of --vmax or --vmin is required for apply-vlimits");
        }

        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        if (hw.acquire(bundle, &err) != 0) {
            return emitOpError(out, cmd, hw.openError(), err, {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        int amdGuardRc = 0;
        if (!checkAmdLiveHostOrEmit(bundle, out, cmd, {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            }, amdGuardRc)) {
            return amdGuardRc;
        }
        core::R8GptMbController ctrl(bundle.ec.get(), bundle.ecSmbus.get(),
                                     strixHalo, core::R8PanelPolicy::SafeHardwareWrite);
        const core::R8GptMbApplyResult ar = ctrl.applyVLimits(edits);
        const Fields data = {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"writes_attempted", number(static_cast<double>(ar.writesAttempted))},
            {"invalid_control", quote(ar.invalidControl)},
            {"detail", quote(ar.detail)},
            {"resume_error", number(static_cast<double>(ar.resumeError))},
            {"snapshot", serializeGptMbSnapshot(ar.snapshot)}
        };
        if (ar.error != 0) {
            return emitOpError(out, cmd, ar.error, ar.detail, data);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    return emitUsageError(out, cmd, "Unknown subcommand for r9-gpt-mb: " + sub);
}

// ===========================================================================
// 2 & 3. r9-nvl-mb3-i2c (mode 3) & r9-nvl-mb3-ecsmb (mode 0)
// ===========================================================================
std::string serializeNvlMb3Snapshot(const core::R8NvlMb3Snapshot &s) {
    const auto &specs = core::r8NvlAuxRailSpecs();
    std::vector<std::string> auxItems;
    auxItems.reserve(specs.size());
    for (std::size_t i = 0; i < specs.size(); ++i) {
        auxItems.push_back(object({
            {"name", quote(specs[i].name)},
            {"address", quote(formatByteHex2(specs[i].address))},
            {"command", quote(formatByteHex2(specs[i].command))},
            {"raw", quote(formatByteHex2(s.auxRaw[i]))},
            {"mv", number(static_cast<double>(s.auxMv[i]))},
            {"error", number(static_cast<double>(s.auxErrors[i]))}
        }));
    }

    std::vector<std::string> labelItems;
    labelItems.reserve(s.labels.size());
    for (std::size_t i = 0; i < s.labels.size(); ++i) {
        const core::R8NvlMb3LabelEntry &lbl = s.labels[i];
        labelItems.push_back(object({
            {"object_name", quote(lbl.objectName)},
            {"caption", quote(lbl.caption)},
            {"text", quote(lbl.text)},
            {"hidden", boolean(lbl.hidden)},
            {"read_error", boolean(lbl.readError)}
        }));
    }

    return object({
        {"mode", number(static_cast<double>(s.rawMode))},
        {"error", number(static_cast<double>(s.error))},
        {"resume_error", number(static_cast<double>(s.resumeError))},
        {"failed_step", quote(s.failedStep)},
        {"vcore_mv", number(static_cast<double>(s.vcoreMv))},
        {"vccsa_mv", number(static_cast<double>(s.vccsaMv))},
        {"gt_mv", number(static_cast<double>(s.gtMv))},
        {"vcore_offset_mv", number(static_cast<double>(s.vcoreOffsetMv))},
        {"vcore_ll", number(static_cast<double>(s.vcoreLl))},
        {"vccsa_ll", number(static_cast<double>(s.vccsaLl))},
        {"vcore_ocp_a", number(static_cast<double>(s.vcoreOcpA))},
        {"vccsa_ocp_a", number(static_cast<double>(s.vccsaOcpA))},
        {"aux_rails", array(auxItems)},
        {"labels", array(labelItems)}
    });
}

bool parseNvlMode3TransportOpts(const R9CliOptions &opts,
                                core::R9LiveTransportConfig &cfg,
                                std::string &err) {
    if (opts.hasValue("--mmio-base")) {
        std::uint64_t mmioBase = 0;
        if (!opts.getHex64("--mmio-base", mmioBase, err, ~static_cast<std::uint64_t>(0), true)) {
            return false;
        }
        if (mmioBase == 0u) {
            err = "Invalid --mmio-base: must be non-zero";
            return false;
        }
        cfg.nvlI2cConfig.mmioBase = mmioBase;
    }
    if (opts.hasValue("--smbus-io-base") && opts.hasValue("--smbus-mmio-base")) {
        err = "Conflicting options: --smbus-io-base and --smbus-mmio-base";
        return false;
    }
    if (opts.hasValue("--smbus-io-base")) {
        std::uint64_t ioBase = 0;
        if (!opts.getHex64("--smbus-io-base", ioBase, err, 0xffffULL, true)) {
            return false;
        }
        if (ioBase == 0u || ioBase > 0xff00ULL) {
            err = "Invalid --smbus-io-base: out of valid 16-bit I/O window";
            return false;
        }
        cfg.mbSmbConfig.accessMode = core::R8MbSmbAccessMode::PortIo;
        cfg.mbSmbConfig.ioBase = static_cast<std::uint16_t>(ioBase);
    }
    if (opts.hasValue("--smbus-mmio-base")) {
        std::uint64_t smbMmio = 0;
        if (!opts.getHex64("--smbus-mmio-base", smbMmio, err, ~static_cast<std::uint64_t>(0), true)) {
            return false;
        }
        if (smbMmio == 0u) {
            err = "Invalid --smbus-mmio-base: must be non-zero";
            return false;
        }
        cfg.mbSmbConfig.accessMode = core::R8MbSmbAccessMode::Mmio;
        cfg.mbSmbConfig.mmioBase = smbMmio;
    }
    return true;
}

int runNvlMb3(int mode,
              const std::vector<std::string> &args,
              std::ostream &out,
              const BackendFactory &factory) {
    const std::string &cmd = args[0];
    if (args.size() < 2u) {
        return emitUsageError(
            out, cmd,
            "Missing subcommand for " + cmd +
            " (expected: refresh, apply-voltages, apply-tuning, save-vro, load-vro)");
    }
    const std::string &sub = args[1];
    const bool isI2cMode = (mode == 3);
    const std::vector<std::string> captureActions = isI2cMode
        ? std::vector<std::string>{"nvl-mb3-refresh", "nvl-mb3-mode3-apply", "nvl-mb3-profile"}
        : std::vector<std::string>{"nvl-mb3-refresh", "nvl-mb3-mode0-apply", "nvl-mb3-profile"};

    const auto appendBusKeys = [isI2cMode](std::vector<std::string> &keys) {
        if (isI2cMode) {
            keys.push_back("--mmio-base");
            keys.push_back("--smbus-io-base");
            keys.push_back("--smbus-mmio-base");
        }
    };

    if (sub == "refresh") {
        R9CliOptions opts;
        std::string err;
        std::vector<std::string> keys = {"--capture"};
        appendBusKeys(keys);
        if (parseCommandOptions(args, {"--json"}, keys, opts, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        core::R9LiveTransportConfig cfg;
        if (isI2cMode && !parseNvlMode3TransportOpts(opts, cfg, err)) {
            return emitUsageError(out, cmd, err);
        }
        if (opts.hasValue("--capture")) {
            return runOfflineCapture(cmd, sub, opts.getString("--capture"), captureActions, nullptr, out);
        }

        R9CliLazyHardware hw(factory, cfg);
        core::R9LiveTransportBundle bundle;
        if (hw.acquire(bundle, &err) != 0) {
            return emitOpError(out, cmd, hw.openError(), err, {
                {"subcommand", quote(sub)},
                {"mode", number(static_cast<double>(mode))},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        std::string cpuVendor;
        if (core::r9RequireIntelLiveHost(bundle, &cpuVendor) != 0) {
            return emitOpError(out, cmd, -ENODEV,
                               "Intel-only command refused on non-Intel host (" + cpuVendor + ")", {
                {"subcommand", quote(sub)},
                {"mode", number(static_cast<double>(mode))},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        core::R8NvlMb3Controller ctrl(mode, bundle.ec.get(), bundle.nvlI2c.get(),
                                      bundle.mbSmb.get(), bundle.ecSmbus.get(),
                                      core::R8PanelPolicy::SafeHardwareWrite);
        const core::R8NvlMb3Snapshot snap = ctrl.refresh();
        const Fields data = {
            {"subcommand", quote(sub)},
            {"mode", number(static_cast<double>(mode))},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"snapshot", serializeNvlMb3Snapshot(snap)}
        };
        if (snap.error != 0) {
            return emitOpError(out, cmd, snap.error,
                               "NVL MB3 refresh failed at " + snap.failedStep, data);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    if (sub == "apply-voltages") {
        R9CliOptions opts;
        std::string err;
        const std::vector<std::string> flags = {"--json", "--apply"};
        std::vector<std::string> keys = {
            "--capture",
            "--vcore", "--gt", "--vccsa", "--vccio",
            "--1v8-cpu", "--1v8-soc", "--1v8-quiet",
            "--vnnaon", "--mc-volt", "--1v8-a", "--0v85", "--1v25"
        };
        appendBusKeys(keys);
        if (parseCommandOptions(args, flags, keys, opts, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        core::R9LiveTransportConfig cfg;
        if (isI2cMode && !parseNvlMode3TransportOpts(opts, cfg, err)) {
            return emitUsageError(out, cmd, err);
        }

        core::R8NvlMb3VoltageEdits edits;
        std::map<std::string, std::string> captureEdits;
        unsigned editCount = 0u;

        struct VrmRailOpt {
            const char *opt;
            const char *control;
            std::int64_t maxMv;
            std::string *target;
        };
        const VrmRailOpt vrmOpts[3] = {
            {"--vcore", "lineEdit",    2400, &edits.vcore},
            {"--gt",    "lineEdit_16", 2000, &edits.gt},
            {"--vccsa", "lineEdit_2",  2000, &edits.vccsa}
        };
        for (std::size_t i = 0; i < 3u; ++i) {
            if (!opts.hasValue(vrmOpts[i].opt)) continue;
            std::int64_t val = 0;
            if (!opts.getInt64(vrmOpts[i].opt, val, err, 0, vrmOpts[i].maxMv, true)) {
                return emitUsageError(out, cmd, err);
            }
            if (val != 0 && val < 245) {
                return emitUsageError(
                    out, cmd,
                    std::string(vrmOpts[i].opt) + " must be 0 (auto) or in [245, " +
                    std::to_string(vrmOpts[i].maxMv) + "] mV");
            }
            const std::string dec = std::to_string(val);
            *(vrmOpts[i].target) = dec;
            captureEdits[vrmOpts[i].control] = dec;
            ++editCount;
        }

        const auto &auxSpecs = core::r8NvlAuxRailSpecs();
        struct AuxRailOpt {
            const char *opt;
            core::R8NvlAuxRailId id;
            std::string *target;
        };
        const AuxRailOpt auxOpts[9] = {
            {"--vnnaon",    core::R8NvlAuxRailId::VnnAon,       &edits.vnnaon},
            {"--vccio",     core::R8NvlAuxRailId::Vccio,        &edits.vccio},
            {"--mc-volt",   core::R8NvlAuxRailId::McVolt,       &edits.mcVolt},
            {"--1v8-cpu",   core::R8NvlAuxRailId::Rail1v8Cpu,   &edits.rail1v8Cpu},
            {"--1v8-quiet", core::R8NvlAuxRailId::Rail1v8Quiet, &edits.rail1v8Quiet},
            {"--1v8-soc",   core::R8NvlAuxRailId::Rail1v8Soc,   &edits.rail1v8Soc},
            {"--0v85",      core::R8NvlAuxRailId::Rail0v85,     &edits.rail0v85},
            {"--1v8-a",     core::R8NvlAuxRailId::Rail1v8A,     &edits.rail1v8A},
            {"--1v25",      core::R8NvlAuxRailId::Rail1v25,     &edits.rail1v25}
        };
        for (std::size_t i = 0; i < 9u; ++i) {
            if (!opts.hasValue(auxOpts[i].opt)) continue;
            const core::R8NvlAuxRailSpec &spec = auxSpecs[static_cast<std::size_t>(auxOpts[i].id)];
            std::int64_t val = 0;
            if (!opts.getInt64(auxOpts[i].opt, val, err, spec.safeMinMv, spec.safeMaxMv, true)) {
                return emitUsageError(out, cmd, err);
            }
            const std::string dec = std::to_string(val);
            *(auxOpts[i].target) = dec;
            captureEdits[spec.editName] = dec;
            ++editCount;
        }

        if (opts.hasValue("--capture")) {
            return runOfflineCapture(cmd, sub, opts.getString("--capture"), captureActions,
                                     captureEdits.empty() ? nullptr : &captureEdits, out);
        }
        if (r9RequireApplyFlag(opts, cmd + " " + sub, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        if (editCount == 0u) {
            return emitUsageError(out, cmd, "At least one voltage option is required for apply-voltages");
        }

        R9CliLazyHardware hw(factory, cfg);
        core::R9LiveTransportBundle bundle;
        if (hw.acquire(bundle, &err) != 0) {
            return emitOpError(out, cmd, hw.openError(), err, {
                {"subcommand", quote(sub)},
                {"mode", number(static_cast<double>(mode))},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        std::string cpuVendor;
        if (core::r9RequireIntelLiveHost(bundle, &cpuVendor) != 0) {
            return emitOpError(out, cmd, -ENODEV,
                               "Intel-only command refused on non-Intel host (" + cpuVendor + ")", {
                {"subcommand", quote(sub)},
                {"mode", number(static_cast<double>(mode))},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        core::R8NvlMb3Controller ctrl(mode, bundle.ec.get(), bundle.nvlI2c.get(),
                                      bundle.mbSmb.get(), bundle.ecSmbus.get(),
                                      core::R8PanelPolicy::SafeHardwareWrite);
        const core::R8NvlMb3ApplyResult ar = ctrl.applyVoltages(edits);
        const Fields data = {
            {"subcommand", quote(sub)},
            {"mode", number(static_cast<double>(mode))},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"writes_attempted", number(static_cast<double>(ar.writesAttempted))},
            {"invalid_control", quote(ar.invalidControl)},
            {"detail", quote(ar.detail)},
            {"resume_error", number(static_cast<double>(ar.resumeError))},
            {"snapshot", serializeNvlMb3Snapshot(ar.snapshot)}
        };
        if (ar.error != 0) {
            return emitOpError(out, cmd, ar.error, ar.detail, data);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    if (sub == "apply-tuning") {
        R9CliOptions opts;
        std::string err;
        const std::vector<std::string> flags = {"--json", "--apply"};
        std::vector<std::string> keys = {
            "--capture",
            "--vcore-offset", "--vcore-ll", "--vccsa-ll", "--vcore-ocp", "--vccsa-ocp"
        };
        appendBusKeys(keys);
        if (parseCommandOptions(args, flags, keys, opts, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        core::R9LiveTransportConfig cfg;
        if (isI2cMode && !parseNvlMode3TransportOpts(opts, cfg, err)) {
            return emitUsageError(out, cmd, err);
        }

        core::R8NvlMb3TuningEdits edits;
        std::map<std::string, std::string> captureEdits;
        unsigned editCount = 0u;
        struct TuningOptSpec {
            const char *opt;
            const char *control;
            std::int64_t minVal;
            std::int64_t maxVal;
            std::string *target;
        };
        const TuningOptSpec specs[5] = {
            {"--vcore-offset", "lineEdit_21", -640, 635,  &edits.vcoreOffset},
            {"--vcore-ll",     "lineEdit_8",  1,    7,    &edits.vcoreLl},
            {"--vccsa-ll",     "lineEdit_9",  1,    7,    &edits.vccsaLl},
            {"--vcore-ocp",    "lineEdit_10", 0,    1020, &edits.vcoreOcp},
            {"--vccsa-ocp",    "lineEdit_11", 0,    1020, &edits.vccsaOcp}
        };
        for (std::size_t i = 0; i < 5u; ++i) {
            if (!opts.hasValue(specs[i].opt)) continue;
            std::int64_t val = 0;
            if (!opts.getInt64(specs[i].opt, val, err, specs[i].minVal, specs[i].maxVal, true)) {
                return emitUsageError(out, cmd, err);
            }
            const std::string dec = std::to_string(val);
            *(specs[i].target) = dec;
            captureEdits[specs[i].control] = dec;
            ++editCount;
        }

        if (opts.hasValue("--capture")) {
            return runOfflineCapture(cmd, sub, opts.getString("--capture"), captureActions,
                                     captureEdits.empty() ? nullptr : &captureEdits, out);
        }
        if (r9RequireApplyFlag(opts, cmd + " " + sub, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        if (editCount == 0u) {
            return emitUsageError(out, cmd, "At least one tuning option is required for apply-tuning");
        }

        R9CliLazyHardware hw(factory, cfg);
        core::R9LiveTransportBundle bundle;
        if (hw.acquire(bundle, &err) != 0) {
            return emitOpError(out, cmd, hw.openError(), err, {
                {"subcommand", quote(sub)},
                {"mode", number(static_cast<double>(mode))},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        std::string cpuVendor;
        if (core::r9RequireIntelLiveHost(bundle, &cpuVendor) != 0) {
            return emitOpError(out, cmd, -ENODEV,
                               "Intel-only command refused on non-Intel host (" + cpuVendor + ")", {
                {"subcommand", quote(sub)},
                {"mode", number(static_cast<double>(mode))},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        core::R8NvlMb3Controller ctrl(mode, bundle.ec.get(), bundle.nvlI2c.get(),
                                      bundle.mbSmb.get(), bundle.ecSmbus.get(),
                                      core::R8PanelPolicy::SafeHardwareWrite);
        const core::R8NvlMb3ApplyResult ar = ctrl.applyTuning(edits);
        const Fields data = {
            {"subcommand", quote(sub)},
            {"mode", number(static_cast<double>(mode))},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"writes_attempted", number(static_cast<double>(ar.writesAttempted))},
            {"invalid_control", quote(ar.invalidControl)},
            {"detail", quote(ar.detail)},
            {"resume_error", number(static_cast<double>(ar.resumeError))},
            {"snapshot", serializeNvlMb3Snapshot(ar.snapshot)}
        };
        if (ar.error != 0) {
            return emitOpError(out, cmd, ar.error, ar.detail, data);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    if (sub == "save-vro") {
        R9CliOptions opts;
        std::string err;
        std::vector<std::string> keys = {"--capture", "--file"};
        appendBusKeys(keys);
        if (parseCommandOptions(args, {"--json"}, keys, opts, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        core::R9LiveTransportConfig cfg;
        if (isI2cMode && !parseNvlMode3TransportOpts(opts, cfg, err)) {
            return emitUsageError(out, cmd, err);
        }
        const bool hasFile = opts.hasValue("--file");
        const std::string filePath = opts.getString("--file");
        if (hasFile && filePath.find('\0') != std::string::npos) {
            return emitUsageError(out, cmd, "Invalid --file path");
        }
        if (opts.hasValue("--capture")) {
            return runOfflineCapture(cmd, sub, opts.getString("--capture"), captureActions, nullptr, out);
        }

        R9CliLazyHardware hw(factory, cfg);
        core::R9LiveTransportBundle bundle;
        if (hw.acquire(bundle, &err) != 0) {
            return emitOpError(out, cmd, hw.openError(), err, {
                {"subcommand", quote(sub)},
                {"mode", number(static_cast<double>(mode))},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        std::string cpuVendor;
        if (core::r9RequireIntelLiveHost(bundle, &cpuVendor) != 0) {
            return emitOpError(out, cmd, -ENODEV,
                               "Intel-only command refused on non-Intel host (" + cpuVendor + ")", {
                {"subcommand", quote(sub)},
                {"mode", number(static_cast<double>(mode))},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        core::R8NvlMb3Controller ctrl(mode, bundle.ec.get(), bundle.nvlI2c.get(),
                                      bundle.mbSmb.get(), bundle.ecSmbus.get(),
                                      core::R8PanelPolicy::SafeHardwareWrite);
        std::string csvOut;
        std::string detail;
        const int rc = ctrl.saveProfileCsv(csvOut, &detail);
        if (rc != 0) {
            return emitOpError(out, cmd, rc, detail, {
                {"subcommand", quote(sub)},
                {"mode", number(static_cast<double>(mode))},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)}
            });
        }
        if (hasFile) {
            std::ofstream ofs(filePath.c_str(), std::ios::binary | std::ios::trunc);
            if (!ofs) {
                return emitOpError(out, cmd, -EIO, "Failed to open output .vro file: " + filePath, {
                    {"subcommand", quote(sub)},
                    {"mode", number(static_cast<double>(mode))},
                    {"file", quote(filePath)}
                });
            }
            ofs.write(csvOut.data(), static_cast<std::streamsize>(csvOut.size()));
            ofs.flush();
            if (!ofs) {
                return emitOpError(out, cmd, -EIO, "Failed to write output .vro file: " + filePath, {
                    {"subcommand", quote(sub)},
                    {"mode", number(static_cast<double>(mode))},
                    {"file", quote(filePath)}
                });
            }
        }
        const Fields data = {
            {"subcommand", quote(sub)},
            {"mode", number(static_cast<double>(mode))},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"file", hasFile ? quote(filePath) : std::string("null")},
            {"row_count", number(static_cast<double>(core::R8NvlMb3VroProfile::kRowCount))},
            {"detail", quote(detail)},
            {"vro_csv", quote(csvOut)}
        };
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    if (sub == "load-vro") {
        R9CliOptions opts;
        std::string err;
        const std::vector<std::string> flags = {"--json", "--apply"};
        std::vector<std::string> keys = {"--capture", "--file"};
        appendBusKeys(keys);
        if (parseCommandOptions(args, flags, keys, opts, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        core::R9LiveTransportConfig cfg;
        if (isI2cMode && !parseNvlMode3TransportOpts(opts, cfg, err)) {
            return emitUsageError(out, cmd, err);
        }

        const bool hasCapture = opts.hasValue("--capture");
        const bool hasFile = opts.hasValue("--file");
        std::string csvText;
        std::map<std::string, std::string> captureEdits;

        if (!hasCapture) {
            if (r9RequireApplyFlag(opts, cmd + " " + sub, err) != 0) {
                return emitUsageError(out, cmd, err);
            }
            if (!hasFile) {
                return emitUsageError(out, cmd, "Missing required option: --file");
            }
        }

        if (hasFile) {
            const std::string filePath = opts.getString("--file");
            const int readRc = r9ReadCaptureFileText(filePath, csvText, err);
            if (readRc != 0) {
                if (readRc == -EINVAL) return emitUsageError(out, cmd, err);
                return emitOpError(out, cmd, readRc, err, {
                    {"subcommand", quote(sub)},
                    {"mode", number(static_cast<double>(mode))},
                    {"offline", boolean(hasCapture)},
                    {"hardware_accessed", boolean(false)},
                    {"file", quote(filePath)}
                });
            }
            // Validate full 14-row .vro schema & safe hardware limits BEFORE acquiring hardware!
            const core::R8NvlMb3VroParseResult parsed = core::r8NvlParseVroCsv(csvText);
            if (parsed.error != 0) {
                return emitUsageError(out, cmd, parsed.detail);
            }
            const int vcoreMv = static_cast<int>(parsed.profile.rows[0]);
            const int vccsaMv = static_cast<int>(parsed.profile.rows[1]);
            const int vcoreLl = static_cast<int>(parsed.profile.rows[4]);
            if ((vcoreMv != 0 && vcoreMv < 245) || (vccsaMv != 0 && vccsaMv < 245)) {
                return emitUsageError(out, cmd, "Profile Vcore/VCCSA below 245 mV minimum");
            }
            if (vcoreLl < 1 || vcoreLl > 7) {
                return emitUsageError(out, cmd, "Profile VCore LL must be 1..7");
            }
            captureEdits["vro_csv"] = csvText;
        }

        if (hasCapture) {
            return runOfflineCapture(cmd, sub, opts.getString("--capture"), captureActions,
                                     captureEdits.empty() ? nullptr : &captureEdits, out);
        }

        R9CliLazyHardware hw(factory, cfg);
        core::R9LiveTransportBundle bundle;
        if (hw.acquire(bundle, &err) != 0) {
            return emitOpError(out, cmd, hw.openError(), err, {
                {"subcommand", quote(sub)},
                {"mode", number(static_cast<double>(mode))},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        std::string cpuVendor;
        if (core::r9RequireIntelLiveHost(bundle, &cpuVendor) != 0) {
            return emitOpError(out, cmd, -ENODEV,
                               "Intel-only command refused on non-Intel host (" + cpuVendor + ")", {
                {"subcommand", quote(sub)},
                {"mode", number(static_cast<double>(mode))},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        core::R8NvlMb3Controller ctrl(mode, bundle.ec.get(), bundle.nvlI2c.get(),
                                      bundle.mbSmb.get(), bundle.ecSmbus.get(),
                                      core::R8PanelPolicy::SafeHardwareWrite);
        const core::R8NvlMb3ApplyResult ar = ctrl.loadProfileCsv(csvText);
        const Fields data = {
            {"subcommand", quote(sub)},
            {"mode", number(static_cast<double>(mode))},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"file", quote(opts.getString("--file"))},
            {"writes_attempted", number(static_cast<double>(ar.writesAttempted))},
            {"detail", quote(ar.detail)},
            {"resume_error", number(static_cast<double>(ar.resumeError))},
            {"snapshot", serializeNvlMb3Snapshot(ar.snapshot)}
        };
        if (ar.error != 0) {
            return emitOpError(out, cmd, ar.error, ar.detail, data);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    return emitUsageError(out, cmd, "Unknown subcommand for " + cmd + ": " + sub);
}

// ===========================================================================
// 4. r9-mount-compass (ReadOnly, 8-zone NVL Pressure Monitor)
// ===========================================================================
const char *forceProtocolName(core::R8ForceSensorProtocol p) {
    return (p == core::R8ForceSensorProtocol::Legacy4ZoneEcPage3)
        ? "legacy_4zone_ec_page3"
        : "nvl_8zone_ec_page2";
}

const char *forceEditionName(core::R8ForceSensorEdition ed) {
    switch (ed) {
    case core::R8ForceSensorEdition::LegacyLinuxElf: return "linux";
    case core::R8ForceSensorEdition::LinuxElfR8: return "linux-r8";
    case core::R8ForceSensorEdition::WindowsPe: return "windows";
    }
    return "linux";
}

bool parseForceEdition(const std::string &text, core::R8ForceSensorEdition &out) {
    const std::string low = lowerAscii(text);
    if (low == "linux" || low == "legacy" || low == "4zone") {
        out = core::R8ForceSensorEdition::LegacyLinuxElf;
        return true;
    }
    if (low == "linux-r8" || low == "nvl" || low == "8zone") {
        out = core::R8ForceSensorEdition::LinuxElfR8;
        return true;
    }
    if (low == "windows") {
        out = core::R8ForceSensorEdition::WindowsPe;
        return true;
    }
    return false;
}

int runMountCompass(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory,
                    bool overrideDmiBoard,
                    const std::string &dmiBoardOverride) {
    const std::string &cmd = args[0];
    if (args.size() < 2u) {
        return emitUsageError(
            out, cmd,
            "Missing subcommand for r9-mount-compass (expected: poll, spec)");
    }
    const std::string &sub = args[1];
    const std::vector<std::string> captureActions = {
        "nvl-pressure-chart", "force-sensor-compat-dispatch"
    };

    if (sub == "spec") {
        R9CliOptions opts;
        std::string err;
        if (parseCommandOptions(args, {"--json"}, {"--capture", "--baseboard"}, opts, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        if (opts.hasValue("--capture")) {
            return runOfflineCapture(cmd, sub, opts.getString("--capture"), captureActions, nullptr, out);
        }

        const core::R8ForceSensorDispatchSpec spec =
            core::r8ForceSensorDispatch(core::R8ForceSensorEdition::LinuxElfR8);
        const auto &offsets = core::r8NvlPressureEcOffsets();
        const auto &refLines = core::r8NvlPressureRefLines();
        const auto &stops = core::r8NvlPressureGradientStops(core::R8PanelPolicy::SafeHardwareWrite);

        std::vector<std::string> zones;
        zones.reserve(spec.zoneNames.size());
        for (std::size_t i = 0; i < spec.zoneNames.size(); ++i) {
            zones.push_back(object({
                {"index", number(static_cast<double>(i))},
                {"name", quote(spec.zoneNames[i])},
                {"ec_offset", quote(formatByteHex2(offsets[i]))}
            }));
        }

        std::vector<std::string> guides;
        guides.reserve(refLines.size());
        for (std::size_t i = 0; i < refLines.size(); ++i) {
            guides.push_back(object({
                {"percent", number(static_cast<double>(refLines[i].percent))},
                {"label", quote(refLines[i].label)}
            }));
        }

        std::vector<std::string> gradItems;
        gradItems.reserve(stops.size());
        for (std::size_t i = 0; i < stops.size(); ++i) {
            gradItems.push_back(object({
                {"position", number(stops[i].position)},
                {"color_hex", quote(formatRgbHex(stops[i].color.r, stops[i].color.g, stops[i].color.b))}
            }));
        }

        Fields data = {
            {"subcommand", quote(sub)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"edition", quote(forceEditionName(spec.edition))},
            {"protocol", quote(forceProtocolName(spec.protocol))},
            {"widget_class", quote(spec.widgetClass)},
            {"window_title", quote(spec.windowTitle)},
            {"window_width", number(static_cast<double>(spec.windowWidth))},
            {"window_height", number(static_cast<double>(spec.windowHeight))},
            {"zone_count", number(static_cast<double>(spec.zoneCount))},
            {"overlay_vector_size", number(static_cast<double>(spec.overlayVectorSize))},
            {"poll_interval_ms", number(static_cast<double>(spec.pollIntervalMs))},
            {"supports_led_mode", boolean(spec.supportsLedMode)},
            {"unit_suffix", quote(spec.unitSuffix)},
            {"ec_bank", number(static_cast<double>(core::R8NvlPressureEngine::kEcBank))},
            {"zones", array(zones)},
            {"guide_lines", array(guides)},
            {"gradient_stops", array(gradItems)}
        };
        if (opts.hasValue("--baseboard")) {
            const std::string bb = opts.getString("--baseboard");
            data.push_back(std::make_pair(std::string("baseboard_product"), quote(bb)));
            data.push_back(std::make_pair(
                std::string("menu_visible"),
                boolean(core::r8ForceSensorMenuVisible(core::R8ForceSensorEdition::LinuxElfR8, bb))));
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    if (sub == "poll") {
        R9CliOptions opts;
        std::string err;
        if (parseCommandOptions(args, {"--json"}, {"--capture"}, opts, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        if (opts.hasValue("--capture")) {
            return runOfflineCapture(cmd, sub, opts.getString("--capture"), captureActions, nullptr, out);
        }

        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        if (hw.acquire(bundle, &err) != 0) {
            return emitOpError(out, cmd, hw.openError(), err, {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        if (overrideDmiBoard) {
            bundle.dmiBoardName = dmiBoardOverride;
        }
        if (!bundle.dmiBoardName.empty() &&
            !core::r8ForceSensorMenuVisible(core::R8ForceSensorEdition::LinuxElfR8,
                                            bundle.dmiBoardName)) {
            return emitOpError(
                out, cmd, -ENODEV,
                "Mount Compass hardware is not supported on motherboard '" +
                bundle.dmiBoardName + "' (requires Z990 APEX/EXTREME)",
                {
                    {"subcommand", quote(sub)},
                    {"offline", boolean(false)},
                    {"hardware_accessed", boolean(false)},
                    {"baseboard_product", quote(bundle.dmiBoardName)}
                });
        }
        if (!bundle.ec || !bundle.clock) {
            return emitOpError(out, cmd, -ENODEV, "Missing EC transport", {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }

        core::R8NvlPressureEngine engine;
        const int rc = engine.pollOnce(*bundle.ec, *bundle.clock);
        const core::R8NvlPressureFrame &frame = engine.frame();
        const auto &names = core::r8NvlPressureSensorNames();
        const auto &offsets = core::r8NvlPressureEcOffsets();

        std::vector<std::string> zones;
        zones.reserve(8u);
        for (std::size_t i = 0; i < 8u; ++i) {
            const core::R8RgbColor &c = frame.colors[i];
            zones.push_back(object({
                {"index", number(static_cast<double>(i))},
                {"name", quote(names[i])},
                {"ec_offset", quote(formatByteHex2(offsets[i]))},
                {"bar_percent", number(static_cast<double>(frame.barValues[i]))},
                {"display_percent", number(static_cast<double>(frame.displayValues[i]))},
                {"valid", boolean(frame.valid[i])},
                {"color_hex", quote(formatRgbHex(c.r, c.g, c.b))},
                {"r", number(static_cast<double>(c.r))},
                {"g", number(static_cast<double>(c.g))},
                {"b", number(static_cast<double>(c.b))}
            }));
        }

        const Fields data = {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"protocol", quote("nvl_8zone_ec_page2")},
            {"ec_bank", number(static_cast<double>(core::R8NvlPressureEngine::kEcBank))},
            {"stale", boolean(frame.stale)},
            {"flush_count", number(static_cast<double>(frame.flushCount))},
            {"zones", array(zones)}
        };
        if (rc != 0) {
            return emitOpError(out, cmd, rc, "Mount Compass EC poll failed: " + r9ErrnoMessage(rc), data);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    return emitUsageError(out, cmd, "Unknown subcommand for r9-mount-compass: " + sub);
}

// ===========================================================================
// 5. r9-force-sensor (4-Zone Legacy Compatibility + LED Mode Control)
// ===========================================================================
bool parseForceLedMode(const std::string &text, int &modeOut) {
    std::int64_t num = 0;
    if (R9CliOptions::parseInt64(text, num, 0, 3)) {
        modeOut = static_cast<int>(num);
        return true;
    }
    const std::string low = lowerAscii(text);
    if (low == "combined") { modeOut = 0; return true; }
    if (low == "blinking") { modeOut = 1; return true; }
    if (low == "brightness") { modeOut = 2; return true; }
    if (low == "disabled" || low == "off") { modeOut = 3; return true; }
    return false;
}

int runForceSensor(const std::vector<std::string> &args,
                   std::ostream &out,
                   const BackendFactory &factory,
                   bool overrideDmiBoard,
                   const std::string &dmiBoardOverride) {
    const std::string &cmd = args[0];
    if (args.size() < 2u) {
        return emitUsageError(
            out, cmd,
            "Missing subcommand for r9-force-sensor (expected: poll, spec, led-get, led-set)");
    }
    const std::string &sub = args[1];
    const std::vector<std::string> captureActions = {
        "old-pressure-chart", "force-sensor-compat-dispatch",
        "force-sensor-legacy-poll", "force-sensor-legacy-led"
    };

    if (sub == "spec") {
        R9CliOptions opts;
        std::string err;
        if (parseCommandOptions(args, {"--json"}, {"--capture", "--edition", "--baseboard"}, opts, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        core::R8ForceSensorEdition edition = core::R8ForceSensorEdition::LegacyLinuxElf;
        if (opts.hasValue("--edition") && !parseForceEdition(opts.getString("--edition"), edition)) {
            return emitUsageError(out, cmd, "Invalid --edition (expected: linux, linux-r8, windows)");
        }
        if (opts.hasValue("--capture")) {
            return runOfflineCapture(cmd, sub, opts.getString("--capture"), captureActions, nullptr, out);
        }

        const core::R8ForceSensorDispatchSpec spec = core::r8ForceSensorDispatch(edition);
        std::vector<std::string> zones;
        zones.reserve(spec.zoneNames.size());
        for (std::size_t i = 0; i < spec.zoneNames.size(); ++i) {
            zones.push_back(quote(spec.zoneNames[i]));
        }
        std::vector<std::string> guides;
        guides.reserve(spec.guideLines.size());
        for (std::size_t i = 0; i < spec.guideLines.size(); ++i) {
            guides.push_back(object({
                {"percent", number(static_cast<double>(spec.guideLines[i].percent))},
                {"label", quote(spec.guideLines[i].label)}
            }));
        }
        const auto &ledNames = core::r8ForceSensorLegacyLedModeNames();
        std::vector<std::string> ledItems;
        ledItems.reserve(ledNames.size());
        for (std::size_t i = 0; i < ledNames.size(); ++i) {
            ledItems.push_back(object({
                {"mode", number(static_cast<double>(i))},
                {"name", quote(ledNames[i])}
            }));
        }

        Fields data = {
            {"subcommand", quote(sub)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"edition", quote(forceEditionName(spec.edition))},
            {"protocol", quote(forceProtocolName(spec.protocol))},
            {"widget_class", quote(spec.widgetClass)},
            {"window_title", quote(spec.windowTitle)},
            {"window_width", number(static_cast<double>(spec.windowWidth))},
            {"window_height", number(static_cast<double>(spec.windowHeight))},
            {"zone_count", number(static_cast<double>(spec.zoneCount))},
            {"overlay_vector_size", number(static_cast<double>(spec.overlayVectorSize))},
            {"poll_interval_ms", number(static_cast<double>(spec.pollIntervalMs))},
            {"supports_led_mode", boolean(spec.supportsLedMode)},
            {"unit_suffix", quote(spec.unitSuffix)},
            {"zones", array(zones)},
            {"guide_lines", array(guides)},
            {"led_modes", array(ledItems)}
        };
        if (opts.hasValue("--baseboard")) {
            const std::string bb = opts.getString("--baseboard");
            data.push_back(std::make_pair(std::string("baseboard_product"), quote(bb)));
            data.push_back(std::make_pair(
                std::string("menu_visible"),
                boolean(core::r8ForceSensorMenuVisible(edition, bb))));
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    if (sub == "poll" || sub == "led-get") {
        R9CliOptions opts;
        std::string err;
        if (parseCommandOptions(args, {"--json"}, {"--capture", "--edition"}, opts, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        core::R8ForceSensorEdition edition = core::R8ForceSensorEdition::LegacyLinuxElf;
        if (opts.hasValue("--edition") && !parseForceEdition(opts.getString("--edition"), edition)) {
            return emitUsageError(out, cmd, "Invalid --edition (expected: linux, linux-r8, windows)");
        }
        if (opts.hasValue("--capture")) {
            return runOfflineCapture(cmd, sub, opts.getString("--capture"), captureActions, nullptr, out);
        }
        const core::R8ForceSensorDispatchSpec spec = core::r8ForceSensorDispatch(edition);
        if (sub == "led-get" && !spec.supportsLedMode) {
            return emitOpError(out, cmd, -EOPNOTSUPP,
                               "LED mode is not supported for edition '" +
                               std::string(forceEditionName(edition)) + "'",
                               {
                                   {"subcommand", quote(sub)},
                                   {"edition", quote(forceEditionName(edition))},
                                   {"offline", boolean(false)},
                                   {"hardware_accessed", boolean(false)}
                               });
        }

        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        if (hw.acquire(bundle, &err) != 0) {
            return emitOpError(out, cmd, hw.openError(), err, {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        if (overrideDmiBoard) {
            bundle.dmiBoardName = dmiBoardOverride;
        }
        if (!bundle.dmiBoardName.empty() &&
            !core::r8ForceSensorMenuVisible(edition, bundle.dmiBoardName)) {
            return emitOpError(
                out, cmd, -ENODEV,
                "Force Sensor hardware is not supported on motherboard '" +
                bundle.dmiBoardName + "' for edition '" +
                std::string(forceEditionName(edition)) + "'",
                {
                    {"subcommand", quote(sub)},
                    {"edition", quote(forceEditionName(edition))},
                    {"offline", boolean(false)},
                    {"hardware_accessed", boolean(false)},
                    {"baseboard_product", quote(bundle.dmiBoardName)}
                });
        }
        core::R8ForceSensorCompatController ctrl(bundle.ec.get(), edition);
        const auto &ledNames = core::r8ForceSensorLegacyLedModeNames();

        if (sub == "led-get") {
            int mode = -1;
            const int rc = ctrl.readLedMode(mode);
            const std::string modeName = (mode >= 0 && mode <= 3)
                ? std::string(ledNames[static_cast<std::size_t>(mode)])
                : std::string();
            const Fields data = {
                {"subcommand", quote(sub)},
                {"edition", quote(forceEditionName(edition))},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"ec_bank", number(1.0)},
                {"ec_offset", quote("0xa0")},
                {"led_mode", number(static_cast<double>(mode))},
                {"led_mode_name", quote(modeName)}
            };
            if (rc != 0) {
                return emitOpError(out, cmd, rc, "Failed to read force sensor LED mode", data);
            }
            return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
        }

        const core::R8ForceSensorPollResult pr = ctrl.poll();
        std::vector<std::string> zones;
        zones.reserve(pr.zones.size());
        for (std::size_t i = 0; i < pr.zones.size(); ++i) {
            const core::R8ForceSensorZoneSample &z = pr.zones[i];
            zones.push_back(object({
                {"index", number(static_cast<double>(i))},
                {"name", quote(z.name)},
                {"percent", number(static_cast<double>(z.percent))},
                {"millivolts", number(static_cast<double>(z.millivolts))},
                {"gf_per_cm2", number(static_cast<double>(z.gfPerCm2))},
                {"color_hex", quote(formatRgbHex(z.color.r, z.color.g, z.color.b))},
                {"r", number(static_cast<double>(z.color.r))},
                {"g", number(static_cast<double>(z.color.g))},
                {"b", number(static_cast<double>(z.color.b))}
            }));
        }
        const std::string ledName = (pr.ledMode >= 0 && pr.ledMode <= 3)
            ? std::string(ledNames[static_cast<std::size_t>(pr.ledMode)])
            : std::string();
        const Fields data = {
            {"subcommand", quote(sub)},
            {"edition", quote(forceEditionName(edition))},
            {"protocol", quote(forceProtocolName(pr.protocol))},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"led_mode", number(static_cast<double>(pr.ledMode))},
            {"led_mode_name", quote(ledName)},
            {"zones", array(zones)}
        };
        if (pr.error != 0) {
            return emitOpError(out, cmd, pr.error, "Force sensor EC poll failed", data);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    if (sub == "led-set") {
        R9CliOptions opts;
        std::string err;
        if (parseCommandOptions(args, {"--json", "--apply"},
                                {"--capture", "--edition", "--mode"}, opts, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        core::R8ForceSensorEdition edition = core::R8ForceSensorEdition::LegacyLinuxElf;
        if (opts.hasValue("--edition") && !parseForceEdition(opts.getString("--edition"), edition)) {
            return emitUsageError(out, cmd, "Invalid --edition (expected: linux, linux-r8, windows)");
        }
        int mode = 0;
        std::map<std::string, std::string> captureEdits;
        const bool hasMode = opts.hasValue("--mode");
        if (hasMode) {
            if (!parseForceLedMode(opts.getString("--mode"), mode)) {
                return emitUsageError(
                    out, cmd,
                    "Invalid --mode (expected 0..3 or combined|blinking|brightness|disabled)");
            }
            captureEdits["led_mode"] = std::to_string(mode);
        }

        if (opts.hasValue("--capture")) {
            return runOfflineCapture(cmd, sub, opts.getString("--capture"), captureActions,
                                     captureEdits.empty() ? nullptr : &captureEdits, out);
        }
        if (r9RequireApplyFlag(opts, cmd + " " + sub, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        if (!hasMode) {
            return emitUsageError(out, cmd, "Missing required option: --mode");
        }
        const core::R8ForceSensorDispatchSpec spec = core::r8ForceSensorDispatch(edition);
        if (!spec.supportsLedMode) {
            return emitOpError(out, cmd, -EOPNOTSUPP,
                               "LED mode write is not supported for edition '" +
                               std::string(forceEditionName(edition)) + "'",
                               {
                                   {"subcommand", quote(sub)},
                                   {"edition", quote(forceEditionName(edition))},
                                   {"offline", boolean(false)},
                                   {"hardware_accessed", boolean(false)}
                               });
        }

        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        if (hw.acquire(bundle, &err) != 0) {
            return emitOpError(out, cmd, hw.openError(), err, {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        if (overrideDmiBoard) {
            bundle.dmiBoardName = dmiBoardOverride;
        }
        if (!bundle.dmiBoardName.empty() &&
            !core::r8ForceSensorMenuVisible(edition, bundle.dmiBoardName)) {
            return emitOpError(
                out, cmd, -ENODEV,
                "Force Sensor hardware is not supported on motherboard '" +
                bundle.dmiBoardName + "' for edition '" +
                std::string(forceEditionName(edition)) + "'",
                {
                    {"subcommand", quote(sub)},
                    {"edition", quote(forceEditionName(edition))},
                    {"offline", boolean(false)},
                    {"hardware_accessed", boolean(false)},
                    {"baseboard_product", quote(bundle.dmiBoardName)}
                });
        }
        core::R8ForceSensorCompatController ctrl(bundle.ec.get(), edition);
        const int rc = ctrl.writeLedMode(mode);
        int readback = -1;
        int rbRc = 0;
        if (rc == 0) {
            rbRc = ctrl.readLedMode(readback);
        }
        const auto &ledNames = core::r8ForceSensorLegacyLedModeNames();
        const std::string reqName = ledNames[static_cast<std::size_t>(mode)];
        const std::string rbName = (readback >= 0 && readback <= 3)
            ? std::string(ledNames[static_cast<std::size_t>(readback)])
            : std::string();
        const Fields data = {
            {"subcommand", quote(sub)},
            {"edition", quote(forceEditionName(edition))},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"ec_bank", number(1.0)},
            {"ec_offset", quote("0xa0")},
            {"requested_mode", number(static_cast<double>(mode))},
            {"requested_mode_name", quote(reqName)},
            {"readback_mode", number(static_cast<double>(readback))},
            {"readback_mode_name", quote(rbName)}
        };
        if (rc != 0) {
            return emitOpError(out, cmd, rc, "Failed to write force sensor LED mode", data);
        }
        if (rbRc != 0) {
            return emitOpError(out, cmd, rbRc, "Failed to verify force sensor LED mode readback", data);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    return emitUsageError(out, cmd, "Unknown subcommand for r9-force-sensor: " + sub);
}

// ===========================================================================
// 6. r9-dram-rgb (ENE Aura DRAM RGB Controller)
// ===========================================================================
// Bridges ENE Aura's 1-byte Send Byte command (`writeBlock(addr, &cmd, 1, nullptr, 0)`)
// across SMBus transports whose `writeBlock` requires non-empty payload bytes
// (such as PCH SMBus `R8MbSmbTransport` and `R8EcSmbusTransport`), while forwarding
// natively to I2C transports (`R8NvlI2cMaster`, Linux `/dev/i2c-N`).
class DramRgbSendByteAdapter final : public core::R8SmbusI2cTransport {
public:
    explicit DramRgbSendByteAdapter(core::R8SmbusI2cTransport *inner) : inner_(inner) {}

    core::R8BusProbeStatus probeAddress(std::uint8_t address, core::R8BusStatus *diag) override {
        if (!inner_) {
            if (diag) { *diag = core::R8BusStatus(); diag->error = -ENODEV; }
            return core::R8BusProbeStatus::BusError;
        }
        return inner_->probeAddress(address, diag);
    }
    int readByte(std::uint8_t address, std::uint8_t command,
                 std::uint8_t &out, core::R8BusStatus *diag) override {
        return inner_ ? inner_->readByte(address, command, out, diag) : -ENODEV;
    }
    int writeByte(std::uint8_t address, std::uint8_t command,
                  std::uint8_t value, core::R8BusStatus *diag) override {
        return inner_ ? inner_->writeByte(address, command, value, diag) : -ENODEV;
    }
    int readWord(std::uint8_t address, std::uint8_t command,
                 std::uint16_t &out, core::R8BusStatus *diag) override {
        return inner_ ? inner_->readWord(address, command, out, diag) : -ENODEV;
    }
    int writeWord(std::uint8_t address, std::uint8_t command,
                  std::uint16_t value, core::R8BusStatus *diag) override {
        return inner_ ? inner_->writeWord(address, command, value, diag) : -ENODEV;
    }
    int readBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                  std::uint8_t *out, std::size_t outLen, core::R8BusStatus *diag) override {
        return inner_ ? inner_->readBlock(address, cmd, cmdLen, out, outLen, diag) : -ENODEV;
    }
    int writeBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen, core::R8BusStatus *diag) override {
        if (!inner_) return -ENODEV;
        if (cmd != nullptr && cmdLen == 1u && dataLen == 0u) {
            if (auto *fch = dynamic_cast<core::R8AmdFchSmbTransport *>(inner_)) {
                return fch->txRx(address, cmd, 1u, nullptr, 0u, diag);
            }
        }
        const int rc = inner_->writeBlock(address, cmd, cmdLen, data, dataLen, diag);
        if ((rc == -EINVAL || rc == -EOPNOTSUPP) &&
            cmd != nullptr && cmdLen == 1u && dataLen == 0u) {
            return inner_->writeByte(address, cmd[0], 0x00u, diag);
        }
        return rc;
    }
    int resetController() override {
        return inner_ ? inner_->resetController() : -ENODEV;
    }

private:
    core::R8SmbusI2cTransport *inner_;
};

bool isAmdHostPlatform(const core::R9LiveTransportBundle &bundle) {
    if (!bundle.lowLevel) return false;
    std::uint32_t idReg = 0u;
    if (bundle.lowLevel->pciRead(0u, 0u, 0u, 0x00u, 4, idReg) != 0) {
        return false;
    }
    const std::uint16_t vendor = static_cast<std::uint16_t>(idReg & 0xFFFFu);
    return (vendor == 0x1022u || vendor == 0x1002u);
}

#ifdef __linux__
bool hasLinuxPiix4I2cAdapter() {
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
            if (lowerAscii(line).find("piix4") != std::string::npos) {
                found = true;
                break;
            }
        }
    }
    ::closedir(dir);
    return found;
}
#endif

enum class DramRgbBusKind {
    Auto,
    Amd,
    AmdFchSmb,
    MbSmb,
    EcSmb,
    NvlI2c,
    I2cDev
};

bool parseDramRgbBus(const std::string &text, DramRgbBusKind &out) {
    const std::string low = lowerAscii(text);
    if (low == "auto") { out = DramRgbBusKind::Auto; return true; }
    if (low == "amd") { out = DramRgbBusKind::Amd; return true; }
    if (low == "amd-fch-smb" || low == "amd-fch" || low == "fchsmb" || low == "fch-smb") {
        out = DramRgbBusKind::AmdFchSmb;
        return true;
    }
    if (low == "mbsmb" || low == "mb-smb" || low == "pchsmb" || low == "smbus" || low == "intel") {
        out = DramRgbBusKind::MbSmb;
        return true;
    }
    if (low == "ecsmb" || low == "ec-smbus" || low == "ec") { out = DramRgbBusKind::EcSmb; return true; }
    if (low == "nvl-i2c" || low == "nvli2c") { out = DramRgbBusKind::NvlI2c; return true; }
    if (low == "i2c" || low == "i2c-dev") { out = DramRgbBusKind::I2cDev; return true; }
    return false;
}

const char *dramRgbBusName(DramRgbBusKind kind) {
    switch (kind) {
    case DramRgbBusKind::Auto: return "auto";
    case DramRgbBusKind::Amd: return "amd";
    case DramRgbBusKind::AmdFchSmb: return "amd-fch-smb";
    case DramRgbBusKind::MbSmb: return "mbsmb";
    case DramRgbBusKind::EcSmb: return "ecsmb";
    case DramRgbBusKind::NvlI2c: return "nvl-i2c";
    case DramRgbBusKind::I2cDev: return "i2c";
    }
    return "auto";
}

bool parseDramRgbMode(const std::string &text, core::R8DramRgbMode &out) {
    const std::string low = lowerAscii(text);
    if (low == "dark" || low == "off" || low == "0") { out = core::R8DramRgbMode::Dark; return true; }
    if (low == "static" || low == "1") { out = core::R8DramRgbMode::Static; return true; }
    if (low == "static-pulsate" || low == "pulsate" || low == "2") { out = core::R8DramRgbMode::StaticPulsate; return true; }
    if (low == "running-random" || low == "running" || low == "random" || low == "3") { out = core::R8DramRgbMode::RunningRandom; return true; }
    return false;
}

const char *dramRgbModeName(core::R8DramRgbMode mode) {
    switch (mode) {
    case core::R8DramRgbMode::Dark: return "dark";
    case core::R8DramRgbMode::Static: return "static";
    case core::R8DramRgbMode::StaticPulsate: return "static-pulsate";
    case core::R8DramRgbMode::RunningRandom: return "running-random";
    }
    return "dark";
}

bool parseDramRgbSlotOpt(const std::string &text, int &slotOut) {
    const std::string low = lowerAscii(text);
    if (low == "all" || low == "synch" || low == "sync" || low == "-1") {
        slotOut = -1;
        return true;
    }
    std::int64_t idx = 0;
    if (R9CliOptions::parseInt64(text, idx, 0, 7)) {
        slotOut = static_cast<int>(idx);
        return true;
    }
    return false;
}

std::string serializeDramRgbSlots(const std::vector<core::R8DramRgbSlot> &slots) {
    std::vector<std::string> items;
    items.reserve(slots.size());
    for (std::size_t i = 0; i < slots.size(); ++i) {
        items.push_back(object({
            {"slot_index", number(static_cast<double>(slots[i].slotIndex))},
            {"spd_addr", quote(formatByteHex2(slots[i].spdAddr))},
            {"rgb_addr", quote(formatByteHex2(slots[i].rgbAddr))},
            {"label", quote(slots[i].label)}
        }));
    }
    return array(items);
}

int runDramRgb(const std::vector<std::string> &args,
               std::ostream &out,
               const BackendFactory &factory) {
    const std::string &cmd = args[0];
    if (args.size() < 2u) {
        return emitUsageError(
            out, cmd,
            "Missing subcommand for r9-dram-rgb (expected: probe, apply, dark)");
    }
    const std::string &sub = args[1];
    const std::vector<std::string> captureActions = {"dram-rgb-probe", "dram-rgb-apply"};

    if (sub != "probe" && sub != "apply" && sub != "dark") {
        return emitUsageError(out, cmd, "Unknown subcommand for r9-dram-rgb: " + sub);
    }

    R9CliOptions opts;
    std::string err;
    std::vector<std::string> flags = {"--json"};
    std::vector<std::string> keys = {
        "--capture", "--bus", "--i2c-bus",
        "--smbus-io-base", "--smbus-mmio-base", "--mmio-base"
    };
    if (sub == "apply") {
        flags.push_back("--apply");
        keys.push_back("--slot");
        keys.push_back("--r");
        keys.push_back("--g");
        keys.push_back("--b");
        keys.push_back("--mode");
        keys.push_back("--steps");
        keys.push_back("--seed");
    } else if (sub == "dark") {
        flags.push_back("--apply");
        keys.push_back("--slot");
    }

    if (parseCommandOptions(args, flags, keys, opts, err) != 0) {
        return emitUsageError(out, cmd, err);
    }

    DramRgbBusKind busKind = DramRgbBusKind::Auto;
    if (opts.hasValue("--bus")) {
        if (!parseDramRgbBus(opts.getString("--bus"), busKind)) {
            return emitUsageError(
                out, cmd,
                "Invalid --bus (expected: auto, amd, amd-fch-smb, mbsmb, ecsmb, nvl-i2c, i2c)");
        }
    } else if (opts.hasValue("--smbus-mmio-base")) {
        busKind = DramRgbBusKind::MbSmb;
    }
    std::int64_t i2cBusNum = 0;
    if (opts.hasValue("--i2c-bus")) {
        if (!opts.getInt64("--i2c-bus", i2cBusNum, err, 0, 255, true)) {
            return emitUsageError(out, cmd, err);
        }
    }
    if (opts.hasValue("--smbus-mmio-base") &&
        (busKind == DramRgbBusKind::Amd || busKind == DramRgbBusKind::AmdFchSmb)) {
        return emitUsageError(
            out, cmd,
            "--smbus-mmio-base is not supported with AMD FCH SMBus (Port I/O only)");
    }
    core::R9LiveTransportConfig cfg;
    if (!parseNvlMode3TransportOpts(opts, cfg, err)) {
        return emitUsageError(out, cmd, err);
    }
    const bool explicitSmbusIoBase = opts.hasValue("--smbus-io-base");
    const bool explicitSmbusBase = explicitSmbusIoBase || opts.hasValue("--smbus-mmio-base");
    if (explicitSmbusIoBase &&
        (busKind == DramRgbBusKind::Auto ||
         busKind == DramRgbBusKind::Amd ||
         busKind == DramRgbBusKind::AmdFchSmb)) {
        cfg.amdFchSmbConfig.ioBase = cfg.mbSmbConfig.ioBase;
        cfg.enableAmdFchSmb = true;
    }

    int targetSlot = -1;
    core::R8DramRgbMode mode = (sub == "dark") ? core::R8DramRgbMode::Dark : core::R8DramRgbMode::Static;
    std::int64_t red = 0;
    std::int64_t green = 0;
    std::int64_t blue = 0;
    std::int64_t steps = 0;
    bool hasSeed = false;
    std::uint64_t seed = 0;
    std::map<std::string, std::string> captureEdits;

    if (sub == "apply" || sub == "dark") {
        if (opts.hasValue("--slot") && !parseDramRgbSlotOpt(opts.getString("--slot"), targetSlot)) {
            return emitUsageError(out, cmd, "Invalid --slot (expected 0..7 or all|synch|-1)");
        }
    }
    if (sub == "apply") {
        if (opts.hasValue("--mode") && !parseDramRgbMode(opts.getString("--mode"), mode)) {
            return emitUsageError(
                out, cmd,
                "Invalid --mode (expected: dark, static, static-pulsate, running-random)");
        }
        if (opts.hasValue("--r")) {
            if (!opts.getInt64("--r", red, err, 0, 255, true)) return emitUsageError(out, cmd, err);
            captureEdits["horizontalSlider"] = std::to_string(red);
        }
        if (opts.hasValue("--g")) {
            if (!opts.getInt64("--g", green, err, 0, 255, true)) return emitUsageError(out, cmd, err);
            captureEdits["horizontalSlider_2"] = std::to_string(green);
        }
        if (opts.hasValue("--b")) {
            if (!opts.getInt64("--b", blue, err, 0, 255, true)) return emitUsageError(out, cmd, err);
            captureEdits["horizontalSlider_3"] = std::to_string(blue);
        }
        if (opts.hasValue("--steps")) {
            if (!opts.getInt64("--steps", steps, err, 0, 16, true)) return emitUsageError(out, cmd, err);
        }
        if (opts.hasValue("--seed")) {
            if (!opts.getUInt64("--seed", seed, err, 0xffffffffULL, true)) return emitUsageError(out, cmd, err);
            hasSeed = true;
        }
    }

    if (opts.hasValue("--capture")) {
        return runOfflineCapture(cmd, sub, opts.getString("--capture"), captureActions,
                                 captureEdits.empty() ? nullptr : &captureEdits, out);
    }

    if (sub == "apply" || sub == "dark") {
        if (r9RequireApplyFlag(opts, cmd + " " + sub, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
    }

    R9CliLazyHardware hw(factory, cfg);
    core::R9LiveTransportBundle bundle;
    std::shared_ptr<core::R8SmbusI2cTransport> customI2cDev;
    core::R8SmbusI2cTransport *rawBus = nullptr;
    std::string resolvedBus = dramRgbBusName(busKind);

    auto resolveAmdDramBus = [&](bool allowI2cDev, std::string &busErrOut) -> int {
        if (explicitSmbusIoBase) {
            rawBus = bundle.amdFchSmb.get();
            resolvedBus = "amd-fch-smb";
            if (!rawBus) {
                busErrOut = "AMD FCH SMBus transport is unavailable";
                return -ENODEV;
            }
            return 0;
        }
        if (allowI2cDev) {
            core::R8SmbusI2cTransport *i2cCandidate = nullptr;
#ifdef __linux__
            if (opts.hasValue("--i2c-bus")) {
                customI2cDev = platform::makeLinuxI2cDevTransport(static_cast<int>(i2cBusNum));
                i2cCandidate = customI2cDev.get();
            } else if (hasLinuxPiix4I2cAdapter()) {
                i2cCandidate = bundle.i2cDev.get();
            }
#else
            i2cCandidate = bundle.i2cDev.get();
#endif
            if (i2cCandidate) {
                core::R8BusStatus diag;
                const core::R8BusProbeStatus st = i2cCandidate->probeAddress(0xA0u, &diag);
                if (st == core::R8BusProbeStatus::Hit || st == core::R8BusProbeStatus::Miss) {
                    rawBus = i2cCandidate;
                    resolvedBus = "i2c";
                    return 0;
                }
            }
        }
        int fchErr = 0;
        if (core::ensureAmdFchSmb(bundle, &fchErr) && bundle.amdFchSmb) {
            rawBus = bundle.amdFchSmb.get();
            resolvedBus = "amd-fch-smb";
            return 0;
        }
        resolvedBus = "amd-fch-smb";
        busErrOut = allowI2cDev
            ? "AMD SMBus unavailable (Linux /dev/i2c PIIX4 and FCH-SMB discovery failed)"
            : "AMD FCH SMBus controller not detected";
        return (fchErr != 0) ? fchErr : -ENODEV;
    };

    if (busKind == DramRgbBusKind::I2cDev) {
        bundle.clock.reset(new core::R8SystemClock());
        hw.attachOsDevicesOnly(bundle);
#ifdef __linux__
        if (opts.hasValue("--i2c-bus")) {
            customI2cDev = platform::makeLinuxI2cDevTransport(static_cast<int>(i2cBusNum));
            rawBus = customI2cDev.get();
        } else {
            rawBus = bundle.i2cDev.get();
        }
#else
        rawBus = bundle.i2cDev.get();
#endif
        resolvedBus = "i2c";
        if (!rawBus) {
            return emitOpError(out, cmd, -EOPNOTSUPP,
                               "Linux /dev/i2c-N transport is unavailable on this platform",
                               {
                                   {"subcommand", quote(sub)},
                                   {"bus", quote(resolvedBus)},
                                   {"requested_bus", quote(dramRgbBusName(busKind))},
                                   {"offline", boolean(false)},
                                   {"hardware_accessed", boolean(false)}
                               });
        }
    } else {
        if (hw.acquire(bundle, &err) != 0) {
            return emitOpError(out, cmd, hw.openError(), err, {
                {"subcommand", quote(sub)},
                {"bus", quote(resolvedBus)},
                {"requested_bus", quote(dramRgbBusName(busKind))},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        if (busKind == DramRgbBusKind::Auto) {
            if (isAmdHostPlatform(bundle)) {
                if (opts.hasValue("--smbus-mmio-base")) {
                    return emitOpError(
                        out, cmd, -EINVAL,
                        "--smbus-mmio-base is not supported with AMD FCH SMBus (Port I/O only)",
                        {
                            {"subcommand", quote(sub)},
                            {"bus", quote("amd-fch-smb")},
                            {"requested_bus", quote(dramRgbBusName(busKind))},
                            {"offline", boolean(false)},
                            {"hardware_accessed", boolean(true)}
                        });
                }
                std::string amdErr;
                const int amdRc = resolveAmdDramBus(true, amdErr);
                if (amdRc != 0) {
                    return emitOpError(out, cmd, amdRc, amdErr, {
                        {"subcommand", quote(sub)},
                        {"bus", quote(resolvedBus)},
                        {"requested_bus", quote(dramRgbBusName(busKind))},
                        {"offline", boolean(false)},
                        {"hardware_accessed", boolean(true)}
                    });
                }
            } else {
                if (!explicitSmbusBase) {
                    (void)core::ensureMbSmb(bundle);
                }
                rawBus = bundle.mbSmb.get();
                resolvedBus = "mbsmb";
            }
        } else if (busKind == DramRgbBusKind::Amd || busKind == DramRgbBusKind::AmdFchSmb) {
            int amdGuardRc = 0;
            if (!checkAmdLiveHostOrEmit(
                    bundle, out, cmd,
                    {
                        {"subcommand", quote(sub)},
                        {"bus", quote(dramRgbBusName(busKind))},
                        {"requested_bus", quote(dramRgbBusName(busKind))},
                        {"offline", boolean(false)},
                        {"hardware_accessed", boolean(false)}
                    },
                    amdGuardRc,
                    "AMD-only DRAM RGB bus '" + std::string(dramRgbBusName(busKind)) + "'")) {
                return amdGuardRc;
            }
            std::string amdErr;
            const int amdRc = resolveAmdDramBus(busKind == DramRgbBusKind::Amd, amdErr);
            if (amdRc != 0) {
                return emitOpError(out, cmd, amdRc, amdErr, {
                    {"subcommand", quote(sub)},
                    {"bus", quote(resolvedBus)},
                    {"requested_bus", quote(dramRgbBusName(busKind))},
                    {"offline", boolean(false)},
                    {"hardware_accessed", boolean(true)}
                });
            }
        } else if (busKind == DramRgbBusKind::MbSmb) {
            if (!explicitSmbusBase) {
                (void)core::ensureMbSmb(bundle);
            }
            rawBus = bundle.mbSmb.get();
            resolvedBus = "mbsmb";
        } else if (busKind == DramRgbBusKind::EcSmb) {
            rawBus = bundle.ecSmbus.get();
            resolvedBus = "ecsmb";
        } else {
            std::string cpuVendor;
            if (core::r9RequireIntelLiveHost(bundle, &cpuVendor) != 0) {
                return emitOpError(
                    out, cmd, -ENODEV,
                    "Intel-only DRAM RGB bus 'nvl-i2c' refused on non-Intel host (" + cpuVendor + ")", {
                        {"subcommand", quote(sub)},
                        {"bus", quote("nvl-i2c")},
                        {"requested_bus", quote(dramRgbBusName(busKind))},
                        {"offline", boolean(false)},
                        {"hardware_accessed", boolean(false)}
                    });
            }
            rawBus = bundle.nvlI2c.get();
            resolvedBus = "nvl-i2c";
        }
    }

    DramRgbSendByteAdapter adapter(rawBus);
    core::R8DramRgbController ctrl(&adapter, bundle.clock.get(),
                                   core::R8DramRgbPreambleMode::SafeControllerAddress);
    const core::R8DramRgbProbeResult probe = ctrl.probeSlots();

    std::vector<std::string> targetLabels;
    const std::vector<std::string> labels = ctrl.targetLabels();
    targetLabels.reserve(labels.size());
    for (std::size_t i = 0; i < labels.size(); ++i) targetLabels.push_back(quote(labels[i]));

    if (sub == "probe" || probe.error != 0) {
        const Fields data = {
            {"subcommand", quote(sub)},
            {"bus", quote(resolvedBus)},
            {"requested_bus", quote(dramRgbBusName(busKind))},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"boundary", quote(probe.boundary)},
            {"bus_fault", boolean(probe.busFault)},
            {"slot_count", number(static_cast<double>(probe.dimmSlots.size()))},
            {"slots", serializeDramRgbSlots(probe.dimmSlots)},
            {"target_labels", array(targetLabels)}
        };
        if (probe.error != 0) {
            const std::string detail = !probe.dialogMessage.empty()
                ? probe.dialogMessage
                : r9ErrnoMessage(probe.error);
            return emitOpError(out, cmd, probe.error, detail, data);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    if (targetSlot >= 0 && static_cast<std::size_t>(targetSlot) >= probe.dimmSlots.size()) {
        return emitUsageError(
            out, cmd,
            "Requested --slot index " + std::to_string(targetSlot) +
            " exceeds detected DIMM count (" + std::to_string(probe.dimmSlots.size()) + ")");
    }

    if (hasSeed) {
        ctrl.seedPrng(static_cast<std::uint32_t>(seed));
    }

    const core::R8DramRgbLed color(static_cast<std::uint8_t>(red),
                                   static_cast<std::uint8_t>(green),
                                   static_cast<std::uint8_t>(blue));
    int rc = ctrl.applyMode(targetSlot, mode, color);
    std::int64_t stepsExecuted = 0;
    while (rc == 0 && stepsExecuted < steps && ctrl.animationActive()) {
        rc = ctrl.stepAnimation();
        if (rc == 0) ++stepsExecuted;
    }

    std::array<core::R8DramRgbLed, 8> previewLeds;
    previewLeds.fill(mode == core::R8DramRgbMode::Dark ? core::R8DramRgbLed(0, 0, 0) : color);
    std::array<std::uint8_t, 24> packed;
    core::r8DramRgbPackLedsRbg(previewLeds, packed);
    std::ostringstream wireHex;
    wireHex << std::hex << std::nouppercase << std::setfill('0')
            << std::setw(2) << static_cast<unsigned>(packed[0])
            << std::setw(2) << static_cast<unsigned>(packed[1])
            << std::setw(2) << static_cast<unsigned>(packed[2]);

    const Fields data = {
        {"subcommand", quote(sub)},
        {"bus", quote(resolvedBus)},
        {"requested_bus", quote(dramRgbBusName(busKind))},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"mode", quote(dramRgbModeName(mode))},
        {"slot", number(static_cast<double>(targetSlot))},
        {"synch", boolean(targetSlot < 0)},
        {"r", number(static_cast<double>(mode == core::R8DramRgbMode::Dark ? 0 : red))},
        {"g", number(static_cast<double>(mode == core::R8DramRgbMode::Dark ? 0 : green))},
        {"b", number(static_cast<double>(mode == core::R8DramRgbMode::Dark ? 0 : blue))},
        {"rbg_wire_led0", quote(wireHex.str())},
        {"steps_executed", number(static_cast<double>(stepsExecuted))},
        {"animation_active", boolean(ctrl.animationActive())},
        {"slot_count", number(static_cast<double>(probe.dimmSlots.size()))},
        {"slots", serializeDramRgbSlots(probe.dimmSlots)}
    };
    if (rc != 0) {
        return emitOpError(out, cmd, rc, "DRAM RGB write failed: " + r9ErrnoMessage(rc), data);
    }
    return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
}

// ===========================================================================
// 7. r9-am5-tuners (AM5 / TRX50 Tuners)
// ===========================================================================
std::string serializeAm5TunersState(const core::R8Am5TunersState &st) {
    const auto &fields = core::r8Am5TunerFieldsMeta();
    const auto &flags = core::r8Am5TunerFlagsMeta();

    std::vector<std::string> valueItems;
    valueItems.reserve(fields.size());
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const std::uint8_t enc = core::r8Am5TunersEncodeSignedMag(st.values[i]);
        valueItems.push_back(object({
            {"index", number(static_cast<double>(i))},
            {"control", quote(fields[i].control)},
            {"label", quote(fields[i].label)},
            {"value", number(static_cast<double>(st.values[i]))},
            {"encoded_hex", quote(formatByteHex2(enc))},
            {"muxed", boolean(fields[i].muxed)}
        }));
    }

    std::vector<std::string> flagItems;
    flagItems.reserve(flags.size());
    for (std::size_t i = 0; i < flags.size(); ++i) {
        flagItems.push_back(object({
            {"index", number(static_cast<double>(i))},
            {"control", quote(flags[i].control)},
            {"label", quote(flags[i].label)},
            {"enabled", boolean(st.flags[i])},
            {"hidden_by_default", boolean(flags[i].hiddenByDefault)}
        }));
    }

    return object({
        {"raw_reg_5c", quote(formatByteHex2(st.rawReg5c))},
        {"raw_reg_5d", quote(formatByteHex2(st.rawReg5d))},
        {"values", array(valueItems)},
        {"flags", array(flagItems)}
    });
}

int runAm5Tuners(const std::vector<std::string> &args,
                 std::ostream &out,
                 const BackendFactory &factory) {
    const std::string &cmd = args[0];
    if (args.size() < 2u) {
        return emitUsageError(
            out, cmd,
            "Missing subcommand for r9-am5-tuners (expected: refresh, apply, meta)");
    }
    const std::string &sub = args[1];
    const std::vector<std::string> captureActions = {"am5-tuners-refresh", "am5-tuners-apply"};

    if (sub == "meta") {
        R9CliOptions opts;
        std::string err;
        if (parseCommandOptions(args, {"--json"}, {"--capture"}, opts, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        if (opts.hasValue("--capture")) {
            return runOfflineCapture(cmd, sub, opts.getString("--capture"), captureActions, nullptr, out);
        }
        const auto &fields = core::r8Am5TunerFieldsMeta();
        const auto &flags = core::r8Am5TunerFlagsMeta();

        std::vector<std::string> fieldItems;
        fieldItems.reserve(fields.size());
        for (std::size_t i = 0; i < fields.size(); ++i) {
            fieldItems.push_back(object({
                {"index", number(static_cast<double>(i))},
                {"control", quote(fields[i].control)},
                {"label", quote(fields[i].label)},
                {"smb_addr", quote(formatByteHex2(fields[i].smbAddr))},
                {"smb_reg", quote(formatByteHex2(fields[i].smbReg))},
                {"muxed", boolean(fields[i].muxed)},
                {"min_value", number(-127.0)},
                {"max_value", number(127.0)}
            }));
        }

        std::vector<std::string> flagItems;
        flagItems.reserve(flags.size());
        for (std::size_t i = 0; i < flags.size(); ++i) {
            flagItems.push_back(object({
                {"index", number(static_cast<double>(i))},
                {"control", quote(flags[i].control)},
                {"label", quote(flags[i].label)},
                {"hidden_by_default", boolean(flags[i].hiddenByDefault)},
                {"ec_page2_reg", quote(formatByteHex2(flags[i].ecPage2Reg))},
                {"bit_mask", quote(formatByteHex2(flags[i].bitMask))},
                {"inverted", boolean(flags[i].inverted)},
                {"has_reg59_side_effect", boolean(flags[i].hasReg59SideEffect)}
            }));
        }

        const Fields data = {
            {"subcommand", quote(sub)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"field_count", number(static_cast<double>(fields.size()))},
            {"flag_count", number(static_cast<double>(flags.size()))},
            {"fields", array(fieldItems)},
            {"flags", array(flagItems)}
        };
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    if (sub == "refresh") {
        R9CliOptions opts;
        std::string err;
        if (parseCommandOptions(args, {"--json"}, {"--capture"}, opts, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        if (opts.hasValue("--capture")) {
            return runOfflineCapture(cmd, sub, opts.getString("--capture"), captureActions, nullptr, out);
        }

        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        if (hw.acquire(bundle, &err) != 0) {
            return emitOpError(out, cmd, hw.openError(), err, {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        int amdGuardRc = 0;
        if (!checkAmdLiveHostOrEmit(bundle, out, cmd, {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            }, amdGuardRc)) {
            return amdGuardRc;
        }
        core::R8Am5TunersController ctrl(bundle.ec.get(), bundle.clock.get());
        const core::R8Am5TunersOpResult op = ctrl.refresh();
        const Fields data = {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"mux_restored", boolean(op.muxRestored)},
            {"detail", quote(op.detail)},
            {"state", serializeAm5TunersState(op.state)}
        };
        if (op.error != 0) {
            return emitOpError(out, cmd, op.error, op.detail, data);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    if (sub == "apply") {
        static const char *kFieldOpts[11] = {
            "--d5-a-test", "--d5-b-test", "--smu-r0", "--smu-r1", "--smu-r2",
            "--at14", "--at16", "--at17",
            "--p25-test", "--p25-test2", "--p25-test3"
        };
        static const char *kFlagOpts[11] = {
            "--ec-test1", "--p25-test-en", "--p25-test2-en", "--p25-test3-en",
            "--ec-a-dio", "--ec-control", "--ec-control-2", "--ec-control-3",
            "--ec-a-vss-40", "--zx-bw-ec", "--raise-rcomp"
        };

        std::vector<std::string> keys = {"--capture", "--values", "--flags"};
        for (std::size_t i = 0; i < 11u; ++i) keys.push_back(kFieldOpts[i]);
        for (std::size_t i = 0; i < 11u; ++i) keys.push_back(kFlagOpts[i]);

        R9CliOptions opts;
        std::string err;
        if (parseCommandOptions(args, {"--json", "--apply"}, keys, opts, err) != 0) {
            return emitUsageError(out, cmd, err);
        }

        std::array<bool, 11> valueOverride{};
        std::array<int, 11> parsedValues{};
        std::array<bool, 11> flagOverride{};
        std::array<bool, 11> parsedFlags{};
        valueOverride.fill(false);
        parsedValues.fill(0);
        flagOverride.fill(false);
        parsedFlags.fill(false);

        bool hasFullValues = false;
        bool hasFullFlags = false;
        unsigned editCount = 0u;
        const auto &fieldsMeta = core::r8Am5TunerFieldsMeta();
        std::map<std::string, std::string> captureEdits;

        if (opts.hasValue("--values")) {
            const std::vector<std::string> parts = splitComma(opts.getString("--values"));
            if (parts.size() != 11u) {
                return emitUsageError(
                    out, cmd,
                    "--values requires exactly 11 comma-separated integers in [-127, 127]");
            }
            for (std::size_t i = 0; i < 11u; ++i) {
                std::int64_t v = 0;
                if (!R9CliOptions::parseInt64(parts[i], v, -127, 127)) {
                    return emitUsageError(
                        out, cmd,
                        "Invalid value at --values index " + std::to_string(i) + ": " + parts[i]);
                }
                valueOverride[i] = true;
                parsedValues[i] = static_cast<int>(v);
                captureEdits[fieldsMeta[i].control] = std::to_string(v);
            }
            hasFullValues = true;
            ++editCount;
        }

        if (opts.hasValue("--flags")) {
            const std::vector<std::string> parts = splitComma(opts.getString("--flags"));
            if (parts.size() != 11u) {
                return emitUsageError(
                    out, cmd,
                    "--flags requires exactly 11 comma-separated booleans (0/1/true/false)");
            }
            for (std::size_t i = 0; i < 11u; ++i) {
                bool b = false;
                if (!R9CliOptions::parseBool(parts[i], b)) {
                    return emitUsageError(
                        out, cmd,
                        "Invalid boolean at --flags index " + std::to_string(i) + ": " + parts[i]);
                }
                flagOverride[i] = true;
                parsedFlags[i] = b;
            }
            hasFullFlags = true;
            ++editCount;
        }

        for (std::size_t i = 0; i < 11u; ++i) {
            if (!opts.hasValue(kFieldOpts[i])) continue;
            std::int64_t v = 0;
            if (!opts.getInt64(kFieldOpts[i], v, err, -127, 127, true)) {
                return emitUsageError(out, cmd, err);
            }
            valueOverride[i] = true;
            parsedValues[i] = static_cast<int>(v);
            captureEdits[fieldsMeta[i].control] = std::to_string(v);
            ++editCount;
        }

        for (std::size_t i = 0; i < 11u; ++i) {
            if (!opts.hasValue(kFlagOpts[i])) continue;
            bool b = false;
            if (!opts.getBool(kFlagOpts[i], b, err, true)) {
                return emitUsageError(out, cmd, err);
            }
            flagOverride[i] = true;
            parsedFlags[i] = b;
            ++editCount;
        }

        if (opts.hasValue("--capture")) {
            return runOfflineCapture(cmd, sub, opts.getString("--capture"), captureActions,
                                     captureEdits.empty() ? nullptr : &captureEdits, out);
        }
        if (r9RequireApplyFlag(opts, cmd + " " + sub, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        if (editCount == 0u) {
            return emitUsageError(
                out, cmd,
                "At least one value or flag option is required for r9-am5-tuners apply");
        }

        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        if (hw.acquire(bundle, &err) != 0) {
            return emitOpError(out, cmd, hw.openError(), err, {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        int amdGuardRc = 0;
        if (!checkAmdLiveHostOrEmit(bundle, out, cmd, {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            }, amdGuardRc)) {
            return amdGuardRc;
        }
        core::R8Am5TunersController ctrl(bundle.ec.get(), bundle.clock.get());
        core::R8Am5TunersState desired;
        if (!hasFullValues || !hasFullFlags) {
            const core::R8Am5TunersOpResult baseOp = ctrl.refresh();
            if (baseOp.error != 0) {
                return emitOpError(out, cmd, baseOp.error,
                                   "Pre-apply refresh failed: " + baseOp.detail,
                                   {
                                       {"subcommand", quote(sub)},
                                       {"offline", boolean(false)},
                                       {"hardware_accessed", boolean(true)},
                                       {"write_attempted", boolean(false)}
                                   });
            }
            desired = baseOp.state;
        }
        for (std::size_t i = 0; i < 11u; ++i) {
            if (valueOverride[i]) desired.values[i] = parsedValues[i];
            if (flagOverride[i]) desired.flags[i] = parsedFlags[i];
        }

        const core::R8Am5TunersOpResult op = ctrl.apply(desired, true);
        const Fields data = {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"write_attempted", boolean(op.writeAttempted)},
            {"mux_restored", boolean(op.muxRestored)},
            {"detail", quote(op.detail)},
            {"state", serializeAm5TunersState(op.state)}
        };
        if (op.error != 0) {
            return emitOpError(out, cmd, op.error, op.detail, data);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    return emitUsageError(out, cmd, "Unknown subcommand for r9-am5-tuners: " + sub);
}

// ===========================================================================
// 8 & 9. r9-tr5-vrm0 (@0x84) & r9-tr5-vrm1 (@0x90)
// ===========================================================================
std::string serializeAm5VrmRail(const core::R8Am5VrmRailState &r) {
    const auto &ioutItems = core::r8Am5VrmIoutScaleItems();
    const auto &tempItems = core::r8Am5VrmTempScaleItems();
    const auto &slewUpItems = core::r8Am5VrmSlewUpItems();
    const auto &slewDownItems = core::r8Am5VrmSlewDownItems();

    const int ioutIdx = (r.ioutScaleIdx >= 0 && r.ioutScaleIdx < 4) ? r.ioutScaleIdx : 0;
    const int tempIdx = (r.tempScaleIdx >= 0 && r.tempScaleIdx < 2) ? r.tempScaleIdx : 0;
    const int upIdx = (r.slewUpIdx >= 0 && r.slewUpIdx < 16) ? r.slewUpIdx : 0;
    const int downIdx = (r.slewDownIdx >= 0 && r.slewDownIdx < 16) ? r.slewDownIdx : 0;

    return object({
        {"vmin_mv", number(static_cast<double>(r.vMinMv))},
        {"vmax_mv", number(static_cast<double>(r.vMaxMv))},
        {"gamer_ll_mohms", number(r.gamerLlMOhms)},
        {"iout_scale_idx", number(static_cast<double>(r.ioutScaleIdx))},
        {"iout_scale", quote(ioutItems[static_cast<std::size_t>(ioutIdx)])},
        {"temp_scale_idx", number(static_cast<double>(r.tempScaleIdx))},
        {"temp_scale", quote(tempItems[static_cast<std::size_t>(tempIdx)])},
        {"slew_up_idx", number(static_cast<double>(r.slewUpIdx))},
        {"slew_up", quote(slewUpItems[static_cast<std::size_t>(upIdx)])},
        {"slew_down_idx", number(static_cast<double>(r.slewDownIdx))},
        {"slew_down", quote(slewDownItems[static_cast<std::size_t>(downIdx)])},
        {"frequency_khz", number(static_cast<double>(r.frequencyKhz))}
    });
}

bool parseTr5VrmRailIndex(const std::string &text, int &railOut) {
    const std::string low = lowerAscii(text);
    if (low == "0" || low == "vcore") { railOut = 0; return true; }
    if (low == "1" || low == "vsoc") { railOut = 1; return true; }
    return false;
}

int runTr5Vrm(const core::R8Am5VrmInstanceConfig &vrmCfg,
              const std::vector<std::string> &args,
              std::ostream &out,
              const BackendFactory &factory) {
    const std::string &cmd = args[0];
    if (args.size() < 2u) {
        return emitUsageError(
            out, cmd,
            "Missing subcommand for " + cmd + " (expected: init, refresh, apply-rail)");
    }
    const std::string &sub = args[1];
    const std::vector<std::string> captureActions = {
        "am5-vrm-refresh", "am5-vrm-apply-vcore", "am5-vrm-apply-vsoc"
    };

    if (sub == "init" || sub == "refresh") {
        R9CliOptions opts;
        std::string err;
        if (parseCommandOptions(args, {"--json"}, {"--capture"}, opts, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        if (opts.hasValue("--capture")) {
            return runOfflineCapture(cmd, sub, opts.getString("--capture"), captureActions, nullptr, out);
        }

        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        if (hw.acquire(bundle, &err) != 0) {
            return emitOpError(out, cmd, hw.openError(), err, {
                {"subcommand", quote(sub)},
                {"title", quote(vrmCfg.title)},
                {"address", quote(formatByteHex2(vrmCfg.address))},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        int amdGuardRc = 0;
        if (!checkAmdLiveHostOrEmit(bundle, out, cmd, {
                {"subcommand", quote(sub)},
                {"title", quote(vrmCfg.title)},
                {"address", quote(formatByteHex2(vrmCfg.address))},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            }, amdGuardRc)) {
            return amdGuardRc;
        }
        core::R8Am5VrmController ctrl(bundle.ec.get(), bundle.clock.get(), vrmCfg);
        const core::R8Am5VrmOpResult op = (sub == "init") ? ctrl.initialize() : ctrl.refresh();
        const Fields data = {
            {"subcommand", quote(sub)},
            {"title", quote(op.state.title)},
            {"address", quote(formatByteHex2(op.state.address))},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"calibrated", boolean(ctrl.isCalibrated())},
            {"vout_mode_raw", quote(formatByteHex2(op.state.voutModeRaw))},
            {"vout_exponent", number(static_cast<double>(op.state.voutExponent))},
            {"resume_error", number(static_cast<double>(op.resumeError))},
            {"detail", quote(op.detail)},
            {"vcore", serializeAm5VrmRail(op.state.vcore)},
            {"vsoc", serializeAm5VrmRail(op.state.vsoc)}
        };
        if (op.error != 0) {
            return emitOpError(out, cmd, op.error, op.detail, data);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    if (sub == "apply-rail") {
        R9CliOptions opts;
        std::string err;
        const std::vector<std::string> flags = {"--json", "--apply"};
        const std::vector<std::string> keys = {
            "--capture", "--rail",
            "--vmin-mv", "--vmax-mv", "--gamer-ll",
            "--iout-scale", "--temp-scale",
            "--slew-up", "--slew-down", "--freq-khz"
        };
        if (parseCommandOptions(args, flags, keys, opts, err) != 0) {
            return emitUsageError(out, cmd, err);
        }

        const bool hasRail = opts.hasValue("--rail");
        int railIndex = 0;
        if (hasRail && !parseTr5VrmRailIndex(opts.getString("--rail"), railIndex)) {
            return emitUsageError(out, cmd, "Invalid --rail (expected: 0|vcore or 1|vsoc)");
        }

        bool hasVmin = false;
        bool hasVmax = false;
        bool hasGamerLl = false;
        bool hasIout = false;
        bool hasTemp = false;
        bool hasSlewUp = false;
        bool hasSlewDown = false;
        bool hasFreq = false;
        std::int64_t vminMv = 0;
        std::int64_t vmaxMv = 0;
        double gamerLl = 0.0;
        std::int64_t ioutIdx = 0;
        std::int64_t tempIdx = 0;
        std::int64_t slewUpIdx = 0;
        std::int64_t slewDownIdx = 0;
        std::int64_t freqKhz = 250;
        unsigned paramCount = 0u;
        std::map<std::string, std::string> captureEdits;

        if (opts.hasValue("--vmin-mv")) {
            if (!opts.getInt64("--vmin-mv", vminMv, err, 0, 5000, true)) return emitUsageError(out, cmd, err);
            hasVmin = true;
            ++paramCount;
        }
        if (opts.hasValue("--vmax-mv")) {
            if (!opts.getInt64("--vmax-mv", vmaxMv, err, 0, 5000, true)) return emitUsageError(out, cmd, err);
            hasVmax = true;
            ++paramCount;
        }
        if (hasVmin && hasVmax && vminMv > vmaxMv) {
            return emitUsageError(out, cmd, "--vmin-mv cannot exceed --vmax-mv");
        }
        if (opts.hasValue("--gamer-ll")) {
            if (!opts.getDouble("--gamer-ll", gamerLl, err, 0.0, 19.98, true)) return emitUsageError(out, cmd, err);
            hasGamerLl = true;
            captureEdits[railIndex == 0 ? "lineEdit_3" : "lineEdit_6"] = opts.getString("--gamer-ll");
            ++paramCount;
        }
        if (opts.hasValue("--iout-scale")) {
            if (!opts.getInt64("--iout-scale", ioutIdx, err, 0, 3, true)) return emitUsageError(out, cmd, err);
            hasIout = true;
            ++paramCount;
        }
        if (opts.hasValue("--temp-scale")) {
            if (!opts.getInt64("--temp-scale", tempIdx, err, 0, 1, true)) return emitUsageError(out, cmd, err);
            hasTemp = true;
            ++paramCount;
        }
        if (opts.hasValue("--slew-up")) {
            if (!opts.getInt64("--slew-up", slewUpIdx, err, 0, 15, true)) return emitUsageError(out, cmd, err);
            hasSlewUp = true;
            ++paramCount;
        }
        if (opts.hasValue("--slew-down")) {
            if (!opts.getInt64("--slew-down", slewDownIdx, err, 0, 15, true)) return emitUsageError(out, cmd, err);
            hasSlewDown = true;
            ++paramCount;
        }
        if (opts.hasValue("--freq-khz")) {
            if (!opts.getInt64("--freq-khz", freqKhz, err, 250, 2000, true)) return emitUsageError(out, cmd, err);
            hasFreq = true;
            ++paramCount;
        }

        if (opts.hasValue("--capture")) {
            return runOfflineCapture(cmd, sub, opts.getString("--capture"), captureActions,
                                     captureEdits.empty() ? nullptr : &captureEdits, out);
        }
        if (r9RequireApplyFlag(opts, cmd + " " + sub, err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        if (!hasRail) {
            return emitUsageError(out, cmd, "Missing required option: --rail (expected 0|vcore or 1|vsoc)");
        }
        if (paramCount == 0u) {
            return emitUsageError(out, cmd, "At least one rail parameter option is required for apply-rail");
        }

        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        if (hw.acquire(bundle, &err) != 0) {
            return emitOpError(out, cmd, hw.openError(), err, {
                {"subcommand", quote(sub)},
                {"title", quote(vrmCfg.title)},
                {"address", quote(formatByteHex2(vrmCfg.address))},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        int amdGuardRc = 0;
        if (!checkAmdLiveHostOrEmit(bundle, out, cmd, {
                {"subcommand", quote(sub)},
                {"title", quote(vrmCfg.title)},
                {"address", quote(formatByteHex2(vrmCfg.address))},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            }, amdGuardRc)) {
            return amdGuardRc;
        }
        core::R8Am5VrmController ctrl(bundle.ec.get(), bundle.clock.get(), vrmCfg);
        const core::R8Am5VrmOpResult initOp = ctrl.initialize();
        if (initOp.error != 0) {
            return emitOpError(out, cmd, initOp.error,
                               "VRM192C initialization failed before apply-rail: " + initOp.detail,
                               {
                                   {"subcommand", quote(sub)},
                                   {"title", quote(vrmCfg.title)},
                                   {"address", quote(formatByteHex2(vrmCfg.address))},
                                   {"offline", boolean(false)},
                                   {"hardware_accessed", boolean(true)},
                                   {"write_attempted", boolean(false)}
                               });
        }

        core::R8Am5VrmRailState desired = (railIndex == 0) ? initOp.state.vcore : initOp.state.vsoc;
        if (desired.frequencyKhz < 250) desired.frequencyKhz = 250;
        if (hasVmin) desired.vMinMv = static_cast<int>(vminMv);
        if (hasVmax) desired.vMaxMv = static_cast<int>(vmaxMv);
        if (hasGamerLl) desired.gamerLlMOhms = gamerLl;
        if (hasIout) desired.ioutScaleIdx = static_cast<int>(ioutIdx);
        if (hasTemp) desired.tempScaleIdx = static_cast<int>(tempIdx);
        if (hasSlewUp) desired.slewUpIdx = static_cast<int>(slewUpIdx);
        if (hasSlewDown) desired.slewDownIdx = static_cast<int>(slewDownIdx);
        if (hasFreq) desired.frequencyKhz = static_cast<int>(freqKhz);

        const core::R8Am5VrmOpResult op = ctrl.applyRail(railIndex, desired);
        const Fields data = {
            {"subcommand", quote(sub)},
            {"title", quote(op.state.title)},
            {"address", quote(formatByteHex2(op.state.address))},
            {"rail", quote(railIndex == 0 ? "vcore" : "vsoc")},
            {"rail_index", number(static_cast<double>(railIndex))},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"calibrated", boolean(ctrl.isCalibrated())},
            {"vout_mode_raw", quote(formatByteHex2(op.state.voutModeRaw))},
            {"vout_exponent", number(static_cast<double>(op.state.voutExponent))},
            {"write_attempted", boolean(op.writeAttempted)},
            {"readback_verified", boolean(op.readbackVerified)},
            {"resume_error", number(static_cast<double>(op.resumeError))},
            {"detail", quote(op.detail)},
            {"vcore", serializeAm5VrmRail(op.state.vcore)},
            {"vsoc", serializeAm5VrmRail(op.state.vsoc)}
        };
        if (op.error != 0) {
            return emitOpError(out, cmd, op.error, op.detail, data);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    return emitUsageError(out, cmd, "Unknown subcommand for " + cmd + ": " + sub);
}

} // namespace

bool isR9D01Command(const std::string &name) {
    return name == "r9-gpt-mb" ||
           name == "r9-nvl-mb3-i2c" ||
           name == "r9-nvl-mb3-ecsmb" ||
           name == "r9-mount-compass" ||
           name == "r9-force-sensor" ||
           name == "r9-dram-rgb" ||
           name == "r9-am5-tuners" ||
           name == "r9-tr5-vrm0" ||
           name == "r9-tr5-vrm1";
}

int runR9D01CommandWithDmiBoard(const std::vector<std::string> &args,
                                std::ostream &out,
                                const BackendFactory &factory,
                                bool overrideDmiBoard,
                                const std::string &dmiBoardOverride) {
    if (args.empty()) {
        return emitUsageError(out, std::string(), "Missing R9 D01 command name");
    }
    const std::string &cmd = args[0];
    if (cmd == "r9-gpt-mb") return runGptMb(args, out, factory);
    if (cmd == "r9-nvl-mb3-i2c") return runNvlMb3(3, args, out, factory);
    if (cmd == "r9-nvl-mb3-ecsmb") return runNvlMb3(0, args, out, factory);
    if (cmd == "r9-mount-compass") {
        return runMountCompass(args, out, factory, overrideDmiBoard, dmiBoardOverride);
    }
    if (cmd == "r9-force-sensor") {
        return runForceSensor(args, out, factory, overrideDmiBoard, dmiBoardOverride);
    }
    if (cmd == "r9-dram-rgb") return runDramRgb(args, out, factory);
    if (cmd == "r9-am5-tuners") return runAm5Tuners(args, out, factory);
    if (cmd == "r9-tr5-vrm0") return runTr5Vrm(core::r8Am5VrmVCore0Config(), args, out, factory);
    if (cmd == "r9-tr5-vrm1") return runTr5Vrm(core::r8Am5VrmVCore1Config(), args, out, factory);
    return emitUsageError(out, cmd, "Unknown R9 D01 command: " + cmd);
}

int runR9D01Command(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory) {
    return runR9D01CommandWithDmiBoard(args, out, factory, false, std::string());
}

const char *r9D01HelpAppendix() {
    return "\nR9 D01 board, sensor, RGB and VRM commands:\n"
           "  r9-gpt-mb <probe|refresh|apply-voltages|apply-ocp|apply-vlimits> [options] [--apply] [--capture FILE]\n"
           "  r9-nvl-mb3-i2c <refresh|apply-voltages|apply-tuning|save-vro|load-vro> [--mmio-base HEX] [--file VRO] [--apply] [--capture FILE]\n"
           "  r9-nvl-mb3-ecsmb <refresh|apply-voltages|apply-tuning|save-vro|load-vro> [--file VRO] [--apply] [--capture FILE]\n"
           "  r9-mount-compass <poll|spec> [--baseboard NAME] [--capture FILE]\n"
           "  r9-force-sensor <poll|spec|led-get|led-set> [--edition linux|linux-r8|windows] [--mode 0..3] [--apply] [--capture FILE]\n"
           "  r9-dram-rgb <probe|apply|dark> [--bus auto|amd|amd-fch-smb|mbsmb|ecsmb|nvl-i2c|i2c] [--slot N|all] [--r R --g G --b B] [--mode MODE] [--apply] [--capture FILE]\n"
           "  r9-am5-tuners <refresh|apply|meta> [--values V0..V10] [--flags F0..F10] [--apply] [--capture FILE]\n"
           "  r9-tr5-vrm0 <init|refresh|apply-rail> [--rail vcore|vsoc] [rail options] [--apply] [--capture FILE]\n"
           "  r9-tr5-vrm1 <init|refresh|apply-rail> [--rail vcore|vsoc] [rail options] [--apply] [--capture FILE]\n";
}

} } // namespace octool::cli
