// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d03_cmd.h"

#include "json.h"
#include "r9_cli_common.h"
#include "core/board_panel.h"
#include "core/board_panel_registry.h"
#include "core/bounded_json.h"
#include "core/r84_s01_rw_debug.h"
#include "core/r8_hw_transport.h"

#include <cerrno>
#include <cstdint>
#include <limits>
#include <map>
#include <ostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace octool { namespace cli {

namespace {

const char *const kCmdName = "r9-rw-debug";

int failUsage(std::ostream &out,
              const std::string &cmd,
              const std::string &subcmd,
              const std::string &detail) {
    Fields data;
    if (!subcmd.empty()) {
        data.push_back(std::make_pair(std::string("subcommand"), quote(subcmd)));
    }
    return r9EmitEnvelope(out, cmd, 2, -EINVAL, detail, data);
}

int failOp(std::ostream &out,
           const std::string &cmd,
           const std::string &subcmd,
           int err,
           const std::string &detail,
           const Fields &extra = Fields()) {
    const int normalizedErr = (err == 0) ? -EIO : ((err > 0) ? -err : err);
    const std::string msg = detail.empty() ? r9ErrnoMessage(normalizedErr) : detail;
    Fields data;
    data.push_back(std::make_pair(std::string("subcommand"), quote(subcmd)));
    for (std::size_t i = 0; i < extra.size(); ++i) {
        data.push_back(extra[i]);
    }
    return r9EmitEnvelope(out, cmd, 3, normalizedErr, msg, data);
}

bool checkNoPositionals(const R9CliOptions &opts, std::string &errorOut) {
    if (!opts.positionals().empty()) {
        errorOut = "Unexpected positional argument: " + opts.positionals().front();
        return false;
    }
    return true;
}

std::string hexUnprefixed(std::uint64_t value, unsigned minDigits) {
    return core::r84FormatHexUpper(value, minDigits);
}

std::uint64_t maxValueForWidth(int width) {
    switch (width) {
    case 1: return 0xFFu;
    case 2: return 0xFFFFu;
    case 4: return 0xFFFFFFFFu;
    case 8: return std::numeric_limits<std::uint64_t>::max();
    default: return 0u;
    }
}

std::string serializeBoardFields(const std::vector<core::BoardPanelField> &fields) {
    std::vector<std::string> items;
    items.reserve(fields.size());
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const core::BoardPanelField &f = fields[i];
        items.push_back(object({
            {"control", quote(f.control)},
            {"label", quote(f.label)},
            {"raw", quote(f.raw)},
            {"display", quote(f.display)},
            {"visible", boolean(f.visible)}
        }));
    }
    return array(items);
}

int runOfflineCapture(std::ostream &out,
                      const std::string &subcmd,
                      const std::string &capturePath,
                      const std::string &defaultAction,
                      const std::string &altAction,
                      bool isWrite,
                      const std::map<std::string, std::string> &edits) {
    std::string rawJson;
    std::string readErr;
    const int readRc = r9ReadCaptureFileText(capturePath, rawJson, readErr);
    if (readRc != 0) {
        return failOp(out, kCmdName, subcmd, readRc, readErr, {
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"capture_file", quote(capturePath)}
        });
    }

    core::capture_json::Json parsed;
    try {
        parsed = core::capture_json::Parser(rawJson, core::BoardPanelCaptureMaxBytes).parse();
    } catch (const std::invalid_argument &ex) {
        return failOp(out, kCmdName, subcmd, -EINVAL, ex.what(), {
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"capture_file", quote(capturePath)}
        });
    }

    if (parsed.kind != core::capture_json::Json::Object) {
        return failOp(out, kCmdName, subcmd, -EINVAL, "Capture JSON root must be an object", {
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"capture_file", quote(capturePath)}
        });
    }

    core::BoardPanelResult result;
    const bool isEnvelope = parsed.has("schema") && parsed.has("board") &&
                            parsed.has("action") && parsed.has("inputs");
    if (isEnvelope) {
        const core::capture_json::Json &boardNode = parsed.at("board");
        const core::capture_json::Json &actionNode = parsed.at("action");
        if (boardNode.kind != core::capture_json::Json::String ||
            actionNode.kind != core::capture_json::Json::String) {
            return failOp(out, kCmdName, subcmd, -EINVAL, "Invalid capture board/action field", {
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)},
                {"capture_file", quote(capturePath)}
            });
        }
        const bool actionMatches = (boardNode.text == "global") &&
                                   (actionNode.text == defaultAction ||
                                    (!altAction.empty() && actionNode.text == altAction));
        if (!actionMatches) {
            return failOp(out, kCmdName, subcmd, -EINVAL,
                          "Capture action '" + boardNode.text + "/" + actionNode.text +
                              "' does not match subcommand '" + subcmd + "'",
                          {
                              {"offline", boolean(true)},
                              {"hardware_accessed", boolean(false)},
                              {"capture_file", quote(capturePath)}
                          });
        }
        result = edits.empty()
            ? core::decodeBoardPanelCapture(rawJson)
            : core::simulateBoardPanelEdit(rawJson, edits);
    } else {
        const core::PanelAction *act =
            core::findPanelActionInTable(core::r84S01Actions(), "global", defaultAction);
        if (!act || !act->decode) {
            return failOp(out, kCmdName, subcmd, -ENOENT,
                          "Unknown S01 capture action: " + defaultAction, {
                              {"offline", boolean(true)},
                              {"hardware_accessed", boolean(false)},
                              {"capture_file", quote(capturePath)}
                          });
        }
        result.board = "global";
        result.action = defaultAction;
        try {
            act->decode(parsed, result, edits.empty() ? nullptr : &edits);
        } catch (const std::invalid_argument &ex) {
            result.error = -EINVAL;
            result.detail = ex.what();
        }
    }

    if (result.error != 0) {
        return failOp(out, kCmdName, subcmd, result.error, result.detail, {
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"capture_file", quote(capturePath)},
            {"panel", quote(result.panel)},
            {"action", quote(result.action)}
        });
    }

    Fields data = {
        {"subcommand", quote(subcmd)},
        {"offline", boolean(true)},
        {"hardware_accessed", boolean(false)},
        {"capture_file", quote(capturePath)},
        {"board", quote(result.board)},
        {"panel", quote(result.panel)},
        {"action", quote(result.action)},
        {"fields", serializeBoardFields(result.fields)}
    };
    if (isWrite) {
        data.push_back(std::make_pair(std::string("applied"), boolean(true)));
        data.push_back(std::make_pair(std::string("simulated_write"), boolean(!edits.empty())));
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, std::string(), data);
}

// ---------------------------------------------------------------------------
// 1. msr-read / msr-write (R84RwMsrController)
// ---------------------------------------------------------------------------
int handleMsr(const std::vector<std::string> &args,
              std::ostream &out,
              const BackendFactory &factory,
              bool isWrite) {
    const std::string subcmd = isWrite ? "msr-write" : "msr-read";
    R9CliOptions opts;
    std::string err;

    std::vector<std::string> flags;
    flags.push_back("--json");
    if (isWrite) flags.push_back("--apply");

    std::vector<std::string> keys;
    keys.push_back("--cpu");
    keys.push_back("--reg");
    keys.push_back("--capture");
    if (isWrite) {
        keys.push_back("--value");
        keys.push_back("--edx");
        keys.push_back("--eax");
    }

    if (opts.parse(args, 2u, flags, keys, err) != 0 || !checkNoPositionals(opts, err)) {
        return failUsage(out, kCmdName, subcmd, err);
    }
    if (isWrite && r9RequireApplyFlag(opts, std::string(kCmdName) + " " + subcmd, err) != 0) {
        return failUsage(out, kCmdName, subcmd, err);
    }

    const bool hasCapture = opts.hasValue("--capture");
    std::uint64_t cpu64 = 0;
    std::uint64_t reg64 = 0;
    if (!opts.getUInt64("--cpu", cpu64, err, 0xFFFFFu, false, 0u)) {
        return failUsage(out, kCmdName, subcmd, err);
    }
    if (!opts.getUInt64("--reg", reg64, err, 0xFFFFFFFFu, !hasCapture, 0u)) {
        return failUsage(out, kCmdName, subcmd, err);
    }

    bool hasWriteVal = false;
    std::uint32_t edx = 0;
    std::uint32_t eax = 0;
    if (isWrite) {
        const bool hasVal = opts.hasValue("--value");
        const bool hasEdx = opts.hasValue("--edx");
        const bool hasEax = opts.hasValue("--eax");
        if (hasVal && (hasEdx || hasEax)) {
            return failUsage(out, kCmdName, subcmd,
                             "Specify either --value or --edx/--eax, not both");
        }
        if (hasEdx != hasEax) {
            return failUsage(out, kCmdName, subcmd,
                             "Both --edx and --eax are required when using split 32-bit inputs");
        }
        if (hasVal) {
            std::uint64_t val64 = 0;
            if (!opts.getUInt64("--value", val64, err,
                                std::numeric_limits<std::uint64_t>::max(), true, 0u)) {
                return failUsage(out, kCmdName, subcmd, err);
            }
            edx = static_cast<std::uint32_t>((val64 >> 32u) & 0xFFFFFFFFu);
            eax = static_cast<std::uint32_t>(val64 & 0xFFFFFFFFu);
            hasWriteVal = true;
        } else if (hasEdx && hasEax) {
            std::uint64_t edx64 = 0;
            std::uint64_t eax64 = 0;
            if (!opts.getUInt64("--edx", edx64, err, 0xFFFFFFFFu, true, 0u) ||
                !opts.getUInt64("--eax", eax64, err, 0xFFFFFFFFu, true, 0u)) {
                return failUsage(out, kCmdName, subcmd, err);
            }
            edx = static_cast<std::uint32_t>(edx64);
            eax = static_cast<std::uint32_t>(eax64);
            hasWriteVal = true;
        } else if (!hasCapture) {
            return failUsage(out, kCmdName, subcmd,
                             "Missing required option: --value (or --edx and --eax)");
        }
    }

    if (hasCapture) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--reg")) edits["lineEdit"] = hexUnprefixed(reg64, 1u);
        if (hasWriteVal) {
            edits["lineEdit_2"] = hexUnprefixed(edx, 8u);
            edits["lineEdit_3"] = hexUnprefixed(eax, 8u);
        }
        return runOfflineCapture(out, subcmd, opts.getString("--capture"),
                                 "r84-s01-rw-msr", std::string(), isWrite, edits);
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string acqErr;
    const int acqRc = hw.acquire(bundle, &acqErr);
    if (acqRc != 0 || !bundle.lowLevel) {
        return failOp(out, kCmdName, subcmd, acqRc != 0 ? acqRc : -ENODEV, acqErr);
    }

    const unsigned cpu = static_cast<unsigned>(cpu64);
    const std::string regHex = hexUnprefixed(reg64, 1u);
    std::vector<unsigned> cpus(1u, cpu);
    core::R84RwMsrController ctl(*bundle.lowLevel, cpus, core::R84S01Mode::SafeHardwareWrite);

    if (!isWrite) {
        const core::R84S01Status st = ctl.startRead(regHex, 1);
        if (st.error != 0) {
            ctl.close();
            return failOp(out, kCmdName, subcmd, st.error, st.detail);
        }
        const core::R84RwMsrRefreshResult ref = ctl.refresh(1);
        ctl.close();
        if (ref.status.error != 0 || ref.readings.empty()) {
            return failOp(out, kCmdName, subcmd,
                          ref.status.error != 0 ? ref.status.error : -EIO,
                          ref.status.detail);
        }
        const core::R84RwMsrCoreReading &r = ref.readings[0];
        const std::uint64_t val64 =
            (static_cast<std::uint64_t>(r.edx) << 32u) | static_cast<std::uint64_t>(r.eax);
        const Fields data = {
            {"subcommand", quote(subcmd)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"controller", quote("rw_msr")},
            {"cpu", number(static_cast<double>(cpu))},
            {"reg", quote(r9HexString(ref.msrAddress, 4u))},
            {"value", quote(r9HexString(val64, 8u))},
            {"edx", quote(r9HexString(r.edx, 4u))},
            {"eax", quote(r9HexString(r.eax, 4u))},
            {"cores_read", number(static_cast<double>(ref.coresReadCount))},
            {"formatted_dump", quote(ref.formattedDump)}
        };
        return r9EmitEnvelope(out, kCmdName, 0, 0, std::string(), data);
    }

    const core::R84RwMsrWriteResult wr =
        ctl.write(regHex, hexUnprefixed(edx, 8u), hexUnprefixed(eax, 8u), 1);
    ctl.close();
    if (wr.status.error != 0) {
        return failOp(out, kCmdName, subcmd, wr.status.error, wr.status.detail);
    }
    const std::uint64_t written64 =
        (static_cast<std::uint64_t>(wr.edx) << 32u) | static_cast<std::uint64_t>(wr.eax);
    const Fields data = {
        {"subcommand", quote(subcmd)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"controller", quote("rw_msr")},
        {"applied", boolean(true)},
        {"cpu", number(static_cast<double>(cpu))},
        {"reg", quote(r9HexString(wr.msrAddress, 4u))},
        {"value", quote(r9HexString(written64, 8u))},
        {"edx", quote(r9HexString(wr.edx, 4u))},
        {"eax", quote(r9HexString(wr.eax, 4u))},
        {"cores_written", number(static_cast<double>(wr.coresWritten))}
    };
    return r9EmitEnvelope(out, kCmdName, 0, 0, std::string(), data);
}

// ---------------------------------------------------------------------------
// 2. io-read / io-write (R84RwIoPortController + 4B low-level bus support)
// ---------------------------------------------------------------------------
int handleIo(const std::vector<std::string> &args,
             std::ostream &out,
             const BackendFactory &factory,
             bool isWrite) {
    const std::string subcmd = isWrite ? "io-write" : "io-read";
    R9CliOptions opts;
    std::string err;

    std::vector<std::string> flags;
    flags.push_back("--json");
    if (isWrite) flags.push_back("--apply");
    else flags.push_back("--range-scan-256");

    std::vector<std::string> keys;
    keys.push_back("--port");
    keys.push_back("--width");
    keys.push_back("--capture");
    if (isWrite) keys.push_back("--value");

    if (opts.parse(args, 2u, flags, keys, err) != 0 || !checkNoPositionals(opts, err)) {
        return failUsage(out, kCmdName, subcmd, err);
    }
    if (isWrite && r9RequireApplyFlag(opts, std::string(kCmdName) + " " + subcmd, err) != 0) {
        return failUsage(out, kCmdName, subcmd, err);
    }

    const bool hasCapture = opts.hasValue("--capture");
    const bool rangeScan256 = !isWrite && opts.hasFlag("--range-scan-256");
    std::uint64_t width64 = 2u;
    if (!opts.getUInt64("--width", width64, err, 8u, false, 2u)) {
        return failUsage(out, kCmdName, subcmd, err);
    }
    if (width64 != 1u && width64 != 2u && width64 != 4u) {
        return failUsage(out, kCmdName, subcmd, "I/O port --width must be 1, 2, or 4");
    }
    const int width = static_cast<int>(width64);
    if (rangeScan256 && width == 4) {
        return failUsage(out, kCmdName, subcmd,
                         "--range-scan-256 is only supported for --width 1 or 2");
    }

    std::uint64_t port64 = 0;
    if (!opts.getUInt64("--port", port64, err, 0xFFFFu, !hasCapture, 0u)) {
        return failUsage(out, kCmdName, subcmd, err);
    }
    if (opts.hasValue("--port") || !hasCapture) {
        if (port64 + static_cast<std::uint64_t>(width) > 0x10000u) {
            return failUsage(out, kCmdName, subcmd,
                             "I/O port + width exceeds 16-bit I/O address space (0xFFFF)");
        }
        if (rangeScan256 && port64 > 0xFF00u) {
            return failUsage(out, kCmdName, subcmd,
                             "--range-scan-256 requires --port <= 0xFF00");
        }
    }

    std::uint64_t val64 = 0;
    if (isWrite) {
        if (!opts.getUInt64("--value", val64, err, maxValueForWidth(width), !hasCapture, 0u)) {
            return failUsage(out, kCmdName, subcmd, err);
        }
    }

    if (hasCapture) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--port")) edits["lineEdit"] = hexUnprefixed(port64, 1u);
        if (isWrite && opts.hasValue("--value")) {
            edits["lineEdit_2"] = hexUnprefixed(val64, static_cast<unsigned>(width * 2));
        }
        return runOfflineCapture(out, subcmd, opts.getString("--capture"),
                                 "r84-s01-rw-ioport", std::string(), isWrite, edits);
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string acqErr;
    const int acqRc = hw.acquire(bundle, &acqErr);
    if (acqRc != 0 || !bundle.lowLevel) {
        return failOp(out, kCmdName, subcmd, acqRc != 0 ? acqRc : -ENODEV, acqErr);
    }

    const std::uint16_t port = static_cast<std::uint16_t>(port64);
    if (width == 4) {
        if (!isWrite) {
            std::uint32_t raw = 0;
            const int rc = bundle.lowLevel->ioRead(port, 4, raw);
            if (rc != 0) {
                return failOp(out, kCmdName, subcmd, rc, "32-bit I/O port read failed");
            }
            const Fields data = {
                {"subcommand", quote(subcmd)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"controller", quote("rw_ioport")},
                {"port", quote(r9HexString(port, 2u))},
                {"width", number(4.0)},
                {"value", quote(r9HexString(raw, 4u))},
                {"ports_read", number(1.0)}
            };
            return r9EmitEnvelope(out, kCmdName, 0, 0, std::string(), data);
        }
        const std::uint32_t v32 = static_cast<std::uint32_t>(val64);
        const int rc = bundle.lowLevel->ioWrite(port, 4, v32);
        if (rc != 0) {
            return failOp(out, kCmdName, subcmd, rc, "32-bit I/O port write failed");
        }
        const Fields data = {
            {"subcommand", quote(subcmd)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"controller", quote("rw_ioport")},
            {"applied", boolean(true)},
            {"port", quote(r9HexString(port, 2u))},
            {"width", number(4.0)},
            {"value", quote(r9HexString(v32, 4u))}
        };
        return r9EmitEnvelope(out, kCmdName, 0, 0, std::string(), data);
    }

    core::R84RwIoPortConfig cfg;
    cfg.mode = core::R84S01Mode::SafeHardwareWrite;
    cfg.allowRangeScan256 = rangeScan256;
    const core::R84IoWidth ioWidth = (width == 1) ? core::R84IoWidth::Byte : core::R84IoWidth::Word;
    const std::string portHex = hexUnprefixed(port, 1u);
    core::R84RwIoPortController ctl(*bundle.lowLevel, cfg);

    if (!isWrite) {
        const core::R84S01Status st = ctl.startRead(portHex, ioWidth);
        if (st.error != 0) {
            ctl.close();
            return failOp(out, kCmdName, subcmd, st.error, st.detail);
        }
        const core::R84RwIoPortRefreshResult ref = ctl.refresh(ioWidth);
        ctl.close();
        if (ref.status.error != 0 || ref.values.empty()) {
            return failOp(out, kCmdName, subcmd,
                          ref.status.error != 0 ? ref.status.error : -EIO,
                          ref.status.detail);
        }
        const Fields data = {
            {"subcommand", quote(subcmd)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"controller", quote("rw_ioport")},
            {"port", quote(r9HexString(ref.basePort, 2u))},
            {"width", number(static_cast<double>(width))},
            {"value", quote(r9HexString(ref.values[0], static_cast<unsigned>(width)))},
            {"ports_read", number(static_cast<double>(ref.portsReadCount))},
            {"range_scan_256", boolean(rangeScan256)},
            {"formatted_dump", quote(ref.formattedDump)}
        };
        return r9EmitEnvelope(out, kCmdName, 0, 0, std::string(), data);
    }

    const core::R84RwIoPortWriteResult wr =
        ctl.write(portHex, hexUnprefixed(val64, static_cast<unsigned>(width * 2)), ioWidth);
    ctl.close();
    if (wr.status.error != 0) {
        return failOp(out, kCmdName, subcmd, wr.status.error, wr.status.detail);
    }
    const Fields data = {
        {"subcommand", quote(subcmd)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"controller", quote("rw_ioport")},
        {"applied", boolean(true)},
        {"port", quote(r9HexString(wr.port, 2u))},
        {"width", number(static_cast<double>(width))},
        {"value", quote(r9HexString(wr.value, static_cast<unsigned>(width)))}
    };
    return r9EmitEnvelope(out, kCmdName, 0, 0, std::string(), data);
}

// ---------------------------------------------------------------------------
// 3. pci-read / pci-write (R84RwPciController + 1B/2B low-level bus support)
// ---------------------------------------------------------------------------
int handlePci(const std::vector<std::string> &args,
              std::ostream &out,
              const BackendFactory &factory,
              bool isWrite) {
    const std::string subcmd = isWrite ? "pci-write" : "pci-read";
    R9CliOptions opts;
    std::string err;

    std::vector<std::string> flags;
    flags.push_back("--json");
    flags.push_back("--extended");
    if (isWrite) flags.push_back("--apply");

    std::vector<std::string> keys;
    keys.push_back("--bus");
    keys.push_back("--device");
    keys.push_back("--function");
    keys.push_back("--offset");
    keys.push_back("--width");
    keys.push_back("--capture");
    if (isWrite) keys.push_back("--value");

    if (opts.parse(args, 2u, flags, keys, err) != 0 || !checkNoPositionals(opts, err)) {
        return failUsage(out, kCmdName, subcmd, err);
    }
    if (isWrite && r9RequireApplyFlag(opts, std::string(kCmdName) + " " + subcmd, err) != 0) {
        return failUsage(out, kCmdName, subcmd, err);
    }

    const bool hasCapture = opts.hasValue("--capture");
    const bool extended4k = opts.hasFlag("--extended");
    const std::uint64_t maxSpace = extended4k ? 0x1000u : 0x0100u;

    std::uint64_t width64 = 4u;
    if (!opts.getUInt64("--width", width64, err, 8u, false, 4u)) {
        return failUsage(out, kCmdName, subcmd, err);
    }
    if (width64 != 1u && width64 != 2u && width64 != 4u) {
        return failUsage(out, kCmdName, subcmd, "PCI config --width must be 1, 2, or 4");
    }
    const int width = static_cast<int>(width64);

    std::uint64_t bus64 = 0, dev64 = 0, fn64 = 0, off64 = 0;
    if (!opts.getUInt64("--bus", bus64, err, 255u, !hasCapture, 0u) ||
        !opts.getUInt64("--device", dev64, err, 31u, !hasCapture, 0u) ||
        !opts.getUInt64("--function", fn64, err, 7u, !hasCapture, 0u)) {
        return failUsage(out, kCmdName, subcmd, err);
    }
    const bool offsetRequired = isWrite && !hasCapture;
    if (!opts.getUInt64("--offset", off64, err, maxSpace - 1u, offsetRequired, 0u)) {
        return failUsage(out, kCmdName, subcmd, err);
    }
    if (opts.hasValue("--offset") || !hasCapture) {
        if ((off64 % static_cast<std::uint64_t>(width)) != 0u) {
            return failUsage(out, kCmdName, subcmd,
                             "PCI --offset must be aligned to --width");
        }
        if (off64 + static_cast<std::uint64_t>(width) > maxSpace) {
            return failUsage(out, kCmdName, subcmd,
                             extended4k ? "PCIe extended offset + width exceeds 0x1000"
                                        : "Legacy PCI offset + width exceeds 0x100 (pass --extended for 4K)");
        }
    }

    std::uint64_t val64 = 0;
    if (isWrite) {
        if (!opts.getUInt64("--value", val64, err, maxValueForWidth(width), !hasCapture, 0u)) {
            return failUsage(out, kCmdName, subcmd, err);
        }
    }

    if (hasCapture) {
        std::map<std::string, std::string> edits;
        if (isWrite && opts.hasValue("--value")) {
            edits["lineEdit"] = hexUnprefixed(off64, 2u);
            edits["lineEdit_2"] = hexUnprefixed(val64, static_cast<unsigned>(width * 2));
        }
        return runOfflineCapture(out, subcmd, opts.getString("--capture"),
                                 "r84-s01-rw-pci", std::string(), isWrite, edits);
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string acqErr;
    const int acqRc = hw.acquire(bundle, &acqErr);
    if (acqRc != 0 || !bundle.lowLevel) {
        return failOp(out, kCmdName, subcmd, acqRc != 0 ? acqRc : -ENODEV, acqErr);
    }

    const unsigned bus = static_cast<unsigned>(bus64);
    const unsigned dev = static_cast<unsigned>(dev64);
    const unsigned fn = static_cast<unsigned>(fn64);
    const std::uint16_t off = static_cast<std::uint16_t>(off64);

    if (width != 4) {
        if (!isWrite) {
            std::uint32_t raw = 0;
            const int rc = bundle.lowLevel->pciRead(bus, dev, fn, off, width, raw);
            if (rc != 0) {
                return failOp(out, kCmdName, subcmd, rc, "PCI config read failed");
            }
            const std::uint32_t masked = raw & static_cast<std::uint32_t>(maxValueForWidth(width));
            const Fields data = {
                {"subcommand", quote(subcmd)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"controller", quote("rw_pci")},
                {"bus", number(static_cast<double>(bus))},
                {"device", number(static_cast<double>(dev))},
                {"function", number(static_cast<double>(fn))},
                {"offset", quote(r9HexString(off, extended4k ? 2u : 1u))},
                {"width", number(static_cast<double>(width))},
                {"value", quote(r9HexString(masked, static_cast<unsigned>(width)))},
                {"extended_4k", boolean(extended4k)}
            };
            return r9EmitEnvelope(out, kCmdName, 0, 0, std::string(), data);
        }
        const std::uint32_t v32 = static_cast<std::uint32_t>(val64);
        const int rc = bundle.lowLevel->pciWrite(bus, dev, fn, off, width, v32);
        if (rc != 0) {
            return failOp(out, kCmdName, subcmd, rc, "PCI config write failed");
        }
        const Fields data = {
            {"subcommand", quote(subcmd)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"controller", quote("rw_pci")},
            {"applied", boolean(true)},
            {"bus", number(static_cast<double>(bus))},
            {"device", number(static_cast<double>(dev))},
            {"function", number(static_cast<double>(fn))},
            {"offset", quote(r9HexString(off, extended4k ? 2u : 1u))},
            {"width", number(static_cast<double>(width))},
            {"value", quote(r9HexString(v32, static_cast<unsigned>(width)))},
            {"extended_4k", boolean(extended4k)}
        };
        return r9EmitEnvelope(out, kCmdName, 0, 0, std::string(), data);
    }

    core::R84PciDeviceEntry entry;
    entry.bus = static_cast<std::uint8_t>(bus);
    entry.device = static_cast<std::uint8_t>(dev);
    entry.function = static_cast<std::uint8_t>(fn);
    core::R84RwPciConfig cfg;
    cfg.mode = core::R84S01Mode::SafeHardwareWrite;
    cfg.allowExtendedConfig4k = extended4k;

    core::R84RwPciController ctl(*bundle.lowLevel, std::vector<core::R84PciDeviceEntry>(1u, entry), cfg);
    if (!isWrite) {
        const std::uint16_t winBase = static_cast<std::uint16_t>(off & 0xFF00u);
        const core::R84RwPciRefreshResult ref = ctl.refresh(0, winBase);
        ctl.close();
        if (ref.status.error != 0) {
            return failOp(out, kCmdName, subcmd, ref.status.error, ref.status.detail);
        }
        const std::size_t dwordIndex = static_cast<std::size_t>((off - winBase) / 4u);
        const std::uint32_t value = ref.dwords[dwordIndex];
        const Fields data = {
            {"subcommand", quote(subcmd)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"controller", quote("rw_pci")},
            {"bus", number(static_cast<double>(bus))},
            {"device", number(static_cast<double>(dev))},
            {"function", number(static_cast<double>(fn))},
            {"offset", quote(r9HexString(off, extended4k ? 2u : 1u))},
            {"window_base", quote(r9HexString(winBase, 2u))},
            {"width", number(4.0)},
            {"value", quote(r9HexString(value, 4u))},
            {"dwords_read", number(static_cast<double>(ref.dwordsRead))},
            {"extended_4k", boolean(extended4k)},
            {"formatted_dump", quote(ref.formattedDump)}
        };
        return r9EmitEnvelope(out, kCmdName, 0, 0, std::string(), data);
    }

    const core::R84RwPciWriteResult wr =
        ctl.write(0, hexUnprefixed(off, 2u), hexUnprefixed(val64, 8u));
    ctl.close();
    if (wr.status.error != 0) {
        return failOp(out, kCmdName, subcmd, wr.status.error, wr.status.detail);
    }
    const Fields data = {
        {"subcommand", quote(subcmd)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"controller", quote("rw_pci")},
        {"applied", boolean(true)},
        {"bus", number(static_cast<double>(bus))},
        {"device", number(static_cast<double>(dev))},
        {"function", number(static_cast<double>(fn))},
        {"offset", quote(r9HexString(wr.offset, extended4k ? 2u : 1u))},
        {"width", number(4.0)},
        {"value", quote(r9HexString(wr.value, 4u))},
        {"extended_4k", boolean(extended4k)}
    };
    return r9EmitEnvelope(out, kCmdName, 0, 0, std::string(), data);
}

// ---------------------------------------------------------------------------
// 4. mem-read / mem-write (R84RwMemoryController + 1/2/4/8B safe MMIO)
// ---------------------------------------------------------------------------
int handleMem(const std::vector<std::string> &args,
              std::ostream &out,
              const BackendFactory &factory,
              bool isWrite) {
    const std::string subcmd = isWrite ? "mem-write" : "mem-read";
    R9CliOptions opts;
    std::string err;

    std::vector<std::string> flags;
    flags.push_back("--json");
    flags.push_back("--allow-phys-zero");
    if (isWrite) flags.push_back("--apply");

    std::vector<std::string> keys;
    keys.push_back("--addr");
    keys.push_back("--offset");
    keys.push_back("--width");
    keys.push_back("--capture");
    if (isWrite) keys.push_back("--value");

    if (opts.parse(args, 2u, flags, keys, err) != 0 || !checkNoPositionals(opts, err)) {
        return failUsage(out, kCmdName, subcmd, err);
    }
    if (isWrite && r9RequireApplyFlag(opts, std::string(kCmdName) + " " + subcmd, err) != 0) {
        return failUsage(out, kCmdName, subcmd, err);
    }

    const bool hasCapture = opts.hasValue("--capture");
    const bool allowPhysZero = opts.hasFlag("--allow-phys-zero");
    const bool hasWidth = opts.hasValue("--width");
    std::uint64_t width64 = 4u;
    if (hasWidth) {
        if (!opts.getUInt64("--width", width64, err, 8u, true, 4u)) {
            return failUsage(out, kCmdName, subcmd, err);
        }
        if (width64 != 1u && width64 != 2u && width64 != 4u && width64 != 8u) {
            return failUsage(out, kCmdName, subcmd, "Memory --width must be 1, 2, 4, or 8");
        }
    }

    std::uint64_t addr64 = 0;
    std::uint64_t off64 = 0;
    if (!opts.getUInt64("--addr", addr64, err,
                        std::numeric_limits<std::uint64_t>::max(), !hasCapture, 0u) ||
        !opts.getUInt64("--offset", off64, err,
                        std::numeric_limits<std::uint64_t>::max(), false, 0u)) {
        return failUsage(out, kCmdName, subcmd, err);
    }

    std::uint64_t val64 = 0;
    int resolvedWidth = static_cast<int>(width64);
    if (isWrite) {
        if (!opts.getUInt64("--value", val64, err,
                            std::numeric_limits<std::uint64_t>::max(), !hasCapture, 0u)) {
            return failUsage(out, kCmdName, subcmd, err);
        }
        if (!hasWidth) {
            resolvedWidth = ((val64 >> 32u) != 0u) ? 8 : 4;
        }
        if (opts.hasValue("--value") && val64 > maxValueForWidth(resolvedWidth)) {
            return failUsage(out, kCmdName, subcmd,
                             "Memory --value exceeds selected --width");
        }
    } else if (!hasWidth) {
        resolvedWidth = 4;
    }

    std::uint64_t targetPhys = 0;
    if (opts.hasValue("--addr") || !hasCapture) {
        if (addr64 > std::numeric_limits<std::uint64_t>::max() - off64) {
            return failUsage(out, kCmdName, subcmd, "Physical --addr + --offset overflows 64 bits");
        }
        targetPhys = addr64 + off64;
        if ((targetPhys % static_cast<std::uint64_t>(resolvedWidth)) != 0u) {
            return failUsage(out, kCmdName, subcmd,
                             "Physical address must be aligned to --width");
        }
        if (targetPhys > std::numeric_limits<std::uint64_t>::max() -
                             static_cast<std::uint64_t>(resolvedWidth - 1)) {
            return failUsage(out, kCmdName, subcmd,
                             "Physical address + width overflows 64-bit address space");
        }
    }

    if (hasCapture) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--addr")) edits["lineEdit"] = hexUnprefixed(addr64, 1u);
        if (opts.hasValue("--offset")) edits["offset"] = hexUnprefixed(off64, 1u);
        if (isWrite && opts.hasValue("--value")) {
            edits["lineEdit_2"] = hexUnprefixed(val64, static_cast<unsigned>(resolvedWidth * 2));
        }
        return runOfflineCapture(out, subcmd, opts.getString("--capture"),
                                 "r84-s01-rw-memory", std::string(), isWrite, edits);
    }

    if (targetPhys == 0u && !allowPhysZero) {
        return failOp(out, kCmdName, subcmd, -EACCES,
                      "Access to physical address 0x0 is blocked by default (pass --allow-phys-zero to override)");
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string acqErr;
    const int acqRc = hw.acquire(bundle, &acqErr);
    if (acqRc != 0 || !bundle.lowLevel) {
        return failOp(out, kCmdName, subcmd, acqRc != 0 ? acqRc : -ENODEV, acqErr);
    }

    core::R84RwMemoryConfig cfg;
    cfg.mode = core::R84S01Mode::SafeHardwareWrite;
    cfg.allowPhysicalZero = allowPhysZero;

    if (!isWrite) {
        if (resolvedWidth == 4 && targetPhys <= std::numeric_limits<std::uint64_t>::max() - 0xFFu) {
            core::R84RwMemoryController ctl(*bundle.lowLevel, cfg);
            const core::R84S01Status st = ctl.startRead(hexUnprefixed(targetPhys, 1u));
            if (st.error != 0) {
                ctl.close();
                return failOp(out, kCmdName, subcmd, st.error, st.detail);
            }
            const core::R84RwMemoryRefreshResult ref = ctl.refresh();
            ctl.close();
            if (ref.status.error != 0) {
                return failOp(out, kCmdName, subcmd, ref.status.error, ref.status.detail);
            }
            const Fields data = {
                {"subcommand", quote(subcmd)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"controller", quote("rw_memory")},
                {"addr", quote(r9HexString(addr64, 8u))},
                {"offset", quote(r9HexString(off64, 1u))},
                {"phys_addr", quote(r9HexString(targetPhys, 8u))},
                {"width", number(4.0)},
                {"value", quote(r9HexString(ref.dwords[0], 4u))},
                {"dwords_read", number(static_cast<double>(ref.dwordsRead))},
                {"formatted_dump", quote(ref.formattedDump)}
            };
            return r9EmitEnvelope(out, kCmdName, 0, 0, std::string(), data);
        }

        std::uint64_t readVal = 0;
        const int rc = core::r8MmioRead(*bundle.lowLevel, addr64, off64, resolvedWidth, readVal);
        if (rc != 0) {
            return failOp(out, kCmdName, subcmd, rc, "MMIO read failed");
        }
        const std::uint64_t masked = readVal & maxValueForWidth(resolvedWidth);
        const Fields data = {
            {"subcommand", quote(subcmd)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"controller", quote("rw_memory")},
            {"addr", quote(r9HexString(addr64, 8u))},
            {"offset", quote(r9HexString(off64, 1u))},
            {"phys_addr", quote(r9HexString(targetPhys, 8u))},
            {"width", number(static_cast<double>(resolvedWidth))},
            {"value", quote(r9HexString(masked, static_cast<unsigned>(resolvedWidth)))}
        };
        return r9EmitEnvelope(out, kCmdName, 0, 0, std::string(), data);
    }

    if (resolvedWidth == 4 || resolvedWidth == 8) {
        core::R84RwMemoryController ctl(*bundle.lowLevel, cfg);
        const core::R84RwMemoryWriteResult wr = ctl.write(
            hexUnprefixed(addr64, 1u),
            hexUnprefixed(val64, static_cast<unsigned>(resolvedWidth * 2)),
            hexUnprefixed(off64, 1u),
            hasWidth ? resolvedWidth : 0);
        ctl.close();
        if (wr.status.error != 0) {
            return failOp(out, kCmdName, subcmd, wr.status.error, wr.status.detail);
        }
        const Fields data = {
            {"subcommand", quote(subcmd)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"controller", quote("rw_memory")},
            {"applied", boolean(true)},
            {"addr", quote(r9HexString(wr.baseAddress, 8u))},
            {"offset", quote(r9HexString(wr.offset, 1u))},
            {"phys_addr", quote(r9HexString(wr.writtenPhysAddress, 8u))},
            {"width", number(static_cast<double>(wr.writtenWidth))},
            {"value", quote(r9HexString(wr.writtenValue, static_cast<unsigned>(wr.writtenWidth)))}
        };
        return r9EmitEnvelope(out, kCmdName, 0, 0, std::string(), data);
    }

    const int wrc = core::r8MmioWrite(*bundle.lowLevel, addr64, off64, resolvedWidth, val64);
    if (wrc != 0) {
        return failOp(out, kCmdName, subcmd, wrc, "MMIO write failed");
    }
    const Fields data = {
        {"subcommand", quote(subcmd)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"controller", quote("rw_memory")},
        {"applied", boolean(true)},
        {"addr", quote(r9HexString(addr64, 8u))},
        {"offset", quote(r9HexString(off64, 1u))},
        {"phys_addr", quote(r9HexString(targetPhys, 8u))},
        {"width", number(static_cast<double>(resolvedWidth))},
        {"value", quote(r9HexString(val64, static_cast<unsigned>(resolvedWidth)))}
    };
    return r9EmitEnvelope(out, kCmdName, 0, 0, std::string(), data);
}

// ---------------------------------------------------------------------------
// 5. ecram-read / ecram-write (R84RwEcRamController over bundle.ec)
// ---------------------------------------------------------------------------
int handleEcRam(const std::vector<std::string> &args,
                std::ostream &out,
                const BackendFactory &factory,
                bool isWrite) {
    const std::string subcmd = isWrite ? "ecram-write" : "ecram-read";
    R9CliOptions opts;
    std::string err;

    std::vector<std::string> flags;
    flags.push_back("--json");
    if (isWrite) flags.push_back("--apply");

    std::vector<std::string> keys;
    keys.push_back("--bank");
    keys.push_back("--offset");
    keys.push_back("--capture");
    if (isWrite) keys.push_back("--value");

    if (opts.parse(args, 2u, flags, keys, err) != 0 || !checkNoPositionals(opts, err)) {
        return failUsage(out, kCmdName, subcmd, err);
    }
    if (isWrite && r9RequireApplyFlag(opts, std::string(kCmdName) + " " + subcmd, err) != 0) {
        return failUsage(out, kCmdName, subcmd, err);
    }

    const bool hasCapture = opts.hasValue("--capture");
    std::uint64_t bank64 = 0;
    std::uint64_t off64 = 0;
    std::uint64_t val64 = 0;
    if (!opts.getUInt64("--bank", bank64, err, 0xFFu, false, 0u) ||
        !opts.getUInt64("--offset", off64, err, 0xFFu, isWrite && !hasCapture, 0u)) {
        return failUsage(out, kCmdName, subcmd, err);
    }
    if (isWrite && !opts.getUInt64("--value", val64, err, 0xFFu, !hasCapture, 0u)) {
        return failUsage(out, kCmdName, subcmd, err);
    }

    if (hasCapture) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--bank")) edits["lineEdit_3"] = hexUnprefixed(bank64, 1u);
        if (isWrite && opts.hasValue("--value")) {
            edits["lineEdit"] = hexUnprefixed(off64, 2u);
            edits["lineEdit_2"] = hexUnprefixed(val64, 2u);
        }
        return runOfflineCapture(out, subcmd, opts.getString("--capture"),
                                 "r84-s01-rw-ecram", std::string(), isWrite, edits);
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string acqErr;
    const int acqRc = hw.acquire(bundle, &acqErr);
    if (acqRc != 0 || !bundle.ec) {
        return failOp(out, kCmdName, subcmd, acqRc != 0 ? acqRc : -ENODEV, acqErr);
    }

    core::R84RwEcRamController ctl(*bundle.ec, core::R84S01Mode::SafeHardwareWrite);
    const std::string bankHex = hexUnprefixed(bank64, 1u);
    const std::string offHex = hexUnprefixed(off64, 2u);

    if (!isWrite) {
        const core::R84RwEcRamRefreshResult ref = ctl.refresh(bankHex, offHex);
        ctl.close();
        if (ref.status.error != 0) {
            return failOp(out, kCmdName, subcmd, ref.status.error, ref.status.detail, {
                {"arbitrated", boolean(ref.arbitrated)},
                {"resume_error", number(static_cast<double>(ref.status.resumeError))}
            });
        }
        const std::uint8_t byteVal = ref.bytes[static_cast<std::size_t>(off64)];
        const Fields data = {
            {"subcommand", quote(subcmd)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"controller", quote("rw_ecram")},
            {"bank", number(static_cast<double>(ref.bank))},
            {"bank_hex", quote(r9HexString(ref.bank, 1u))},
            {"offset", quote(r9HexString(off64, 1u))},
            {"value", quote(r9HexString(byteVal, 1u))},
            {"bytes_read", number(static_cast<double>(ref.bytesRead))},
            {"arbitrated", boolean(ref.arbitrated)},
            {"formatted_dump", quote(ref.formattedDump)}
        };
        return r9EmitEnvelope(out, kCmdName, 0, 0, std::string(), data);
    }

    const core::R84RwEcRamWriteResult wr =
        ctl.write(bankHex, offHex, hexUnprefixed(val64, 2u));
    ctl.close();
    if (wr.status.error != 0) {
        return failOp(out, kCmdName, subcmd, wr.status.error, wr.status.detail, {
            {"arbitrated", boolean(wr.arbitrated)},
            {"resume_error", number(static_cast<double>(wr.status.resumeError))}
        });
    }
    const Fields data = {
        {"subcommand", quote(subcmd)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"controller", quote("rw_ecram")},
        {"applied", boolean(true)},
        {"bank", number(static_cast<double>(wr.bank))},
        {"bank_hex", quote(r9HexString(wr.bank, 1u))},
        {"offset", quote(r9HexString(wr.offset, 1u))},
        {"value", quote(r9HexString(wr.value, 1u))},
        {"arbitrated", boolean(wr.arbitrated)}
    };
    return r9EmitEnvelope(out, kCmdName, 0, 0, std::string(), data);
}

// ---------------------------------------------------------------------------
// 6. ocmb-read / ocmb-write (R84RwOcmbController: Client/SPR/GNR/NVL)
// ---------------------------------------------------------------------------
const char *ocmbVariantName(core::R84OcmbVariant v) {
    switch (v) {
    case core::R84OcmbVariant::Client: return "client";
    case core::R84OcmbVariant::Spr:    return "spr";
    case core::R84OcmbVariant::GnrSp:  return "gnr_sp";
    case core::R84OcmbVariant::Nvl:    return "nvl";
    }
    return "client";
}

int handleOcmb(const std::vector<std::string> &args,
               std::ostream &out,
               const BackendFactory &factory,
               bool isWrite) {
    const std::string subcmd = isWrite ? "ocmb-write" : "ocmb-read";
    R9CliOptions opts;
    std::string err;

    std::vector<std::string> flags;
    flags.push_back("--json");
    flags.push_back("--gnr");
    flags.push_back("--spr");
    flags.push_back("--nvl");
    if (isWrite) flags.push_back("--apply");

    std::vector<std::string> keys;
    keys.push_back("--cpu");
    keys.push_back("--cmd");
    keys.push_back("--param");
    keys.push_back("--param1");
    keys.push_back("--param2");
    keys.push_back("--capture");
    if (isWrite) {
        keys.push_back("--data");
        keys.push_back("--value");
    }

    if (opts.parse(args, 2u, flags, keys, err) != 0 || !checkNoPositionals(opts, err)) {
        return failUsage(out, kCmdName, subcmd, err);
    }
    if (isWrite && r9RequireApplyFlag(opts, std::string(kCmdName) + " " + subcmd, err) != 0) {
        return failUsage(out, kCmdName, subcmd, err);
    }

    const bool isGnr = opts.hasFlag("--gnr");
    const bool isSpr = opts.hasFlag("--spr");
    const bool isNvl = opts.hasFlag("--nvl");
    const int variantFlags = (isGnr ? 1 : 0) + (isSpr ? 1 : 0) + (isNvl ? 1 : 0);
    if (variantFlags > 1) {
        return failUsage(out, kCmdName, subcmd,
                         "Conflicting OCMB variant flags: specify at most one of --gnr, --spr, --nvl");
    }
    const core::R84OcmbVariant variant = core::r84SelectOcmbVariant(isGnr, isNvl, isSpr);
    const bool gnrLayout = core::r84IsGnrOrNvlOcmb(variant);

    if (opts.hasValue("--param") && opts.hasValue("--param1")) {
        return failUsage(out, kCmdName, subcmd, "Specify either --param or --param1, not both");
    }

    const bool hasCapture = opts.hasValue("--capture");
    std::uint64_t cpu64 = 0;
    std::uint64_t cmd64 = 0;
    std::uint64_t p1_64 = 0;
    std::uint64_t p2_64 = 0;
    if (!opts.getUInt64("--cpu", cpu64, err, 0xFFFFFu, false, 0u) ||
        !opts.getUInt64("--cmd", cmd64, err, 0xFFu, !hasCapture, 0u)) {
        return failUsage(out, kCmdName, subcmd, err);
    }
    const std::string p1Key = opts.hasValue("--param") ? "--param" : "--param1";
    const std::uint64_t p1Max = gnrLayout ? 0x1Fu : 0xFFu;
    const std::uint64_t p2Max = gnrLayout ? 0x1FFFu : 0xFFu;
    if (!opts.getUInt64(p1Key, p1_64, err, p1Max, false, 0u) ||
        !opts.getUInt64("--param2", p2_64, err, p2Max, false, 0u)) {
        return failUsage(out, kCmdName, subcmd, err);
    }

    std::uint64_t data64 = 0;
    bool hasData = false;
    if (isWrite) {
        if (opts.hasValue("--data") && opts.hasValue("--value")) {
            return failUsage(out, kCmdName, subcmd, "Specify either --data or --value, not both");
        }
        const std::string dataKey = opts.hasValue("--value") ? "--value" : "--data";
        hasData = opts.hasValue("--data") || opts.hasValue("--value");
        if (!opts.getUInt64(dataKey, data64, err, 0xFFFFFFFFu, !hasCapture, 0u)) {
            return failUsage(out, kCmdName, subcmd, err);
        }
    }

    if (hasCapture) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--cmd")) edits["lineEdit"] = hexUnprefixed(cmd64, 1u);
        if (opts.hasValue("--param") || opts.hasValue("--param1")) {
            edits["lineEdit_2"] = hexUnprefixed(p1_64, 1u);
        }
        if (opts.hasValue("--param2")) edits["lineEdit_3"] = hexUnprefixed(p2_64, 1u);
        if (hasData) edits["lineEdit_5"] = hexUnprefixed(data64, 8u);
        const std::string primaryAct = gnrLayout ? "r84-s01-rw-ocmb-gnr" : "r84-s01-rw-ocmb";
        const std::string altAct = gnrLayout ? std::string() : std::string("r84-s01-rw-ocmb-gnr");
        return runOfflineCapture(out, subcmd, opts.getString("--capture"),
                                 primaryAct, altAct, isWrite, edits);
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string acqErr;
    const int acqRc = hw.acquire(bundle, &acqErr);
    if (acqRc != 0 || !bundle.lowLevel) {
        return failOp(out, kCmdName, subcmd, acqRc != 0 ? acqRc : -ENODEV, acqErr);
    }

    std::string cpuVendor;
    if (core::r9RequireIntelLiveHost(bundle, &cpuVendor) != 0) {
        return failOp(out, kCmdName, subcmd, -ENODEV,
                      "Intel-only command refused on non-Intel host (" + cpuVendor + ")", {
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)},
            {"controller", quote(gnrLayout ? "rw_ocmb_gnr" : "rw_ocmb")},
            {"variant", quote(ocmbVariantName(variant))}
        });
    }

    core::R84RwOcmbConfig cfg;
    cfg.variant = variant;
    cfg.mode = core::R84S01Mode::SafeHardwareWrite;

    const unsigned cpu = static_cast<unsigned>(cpu64);
    std::vector<unsigned> cpus(1u, cpu);
    core::R84RwOcmbController ctl(*bundle.lowLevel, cpus, cfg);

    const std::string cmdHex = hexUnprefixed(cmd64, 1u);
    const std::string p1Hex = hexUnprefixed(p1_64, 1u);
    const std::string p2Hex = hexUnprefixed(p2_64, 1u);

    const core::R84RwOcmbResult res = isWrite
        ? ctl.write(cmdHex, p1Hex, p2Hex, hexUnprefixed(data64, 8u), 1)
        : ctl.read(cmdHex, p1Hex, p2Hex, 1);

    if (res.status.error != 0) {
        return failOp(out, kCmdName, subcmd, res.status.error, res.status.detail, {
            {"controller", quote(ctl.className())},
            {"variant", quote(ocmbVariantName(res.variant))},
            {"encoded_edx", quote(r9HexString(res.encodedEdx, 4u))},
            {"busy_polls", number(static_cast<double>(res.busyPolls))}
        });
    }

    Fields data = {
        {"subcommand", quote(subcmd)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"controller", quote(ctl.className())},
        {"variant", quote(ocmbVariantName(res.variant))},
        {"gnr", boolean(gnrLayout)},
        {"cpu", number(static_cast<double>(cpu))},
        {"cmd", quote(r9HexString(cmd64, 1u))},
        {"param1", quote(r9HexString(p1_64, 1u))},
        {"param2", quote(r9HexString(p2_64, gnrLayout ? 2u : 1u))},
        {"encoded_edx", quote(r9HexString(res.encodedEdx, 4u))},
        {"request_eax", quote(r9HexString(res.requestEax, 4u))},
        {"response_eax", quote(r9HexString(res.responseEax, 4u))},
        {"response_edx", quote(r9HexString(res.responseEdx, 4u))},
        {"data", quote(r9HexString(res.responseEax, 4u))},
        {"data_hex", quote(res.dataHex)},
        {"completion_code", number(static_cast<double>(res.completionCode))},
        {"completion_code_hex", quote(r9HexString(res.completionCode, 1u))},
        {"completion_name", quote(res.completionName)},
        {"completion_label", quote(res.completionLabel)},
        {"busy_polls", number(static_cast<double>(res.busyPolls))},
        {"cores_transacted", number(static_cast<double>(res.coresTransacted))}
    };
    if (isWrite) {
        data.push_back(std::make_pair(std::string("applied"), boolean(true)));
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, std::string(), data);
}

// ---------------------------------------------------------------------------
// 7. biosmb-read / biosmb-write (R84RwBiosMbController: MSR 0x607/608, GNR & SPR)
// ---------------------------------------------------------------------------
int handleBiosMb(const std::vector<std::string> &args,
                 std::ostream &out,
                 const BackendFactory &factory,
                 bool isWrite) {
    const std::string subcmd = isWrite ? "biosmb-write" : "biosmb-read";
    R9CliOptions opts;
    std::string err;

    std::vector<std::string> flags;
    flags.push_back("--json");
    flags.push_back("--gnr");
    flags.push_back("--spr");
    flags.push_back("--nvl");
    if (isWrite) flags.push_back("--apply");

    std::vector<std::string> keys;
    keys.push_back("--cpu");
    keys.push_back("--bus");
    keys.push_back("--device");
    keys.push_back("--function");
    keys.push_back("--cmd");
    keys.push_back("--param");
    keys.push_back("--param1");
    keys.push_back("--param2");
    keys.push_back("--capture");
    if (isWrite) {
        keys.push_back("--data");
        keys.push_back("--value");
    }

    if (opts.parse(args, 2u, flags, keys, err) != 0 || !checkNoPositionals(opts, err)) {
        return failUsage(out, kCmdName, subcmd, err);
    }
    if (isWrite && r9RequireApplyFlag(opts, std::string(kCmdName) + " " + subcmd, err) != 0) {
        return failUsage(out, kCmdName, subcmd, err);
    }

    if (opts.hasValue("--param") && opts.hasValue("--param1")) {
        return failUsage(out, kCmdName, subcmd, "Specify either --param or --param1, not both");
    }

    const bool hasCapture = opts.hasValue("--capture");
    const bool isGnr = opts.hasFlag("--gnr");
    const bool isSpr = opts.hasFlag("--spr");
    const bool isNvl = opts.hasFlag("--nvl");
    if (isGnr && isSpr) {
        return failUsage(out, kCmdName, subcmd, "Specify either --gnr or --spr, not both");
    }

    const bool hasExplicitBdf =
        opts.hasValue("--bus") || opts.hasValue("--device") || opts.hasValue("--function");

    std::uint64_t cpu64 = 0;
    std::uint64_t bus64 = 0, dev64 = 30u, fn64 = 1u;
    std::uint64_t cmd64 = 0, p1_64 = 0, p2_64 = 0;
    if (!opts.getUInt64("--cpu", cpu64, err, 0xFFFFFu, false, 0u) ||
        !opts.getUInt64("--bus", bus64, err, 255u, false, 0u) ||
        !opts.getUInt64("--device", dev64, err, 31u, false, 30u) ||
        !opts.getUInt64("--function", fn64, err, 7u, false, 1u) ||
        !opts.getUInt64("--cmd", cmd64, err, 0xFFu, !hasCapture, 0u)) {
        return failUsage(out, kCmdName, subcmd, err);
    }
    const std::string p1Key = opts.hasValue("--param") ? "--param" : "--param1";
    if (!opts.getUInt64(p1Key, p1_64, err, 0xFFu, false, 0u) ||
        !opts.getUInt64("--param2", p2_64, err, 0xFFu, false, 0u)) {
        return failUsage(out, kCmdName, subcmd, err);
    }

    std::uint64_t data64 = 0;
    bool hasData = false;
    if (isWrite) {
        if (opts.hasValue("--data") && opts.hasValue("--value")) {
            return failUsage(out, kCmdName, subcmd, "Specify either --data or --value, not both");
        }
        const std::string dataKey = opts.hasValue("--value") ? "--value" : "--data";
        hasData = opts.hasValue("--data") || opts.hasValue("--value");
        if (!opts.getUInt64(dataKey, data64, err, 0xFFFFFFFFu, !hasCapture, 0u)) {
            return failUsage(out, kCmdName, subcmd, err);
        }
    }

    if (hasCapture) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--cmd")) edits["lineEdit"] = hexUnprefixed(cmd64, 1u);
        if (opts.hasValue("--param") || opts.hasValue("--param1")) {
            edits["lineEdit_2"] = hexUnprefixed(p1_64, 1u);
        }
        if (opts.hasValue("--param2")) edits["lineEdit_3"] = hexUnprefixed(p2_64, 1u);
        if (hasData) edits["lineEdit_5"] = hexUnprefixed(data64, 8u);
        return runOfflineCapture(out, subcmd, opts.getString("--capture"),
                                 "r84-s01-rw-biosmb", std::string(), isWrite, edits);
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string acqErr;
    const int acqRc = hw.acquire(bundle, &acqErr);
    if (acqRc != 0 || !bundle.lowLevel) {
        return failOp(out, kCmdName, subcmd, acqRc != 0 ? acqRc : -ENODEV, acqErr);
    }

    const char *reqTransportName = isGnr ? "gnr_sp_punit_pcie"
                                 : (isSpr ? "spr_pcu_cr1_pci" : "msr_607_608");
    std::string cpuVendor;
    if (core::r9RequireIntelLiveHost(bundle, &cpuVendor) != 0) {
        return failOp(out, kCmdName, subcmd, -ENODEV,
                      "Intel-only command refused on non-Intel host (" + cpuVendor + ")", {
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)},
            {"controller", quote("rw_biosmb")},
            {"transport", quote(reqTransportName)}
        });
    }

    bool autoDiscovered = false;
    if (isSpr && !hasExplicitBdf) {
        unsigned discBus = 0u, discDev = 0u, discFn = 0u;
        const int discRc = core::R84RwBiosMbController::discoverSprPcuCr1(
            *bundle.lowLevel, bundle.pciSysfs.get(), discBus, discDev, discFn);
        if (discRc != 0) {
            return failOp(out, kCmdName, subcmd, -ENODEV,
                          "No SPR PCU CR1 (8086:3259) PCI device found", {
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"controller", quote("rw_biosmb")},
                {"transport", quote("spr_pcu_cr1_pci")},
                {"spr", boolean(true)},
                {"auto_discovered", boolean(false)}
            });
        }
        bus64 = discBus;
        dev64 = discDev;
        fn64 = discFn;
        autoDiscovered = true;
    }

    core::R84RwBiosMbConfig cfg;
    cfg.transport = isGnr ? core::R84BiosMbTransport::GnrSpPunitPcie
                  : (isSpr ? core::R84BiosMbTransport::SprPcuCr1Pci
                           : core::R84BiosMbTransport::Msr607_608);
    cfg.mode = core::R84S01Mode::SafeHardwareWrite;
    cfg.isNvl = isNvl;
    cfg.msrCpu = static_cast<unsigned>(cpu64);
    cfg.punitBus = static_cast<unsigned>(bus64);
    cfg.punitDevice = static_cast<unsigned>(dev64);
    cfg.punitFunction = static_cast<unsigned>(fn64);

    core::R84RwBiosMbController ctl(*bundle.lowLevel, cfg);
    const std::string cmdHex = hexUnprefixed(cmd64, 1u);
    const std::string p1Hex = hexUnprefixed(p1_64, 1u);
    const std::string p2Hex = hexUnprefixed(p2_64, 1u);

    const core::R84RwBiosMbResult res = isWrite
        ? ctl.write(cmdHex, p1Hex, p2Hex, hexUnprefixed(data64, 8u))
        : ctl.read(cmdHex, p1Hex, p2Hex);

    const char *transportName =
        (res.transport == core::R84BiosMbTransport::GnrSpPunitPcie) ? "gnr_sp_punit_pcie"
        : (res.transport == core::R84BiosMbTransport::SprPcuCr1Pci) ? "spr_pcu_cr1_pci"
                                                                    : "msr_607_608";

    if (res.status.error != 0) {
        return failOp(out, kCmdName, subcmd, res.status.error, res.status.detail, {
            {"controller", quote("rw_biosmb")},
            {"transport", quote(transportName)},
            {"spr", boolean(isSpr)},
            {"auto_discovered", boolean(autoDiscovered)},
            {"bus", number(static_cast<double>(cfg.punitBus))},
            {"device", number(static_cast<double>(cfg.punitDevice))},
            {"function", number(static_cast<double>(cfg.punitFunction))},
            {"encoded_interface", quote(r9HexString(res.encodedInterface, 4u))},
            {"busy_polls", number(static_cast<double>(res.busyPolls))},
            {"completion_code", number(static_cast<double>(res.displayedCompletionCode))},
            {"completion_label", quote(res.completionLabel)}
        });
    }

    Fields data = {
        {"subcommand", quote(subcmd)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"controller", quote("rw_biosmb")},
        {"transport", quote(transportName)},
        {"gnr", boolean(isGnr)},
        {"spr", boolean(isSpr)},
        {"nvl", boolean(isNvl)},
        {"auto_discovered", boolean(autoDiscovered)},
        {"cpu", number(static_cast<double>(cfg.msrCpu))},
        {"bus", number(static_cast<double>(cfg.punitBus))},
        {"device", number(static_cast<double>(cfg.punitDevice))},
        {"function", number(static_cast<double>(cfg.punitFunction))},
        {"cmd", quote(r9HexString(cmd64, 1u))},
        {"param1", quote(r9HexString(p1_64, 1u))},
        {"param2", quote(r9HexString(p2_64, 1u))},
        {"encoded_interface", quote(r9HexString(res.encodedInterface, 4u))},
        {"request_data", quote(r9HexString(res.requestData, 4u))},
        {"response_data", quote(r9HexString(res.responseData, 4u))},
        {"data_hex", quote(res.dataHex)},
        {"raw_status_word", quote(r9HexString(res.rawStatusWord, 4u))},
        {"completion_code", number(static_cast<double>(res.displayedCompletionCode))},
        {"completion_code_hex", quote(r9HexString(res.displayedCompletionCode, 1u))},
        {"completion_name", quote(res.completionName)},
        {"completion_label", quote(res.completionLabel)},
        {"busy_polls", number(static_cast<double>(res.busyPolls))}
    };
    if (isWrite) {
        data.push_back(std::make_pair(std::string("applied"), boolean(true)));
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, std::string(), data);
}

} // namespace

bool isR9D03Command(const std::string &name) {
    return name == kCmdName;
}

int runR9D03Command(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory) {
    if (args.empty() || args[0] != kCmdName) {
        return failUsage(out, args.empty() ? std::string() : args[0],
                         std::string(), "Unknown D03 command");
    }
    if (args.size() < 2u || args[1].empty() || args[1][0] == '-') {
        return failUsage(out, kCmdName, std::string(),
                         "Missing r9-rw-debug subcommand (expected msr-read|msr-write|io-read|io-write|pci-read|pci-write|mem-read|mem-write|ecram-read|ecram-write|ocmb-read|ocmb-write|biosmb-read|biosmb-write)");
    }

    const std::string &sub = args[1];
    if (sub == "msr-read")     return handleMsr(args, out, factory, false);
    if (sub == "msr-write")    return handleMsr(args, out, factory, true);
    if (sub == "io-read")      return handleIo(args, out, factory, false);
    if (sub == "io-write")     return handleIo(args, out, factory, true);
    if (sub == "pci-read")     return handlePci(args, out, factory, false);
    if (sub == "pci-write")    return handlePci(args, out, factory, true);
    if (sub == "mem-read")     return handleMem(args, out, factory, false);
    if (sub == "mem-write")    return handleMem(args, out, factory, true);
    if (sub == "ecram-read")   return handleEcRam(args, out, factory, false);
    if (sub == "ecram-write")  return handleEcRam(args, out, factory, true);
    if (sub == "ocmb-read")    return handleOcmb(args, out, factory, false);
    if (sub == "ocmb-write")   return handleOcmb(args, out, factory, true);
    if (sub == "biosmb-read")  return handleBiosMb(args, out, factory, false);
    if (sub == "biosmb-write") return handleBiosMb(args, out, factory, true);

    return failUsage(out, kCmdName, sub, "Unknown r9-rw-debug subcommand: " + sub);
}

const char *r9D03HelpAppendix() {
    return "\nR9 Domain D03 (Low-Level RW Debug Suite):\n"
           "  r9-rw-debug msr-read   [--cpu N] --reg HEX [--capture FILE] [--json]\n"
           "  r9-rw-debug msr-write  [--cpu N] --reg HEX (--value HEX | --edx HEX --eax HEX) --apply [--capture FILE]\n"
           "  r9-rw-debug io-read    --port HEX [--width 1|2|4] [--range-scan-256] [--capture FILE]\n"
           "  r9-rw-debug io-write   --port HEX [--width 1|2|4] --value HEX --apply [--capture FILE]\n"
           "  r9-rw-debug pci-read   --bus N --device N --function N [--offset HEX] [--width 1|2|4] [--extended] [--capture FILE]\n"
           "  r9-rw-debug pci-write  --bus N --device N --function N --offset HEX [--width 1|2|4] --value HEX --apply [--extended] [--capture FILE]\n"
           "  r9-rw-debug mem-read   --addr HEX [--offset HEX] [--width 1|2|4|8] [--allow-phys-zero] [--capture FILE]\n"
           "  r9-rw-debug mem-write  --addr HEX [--offset HEX] [--width 1|2|4|8] --value HEX --apply [--allow-phys-zero] [--capture FILE]\n"
           "  r9-rw-debug ecram-read  [--bank N] [--offset HEX] [--capture FILE]\n"
           "  r9-rw-debug ecram-write [--bank N] --offset HEX --value HEX --apply [--capture FILE]\n"
           "  r9-rw-debug ocmb-read   [--cpu N] --cmd HEX [--param|--param1 HEX] [--param2 HEX] [--gnr|--spr|--nvl] [--capture FILE]\n"
           "  r9-rw-debug ocmb-write  [--cpu N] --cmd HEX [--param|--param1 HEX] [--param2 HEX] (--data|--value HEX) --apply [--gnr|--spr|--nvl] [--capture FILE]\n"
           "  r9-rw-debug biosmb-read [--cpu N] [--gnr|--spr] [--bus N --device N --function N] [--nvl] --cmd HEX [--param|--param1 HEX] [--param2 HEX] [--capture FILE]\n"
           "  r9-rw-debug biosmb-write [--cpu N] [--gnr|--spr] [--bus N --device N --function N] [--nvl] --cmd HEX [--param|--param1 HEX] [--param2 HEX] (--data|--value HEX) --apply [--capture FILE]\n";
}

} } // namespace octool::cli
