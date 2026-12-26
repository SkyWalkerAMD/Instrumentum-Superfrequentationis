// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d13_cmd.h"

#include "json.h"
#include "r9_cli_common.h"
#include "core/board_panel.h"
#include "core/bounded_json.h"
#include "core/r84_s10_i3c.h"
#include "core/r9_live_transport.h"
#include "core/r9_parity_catalog.h"

#ifdef __linux__
#include "platform/linux_r9_devices.h"
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <ostream>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace octool { namespace cli {

namespace {

using core::BoardPanelResult;
using core::R84S10Mode;
using core::R8I3cBusInitResult;
using core::R8I3cCccDescriptor;
using core::R8I3cDecodedRxFrame;
using core::R8I3cDefiningByteDescriptor;
using core::R8I3cEntdaaDescriptor;
using core::R8I3cErrorDecodeResult;
using core::R8I3cErrorEntry;
using core::R8I3cFrame64;
using core::R8I3cGridViewMode;
using core::R8I3cLaunchTarget;
using core::R8I3cMasterBusCharacteristics;
using core::R8I3cMasterController;
using core::R8I3cMasterEventSummary;
using core::R8I3cMasterStatus;
using core::R8I3cRegisterGrid;
using core::R8I3cRxFrameKind;
using core::R8I3cSelectionKit;
using core::R8I3cSlaveController;
using core::R8I3cSlaveEventSummary;
using core::R8I3cSlaveStatus;
using core::R8I3cSlaveTxResult;
using core::R8I3cSpreadSheetItemData;
using core::R8I3cTransactionRequest;
using core::R8I3cTransactionResult;
using core::R8I3cUartOpenResult;
using core::R8I3cUartSession;
using core::R8I3cUartTransport;
using core::R8I3cWizardKind;
using core::R8I3cWizardPageId;
using core::R8I3cWizardSession;
using core::R8SmbusI2cTransport;
using core::R8UsbSerialDevice;
using core::R9LiveTransportBundle;

const char *const kFeatureId = "r9.d13.i3c_suite";
const char *const kDomain = "D13";
const char *const kCliCommand = "r9-i3c";

std::string trimAscii(const std::string &s) {
    const std::size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string();
    const std::size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1u);
}

std::string toUpperAscii(const std::string &s) {
    std::string out = s;
    for (std::size_t i = 0u; i < out.size(); ++i) {
        out[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[i])));
    }
    return out;
}

std::string toLowerAscii(const std::string &s) {
    std::string out = s;
    for (std::size_t i = 0u; i < out.size(); ++i) {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(out[i])));
    }
    return out;
}

bool isSafePortPath(const std::string &path) {
    if (path.empty()) return false;
    if (path.find('\0') != std::string::npos) return false;
    if (path.find("..") != std::string::npos) return false;
    return true;
}

std::string formatHexBytesLower(const std::uint8_t *data, std::size_t len) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2u);
    for (std::size_t i = 0u; i < len; ++i) {
        out.push_back(kHex[(data[i] >> 4u) & 0x0Fu]);
        out.push_back(kHex[data[i] & 0x0Fu]);
    }
    return out;
}

std::string formatHexBytesLower(const std::vector<std::uint8_t> &bytes) {
    if (bytes.empty()) return std::string();
    return formatHexBytesLower(bytes.data(), bytes.size());
}

std::string jsonByteArray(const std::uint8_t *data, std::size_t len) {
    std::vector<std::string> items;
    items.reserve(len);
    for (std::size_t i = 0u; i < len; ++i) {
        items.push_back(number(static_cast<double>(data[i])));
    }
    return array(items);
}

std::string jsonByteArray(const std::vector<std::uint8_t> &bytes) {
    if (bytes.empty()) return array(std::vector<std::string>());
    return jsonByteArray(bytes.data(), bytes.size());
}

std::string jsonHexByteArray(const std::vector<std::uint8_t> &bytes) {
    std::vector<std::string> items;
    items.reserve(bytes.size());
    for (std::size_t i = 0u; i < bytes.size(); ++i) {
        items.push_back(quote(r9HexString(bytes[i], 1u)));
    }
    return array(items);
}

std::string jsonStringArray(const std::vector<std::string> &values) {
    std::vector<std::string> items;
    items.reserve(values.size());
    for (std::size_t i = 0u; i < values.size(); ++i) {
        items.push_back(quote(values[i]));
    }
    return array(items);
}

bool parseHexBytes(const std::string &raw,
                   std::vector<std::uint8_t> &out,
                   std::size_t maxBytes,
                   std::string &errorOut) {
    out.clear();
    errorOut.clear();
    const std::string text = trimAscii(raw);
    if (text.empty()) {
        errorOut = "Empty hexadecimal byte sequence";
        return false;
    }

    const bool hasSeparators =
        text.find_first_of(",;: \t\r\n") != std::string::npos;

    if (!hasSeparators) {
        std::string body = text;
        if (body.size() >= 2u && body[0] == '0' && (body[1] == 'x' || body[1] == 'X')) {
            body = body.substr(2u);
        }
        if (body.empty()) {
            errorOut = "Empty hexadecimal payload";
            return false;
        }
        if (body.size() == 1u) {
            std::uint64_t val = 0u;
            if (!R9CliOptions::parseHex64(body, val, 0xFFu)) {
                errorOut = "Invalid hex byte: " + text;
                return false;
            }
            if (maxBytes < 1u) {
                errorOut = "Hex payload exceeds maximum byte limit";
                return false;
            }
            out.push_back(static_cast<std::uint8_t>(val));
            return true;
        }
        if ((body.size() % 2u) != 0u) {
            errorOut = "Continuous hex string must have an even number of digits";
            return false;
        }
        const std::size_t count = body.size() / 2u;
        if (count > maxBytes) {
            errorOut = "Hex payload exceeds maximum byte limit";
            return false;
        }
        out.reserve(count);
        for (std::size_t i = 0u; i < body.size(); i += 2u) {
            std::uint64_t b = 0u;
            if (!R9CliOptions::parseHex64(body.substr(i, 2u), b, 0xFFu)) {
                errorOut = "Invalid hex pair at offset " + std::to_string(i / 2u);
                return false;
            }
            out.push_back(static_cast<std::uint8_t>(b));
        }
        return true;
    }

    std::size_t pos = 0u;
    while (pos < text.size()) {
        while (pos < text.size() &&
               (text[pos] == ',' || text[pos] == ';' || text[pos] == ':' ||
                text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\r' ||
                text[pos] == '\n')) {
            ++pos;
        }
        if (pos >= text.size()) break;
        const std::size_t end = text.find_first_of(",;: \t\r\n", pos);
        const std::string tok = (end == std::string::npos)
                                    ? text.substr(pos)
                                    : text.substr(pos, end - pos);
        pos = (end == std::string::npos) ? text.size() : end;

        std::string body = tok;
        if (body.size() >= 2u && body[0] == '0' && (body[1] == 'x' || body[1] == 'X')) {
            body = body.substr(2u);
        }
        if (body.empty()) {
            errorOut = "Invalid hex byte token: " + tok;
            return false;
        }
        if (body.size() <= 2u) {
            std::uint64_t b = 0u;
            if (!R9CliOptions::parseHex64(body, b, 0xFFu)) {
                errorOut = "Invalid hex byte token: " + tok;
                return false;
            }
            if (out.size() >= maxBytes) {
                errorOut = "Hex payload exceeds maximum byte limit";
                return false;
            }
            out.push_back(static_cast<std::uint8_t>(b));
        } else {
            if ((body.size() % 2u) != 0u) {
                errorOut = "Multi-byte hex token must have an even number of digits: " + tok;
                return false;
            }
            const std::size_t chunkBytes = body.size() / 2u;
            if (out.size() + chunkBytes > maxBytes) {
                errorOut = "Hex payload exceeds maximum byte limit";
                return false;
            }
            for (std::size_t j = 0u; j < body.size(); j += 2u) {
                std::uint64_t b = 0u;
                if (!R9CliOptions::parseHex64(body.substr(j, 2u), b, 0xFFu)) {
                    errorOut = "Invalid hex byte token: " + tok;
                    return false;
                }
                out.push_back(static_cast<std::uint8_t>(b));
            }
        }
    }

    if (out.empty()) {
        errorOut = "No hex bytes parsed";
        return false;
    }
    return true;
}

bool parseHexWords16(const std::string &raw,
                     std::vector<std::uint16_t> &out,
                     std::size_t maxWords,
                     std::string &errorOut) {
    out.clear();
    errorOut.clear();
    const std::string text = trimAscii(raw);
    if (text.empty()) {
        errorOut = "Empty 16-bit word list";
        return false;
    }
    std::size_t pos = 0u;
    while (pos < text.size()) {
        while (pos < text.size() &&
               (text[pos] == ',' || text[pos] == ';' || text[pos] == ' ' ||
                text[pos] == '\t' || text[pos] == '\r' || text[pos] == '\n')) {
            ++pos;
        }
        if (pos >= text.size()) break;
        const std::size_t end = text.find_first_of(",; \t\r\n", pos);
        const std::string tok = (end == std::string::npos)
                                    ? text.substr(pos)
                                    : text.substr(pos, end - pos);
        pos = (end == std::string::npos) ? text.size() : end;

        std::uint64_t w = 0u;
        if (!R9CliOptions::parseHex64(tok, w, 0xFFFFu)) {
            errorOut = "Invalid 16-bit hex word: " + tok;
            return false;
        }
        if (out.size() >= maxWords) {
            errorOut = "Too many 16-bit words";
            return false;
        }
        out.push_back(static_cast<std::uint16_t>(w));
    }
    if (out.empty()) {
        errorOut = "No 16-bit words parsed";
        return false;
    }
    return true;
}

bool parsePolicyOption(const R9CliOptions &opts, R84S10Mode &modeOut, std::string &errorOut) {
    modeOut = R84S10Mode::SafeHardwareWrite;
    if (!opts.hasValue("--policy")) return true;
    const std::string p = toLowerAscii(trimAscii(opts.getString("--policy")));
    if (p == "safe") {
        modeOut = R84S10Mode::SafeHardwareWrite;
        return true;
    }
    if (p == "faithful") {
        modeOut = R84S10Mode::FaithfulElfReplay;
        return true;
    }
    errorOut = "Invalid --policy value (expected 'safe' or 'faithful'): " + p;
    return false;
}

const char *policyName(R84S10Mode mode) {
    return (mode == R84S10Mode::FaithfulElfReplay) ? "faithful" : "safe";
}

bool parseKeyValueEdits(const std::string &raw,
                        std::map<std::string, std::string> &editsOut,
                        std::string &errorOut) {
    editsOut.clear();
    errorOut.clear();
    const std::string text = trimAscii(raw);
    if (text.empty()) {
        errorOut = "Empty --edit specification";
        return false;
    }
    std::size_t pos = 0u;
    while (pos < text.size()) {
        const std::size_t sep = text.find(';', pos);
        const std::string pairStr = trimAscii(
            (sep == std::string::npos) ? text.substr(pos) : text.substr(pos, sep - pos));
        pos = (sep == std::string::npos) ? text.size() : (sep + 1u);
        if (pairStr.empty()) continue;
        const std::size_t eq = pairStr.find('=');
        if (eq == std::string::npos || eq == 0u || eq + 1u >= pairStr.size()) {
            errorOut = "Invalid --edit item (expected key=value): " + pairStr;
            return false;
        }
        const std::string key = trimAscii(pairStr.substr(0u, eq));
        const std::string val = trimAscii(pairStr.substr(eq + 1u));
        if (key.empty() || val.empty()) {
            errorOut = "Invalid --edit item (empty key or value): " + pairStr;
            return false;
        }
        editsOut[key] = val;
    }
    if (editsOut.empty()) {
        errorOut = "No valid --edit items found";
        return false;
    }
    return true;
}

Fields makeBaseFields(const std::string &subcommand, bool offline, bool hwAccessed) {
    Fields f;
    f.push_back(std::make_pair(std::string("feature_id"), quote(kFeatureId)));
    f.push_back(std::make_pair(std::string("domain"), quote(kDomain)));
    f.push_back(std::make_pair(std::string("subcommand"), quote(subcommand)));
    f.push_back(std::make_pair(std::string("offline"), boolean(offline)));
    f.push_back(std::make_pair(std::string("hardware_accessed"), boolean(hwAccessed)));
    return f;
}

std::string serializeBoardPanelFields(const BoardPanelResult &res) {
    std::vector<std::string> items;
    items.reserve(res.fields.size());
    for (std::size_t i = 0u; i < res.fields.size(); ++i) {
        items.push_back(object({
            {"control", quote(res.fields[i].control)},
            {"label", quote(res.fields[i].label)},
            {"raw", quote(res.fields[i].raw)},
            {"display", quote(res.fields[i].display)},
            {"visible", boolean(res.fields[i].visible)}
        }));
    }
    return array(items);
}

int runOfflineCapture(const std::string &subcommand,
                      const std::string &capturePath,
                      const R9CliOptions &opts,
                      std::ostream &out) {
    std::map<std::string, std::string> edits;
    if (opts.hasValue("--edit")) {
        std::string editErr;
        if (!parseKeyValueEdits(opts.getString("--edit"), edits, editErr)) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, editErr,
                                  makeBaseFields(subcommand, true, false));
        }
    }

    std::string text;
    std::string fileErr;
    const int readRc = r9ReadCaptureFileText(capturePath, text, fileErr);
    if (readRc != 0) {
        return r9EmitEnvelope(out, kCliCommand, 3, readRc, fileErr,
                              makeBaseFields(subcommand, true, false));
    }

    const BoardPanelResult decoded = edits.empty()
                                         ? core::decodeBoardPanelCapture(text)
                                         : core::simulateBoardPanelEdit(text, edits);
    if (decoded.error != 0) {
        return r9EmitEnvelope(out, kCliCommand, 3, decoded.error,
                              decoded.detail.empty() ? r9ErrnoMessage(decoded.error) : decoded.detail,
                              makeBaseFields(subcommand, true, false));
    }

    Fields data = makeBaseFields(subcommand, true, false);
    data.push_back(std::make_pair(std::string("capture_file"), quote(capturePath)));
    data.push_back(std::make_pair(std::string("board"), quote(decoded.board)));
    data.push_back(std::make_pair(std::string("panel"), quote(decoded.panel)));
    data.push_back(std::make_pair(std::string("action"), quote(decoded.action)));
    data.push_back(std::make_pair(std::string("fields"), serializeBoardPanelFields(decoded)));
    return r9EmitEnvelope(out, kCliCommand, 0, 0, std::string(), data);
}

// Adapter that pins R8I3cUartSession::openMatchingStm32 to a caller-supplied port path.
class PortPinnedUartAdapter final : public R8I3cUartTransport {
public:
    PortPinnedUartAdapter(R8I3cUartTransport &inner,
                          const std::string &port,
                          const std::string &vid,
                          const std::string &pid)
        : inner_(inner), port_(port), vid_(vid), pid_(pid) {}

    std::vector<R8UsbSerialDevice> enumerateDevices() override {
        std::vector<R8UsbSerialDevice> devs;
        devs.push_back(R8UsbSerialDevice(port_, vid_, pid_));
        return devs;
    }

    int openPort(const std::string &devPath,
                 std::uint32_t baudRate,
                 std::uint32_t timeoutMs) override {
        return inner_.openPort(devPath, baudRate, timeoutMs);
    }

    void closePort() override { inner_.closePort(); }
    bool isConnected() const override { return inner_.isConnected(); }
    int send64(const std::uint8_t frame[64]) override { return inner_.send64(frame); }
    int receive64(std::uint8_t out[64], std::size_t maxLen) override {
        return inner_.receive64(out, maxLen);
    }
    core::R8Clock &clock() override { return inner_.clock(); }

private:
    R8I3cUartTransport &inner_;
    std::string port_;
    std::string vid_;
    std::string pid_;
};

struct LiveUartParams {
    std::string port;
    std::string vid;
    std::string pid;
    std::uint32_t baud;
    std::uint32_t timeoutMs;
    std::uint32_t ackTimeoutMs;

    LiveUartParams()
        : vid(R8I3cUartTransport::kStm32VendorId),
          pid(R8I3cUartTransport::kStm32ProductId),
          baud(R8I3cUartTransport::kBaudRate),
          timeoutMs(R8I3cUartTransport::kDefaultTimeoutMs),
          ackTimeoutMs(2000u) {}
};

bool parseLiveUartParams(const R9CliOptions &opts,
                         LiveUartParams &params,
                         std::string &errorOut) {
    params = LiveUartParams();
    if (opts.hasValue("--port")) {
        params.port = opts.getString("--port");
        if (!isSafePortPath(params.port)) {
            errorOut = "Invalid --port device path";
            return false;
        }
    }
    if (opts.hasValue("--vid")) {
        params.vid = toLowerAscii(trimAscii(opts.getString("--vid")));
        if (params.vid.empty() || params.vid.size() > 8u) {
            errorOut = "Invalid --vid string";
            return false;
        }
    }
    if (opts.hasValue("--pid")) {
        params.pid = toLowerAscii(trimAscii(opts.getString("--pid")));
        if (params.pid.empty() || params.pid.size() > 8u) {
            errorOut = "Invalid --pid string";
            return false;
        }
    }
    std::uint64_t val = 0u;
    if (!opts.getUInt64("--baud", val, errorOut, 4000000u, false, params.baud)) {
        return false;
    }
    if (val == 0u) {
        errorOut = "--baud must be positive";
        return false;
    }
    params.baud = static_cast<std::uint32_t>(val);

    if (!opts.getUInt64("--timeout-ms", val, errorOut, 120000u, false, params.timeoutMs)) {
        return false;
    }
    if (val == 0u) {
        errorOut = "--timeout-ms must be positive";
        return false;
    }
    params.timeoutMs = static_cast<std::uint32_t>(val);

    if (!opts.getUInt64("--ack-timeout-ms", val, errorOut, 120000u, false, params.ackTimeoutMs)) {
        return false;
    }
    if (val == 0u) {
        errorOut = "--ack-timeout-ms must be positive";
        return false;
    }
    params.ackTimeoutMs = static_cast<std::uint32_t>(val);
    return true;
}

struct LiveUartContext {
    R9LiveTransportBundle bundle;
    std::shared_ptr<R8I3cUartTransport> transport;
    std::unique_ptr<PortPinnedUartAdapter> pinnedAdapter;
    std::unique_ptr<R8I3cUartSession> session;
    R8I3cUartOpenResult openResult;

    int open(const BackendFactory &factory,
             const std::shared_ptr<R8I3cUartTransport> &uartOverride,
             const LiveUartParams &params,
             R84S10Mode mode,
             std::string &errorOut) {
        if (uartOverride) {
            transport = uartOverride;
        } else {
            R9CliLazyHardware lazyHw(factory);
            std::string hwErr;
            if (factory) {
                (void)lazyHw.acquire(bundle, &hwErr);
            }
            if (!bundle.i3cUart) {
                lazyHw.attachOsDevicesOnly(bundle);
            }
            transport = bundle.i3cUart;
        }
        if (!transport) {
            errorOut = "I3C UART transport unavailable (requires Linux /dev/ttyACM* or transport adapter)";
            return -ENODEV;
        }

        R8I3cUartTransport *active = transport.get();
        if (!params.port.empty()) {
            pinnedAdapter.reset(new PortPinnedUartAdapter(
                *transport, params.port, params.vid, params.pid));
            active = pinnedAdapter.get();
        }
        session.reset(new R8I3cUartSession(*active, mode));
        openResult = session->openMatchingStm32(
            params.vid, params.pid, params.baud, params.timeoutMs);
        if (openResult.error != 0) {
            errorOut = "Failed to open STM32 I3C UART (" + params.vid + ":" + params.pid + "): " +
                       r9ErrnoMessage(openResult.error);
            return openResult.error;
        }
        return 0;
    }
};

std::shared_ptr<R8SmbusI2cTransport> acquireI2cDevTransport(
    const BackendFactory &factory,
    const std::shared_ptr<R8SmbusI2cTransport> &i2cOverride,
    int i2cBus,
    R9LiveTransportBundle &bundleOut,
    std::string &errorOut) {
    if (i2cOverride) return i2cOverride;
    R9CliLazyHardware lazyHw(factory);
    std::string hwErr;
    if (factory) {
        (void)lazyHw.acquire(bundleOut, &hwErr);
    }
#ifdef __linux__
    if (i2cBus >= 0) {
        bundleOut.i2cDev = octool::platform::makeLinuxI2cDevTransport(i2cBus);
    } else if (!bundleOut.i2cDev) {
        lazyHw.attachOsDevicesOnly(bundleOut);
    }
#else
    (void)i2cBus;
#endif
    if (!bundleOut.i2cDev) {
        errorOut = "Linux /dev/i2c-N transport unavailable on this platform";
    }
    return bundleOut.i2cDev;
}

std::string serializeMasterStatus(const R8I3cMasterStatus &st) {
    return object({
        {"ack", boolean(st.ack)},
        {"slave_stop_prematurely", boolean(st.slaveStopPrematurely)},
        {"par_error", boolean(st.parError)},
        {"crc_error", boolean(st.crcError)},
        {"read_bytes", number(static_cast<double>(st.readBytes))},
        {"read_bytes_hex", quote(r9HexString(st.readBytes, 2u))},
        {"interrupt_bytes", number(static_cast<double>(st.interruptBytes))},
        {"static_slave_count", number(static_cast<double>(st.staticSlaveCount))},
        {"dynamic_slave_count", number(static_cast<double>(st.dynamicSlaveCount))},
        {"dynamic_addresses", jsonHexByteArray(st.dynamicAddresses)}
    });
}

std::string serializeEntdaaDescriptor(const R8I3cEntdaaDescriptor &d) {
    const std::vector<std::string> &dcrs = core::r84S10DcrCatalog();
    const std::string dcrName = (d.dcr < dcrs.size()) ? dcrs[d.dcr] : std::string("unknown");
    return object({
        {"max_data_speed_limit", number(static_cast<double>(d.maxDataSpeedLimit))},
        {"ibi_req_capable", number(static_cast<double>(d.ibiReqCapable))},
        {"ibi_payload", number(static_cast<double>(d.ibiPayload))},
        {"offline_capable", number(static_cast<double>(d.offlineCapable))},
        {"virtual_target_support", number(static_cast<double>(d.virtualTargetSupport))},
        {"advanced_capabilities", number(static_cast<double>(d.advancedCapabilities))},
        {"device_role", number(static_cast<double>(d.deviceRole))},
        {"dcr", number(static_cast<double>(d.dcr))},
        {"dcr_hex", quote(r9HexString(d.dcr, 1u))},
        {"dcr_name", quote(dcrName)},
        {"mipi_mid", number(static_cast<double>(d.mipiMid))},
        {"mipi_mid_hex", quote(r9HexString(d.mipiMid, 2u))},
        {"idtsel", number(static_cast<double>(d.idtsel))},
        {"idtsel_hex", quote(r9HexString(d.idtsel, 1u))},
        {"part_id", number(static_cast<double>(d.partId))},
        {"part_id_hex", quote(r9HexString(d.partId, 2u))},
        {"mipi_id", number(static_cast<double>(d.mipiId))},
        {"mipi_id_hex", quote(r9HexString(d.mipiId, 1u))},
        {"formatted_log", quote(d.formattedLog)},
        {"legacy_entdaa_bcr_dcr_clobbered_witnessed", boolean(d.legacyEntdaaBcrDcrClobberedWitnessed)},
        {"legacy_vclamp2_bleed_witnessed", boolean(d.legacyVClamp2BleedWitnessed)}
    });
}

std::string serializeErrorDecode(const R8I3cErrorDecodeResult &e) {
    return object({
        {"raw_mask", number(static_cast<double>(e.rawMask))},
        {"raw_mask_hex", quote(r9HexString(e.rawMask, 4u))},
        {"error_count", number(static_cast<double>(e.messages.size()))},
        {"messages", jsonStringArray(e.messages)},
        {"combined_log", quote(e.combinedLog)},
        {"legacy_multi_bit_fanout_witnessed", boolean(e.legacyMultiBitFanoutWitnessed)},
        {"legacy_non_nul_bleed_witnessed", boolean(e.legacyNonNulBleedWitnessed)}
    });
}

std::string serializeMasterEvents(const R8I3cMasterEventSummary &ev) {
    std::vector<std::string> entdaaItems;
    entdaaItems.reserve(ev.entdaaSlaves.size());
    for (std::size_t i = 0u; i < ev.entdaaSlaves.size(); ++i) {
        entdaaItems.push_back(serializeEntdaaDescriptor(ev.entdaaSlaves[i]));
    }
    std::vector<std::string> errItems;
    errItems.reserve(ev.errors.size());
    for (std::size_t i = 0u; i < ev.errors.size(); ++i) {
        errItems.push_back(serializeErrorDecode(ev.errors[i]));
    }
    return object({
        {"log_lines", jsonStringArray(ev.logLines)},
        {"entdaa_slaves", array(entdaaItems)},
        {"errors", array(errItems)},
        {"rebuild_slave_tabs_requested", boolean(ev.rebuildSlaveTabsRequested)},
        {"role_switch_to_slave_requested", boolean(ev.roleSwitchToSlaveRequested)},
        {"bus_char_updated", boolean(ev.busCharUpdated)},
        {"handover_target_addr", quote(r9HexString(ev.handoverTargetAddr, 1u))},
        {"last_ibi_addr", quote(r9HexString(ev.lastIbiAddr, 1u))},
        {"last_ibi_payload_hex", quote(formatHexBytesLower(ev.lastIbiPayload))},
        {"last_rd_bytes_hex", quote(formatHexBytesLower(ev.lastRdBytes))}
    });
}

std::string serializeSlaveStatus(const R8I3cSlaveStatus &s) {
    return object({
        {"current_offset", number(static_cast<double>(s.currentOffset))},
        {"current_offset_hex", quote(r9HexString(s.currentOffset, 1u))},
        {"new_assigned_address", number(static_cast<double>(s.newAssignedAddress))},
        {"new_assigned_address_hex", quote(r9HexString(s.newAssignedAddress, 1u))},
        {"initial_offset", number(static_cast<double>(s.initialOffset))},
        {"ddr_crc_error", boolean(s.ddrCrcError)},
        {"ddr_fatal_error", boolean(s.ddrFatalError)},
        {"ddr_par_error", boolean(s.ddrParError)},
        {"address_assigned", boolean(s.addressAssigned)},
        {"i3c_mode", boolean(s.i3cMode)},
        {"par_error", boolean(s.parError)},
        {"slave_in_read", boolean(s.slaveInRead)},
        {"slave_read_done", boolean(s.slaveReadDone)},
        {"role_changed", boolean(s.roleChanged)},
        {"slave_tbit_error", boolean(s.slaveTBitError)},
        {"slave_in_write", boolean(s.slaveInWrite)},
        {"slave_write_ready", boolean(s.slaveWriteReady)},
        {"bytes_sent", number(static_cast<double>(s.bytesSent))},
        {"bytes_written_to", number(static_cast<double>(s.bytesWrittenTo))},
        {"current_output_data_rate", number(static_cast<double>(s.currentOutputDataRate))},
        {"max_wr_len_out", number(static_cast<double>(s.maxWrLenOut))},
        {"total_slaves", number(static_cast<double>(s.totalSlaves))},
        {"ibi_len_out", number(static_cast<double>(s.ibiLenOut))},
        {"max_rd_len_out", number(static_cast<double>(s.maxRdLenOut))}
    });
}

std::string serializeSlaveEvents(const R8I3cSlaveEventSummary &ev) {
    std::vector<std::string> errItems;
    errItems.reserve(ev.errors.size());
    for (std::size_t i = 0u; i < ev.errors.size(); ++i) {
        errItems.push_back(serializeErrorDecode(ev.errors[i]));
    }
    return object({
        {"log_lines", jsonStringArray(ev.logLines)},
        {"errors", array(errItems)},
        {"hot_join_acked", boolean(ev.hotJoinAcked)},
        {"dynamic_address", quote(r9HexString(ev.dynamicAddress, 1u))},
        {"switch_to_master_requested", boolean(ev.switchToMasterRequested)},
        {"refresh_rx_requested", boolean(ev.refreshRxRequested)},
        {"last_command", quote(r9HexString(ev.lastCommand, 1u))},
        {"last_received_bytes", number(static_cast<double>(ev.lastReceivedBytes))},
        {"last_transmitted_bytes", number(static_cast<double>(ev.lastTransmittedBytes))}
    });
}

bool applyKitOptions(const R9CliOptions &opts,
                     R8I3cSelectionKit &kit,
                     std::string &errorOut) {
    std::uint64_t u = 0u;
    if (opts.hasValue("--static-start") || opts.hasValue("--static-end")) {
        std::uint64_t s7 = kit.staticAddrStart7();
        std::uint64_t e7 = kit.staticAddrEnd7();
        if (!opts.getUInt64("--static-start", s7, errorOut, 0x7Fu, false, s7)) return false;
        if (!opts.getUInt64("--static-end", e7, errorOut, 0x7Fu, false, e7)) return false;
        kit.setStaticAddrRange(static_cast<std::uint8_t>(s7), static_cast<std::uint8_t>(e7));
    }
    if (opts.hasValue("--hj-policy")) {
        if (!opts.getUInt64("--hj-policy", u, errorOut, 2u, true)) return false;
        kit.setHotJoinPolicy(static_cast<std::uint8_t>(u));
    }
    if (opts.hasValue("--req-master-policy")) {
        if (!opts.getUInt64("--req-master-policy", u, errorOut, 2u, true)) return false;
        kit.setReqMasterPolicy(static_cast<std::uint8_t>(u));
    }
    if (opts.hasValue("--ibi-policy")) {
        if (!opts.getUInt64("--ibi-policy", u, errorOut, 5u, true)) return false;
        kit.setIbiPolicy(static_cast<std::uint8_t>(u));
    }
    if (opts.hasValue("--dcr-index")) {
        const std::size_t maxDcr = core::r84S10DcrCatalog().size() - 1u;
        if (!opts.getUInt64("--dcr-index", u, errorOut, maxDcr, true)) return false;
        kit.masterDcrIndex = static_cast<std::uint32_t>(u);
    }
    if (opts.hasValue("--bcr")) {
        if (!opts.getUInt64("--bcr", u, errorOut, 0xFFu, true)) return false;
        kit.masterBcr = static_cast<std::uint8_t>(u);
    }
    if (opts.hasValue("--max-wr")) {
        if (!opts.getUInt64("--max-wr", u, errorOut, 0xFFFFu, true)) return false;
        kit.maxWrLen = static_cast<std::uint16_t>(u);
    }
    if (opts.hasValue("--max-rd")) {
        if (!opts.getUInt64("--max-rd", u, errorOut, 0xFFFFu, true)) return false;
        kit.maxRdLen = static_cast<std::uint16_t>(u);
    }
    if (opts.hasValue("--ibi-len")) {
        if (!opts.getUInt64("--ibi-len", u, errorOut, 0xFFu, true)) return false;
        kit.ibiLen = static_cast<std::uint8_t>(u);
    }
    return true;
}

const char *launchTargetName(R8I3cLaunchTarget t) {
    switch (t) {
    case R8I3cLaunchTarget::None: return "none";
    case R8I3cLaunchTarget::LaunchMaster: return "true_i3c_master";
    case R8I3cLaunchTarget::LaunchSlave: return "i3c_i2c_slave";
    }
    return "none";
}

// ============================================================================
// Subcommand 1: wizard
// ============================================================================
int runSubWizard(const std::vector<std::string> &args, std::ostream &out) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--cancel", "--impersonate", "--list-catalogs"
    };
    const std::vector<std::string> keys = {
        "--capture", "--kind", "--role", "--static-start", "--static-end",
        "--hj-policy", "--req-master-policy", "--ibi-policy", "--dcr-index",
        "--bcr", "--max-wr", "--max-rd", "--ibi-len", "--impersonate-addr",
        "--kit-hex", "--edit"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("wizard", true, false));
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              makeBaseFields("wizard", true, false));
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCapture("wizard", opts.getString("--capture"), opts, out);
    }

    R8I3cWizardKind kind = R8I3cWizardKind::Full;
    std::string kindStr = "full";
    if (opts.hasValue("--kind")) {
        kindStr = toLowerAscii(trimAscii(opts.getString("--kind")));
        if (kindStr == "full") kind = R8I3cWizardKind::Full;
        else if (kindStr == "master") kind = R8I3cWizardKind::MasterOnly;
        else if (kindStr == "slave") kind = R8I3cWizardKind::SlaveOnly;
        else {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                  "Invalid --kind (expected full|master|slave): " + kindStr,
                                  makeBaseFields("wizard", true, false));
        }
    }

    bool asMaster = true;
    if (opts.hasValue("--role")) {
        const std::string role = toLowerAscii(trimAscii(opts.getString("--role")));
        if (role == "master") asMaster = true;
        else if (role == "slave") asMaster = false;
        else {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                  "Invalid --role (expected master|slave): " + role,
                                  makeBaseFields("wizard", true, false));
        }
    }

    R8I3cSelectionKit kit = R8I3cSelectionKit::makeMainWindowDefaults();
    if (opts.hasValue("--kit-hex")) {
        std::vector<std::uint8_t> rawBytes;
        if (!parseHexBytes(opts.getString("--kit-hex"), rawBytes, R8I3cSelectionKit::kRawStructBytes, err) ||
            rawBytes.size() != R8I3cSelectionKit::kRawStructBytes) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                  err.empty() ? "Expected exact 152-byte (0x98) --kit-hex" : err,
                                  makeBaseFields("wizard", true, false));
        }
        std::array<std::uint8_t, R8I3cSelectionKit::kRawStructBytes> arr;
        std::memcpy(arr.data(), rawBytes.data(), arr.size());
        kit = R8I3cSelectionKit::deserializeFrom0x98(arr);
    }

    if (!applyKitOptions(opts, kit, err)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("wizard", true, false));
    }
    if (opts.hasFlag("--impersonate")) {
        kit.impersonateEn = 1u;
    }
    if (opts.hasValue("--impersonate-addr")) {
        std::uint64_t addr = 0u;
        if (!opts.getUInt64("--impersonate-addr", addr, err, 0xFFu, true)) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                                  makeBaseFields("wizard", true, false));
        }
        kit.impersonateDynAddr = static_cast<std::uint8_t>(addr);
    }

    R8I3cWizardSession wiz(kind, kit);
    wiz.show();
    wiz.chooseRole(asMaster);
    if (opts.hasFlag("--cancel")) {
        wiz.cancel();
    } else {
        for (unsigned guard = 0u; guard < 8u && !wiz.isFinished(); ++guard) {
            (void)wiz.advance();
        }
    }

    const std::array<std::uint8_t, R8I3cSelectionKit::kRawStructBytes> raw =
        wiz.kit().serializeTo0x98();
    const R8I3cSelectionKit rt = R8I3cSelectionKit::deserializeFrom0x98(raw);
    const std::array<std::uint8_t, R8I3cSelectionKit::kRawStructBytes> rtRaw =
        rt.serializeTo0x98();
    const bool roundTripOk = (raw == rtRaw);

    std::ostringstream pathStream;
    std::vector<std::string> visitedNums;
    visitedNums.reserve(wiz.visitedPages().size());
    for (std::size_t i = 0u; i < wiz.visitedPages().size(); ++i) {
        if (i > 0u) pathStream << "->";
        const int pid = static_cast<int>(wiz.visitedPages()[i]);
        pathStream << pid;
        visitedNums.push_back(number(static_cast<double>(pid)));
    }

    const std::vector<std::string> &dcrs = core::r84S10DcrCatalog();
    const std::string dcrName = dcrs[rt.masterDcrIndex % dcrs.size()];

    Fields data = makeBaseFields("wizard", true, false);
    data.push_back(std::make_pair(std::string("wizard_kind"), quote(kindStr)));
    data.push_back(std::make_pair(std::string("window_title"), quote(wiz.windowTitle())));
    data.push_back(std::make_pair(std::string("page_path"), quote(pathStream.str())));
    data.push_back(std::make_pair(std::string("visited_pages"), array(visitedNums)));
    data.push_back(std::make_pair(std::string("finished"), boolean(wiz.isFinished())));
    data.push_back(std::make_pair(std::string("finish_code"), number(static_cast<double>(wiz.finishCode()))));
    data.push_back(std::make_pair(std::string("launch_target"), quote(launchTargetName(wiz.launchTarget()))));
    data.push_back(std::make_pair(std::string("is_master"), boolean(rt.isMaster != 0u)));
    data.push_back(std::make_pair(std::string("static_addr_start"), quote(r9HexString(rt.staticAddrStart7(), 1u))));
    data.push_back(std::make_pair(std::string("static_addr_end"), quote(r9HexString(rt.staticAddrEnd7(), 1u))));
    data.push_back(std::make_pair(std::string("policy_bits"), quote(r9HexString(rt.policyBits, 1u))));
    data.push_back(std::make_pair(std::string("hj_policy"), number(static_cast<double>(rt.hotJoinPolicy()))));
    data.push_back(std::make_pair(std::string("req_master_policy"), number(static_cast<double>(rt.reqMasterPolicy()))));
    data.push_back(std::make_pair(std::string("ibi_policy"), number(static_cast<double>(rt.ibiPolicy()))));
    data.push_back(std::make_pair(std::string("master_bcr"), quote(r9HexString(rt.masterBcr, 1u))));
    data.push_back(std::make_pair(std::string("master_dcr_index"), number(static_cast<double>(rt.masterDcrIndex))));
    data.push_back(std::make_pair(std::string("master_dcr_name"), quote(dcrName)));
    data.push_back(std::make_pair(std::string("max_wr_len"), number(static_cast<double>(rt.maxWrLen))));
    data.push_back(std::make_pair(std::string("max_rd_len"), number(static_cast<double>(rt.maxRdLen))));
    data.push_back(std::make_pair(std::string("ibi_len"), number(static_cast<double>(rt.ibiLen))));
    data.push_back(std::make_pair(std::string("impersonate_en"), boolean(rt.impersonateEn != 0u)));
    data.push_back(std::make_pair(std::string("impersonate_dyn_addr"), quote(r9HexString(rt.impersonateDynAddr, 1u))));
    data.push_back(std::make_pair(std::string("kit_size_bytes"), number(static_cast<double>(raw.size()))));
    data.push_back(std::make_pair(std::string("kit_hex"), quote(formatHexBytesLower(raw.data(), raw.size()))));
    data.push_back(std::make_pair(std::string("round_trip_verified"), boolean(roundTripOk)));

    if (opts.hasFlag("--list-catalogs")) {
        data.push_back(std::make_pair(std::string("dcr_catalog"), jsonStringArray(dcrs)));
        data.push_back(std::make_pair(std::string("odr_catalog"), jsonStringArray(core::r84S10OdrCatalog())));
        data.push_back(std::make_pair(std::string("sync_time_units"), jsonStringArray(core::r84S10SyncTimeUnits())));
        data.push_back(std::make_pair(std::string("hj_policies"), jsonStringArray(core::r84S10HotJoinPolicies())));
        data.push_back(std::make_pair(std::string("req_master_policies"), jsonStringArray(core::r84S10ReqMasterPolicies())));
        data.push_back(std::make_pair(std::string("ibi_policies"), jsonStringArray(core::r84S10IbiPolicies())));
        data.push_back(std::make_pair(std::string("master_modes"), jsonStringArray(core::r84S10MasterModeNames())));
        data.push_back(std::make_pair(std::string("class_inventory_count"),
                                      number(static_cast<double>(core::r84S10ClassInventory().size()))));
    }

    return r9EmitEnvelope(out, kCliCommand, 0, 0, std::string(), data);
}

// ============================================================================
// Subcommand 2: master-init (REQUIRES --apply for live writes!)
// ============================================================================
int runSubMasterInit(const std::vector<std::string> &args,
                     std::ostream &out,
                     const BackendFactory &factory,
                     const std::shared_ptr<R8I3cUartTransport> &uartOverride) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--list-steps", "--configure-comport"
    };
    const std::vector<std::string> keys = {
        "--capture", "--policy", "--sequence", "--port", "--vid", "--pid",
        "--baud", "--timeout-ms", "--ack-timeout-ms",
        "--static-start", "--static-end", "--hj-policy", "--req-master-policy",
        "--ibi-policy", "--dcr-index", "--bcr", "--max-wr", "--max-rd", "--ibi-len",
        "--edit"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("master-init", false, false));
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              makeBaseFields("master-init", false, false));
    }
    if (opts.hasFlag("--list-steps")) {
        const std::vector<std::string> &steps = core::r84S10BusInitStepNames();
        Fields data = makeBaseFields("master-init", true, false);
        data.push_back(std::make_pair(std::string("total_steps"), number(static_cast<double>(steps.size()))));
        data.push_back(std::make_pair(std::string("steps"), jsonStringArray(steps)));
        return r9EmitEnvelope(out, kCliCommand, 0, 0, std::string(), data);
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCapture("master-init", opts.getString("--capture"), opts, out);
    }

    R84S10Mode mode = R84S10Mode::SafeHardwareWrite;
    if (!parsePolicyOption(opts, mode, err)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("master-init", false, false));
    }

    const std::string seq = opts.hasValue("--sequence")
                                ? toLowerAscii(trimAscii(opts.getString("--sequence")))
                                : std::string("full34");
    const bool validSeq = (seq == "full34" || seq == "ccc-reset" || seq == "businit0" ||
                           seq == "businit1" || seq == "businit2" || seq == "static-scan" ||
                           seq == "i3c-scan" || seq == "reset-static" || seq == "set-aasa" ||
                           seq == "update-bus" || seq == "get-bus-char" || seq == "status");
    if (!validSeq) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "Invalid --sequence value: " + seq,
                              makeBaseFields("master-init", false, false));
    }

    R8I3cSelectionKit kit = R8I3cSelectionKit::makeMainWindowDefaults();
    if (!applyKitOptions(opts, kit, err)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("master-init", false, false));
    }

    LiveUartParams uartParams;
    if (!parseLiveUartParams(opts, uartParams, err)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("master-init", false, false));
    }

    // Explicit --apply gate BEFORE touching any hardware or BackendFactory!
    if (r9RequireApplyFlag(opts, "r9-i3c master-init", err) != 0) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("master-init", false, false));
    }

    LiveUartContext ctx;
    const int openRc = ctx.open(factory, uartOverride, uartParams, mode, err);
    if (openRc != 0) {
        return r9EmitEnvelope(out, kCliCommand, 3, openRc, err,
                              makeBaseFields("master-init", false, true));
    }

    R8I3cMasterController master(*ctx.session, kit, mode);
    master.setAckWaitBudget(static_cast<std::uint64_t>(uartParams.ackTimeoutMs) * 1000ULL);

    if (opts.hasFlag("--configure-comport")) {
        const int cfgRc = master.configureComport();
        if (cfgRc != 0) {
            return r9EmitEnvelope(out, kCliCommand, 3, cfgRc,
                                  "configureComport failed: " + r9ErrnoMessage(cfgRc),
                                  makeBaseFields("master-init", false, true));
        }
    }

    Fields data = makeBaseFields("master-init", false, true);
    data.push_back(std::make_pair(std::string("device_path"), quote(ctx.openResult.matchedDevPath)));
    data.push_back(std::make_pair(std::string("policy"), quote(policyName(mode))));
    data.push_back(std::make_pair(std::string("sequence"), quote(seq)));

    int opRc = 0;
    if (seq == "full34") {
        const R8I3cBusInitResult initRes = master.performBusInit34();
        opRc = initRes.error;
        data.push_back(std::make_pair(std::string("steps_completed"),
                                      number(static_cast<double>(initRes.stepsCompleted))));
        data.push_back(std::make_pair(std::string("total_steps"),
                                      number(static_cast<double>(core::r84S10BusInitStepNames().size()))));
        data.push_back(std::make_pair(std::string("executed_steps"),
                                      jsonStringArray(initRes.executedSteps)));
    } else if (seq == "ccc-reset") {
        opRc = master.cccReset();
    } else if (seq == "businit0") {
        opRc = master.busInit0();
    } else if (seq == "businit1") {
        std::vector<std::uint8_t> found;
        opRc = master.busInit1(&found);
        data.push_back(std::make_pair(std::string("found_addresses"), jsonHexByteArray(found)));
    } else if (seq == "businit2") {
        std::uint8_t dynCount = 0u;
        opRc = master.busInit2(&dynCount);
        data.push_back(std::make_pair(std::string("dynamic_slave_count"),
                                      number(static_cast<double>(dynCount))));
    } else if (seq == "static-scan") {
        std::vector<std::uint8_t> found;
        opRc = master.staticAddressUpdate(&found);
        data.push_back(std::make_pair(std::string("found_addresses"), jsonHexByteArray(found)));
    } else if (seq == "i3c-scan") {
        std::vector<std::uint8_t> found;
        opRc = master.i3cScan(found);
        data.push_back(std::make_pair(std::string("found_addresses"), jsonHexByteArray(found)));
    } else if (seq == "reset-static") {
        opRc = master.resetNumStaticSlaves();
    } else if (seq == "set-aasa") {
        opRc = master.setAasa();
    } else if (seq == "update-bus") {
        opRc = master.updateBus();
    } else if (seq == "get-bus-char") {
        R8I3cMasterBusCharacteristics bc;
        opRc = master.getBusChar(&bc);
        data.push_back(std::make_pair(std::string("bus_characteristics"), object({
            {"max_wr_len", number(static_cast<double>(bc.maxWrLen))},
            {"max_rd_len", number(static_cast<double>(bc.maxRdLen))},
            {"static_addr_start", quote(r9HexString(bc.staticAddrStart, 1u))},
            {"static_addr_end", quote(r9HexString(bc.staticAddrEnd, 1u))},
            {"hj_policy", number(static_cast<double>(bc.hjPolicy))},
            {"req_master_policy", number(static_cast<double>(bc.reqMasterPolicy))},
            {"ibi_policy", number(static_cast<double>(bc.ibiPolicy))},
            {"bcr", quote(r9HexString(bc.bcr, 1u))},
            {"dcr", number(static_cast<double>(bc.dcr))}
        })));
    } else if (seq == "status") {
        R8I3cMasterStatus st;
        opRc = master.updateStatus(&st);
    }

    data.push_back(std::make_pair(std::string("status"), serializeMasterStatus(master.status())));
    data.push_back(std::make_pair(std::string("static_addresses"),
                                  jsonHexByteArray(master.staticSlaveAddresses())));
    const R8I3cMasterEventSummary ev = master.clearPending();
    data.push_back(std::make_pair(std::string("events"), serializeMasterEvents(ev)));

    if (opRc != 0) {
        return r9EmitEnvelope(out, kCliCommand, 3, opRc,
                              "I3C master-init sequence '" + seq + "' failed: " + r9ErrnoMessage(opRc),
                              data);
    }
    return r9EmitEnvelope(out, kCliCommand, 0, 0, std::string(), data);
}

// ============================================================================
// Subcommand 3: master-tx (REQUIRES --apply for live writes!)
// ============================================================================
int runSubMasterTx(const std::vector<std::string> &args,
                   std::ostream &out,
                   const BackendFactory &factory,
                   const std::shared_ptr<R8I3cUartTransport> &uartOverride,
                   const std::shared_ptr<R8SmbusI2cTransport> &i2cOverride) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply", "--i2c"};
    const std::vector<std::string> keys = {
        "--capture", "--policy", "--transport", "--i2c-bus", "--mode",
        "--start-tx-mode", "--addr", "--cmd", "--data", "--words", "--words-count",
        "--wr-len", "--rd-len", "--port", "--vid", "--pid", "--baud",
        "--timeout-ms", "--ack-timeout-ms", "--edit"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("master-tx", false, false));
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              makeBaseFields("master-tx", false, false));
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCapture("master-tx", opts.getString("--capture"), opts, out);
    }

    R84S10Mode mode = R84S10Mode::SafeHardwareWrite;
    if (!parsePolicyOption(opts, mode, err)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("master-tx", false, false));
    }

    const std::string transportKind = opts.hasValue("--transport")
                                          ? toLowerAscii(trimAscii(opts.getString("--transport")))
                                          : std::string("i3c-uart");
    if (transportKind != "i3c-uart" && transportKind != "i2c-dev") {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "Invalid --transport (expected i3c-uart|i2c-dev): " + transportKind,
                              makeBaseFields("master-tx", false, false));
    }

    const std::string txMode = opts.hasValue("--mode")
                                   ? toLowerAscii(trimAscii(opts.getString("--mode")))
                                   : std::string("private");
    const bool validTxMode =
        (txMode == "private" || txMode == "sdr" || txMode == "hdr-ddr-write" ||
         txMode == "hdr-ddr-read" || txMode == "i3c-byte" || txMode == "i3c-word" ||
         txMode == "i3c-block" || txMode == "i2c-byte" || txMode == "i2c-word" ||
         txMode == "i2c-block" || txMode == "raw");
    if (!validTxMode) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "Invalid --mode for master-tx: " + txMode,
                              makeBaseFields("master-tx", false, false));
    }

    std::uint64_t addr7Val = 0u;
    if (!opts.getUInt64("--addr", addr7Val, err, 0x7Fu, true)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("master-tx", false, false));
    }
    const std::uint8_t addr7 = static_cast<std::uint8_t>(addr7Val);
    const std::uint8_t addr8 = static_cast<std::uint8_t>(addr7 << 1u);

    std::uint64_t cmdVal = 0u;
    const bool cmdRequired = (txMode == "hdr-ddr-write" || txMode == "hdr-ddr-read" ||
                              txMode == "i3c-byte" || txMode == "i3c-word" ||
                              txMode == "i3c-block" || txMode == "i2c-byte" ||
                              txMode == "i2c-word" || txMode == "i2c-block");
    if (!opts.getUInt64("--cmd", cmdVal, err, 0xFFu, cmdRequired, 0u)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("master-tx", false, false));
    }
    const std::uint8_t cmdByte = static_cast<std::uint8_t>(cmdVal);

    std::uint64_t rdLenVal = 0u;
    if (!opts.getUInt64("--rd-len", rdLenVal, err, 32u, false, 0u)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("master-tx", false, false));
    }
    const std::uint8_t rdLen = static_cast<std::uint8_t>(rdLenVal);

    std::vector<std::uint8_t> dataBytes;
    if (opts.hasValue("--data")) {
        if (!parseHexBytes(opts.getString("--data"), dataBytes, 32u, err)) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                                  makeBaseFields("master-tx", false, false));
        }
    }

    std::vector<std::uint16_t> hdrWords;
    if (txMode == "hdr-ddr-write") {
        if (!opts.hasValue("--words")) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                  "hdr-ddr-write requires --words (comma-separated 16-bit hex)",
                                  makeBaseFields("master-tx", false, false));
        }
        if (!parseHexWords16(opts.getString("--words"), hdrWords, 15u, err)) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                                  makeBaseFields("master-tx", false, false));
        }
    } else if (txMode == "hdr-ddr-read") {
        if (opts.hasValue("--words-count")) {
            std::uint64_t wc = 0u;
            if (!opts.getUInt64("--words-count", wc, err, 16u, true) || wc == 0u) {
                return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                      err.empty() ? "hdr-ddr-read requires --words-count 1..16 (16-bit word count)" : err,
                                      makeBaseFields("master-tx", false, false));
            }
            rdLenVal = wc;
        }
        if (rdLenVal == 0u || rdLenVal > 16u) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                  "hdr-ddr-read requires --rd-len or --words-count 1..16 (16-bit word count)",
                                  makeBaseFields("master-tx", false, false));
        }
    }

    std::uint64_t startTxModeVal = 0u;
    if (txMode == "raw") {
        if (!opts.getUInt64("--start-tx-mode", startTxModeVal, err, 11u, true)) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                                  makeBaseFields("master-tx", false, false));
        }
    } else if (txMode == "sdr") {
        startTxModeVal = 11u;
    }

    std::uint64_t wrLenOverride = dataBytes.size();
    if (!opts.getUInt64("--wr-len", wrLenOverride, err, 32u, false, dataBytes.size())) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("master-tx", false, false));
    }

    std::int64_t i2cBus = -1;
    if (opts.hasValue("--i2c-bus")) {
        if (!opts.getInt64("--i2c-bus", i2cBus, err, 0, 255, true)) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                                  makeBaseFields("master-tx", false, false));
        }
    }

    LiveUartParams uartParams;
    if (transportKind == "i3c-uart" && !parseLiveUartParams(opts, uartParams, err)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("master-tx", false, false));
    }

    // Explicit --apply gate BEFORE touching hardware or BackendFactory!
    if (r9RequireApplyFlag(opts, "r9-i3c master-tx", err) != 0) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("master-tx", false, false));
    }

    // Path A: Linux /dev/i2c-N direct I2C fallback transport
    if (transportKind == "i2c-dev") {
        R9LiveTransportBundle bundle;
        std::shared_ptr<R8SmbusI2cTransport> i2c =
            acquireI2cDevTransport(factory, i2cOverride, static_cast<int>(i2cBus), bundle, err);
        if (!i2c) {
            return r9EmitEnvelope(out, kCliCommand, 3, -ENODEV, err,
                                  makeBaseFields("master-tx", false, true));
        }

        Fields data = makeBaseFields("master-tx", false, true);
        data.push_back(std::make_pair(std::string("transport"), quote("i2c-dev")));
        data.push_back(std::make_pair(std::string("mode"), quote(txMode)));
        data.push_back(std::make_pair(std::string("addr7"), quote(r9HexString(addr7, 1u))));
        data.push_back(std::make_pair(std::string("addr8"), quote(r9HexString(addr8, 1u))));

        core::R8BusStatus diag;
        int rc = 0;
        std::vector<std::uint8_t> rxBytes;
        if (rdLen > 0u) {
            if (rdLen == 1u && dataBytes.empty()) {
                std::uint8_t b = 0u;
                rc = i2c->readByte(addr8, cmdByte, b, &diag);
                if (rc == 0) rxBytes.push_back(b);
            } else if (rdLen == 2u && dataBytes.empty() && txMode == "i2c-word") {
                std::uint16_t w = 0u;
                rc = i2c->readWord(addr8, cmdByte, w, &diag);
                if (rc == 0) {
                    rxBytes.push_back(static_cast<std::uint8_t>(w & 0xFFu));
                    rxBytes.push_back(static_cast<std::uint8_t>((w >> 8u) & 0xFFu));
                }
            } else {
                rxBytes.assign(rdLen, 0u);
                const std::uint8_t cmdArr[1] = {cmdByte};
                const std::uint8_t *cmdPtr = opts.hasValue("--cmd") ? cmdArr : (dataBytes.empty() ? nullptr : dataBytes.data());
                const std::size_t cmdLen = opts.hasValue("--cmd") ? 1u : dataBytes.size();
                rc = i2c->readBlock(addr8, cmdPtr, cmdLen, rxBytes.data(), rxBytes.size(), &diag);
            }
        } else {
            if (txMode == "i2c-byte" && dataBytes.size() == 1u) {
                rc = i2c->writeByte(addr8, cmdByte, dataBytes[0], &diag);
            } else if (txMode == "i2c-word" && dataBytes.size() == 2u) {
                const std::uint16_t w = static_cast<std::uint16_t>(
                    static_cast<unsigned>(dataBytes[0]) |
                    (static_cast<unsigned>(dataBytes[1]) << 8u));
                rc = i2c->writeWord(addr8, cmdByte, w, &diag);
            } else {
                const std::uint8_t cmdArr[1] = {cmdByte};
                const std::uint8_t *cmdPtr = opts.hasValue("--cmd") ? cmdArr : nullptr;
                const std::size_t cmdLen = opts.hasValue("--cmd") ? 1u : 0u;
                rc = i2c->writeBlock(addr8, cmdPtr, cmdLen,
                                     dataBytes.empty() ? nullptr : dataBytes.data(),
                                     dataBytes.size(), &diag);
            }
        }

        data.push_back(std::make_pair(std::string("rx_bytes"), jsonByteArray(rxBytes)));
        data.push_back(std::make_pair(std::string("rx_hex"), quote(formatHexBytesLower(rxBytes))));
        if (rc != 0) {
            return r9EmitEnvelope(out, kCliCommand, 3, rc,
                                  "i2c-dev transaction failed: " + r9ErrnoMessage(rc), data);
        }
        return r9EmitEnvelope(out, kCliCommand, 0, 0, std::string(), data);
    }

    // Path B: STM32 USB-CDC I3C UART transport via R8I3cMasterController
    LiveUartContext ctx;
    const int openRc = ctx.open(factory, uartOverride, uartParams, mode, err);
    if (openRc != 0) {
        return r9EmitEnvelope(out, kCliCommand, 3, openRc, err,
                              makeBaseFields("master-tx", false, true));
    }

    R8I3cMasterController master(*ctx.session, R8I3cSelectionKit::makeMainWindowDefaults(), mode);
    master.setAckWaitBudget(static_cast<std::uint64_t>(uartParams.ackTimeoutMs) * 1000ULL);

    Fields data = makeBaseFields("master-tx", false, true);
    data.push_back(std::make_pair(std::string("transport"), quote("i3c-uart")));
    data.push_back(std::make_pair(std::string("device_path"), quote(ctx.openResult.matchedDevPath)));
    data.push_back(std::make_pair(std::string("policy"), quote(policyName(mode))));
    data.push_back(std::make_pair(std::string("mode"), quote(txMode)));
    data.push_back(std::make_pair(std::string("addr7"), quote(r9HexString(addr7, 1u))));

    int opRc = 0;
    std::vector<std::uint8_t> rxBytes;

    if (txMode == "hdr-ddr-write") {
        const R8I3cTransactionResult txRes = master.hdrDdrWrite(addr8, cmdByte, hdrWords);
        opRc = txRes.error;
        data.push_back(std::make_pair(std::string("frame_sent"), boolean(txRes.frameSent)));
        data.push_back(std::make_pair(std::string("sent_opcode"), quote(r9HexString(txRes.sentOpcode, 1u))));
        data.push_back(std::make_pair(std::string("tx_frame_hex"),
                                      quote(formatHexBytesLower(txRes.txFrame.data(), txRes.txFrame.size()))));
        data.push_back(std::make_pair(std::string("hdr_ddr_noop_witness"),
                                      boolean(txRes.legacyHdrDdrNoOpWitnessed)));
    } else if (txMode == "hdr-ddr-read") {
        std::vector<std::uint16_t> wordsOut;
        const std::size_t wordCount = static_cast<std::size_t>(rdLenVal);
        const R8I3cTransactionResult txRes = master.hdrDdrRead(addr8, cmdByte, wordCount, wordsOut);
        opRc = txRes.error;
        std::vector<std::string> wordHex;
        wordHex.reserve(wordsOut.size());
        for (std::size_t i = 0u; i < wordsOut.size(); ++i) {
            wordHex.push_back(quote(r9HexString(wordsOut[i], 2u)));
            rxBytes.push_back(static_cast<std::uint8_t>((wordsOut[i] >> 8u) & 0xFFu));
            rxBytes.push_back(static_cast<std::uint8_t>(wordsOut[i] & 0xFFu));
        }
        data.push_back(std::make_pair(std::string("frame_sent"), boolean(txRes.frameSent)));
        data.push_back(std::make_pair(std::string("sent_opcode"), quote(r9HexString(txRes.sentOpcode, 1u))));
        data.push_back(std::make_pair(std::string("words_hex"), array(wordHex)));
        data.push_back(std::make_pair(std::string("hdr_ddr_noop_witness"),
                                      boolean(txRes.legacyHdrDdrNoOpWitnessed)));
        data.push_back(std::make_pair(std::string("hdr_ddr_off_by_one_witness"),
                                      boolean(txRes.legacyHdrDdrOffByOneWitnessed)));
    } else if (txMode == "i3c-byte") {
        if (rdLen > 0u) {
            std::uint8_t val = 0u;
            opRc = master.i3cSmbReadByte(addr8, cmdByte, val);
            if (opRc == 0) rxBytes.push_back(val);
        } else {
            const std::uint8_t val = dataBytes.empty() ? 0u : dataBytes[0];
            opRc = master.i3cSmbWriteByte(addr8, cmdByte, val);
        }
    } else if (txMode == "i3c-word") {
        if (rdLen > 0u) {
            std::uint16_t val = 0u;
            opRc = master.i3cSmbReadWord(addr8, cmdByte, val);
            if (opRc == 0) {
                rxBytes.push_back(static_cast<std::uint8_t>(val & 0xFFu));
                rxBytes.push_back(static_cast<std::uint8_t>((val >> 8u) & 0xFFu));
            }
        } else {
            const std::uint16_t val = static_cast<std::uint16_t>(
                (dataBytes.size() >= 1u ? static_cast<unsigned>(dataBytes[0]) : 0u) |
                (dataBytes.size() >= 2u ? (static_cast<unsigned>(dataBytes[1]) << 8u) : 0u));
            opRc = master.i3cSmbWriteWord(addr8, cmdByte, val);
        }
    } else if (txMode == "i3c-block") {
        if (rdLen > 0u) {
            opRc = master.i3cSmbReadBlock(addr8, cmdByte, rdLen, rxBytes);
        } else {
            opRc = master.i3cSmbWriteBlock(addr8, cmdByte, dataBytes);
        }
    } else if (txMode == "i2c-byte") {
        if (rdLen > 0u) {
            std::uint8_t val = 0u;
            opRc = master.i2cSmbReadByte(addr8, cmdByte, val);
            if (opRc == 0) rxBytes.push_back(val);
        } else {
            const std::uint8_t val = dataBytes.empty() ? 0u : dataBytes[0];
            opRc = master.i2cSmbWriteByte(addr8, cmdByte, val);
        }
    } else if (txMode == "i2c-word") {
        if (rdLen > 0u) {
            std::uint16_t val = 0u;
            opRc = master.i2cSmbReadWord(addr8, cmdByte, val);
            if (opRc == 0) {
                rxBytes.push_back(static_cast<std::uint8_t>(val & 0xFFu));
                rxBytes.push_back(static_cast<std::uint8_t>((val >> 8u) & 0xFFu));
            }
        } else {
            const std::uint16_t val = static_cast<std::uint16_t>(
                (dataBytes.size() >= 1u ? static_cast<unsigned>(dataBytes[0]) : 0u) |
                (dataBytes.size() >= 2u ? (static_cast<unsigned>(dataBytes[1]) << 8u) : 0u));
            opRc = master.i2cSmbWriteWord(addr8, cmdByte, val);
        }
    } else if (txMode == "i2c-block") {
        if (rdLen > 0u) {
            opRc = master.i2cSmbReadBlock(addr8, cmdByte, rdLen, rxBytes);
        } else {
            opRc = master.i2cSmbWriteBlock(addr8, cmdByte, dataBytes);
        }
    } else {
        R8I3cTransactionRequest req;
        req.startTxMode = static_cast<std::uint32_t>(startTxModeVal);
        req.isI2c = opts.hasFlag("--i2c");
        req.addr7 = addr7;
        req.wrLen = static_cast<std::uint8_t>(wrLenOverride);
        req.rdLen = rdLen;
        req.wrPayload = dataBytes;
        const R8I3cTransactionResult txRes = master.startTransaction(req);
        opRc = txRes.error;
        data.push_back(std::make_pair(std::string("frame_sent"), boolean(txRes.frameSent)));
        data.push_back(std::make_pair(std::string("sent_opcode"), quote(r9HexString(txRes.sentOpcode, 1u))));
        data.push_back(std::make_pair(std::string("tx_frame_hex"),
                                      quote(formatHexBytesLower(txRes.txFrame.data(), txRes.txFrame.size()))));
        data.push_back(std::make_pair(std::string("hdr_ddr_noop_witness"),
                                      boolean(txRes.legacyHdrDdrNoOpWitnessed)));
    }

    data.push_back(std::make_pair(std::string("rx_bytes"), jsonByteArray(rxBytes)));
    data.push_back(std::make_pair(std::string("rx_hex"), quote(formatHexBytesLower(rxBytes))));
    const R8I3cMasterEventSummary ev = master.clearPending();
    data.push_back(std::make_pair(std::string("events"), serializeMasterEvents(ev)));

    if (opRc != 0) {
        return r9EmitEnvelope(out, kCliCommand, 3, opRc,
                              "I3C master-tx failed: " + r9ErrnoMessage(opRc), data);
    }
    return r9EmitEnvelope(out, kCliCommand, 0, 0, std::string(), data);
}

// ============================================================================
// Subcommand 4: master-ccc (REQUIRES --apply for live writes!)
// ============================================================================
bool resolveCccSpec(const std::string &spec,
                    bool preferDirect,
                    std::uint8_t &codeOut,
                    std::string &labelOut,
                    bool &isDirectOut,
                    std::uint8_t &autoWrOut,
                    std::uint8_t &autoRdOut,
                    bool &matchedCatalogOut) {
    matchedCatalogOut = false;
    const std::string trimmed = trimAscii(spec);
    const std::string upper = toUpperAscii(trimmed);
    const std::vector<R8I3cCccDescriptor> &catalog = core::r84S10CccCatalog();

    // 1. Exact label or full mnemonic match (e.g., "GETPID_DIRECT_CCC 0x8D" or "GETPID_DIRECT_CCC").
    for (std::size_t i = 0u; i < catalog.size(); ++i) {
        const std::string catUpper = toUpperAscii(catalog[i].label);
        const std::size_t spacePos = catUpper.find(' ');
        const std::string token = (spacePos == std::string::npos) ? catUpper : catUpper.substr(0u, spacePos);
        if (upper == catUpper || upper == token) {
            codeOut = catalog[i].code;
            labelOut = catalog[i].label;
            isDirectOut = catalog[i].isDirect;
            autoWrOut = catalog[i].autoWrLen;
            autoRdOut = catalog[i].autoRdLen;
            matchedCatalogOut = true;
            return true;
        }
    }

    // 2. Short mnemonic match (e.g., "GETPID", "ENEC", "RSTDAA"), preferring direct when requested.
    const R8I3cCccDescriptor *shortMatch = nullptr;
    for (std::size_t i = 0u; i < catalog.size(); ++i) {
        const std::string catUpper = toUpperAscii(catalog[i].label);
        const std::size_t spacePos = catUpper.find(' ');
        std::string stem = (spacePos == std::string::npos) ? catUpper : catUpper.substr(0u, spacePos);
        const std::string directSuffix = "_DIRECT_CCC";
        const std::string bcastSuffix = "_CCC";
        if (stem.size() > directSuffix.size() &&
            stem.compare(stem.size() - directSuffix.size(), directSuffix.size(), directSuffix) == 0) {
            stem.resize(stem.size() - directSuffix.size());
        } else if (stem.size() > bcastSuffix.size() &&
                   stem.compare(stem.size() - bcastSuffix.size(), bcastSuffix.size(), bcastSuffix) == 0) {
            stem.resize(stem.size() - bcastSuffix.size());
        }
        if (upper == stem) {
            if (catalog[i].isDirect == preferDirect) {
                shortMatch = &catalog[i];
                break;
            }
            if (!shortMatch) shortMatch = &catalog[i];
        }
    }
    if (shortMatch) {
        codeOut = shortMatch->code;
        labelOut = shortMatch->label;
        isDirectOut = shortMatch->isDirect;
        autoWrOut = shortMatch->autoWrLen;
        autoRdOut = shortMatch->autoRdLen;
        matchedCatalogOut = true;
        return true;
    }

    // 3. Numeric hex/decimal byte match.
    std::uint64_t val = 0u;
    if (R9CliOptions::parseUInt64(trimmed, val, 0xFFu) ||
        R9CliOptions::parseHex64(trimmed, val, 0xFFu)) {
        codeOut = static_cast<std::uint8_t>(val);
        isDirectOut = (codeOut >= 0x80u);
        autoWrOut = 0u;
        autoRdOut = 0u;
        labelOut = r9HexString(codeOut, 1u);
        for (std::size_t i = 0u; i < catalog.size(); ++i) {
            if (catalog[i].code == codeOut) {
                labelOut = catalog[i].label;
                isDirectOut = catalog[i].isDirect;
                autoWrOut = catalog[i].autoWrLen;
                autoRdOut = catalog[i].autoRdLen;
                matchedCatalogOut = true;
                break;
            }
        }
        return true;
    }
    return false;
}

bool resolveDefByteSpec(const std::string &spec,
                        std::uint8_t &valueOut,
                        std::string &labelOut) {
    const std::string trimmed = trimAscii(spec);
    const std::string upper = toUpperAscii(trimmed);
    const std::vector<R8I3cDefiningByteDescriptor> &defs = core::r84S10DefBytes();
    for (std::size_t i = 0u; i < defs.size(); ++i) {
        const std::string defUpper = toUpperAscii(defs[i].label);
        const std::size_t spacePos = defUpper.find(' ');
        const std::string token = (spacePos == std::string::npos) ? defUpper : defUpper.substr(0u, spacePos);
        if (upper == defUpper || upper == token) {
            valueOut = defs[i].value;
            labelOut = defs[i].label;
            return true;
        }
    }
    std::uint64_t val = 0u;
    if (R9CliOptions::parseUInt64(trimmed, val, 0xFFu) ||
        R9CliOptions::parseHex64(trimmed, val, 0xFFu)) {
        valueOut = static_cast<std::uint8_t>(val);
        labelOut = r9HexString(valueOut, 1u);
        for (std::size_t i = 0u; i < defs.size(); ++i) {
            if (defs[i].value == valueOut) {
                labelOut = defs[i].label;
                break;
            }
        }
        return true;
    }
    return false;
}

int runSubMasterCcc(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory,
                    const std::shared_ptr<R8I3cUartTransport> &uartOverride) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--list", "--direct", "--broadcast", "--addr-only"
    };
    const std::vector<std::string> keys = {
        "--capture", "--policy", "--ccc", "--def-byte", "--addr", "--data",
        "--rd-len", "--port", "--vid", "--pid", "--baud", "--timeout-ms",
        "--ack-timeout-ms", "--edit"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("master-ccc", false, false));
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              makeBaseFields("master-ccc", false, false));
    }

    if (opts.hasFlag("--list")) {
        const std::vector<R8I3cCccDescriptor> &cccs = core::r84S10CccCatalog();
        const std::vector<R8I3cDefiningByteDescriptor> &defs = core::r84S10DefBytes();
        std::vector<std::string> cccItems;
        cccItems.reserve(cccs.size());
        for (std::size_t i = 0u; i < cccs.size(); ++i) {
            cccItems.push_back(object({
                {"label", quote(cccs[i].label)},
                {"code", number(static_cast<double>(cccs[i].code))},
                {"code_hex", quote(r9HexString(cccs[i].code, 1u))},
                {"is_direct", boolean(cccs[i].isDirect)},
                {"auto_wr_len", number(static_cast<double>(cccs[i].autoWrLen))},
                {"auto_rd_len", number(static_cast<double>(cccs[i].autoRdLen))}
            }));
        }
        std::vector<std::string> defItems;
        defItems.reserve(defs.size());
        for (std::size_t i = 0u; i < defs.size(); ++i) {
            defItems.push_back(object({
                {"label", quote(defs[i].label)},
                {"value", number(static_cast<double>(defs[i].value))},
                {"value_hex", quote(r9HexString(defs[i].value, 1u))}
            }));
        }
        Fields data = makeBaseFields("master-ccc", true, false);
        data.push_back(std::make_pair(std::string("ccc_count"), number(static_cast<double>(cccs.size()))));
        data.push_back(std::make_pair(std::string("cccs"), array(cccItems)));
        data.push_back(std::make_pair(std::string("def_byte_count"), number(static_cast<double>(defs.size()))));
        data.push_back(std::make_pair(std::string("def_bytes"), array(defItems)));
        return r9EmitEnvelope(out, kCliCommand, 0, 0, std::string(), data);
    }

    if (opts.hasValue("--capture")) {
        return runOfflineCapture("master-ccc", opts.getString("--capture"), opts, out);
    }

    if (opts.hasFlag("--direct") && opts.hasFlag("--broadcast")) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "Conflicting flags: --direct and --broadcast",
                              makeBaseFields("master-ccc", false, false));
    }

    if (!opts.hasValue("--ccc")) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "Missing required option: --ccc (or pass --list / --capture)",
                              makeBaseFields("master-ccc", false, false));
    }

    std::uint8_t cccCode = 0u;
    std::string cccLabel;
    bool isDirect = false;
    std::uint8_t autoWr = 0u;
    std::uint8_t autoRd = 0u;
    bool matchedCat = false;
    const bool preferDirect = opts.hasFlag("--direct") ||
                              (!opts.hasFlag("--broadcast") && opts.hasValue("--addr"));
    if (!resolveCccSpec(opts.getString("--ccc"), preferDirect, cccCode, cccLabel,
                        isDirect, autoWr, autoRd, matchedCat)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "Unknown or invalid --ccc value: " + opts.getString("--ccc"),
                              makeBaseFields("master-ccc", false, false));
    }
    if (opts.hasFlag("--direct")) isDirect = true;
    if (opts.hasFlag("--broadcast")) isDirect = false;

    std::uint8_t addr7 = 0x7Eu;
    if (opts.hasValue("--addr")) {
        std::uint64_t a = 0u;
        if (!opts.getUInt64("--addr", a, err, 0x7Fu, true)) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                                  makeBaseFields("master-ccc", false, false));
        }
        addr7 = static_cast<std::uint8_t>(a);
    } else if (isDirect) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "Direct CCC requires --addr <7-bit-addr>",
                              makeBaseFields("master-ccc", false, false));
    }

    bool hasDefByte = false;
    std::uint8_t defByte = 0u;
    std::string defLabel;
    if (opts.hasValue("--def-byte")) {
        hasDefByte = true;
        if (!resolveDefByteSpec(opts.getString("--def-byte"), defByte, defLabel)) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                  "Invalid --def-byte value: " + opts.getString("--def-byte"),
                                  makeBaseFields("master-ccc", false, false));
        }
    }

    std::vector<std::uint8_t> extraData;
    if (opts.hasValue("--data")) {
        const std::size_t maxExtra = hasDefByte ? 30u : 31u;
        if (!parseHexBytes(opts.getString("--data"), extraData, maxExtra, err)) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                                  makeBaseFields("master-ccc", false, false));
        }
    }

    std::uint64_t rdLenVal = matchedCat ? autoRd : 0u;
    if (!opts.getUInt64("--rd-len", rdLenVal, err, 32u, false, rdLenVal)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("master-ccc", false, false));
    }
    const std::uint8_t rdLen = static_cast<std::uint8_t>(rdLenVal);

    R84S10Mode mode = R84S10Mode::SafeHardwareWrite;
    if (!parsePolicyOption(opts, mode, err)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("master-ccc", false, false));
    }

    LiveUartParams uartParams;
    if (!parseLiveUartParams(opts, uartParams, err)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("master-ccc", false, false));
    }

    // Explicit --apply gate BEFORE touching any hardware or BackendFactory!
    if (r9RequireApplyFlag(opts, "r9-i3c master-ccc", err) != 0) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("master-ccc", false, false));
    }

    LiveUartContext ctx;
    const int openRc = ctx.open(factory, uartOverride, uartParams, mode, err);
    if (openRc != 0) {
        return r9EmitEnvelope(out, kCliCommand, 3, openRc, err,
                              makeBaseFields("master-ccc", false, true));
    }

    R8I3cMasterController master(*ctx.session, R8I3cSelectionKit::makeMainWindowDefaults(), mode);
    master.setAckWaitBudget(static_cast<std::uint64_t>(uartParams.ackTimeoutMs) * 1000ULL);

    R8I3cTransactionRequest req;
    req.isI2c = false;
    req.addr7 = isDirect ? addr7 : static_cast<std::uint8_t>(0x7Eu);
    req.rdLen = rdLen;

    if (hasDefByte) {
        req.startTxMode = 9u;
        req.wrPayload.push_back(cccCode);
        req.wrPayload.push_back(defByte);
        req.wrPayload.insert(req.wrPayload.end(), extraData.begin(), extraData.end());
    } else if (opts.hasFlag("--addr-only")) {
        req.startTxMode = 7u;
        req.wrPayload.push_back(cccCode);
    } else {
        req.startTxMode = 3u;
        req.wrPayload.push_back(cccCode);
        req.wrPayload.insert(req.wrPayload.end(), extraData.begin(), extraData.end());
    }
    req.wrLen = static_cast<std::uint8_t>(req.wrPayload.size());

    const R8I3cTransactionResult txRes = master.startTransaction(req);

    Fields data = makeBaseFields("master-ccc", false, true);
    data.push_back(std::make_pair(std::string("device_path"), quote(ctx.openResult.matchedDevPath)));
    data.push_back(std::make_pair(std::string("policy"), quote(policyName(mode))));
    data.push_back(std::make_pair(std::string("ccc"), number(static_cast<double>(cccCode))));
    data.push_back(std::make_pair(std::string("ccc_hex"), quote(r9HexString(cccCode, 1u))));
    data.push_back(std::make_pair(std::string("ccc_label"), quote(cccLabel)));
    data.push_back(std::make_pair(std::string("is_direct"), boolean(isDirect)));
    data.push_back(std::make_pair(std::string("addr7"), quote(r9HexString(req.addr7, 1u))));
    data.push_back(std::make_pair(std::string("has_def_byte"), boolean(hasDefByte)));
    if (hasDefByte) {
        data.push_back(std::make_pair(std::string("def_byte_hex"), quote(r9HexString(defByte, 1u))));
        data.push_back(std::make_pair(std::string("def_byte_label"), quote(defLabel)));
    }
    data.push_back(std::make_pair(std::string("wr_len"), number(static_cast<double>(req.wrLen))));
    data.push_back(std::make_pair(std::string("rd_len"), number(static_cast<double>(req.rdLen))));
    data.push_back(std::make_pair(std::string("frame_sent"), boolean(txRes.frameSent)));
    data.push_back(std::make_pair(std::string("sent_opcode"), quote(r9HexString(txRes.sentOpcode, 1u))));
    data.push_back(std::make_pair(std::string("tx_frame_hex"),
                                  quote(formatHexBytesLower(txRes.txFrame.data(), txRes.txFrame.size()))));

    if (txRes.error != 0) {
        return r9EmitEnvelope(out, kCliCommand, 3, txRes.error,
                              "I3C master-ccc failed: " + r9ErrnoMessage(txRes.error), data);
    }
    return r9EmitEnvelope(out, kCliCommand, 0, 0, std::string(), data);
}

// ============================================================================
// Subcommand 5: slave-status (Read-Only)
// ============================================================================
int runSubSlaveStatus(const std::vector<std::string> &args,
                      std::ostream &out,
                      const BackendFactory &factory,
                      const std::shared_ptr<R8I3cUartTransport> &uartOverride) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--drain-events"};
    const std::vector<std::string> keys = {
        "--capture", "--file", "--hex", "--initial-offset", "--policy",
        "--port", "--vid", "--pid", "--baud", "--timeout-ms", "--ack-timeout-ms", "--edit"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("slave-status", false, false));
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              makeBaseFields("slave-status", false, false));
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCapture("slave-status", opts.getString("--capture"), opts, out);
    }

    std::uint64_t initOffVal = 0u;
    if (!opts.getUInt64("--initial-offset", initOffVal, err, 0xFFu, false, 0u)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("slave-status", false, false));
    }
    const std::uint8_t initialOffset = static_cast<std::uint8_t>(initOffVal);

    if (opts.hasValue("--hex") || opts.hasValue("--file")) {
        std::string hexSrc;
        if (opts.hasValue("--hex")) {
            hexSrc = opts.getString("--hex");
        } else {
            const int rc = r9ReadCaptureFileText(opts.getString("--file"), hexSrc, err);
            if (rc != 0) {
                return r9EmitEnvelope(out, kCliCommand, 3, rc, err,
                                      makeBaseFields("slave-status", true, false));
            }
        }
        std::vector<std::uint8_t> bytes;
        if (!parseHexBytes(hexSrc, bytes, 64u, err) ||
            (bytes.size() != 16u && bytes.size() != 64u)) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                  err.empty() ? "Expected 16-byte status payload or 64-byte arb frame" : err,
                                  makeBaseFields("slave-status", true, false));
        }
        std::uint8_t payload16[16];
        if (bytes.size() == 16u) {
            std::memcpy(payload16, bytes.data(), 16u);
        } else {
            std::memcpy(payload16, &bytes[11], 16u);
        }
        const R8I3cSlaveStatus st = R8I3cSlaveController::unpackStatusPayload(payload16, initialOffset);
        Fields data = makeBaseFields("slave-status", true, false);
        data.push_back(std::make_pair(std::string("status"), serializeSlaveStatus(st)));
        return r9EmitEnvelope(out, kCliCommand, 0, 0, std::string(), data);
    }

    R84S10Mode mode = R84S10Mode::SafeHardwareWrite;
    if (!parsePolicyOption(opts, mode, err)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("slave-status", false, false));
    }
    LiveUartParams uartParams;
    if (!parseLiveUartParams(opts, uartParams, err)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("slave-status", false, false));
    }

    LiveUartContext ctx;
    const int openRc = ctx.open(factory, uartOverride, uartParams, mode, err);
    if (openRc != 0) {
        return r9EmitEnvelope(out, kCliCommand, 3, openRc, err,
                              makeBaseFields("slave-status", false, true));
    }

    R8I3cSlaveController slave(*ctx.session, R8I3cSelectionKit::makeMainWindowDefaults(), mode);
    slave.setAckWaitBudget(static_cast<std::uint64_t>(uartParams.ackTimeoutMs) * 1000ULL);
    R8I3cSlaveStatus st;
    const int stRc = slave.updateSlaveStatus(&st);

    Fields data = makeBaseFields("slave-status", false, true);
    data.push_back(std::make_pair(std::string("device_path"), quote(ctx.openResult.matchedDevPath)));
    data.push_back(std::make_pair(std::string("policy"), quote(policyName(mode))));
    data.push_back(std::make_pair(std::string("status"), serializeSlaveStatus(st)));
    if (opts.hasFlag("--drain-events")) {
        (void)slave.pollReceiveStep();
        const R8I3cSlaveEventSummary ev = slave.processPendingEvents();
        data.push_back(std::make_pair(std::string("events"), serializeSlaveEvents(ev)));
    }
    if (stRc != 0) {
        return r9EmitEnvelope(out, kCliCommand, 3, stRc,
                              "I3C slave-status failed: " + r9ErrnoMessage(stRc), data);
    }
    return r9EmitEnvelope(out, kCliCommand, 0, 0, std::string(), data);
}

// ============================================================================
// Subcommand 6: slave-tx (REQUIRES --apply for live writes!)
// ============================================================================
int runSubSlaveTx(const std::vector<std::string> &args,
                  std::ostream &out,
                  const BackendFactory &factory,
                  const std::shared_ptr<R8I3cUartTransport> &uartOverride) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--hotjoin", "--disable-hotjoin", "--req-master", "--full-256"
    };
    const std::vector<std::string> keys = {
        "--capture", "--file", "--offset", "--data", "--config", "--policy",
        "--port", "--vid", "--pid", "--baud", "--timeout-ms", "--ack-timeout-ms", "--edit"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("slave-tx", false, false));
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              makeBaseFields("slave-tx", false, false));
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCapture("slave-tx", opts.getString("--capture"), opts, out);
    }
    if (opts.hasFlag("--hotjoin") && opts.hasFlag("--disable-hotjoin")) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "Conflicting flags: --hotjoin and --disable-hotjoin",
                              makeBaseFields("slave-tx", false, false));
    }

    R84S10Mode mode = R84S10Mode::SafeHardwareWrite;
    if (!parsePolicyOption(opts, mode, err)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("slave-tx", false, false));
    }

    std::uint64_t offsetVal = 0u;
    if (!opts.getUInt64("--offset", offsetVal, err, 255u, false, 0u)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("slave-tx", false, false));
    }
    const std::uint8_t offset = static_cast<std::uint8_t>(offsetVal);
    const bool full256 = opts.hasFlag("--full-256");

    std::vector<std::uint8_t> txData;
    const std::size_t maxLen = full256 ? 256u : 32u;
    if (opts.hasValue("--data")) {
        if (!parseHexBytes(opts.getString("--data"), txData, maxLen, err)) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                                  makeBaseFields("slave-tx", false, false));
        }
    } else if (opts.hasValue("--file")) {
        std::string txt;
        const int rc = r9ReadCaptureFileText(opts.getString("--file"), txt, err);
        if (rc != 0) {
            return r9EmitEnvelope(out, kCliCommand, 3, rc, err,
                                  makeBaseFields("slave-tx", false, false));
        }
        if (!parseHexBytes(txt, txData, maxLen, err)) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                                  makeBaseFields("slave-tx", false, false));
        }
    }

    if (!full256 && static_cast<std::size_t>(offset) + txData.size() > 256u) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "offset + payload length exceeds 256-byte slave TX buffer",
                              makeBaseFields("slave-tx", false, false));
    }

    std::array<std::uint8_t, 32> cfg32;
    cfg32.fill(0u);
    const bool hasCfg = opts.hasValue("--config");
    if (hasCfg) {
        std::vector<std::uint8_t> cfgBytes;
        if (!parseHexBytes(opts.getString("--config"), cfgBytes, 32u, err) || cfgBytes.size() != 32u) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                  err.empty() ? "Expected exact 32-byte --config hex payload" : err,
                                  makeBaseFields("slave-tx", false, false));
        }
        std::memcpy(cfg32.data(), cfgBytes.data(), 32u);
    }

    const bool hasAction = !txData.empty() || full256 || hasCfg ||
                           opts.hasFlag("--hotjoin") || opts.hasFlag("--disable-hotjoin") ||
                           opts.hasFlag("--req-master");
    if (!hasAction) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "slave-tx requires --data, --file, --full-256, --config, --hotjoin, or --req-master",
                              makeBaseFields("slave-tx", false, false));
    }

    LiveUartParams uartParams;
    if (!parseLiveUartParams(opts, uartParams, err)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("slave-tx", false, false));
    }

    // Explicit --apply gate BEFORE touching any hardware or BackendFactory!
    if (r9RequireApplyFlag(opts, "r9-i3c slave-tx", err) != 0) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("slave-tx", false, false));
    }

    LiveUartContext ctx;
    const int openRc = ctx.open(factory, uartOverride, uartParams, mode, err);
    if (openRc != 0) {
        return r9EmitEnvelope(out, kCliCommand, 3, openRc, err,
                              makeBaseFields("slave-tx", false, true));
    }

    R8I3cSlaveController slave(*ctx.session, R8I3cSelectionKit::makeMainWindowDefaults(), mode);
    slave.setAckWaitBudget(static_cast<std::uint64_t>(uartParams.ackTimeoutMs) * 1000ULL);

    Fields data = makeBaseFields("slave-tx", false, true);
    data.push_back(std::make_pair(std::string("device_path"), quote(ctx.openResult.matchedDevPath)));
    data.push_back(std::make_pair(std::string("policy"), quote(policyName(mode))));

    int opRc = 0;
    if (hasCfg) {
        opRc = slave.updateConfig(cfg32);
        data.push_back(std::make_pair(std::string("config_updated"), boolean(opRc == 0)));
    }
    if (opRc == 0 && (opts.hasFlag("--hotjoin") || opts.hasFlag("--disable-hotjoin"))) {
        const bool en = opts.hasFlag("--hotjoin");
        opRc = slave.doHotJoin(en);
        data.push_back(std::make_pair(std::string("hotjoin_enabled"), boolean(en)));
    }
    if (opRc == 0 && opts.hasFlag("--req-master")) {
        opRc = slave.requestMastership();
        data.push_back(std::make_pair(std::string("mastership_requested"), boolean(opRc == 0)));
    }
    if (opRc == 0 && full256) {
        std::array<std::uint8_t, 256> buf256;
        buf256.fill(0u);
        if (!txData.empty()) {
            std::memcpy(buf256.data(), txData.data(), txData.size());
        }
        opRc = slave.writeFullTxBuffer256(buf256);
        data.push_back(std::make_pair(std::string("full_256"), boolean(true)));
        data.push_back(std::make_pair(std::string("bytes_written"), number(256.0)));
    } else if (opRc == 0 && !txData.empty()) {
        const R8I3cSlaveTxResult txRes = slave.setTxBuffer(offset, txData.data(), txData.size());
        opRc = txRes.error;
        data.push_back(std::make_pair(std::string("offset"), number(static_cast<double>(offset))));
        data.push_back(std::make_pair(std::string("offset_hex"), quote(r9HexString(offset, 1u))));
        data.push_back(std::make_pair(std::string("length"), number(static_cast<double>(txData.size()))));
        data.push_back(std::make_pair(std::string("tx_opcode"), quote(r9HexString(txRes.txFrame[4], 1u))));
        data.push_back(std::make_pair(std::string("tx_first_payload_byte"), quote(r9HexString(txRes.txFrame[11], 1u))));
        data.push_back(std::make_pair(std::string("tx_frame_hex"),
                                      quote(formatHexBytesLower(txRes.txFrame.data(), txRes.txFrame.size()))));
        data.push_back(std::make_pair(std::string("legacy_tx_payload_misdirected_witnessed"),
                                      boolean(txRes.legacyTxPayloadMisdirectedWitnessed)));
    }

    if (opRc != 0) {
        return r9EmitEnvelope(out, kCliCommand, 3, opRc,
                              "I3C slave-tx failed: " + r9ErrnoMessage(opRc), data);
    }
    return r9EmitEnvelope(out, kCliCommand, 0, 0, std::string(), data);
}

// ============================================================================
// Subcommand 7: slave-rx (Read-Only)
// ============================================================================
const char *rxFrameKindName(R8I3cRxFrameKind k) {
    switch (k) {
    case R8I3cRxFrameKind::ArbBinary: return "arb";
    case R8I3cRxFrameKind::MesAscii: return "mes";
    case R8I3cRxFrameKind::Unknown: return "unknown";
    }
    return "unknown";
}

int runSubSlaveRx(const std::vector<std::string> &args,
                  std::ostream &out,
                  const BackendFactory &factory,
                  const std::shared_ptr<R8I3cUartTransport> &uartOverride) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--full-256", "--poll-events"};
    const std::vector<std::string> keys = {
        "--capture", "--file", "--frame-hex", "--offset", "--len", "--policy",
        "--port", "--vid", "--pid", "--baud", "--timeout-ms", "--ack-timeout-ms", "--edit"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("slave-rx", false, false));
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              makeBaseFields("slave-rx", false, false));
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCapture("slave-rx", opts.getString("--capture"), opts, out);
    }

    // Offline 64-byte Dongle->Host RX frame decoder (validates S10-B6 bounded "mes" & "arb" decode).
    if (opts.hasValue("--frame-hex") || opts.hasValue("--file")) {
        std::string hexSrc;
        if (opts.hasValue("--frame-hex")) {
            hexSrc = opts.getString("--frame-hex");
        } else {
            const int rc = r9ReadCaptureFileText(opts.getString("--file"), hexSrc, err);
            if (rc != 0) {
                return r9EmitEnvelope(out, kCliCommand, 3, rc, err,
                                      makeBaseFields("slave-rx", true, false));
            }
        }
        std::vector<std::uint8_t> bytes;
        if (!parseHexBytes(hexSrc, bytes, 64u, err) || bytes.size() < 4u) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                  err.empty() ? "Expected 4..64 bytes for --frame-hex" : err,
                                  makeBaseFields("slave-rx", true, false));
        }
        R8I3cFrame64 frame;
        frame.fill(0u);
        std::memcpy(frame.data(), bytes.data(), bytes.size());
        const R8I3cDecodedRxFrame decoded = core::decodeRxFrame(frame);

        Fields data = makeBaseFields("slave-rx", true, false);
        data.push_back(std::make_pair(std::string("frame_kind"), quote(rxFrameKindName(decoded.kind))));
        data.push_back(std::make_pair(std::string("opcode"), quote(r9HexString(decoded.opcode, 1u))));
        data.push_back(std::make_pair(std::string("wr_len"), number(static_cast<double>(decoded.wrLen))));
        data.push_back(std::make_pair(std::string("rd_len"), number(static_cast<double>(decoded.rdLen))));
        data.push_back(std::make_pair(std::string("addr_or_cmd"), quote(r9HexString(decoded.addrOrCmd, 1u))));
        data.push_back(std::make_pair(std::string("payload_bytes"), jsonByteArray(decoded.payload)));
        data.push_back(std::make_pair(std::string("payload_hex"), quote(formatHexBytesLower(decoded.payload))));
        data.push_back(std::make_pair(std::string("ascii_message"), quote(decoded.asciiMessage)));
        data.push_back(std::make_pair(std::string("legacy_mesg_overflow_risk_witnessed"),
                                      boolean(decoded.legacyMesgOverflowRiskWitnessed)));
        return r9EmitEnvelope(out, kCliCommand, 0, 0, std::string(), data);
    }

    R84S10Mode mode = R84S10Mode::SafeHardwareWrite;
    if (!parsePolicyOption(opts, mode, err)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("slave-rx", false, false));
    }
    const bool full256 = opts.hasFlag("--full-256");
    std::uint64_t offsetVal = 0u;
    std::uint64_t lenVal = 32u;
    if (!opts.getUInt64("--offset", offsetVal, err, 255u, false, 0u) ||
        !opts.getUInt64("--len", lenVal, err, 32u, false, 32u)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("slave-rx", false, false));
    }
    if (!full256 && (lenVal == 0u || offsetVal + lenVal > 256u)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "Invalid --offset/--len range for 256-byte slave RX buffer",
                              makeBaseFields("slave-rx", false, false));
    }

    LiveUartParams uartParams;
    if (!parseLiveUartParams(opts, uartParams, err)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("slave-rx", false, false));
    }

    LiveUartContext ctx;
    const int openRc = ctx.open(factory, uartOverride, uartParams, mode, err);
    if (openRc != 0) {
        return r9EmitEnvelope(out, kCliCommand, 3, openRc, err,
                              makeBaseFields("slave-rx", false, true));
    }

    R8I3cSlaveController slave(*ctx.session, R8I3cSelectionKit::makeMainWindowDefaults(), mode);
    slave.setAckWaitBudget(static_cast<std::uint64_t>(uartParams.ackTimeoutMs) * 1000ULL);

    Fields data = makeBaseFields("slave-rx", false, true);
    data.push_back(std::make_pair(std::string("device_path"), quote(ctx.openResult.matchedDevPath)));
    data.push_back(std::make_pair(std::string("policy"), quote(policyName(mode))));

    int opRc = 0;
    std::vector<std::uint8_t> rxBytes;
    if (full256) {
        std::array<std::uint8_t, 256> buf256;
        opRc = slave.readFullRxBuffer256(buf256);
        if (opRc == 0) {
            rxBytes.assign(buf256.begin(), buf256.end());
        }
        data.push_back(std::make_pair(std::string("offset"), number(0.0)));
        data.push_back(std::make_pair(std::string("length"), number(256.0)));
    } else {
        std::uint8_t chunk[32];
        std::memset(chunk, 0, sizeof(chunk));
        opRc = slave.getRxBuffer(static_cast<std::uint8_t>(offsetVal),
                                 static_cast<std::size_t>(lenVal),
                                 chunk);
        if (opRc == 0) {
            rxBytes.assign(chunk, chunk + static_cast<std::size_t>(lenVal));
        }
        data.push_back(std::make_pair(std::string("offset"), number(static_cast<double>(offsetVal))));
        data.push_back(std::make_pair(std::string("length"), number(static_cast<double>(lenVal))));
    }

    data.push_back(std::make_pair(std::string("rx_bytes"), jsonByteArray(rxBytes)));
    data.push_back(std::make_pair(std::string("rx_hex"), quote(formatHexBytesLower(rxBytes))));

    if (opts.hasFlag("--poll-events")) {
        (void)slave.pollReceiveStep();
        const R8I3cSlaveEventSummary ev = slave.processPendingEvents();
        data.push_back(std::make_pair(std::string("events"), serializeSlaveEvents(ev)));
    }

    if (opRc != 0) {
        return r9EmitEnvelope(out, kCliCommand, 3, opRc,
                              "I3C slave-rx failed: " + r9ErrnoMessage(opRc), data);
    }
    return r9EmitEnvelope(out, kCliCommand, 0, 0, std::string(), data);
}

// ============================================================================
// Subcommand 8: grid (R8I3cRegisterGrid + CSV/Hex Import + Formula Evaluator)
// ============================================================================

struct GridFormulaRecord {
    std::size_t row;
    std::size_t col;
    std::string formula;
    std::int64_t value;
    std::string hex;
};

bool parseCellCoord(const std::string &token,
                    std::size_t rows,
                    std::size_t cols,
                    std::size_t &rowOut,
                    std::size_t &colOut) {
    const std::string t = toUpperAscii(trimAscii(token));
    if (t.size() < 2u) return false;

    // R<row>C<col> (0-based, matches R8I3cRegisterGrid hex headers)
    if (t[0] == 'R') {
        const std::size_t cPos = t.find('C', 1u);
        if (cPos != std::string::npos && cPos > 1u && cPos + 1u < t.size()) {
            std::uint64_t r = 0u;
            std::uint64_t c = 0u;
            if (R9CliOptions::parseUInt64(t.substr(1u, cPos - 1u), r, rows) &&
                R9CliOptions::parseUInt64(t.substr(cPos + 1u), c, cols) &&
                r < rows && c < cols) {
                rowOut = static_cast<std::size_t>(r);
                colOut = static_cast<std::size_t>(c);
                return true;
            }
        }
    }

    // A1-style: single letter A..Z (0-based col) + 1-based decimal row
    if (t[0] >= 'A' && t[0] <= 'Z') {
        const std::size_t col = static_cast<std::size_t>(t[0] - 'A');
        std::uint64_t row1 = 0u;
        if (R9CliOptions::parseUInt64(t.substr(1u), row1, rows) &&
            row1 >= 1u && (row1 - 1u) < rows && col < cols) {
            rowOut = static_cast<std::size_t>(row1 - 1u);
            colOut = col;
            return true;
        }
    }
    return false;
}

std::uint32_t maxCellValueForMode(R8I3cGridViewMode vm) {
    switch (vm) {
    case R8I3cGridViewMode::Byte: return 0xFFu;
    case R8I3cGridViewMode::Word: return 0xFFFFu;
    case R8I3cGridViewMode::Dword: return 0xFFFFFFFFu;
    }
    return 0xFFu;
}

class GridFormulaEvaluator {
public:
    GridFormulaEvaluator(const R8I3cRegisterGrid &grid,
                         const std::map<std::pair<std::size_t, std::size_t>, std::string> &formulas)
        : grid_(grid), formulas_(formulas) {}

    bool evaluate(const std::string &expr,
                  std::int64_t &out,
                  std::string &errorOut,
                  unsigned depth = 0u) {
        std::set<std::pair<std::size_t, std::size_t>> visiting;
        return evaluateImpl(expr, out, errorOut, depth, visiting);
    }

    bool evaluateCell(std::size_t row,
                      std::size_t col,
                      std::int64_t &out,
                      std::string &errorOut,
                      unsigned depth,
                      std::set<std::pair<std::size_t, std::size_t>> &visiting) {
        if (row >= grid_.rows() || col >= grid_.cols()) {
            errorOut = "Cell reference out of range";
            return false;
        }
        const std::pair<std::size_t, std::size_t> key(row, col);
        const auto fit = formulas_.find(key);
        if (fit != formulas_.end()) {
            if (visiting.count(key) != 0u) {
                errorOut = "Circular formula reference detected";
                return false;
            }
            if (depth >= 16u) {
                errorOut = "Formula recursion depth limit exceeded";
                return false;
            }
            visiting.insert(key);
            const bool ok = evaluateImpl(fit->second, out, errorOut, depth + 1u, visiting);
            visiting.erase(key);
            return ok;
        }
        std::uint64_t val = 0u;
        if (!R9CliOptions::parseHex64(grid_.cellText(row, col), val, 0xFFFFFFFFULL)) {
            errorOut = "Invalid grid cell hex value";
            return false;
        }
        out = static_cast<std::int64_t>(val);
        return true;
    }

private:
    struct Parser {
        GridFormulaEvaluator &eval;
        const std::string &src;
        std::size_t pos;
        unsigned depth;
        std::set<std::pair<std::size_t, std::size_t>> &visiting;
        std::string error;

        Parser(GridFormulaEvaluator &e,
               const std::string &s,
               unsigned d,
               std::set<std::pair<std::size_t, std::size_t>> &v)
            : eval(e), src(s), pos(0u), depth(d), visiting(v) {}

        void skipWs() {
            while (pos < src.size() &&
                   (src[pos] == ' ' || src[pos] == '\t' || src[pos] == '\r' || src[pos] == '\n')) {
                ++pos;
            }
        }

        char peek() {
            skipWs();
            return pos < src.size() ? src[pos] : '\0';
        }

        bool parseExpr(std::int64_t &out) { return parseAddSub(out); }

        static bool checkedAdd(std::int64_t a, std::int64_t b, std::int64_t &out) {
            if ((b > 0 && a > std::numeric_limits<std::int64_t>::max() - b) ||
                (b < 0 && a < std::numeric_limits<std::int64_t>::min() - b)) {
                return false;
            }
            out = a + b;
            return true;
        }

        static bool checkedSub(std::int64_t a, std::int64_t b, std::int64_t &out) {
            if ((b < 0 && a > std::numeric_limits<std::int64_t>::max() + b) ||
                (b > 0 && a < std::numeric_limits<std::int64_t>::min() + b)) {
                return false;
            }
            out = a - b;
            return true;
        }

        static bool checkedMul(std::int64_t a, std::int64_t b, std::int64_t &out) {
            if (a == 0 || b == 0) {
                out = 0;
                return true;
            }
            if ((a == -1 && b == std::numeric_limits<std::int64_t>::min()) ||
                (b == -1 && a == std::numeric_limits<std::int64_t>::min())) {
                return false;
            }
            if (a > 0) {
                if (b > 0) {
                    if (a > std::numeric_limits<std::int64_t>::max() / b) return false;
                } else {
                    if (b < std::numeric_limits<std::int64_t>::min() / a) return false;
                }
            } else {
                if (b > 0) {
                    if (a < std::numeric_limits<std::int64_t>::min() / b) return false;
                } else {
                    if (b < std::numeric_limits<std::int64_t>::max() / a) return false;
                }
            }
            out = a * b;
            return true;
        }

        bool parseAddSub(std::int64_t &out) {
            if (!parseMulDiv(out)) return false;
            for (;;) {
                const char c = peek();
                if (c != '+' && c != '-') break;
                ++pos;
                std::int64_t rhs = 0;
                if (!parseMulDiv(rhs)) return false;
                const bool ok = (c == '+') ? checkedAdd(out, rhs, out) : checkedSub(out, rhs, out);
                if (!ok) {
                    error = "Integer overflow in formula";
                    return false;
                }
            }
            return true;
        }

        bool parseMulDiv(std::int64_t &out) {
            if (!parseUnary(out)) return false;
            for (;;) {
                const char c = peek();
                if (c != '*' && c != '/' && c != '%') break;
                ++pos;
                std::int64_t rhs = 0;
                if (!parseUnary(rhs)) return false;
                if (c == '*') {
                    if (!checkedMul(out, rhs, out)) {
                        error = "Integer overflow in formula";
                        return false;
                    }
                } else {
                    if (rhs == 0) {
                        error = "Division or modulo by zero in formula";
                        return false;
                    }
                    if (out == std::numeric_limits<std::int64_t>::min() && rhs == -1) {
                        error = "Integer overflow in formula";
                        return false;
                    }
                    if (c == '/') out /= rhs;
                    else out %= rhs;
                }
            }
            return true;
        }

        bool parseUnary(std::int64_t &out) {
            const char c = peek();
            if (c == '+') {
                ++pos;
                return parseUnary(out);
            }
            if (c == '-') {
                ++pos;
                if (!parseUnary(out)) return false;
                if (out == std::numeric_limits<std::int64_t>::min()) {
                    error = "Integer overflow in formula";
                    return false;
                }
                out = -out;
                return true;
            }
            if (c == '~') {
                ++pos;
                if (!parseUnary(out)) return false;
                out = ~out;
                return true;
            }
            return parsePrimary(out);
        }

        bool collectRangeValues(const std::string &startTok,
                                const std::string &endTok,
                                std::vector<std::int64_t> &vals) {
            std::size_t r1 = 0u, c1 = 0u, r2 = 0u, c2 = 0u;
            if (!parseCellCoord(startTok, eval.grid_.rows(), eval.grid_.cols(), r1, c1) ||
                !parseCellCoord(endTok, eval.grid_.rows(), eval.grid_.cols(), r2, c2)) {
                error = "Invalid cell range: " + startTok + ":" + endTok;
                return false;
            }
            const std::size_t rMin = std::min(r1, r2);
            const std::size_t rMax = std::max(r1, r2);
            const std::size_t cMin = std::min(c1, c2);
            const std::size_t cMax = std::max(c1, c2);
            for (std::size_t r = rMin; r <= rMax; ++r) {
                for (std::size_t c = cMin; c <= cMax; ++c) {
                    std::int64_t v = 0;
                    if (!eval.evaluateCell(r, c, v, error, depth, visiting)) return false;
                    vals.push_back(v);
                }
            }
            return true;
        }

        bool parseFunctionCall(const std::string &funcUpper, std::int64_t &out) {
            if (peek() != '(') {
                error = "Expected '(' after function " + funcUpper;
                return false;
            }
            ++pos;
            std::vector<std::int64_t> vals;
            if (peek() != ')') {
                for (;;) {
                    skipWs();
                    // Check if next token is a cell range like A1:D1 or R0C0:R0C3
                    const std::size_t saved = pos;
                    std::size_t tokEnd = pos;
                    while (tokEnd < src.size() &&
                           std::isalnum(static_cast<unsigned char>(src[tokEnd]))) {
                        ++tokEnd;
                    }
                    std::size_t afterTok = tokEnd;
                    while (afterTok < src.size() && src[afterTok] == ' ') ++afterTok;
                    if (tokEnd > pos && afterTok < src.size() && src[afterTok] == ':') {
                        const std::string leftTok = src.substr(pos, tokEnd - pos);
                        std::size_t rhsStart = afterTok + 1u;
                        while (rhsStart < src.size() && src[rhsStart] == ' ') ++rhsStart;
                        std::size_t rhsEnd = rhsStart;
                        while (rhsEnd < src.size() &&
                               std::isalnum(static_cast<unsigned char>(src[rhsEnd]))) {
                            ++rhsEnd;
                        }
                        const std::string rightTok = src.substr(rhsStart, rhsEnd - rhsStart);
                        pos = rhsEnd;
                        if (!collectRangeValues(leftTok, rightTok, vals)) return false;
                    } else {
                        pos = saved;
                        std::int64_t argVal = 0;
                        if (!parseExpr(argVal)) return false;
                        vals.push_back(argVal);
                    }
                    const char sep = peek();
                    if (sep == ',') {
                        ++pos;
                        continue;
                    }
                    break;
                }
            }
            if (peek() != ')') {
                error = "Expected ')' closing function " + funcUpper;
                return false;
            }
            ++pos;

            if (funcUpper == "COUNT") {
                out = static_cast<std::int64_t>(vals.size());
                return true;
            }
            if (vals.empty()) {
                error = "Function " + funcUpper + " requires at least one argument";
                return false;
            }
            if (funcUpper == "SUM") {
                std::int64_t acc = 0;
                for (std::size_t i = 0u; i < vals.size(); ++i) {
                    if (!checkedAdd(acc, vals[i], acc)) {
                        error = "Integer overflow in SUM";
                        return false;
                    }
                }
                out = acc;
                return true;
            }
            if (funcUpper == "AVG") {
                std::int64_t acc = 0;
                for (std::size_t i = 0u; i < vals.size(); ++i) {
                    if (!checkedAdd(acc, vals[i], acc)) {
                        error = "Integer overflow in AVG";
                        return false;
                    }
                }
                out = acc / static_cast<std::int64_t>(vals.size());
                return true;
            }
            if (funcUpper == "MIN") {
                std::int64_t m = vals[0];
                for (std::size_t i = 1u; i < vals.size(); ++i) {
                    if (vals[i] < m) m = vals[i];
                }
                out = m;
                return true;
            }
            if (funcUpper == "MAX") {
                std::int64_t m = vals[0];
                for (std::size_t i = 1u; i < vals.size(); ++i) {
                    if (vals[i] > m) m = vals[i];
                }
                out = m;
                return true;
            }
            if (funcUpper == "XOR") {
                std::int64_t acc = 0;
                for (std::size_t i = 0u; i < vals.size(); ++i) acc ^= vals[i];
                out = acc;
                return true;
            }
            if (funcUpper == "AND") {
                std::int64_t acc = vals[0];
                for (std::size_t i = 1u; i < vals.size(); ++i) acc &= vals[i];
                out = acc;
                return true;
            }
            if (funcUpper == "OR") {
                std::int64_t acc = 0;
                for (std::size_t i = 0u; i < vals.size(); ++i) acc |= vals[i];
                out = acc;
                return true;
            }
            error = "Unsupported formula function: " + funcUpper;
            return false;
        }

        bool parsePrimary(std::int64_t &out) {
            const char c = peek();
            if (c == '(') {
                ++pos;
                if (!parseExpr(out)) return false;
                if (peek() != ')') {
                    error = "Missing closing ')' in formula";
                    return false;
                }
                ++pos;
                return true;
            }

            if (std::isdigit(static_cast<unsigned char>(c))) {
                const std::size_t start = pos;
                while (pos < src.size() &&
                       (std::isalnum(static_cast<unsigned char>(src[pos])) || src[pos] == 'x' || src[pos] == 'X')) {
                    ++pos;
                }
                const std::string numTok = src.substr(start, pos - start);
                std::uint64_t uval = 0u;
                if (!R9CliOptions::parseUInt64(numTok, uval, 0x7FFFFFFFFFFFFFFFULL)) {
                    error = "Invalid numeric literal in formula: " + numTok;
                    return false;
                }
                out = static_cast<std::int64_t>(uval);
                return true;
            }

            if (std::isalpha(static_cast<unsigned char>(c))) {
                const std::size_t start = pos;
                while (pos < src.size() &&
                       (std::isalnum(static_cast<unsigned char>(src[pos])) || src[pos] == '_')) {
                    ++pos;
                }
                const std::string ident = src.substr(start, pos - start);
                const std::string upper = toUpperAscii(ident);
                if (peek() == '(') {
                    return parseFunctionCall(upper, out);
                }
                std::size_t r = 0u, col = 0u;
                if (parseCellCoord(upper, eval.grid_.rows(), eval.grid_.cols(), r, col)) {
                    return eval.evaluateCell(r, col, out, error, depth, visiting);
                }
                error = "Unknown identifier or out-of-range cell in formula: " + ident;
                return false;
            }

            error = "Unexpected token in formula";
            return false;
        }
    };

    bool evaluateImpl(const std::string &rawExpr,
                      std::int64_t &out,
                      std::string &errorOut,
                      unsigned depth,
                      std::set<std::pair<std::size_t, std::size_t>> &visiting) {
        std::string expr = trimAscii(rawExpr);
        if (!expr.empty() && expr[0] == '=') expr = trimAscii(expr.substr(1u));
        if (expr.empty()) {
            errorOut = "Empty formula expression";
            return false;
        }
        if (depth > 16u) {
            errorOut = "Formula recursion depth limit exceeded";
            return false;
        }
        Parser parser(*this, expr, depth, visiting);
        if (!parser.parseExpr(out)) {
            errorOut = parser.error;
            return false;
        }
        if (parser.peek() != '\0') {
            errorOut = "Unexpected trailing characters in formula";
            return false;
        }
        return true;
    }

    const R8I3cRegisterGrid &grid_;
    const std::map<std::pair<std::size_t, std::size_t>, std::string> &formulas_;
};

std::string formatGridCellHex(std::uint32_t value) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%X", static_cast<unsigned>(value));
    return std::string(buf);
}

bool splitCsvRow(const std::string &line,
                 std::vector<std::string> &cellsOut,
                 std::string &errorOut) {
    cellsOut.clear();
    errorOut.clear();
    std::string cur;
    bool inQuotes = false;
    int parenDepth = 0;
    for (std::size_t i = 0u; i < line.size(); ++i) {
        const char ch = line[i];
        if (ch == '"') {
            if (inQuotes && i + 1u < line.size() && line[i + 1u] == '"') {
                cur.push_back('"');
                ++i;
            } else {
                inQuotes = !inQuotes;
            }
            continue;
        }
        if (!inQuotes) {
            if (ch == '(') ++parenDepth;
            else if (ch == ')' && parenDepth > 0) --parenDepth;
            else if (ch == ',' && parenDepth == 0) {
                cellsOut.push_back(trimAscii(cur));
                cur.clear();
                continue;
            }
        }
        cur.push_back(ch);
    }
    if (inQuotes) {
        errorOut = "Unterminated quoted string in CSV row";
        return false;
    }
    cellsOut.push_back(trimAscii(cur));
    return true;
}

int runSubGrid(const std::vector<std::string> &args, std::ostream &out) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json"};
    const std::vector<std::string> keys = {
        "--capture", "--file", "--hex", "--size", "--view", "--title",
        "--set", "--formula", "--font-height", "--completions-col", "--edit"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("grid", true, false));
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              makeBaseFields("grid", true, false));
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCapture("grid", opts.getString("--capture"), opts, out);
    }

    std::uint64_t bufSize = 64u;
    if (!opts.getUInt64("--size", bufSize, err, 256u, false, 64u)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("grid", true, false));
    }
    if (bufSize != 64u && bufSize != 256u) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "Invalid --size (expected 64 or 256)",
                              makeBaseFields("grid", true, false));
    }

    R8I3cGridViewMode viewMode = R8I3cGridViewMode::Byte;
    std::string viewStr = "byte";
    if (opts.hasValue("--view")) {
        viewStr = toLowerAscii(trimAscii(opts.getString("--view")));
        if (viewStr == "byte") viewMode = R8I3cGridViewMode::Byte;
        else if (viewStr == "word") viewMode = R8I3cGridViewMode::Word;
        else if (viewStr == "dword") viewMode = R8I3cGridViewMode::Dword;
        else {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                  "Invalid --view (expected byte|word|dword): " + viewStr,
                                  makeBaseFields("grid", true, false));
        }
    }

    std::uint64_t fontHeight = 14u;
    if (!opts.getUInt64("--font-height", fontHeight, err, 128u, false, 14u) || fontHeight == 0u) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              err.empty() ? "Invalid --font-height" : err,
                              makeBaseFields("grid", true, false));
    }

    const std::string title = opts.hasValue("--title")
                                  ? opts.getString("--title")
                                  : (bufSize == 64u ? std::string("Wr Payload") : std::string("TX Buffer"));
    R8I3cRegisterGrid grid(static_cast<std::size_t>(bufSize), viewMode, title);
    std::map<std::pair<std::size_t, std::size_t>, std::string> pendingFormulas;

    if (opts.hasValue("--hex")) {
        std::vector<std::uint8_t> raw;
        if (!parseHexBytes(opts.getString("--hex"), raw, static_cast<std::size_t>(bufSize), err)) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                                  makeBaseFields("grid", true, false));
        }
        const int lrc = grid.loadBytes(raw.empty() ? nullptr : raw.data(), raw.size());
        if (lrc != 0) {
            return r9EmitEnvelope(out, kCliCommand, 3, lrc, "Grid loadBytes failed",
                                  makeBaseFields("grid", true, false));
        }
    }

    if (opts.hasValue("--file")) {
        std::string fileText;
        const int frc = r9ReadCaptureFileText(opts.getString("--file"), fileText, err);
        if (frc != 0) {
            return r9EmitEnvelope(out, kCliCommand, 3, frc, err,
                                  makeBaseFields("grid", true, false));
        }
        std::istringstream iss(fileText);
        std::string line;
        std::size_t r = 0u;
        while (std::getline(iss, line)) {
            const std::string trimmedLine = trimAscii(line);
            if (trimmedLine.empty() || trimmedLine[0] == '#') continue;
            if (r >= grid.rows()) {
                return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                      "CSV file has more rows than grid capacity",
                                      makeBaseFields("grid", true, false));
            }
            std::vector<std::string> rowCells;
            if (!splitCsvRow(trimmedLine, rowCells, err)) {
                return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                                      makeBaseFields("grid", true, false));
            }
            for (std::size_t c = 0u; c < rowCells.size(); ++c) {
                const std::string &cellTok = rowCells[c];
                if (!cellTok.empty()) {
                    if (c >= grid.cols()) {
                        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                              "CSV row has more columns than grid capacity",
                                              makeBaseFields("grid", true, false));
                    }
                    if (cellTok[0] == '=') {
                        pendingFormulas[std::make_pair(r, c)] = cellTok;
                    } else {
                        const int src = grid.setCellText(r, c, cellTok);
                        if (src != 0) {
                            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                                  "Invalid hex cell '" + cellTok + "' at (" +
                                                  std::to_string(r) + "," + std::to_string(c) + ")",
                                                  makeBaseFields("grid", true, false));
                        }
                    }
                }
            }
            ++r;
        }
    }

    if (opts.hasValue("--set")) {
        const std::string setStr = trimAscii(opts.getString("--set"));
        std::size_t pos = 0u;
        while (pos < setStr.size()) {
            const std::size_t semi = setStr.find(';', pos);
            const std::string item = trimAscii(
                (semi == std::string::npos) ? setStr.substr(pos) : setStr.substr(pos, semi - pos));
            pos = (semi == std::string::npos) ? setStr.size() : (semi + 1u);
            if (item.empty()) continue;

            const std::size_t eq = item.find('=');
            if (eq == std::string::npos || eq == 0u || eq + 1u >= item.size()) {
                return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                      "Invalid --set entry (expected r,c=VAL or A1=VAL): " + item,
                                      makeBaseFields("grid", true, false));
            }
            const std::string lhs = trimAscii(item.substr(0u, eq));
            const std::string rhs = trimAscii(item.substr(eq + 1u));
            std::size_t r = 0u, c = 0u;
            const std::size_t comma = lhs.find(',');
            bool coordOk = false;
            if (comma != std::string::npos) {
                std::uint64_t rv = 0u, cv = 0u;
                if (R9CliOptions::parseUInt64(lhs.substr(0u, comma), rv, grid.rows()) &&
                    R9CliOptions::parseUInt64(lhs.substr(comma + 1u), cv, grid.cols()) &&
                    rv < grid.rows() && cv < grid.cols()) {
                    r = static_cast<std::size_t>(rv);
                    c = static_cast<std::size_t>(cv);
                    coordOk = true;
                }
            } else {
                coordOk = parseCellCoord(lhs, grid.rows(), grid.cols(), r, c);
            }
            if (!coordOk) {
                return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                      "Invalid grid coordinate in --set: " + lhs,
                                      makeBaseFields("grid", true, false));
            }
            if (!rhs.empty() && rhs[0] == '=') {
                pendingFormulas[std::make_pair(r, c)] = rhs;
            } else {
                const int src = grid.setCellText(r, c, rhs);
                if (src != 0) {
                    return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                          "Invalid hex value in --set: " + rhs,
                                          makeBaseFields("grid", true, false));
                }
            }
        }
    }

    // Evaluate all pending cell formulas and commit evaluated hex values into R8I3cRegisterGrid.
    std::vector<GridFormulaRecord> evaluatedRecords;
    if (!pendingFormulas.empty()) {
        GridFormulaEvaluator evaluator(grid, pendingFormulas);
        const std::uint32_t maxVal = maxCellValueForMode(grid.viewMode());
        for (std::map<std::pair<std::size_t, std::size_t>, std::string>::const_iterator it =
                 pendingFormulas.begin();
             it != pendingFormulas.end(); ++it) {
            std::int64_t val = 0;
            if (!evaluator.evaluate(it->second, val, err)) {
                return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                                      makeBaseFields("grid", true, false));
            }
            if (val < 0 || static_cast<std::uint64_t>(val) > static_cast<std::uint64_t>(maxVal)) {
                return r9EmitEnvelope(out, kCliCommand, 2, -ERANGE,
                                      "Evaluated formula result out of cell range: " + std::to_string(val),
                                      makeBaseFields("grid", true, false));
            }
            const std::string hexStr = formatGridCellHex(static_cast<std::uint32_t>(val));
            const int src = grid.setCellText(it->first.first, it->first.second, hexStr);
            if (src != 0) {
                return r9EmitEnvelope(out, kCliCommand, 3, src, "Failed to store evaluated cell value",
                                      makeBaseFields("grid", true, false));
            }
            GridFormulaRecord rec;
            rec.row = it->first.first;
            rec.col = it->first.second;
            rec.formula = it->second;
            rec.value = val;
            rec.hex = hexStr;
            evaluatedRecords.push_back(rec);
        }
    }

    bool hasStandaloneFormula = false;
    std::int64_t standaloneValue = 0;
    std::string standaloneExpr;
    if (opts.hasValue("--formula")) {
        hasStandaloneFormula = true;
        standaloneExpr = opts.getString("--formula");
        const std::map<std::pair<std::size_t, std::size_t>, std::string> emptyFormulas;
        GridFormulaEvaluator evaluator(grid, emptyFormulas);
        if (!evaluator.evaluate(standaloneExpr, standaloneValue, err)) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                                  makeBaseFields("grid", true, false));
        }
    }

    // Build rows JSON & CSV string.
    std::vector<std::string> rowArrays;
    rowArrays.reserve(grid.rows());
    std::ostringstream csvOut;
    for (std::size_t r = 0u; r < grid.rows(); ++r) {
        std::vector<std::string> rowCells;
        rowCells.reserve(grid.cols());
        for (std::size_t c = 0u; c < grid.cols(); ++c) {
            const std::string cell = grid.cellText(r, c);
            rowCells.push_back(quote(cell));
            if (c > 0u) csvOut << ',';
            csvOut << cell;
        }
        csvOut << '\n';
        rowArrays.push_back(array(rowCells));
    }

    std::vector<std::string> evalItems;
    evalItems.reserve(evaluatedRecords.size());
    for (std::size_t i = 0u; i < evaluatedRecords.size(); ++i) {
        evalItems.push_back(object({
            {"row", number(static_cast<double>(evaluatedRecords[i].row))},
            {"col", number(static_cast<double>(evaluatedRecords[i].col))},
            {"formula", quote(evaluatedRecords[i].formula)},
            {"value", number(static_cast<double>(evaluatedRecords[i].value))},
            {"hex", quote(evaluatedRecords[i].hex)}
        }));
    }

    const std::vector<std::uint8_t> dumped = grid.dumpBytes();
    const R8I3cSpreadSheetItemData alignRole = grid.itemData(0u, 0u, 7);
    const R8I3cSpreadSheetItemData colorRole = grid.itemData(0u, 0u, 9);

    Fields data = makeBaseFields("grid", true, false);
    data.push_back(std::make_pair(std::string("title"), quote(grid.title())));
    data.push_back(std::make_pair(std::string("buffer_bytes"), number(static_cast<double>(grid.bufferBytes()))));
    data.push_back(std::make_pair(std::string("view_mode"), quote(viewStr)));
    data.push_back(std::make_pair(std::string("dimensions"),
                                  quote(std::to_string(grid.rows()) + "x" + std::to_string(grid.cols()))));
    data.push_back(std::make_pair(std::string("rows_count"), number(static_cast<double>(grid.rows()))));
    data.push_back(std::make_pair(std::string("cols_count"), number(static_cast<double>(grid.cols()))));
    data.push_back(std::make_pair(std::string("col_width_chars"), number(static_cast<double>(grid.colWidthChars()))));
    data.push_back(std::make_pair(std::string("col_pixel_width"),
                                  number(static_cast<double>(grid.columnPixelWidth(static_cast<int>(fontHeight))))));
    data.push_back(std::make_pair(std::string("row_headers"), jsonStringArray(grid.rowHeaders())));
    data.push_back(std::make_pair(std::string("col_headers"), jsonStringArray(grid.colHeaders())));
    data.push_back(std::make_pair(std::string("alignment_role"),
                                  quote(r9HexString(static_cast<std::uint64_t>(alignRole.alignmentFlags), 1u))));
    data.push_back(std::make_pair(std::string("foreground_role"),
                                  number(static_cast<double>(colorRole.foregroundColorId))));
    data.push_back(std::make_pair(std::string("rows"), array(rowArrays)));
    data.push_back(std::make_pair(std::string("csv"), quote(csvOut.str())));
    data.push_back(std::make_pair(std::string("raw_hex"), quote(formatHexBytesLower(dumped))));
    data.push_back(std::make_pair(std::string("evaluated_formulas"), array(evalItems)));

    if (hasStandaloneFormula) {
        data.push_back(std::make_pair(std::string("formula_result"), object({
            {"formula", quote(standaloneExpr)},
            {"value", number(static_cast<double>(standaloneValue))},
            {"hex", quote(standaloneValue >= 0
                              ? r9HexString(static_cast<std::uint64_t>(standaloneValue))
                              : std::string())}
        })));
    }

    if (opts.hasValue("--completions-col")) {
        std::uint64_t colIdx = 0u;
        if (!opts.getUInt64("--completions-col", colIdx, err, grid.cols() - 1u, true)) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                                  makeBaseFields("grid", true, false));
        }
        data.push_back(std::make_pair(std::string("delegate_completions"),
                                      jsonStringArray(grid.delegateColumnCompletions(static_cast<std::size_t>(colIdx)))));
    }

    return r9EmitEnvelope(out, kCliCommand, 0, 0, std::string(), data);
}

// ============================================================================
// Subcommand 9: decode-error (Offline)
// ============================================================================
int runSubDecodeError(const std::vector<std::string> &args, std::ostream &out) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--list-table"};
    const std::vector<std::string> keys = {
        "--mask", "--frame-hex", "--file", "--capture", "--policy", "--edit"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("decode-error", true, false));
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              makeBaseFields("decode-error", true, false));
    }

    if (opts.hasFlag("--list-table")) {
        const std::vector<R8I3cErrorEntry> &table = core::r84S10ErrorTable();
        std::vector<std::string> items;
        items.reserve(table.size());
        for (std::size_t i = 0u; i < table.size(); ++i) {
            items.push_back(object({
                {"code_or_mask", number(static_cast<double>(table[i].codeOrMask))},
                {"code_or_mask_hex", quote(r9HexString(table[i].codeOrMask, 4u))},
                {"is_low5_protocol_code", boolean(table[i].isLow5BitProtocolCode)},
                {"clean_message", quote(table[i].cleanMessage)},
                {"legacy_elf_bleed", quote(table[i].legacyElfBleed)}
            }));
        }
        Fields data = makeBaseFields("decode-error", true, false);
        data.push_back(std::make_pair(std::string("table_count"), number(static_cast<double>(table.size()))));
        data.push_back(std::make_pair(std::string("error_table"), array(items)));
        return r9EmitEnvelope(out, kCliCommand, 0, 0, std::string(), data);
    }

    if (opts.hasValue("--capture")) {
        return runOfflineCapture("decode-error", opts.getString("--capture"), opts, out);
    }

    R84S10Mode mode = R84S10Mode::SafeHardwareWrite;
    if (!parsePolicyOption(opts, mode, err)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("decode-error", true, false));
    }

    std::uint32_t mask = 0u;
    if (opts.hasValue("--mask")) {
        std::uint64_t val = 0u;
        if (!opts.getUInt64("--mask", val, err, 0xFFFFFFFFULL, true)) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                                  makeBaseFields("decode-error", true, false));
        }
        mask = static_cast<std::uint32_t>(val);
    } else if (opts.hasValue("--frame-hex")) {
        std::vector<std::uint8_t> bytes;
        if (!parseHexBytes(opts.getString("--frame-hex"), bytes, 64u, err) || bytes.size() < 15u) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                  err.empty() ? "Expected at least 15 bytes in --frame-hex (error word at [11..14])" : err,
                                  makeBaseFields("decode-error", true, false));
        }
        mask = static_cast<std::uint32_t>(bytes[11]) |
               (static_cast<std::uint32_t>(bytes[12]) << 8u) |
               (static_cast<std::uint32_t>(bytes[13]) << 16u) |
               (static_cast<std::uint32_t>(bytes[14]) << 24u);
    } else if (opts.hasValue("--file")) {
        std::string text;
        const int rc = r9ReadCaptureFileText(opts.getString("--file"), text, err);
        if (rc != 0) {
            return r9EmitEnvelope(out, kCliCommand, 3, rc, err,
                                  makeBaseFields("decode-error", true, false));
        }
        const std::string trimmed = trimAscii(text);
        std::uint64_t val = 0u;
        if (R9CliOptions::parseUInt64(trimmed, val, 0xFFFFFFFFULL)) {
            mask = static_cast<std::uint32_t>(val);
        } else {
            std::vector<std::uint8_t> bytes;
            if (!parseHexBytes(trimmed, bytes, 64u, err) || bytes.size() < 15u) {
                return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                      "File must contain a 32-bit mask or >=15-byte 0x1d frame hex",
                                      makeBaseFields("decode-error", true, false));
            }
            mask = static_cast<std::uint32_t>(bytes[11]) |
                   (static_cast<std::uint32_t>(bytes[12]) << 8u) |
                   (static_cast<std::uint32_t>(bytes[13]) << 16u) |
                   (static_cast<std::uint32_t>(bytes[14]) << 24u);
        }
    } else {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "decode-error requires --mask, --frame-hex, --file, --capture, or --list-table",
                              makeBaseFields("decode-error", true, false));
    }

    const R8I3cErrorDecodeResult decoded = core::decodeI3cErrorMask(mask, mode);
    Fields data = makeBaseFields("decode-error", true, false);
    data.push_back(std::make_pair(std::string("policy"), quote(policyName(mode))));
    data.push_back(std::make_pair(std::string("raw_mask"), number(static_cast<double>(decoded.rawMask))));
    data.push_back(std::make_pair(std::string("raw_mask_hex"), quote(r9HexString(decoded.rawMask, 4u))));
    data.push_back(std::make_pair(std::string("error_count"), number(static_cast<double>(decoded.messages.size()))));
    data.push_back(std::make_pair(std::string("messages"), jsonStringArray(decoded.messages)));
    data.push_back(std::make_pair(std::string("combined_log"), quote(decoded.combinedLog)));
    data.push_back(std::make_pair(std::string("legacy_multi_bit_fanout_witnessed"),
                                  boolean(decoded.legacyMultiBitFanoutWitnessed)));
    data.push_back(std::make_pair(std::string("legacy_non_nul_bleed_witnessed"),
                                  boolean(decoded.legacyNonNulBleedWitnessed)));
    return r9EmitEnvelope(out, kCliCommand, 0, 0, std::string(), data);
}

// ============================================================================
// Subcommand 10: decode-entdaa (Offline)
// ============================================================================
int runSubDecodeEntdaa(const std::vector<std::string> &args, std::ostream &out) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json"};
    const std::vector<std::string> keys = {
        "--frame-hex", "--payload-hex", "--file", "--capture", "--policy", "--edit"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("decode-entdaa", true, false));
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              makeBaseFields("decode-entdaa", true, false));
    }

    R84S10Mode mode = R84S10Mode::SafeHardwareWrite;
    if (!parsePolicyOption(opts, mode, err)) {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                              makeBaseFields("decode-entdaa", true, false));
    }

    R8I3cFrame64 frame;
    frame.fill(0u);
    frame[0] = static_cast<std::uint8_t>('a');
    frame[1] = static_cast<std::uint8_t>('r');
    frame[2] = static_cast<std::uint8_t>('b');
    frame[4] = R8I3cMasterController::kOpAsyncEntdaaDesc;

    if (opts.hasValue("--capture")) {
        std::string text;
        const int rc = r9ReadCaptureFileText(opts.getString("--capture"), text, err);
        if (rc != 0) {
            return r9EmitEnvelope(out, kCliCommand, 3, rc, err,
                                  makeBaseFields("decode-entdaa", true, false));
        }
        // Accept JSON with {"frame_hex": "..."} or {"payload_hex": "..."} or BoardPanel capture.
        try {
            core::capture_json::Parser parser(text);
            const core::capture_json::Json root = parser.parse();
            if (root.kind == core::capture_json::Json::Object &&
                (root.has("frame_hex") || root.has("payload_hex"))) {
                std::vector<std::uint8_t> bytes;
                if (root.has("frame_hex")) {
                    if (root.at("frame_hex").kind != core::capture_json::Json::String ||
                        !parseHexBytes(root.at("frame_hex").text, bytes, 64u, err) ||
                        bytes.size() < 29u) {
                        return r9EmitEnvelope(out, kCliCommand, 3, -EINVAL,
                                              err.empty() ? "Invalid frame_hex in capture" : err,
                                              makeBaseFields("decode-entdaa", true, false));
                    }
                    std::memcpy(frame.data(), bytes.data(), bytes.size());
                } else {
                    if (root.at("payload_hex").kind != core::capture_json::Json::String ||
                        !parseHexBytes(root.at("payload_hex").text, bytes, 18u, err) ||
                        bytes.size() != 18u) {
                        return r9EmitEnvelope(out, kCliCommand, 3, -EINVAL,
                                              err.empty() ? "Expected 18-byte payload_hex in capture" : err,
                                              makeBaseFields("decode-entdaa", true, false));
                    }
                    std::memcpy(&frame[11], bytes.data(), 18u);
                }
            } else {
                return runOfflineCapture("decode-entdaa", opts.getString("--capture"), opts, out);
            }
        } catch (const std::exception &ex) {
            return r9EmitEnvelope(out, kCliCommand, 3, -EINVAL, ex.what(),
                                  makeBaseFields("decode-entdaa", true, false));
        }
    } else if (opts.hasValue("--frame-hex")) {
        std::vector<std::uint8_t> bytes;
        if (!parseHexBytes(opts.getString("--frame-hex"), bytes, 64u, err) || bytes.size() < 29u) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                  err.empty() ? "Expected 29..64 bytes in --frame-hex (descriptor at [11..28])" : err,
                                  makeBaseFields("decode-entdaa", true, false));
        }
        std::memcpy(frame.data(), bytes.data(), bytes.size());
    } else if (opts.hasValue("--payload-hex")) {
        std::vector<std::uint8_t> bytes;
        if (!parseHexBytes(opts.getString("--payload-hex"), bytes, 18u, err) || bytes.size() != 18u) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                  err.empty() ? "Expected exact 18 bytes in --payload-hex ([11..28])" : err,
                                  makeBaseFields("decode-entdaa", true, false));
        }
        std::memcpy(&frame[11], bytes.data(), 18u);
    } else if (opts.hasValue("--file")) {
        std::string text;
        const int rc = r9ReadCaptureFileText(opts.getString("--file"), text, err);
        if (rc != 0) {
            return r9EmitEnvelope(out, kCliCommand, 3, rc, err,
                                  makeBaseFields("decode-entdaa", true, false));
        }
        std::vector<std::uint8_t> bytes;
        if (!parseHexBytes(text, bytes, 64u, err)) {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL, err,
                                  makeBaseFields("decode-entdaa", true, false));
        }
        if (bytes.size() == 18u) {
            std::memcpy(&frame[11], bytes.data(), 18u);
        } else if (bytes.size() >= 29u) {
            std::memcpy(frame.data(), bytes.data(), bytes.size());
        } else {
            return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                                  "ENTDAA file must contain 18-byte descriptor payload or 29..64-byte frame",
                                  makeBaseFields("decode-entdaa", true, false));
        }
    } else {
        return r9EmitEnvelope(out, kCliCommand, 2, -EINVAL,
                              "decode-entdaa requires --frame-hex, --payload-hex, --file, or --capture",
                              makeBaseFields("decode-entdaa", true, false));
    }

    const R8I3cEntdaaDescriptor desc = core::decodeEntdaaDescriptor(frame, mode);
    const std::vector<std::string> &dcrs = core::r84S10DcrCatalog();
    const std::string dcrName = (desc.dcr < dcrs.size()) ? dcrs[desc.dcr] : std::string("unknown");

    Fields data = makeBaseFields("decode-entdaa", true, false);
    data.push_back(std::make_pair(std::string("policy"), quote(policyName(mode))));
    data.push_back(std::make_pair(std::string("max_data_speed_limit"), number(static_cast<double>(desc.maxDataSpeedLimit))));
    data.push_back(std::make_pair(std::string("ibi_req_capable"), number(static_cast<double>(desc.ibiReqCapable))));
    data.push_back(std::make_pair(std::string("ibi_payload"), number(static_cast<double>(desc.ibiPayload))));
    data.push_back(std::make_pair(std::string("offline_capable"), number(static_cast<double>(desc.offlineCapable))));
    data.push_back(std::make_pair(std::string("virtual_target_support"), number(static_cast<double>(desc.virtualTargetSupport))));
    data.push_back(std::make_pair(std::string("advanced_capabilities"), number(static_cast<double>(desc.advancedCapabilities))));
    data.push_back(std::make_pair(std::string("device_role"), number(static_cast<double>(desc.deviceRole))));
    data.push_back(std::make_pair(std::string("dcr"), number(static_cast<double>(desc.dcr))));
    data.push_back(std::make_pair(std::string("dcr_hex"), quote(r9HexString(desc.dcr, 1u))));
    data.push_back(std::make_pair(std::string("dcr_name"), quote(dcrName)));
    data.push_back(std::make_pair(std::string("mipi_mid"), number(static_cast<double>(desc.mipiMid))));
    data.push_back(std::make_pair(std::string("mipi_mid_hex"), quote(r9HexString(desc.mipiMid, 2u))));
    data.push_back(std::make_pair(std::string("idtsel"), number(static_cast<double>(desc.idtsel))));
    data.push_back(std::make_pair(std::string("idtsel_hex"), quote(r9HexString(desc.idtsel, 1u))));
    data.push_back(std::make_pair(std::string("part_id"), number(static_cast<double>(desc.partId))));
    data.push_back(std::make_pair(std::string("part_id_hex"), quote(r9HexString(desc.partId, 2u))));
    data.push_back(std::make_pair(std::string("mipi_id"), number(static_cast<double>(desc.mipiId))));
    data.push_back(std::make_pair(std::string("mipi_id_hex"), quote(r9HexString(desc.mipiId, 1u))));
    data.push_back(std::make_pair(std::string("formatted_log"), quote(desc.formattedLog)));
    data.push_back(std::make_pair(std::string("legacy_entdaa_bcr_dcr_clobbered_witnessed"),
                                  boolean(desc.legacyEntdaaBcrDcrClobberedWitnessed)));
    data.push_back(std::make_pair(std::string("legacy_vclamp2_bleed_witnessed"),
                                  boolean(desc.legacyVClamp2BleedWitnessed)));
    return r9EmitEnvelope(out, kCliCommand, 0, 0, std::string(), data);
}

} // namespace

bool isR9D13Command(const std::string &name) {
    return name == kCliCommand;
}

int runR9D13Command(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory) {
    return runR9D13CommandWithTransport(
        args, out, factory,
        std::shared_ptr<R8I3cUartTransport>(),
        std::shared_ptr<R8SmbusI2cTransport>());
}

int runR9D13CommandWithTransport(
    const std::vector<std::string> &args,
    std::ostream &out,
    const BackendFactory &factory,
    const std::shared_ptr<R8I3cUartTransport> &uartOverride,
    const std::shared_ptr<R8SmbusI2cTransport> &i2cOverride) {
    if (args.empty() || !isR9D13Command(args[0])) {
        return r9EmitEnvelope(out, args.empty() ? std::string() : args[0], 2, -EINVAL,
                              "Unknown R9 D13 command", {});
    }
    if (args.size() < 2u) {
        return r9EmitEnvelope(
            out, args[0], 2, -EINVAL,
            "Missing subcommand for r9-i3c (expected: wizard, master-init, master-tx, "
            "master-ccc, slave-status, slave-tx, slave-rx, grid, decode-error, decode-entdaa)",
            {});
    }

    const std::string &sub = args[1];
    if (sub == "wizard") {
        return runSubWizard(args, out);
    }
    if (sub == "master-init") {
        return runSubMasterInit(args, out, factory, uartOverride);
    }
    if (sub == "master-tx") {
        return runSubMasterTx(args, out, factory, uartOverride, i2cOverride);
    }
    if (sub == "master-ccc") {
        return runSubMasterCcc(args, out, factory, uartOverride);
    }
    if (sub == "slave-status") {
        return runSubSlaveStatus(args, out, factory, uartOverride);
    }
    if (sub == "slave-tx") {
        return runSubSlaveTx(args, out, factory, uartOverride);
    }
    if (sub == "slave-rx") {
        return runSubSlaveRx(args, out, factory, uartOverride);
    }
    if (sub == "grid") {
        return runSubGrid(args, out);
    }
    if (sub == "decode-error") {
        return runSubDecodeError(args, out);
    }
    if (sub == "decode-entdaa") {
        return runSubDecodeEntdaa(args, out);
    }

    return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                          "Unknown r9-i3c subcommand: " + sub,
                          makeBaseFields(sub, true, false));
}

const char *r9D13HelpAppendix() {
    return "\nR9 D13 I3C Master/Slave, Wizard & Register Grid commands:\n"
           "  r9-i3c wizard [--kind full|master|slave] [--role master|slave] [--list-catalogs] [--capture FILE] [--json]\n"
           "                                   Run I3C 9-class wizard FSM and 0x98-byte kit serialization\n"
           "  r9-i3c master-init [--sequence full34|...] [--list-steps] [--capture FILE] [--apply] [--json]\n"
           "                                   Execute 34-step I3C Bus Init / scan (--apply required for live bus)\n"
           "  r9-i3c master-tx --addr ADDR [--mode private|sdr|hdr-ddr-write|hdr-ddr-read|i3c-*|i2c-*]\n"
           "                   [--transport i3c-uart|i2c-dev] [--data HEX] [--rd-len N] [--words-count N] [--capture FILE] [--apply] [--json]\n"
           "                                   Execute I3C/I2C master transaction (--rd-len/--words-count is 1..16 words for hdr-ddr-read; --apply required)\n"
           "  r9-i3c master-ccc [--ccc NAME|HEX] [--def-byte NAME|HEX] [--addr ADDR] [--list] [--capture FILE] [--apply] [--json]\n"
           "                                   List or send 57 I3C CCCs / 33 Defining Bytes (--apply required for live bus)\n"
           "  r9-i3c slave-status [--hex HEX16|64 | --file FILE | --capture FILE] [--drain-events] [--json]\n"
           "                                   Read or decode 21-field I3C slave status\n"
           "  r9-i3c slave-tx [--offset N] [--data HEX | --file FILE | --full-256 | --hotjoin | --req-master] [--capture FILE] [--apply] [--json]\n"
           "                                   Write I3C slave TX buffer / config (--apply required for live bus)\n"
           "  r9-i3c slave-rx [--offset N] [--len N | --full-256] [--frame-hex HEX | --file FILE | --capture FILE] [--json]\n"
           "                                   Read slave RX buffer or decode 64-byte arb/mes RX frame\n"
           "  r9-i3c grid [--size 64|256] [--view byte|word|dword] [--hex HEX | --file CSV | --capture FILE]\n"
           "              [--set R,C=VAL;...] [--formula EXPR] [--completions-col C] [--json]\n"
           "                                   Inspect, edit, and evaluate I3C register grid & spreadsheet formulas\n"
           "  r9-i3c decode-error [--mask HEX | --frame-hex HEX | --file FILE | --capture FILE | --list-table] [--policy safe|faithful] [--json]\n"
           "                                   Decode 32-bit STM32 HAL_I3C error masks (24 entries)\n"
           "  r9-i3c decode-entdaa [--frame-hex HEX | --payload-hex HEX18 | --file FILE | --capture FILE] [--policy safe|faithful] [--json]\n"
           "                                   Decode opcode 0x1e ENTDAA slave BCR/DCR/PID descriptor\n";
}

} } // namespace octool::cli
