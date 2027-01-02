// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d02_cmd.h"

#include "json.h"
#include "r9_cli_common.h"
#include "core/board_panel.h"
#include "core/r8_unported_panels.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <ostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace octool { namespace cli {

namespace {

constexpr std::uint64_t kMaxSerialBaud = 40000000ULL;
constexpr std::uint64_t kDefaultSerialBaud = 115200ULL;
constexpr std::uint64_t kMaxSerialPackSize = 4u * 1024u * 1024u;
constexpr std::uint64_t kDefaultMaxSamples = 4096ULL;
constexpr std::uint64_t kMaxAllowedSamples = 2097152ULL;
constexpr double kSafeFloatLimit = 1e30;

std::string uintJson(std::uint64_t v) {
    return std::to_string(v);
}

std::string intJson(std::int64_t v) {
    return std::to_string(v);
}

bool isSafePortPath(const std::string &port) {
    if (port.empty()) return false;
    if (port.find('\0') != std::string::npos) return false;
    if (port.find("..") != std::string::npos) return false;
    return true;
}

std::int64_t currentTimeNs(const R9D02DeviceOverrides &overrides) {
    if (overrides.nowNs) return overrides.nowNs();
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<std::int64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

std::vector<std::string> splitLinesStripCr(const std::string &text) {
    std::vector<std::string> lines;
    std::size_t start = 0;
    while (start < text.size()) {
        std::size_t nl = text.find('\n', start);
        if (nl == std::string::npos) nl = text.size();
        std::size_t len = nl - start;
        if (len > 0u && text[start + len - 1u] == '\r') --len;
        lines.push_back(text.substr(start, len));
        start = (nl < text.size()) ? (nl + 1u) : text.size();
    }
    return lines;
}

int emitBoardCaptureReplay(std::ostream &out,
                           const std::string &command,
                           const std::string &subcommand,
                           const std::string &capturePath,
                           const char *expectedPanel,
                           const char *expectedActionOrNull) {
    std::string content;
    std::string readErr;
    const int readRc = r9ReadCaptureFileText(capturePath, content, readErr);
    if (readRc != 0) {
        return r9EmitEnvelope(out, command, 3, readRc, readErr, {
            {"subcommand", quote(subcommand)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"capture_file", quote(capturePath)}
        });
    }

    const core::BoardPanelResult res = core::decodeBoardPanelCapture(content);
    if (res.error != 0) {
        const std::string msg = res.detail.empty() ? r9ErrnoMessage(res.error) : res.detail;
        return r9EmitEnvelope(out, command, 3, res.error, msg, {
            {"subcommand", quote(subcommand)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"capture_file", quote(capturePath)}
        });
    }

    if (expectedPanel && res.panel != expectedPanel) {
        return r9EmitEnvelope(
            out, command, 3, -EINVAL,
            std::string("Capture file panel mismatch (expected ") + expectedPanel +
                ", got " + res.panel + ")",
            {
                {"subcommand", quote(subcommand)},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)},
                {"capture_file", quote(capturePath)},
                {"panel", quote(res.panel)},
                {"action", quote(res.action)}
            });
    }

    if (expectedActionOrNull && res.action != expectedActionOrNull) {
        return r9EmitEnvelope(
            out, command, 3, -EINVAL,
            std::string("Capture file action mismatch (expected ") + expectedActionOrNull +
                ", got " + res.action + ")",
            {
                {"subcommand", quote(subcommand)},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)},
                {"capture_file", quote(capturePath)},
                {"panel", quote(res.panel)},
                {"action", quote(res.action)}
            });
    }

    std::vector<std::string> fieldItems;
    fieldItems.reserve(res.fields.size());
    for (std::size_t i = 0; i < res.fields.size(); ++i) {
        const core::BoardPanelField &f = res.fields[i];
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
        {"capture_file", quote(capturePath)},
        {"board", quote(res.board)},
        {"panel", quote(res.panel)},
        {"action", quote(res.action)},
        {"field_count", uintJson(res.fields.size())},
        {"fields", array(fieldItems)}
    };
    return r9EmitEnvelope(out, command, 0, 0, "", data);
}

// Wraps an underlying R8SerialTransport so R8SerialMonController targets a
// caller-selected port directly without opening unrelated tty ports first.
class TargetedSerialTransport final : public core::R8SerialTransport {
public:
    TargetedSerialTransport(core::R8SerialTransport *inner, const std::string &port)
        : inner_(inner), port_(port) {}

    std::vector<std::string> enumeratePorts() override {
        return std::vector<std::string>(1u, port_);
    }

    int openPort(const std::string &port, std::uint32_t txBaud, std::uint32_t rxBaud) override {
        if (!inner_) return -ENODEV;
        return inner_->openPort(port, txBaud, rxBaud);
    }

    int writeBytes(const std::uint8_t *data, std::size_t len) override {
        if (!inner_) return -ENODEV;
        return inner_->writeBytes(data, len);
    }

    int readAvailable(std::vector<std::uint8_t> &out) override {
        if (!inner_) return -ENODEV;
        return inner_->readAvailable(out);
    }

    int captureBound(std::size_t packSize, std::vector<std::uint8_t> &out) override {
        if (!inner_) return -ENODEV;
        return inner_->captureBound(packSize, out);
    }

    void closePort() override {
        if (inner_) inner_->closePort();
    }

private:
    core::R8SerialTransport *inner_;
    std::string port_;
};

std::shared_ptr<core::R8IgclBackend> acquireIgclBackend(
    const BackendFactory &factory,
    const R9D02DeviceOverrides &overrides) {
    if (overrides.makeIgcl) return overrides.makeIgcl();
    R9CliLazyHardware lazyHw(factory);
    core::R9LiveTransportBundle bundle;
    lazyHw.attachOsDevicesOnly(bundle);
    return bundle.igcl;
}

std::shared_ptr<core::R8CryoTransport> acquireCryoTransport(
    const BackendFactory &factory,
    const R9D02DeviceOverrides &overrides) {
    if (overrides.makeCryo) return overrides.makeCryo();
    R9CliLazyHardware lazyHw(factory);
    core::R9LiveTransportBundle bundle;
    lazyHw.attachOsDevicesOnly(bundle);
    return bundle.cryo;
}

std::shared_ptr<core::R8SerialTransport> acquireSerialTransport(
    const BackendFactory &factory,
    const R9D02DeviceOverrides &overrides) {
    if (overrides.makeSerial) return overrides.makeSerial();
    R9CliLazyHardware lazyHw(factory);
    core::R9LiveTransportBundle bundle;
    lazyHw.attachOsDevicesOnly(bundle);
    return bundle.serial;
}

std::shared_ptr<core::R8WheaLogSource> acquireWheaSource(
    const BackendFactory &factory,
    const R9D02DeviceOverrides &overrides) {
    R9CliLazyHardware lazyHw(factory);
    core::R9LiveTransportBundle bundle;
    if (overrides.makeWhea) {
        if (factory) {
            (void)lazyHw.acquire(bundle);
        }
        return overrides.makeWhea(bundle.lowLevel);
    }
    if (factory) {
        if (lazyHw.acquire(bundle) != 0) {
            lazyHw.attachOsDevicesOnly(bundle);
        }
    } else {
        lazyHw.attachOsDevicesOnly(bundle);
    }
    return bundle.whea;
}

// ===========================================================================
// 1. r9-arc-monitor: [open, refresh] (ReadOnly)
// ===========================================================================
std::string serializeArcAdapters(const std::vector<core::R8ArcAdapterInfo> &adapters) {
    std::vector<std::string> items;
    items.reserve(adapters.size());
    for (std::size_t i = 0; i < adapters.size(); ++i) {
        const core::R8ArcAdapterInfo &a = adapters[i];
        items.push_back(object({
            {"index", uintJson(a.index)},
            {"device_type", uintJson(a.deviceType)},
            {"name", quote(a.name)}
        }));
    }
    return array(items);
}

std::string serializeArcSnapshot(const core::R8ArcTelemetrySnapshot &snap) {
    const core::R8ArcPowerTelemetry &p = snap.power;
    const std::string powerJson = object({
        {"valid", boolean(p.valid)},
        {"gpu_energy_j", number(p.gpuEnergyJ)},
        {"vram_energy_j", number(p.vramEnergyJ)},
        {"gpu_voltage_v", number(p.gpuVoltageV)},
        {"vram_voltage_v", number(p.vramVoltageV)},
        {"gpu_freq_mhz", number(p.gpuFreqMhz)},
        {"vram_freq_mts", number(p.vramFreqMts)},
        {"vram_freq_unit", uintJson(p.vramFreqUnit)},
        {"vram_eff_freq_mts", number(p.vramEffFreqMts)},
        {"vram_eff_freq_unit", uintJson(p.vramEffFreqUnit)},
        {"gpu_temp_c", number(p.gpuTempC)},
        {"vram_temp_c", number(p.vramTempC)},
        {"gpu_activity_pct", number(p.gpuActivityPct)},
        {"render_activity_pct", number(p.renderActivityPct)},
        {"media_activity_pct", number(p.mediaActivityPct)},
        {"fan_speed_rpm", number(p.fanSpeedRpm)},
        {"vram_read_bw_gibs", number(p.vramReadBwGibs)},
        {"vram_write_bw_gibs", number(p.vramWriteBwGibs)}
    });

    std::vector<std::string> freqItems;
    freqItems.reserve(snap.frequencies.size());
    for (std::size_t i = 0; i < snap.frequencies.size(); ++i) {
        const core::R8ArcFrequencyDomain &f = snap.frequencies[i];
        freqItems.push_back(object({
            {"handle_name", quote(f.handleName)},
            {"available", boolean(f.available)},
            {"current_mhz", number(f.currentMhz)},
            {"eff_freq_mhz", number(f.effFreqMhz)},
            {"requested_mhz", number(f.requestedMhz)},
            {"tdp_mhz", number(f.tdpMhz)},
            {"min_mhz", number(f.minMhz)},
            {"max_mhz", number(f.maxMhz)},
            {"can_control", boolean(f.canControl)},
            {"control_mhz", number(f.controlMhz)},
            {"throttle_time", uintJson(f.throttleTime)},
            {"voltage", number(f.voltage)},
            {"range_max_mhz", number(f.rangeMaxMhz)},
            {"range_min_mhz", number(f.rangeMinMhz)},
            {"throttle_reasons", quote(r9HexString(f.throttleReasons))}
        }));
    }

    std::vector<std::string> memItems;
    memItems.reserve(snap.memoryModules.size());
    for (std::size_t i = 0; i < snap.memoryModules.size(); ++i) {
        const core::R8ArcMemoryModule &m = snap.memoryModules[i];
        memItems.push_back(object({
            {"location", quote(m.location)},
            {"available", boolean(m.available)},
            {"bus_width_bits", uintJson(m.busWidthBits)},
            {"physical_bytes", uintJson(m.physicalBytes)},
            {"virtual_bytes", uintJson(m.virtualBytes)},
            {"type", quote(core::r8ArcMemoryTypeName(m.type))}
        }));
    }

    std::vector<std::string> engItems;
    engItems.reserve(snap.engines.size());
    for (std::size_t i = 0; i < snap.engines.size(); ++i) {
        const core::R8ArcEngineGroup &e = snap.engines[i];
        engItems.push_back(object({
            {"name", quote(e.name)},
            {"available", boolean(e.available)},
            {"active_pct", number(e.activePct)}
        }));
    }

    std::vector<std::string> pwrItems;
    pwrItems.reserve(snap.powerDomains.size());
    for (std::size_t i = 0; i < snap.powerDomains.size(); ++i) {
        const core::R8ArcPowerDomain &pd = snap.powerDomains[i];
        pwrItems.push_back(object({
            {"handle_name", quote(pd.handleName)},
            {"available", boolean(pd.available)},
            {"max_power_limit_mw", number(pd.maxPowerLimitMw)},
            {"min_power_limit_mw", number(pd.minPowerLimitMw)},
            {"pl1_mw", number(pd.pl1Mw)},
            {"pl1_tau", number(pd.pl1Tau)},
            {"pl2_enabled", boolean(pd.pl2Enabled)},
            {"pl2_mw", number(pd.pl2Mw)},
            {"pl4_ac_mw", number(pd.pl4AcMw)},
            {"pl4_dc_mw", number(pd.pl4DcMw)}
        }));
    }

    std::vector<std::string> tempItems;
    tempItems.reserve(snap.temperatures.size());
    for (std::size_t i = 0; i < snap.temperatures.size(); ++i) {
        const core::R8ArcTempSensor &t = snap.temperatures[i];
        tempItems.push_back(object({
            {"name", quote(t.name)},
            {"available", boolean(t.available)},
            {"temp_c", number(t.tempC)}
        }));
    }

    std::vector<std::string> fanItems;
    fanItems.reserve(snap.fans.size());
    for (std::size_t i = 0; i < snap.fans.size(); ++i) {
        const core::R8ArcFanSensor &fn = snap.fans[i];
        fanItems.push_back(object({
            {"name", quote(fn.name)},
            {"available", boolean(fn.available)},
            {"rpm", number(fn.rpm)}
        }));
    }

    const std::string pciJson = object({
        {"available", boolean(snap.pci.available)},
        {"domain", uintJson(snap.pci.domain)},
        {"max_gen", intJson(snap.pci.maxGen)},
        {"max_width", intJson(snap.pci.maxWidth)},
        {"max_bw_gibs", number(snap.pci.maxBwGibs)},
        {"current_gen", intJson(snap.pci.currentGen)},
        {"current_width", intJson(snap.pci.currentWidth)},
        {"current_max_bw_gibs", number(snap.pci.currentMaxBwGibs)}
    });

    return object({
        {"power", powerJson},
        {"frequencies", array(freqItems)},
        {"memory_modules", array(memItems)},
        {"engines", array(engItems)},
        {"power_domains", array(pwrItems)},
        {"temperatures", array(tempItems)},
        {"fans", array(fanItems)},
        {"pci", pciJson}
    });
}

int runArcMonitor(const std::vector<std::string> &args,
                  std::ostream &out,
                  const BackendFactory &factory,
                  const R9D02DeviceOverrides &overrides) {
    const std::string &cmd = args[0];
    if (args.size() < 2u) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Missing subcommand for r9-arc-monitor (expected: open, refresh)", {});
    }
    const std::string &sub = args[1];
    if (sub != "open" && sub != "refresh") {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unknown subcommand for r9-arc-monitor: " + sub, {});
    }

    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> allowedFlags = {"--json"};
    std::vector<std::string> allowedKeys;
    if (sub == "open") {
        allowedKeys.push_back("--capture");
    } else {
        allowedKeys.push_back("--capture");
        allowedKeys.push_back("--adapter");
        allowedKeys.push_back("--samples");
        allowedKeys.push_back("--interval-ms");
    }

    if (opts.parse(args, 2u, allowedFlags, allowedKeys, parseErr) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {});
    }

    const bool hasCapture = opts.hasValue("--capture");
    const bool hasAdapter = opts.hasValue("--adapter");
    const bool hasSamples = opts.hasValue("--samples");
    const bool hasInterval = opts.hasValue("--interval-ms");

    if (hasCapture && (hasAdapter || hasSamples || hasInterval)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Conflicting options: --capture cannot be combined with live refresh options", {});
    }

    std::uint64_t adapterIdx = 0u;
    std::uint64_t samples = 1u;
    std::uint64_t intervalMs = 100u;
    if (sub == "refresh" && !hasCapture) {
        if (!opts.getUInt64("--adapter", adapterIdx, parseErr, 1023u, false, 0u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
        }
        if (!opts.getUInt64("--samples", samples, parseErr, 16u, false, 1u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
        }
        if (samples < 1u) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Invalid value for --samples: must be >= 1", {});
        }
        if (!opts.getUInt64("--interval-ms", intervalMs, parseErr, 5000u, false, 100u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
        }
    }

    if (hasCapture) {
        return emitBoardCaptureReplay(out, cmd, sub, opts.getString("--capture"),
                                      "arc_pm0", "arc-monitor-refresh");
    }

    std::shared_ptr<core::R8IgclBackend> igcl = acquireIgclBackend(factory, overrides);
    if (!igcl) {
        return r9EmitEnvelope(out, cmd, 3, -ENODEV, "IGCL / DRM backend unavailable", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)}
        });
    }

    core::R8ArcMonitorController ctrl(igcl.get());
    const core::R8ArcOpenResult openRes = ctrl.open();

    if (sub == "open") {
        ctrl.close();
        const Fields data = {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"status", quote(openRes.status)},
            {"ctl_result", quote(r9HexString(openRes.ctlResult, 4u))},
            {"process_exit_avoided", boolean(openRes.processExitAvoided)},
            {"dialog_title", quote(openRes.dialogTitle)},
            {"dialog_message", quote(openRes.dialogMessage)},
            {"adapter_count", uintJson(openRes.graphicsAdapters.size())},
            {"adapters", serializeArcAdapters(openRes.graphicsAdapters)}
        };
        if (openRes.error != 0) {
            const std::string msg = openRes.dialogMessage.empty()
                                        ? r9ErrnoMessage(openRes.error)
                                        : openRes.dialogMessage;
            return r9EmitEnvelope(out, cmd, 3, openRes.error, msg, data);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, "", data);
    }

    if (openRes.error != 0) {
        ctrl.close();
        const Fields data = {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"status", quote(openRes.status)},
            {"ctl_result", quote(r9HexString(openRes.ctlResult, 4u))},
            {"process_exit_avoided", boolean(openRes.processExitAvoided)},
            {"dialog_title", quote(openRes.dialogTitle)},
            {"dialog_message", quote(openRes.dialogMessage)},
            {"adapter_count", uintJson(openRes.graphicsAdapters.size())},
            {"adapters", serializeArcAdapters(openRes.graphicsAdapters)}
        };
        const std::string msg = openRes.dialogMessage.empty()
                                    ? r9ErrnoMessage(openRes.error)
                                    : openRes.dialogMessage;
        return r9EmitEnvelope(out, cmd, 3, openRes.error, msg, data);
    }

    std::uint32_t targetAdapter = static_cast<std::uint32_t>(adapterIdx);
    if (!hasAdapter && !openRes.graphicsAdapters.empty()) {
        targetAdapter = openRes.graphicsAdapters[0].index;
    }

    core::R8ArcRefreshResult refRes;
    for (std::uint64_t s = 0; s < samples; ++s) {
        if (s > 0u && intervalMs > 0u && !overrides.nowNs) {
            std::this_thread::sleep_for(std::chrono::milliseconds(intervalMs));
        }
        refRes = ctrl.refresh(targetAdapter, currentTimeNs(overrides));
        if (refRes.error != 0) {
            ctrl.close();
            return r9EmitEnvelope(out, cmd, 3, refRes.error, r9ErrnoMessage(refRes.error), {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"adapter_index", uintJson(targetAdapter)},
                {"samples_taken", uintJson(s)}
            });
        }
    }
    ctrl.close();

    const Fields data = {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"status", quote("ok")},
        {"adapter_index", uintJson(targetAdapter)},
        {"adapter_count", uintJson(openRes.graphicsAdapters.size())},
        {"adapters", serializeArcAdapters(openRes.graphicsAdapters)},
        {"samples_taken", uintJson(samples)},
        {"gpu_power_w", number(refRes.gpuPowerW)},
        {"vram_power_w", number(refRes.vramPowerW)},
        {"snapshot", serializeArcSnapshot(refRes.snapshot)},
        {"formatted_text", quote(refRes.formattedText)}
    };
    return r9EmitEnvelope(out, cmd, 0, 0, "", data);
}

// ===========================================================================
// 2. r9-cryo-cooler: [ports, telemetry, heartbeat, apply, reset]
// ===========================================================================
bool parseCryoCrcMode(const R9CliOptions &opts,
                      core::R8CryoCrcMode &outMode,
                      std::string &outModeName,
                      std::string &errorOut) {
    const std::string raw = opts.getString("--crc-mode", "safe");
    if (raw == "safe") {
        outMode = core::R8CryoCrcMode::SafeUnsigned;
        outModeName = "safe";
        return true;
    }
    if (raw == "legacy") {
        outMode = core::R8CryoCrcMode::LegacySignedCharQuirk;
        outModeName = "legacy";
        return true;
    }
    errorOut = "Invalid --crc-mode value (expected: safe or legacy): " + raw;
    return false;
}

std::string serializeCryoHeartbeatFlags(const std::array<bool, 18> &flags) {
    const auto &names = core::r8CryoHeartbeatFlagNames();
    std::vector<std::string> items;
    items.reserve(18u);
    for (std::size_t i = 0; i < 18u; ++i) {
        items.push_back(object({
            {"bit", uintJson(i)},
            {"name", quote(names[i])},
            {"set", boolean(flags[i])}
        }));
    }
    return array(items);
}

int runCryoCooler(const std::vector<std::string> &args,
                  std::ostream &out,
                  const BackendFactory &factory,
                  const R9D02DeviceOverrides &overrides) {
    const std::string &cmd = args[0];
    if (args.size() < 2u) {
        return r9EmitEnvelope(
            out, cmd, 2, -EINVAL,
            "Missing subcommand for r9-cryo-cooler (expected: ports, telemetry, heartbeat, apply, reset)",
            {});
    }
    const std::string &sub = args[1];
    if (sub != "ports" && sub != "telemetry" && sub != "heartbeat" &&
        sub != "apply" && sub != "reset") {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unknown subcommand for r9-cryo-cooler: " + sub, {});
    }

    R9CliOptions opts;
    std::string parseErr;
    std::vector<std::string> allowedFlags;
    std::vector<std::string> allowedKeys;
    allowedFlags.push_back("--json");

    if (sub == "telemetry" || sub == "heartbeat") {
        allowedFlags.push_back("--verify-rx-crc");
        allowedKeys.push_back("--port");
        allowedKeys.push_back("--crc-mode");
        allowedKeys.push_back("--capture");
    } else if (sub == "apply") {
        allowedFlags.push_back("--apply");
        allowedFlags.push_back("--verify-rx-crc");
        allowedFlags.push_back("--unregulated");
        allowedKeys.push_back("--port");
        allowedKeys.push_back("--crc-mode");
        allowedKeys.push_back("--capture");
        allowedKeys.push_back("--power-level");
        allowedKeys.push_back("--setpoint-offset");
        allowedKeys.push_back("--p-coef");
        allowedKeys.push_back("--i-coef");
        allowedKeys.push_back("--d-coef");
        allowedKeys.push_back("--target-temp");
        allowedKeys.push_back("--thermistor-coef");
        allowedKeys.push_back("--low-power-mode");
        allowedKeys.push_back("--temp-sensor-mode");
        allowedKeys.push_back("--enable-cryo");
    } else if (sub == "reset") {
        allowedFlags.push_back("--apply");
        allowedFlags.push_back("--verify-rx-crc");
        allowedKeys.push_back("--port");
        allowedKeys.push_back("--crc-mode");
    }

    if (opts.parse(args, 2u, allowedFlags, allowedKeys, parseErr) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {});
    }

    if (sub == "ports") {
        std::shared_ptr<core::R8SerialTransport> serial = acquireSerialTransport(factory, overrides);
        if (!serial) {
            return r9EmitEnvelope(out, cmd, 3, -ENODEV, "Serial port enumeration transport unavailable", {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        const std::vector<std::string> ports = serial->enumeratePorts();
        std::vector<std::string> portItems;
        portItems.reserve(ports.size());
        for (std::size_t i = 0; i < ports.size(); ++i) {
            portItems.push_back(quote(ports[i]));
        }
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"port_count", uintJson(ports.size())},
            {"ports", array(portItems)}
        });
    }

    const bool hasCapture = opts.hasValue("--capture");
    if (hasCapture) {
        if (opts.hasValue("--port") || opts.hasFlag("--apply") || opts.hasFlag("--unregulated") ||
            opts.hasValue("--power-level") || opts.hasValue("--setpoint-offset") ||
            opts.hasValue("--p-coef") || opts.hasValue("--i-coef") || opts.hasValue("--d-coef") ||
            opts.hasValue("--target-temp") || opts.hasValue("--thermistor-coef") ||
            opts.hasValue("--low-power-mode") || opts.hasValue("--temp-sensor-mode") ||
            opts.hasValue("--enable-cryo") || opts.hasValue("--crc-mode") ||
            opts.hasFlag("--verify-rx-crc")) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Conflicting options: --capture cannot be combined with live device options",
                                  {});
        }
        const char *expectedAction = (sub == "apply") ? "cryo-cooler-apply" : "cryo-cooler-poll";
        return emitBoardCaptureReplay(out, cmd, sub, opts.getString("--capture"),
                                      "intel_cryo_cooler", expectedAction);
    }

    // Validate explicit --apply write gate BEFORE acquiring any transport.
    if (sub == "apply" || sub == "reset") {
        std::string gateErr;
        if (r9RequireApplyFlag(opts, "r9-cryo-cooler " + sub, gateErr) != 0) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, gateErr, {});
        }
    }

    // Validate --crc-mode and --port BEFORE acquiring any transport.
    core::R8CryoCrcMode crcMode = core::R8CryoCrcMode::SafeUnsigned;
    std::string crcModeName;
    if (!parseCryoCrcMode(opts, crcMode, crcModeName, parseErr)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
    }

    if (!opts.hasValue("--port")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Missing required option: --port", {});
    }
    const std::string port = opts.getString("--port");
    if (!isSafePortPath(port)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Invalid device path for --port: " + port, {});
    }
    const bool verifyRxCrc = opts.hasFlag("--verify-rx-crc");

    // Pre-validate all settings for `apply` BEFORE acquiring any transport.
    const bool unregulated = (sub == "apply") && opts.hasFlag("--unregulated");
    const bool hasEnableCryo = (sub == "apply") && opts.hasValue("--enable-cryo");
    bool enableCryoVal = false;
    bool hasCustomSetting = false;
    core::R8CryoSettings settings;

    if (sub == "apply") {
        const char *const kManualKeys[9] = {
            "--power-level", "--setpoint-offset", "--p-coef", "--i-coef",
            "--d-coef", "--target-temp", "--thermistor-coef",
            "--low-power-mode", "--temp-sensor-mode"
        };
        for (int i = 0; i < 9; ++i) {
            if (opts.hasValue(kManualKeys[i])) hasCustomSetting = true;
        }
        if (unregulated && (hasCustomSetting || hasEnableCryo)) {
            return r9EmitEnvelope(
                out, cmd, 2, -EINVAL,
                "Conflicting options: --unregulated cannot be combined with custom settings or --enable-cryo",
                {});
        }
        if (hasEnableCryo && hasCustomSetting) {
            return r9EmitEnvelope(
                out, cmd, 2, -EINVAL,
                "Conflicting options: --enable-cryo cannot be combined with manual setting overrides",
                {});
        }
        if (hasEnableCryo && !opts.getBool("--enable-cryo", enableCryoVal, parseErr, true, false)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
        }
        if (unregulated) {
            settings = core::r8CryoUnregulatedPreset();
        } else if (hasEnableCryo) {
            settings.pCoef = enableCryoVal ? 100.0f : 0.0f;
            settings.iCoef = enableCryoVal ? 1.0f : 0.0f;
            settings.dCoef = 0.0f;
        } else {
            std::uint64_t uVal = 0;
            double dVal = 0.0;
            if (opts.hasValue("--power-level")) {
                if (!opts.getUInt64("--power-level", uVal, parseErr, 255u, true, 0u)) {
                    return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
                }
                settings.powerLevel = static_cast<std::uint32_t>(uVal);
            }
            if (opts.hasValue("--setpoint-offset")) {
                if (!opts.getDouble("--setpoint-offset", dVal, parseErr, -kSafeFloatLimit, kSafeFloatLimit, true)) {
                    return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
                }
                settings.setpointOffset = static_cast<float>(dVal);
            }
            if (opts.hasValue("--p-coef")) {
                if (!opts.getDouble("--p-coef", dVal, parseErr, -kSafeFloatLimit, kSafeFloatLimit, true)) {
                    return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
                }
                settings.pCoef = static_cast<float>(dVal);
            }
            if (opts.hasValue("--i-coef")) {
                if (!opts.getDouble("--i-coef", dVal, parseErr, -kSafeFloatLimit, kSafeFloatLimit, true)) {
                    return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
                }
                settings.iCoef = static_cast<float>(dVal);
            }
            if (opts.hasValue("--d-coef")) {
                if (!opts.getDouble("--d-coef", dVal, parseErr, -kSafeFloatLimit, kSafeFloatLimit, true)) {
                    return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
                }
                settings.dCoef = static_cast<float>(dVal);
            }
            if (opts.hasValue("--target-temp")) {
                if (!opts.getDouble("--target-temp", dVal, parseErr, -kSafeFloatLimit, kSafeFloatLimit, true)) {
                    return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
                }
                settings.targetCpuTemp = static_cast<float>(dVal);
            }
            if (opts.hasValue("--thermistor-coef")) {
                if (!opts.getDouble("--thermistor-coef", dVal, parseErr, -kSafeFloatLimit, kSafeFloatLimit, true)) {
                    return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
                }
                settings.thermistorCoef = static_cast<float>(dVal);
            }
            if (opts.hasValue("--low-power-mode")) {
                if (!opts.getUInt64("--low-power-mode", uVal, parseErr, 1u, true, 0u)) {
                    return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
                }
                settings.lowPowerMode = static_cast<std::uint32_t>(uVal);
            }
            if (opts.hasValue("--temp-sensor-mode")) {
                if (!opts.getUInt64("--temp-sensor-mode", uVal, parseErr, 1u, true, 0u)) {
                    return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
                }
                settings.tempSensorMode = static_cast<std::uint32_t>(uVal);
            }
            std::string valErr;
            if (core::R8CryoCoolerController::validateSettings(settings, valErr) != 0) {
                return r9EmitEnvelope(out, cmd, 2, -EINVAL, valErr, {});
            }
        }
    }

    // All validation passed; now acquire live Cryo transport.
    std::shared_ptr<core::R8CryoTransport> transport = acquireCryoTransport(factory, overrides);
    if (!transport) {
        return r9EmitEnvelope(out, cmd, 3, -ENODEV, "Cryo Cooler POSIX transport unavailable", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)},
            {"port", quote(port)}
        });
    }

    core::R8CryoCoolerController ctrl(transport.get(), crcMode, verifyRxCrc);
    int rc = ctrl.connect(port);
    if (rc != 0) {
        return r9EmitEnvelope(out, cmd, 3, rc, r9ErrnoMessage(rc), {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"port", quote(port)},
            {"crc_mode", quote(crcModeName)}
        });
    }

    if (sub == "heartbeat") {
        std::uint32_t bits = 0u;
        std::array<bool, 18> flags = {{
            false, false, false, false, false, false,
            false, false, false, false, false, false,
            false, false, false, false, false, false
        }};
        rc = ctrl.pollHeartbeat(bits, flags);
        ctrl.disconnect();
        if (rc != 0) {
            return r9EmitEnvelope(out, cmd, 3, rc, r9ErrnoMessage(rc), {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"port", quote(port)},
                {"crc_mode", quote(crcModeName)}
            });
        }
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"port", quote(port)},
            {"crc_mode", quote(crcModeName)},
            {"verify_rx_crc", boolean(verifyRxCrc)},
            {"heartbeat_bits", quote(r9HexString(bits, 4u))},
            {"heartbeat_bits_raw", uintJson(bits)},
            {"heartbeat_flags", serializeCryoHeartbeatFlags(flags)}
        });
    }

    if (sub == "telemetry") {
        core::R8CryoTelemetry tel;
        rc = ctrl.pollTelemetry(tel);
        ctrl.disconnect();
        if (rc != 0) {
            return r9EmitEnvelope(out, cmd, 3, rc, r9ErrnoMessage(rc), {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"port", quote(port)},
                {"crc_mode", quote(crcModeName)}
            });
        }
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"port", quote(port)},
            {"crc_mode", quote(crcModeName)},
            {"verify_rx_crc", boolean(verifyRxCrc)},
            {"hw_version", uintJson(tel.hwVersion)},
            {"fw_version", quote(tel.fwVersion)},
            {"tec_temp_c", number(static_cast<double>(tel.tecTempC))},
            {"pcb_temp_c", number(static_cast<double>(tel.pcbTempC))},
            {"humidity_pct", number(static_cast<double>(tel.humidityPct))},
            {"dew_point_temp_c", number(static_cast<double>(tel.dewPointTempC))},
            {"tec_voltage_v", number(tel.tecVoltageV)},
            {"tec_current_a", number(tel.tecCurrentA)},
            {"thermistor_coef", number(static_cast<double>(tel.thermistorCoef))},
            {"power_level", uintJson(tel.powerLevel)},
            {"low_power_mode", uintJson(tel.lowPowerMode)},
            {"temp_sensor_mode", uintJson(tel.tempSensorMode)},
            {"pid_point_offset", number(static_cast<double>(tel.pidPointOffset))},
            {"p_coef", number(static_cast<double>(tel.pCoef))},
            {"i_coef", number(static_cast<double>(tel.iCoef))},
            {"d_coef", number(static_cast<double>(tel.dCoef))},
            {"heartbeat_bits", quote(r9HexString(tel.heartbeatBits, 4u))},
            {"heartbeat_bits_raw", uintJson(tel.heartbeatBits)},
            {"heartbeat_flags", serializeCryoHeartbeatFlags(tel.heartbeatFlags)}
        });
    }

    if (sub == "apply") {
        std::string modeLabel = "custom";
        if (unregulated) {
            modeLabel = "unregulated";
            rc = ctrl.setUnregulated(true);
        } else if (hasEnableCryo) {
            modeLabel = enableCryoVal ? "enable_cryo" : "disable_cryo";
            rc = ctrl.setEnableCryo(enableCryoVal);
        } else {
            rc = ctrl.applySettings(settings);
        }
        ctrl.disconnect();
        if (rc != 0) {
            return r9EmitEnvelope(out, cmd, 3, rc, r9ErrnoMessage(rc), {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"port", quote(port)},
                {"crc_mode", quote(crcModeName)},
                {"mode", quote(modeLabel)}
            });
        }
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"port", quote(port)},
            {"crc_mode", quote(crcModeName)},
            {"verify_rx_crc", boolean(verifyRxCrc)},
            {"mode", quote(modeLabel)},
            {"applied", boolean(true)},
            {"power_level", uintJson(settings.powerLevel)},
            {"setpoint_offset", number(static_cast<double>(settings.setpointOffset))},
            {"p_coef", number(static_cast<double>(settings.pCoef))},
            {"i_coef", number(static_cast<double>(settings.iCoef))},
            {"d_coef", number(static_cast<double>(settings.dCoef))},
            {"target_cpu_temp", number(static_cast<double>(settings.targetCpuTemp))},
            {"thermistor_coef", number(static_cast<double>(settings.thermistorCoef))},
            {"low_power_mode", uintJson(settings.lowPowerMode)},
            {"temp_sensor_mode", uintJson(settings.tempSensorMode)}
        });
    }

    // sub == "reset"
    rc = ctrl.resetBoard();
    ctrl.disconnect();
    if (rc != 0) {
        return r9EmitEnvelope(out, cmd, 3, rc, r9ErrnoMessage(rc), {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"port", quote(port)},
            {"crc_mode", quote(crcModeName)}
        });
    }
    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"port", quote(port)},
        {"crc_mode", quote(crcModeName)},
        {"verify_rx_crc", boolean(verifyRxCrc)},
        {"reset_sent", boolean(true)}
    });
}

// ===========================================================================
// 3. r9-serial-monitor: [ports, send, record, svi-decode, slew-rate]
// ===========================================================================
bool parseSerialBaudOptions(const R9CliOptions &opts,
                            std::uint32_t &txBaudOut,
                            std::uint32_t &rxBaudOut,
                            std::string &errorOut) {
    txBaudOut = static_cast<std::uint32_t>(kDefaultSerialBaud);
    rxBaudOut = static_cast<std::uint32_t>(kDefaultSerialBaud);
    const bool hasBaud = opts.hasValue("--baud");
    const bool hasTx = opts.hasValue("--tx-baud");
    const bool hasRx = opts.hasValue("--rx-baud");
    if (hasBaud && (hasTx || hasRx)) {
        errorOut = "Conflicting options: --baud cannot be combined with --tx-baud or --rx-baud";
        return false;
    }
    std::uint64_t val = 0;
    if (hasBaud) {
        if (!opts.getUInt64("--baud", val, errorOut, kMaxSerialBaud, true, kDefaultSerialBaud)) {
            return false;
        }
        if (val == 0u) {
            errorOut = "Invalid baud rate for --baud: must be > 0";
            return false;
        }
        txBaudOut = static_cast<std::uint32_t>(val);
        rxBaudOut = static_cast<std::uint32_t>(val);
        return true;
    }
    if (hasTx) {
        if (!opts.getUInt64("--tx-baud", val, errorOut, kMaxSerialBaud, true, kDefaultSerialBaud)) {
            return false;
        }
        if (val == 0u) {
            errorOut = "Invalid baud rate for --tx-baud: must be > 0";
            return false;
        }
        txBaudOut = static_cast<std::uint32_t>(val);
    }
    if (hasRx) {
        if (!opts.getUInt64("--rx-baud", val, errorOut, kMaxSerialBaud, true, kDefaultSerialBaud)) {
            return false;
        }
        if (val == 0u) {
            errorOut = "Invalid baud rate for --rx-baud: must be > 0";
            return false;
        }
        rxBaudOut = static_cast<std::uint32_t>(val);
    }
    return true;
}

int emitSlewRateResult(std::ostream &out,
                       const std::string &cmd,
                       bool offline,
                       const std::string &sourceFieldKey,
                       const std::string &sourceFieldVal,
                       const core::R8SerialSlewResult &slew,
                       std::size_t rawByteCount,
                       std::uint64_t maxSamples,
                       bool includeBaud,
                       std::uint32_t txBaud,
                       std::uint32_t rxBaud,
                       std::size_t packSize) {
    if (slew.error != 0) {
        const std::string msg = slew.detail.empty() ? r9ErrnoMessage(slew.error) : slew.detail;
        return r9EmitEnvelope(out, cmd, 3, slew.error, msg, {
            {"subcommand", quote("slew-rate")},
            {"offline", boolean(offline)},
            {"hardware_accessed", boolean(!offline)},
            {sourceFieldKey, quote(sourceFieldVal)},
            {"raw_byte_count", uintJson(rawByteCount)}
        });
    }

    double minCode = 0.0;
    double maxCode = 0.0;
    if (!slew.samples.empty()) {
        minCode = slew.samples[0].rawCode;
        maxCode = slew.samples[0].rawCode;
        for (std::size_t i = 1; i < slew.samples.size(); ++i) {
            if (slew.samples[i].rawCode < minCode) minCode = slew.samples[i].rawCode;
            if (slew.samples[i].rawCode > maxCode) maxCode = slew.samples[i].rawCode;
        }
    }

    const std::size_t emitCount =
        (maxSamples == 0u || slew.samples.size() <= static_cast<std::size_t>(maxSamples))
            ? slew.samples.size()
            : static_cast<std::size_t>(maxSamples);
    const bool truncated = emitCount < slew.samples.size();

    std::vector<std::string> sampleItems;
    sampleItems.reserve(emitCount);
    for (std::size_t i = 0; i < emitCount; ++i) {
        sampleItems.push_back(object({
            {"time_ns", number(slew.samples[i].timeNs)},
            {"raw_code", number(slew.samples[i].rawCode)}
        }));
    }

    Fields data = {
        {"subcommand", quote("slew-rate")},
        {"offline", boolean(offline)},
        {"hardware_accessed", boolean(!offline)},
        {sourceFieldKey, quote(sourceFieldVal)},
        {"plot_title", quote(slew.plotTitle)},
        {"x_axis_label", quote(slew.xAxisLabel)},
        {"y_axis_label", quote(slew.yAxisLabel)},
        {"step_ns", number(core::R8SerialSlewStepNs)},
        {"raw_byte_count", uintJson(rawByteCount)},
        {"sample_count", uintJson(slew.samples.size())},
        {"samples_returned", uintJson(emitCount)},
        {"samples_truncated", boolean(truncated)},
        {"min_code", number(minCode)},
        {"max_code", number(maxCode)},
        {"samples", array(sampleItems)}
    };
    if (includeBaud) {
        data.push_back(std::make_pair(std::string("tx_baud"), uintJson(txBaud)));
        data.push_back(std::make_pair(std::string("rx_baud"), uintJson(rxBaud)));
        data.push_back(std::make_pair(std::string("pack_size"), uintJson(packSize)));
    }
    return r9EmitEnvelope(out, cmd, 0, 0, "", data);
}

int runSerialMonitor(const std::vector<std::string> &args,
                     std::ostream &out,
                     const BackendFactory &factory,
                     const R9D02DeviceOverrides &overrides) {
    const std::string &cmd = args[0];
    if (args.size() < 2u) {
        return r9EmitEnvelope(
            out, cmd, 2, -EINVAL,
            "Missing subcommand for r9-serial-monitor (expected: ports, send, record, svi-decode, slew-rate)",
            {});
    }
    const std::string &sub = args[1];
    if (sub != "ports" && sub != "send" && sub != "record" &&
        sub != "svi-decode" && sub != "slew-rate") {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unknown subcommand for r9-serial-monitor: " + sub, {});
    }

    R9CliOptions opts;
    std::string parseErr;
    std::vector<std::string> allowedFlags;
    std::vector<std::string> allowedKeys;
    allowedFlags.push_back("--json");

    if (sub == "send") {
        allowedFlags.push_back("--apply");
        allowedFlags.push_back("--read-reply");
        allowedKeys.push_back("--port");
        allowedKeys.push_back("--baud");
        allowedKeys.push_back("--tx-baud");
        allowedKeys.push_back("--rx-baud");
        allowedKeys.push_back("--data");
    } else if (sub == "record") {
        allowedKeys.push_back("--port");
        allowedKeys.push_back("--baud");
        allowedKeys.push_back("--tx-baud");
        allowedKeys.push_back("--rx-baud");
        allowedKeys.push_back("--pack-size");
        allowedKeys.push_back("--max-samples");
        allowedKeys.push_back("--capture");
    } else if (sub == "svi-decode") {
        allowedKeys.push_back("--file");
        allowedKeys.push_back("--capture");
    } else if (sub == "slew-rate") {
        allowedKeys.push_back("--file");
        allowedKeys.push_back("--capture");
        allowedKeys.push_back("--port");
        allowedKeys.push_back("--baud");
        allowedKeys.push_back("--tx-baud");
        allowedKeys.push_back("--rx-baud");
        allowedKeys.push_back("--pack-size");
        allowedKeys.push_back("--max-samples");
    }

    if (opts.parse(args, 2u, allowedFlags, allowedKeys, parseErr) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {});
    }

    // -----------------------------------------------------------------------
    // subcommand: ports
    // -----------------------------------------------------------------------
    if (sub == "ports") {
        std::shared_ptr<core::R8SerialTransport> serial = acquireSerialTransport(factory, overrides);
        if (!serial) {
            return r9EmitEnvelope(out, cmd, 3, -ENODEV, "Serial transport unavailable", {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        const std::vector<std::string> ports = serial->enumeratePorts();
        std::vector<std::string> items;
        items.reserve(ports.size());
        for (std::size_t i = 0; i < ports.size(); ++i) items.push_back(quote(ports[i]));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"port_count", uintJson(ports.size())},
            {"ports", array(items)}
        });
    }

    // -----------------------------------------------------------------------
    // subcommand: svi-decode (strictly offline, zero hardware/device calls)
    // -----------------------------------------------------------------------
    if (sub == "svi-decode") {
        const bool hasFile = opts.hasValue("--file");
        const bool hasCapture = opts.hasValue("--capture");
        if (hasFile == hasCapture) {
            return r9EmitEnvelope(
                out, cmd, 2, -EINVAL,
                hasFile ? "Conflicting options: specify only one of --file or --capture"
                        : "Missing required option: --file (or --capture)",
                {});
        }
        if (hasCapture) {
            return emitBoardCaptureReplay(out, cmd, sub, opts.getString("--capture"),
                                          "serial_mon", "serial-mon-svi-decode");
        }
        const std::string filePath = opts.getString("--file");
        std::string csvText;
        std::string readErr;
        const int readRc = r9ReadCaptureFileText(filePath, csvText, readErr);
        if (readRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, readRc, readErr, {
                {"subcommand", quote(sub)},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)},
                {"source_file", quote(filePath)}
            });
        }

        core::R8SerialMonController offlineCtrl(nullptr);
        const core::R8SerialSviResult svi = offlineCtrl.runSviDecode(csvText);
        if (svi.error != 0) {
            return r9EmitEnvelope(out, cmd, 3, svi.error, r9ErrnoMessage(svi.error), {
                {"subcommand", quote(sub)},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)},
                {"source_file", quote(filePath)}
            });
        }

        std::vector<std::string> pktItems;
        pktItems.reserve(svi.packets.size());
        for (std::size_t i = 0; i < svi.packets.size(); ++i) {
            const core::R8SviDecodedPacket &p = svi.packets[i];
            pktItems.push_back(object({
                {"cmd_type", quote(p.cmdType)},
                {"address", quote(r9HexString(p.address, 1u))},
                {"vid", uintJson(p.vid)},
                {"reg_index", quote(r9HexString(p.regIndex, 1u))},
                {"reg_name", quote(p.regName)},
                {"data", quote(r9HexString(p.data, 1u))},
                {"crc", quote(r9HexString(p.crc, 1u))},
                {"end_packet", quote(r9HexString(p.endPacket, 1u))},
                {"slave_ack", boolean(p.slaveAck)},
                {"ack_status", quote(p.ackStatus)},
                {"summary", quote(p.summary)}
            }));
        }

        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"source_file", quote(filePath)},
            {"packet_count", uintJson(svi.packets.size())},
            {"packets", array(pktItems)},
            {"svi_results_csv", quote(svi.sviResultsCsv)},
            {"debug_message", quote(svi.debugMessageTxt)},
            {"dialog_message", quote(svi.dialogMessage)}
        });
    }

    // -----------------------------------------------------------------------
    // subcommand: slew-rate (offline --file / --capture OR live --port)
    // -----------------------------------------------------------------------
    if (sub == "slew-rate") {
        const bool hasFile = opts.hasValue("--file");
        const bool hasCapture = opts.hasValue("--capture");
        const bool hasPort = opts.hasValue("--port");
        const int sourceCount = (hasFile ? 1 : 0) + (hasCapture ? 1 : 0) + (hasPort ? 1 : 0);
        if (sourceCount != 1) {
            return r9EmitEnvelope(
                out, cmd, 2, -EINVAL,
                sourceCount == 0
                    ? "Missing required source option: specify one of --file, --capture, or --port"
                    : "Conflicting source options: specify only one of --file, --capture, or --port",
                {});
        }

        const bool hasLiveOnly = opts.hasValue("--baud") || opts.hasValue("--tx-baud") ||
                                 opts.hasValue("--rx-baud") || opts.hasValue("--pack-size");
        if ((hasFile || hasCapture) && hasLiveOnly) {
            return r9EmitEnvelope(
                out, cmd, 2, -EINVAL,
                "Conflicting options: offline --file/--capture cannot be combined with baud or --pack-size",
                {});
        }
        if (hasCapture && opts.hasValue("--max-samples")) {
            return r9EmitEnvelope(
                out, cmd, 2, -EINVAL,
                "Conflicting options: --capture cannot be combined with --max-samples", {});
        }

        std::uint64_t maxSamples = kDefaultMaxSamples;
        if (!hasCapture) {
            if (!opts.getUInt64("--max-samples", maxSamples, parseErr,
                                kMaxAllowedSamples, false, kDefaultMaxSamples)) {
                return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
            }
        }

        if (hasCapture) {
            return emitBoardCaptureReplay(out, cmd, sub, opts.getString("--capture"),
                                          "serial_mon", "serial-mon-slew-rate");
        }

        if (hasFile) {
            const std::string filePath = opts.getString("--file");
            std::vector<std::uint8_t> rawBytes;
            std::string readErr;
            const int readRc = r9ReadCaptureFileBytes(filePath, rawBytes, readErr);
            if (readRc != 0) {
                return r9EmitEnvelope(out, cmd, 3, readRc, readErr, {
                    {"subcommand", quote(sub)},
                    {"offline", boolean(true)},
                    {"hardware_accessed", boolean(false)},
                    {"source_file", quote(filePath)}
                });
            }
            const core::R8SerialSlewResult slew = core::r8DecodeSlewRateBytes(rawBytes);
            return emitSlewRateResult(out, cmd, true, "source_file", filePath,
                                      slew, rawBytes.size(), maxSamples, false, 0u, 0u, 0u);
        }

        // Live slew-rate capture over --port
        const std::string port = opts.getString("--port");
        if (!isSafePortPath(port)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Invalid device path for --port: " + port, {});
        }
        std::uint32_t txBaud = 0u;
        std::uint32_t rxBaud = 0u;
        if (!parseSerialBaudOptions(opts, txBaud, rxBaud, parseErr)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
        }
        std::uint64_t packSize = core::R8SerialSlewPackSize;
        if (!opts.getUInt64("--pack-size", packSize, parseErr,
                            kMaxSerialPackSize, false, core::R8SerialSlewPackSize)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
        }
        if (packSize < 2u) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Invalid value for --pack-size: must be >= 2", {});
        }

        std::shared_ptr<core::R8SerialTransport> serial = acquireSerialTransport(factory, overrides);
        if (!serial) {
            return r9EmitEnvelope(out, cmd, 3, -ENODEV, "Serial transport unavailable", {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)},
                {"port", quote(port)}
            });
        }

        TargetedSerialTransport targeted(serial.get(), port);
        core::R8SerialMonController ctrl(&targeted);
        int rc = ctrl.setTxBaudText(std::to_string(txBaud));
        if (rc == 0) rc = ctrl.setRxBaudText(std::to_string(rxBaud));
        if (rc == 0) rc = ctrl.initialize();
        if (rc != 0) {
            ctrl.shutdown();
            return r9EmitEnvelope(out, cmd, 3, rc, r9ErrnoMessage(rc), {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"port", quote(port)},
                {"tx_baud", uintJson(txBaud)},
                {"rx_baud", uintJson(rxBaud)}
            });
        }
        const core::R8SerialSlewResult slew = ctrl.runSlewRate(static_cast<std::size_t>(packSize));
        ctrl.shutdown();
        return emitSlewRateResult(out, cmd, false, "port", port, slew,
                                  slew.samples.size() * 2u, maxSamples, true,
                                  txBaud, rxBaud, static_cast<std::size_t>(packSize));
    }

    // -----------------------------------------------------------------------
    // subcommand: record (offline --capture OR live --port)
    // -----------------------------------------------------------------------
    if (sub == "record") {
        const bool hasCapture = opts.hasValue("--capture");
        const bool hasPort = opts.hasValue("--port");
        if (hasCapture) {
            if (hasPort || opts.hasValue("--baud") || opts.hasValue("--tx-baud") ||
                opts.hasValue("--rx-baud") || opts.hasValue("--pack-size") ||
                opts.hasValue("--max-samples")) {
                return r9EmitEnvelope(
                    out, cmd, 2, -EINVAL,
                    "Conflicting options: --capture cannot be combined with live record options",
                    {});
            }
            return emitBoardCaptureReplay(out, cmd, sub, opts.getString("--capture"),
                                          "serial_mon", "serial-mon-record");
        }
        if (!hasPort) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Missing required option: --port (or --capture)", {});
        }
        const std::string port = opts.getString("--port");
        if (!isSafePortPath(port)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Invalid device path for --port: " + port, {});
        }
        std::uint32_t txBaud = 0u;
        std::uint32_t rxBaud = 0u;
        if (!parseSerialBaudOptions(opts, txBaud, rxBaud, parseErr)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
        }
        std::uint64_t packSize = core::R8SerialRecordPackSize;
        if (!opts.getUInt64("--pack-size", packSize, parseErr,
                            kMaxSerialPackSize, false, core::R8SerialRecordPackSize)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
        }
        if (packSize < 1u) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Invalid value for --pack-size: must be >= 1", {});
        }
        std::uint64_t maxSamples = kDefaultMaxSamples;
        if (!opts.getUInt64("--max-samples", maxSamples, parseErr,
                            kMaxAllowedSamples, false, kDefaultMaxSamples)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
        }

        std::shared_ptr<core::R8SerialTransport> serial = acquireSerialTransport(factory, overrides);
        if (!serial) {
            return r9EmitEnvelope(out, cmd, 3, -ENODEV, "Serial transport unavailable", {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)},
                {"port", quote(port)}
            });
        }

        TargetedSerialTransport targeted(serial.get(), port);
        core::R8SerialMonController ctrl(&targeted);
        int rc = ctrl.setTxBaudText(std::to_string(txBaud));
        if (rc == 0) rc = ctrl.setRxBaudText(std::to_string(rxBaud));
        if (rc == 0) rc = ctrl.initialize();
        if (rc != 0) {
            ctrl.shutdown();
            return r9EmitEnvelope(out, cmd, 3, rc, r9ErrnoMessage(rc), {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"port", quote(port)},
                {"tx_baud", uintJson(txBaud)},
                {"rx_baud", uintJson(rxBaud)}
            });
        }
        const core::R8SerialRecordResult rec = ctrl.runRecord(static_cast<std::size_t>(packSize));
        ctrl.shutdown();
        if (rec.error != 0) {
            return r9EmitEnvelope(out, cmd, 3, rec.error, r9ErrnoMessage(rec.error), {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"port", quote(port)},
                {"tx_baud", uintJson(txBaud)},
                {"rx_baud", uintJson(rxBaud)},
                {"pack_size", uintJson(packSize)}
            });
        }

        std::string csvOut = rec.recordCsv;
        bool csvTruncated = false;
        if (maxSamples > 0u && rec.sampleCount > static_cast<std::size_t>(maxSamples)) {
            csvTruncated = true;
            std::size_t linesSeen = 0u;
            std::size_t cutPos = 0u;
            while (cutPos < csvOut.size() && linesSeen < static_cast<std::size_t>(maxSamples)) {
                const std::size_t nl = csvOut.find('\n', cutPos);
                if (nl == std::string::npos) {
                    cutPos = csvOut.size();
                    break;
                }
                cutPos = nl + 1u;
                ++linesSeen;
            }
            csvOut.resize(cutPos);
        }

        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"port", quote(port)},
            {"tx_baud", uintJson(txBaud)},
            {"rx_baud", uintJson(rxBaud)},
            {"pack_size", uintJson(packSize)},
            {"sample_count", uintJson(rec.sampleCount)},
            {"csv_truncated", boolean(csvTruncated)},
            {"dialog_message", quote(rec.dialogMessage)},
            {"record_csv", quote(csvOut)}
        });
    }

    // -----------------------------------------------------------------------
    // subcommand: send (requires --apply, --port, --data)
    // -----------------------------------------------------------------------
    {
        std::string gateErr;
        if (r9RequireApplyFlag(opts, "r9-serial-monitor send", gateErr) != 0) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, gateErr, {});
        }
    }
    if (!opts.hasValue("--port")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Missing required option: --port", {});
    }
    const std::string port = opts.getString("--port");
    if (!isSafePortPath(port)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Invalid device path for --port: " + port, {});
    }
    if (!opts.hasValue("--data")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Missing required option: --data", {});
    }
    const std::string payload = opts.getString("--data");
    std::uint32_t txBaud = 0u;
    std::uint32_t rxBaud = 0u;
    if (!parseSerialBaudOptions(opts, txBaud, rxBaud, parseErr)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
    }
    const bool readReply = opts.hasFlag("--read-reply");

    std::shared_ptr<core::R8SerialTransport> serial = acquireSerialTransport(factory, overrides);
    if (!serial) {
        return r9EmitEnvelope(out, cmd, 3, -ENODEV, "Serial transport unavailable", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)},
            {"port", quote(port)}
        });
    }

    TargetedSerialTransport targeted(serial.get(), port);
    core::R8SerialMonController ctrl(&targeted);
    int rc = ctrl.setTxBaudText(std::to_string(txBaud));
    if (rc == 0) rc = ctrl.setRxBaudText(std::to_string(rxBaud));
    if (rc == 0) rc = ctrl.initialize();
    if (rc == 0) rc = ctrl.sendText(payload);
    if (rc == 0 && readReply) rc = ctrl.pollReceive();
    const std::string replyText = ctrl.logText();
    ctrl.shutdown();

    if (rc != 0) {
        return r9EmitEnvelope(out, cmd, 3, rc, r9ErrnoMessage(rc), {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"port", quote(port)},
            {"tx_baud", uintJson(txBaud)},
            {"rx_baud", uintJson(rxBaud)}
        });
    }

    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"port", quote(port)},
        {"tx_baud", uintJson(txBaud)},
        {"rx_baud", uintJson(rxBaud)},
        {"bytes_sent", uintJson(payload.size())},
        {"read_reply", boolean(readReply)},
        {"reply_text", quote(replyText)}
    });
}

// ===========================================================================
// 4. r9-whea-monitor: [poll, parse] (ReadOnly)
// ===========================================================================
std::string serializeWheaTimestamp(const core::R8WheaTimestamp &ts) {
    if (!ts.valid) return "null";
    return object({
        {"date", quote(ts.dateStr)},
        {"time", quote(ts.timeStr)},
        {"year", intJson(ts.year)},
        {"month", intJson(ts.month)},
        {"day", intJson(ts.day)},
        {"hour", intJson(ts.hour)},
        {"minute", intJson(ts.minute)},
        {"second", number(ts.second)}
    });
}

std::string serializeWheaEvents(const std::vector<core::R8WheaEventRecord> &events) {
    std::vector<std::string> items;
    items.reserve(events.size());
    for (std::size_t i = 0; i < events.size(); ++i) {
        const core::R8WheaEventRecord &e = events[i];
        items.push_back(object({
            {"date", quote(e.timestamp.dateStr)},
            {"time", quote(e.timestamp.timeStr)},
            {"apic_id", uintJson(e.apicId)},
            {"thread_id", intJson(e.threadId)},
            {"pid", uintJson(e.pid)},
            {"process_name", quote(e.processName)}
        }));
    }
    return array(items);
}

std::string serializeLinuxRasDimms(const std::vector<core::R8LinuxEdacDimmInfo> &dimms) {
    std::vector<std::string> items;
    items.reserve(dimms.size());
    for (std::size_t i = 0; i < dimms.size(); ++i) {
        const core::R8LinuxEdacDimmInfo &d = dimms[i];
        items.push_back(object({
            {"id", quote(d.id)},
            {"label", quote(d.label)},
            {"location", quote(d.location)},
            {"mem_type", quote(d.memType)},
            {"edac_mode", quote(d.edacMode)},
            {"size_mb", uintJson(d.sizeMb)},
            {"ce_count", uintJson(d.ceCount)},
            {"ue_count", uintJson(d.ueCount)}
        }));
    }
    return array(items);
}

std::string serializeLinuxRasMcs(const std::vector<core::R8LinuxEdacMcInfo> &mcs) {
    std::vector<std::string> items;
    items.reserve(mcs.size());
    for (std::size_t i = 0; i < mcs.size(); ++i) {
        const core::R8LinuxEdacMcInfo &mc = mcs[i];
        items.push_back(object({
            {"id", quote(mc.id)},
            {"mc_name", quote(mc.mcName)},
            {"size_mb", uintJson(mc.sizeMb)},
            {"seconds_since_reset", uintJson(mc.secondsSinceReset)},
            {"ce_count", uintJson(mc.ceCount)},
            {"ue_count", uintJson(mc.ueCount)},
            {"ce_noinfo_count", uintJson(mc.ceNoinfoCount)},
            {"ue_noinfo_count", uintJson(mc.ueNoinfoCount)},
            {"dimm_count", uintJson(mc.dimms.size())},
            {"dimms", serializeLinuxRasDimms(mc.dimms)}
        }));
    }
    return array(items);
}

std::string serializeLinuxRasEvents(const std::vector<core::R8LinuxHwErrorEvent> &events) {
    std::vector<std::string> items;
    items.reserve(events.size());
    for (std::size_t i = 0; i < events.size(); ++i) {
        const core::R8LinuxHwErrorEvent &ev = events[i];
        items.push_back(object({
            {"source", quote(ev.source)},
            {"severity", quote(ev.severity)},
            {"kmsg_seq", uintJson(ev.kmsgSeq)},
            {"timestamp_us", uintJson(ev.timestampUs)},
            {"error_count", uintJson(ev.errorCount)},
            {"cpu", intJson(ev.cpu)},
            {"mc_id", intJson(ev.mcId)},
            {"dimm_label", quote(ev.dimmLabel)},
            {"error_type", quote(ev.errorType)},
            {"phys_addr", quote(ev.physAddr)},
            {"raw_line", quote(ev.rawLine)}
        }));
    }
    return array(items);
}

std::string serializeLinuxRasSummary(const core::R8LinuxRasSummary &ras) {
    if (!ras.populated) return "null";
    std::vector<std::string> dimmLabels;
    dimmLabels.reserve(ras.dimmLabelsWithErrors.size());
    for (std::size_t i = 0; i < ras.dimmLabelsWithErrors.size(); ++i) {
        dimmLabels.push_back(quote(ras.dimmLabelsWithErrors[i]));
    }
    return object({
        {"populated", boolean(ras.populated)},
        {"kmsg_accessible", boolean(ras.kmsgAccessible)},
        {"kmsg_error", intJson(ras.kmsgError)},
        {"kmsg_truncated", boolean(ras.kmsgTruncated)},
        {"kmsg_records_scanned", uintJson(ras.kmsgRecordsScanned)},
        {"edac_sysfs_ce_total", uintJson(ras.edacSysfsCeTotal)},
        {"edac_sysfs_ue_total", uintJson(ras.edacSysfsUeTotal)},
        {"kmsg_apei_corrected_count", uintJson(ras.kmsgApeiCorrectedCount)},
        {"kmsg_apei_uncorrected_count", uintJson(ras.kmsgApeiUncorrectedCount)},
        {"kmsg_edac_ce_events", uintJson(ras.kmsgEdacCeEvents)},
        {"kmsg_edac_ce_count_sum", uintJson(ras.kmsgEdacCeCountSum)},
        {"kmsg_edac_ue_events", uintJson(ras.kmsgEdacUeEvents)},
        {"kmsg_edac_ue_count_sum", uintJson(ras.kmsgEdacUeCountSum)},
        {"kmsg_mce_events", uintJson(ras.kmsgMceEvents)},
        {"total_ce_errors", uintJson(ras.totalCeErrors)},
        {"total_ue_errors", uintJson(ras.totalUeErrors)},
        {"memory_controller_count", uintJson(ras.memoryControllers.size())},
        {"memory_controllers", serializeLinuxRasMcs(ras.memoryControllers)},
        {"dimm_labels_with_errors", array(dimmLabels)},
        {"recent_event_count", uintJson(ras.recentEvents.size())},
        {"recent_events", serializeLinuxRasEvents(ras.recentEvents)}
    });
}

int emitWheaReport(std::ostream &out,
                   const std::string &cmd,
                   const std::string &sub,
                   bool offline,
                   const std::string &sourceFile,
                   const core::R8WheaReport &rep) {
    Fields data = {
        {"subcommand", quote(sub)},
        {"offline", boolean(offline)},
        {"hardware_accessed", boolean(!offline)},
        {"status", quote(rep.status)},
        {"has_boot_event", boolean(rep.hasBootEvent)},
        {"linux_mce_fallback_used", boolean(rep.linuxMceFallbackUsed)},
        {"boot_timestamp", serializeWheaTimestamp(rep.bootTimestamp)},
        {"total_recent_boot_errors", uintJson(rep.totalRecentBootErrors)},
        {"malformed_records_skipped", uintJson(rep.malformedRecordsSkipped)},
        {"recent_boot_count", uintJson(rep.recentBoot.size())},
        {"recent_boot", serializeWheaEvents(rep.recentBoot)},
        {"previous_boot_count", uintJson(rep.previousBoot.size())},
        {"previous_boot", serializeWheaEvents(rep.previousBoot)},
        {"linux_ras", serializeLinuxRasSummary(rep.linuxRas)},
        {"formatted_text", quote(rep.formattedText)}
    };
    if (!sourceFile.empty()) {
        data.push_back(std::make_pair(std::string("source_file"), quote(sourceFile)));
    }
    if (rep.error != 0) {
        return r9EmitEnvelope(out, cmd, 3, rep.error, r9ErrnoMessage(rep.error), data);
    }
    return r9EmitEnvelope(out, cmd, 0, 0, "", data);
}

int runWheaMonitor(const std::vector<std::string> &args,
                   std::ostream &out,
                   const BackendFactory &factory,
                   const R9D02DeviceOverrides &overrides) {
    const std::string &cmd = args[0];
    if (args.size() < 2u) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Missing subcommand for r9-whea-monitor (expected: poll, parse)", {});
    }
    const std::string &sub = args[1];
    if (sub != "poll" && sub != "parse") {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unknown subcommand for r9-whea-monitor: " + sub, {});
    }

    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> allowedFlags = {"--json"};
    std::vector<std::string> allowedKeys;
    if (sub == "parse") {
        allowedKeys.push_back("--file");
        allowedKeys.push_back("--capture");
    }

    if (opts.parse(args, 2u, allowedFlags, allowedKeys, parseErr) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {});
    }

    if (sub == "parse") {
        const bool hasFile = opts.hasValue("--file");
        const bool hasCapture = opts.hasValue("--capture");
        if (hasFile == hasCapture) {
            return r9EmitEnvelope(
                out, cmd, 2, -EINVAL,
                hasFile ? "Conflicting options: specify only one of --file or --capture"
                        : "Missing required option: --file (or --capture)",
                {});
        }
        if (hasCapture) {
            return emitBoardCaptureReplay(out, cmd, sub, opts.getString("--capture"),
                                          "whea_monitor", "whea-monitor-parse");
        }
        const std::string filePath = opts.getString("--file");
        std::string content;
        std::string readErr;
        const int readRc = r9ReadCaptureFileText(filePath, content, readErr);
        if (readRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, readRc, readErr, {
                {"subcommand", quote(sub)},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)},
                {"source_file", quote(filePath)}
            });
        }
        const std::vector<std::string> lines = splitLinesStripCr(content);
        const core::R8WheaReport rep = core::R8WheaMonitorController::parseLines(lines, nullptr);
        return emitWheaReport(out, cmd, sub, true, filePath, rep);
    }

    // sub == "poll"
    std::shared_ptr<core::R8WheaLogSource> whea = acquireWheaSource(factory, overrides);
    if (!whea) {
        return r9EmitEnvelope(out, cmd, 3, -ENODEV, "WHEA / Linux MCE log source unavailable", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)}
        });
    }

    core::R8WheaMonitorController ctrl(whea.get());
    const core::R8WheaReport rep = ctrl.poll();
    return emitWheaReport(out, cmd, sub, false, std::string(), rep);
}

} // namespace

bool isR9D02Command(const std::string &name) {
    return name == "r9-arc-monitor" ||
           name == "r9-cryo-cooler" ||
           name == "r9-serial-monitor" ||
           name == "r9-whea-monitor";
}

int runR9D02Command(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory) {
    return runR9D02CommandWithDevices(args, out, factory, R9D02DeviceOverrides());
}

int runR9D02CommandWithDevices(const std::vector<std::string> &args,
                               std::ostream &out,
                               const BackendFactory &factory,
                               const R9D02DeviceOverrides &overrides) {
    if (args.empty()) {
        return r9EmitEnvelope(out, std::string(), 2, -EINVAL, "Missing R9 D02 command", {});
    }
    if (args[0] == "r9-arc-monitor") {
        return runArcMonitor(args, out, factory, overrides);
    }
    if (args[0] == "r9-cryo-cooler") {
        return runCryoCooler(args, out, factory, overrides);
    }
    if (args[0] == "r9-serial-monitor") {
        return runSerialMonitor(args, out, factory, overrides);
    }
    if (args[0] == "r9-whea-monitor") {
        return runWheaMonitor(args, out, factory, overrides);
    }
    return r9EmitEnvelope(out, args[0], 2, -EINVAL, "Unknown R9 D02 command: " + args[0], {});
}

const char *r9D02HelpAppendix() {
    return "\nR9 D02 OS-device telemetry & serial commands:\n"
           "  r9-arc-monitor <open|refresh> [--adapter N] [--samples N] [--interval-ms N] [--capture FILE] [--json]\n"
           "                                   Intel ARC GPU monitor (IGCL/DRM read-only or offline capture)\n"
           "  r9-cryo-cooler <ports|telemetry|heartbeat|apply|reset> [--port DEV] [--crc-mode safe|legacy]\n"
           "                 [--verify-rx-crc] [--target-temp C] [--power-level 0..255] [--unregulated]\n"
           "                 [--capture FILE] [--apply] [--json]\n"
           "                                   Intel Cryo Cooler controller (--apply required for apply/reset)\n"
           "  r9-serial-monitor <ports|send|record|svi-decode|slew-rate> [--port DEV] [--baud N] [--data TEXT]\n"
           "                    [--pack-size N] [--file FILE] [--capture FILE] [--apply] [--json]\n"
           "                                   Serial monitor, SVI decoder & slew-rate analyzer (--apply for send)\n"
           "  r9-whea-monitor <poll|parse> [--file FILE] [--capture FILE] [--json]\n"
           "                                   WHEA / Linux MCE & EDAC error monitor (read-only)\n";
}

} } // namespace octool::cli
