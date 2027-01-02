// SPDX-License-Identifier: GPL-2.0-only
#include "r8_route_actions.h"
#include "board_panel.h"
#include "bounded_json.h"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace octool { namespace core {

namespace {
using capture_json::Json;
using capture_json::check;

constexpr std::uint32_t MsrOcMailbox = 0x150u;
constexpr std::uint32_t NpuMailboxGetHigh = 0x80000810u; // Domain 8 (NPU) GET V/F ratio
constexpr std::uint32_t NpuMailboxSetHigh = 0x80000811u; // Domain 8 (NPU) SET V/F ratio (fixes old 0x80000111)
constexpr std::uint32_t NpuDefaultUpperTemplate = 0x26600u;

const std::array<double, RawVrmColumnCount> UnitScale = {{1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0}};

bool contains(const std::string &text, const char *term) {
    return text.find(term) != std::string::npos;
}

bool ayw(const std::string &product) {
    return contains(product, "850") && contains(product, "AYW") && contains(product, "OC");
}

bool isAmd(std::uint16_t vendor) {
    return vendor == 0x1022u || vendor == 0x1002u;
}

std::string trimWhitespace(const std::string &s) {
    std::size_t first = 0;
    while (first < s.size() && (s[first] == ' ' || s[first] == '\t' || s[first] == '\r' || s[first] == '\n')) {
        ++first;
    }
    std::size_t last = s.size();
    while (last > first && (s[last - 1] == ' ' || s[last - 1] == '\t' || s[last - 1] == '\r' || s[last - 1] == '\n')) {
        --last;
    }
    return s.substr(first, last - first);
}

std::string formatHex16(std::uint16_t value) {
    static const char Digits[] = "0123456789abcdef";
    std::string out = "0x0000";
    out[2] = Digits[(value >> 12u) & 0xfu];
    out[3] = Digits[(value >> 8u) & 0xfu];
    out[4] = Digits[(value >> 4u) & 0xfu];
    out[5] = Digits[value & 0xfu];
    return out;
}

std::string formatHex32(std::uint32_t value) {
    static const char Digits[] = "0123456789abcdef";
    std::string out = "0x00000000";
    for (unsigned i = 0; i < 8u; ++i) {
        out[9u - i] = Digits[(value >> (4u * i)) & 0xfu];
    }
    return out;
}

std::string formatDoubleCompact(double v) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.6g", v);
    return std::string(buf);
}

std::string joinStrings(const std::vector<std::string> &items) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i) out += ", ";
        out += items[i];
    }
    return out;
}

std::string formatScaleRow(const std::array<double, RawVrmColumnCount> &row) {
    std::string out;
    for (std::size_t i = 0; i < RawVrmColumnCount; ++i) {
        if (i) out += ", ";
        out += formatDoubleCompact(row[i]);
    }
    return out;
}

bool parseStrictUint8Decimal(const std::string &text, std::uint32_t &out) {
    out = 0;
    const std::string trimmed = trimWhitespace(text);
    if (trimmed.empty()) return false;
    std::uint32_t val = 0;
    for (std::size_t i = 0; i < trimmed.size(); ++i) {
        const char ch = trimmed[i];
        if (ch < '0' || ch > '9') return false;
        val = val * 10u + static_cast<std::uint32_t>(ch - '0');
        if (val > 255u) return false;
    }
    out = val;
    return true;
}

void pushRail(RawVrmPlan &plan, std::uint16_t id, std::uint8_t addr, std::uint8_t loop,
              const char *drv, const char *lbl,
              const std::array<double, RawVrmColumnCount> &scale = UnitScale) {
    plan.rails.emplace_back(id, addr, loop, drv, lbl, scale);
}

void addField(BoardPanelResult &r, const std::string &control, const std::string &label, const std::string &value) {
    r.fields.emplace_back(control, label, value, value);
}

void checkAllowedKeys(const Json &object, std::initializer_list<const char *> allowed) {
    check(object.kind == Json::Object, "Expected R8 route action capture object");
    for (const auto &member : object.members) {
        check(std::find(allowed.begin(), allowed.end(), member.first) != allowed.end(),
              "Unknown R8 route action capture member");
    }
}

const std::string &asString(const Json &v) {
    check(v.kind == Json::String, "Expected R8 string value");
    return v.text;
}

bool asBool(const Json &v) {
    check(v.kind == Json::Boolean, "Expected R8 boolean value");
    return v.text == "true";
}

double asDouble(const Json &v) {
    check(v.kind == Json::Number && !v.text.empty(), "Expected R8 numeric value");
    char *endPtr = nullptr;
    const double val = std::strtod(v.text.c_str(), &endPtr);
    check(endPtr == v.text.c_str() + v.text.size() && std::isfinite(val), "Invalid finite R8 number");
    return val;
}

std::uint32_t asHexOrUint32(const Json &v) {
    if (v.kind == Json::String) return capture_json::word(v);
    return capture_json::uint(v, std::numeric_limits<std::uint32_t>::max());
}

MenuEdition parseEdition(const std::string &text) {
    if (text == "linux") return MenuEdition::LinuxElf;
    if (text == "linux-r8") return MenuEdition::LinuxElfR8;
    if (text == "windows") return MenuEdition::WindowsPe;
    check(false, "Expected linux, linux-r8, or windows edition");
    return MenuEdition::LinuxElf;
}

const char *editionName(MenuEdition ed) {
    switch (ed) {
    case MenuEdition::LinuxElf: return "Linux ELF";
    case MenuEdition::WindowsPe: return "Windows PE";
    case MenuEdition::LinuxElfR8: return "Linux ELF (R8)";
    }
    return "Linux ELF";
}

const char *boundaryText(MenuBoundary b) {
    switch (b) {
    case MenuBoundary::NotInvoked: return "not invoked";
    case MenuBoundary::MissingObservation: return "missing observation";
    case MenuBoundary::Unsupported: return "unsupported";
    case MenuBoundary::BusFault: return "bus fault";
    case MenuBoundary::DialogRejected: return "dialog rejected";
    case MenuBoundary::UnconnectedNoOp: return "unconnected no-op";
    case MenuBoundary::WindowsShown: return "windows shown";
    case MenuBoundary::Constructor: return "constructor boundary";
    case MenuBoundary::Branch: return "branch boundary";
    case MenuBoundary::Unresolved: return "unresolved";
    }
    return "unresolved";
}

const char *smbusOutcomeText(SmbusProbeOutcome o) {
    switch (o) {
    case SmbusProbeOutcome::Miss: return "miss";
    case SmbusProbeOutcome::Hit: return "hit";
    case SmbusProbeOutcome::BusError: return "bus_error";
    }
    return "bus_error";
}

MenuObservation<bool> optFlag(const Json &p, const char *key) {
    if (!p.has(key)) return {};
    return asBool(p.at(key));
}

MenuObservation<SmbusProbeOutcome> optSmbus(const Json &p, const char *key) {
    if (!p.has(key)) return {};
    const auto &t = asString(p.at(key));
    if (t == "miss") return SmbusProbeOutcome::Miss;
    if (t == "hit") return SmbusProbeOutcome::Hit;
    if (t == "bus_error") return SmbusProbeOutcome::BusError;
    check(false, "Expected miss, hit, or bus_error for SMBus probe");
    return {};
}

// Offline mock clock/bus/sysfs used strictly by decodeR8NpuApplyAction (zero live hardware/sysfs access).
class OfflineVirtualClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        now_ += us;
        return 0;
    }
private:
    std::uint64_t now_ = 0;
};

class OfflineNpuBus final : public R8LowLevelBus {
public:
    OfflineNpuBus(const std::vector<std::uint64_t> &getReplies,
                  const std::vector<std::uint64_t> &setReplies,
                  int failWriteIndex)
        : getReplies_(getReplies), setReplies_(setReplies), failWriteIndex_(failWriteIndex) {}

    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override { out = 0; return -ENOTSUP; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { return -ENOTSUP; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0; return -ENOTSUP; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return -ENOTSUP; }
    int memRead(std::uint64_t, int, std::uint64_t &out) override { out = 0; return -ENOTSUP; }
    int memWrite(std::uint64_t, int, std::uint64_t) override { return -ENOTSUP; }
    int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override {
        out = 0;
        return -ENOTSUP;
    }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override { return -ENOTSUP; }
    int msrRead(unsigned, std::uint32_t reg, std::uint64_t &out) override {
        out = 0;
        if (reg != MsrOcMailbox) return -EINVAL;
        if (phase_ == 1) {
            if (getReplies_.empty()) return -EIO;
            const std::size_t idx = std::min(getIdx_, getReplies_.size() - 1u);
            out = getReplies_[idx];
            if (getIdx_ + 1u < getReplies_.size()) ++getIdx_;
            return 0;
        }
        if (phase_ == 2) {
            if (setReplies_.empty()) return -EIO;
            const std::size_t idx = std::min(setIdx_, setReplies_.size() - 1u);
            out = setReplies_[idx];
            if (setIdx_ + 1u < setReplies_.size()) ++setIdx_;
            return 0;
        }
        return -EIO;
    }
    int msrWrite(unsigned, std::uint32_t reg, std::uint64_t value) override {
        if (reg != MsrOcMailbox) return -EINVAL;
        const int idx = writeCount_++;
        if (failWriteIndex_ >= 0 && idx == failWriteIndex_) return -EIO;
        const std::uint32_t hi = static_cast<std::uint32_t>(value >> 32u);
        if (hi == NpuMailboxGetHigh) phase_ = 1;
        else if (hi == NpuMailboxSetHigh) phase_ = 2;
        else return -EINVAL;
        return 0;
    }
    CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override {
        CpuIdReply r;
        r.error = -ENOTSUP;
        return r;
    }
    R8Clock &clock() override { return clock_; }

private:
    OfflineVirtualClock clock_;
    std::vector<std::uint64_t> getReplies_;
    std::vector<std::uint64_t> setReplies_;
    std::size_t getIdx_ = 0;
    std::size_t setIdx_ = 0;
    int phase_ = 0;
    int writeCount_ = 0;
    int failWriteIndex_ = -1;
};

class OfflineSysfs final : public R8SysfsTransport {
public:
    OfflineSysfs(const std::vector<MockPciSysfsDevice> &devs,
                 const std::string &failPath,
                 int failErr)
        : devices_(devs), failPath_(failPath), failErr_(failErr) {}

    int listPciDevices(std::vector<MockPciSysfsDevice> &out) override {
        out = devices_;
        return 0;
    }
    int writeSysfs(const std::string &path, const std::string &) override {
        if (!failPath_.empty() && path == failPath_) return failErr_ ? -std::abs(failErr_) : -EACCES;
        return 0;
    }

private:
    std::vector<MockPciSysfsDevice> devices_;
    std::string failPath_;
    int failErr_;
};

void decodeR8RawVrmAction(const Json &inputs, BoardPanelResult &result,
                          const std::map<std::string, std::string> *overrides) {
    check(result.board == "global" && (!overrides || overrides->empty()),
          "Raw VRM capture is strictly read-only and rejects edits");
    checkAllowedKeys(inputs, {"edition", "dmi", "probes", "raw_rows"});
    const MenuEdition ed = parseEdition(asString(inputs.at("edition")));
    MenuRouteCapture c(ed, result.pciVendor);
    if (inputs.has("dmi")) {
        const auto &dmi = inputs.at("dmi");
        checkAllowedKeys(dmi, {"manufacturer", "product"});
        c.baseboard = MenuBaseboard{asString(dmi.at("manufacturer")), asString(dmi.at("product"))};
        result.dmiProduct = c.baseboard.value.product;
    }
    if (inputs.has("probes")) {
        const auto &p = inputs.at("probes");
        checkAllowedKeys(p, {"vrm_code", "nvl", "gnr", "linux_tr5_found", "linux_shimada",
                             "linux_strix_halo", "nvl_smbus_probe_20", "raw_vrm_smbus_probe",
                             "raw_vrm_smbus_addr", "ecsmb_48", "ecsmb_4c", "ecsmb_b4",
                             "ecsmb_be", "ecsmb_bc", "ecsmb_am5_any", "vrm_bus_fault"});
        if (p.has("vrm_code")) c.vrmCode = capture_json::uint(p.at("vrm_code"), UINT32_MAX);
        if (p.has("raw_vrm_smbus_addr")) c.rawVrmSmbusAddr = capture_json::uint(p.at("raw_vrm_smbus_addr"), 255);
        c.nvl = optFlag(p, "nvl");
        c.gnr = optFlag(p, "gnr");
        c.linuxTr5Found = optFlag(p, "linux_tr5_found");
        c.linuxShimada = optFlag(p, "linux_shimada");
        c.linuxStrixHalo = optFlag(p, "linux_strix_halo");
        c.nvlSmbusProbe20 = optSmbus(p, "nvl_smbus_probe_20");
        c.rawVrmSmbusProbe = optSmbus(p, "raw_vrm_smbus_probe");
        c.ecsmb48 = optFlag(p, "ecsmb_48");
        c.ecsmb4c = optFlag(p, "ecsmb_4c");
        c.ecsmbB4 = optFlag(p, "ecsmb_b4");
        c.ecsmbBe = optFlag(p, "ecsmb_be");
        c.ecsmbBc = optFlag(p, "ecsmb_bc");
        c.ecsmbAm5Any = optFlag(p, "ecsmb_am5_any");
        c.vrmBusFault = optFlag(p, "vrm_bus_fault");
        if (ed != MenuEdition::LinuxElfR8) {
            check(!c.linuxStrixHalo.present && !c.nvlSmbusProbe20.present &&
                  !c.rawVrmSmbusProbe.present && !c.rawVrmSmbusAddr.present,
                  "R8-only Raw VRM probe is not valid on legacy Linux or Windows edition");
        }
        if (c.rawVrmSmbusAddr.present) {
            check(c.rawVrmSmbusProbe.present, "raw_vrm_smbus_addr requires raw_vrm_smbus_probe");
        }
    }

    const RawVrmPlan plan = resolveRawVrmPlan(c);
    result.panel = plan.widgetClass.empty() ? "Raw VRM" : plan.widgetClass;
    result.detail = plan.detail;
    addField(result, "edition", "Original edition", editionName(ed));
    addField(result, "slot_boundary", "Raw VRM execution boundary", boundaryText(plan.boundary));
    addField(result, "slot_detail", "Raw VRM branch or fault detail", plan.detail);
    addField(result, "widget_class", "Raw VRM widget class", plan.widgetClass.empty() ? "none" : plan.widgetClass);
    addField(result, "editable", "Read-only enforcement (editable)", plan.editable ? "true" : "false");
    addField(result, "column_count", "Telemetry column count", std::to_string(plan.columnCount));
    addField(result, "rail_count", "Configured VRM rail count", std::to_string(plan.rails.size()));
    if (plan.vrm3701Mode >= 0) {
        addField(result, "vrm3701_mode", "vrm3701 constructor mode", std::to_string(plan.vrm3701Mode));
    }
    if (!plan.probeEvents.empty()) {
        addField(result, "probe_events", "Ordered probe events", joinStrings(plan.probeEvents));
    }
    for (std::size_t i = 0; i < plan.rails.size(); ++i) {
        const auto &rail = plan.rails[i];
        const std::string pfx = "rail_" + std::to_string(i + 1);
        addField(result, pfx + "_label", "Rail " + std::to_string(i + 1) + " label", rail.label);
        addField(result, pfx + "_controller", "Rail " + std::to_string(i + 1) + " controller ID",
                 formatHex16(rail.controllerId));
        addField(result, pfx + "_driver", "Rail " + std::to_string(i + 1) + " driver", rail.driverName);
        addField(result, pfx + "_loop", "Rail " + std::to_string(i + 1) + " loop/channel",
                 std::to_string(rail.loopIndex));
        if (rail.address != 0u) {
            addField(result, pfx + "_address", "Rail " + std::to_string(i + 1) + " address",
                     formatHex16(rail.address));
        }
        addField(result, pfx + "_scale", "Rail " + std::to_string(i + 1) + " 7-col scaling",
                 formatScaleRow(rail.scale));
    }
    if (inputs.has("raw_rows")) {
        const auto &rowsJson = inputs.at("raw_rows");
        check(rowsJson.kind == Json::Array, "Expected raw_rows array");
        std::vector<std::array<double, RawVrmColumnCount>> rawRows;
        rawRows.reserve(rowsJson.items.size());
        for (const auto &rowItem : rowsJson.items) {
            check(rowItem.kind == Json::Array && rowItem.items.size() == RawVrmColumnCount,
                  "Expected 7-element telemetry row");
            std::array<double, RawVrmColumnCount> vals = {{0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0}};
            for (std::size_t col = 0; col < RawVrmColumnCount; ++col) {
                vals[col] = asDouble(rowItem.items[col]);
            }
            rawRows.push_back(vals);
        }
        std::vector<std::array<double, RawVrmColumnCount>> scaled;
        const int rc = applyRawVrmScaling(plan, rawRows, scaled);
        check(rc == 0, "Raw VRM scaling row count disagreed with resolved rail plan");
        for (std::size_t i = 0; i < scaled.size(); ++i) {
            const std::string pfx = "rail_" + std::to_string(i + 1);
            addField(result, pfx + "_scaled", "Rail " + std::to_string(i + 1) + " scaled telemetry",
                     formatScaleRow(scaled[i]));
        }
    }
}

void decodeR8ForceSensorAction(const Json &inputs, BoardPanelResult &result,
                               const std::map<std::string, std::string> *overrides) {
    check(result.board == "global" && (!overrides || overrides->empty()),
          "Force Sensor capture is strictly read-only");
    checkAllowedKeys(inputs, {"edition", "dmi_product"});
    const MenuEdition ed = parseEdition(asString(inputs.at("edition")));
    const std::string product = asString(inputs.at("dmi_product"));
    result.dmiProduct = product;
    const ForceSensorSpec spec = resolveForceSensorSpec(ed, product);
    result.panel = spec.widgetClass;
    result.detail = spec.startupVisible ? "Force Sensor visible at startup" : "Force Sensor hidden at startup";
    addField(result, "edition", "Original edition", editionName(ed));
    addField(result, "menu_caption", "Action menu caption", spec.menuCaption);
    addField(result, "startup_visible", "Visible in startup menu", spec.startupVisible ? "true" : "false");
    addField(result, "widget_class", "Force Sensor widget class", spec.widgetClass);
    addField(result, "window_title", "Window title", spec.windowTitle);
    addField(result, "chart_title", "Chart title", spec.chartTitle);
    addField(result, "y_axis_title", "Y-axis title", spec.yAxisTitle);
    addField(result, "has_led_mode_combo", "Has LED mode QComboBox", spec.hasLedModeCombo ? "true" : "false");
    addField(result, "sensor_count", "Sensor channel count", std::to_string(spec.sensorLabels.size()));
    addField(result, "sensor_labels", "Sensor channel labels", joinStrings(spec.sensorLabels));
}

void decodeR8NpuApplyAction(const Json &inputs, BoardPanelResult &result,
                            const std::map<std::string, std::string> *overrides) {
    check(result.board == "global", "Expected global R8 NPU apply capture");
    checkAllowedKeys(inputs, {"npu_ratio", "apply_confirmed", "pci_devices",
                              "sysfs_fail_path", "sysfs_fail_errno",
                              "msr_get_replies", "msr_set_replies",
                              "max_get_polls", "max_set_polls", "msr_fail_on_write_index"});

    std::string ratioText = asString(inputs.at("npu_ratio"));
    bool confirmed = asBool(inputs.at("apply_confirmed"));

    if (overrides) {
        for (const auto &kv : *overrides) {
            if (kv.first == "npu_ratio") {
                ratioText = kv.second;
            } else if (kv.first == "apply_confirmed") {
                check(kv.second == "true" || kv.second == "false" || kv.second == "1" || kv.second == "0",
                      "Expected boolean apply_confirmed override");
                confirmed = (kv.second == "true" || kv.second == "1");
            } else {
                check(false, "Unknown R8 NPU apply override control");
            }
        }
    }

    const auto &devsJson = inputs.at("pci_devices");
    check(devsJson.kind == Json::Array, "Expected pci_devices array");
    std::vector<MockPciSysfsDevice> devs;
    for (const auto &d : devsJson.items) {
        checkAllowedKeys(d, {"bdf", "vendor", "device", "bound", "has_enable", "readable"});
        devs.emplace_back(asString(d.at("bdf")),
                          asString(d.at("vendor")),
                          asString(d.at("device")),
                          d.has("bound") ? asBool(d.at("bound")) : true,
                          d.has("has_enable") ? asBool(d.at("has_enable")) : true,
                          d.has("readable") ? asBool(d.at("readable")) : true);
    }

    auto parseMsrList = [](const Json &arr) -> std::vector<std::uint64_t> {
        check(arr.kind == Json::Array, "Expected MSR reply array");
        std::vector<std::uint64_t> out;
        for (const auto &entry : arr.items) {
            checkAllowedKeys(entry, {"hi", "lo"});
            const std::uint32_t hi = asHexOrUint32(entry.at("hi"));
            const std::uint32_t lo = asHexOrUint32(entry.at("lo"));
            out.push_back((static_cast<std::uint64_t>(hi) << 32u) | lo);
        }
        return out;
    };

    const std::vector<std::uint64_t> getReplies =
        inputs.has("msr_get_replies") ? parseMsrList(inputs.at("msr_get_replies")) : std::vector<std::uint64_t>();
    const std::vector<std::uint64_t> setReplies =
        inputs.has("msr_set_replies") ? parseMsrList(inputs.at("msr_set_replies")) : std::vector<std::uint64_t>();

    const std::string failPath = inputs.has("sysfs_fail_path") ? asString(inputs.at("sysfs_fail_path")) : "";
    const int failErr = inputs.has("sysfs_fail_errno")
                            ? static_cast<int>(capture_json::uint(inputs.at("sysfs_fail_errno"), 4095))
                            : EACCES;
    int failWriteIdx = -1;
    if (inputs.has("msr_fail_on_write_index")) {
        const auto &v = inputs.at("msr_fail_on_write_index");
        if (v.kind == Json::Number && !v.text.empty() && v.text[0] == '-') {
            failWriteIdx = -1;
        } else {
            failWriteIdx = static_cast<int>(capture_json::uint(v, 1024));
        }
    }

    NpuApplyConfig cfg;
    cfg.requireApplyConfirmation = true;
    cfg.applyConfirmed = confirmed;
    if (inputs.has("max_get_polls")) cfg.maxGetBusyPolls = capture_json::uint(inputs.at("max_get_polls"), 100000);
    if (inputs.has("max_set_polls")) cfg.maxSetBusyPolls = capture_json::uint(inputs.at("max_set_polls"), 100000);

    OfflineNpuBus bus(getReplies, setReplies, failWriteIdx);
    OfflineSysfs sysfs(devs, failPath, failErr);
    const NpuApplyResult res = executeNpuRatioApply(ratioText, bus, sysfs, cfg);

    result.panel = "intel_ctl6";
    result.detail = res.feedbackMessage;
    result.panelTextEdits.emplace_back("npu_ratio", "NPU ratio input", ratioText);
    result.panelTextEdits.emplace_back("apply_confirmed", "Apply confirmation", confirmed ? "1" : "0", 1, 0);

    addField(result, "error", "NPU apply return code", std::to_string(res.error));
    addField(result, "rollback_error", "Rollback rebind return code", std::to_string(res.rollbackError));
    addField(result, "applied", "NPU ratio fully applied", res.applied ? "true" : "false");
    addField(result, "unbind_performed", "PCI unbind performed", res.unbindPerformed ? "true" : "false");
    addField(result, "msr_get_done", "MSR 0x150 GET completed", res.msrGetDone ? "true" : "false");
    addField(result, "msr_set_done", "MSR 0x150 SET completed", res.msrSetDone ? "true" : "false");
    addField(result, "rebind_attempted", "PCI rebind attempted", res.rebindAttempted ? "true" : "false");
    addField(result, "rebind_succeeded", "PCI rebind succeeded", res.rebindSucceeded ? "true" : "false");
    addField(result, "requested_ratio", "Requested NPU ratio", std::to_string(res.requestedRatio));
    addField(result, "get_readback_low", "MSR 0x150 GET readback low", formatHex32(res.getReadbackLow));
    addField(result, "set_payload_low", "MSR 0x150 SET payload low", formatHex32(res.setPayloadLow));
    addField(result, "set_mailbox_cmd_high", "MSR 0x150 SET command high", formatHex32(res.setMailboxCmdHigh));
    addField(result, "get_polls", "MSR GET busy polls", std::to_string(res.getPolls));
    addField(result, "set_polls", "MSR SET busy polls", std::to_string(res.setPolls));
    addField(result, "feedback_title", "Dialog title", res.feedbackTitle);
    addField(result, "feedback_message", "Dialog message", res.feedbackMessage);
    addField(result, "sysfs_write_count", "Sysfs write count", std::to_string(res.sysfsWrites.size()));
    for (std::size_t i = 0; i < res.sysfsWrites.size(); ++i) {
        const auto &w = res.sysfsWrites[i];
        addField(result, "sysfs_write_" + std::to_string(i + 1),
                 "Sysfs write " + std::to_string(i + 1),
                 w.path + " <- " + w.value + " (rc=" + std::to_string(w.error) + ")");
    }
}

void decodeR8PlatformDetectAction(const Json &inputs, BoardPanelResult &result,
                                  const std::map<std::string, std::string> *overrides) {
    check(result.board == "global" && (!overrides || overrides->empty()),
          "Platform detection capture is strictly read-only");
    checkAllowedKeys(inputs, {"host_bridge_vendor", "host_bridge_device", "pci_devices",
                              "dmi_product", "ecsmb_42", "nvl_addr_40", "nvl_reg_99",
                              "smbus20_driver_ok", "smbus20_bar_valid",
                              "smbus20_timed_out", "smbus20_status"});

    const std::uint16_t hostVendor =
        static_cast<std::uint16_t>(capture_json::uint(inputs.at("host_bridge_vendor"), 65535));
    const std::uint16_t hostDevice =
        static_cast<std::uint16_t>(capture_json::uint(inputs.at("host_bridge_device"), 65535));
    const auto &pciArr = inputs.at("pci_devices");
    check(pciArr.kind == Json::Array, "Expected pci_devices array");
    std::vector<PciIdEntry> devs;
    for (const auto &entry : pciArr.items) {
        checkAllowedKeys(entry, {"vendor", "device"});
        devs.emplace_back(static_cast<std::uint16_t>(capture_json::uint(entry.at("vendor"), 65535)),
                          static_cast<std::uint16_t>(capture_json::uint(entry.at("device"), 65535)));
    }

    const bool amdHost = isAmd(hostVendor);
    const StrixHaloDetectResult strix = detectStrixHaloAndGpt(amdHost, devs);
    const bool gnrR8 = detectGnrSpR8(hostVendor, hostDevice, devs);
    const bool gnrLegacy = detectGnrSpLegacy(devs);

    result.panel = "R8 Platform Detect";
    result.detail = "Evaluated Strix Halo, GNR-SP (R8 vs legacy), checkvrm, and SMBus 0x20 predicates";
    addField(result, "is_amd_host", "AMD host bridge", amdHost ? "true" : "false");
    addField(result, "is_gpt", "GLOBAL_IS_GPT", strix.isGpt ? "true" : "false");
    addField(result, "is_strix_halo", "GLOBAL_IS_STRIX_HALO", strix.isStrixHalo ? "true" : "false");
    addField(result, "set_to_gpt_calls", "set_to_gpt() invocation count", std::to_string(strix.setToGptCalls));
    addField(result, "gnr_sp_r8", "isit_gnr_sp() (R8)", gnrR8 ? "true" : "false");
    addField(result, "gnr_sp_legacy", "isit_gnr_sp() (legacy)", gnrLegacy ? "true" : "false");

    if (inputs.has("dmi_product")) {
        const std::string product = asString(inputs.at("dmi_product"));
        result.dmiProduct = product;
        const bool ec42 = inputs.has("ecsmb_42") ? asBool(inputs.at("ecsmb_42")) : false;
        const bool nvl40 = inputs.has("nvl_addr_40") ? asBool(inputs.at("nvl_addr_40")) : false;
        const std::uint16_t reg99 =
            inputs.has("nvl_reg_99")
                ? static_cast<std::uint16_t>(capture_json::uint(inputs.at("nvl_reg_99"), 65535))
                : 0u;
        const std::uint32_t vrm = evaluateCheckVrmR8(strix.isStrixHalo, product, ec42, nvl40, reg99);
        addField(result, "checkvrm_r8", "checkvrm() (R8)", std::to_string(vrm));
    }

    if (inputs.has("smbus20_status")) {
        const bool drvOk = inputs.has("smbus20_driver_ok") ? asBool(inputs.at("smbus20_driver_ok")) : true;
        const bool barOk = inputs.has("smbus20_bar_valid") ? asBool(inputs.at("smbus20_bar_valid")) : true;
        const bool timedOut = inputs.has("smbus20_timed_out") ? asBool(inputs.at("smbus20_timed_out")) : false;
        const std::uint8_t status =
            static_cast<std::uint8_t>(capture_json::uint(inputs.at("smbus20_status"), 255));
        const SmbusProbeOutcome safe = evaluateSmbus20Status(drvOk, barOk, timedOut, status);
        const bool legacy = evaluateLegacySmbus20Quirk(status);
        addField(result, "smbus20_safe_outcome", "Safe SMBus 0x20 outcome", smbusOutcomeText(safe));
        addField(result, "smbus20_legacy_quirk", "Legacy valid_address(0x20) result", legacy ? "true" : "false");
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Constructors (strict C++11)
// ---------------------------------------------------------------------------
RawVrmRailSpec::RawVrmRailSpec()
    : controllerId(0), address(0), loopIndex(0), scale(UnitScale) {}

RawVrmRailSpec::RawVrmRailSpec(std::uint16_t id, std::uint8_t addr, std::uint8_t loop,
                               const std::string &drv, const std::string &lbl,
                               const std::array<double, RawVrmColumnCount> &s)
    : controllerId(id), address(addr), loopIndex(loop), driverName(drv), label(lbl), scale(s) {}

RawVrmPlan::RawVrmPlan()
    : boundary(MenuBoundary::NotInvoked), columnCount(RawVrmColumnCount),
      editable(false), usesThread2(false), vrm3701Mode(-1) {}

ForceSensorSpec::ForceSensorSpec()
    : edition(MenuEdition::LinuxElfR8), startupVisible(false), hasLedModeCombo(false) {}

MockPciSysfsDevice::MockPciSysfsDevice()
    : hasBoundDriver(true), hasEnableFile(true), readable(true) {}

MockPciSysfsDevice::MockPciSysfsDevice(const std::string &bdfVal, const std::string &vText,
                                       const std::string &dText, bool bound,
                                       bool enableFile, bool canRead)
    : bdf(bdfVal), vendorText(vText), deviceText(dText),
      hasBoundDriver(bound), hasEnableFile(enableFile), readable(canRead) {}

PciDeviceToggleResult::PciDeviceToggleResult()
    : error(0), matched(false), wasBound(false) {}

NpuApplyConfig::NpuApplyConfig()
    : cpu(0), npuVendor(0x8086u), npuDevice(0xd71du),
      maxGetBusyPolls(1000u), maxSetBusyPolls(1000u), pollDelayUs(10u),
      requireApplyConfirmation(true), applyConfirmed(false) {}

NpuApplyResult::NpuApplyResult()
    : error(0), rollbackError(0), applied(false), unbindPerformed(false),
      msrGetDone(false), msrSetDone(false), rebindAttempted(false), rebindSucceeded(false),
      requestedRatio(0), getReadbackLow(0), setPayloadLow(0),
      setMailboxCmdHigh(NpuMailboxSetHigh), setCompletionCode(0),
      getPolls(0), setPolls(0) {}

// ---------------------------------------------------------------------------
// 1. Platform & Detection Helpers
// ---------------------------------------------------------------------------
StrixHaloDetectResult detectStrixHaloAndGpt(bool isAmdHost,
                                            const std::vector<PciIdEntry> &pciDevices) {
    if (!isAmdHost) return StrixHaloDetectResult(false, false, 0u);
    bool has1122 = false;
    bool has1507 = false;
    for (std::size_t i = 0; i < pciDevices.size(); ++i) {
        if (pciDevices[i].vendor == 0x1022u && pciDevices[i].device == 0x1122u) has1122 = true;
        if (pciDevices[i].vendor == 0x1022u && pciDevices[i].device == 0x1507u) has1507 = true;
    }
    const bool gpt = has1122 || has1507;
    const bool strix = has1507;
    const unsigned calls = (gpt ? 1u : 0u) + (strix ? 1u : 0u);
    return StrixHaloDetectResult(gpt, strix, calls);
}

bool detectGnrSpR8(std::uint16_t hostBridgeVendor,
                   std::uint16_t hostBridgeDevice,
                   const std::vector<PciIdEntry> &pciDevices,
                   std::uint32_t cpuidLeaf1Eax) {
    if (hostBridgeVendor != 0x8086u) return false;
    if (cpuidLeaf1Eax != 0u) {
        const std::uint32_t baseFam = (cpuidLeaf1Eax >> 8) & 0x0Fu;
        const std::uint32_t extFam  = (cpuidLeaf1Eax >> 20) & 0xFFu;
        const std::uint32_t baseMod = (cpuidLeaf1Eax >> 4) & 0x0Fu;
        const std::uint32_t extMod  = (cpuidLeaf1Eax >> 16) & 0x0Fu;
        const std::uint32_t fam     = (baseFam == 0x0Fu) ? (baseFam + extFam) : baseFam;
        const std::uint32_t model   = (baseFam == 0x06u || baseFam == 0x0Fu) ? ((extMod << 4) | baseMod) : baseMod;
        if (fam == 0x06u) {
            if (model == 0x8Fu || model == 0xCFu || model == 0x6Au || model == 0x6Cu) {
                return false;
            }
            if (model == 0xADu || model == 0xAEu) {
                return true;
            }
        }
    }
    unsigned matches = 0;
    for (std::size_t i = 0; i < pciDevices.size(); ++i) {
        if (pciDevices[i].vendor == 0x8086u && pciDevices[i].device == 0x3258u) ++matches;
    }
    if (matches > 1u) return true;
    return static_cast<unsigned>(hostBridgeDevice - 0x09a0u) <= 0x10u;
}

bool detectGnrSpLegacy(const std::vector<PciIdEntry> &pciDevices) {
    unsigned matches = 0;
    for (std::size_t i = 0; i < pciDevices.size(); ++i) {
        if (pciDevices[i].vendor == 0x8086u && pciDevices[i].device == 0x3258u) ++matches;
    }
    return matches > 1u;
}

std::uint32_t evaluateCheckVrmR8(bool isStrixHalo,
                                 const std::string &dmiProduct,
                                 bool ecsmb42Present,
                                 bool nvlAddr40Present,
                                 std::uint16_t nvlReg99Word) {
    if (isStrixHalo) {
        if (!contains(dmiProduct, "Pro WS")) return 0u;
        if (ecsmb42Present) return 0x18u;
    }
    if (contains(dmiProduct, "MANGO") || contains(dmiProduct, "VZEDC")) {
        return 0u;
    }
    if (nvlAddr40Present) {
        if (nvlReg99Word == 0x2502u) return 0x16u;
        if (nvlReg99Word == 0x5254u || nvlReg99Word == 0x5452u || nvlReg99Word == 0x5202u) return 0x17u;
        return 0x15u;
    }
    return 0u;
}

SmbusProbeOutcome evaluateSmbus20Status(bool driverOrMmioOk,
                                        bool barValid,
                                        bool timedOut,
                                        std::uint8_t statusByte) {
    if (!driverOrMmioOk || !barValid || timedOut) return SmbusProbeOutcome::BusError;
    if ((statusByte & 0x01u) != 0u) return SmbusProbeOutcome::BusError; // HOST_BUSY stuck
    if ((statusByte & 0x18u) != 0u) return SmbusProbeOutcome::BusError; // BUS_ERR | FAILED
    if ((statusByte & 0x04u) != 0u) return SmbusProbeOutcome::Miss;     // DEV_ERR NACK on healthy bus
    if ((statusByte & 0x02u) != 0u) return SmbusProbeOutcome::Hit;      // Clean INTR with no error bits
    return SmbusProbeOutcome::BusError;                                 // Silent 0x00 (no INTR, no DEV_ERR)
}

bool evaluateLegacySmbus20Quirk(std::uint8_t statusByte) {
    return (statusByte & 0x1cu) == 0u;
}

// ---------------------------------------------------------------------------
// 2. Raw VRM Plan, Fractional Scaling & Read-Only Guard
// ---------------------------------------------------------------------------
RawVrmPlan resolveRawVrmPlan(const MenuRouteCapture &c) {
    RawVrmPlan plan;
    plan.editable = false;
    if (c.edition == MenuEdition::WindowsPe) {
        plan.boundary = MenuBoundary::Unresolved;
        plan.detail = "Windows PE Raw VRM controller plan is unobserved";
        return plan;
    }
    if (c.vrmBusFault.present && c.vrmBusFault.value) {
        plan.boundary = MenuBoundary::BusFault;
        plan.detail = "EC-SMB bus fault in Raw VRM";
        return plan;
    }
    if (!c.nvl.present) {
        plan.boundary = MenuBoundary::MissingObservation;
        plan.detail = "nvl";
        return plan;
    }
    const bool r8 = (c.edition == MenuEdition::LinuxElfR8);

    // Branch 1: GLOBAL_IS_NVL != 0
    if (c.nvl.value) {
        if (!c.baseboard.present) {
            plan.boundary = MenuBoundary::MissingObservation;
            plan.detail = "baseboard identity";
            return plan;
        }
        const std::string &product = c.baseboard.value.product;
        // 1a: NVL + VZEDC (normalized to 3 matching 0xe74 controllers, fixing 2-elem legacy quirk)
        if (contains(product, "VZEDC")) {
            plan.boundary = MenuBoundary::WindowsShown;
            plan.widgetClass = "vrmread_free";
            plan.usesThread2 = true;
            plan.detail = "NVL VZEDC vrmread_free (vrm3700(1), normalized {0xe74x3})";
            pushRail(plan, 0xe74u, 0u, 0u, "vrm3700(1)", "VCore");
            pushRail(plan, 0xe74u, 0u, 1u, "vrm3700(1)", "GT");
            pushRail(plan, 0xe74u, 0u, 2u, "vrm3700(1)", "SA");
            return plan;
        }
        // 1b: R8-only MB_SMB::valid_address(0x20)
        if (r8) {
            plan.probeEvents.emplace_back("valid_address(0x20)");
            SmbusProbeOutcome probe = SmbusProbeOutcome::BusError;
            if (c.rawVrmSmbusProbe.present) {
                if (c.rawVrmSmbusAddr.present && c.rawVrmSmbusAddr.value != 0x20u) {
                    plan.boundary = MenuBoundary::BusFault;
                    plan.detail = "Unexpected Raw VRM SMBus probe address";
                    return plan;
                }
                probe = c.rawVrmSmbusProbe.value;
            } else if (c.nvlSmbusProbe20.present) {
                probe = c.nvlSmbusProbe20.value;
            } else {
                plan.boundary = MenuBoundary::MissingObservation;
                plan.detail = "nvl_smbus_probe_20";
                return plan;
            }
            if (probe == SmbusProbeOutcome::BusError) {
                plan.boundary = MenuBoundary::BusFault;
                plan.detail = "SMBus probe fault at 0x20";
                return plan;
            }
            if (probe == SmbusProbeOutcome::Hit) {
                plan.boundary = MenuBoundary::WindowsShown;
                plan.widgetClass = "vrmread_free";
                plan.usesThread2 = true;
                plan.vrm3701Mode = 3;
                plan.detail = "NVL SMBus 0x20 vrmread_free (vrm3701(3) NVL_I2C_MASTER, {0xe75x3})";
                pushRail(plan, 0xe75u, 0x40u, 0u, "vrm3701(3)", "VCore");
                pushRail(plan, 0xe75u, 0x40u, 1u, "vrm3701(3)", "GT");
                pushRail(plan, 0xe75u, 0x40u, 2u, "vrm3701(3)", "SA");
                return plan;
            }
        }
        plan.probeEvents.emplace_back("checkvrm");
        if (!c.vrmCode.present) {
            plan.boundary = MenuBoundary::MissingObservation;
            plan.detail = "vrm_code";
            return plan;
        }
        // 1c: R8-only checkvrm() == 0x17 -> vrm3701(0) EC-SMB
        if (r8 && c.vrmCode.value == 0x17u) {
            plan.boundary = MenuBoundary::WindowsShown;
            plan.widgetClass = "vrmread_free";
            plan.usesThread2 = true;
            plan.vrm3701Mode = 0;
            plan.detail = "NVL VRM 0x17 vrmread_free (vrm3701(0) EC-SMB, {0xe76x3})";
            pushRail(plan, 0xe76u, 0x40u, 0u, "vrm3701(0)", "VCore");
            pushRail(plan, 0xe76u, 0x40u, 1u, "vrm3701(0)", "GT");
            pushRail(plan, 0xe76u, 0x40u, 2u, "vrm3701(0)", "SA");
            return plan;
        }
        // 1d: checkvrm() == 0x16 -> vrm2902
        if (c.vrmCode.value == 0x16u) {
            plan.boundary = MenuBoundary::WindowsShown;
            plan.widgetClass = "vrmread_free";
            plan.usesThread2 = true;
            plan.detail = "NVL VRM 0x16 vrmread_free (vrm2902, {0xb56x3})";
            pushRail(plan, 0xb56u, 0u, 0u, "vrm2902", "VCore");
            pushRail(plan, 0xb56u, 0u, 1u, "vrm2902", "GT");
            pushRail(plan, 0xb56u, 0u, 2u, "vrm2902", "SA");
            return plan;
        }
        // 1e/1f/1g: EC-SMB 0x48 / 0x4c / default 4-rail
        plan.probeEvents.emplace_back("is_device_ecsmb(0x48)");
        if (!c.ecsmb48.present) {
            plan.boundary = MenuBoundary::MissingObservation;
            plan.detail = "ecsmb_48";
            return plan;
        }
        if (c.ecsmb48.value) {
            plan.boundary = MenuBoundary::WindowsShown;
            plan.widgetClass = "vrmread_free";
            plan.usesThread2 = true;
            plan.detail = "NVL EC-SMB 0x48 vrmread_free ({0x54cx3, 0xb55x4})";
            pushRail(plan, 0x54cu, 0u, 0u, "vrm1356", "VCore");
            pushRail(plan, 0x54cu, 0u, 1u, "vrm1356", "GT");
            pushRail(plan, 0x54cu, 0u, 2u, "vrm1356", "VSA");
            pushRail(plan, 0xb55u, 0x48u, 0u, "vrm2901", "VNNAON");
            pushRail(plan, 0xb55u, 0x48u, 1u, "vrm2901", "VNNAON Q");
            pushRail(plan, 0xb55u, 0x48u, 2u, "vrm2901", "VCCIO");
            pushRail(plan, 0xb55u, 0x48u, 3u, "vrm2901", "VCCIO Q");
            return plan;
        }
        plan.probeEvents.emplace_back("is_device_ecsmb(0x4c)");
        if (!c.ecsmb4c.present) {
            plan.boundary = MenuBoundary::MissingObservation;
            plan.detail = "ecsmb_4c";
            return plan;
        }
        plan.boundary = MenuBoundary::WindowsShown;
        plan.widgetClass = "vrmread_free";
        plan.usesThread2 = true;
        if (c.ecsmb4c.value) {
            plan.detail = "NVL EC-SMB 0x4c vrmread_free ({0x54cx3, 0x54dx4})";
            pushRail(plan, 0x54cu, 0u, 0u, "vrm1356", "VCore");
            pushRail(plan, 0x54cu, 0u, 1u, "vrm1356", "GT");
            pushRail(plan, 0x54cu, 0u, 2u, "vrm1356", "VSA");
            pushRail(plan, 0x54du, 0x4cu, 0u, "vrm1356(0x4c)", "VNNAON");
            pushRail(plan, 0x54du, 0x4cu, 1u, "vrm1356(0x4c)", "VNNAON Q");
            pushRail(plan, 0x54du, 0x4cu, 2u, "vrm1356(0x4c)", "VCCIO");
            pushRail(plan, 0x54du, 0x4cu, 3u, "vrm1356(0x4c)", "VCCIO Q");
            return plan;
        }
        plan.detail = "NVL default 4-rail vrmread_free ({0x54cx3, 0xb7d})";
        pushRail(plan, 0x54cu, 0u, 0u, "vrm1356", "VCore");
        pushRail(plan, 0x54cu, 0u, 1u, "vrm1356", "GT");
        pushRail(plan, 0x54cu, 0u, 2u, "vrm1356", "VSA");
        pushRail(plan, 0xb7du, 0x48u, 0u, "vrm2940@0x48", "VNNAON");
        return plan;
    }

    // Branch 2: !GLOBAL_IS_NVL
    if (!c.baseboard.present) {
        plan.boundary = MenuBoundary::MissingObservation;
        plan.detail = "baseboard identity";
        return plan;
    }
    const std::string &product = c.baseboard.value.product;
    // 2a: AYW OC
    if (ayw(product)) {
        plan.boundary = MenuBoundary::WindowsShown;
        plan.widgetClass = "vrmread_free";
        plan.usesThread2 = false;
        plan.detail = "AYW OC vrmread_free (vrm2308(2), {0x904x2})";
        pushRail(plan, 0x904u, 0u, 0u, "vrm2308(2)", "VCore");
        pushRail(plan, 0x904u, 0u, 1u, "vrm2308(2)", "SOC");
        return plan;
    }
    // 2b: checkvrm() == 0 -> abort
    plan.probeEvents.emplace_back("checkvrm");
    if (!c.vrmCode.present) {
        plan.boundary = MenuBoundary::MissingObservation;
        plan.detail = "vrm_code";
        return plan;
    }
    if (c.vrmCode.value == 0u) {
        plan.boundary = MenuBoundary::Unsupported;
        plan.detail = "VRM not supported!";
        return plan;
    }
    // 2c: R8-only checkvrm() == 0x18 && GLOBAL_IS_STRIX_HALO -> 7-rail Strix Halo
    if (r8 && c.vrmCode.value == 0x18u) {
        plan.probeEvents.emplace_back("is_strix_halo");
        if (!c.linuxStrixHalo.present) {
            plan.boundary = MenuBoundary::MissingObservation;
            plan.detail = "linux_strix_halo";
            return plan;
        }
        if (c.linuxStrixHalo.value) {
            static const std::array<double, RawVrmColumnCount> VccdScale = {{1.0, 0.25, 0.25, 1.0, 1.0, 1.0, 1.0}};
            static const std::array<double, RawVrmColumnCount> VsocScale = {{1.0, 0.125, 0.125, 1.0, 1.0, 1.0, 1.0}};
            static const std::array<double, RawVrmColumnCount> HalfVoutScale = {{0.5, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0}};
            plan.boundary = MenuBoundary::WindowsShown;
            plan.widgetClass = "vrmread_free";
            plan.usesThread2 = true;
            plan.detail = "Strix Halo 7-rail vrmread_free ({0xb09x3, 0xb55x4})";
            pushRail(plan, 0xb09u, 0u, 0u, "vrm2825", "VCore", UnitScale);
            pushRail(plan, 0xb09u, 0u, 1u, "vrm2825", "VCCD", VccdScale);
            pushRail(plan, 0xb09u, 0u, 2u, "vrm2825", "VSOC", VsocScale);
            pushRail(plan, 0xb55u, 0x48u, 0u, "vrm2901@0x48", "VDDIO A", HalfVoutScale);
            pushRail(plan, 0xb55u, 0x48u, 1u, "vrm2901@0x48", "VDDIO B", HalfVoutScale);
            pushRail(plan, 0xb55u, 0x48u, 2u, "vrm2901@0x48", "MEMVDD A", HalfVoutScale);
            pushRail(plan, 0xb55u, 0x48u, 3u, "vrm2901@0x48", "MEMVDD B", HalfVoutScale);
            return plan;
        }
    }
    // 2d/2e: checkvrm() == 0x14 && GLOBAL_IS_GNR_SP -> 6-rail GNR-SP
    if (c.vrmCode.value == 0x14u) {
        if (!c.gnr.present) {
            plan.boundary = MenuBoundary::MissingObservation;
            plan.detail = "gnr";
            return plan;
        }
        if (c.gnr.value) {
            plan.probeEvents.emplace_back("is_device_ecsmb(0xb4)");
            if (!c.ecsmbB4.present) {
                plan.boundary = MenuBoundary::MissingObservation;
                plan.detail = "ecsmb_b4";
                return plan;
            }
            static const std::array<double, RawVrmColumnCount> GnrMidScale = {{0.5, 1.0, 1.0, 1.0, 2.0, 1.0, 1.0}};
            plan.boundary = MenuBoundary::WindowsShown;
            plan.widgetClass = "vrmread_free";
            plan.usesThread2 = false;
            if (c.ecsmbB4.value) {
                plan.detail = "GNR-SP 6-rail vrmread_free (0xb4 custom addrs + ratios)";
                pushRail(plan, 0x78cu, 0xa0u, 0u, "vrm192c", "VCore_1.8V", UnitScale);
                pushRail(plan, 0x78du, 0xb0u, 0u, "vrm192d", "FAON_1.0v", GnrMidScale);
                pushRail(plan, 0x78du, 0xb0u, 1u, "vrm192d", "FIVRA_1.8V", GnrMidScale);
                pushRail(plan, 0x78eu, 0xb4u, 0u, "vrm192e", "EHV_1.8v", GnrMidScale);
                pushRail(plan, 0x78fu, 0xacu, 0u, "vrm192f", "MC_VCCD0", UnitScale);
                pushRail(plan, 0x78fu, 0xacu, 1u, "vrm192f", "MC_VCCD1", UnitScale);
            } else {
                plan.detail = "GNR-SP 6-rail vrmread_free (default addrs)";
                pushRail(plan, 0x78cu, 0xa0u, 0u, "vrm192c", "VCore_1.8V", UnitScale);
                pushRail(plan, 0x78du, 0xa4u, 0u, "vrm192d", "FAON_1.0v", UnitScale);
                pushRail(plan, 0x78du, 0xa4u, 1u, "vrm192d", "FIVRA_1.8V", UnitScale);
                pushRail(plan, 0x78eu, 0xa8u, 0u, "vrm192e", "EHV_1.8v", UnitScale);
                pushRail(plan, 0x78fu, 0xacu, 0u, "vrm192f", "MC_VCCD0", UnitScale);
                pushRail(plan, 0x78fu, 0xacu, 1u, "vrm192f", "MC_VCCD1", UnitScale);
            }
            return plan;
        }
    }
    // 2f: checkvrm() == 0x13 -> 4-rail ARL
    if (c.vrmCode.value == 0x13u) {
        static const std::array<double, RawVrmColumnCount> ArlVcoreScale = {{0.5, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0}};
        static const std::array<double, RawVrmColumnCount> ArlGtSaScale = {{0.5, 1.0, 1.0, 1.0, 2.0, 1.0, 1.0}};
        plan.boundary = MenuBoundary::WindowsShown;
        plan.widgetClass = "vrmread_free";
        plan.usesThread2 = false;
        plan.detail = "ARL 4-rail vrmread_free ({0x78a, 0x78bx2, 0xb7d})";
        pushRail(plan, 0x78au, 0x40u, 0u, "vrm192c@0x40", "IA_VCore", ArlVcoreScale);
        pushRail(plan, 0x78bu, 0x44u, 0u, "vrm1929@0x44", "GT", ArlGtSaScale);
        pushRail(plan, 0x78bu, 0x44u, 1u, "vrm1929@0x44", "SA", ArlGtSaScale);
        pushRail(plan, 0xb7du, 0x48u, 0u, "vrm2940@0x48", "VNNAON", UnitScale);
        return plan;
    }
    // 2g: TR5 ES / Shimada Peak -> 5-rail EC-RAM
    if (isAmd(c.pciVendor)) {
        if (!c.linuxTr5Found.present) {
            plan.boundary = MenuBoundary::MissingObservation;
            plan.detail = "linux_tr5_found";
            return plan;
        }
        if (!c.linuxTr5Found.value && !c.linuxShimada.present) {
            plan.boundary = MenuBoundary::MissingObservation;
            plan.detail = "linux_shimada";
            return plan;
        }
    }
    const bool tr5OrShimada = (c.linuxTr5Found.present && c.linuxTr5Found.value) ||
                              (c.linuxShimada.present && c.linuxShimada.value);
    if (tr5OrShimada) {
        plan.boundary = MenuBoundary::WindowsShown;
        plan.widgetClass = "vrmread_free_ecram";
        plan.columnCount = 4u;
        plan.detail = "TR5/Shimada 5-rail vrmread_free_ecram";
        pushRail(plan, 0u, 0u, 0u, "VRM_ECRAM", "VCore0");
        pushRail(plan, 0u, 0u, 1u, "VRM_ECRAM", "SOC");
        pushRail(plan, 0u, 0u, 2u, "VRM_ECRAM", "VCore1");
        pushRail(plan, 0u, 0u, 3u, "VRM_ECRAM", "VDDIO");
        pushRail(plan, 0u, 0u, 4u, "VRM_ECRAM", "VDD11");
        return plan;
    }
    // 2h: X670 / X870 -> 4-rail EC-RAM
    if (contains(product, "X670") || contains(product, "X870")) {
        plan.boundary = MenuBoundary::WindowsShown;
        plan.widgetClass = "vrmread_free_ecram";
        plan.columnCount = 4u;
        plan.detail = "X670/X870 4-rail vrmread_free_ecram";
        pushRail(plan, 0u, 0u, 0u, "VRM_ECRAM", "VCore");
        pushRail(plan, 0u, 0u, 1u, "VRM_ECRAM", "SOC");
        pushRail(plan, 0u, 0u, 2u, "VRM_ECRAM", "VDDIO");
        pushRail(plan, 0u, 0u, 3u, "VRM_ECRAM", "VMisc");
        return plan;
    }
    // 2i: ZENITH
    if (contains(product, "ZENITH")) {
        plan.boundary = MenuBoundary::WindowsShown;
        plan.widgetClass = "vrmzenith";
        plan.detail = "Zenith VRM reader";
        return plan;
    }
    // 2j: AMD EC-SMB AM5
    if (isAmd(c.pciVendor) && c.ecsmbAm5Any.present && c.ecsmbAm5Any.value) {
        plan.probeEvents.emplace_back("is_device_ecsmb(am5)");
        plan.boundary = MenuBoundary::WindowsShown;
        plan.widgetClass = "vrmread_am5";
        plan.detail = "AM5 4-rail vrmread_am5";
        pushRail(plan, 0u, 0u, 0u, "vrmread_am5", "VCore");
        pushRail(plan, 0u, 0u, 1u, "vrmread_am5", "SOC");
        pushRail(plan, 0u, 0u, 2u, "vrmread_am5", "VMisc");
        pushRail(plan, 0u, 0u, 3u, "vrmread_am5", "VDDIO");
        return plan;
    }
    // 2k: W790 (EC-SMB 0xbe && 0xbc)
    if (c.ecsmbBe.present && c.ecsmbBe.value && c.ecsmbBc.present && c.ecsmbBc.value) {
        plan.probeEvents.emplace_back("is_device_ecsmb(0xbe,0xbc)");
        plan.boundary = MenuBoundary::WindowsShown;
        plan.widgetClass = "vrmread_free";
        plan.usesThread2 = false;
        plan.detail = "W790 5-rail vrmread_free ({0x5f0x2, 0x5f8x2, 0x51e})";
        pushRail(plan, 0x5f0u, 0xbeu, 0u, "vrm152c", "VCore_1.8V");
        pushRail(plan, 0x5f0u, 0xbeu, 1u, "vrm152c", "FIVRA_1.8V");
        pushRail(plan, 0x5f8u, 0xbcu, 0u, "vrm1528", "FAON_1.0v");
        pushRail(plan, 0x5f8u, 0xbcu, 1u, "vrm1528", "EHV_1.8v");
        pushRail(plan, 0x51eu, 0xc4u, 0u, "vrm1310", "MC_VCCD");
        return plan;
    }
    // 2l: Generic vrmread fallback
    plan.boundary = MenuBoundary::WindowsShown;
    plan.widgetClass = "vrmread";
    plan.detail = "default vrmread fallback";
    return plan;
}

int applyRawVrmScaling(const RawVrmPlan &plan,
                       const std::vector<std::array<double, RawVrmColumnCount>> &rawRows,
                       std::vector<std::array<double, RawVrmColumnCount>> &scaledOut) {
    scaledOut.clear();
    if (plan.boundary != MenuBoundary::WindowsShown) return -EINVAL;
    if (rawRows.size() != plan.rails.size()) return -EINVAL;
    scaledOut.resize(rawRows.size());
    for (std::size_t i = 0; i < rawRows.size(); ++i) {
        for (std::size_t col = 0; col < RawVrmColumnCount; ++col) {
            if (!std::isfinite(rawRows[i][col])) {
                scaledOut.clear();
                return -EINVAL;
            }
            scaledOut[i][col] = rawRows[i][col] * plan.rails[i].scale[col];
        }
    }
    return 0;
}

int rejectRawVrmWrite(const RawVrmPlan &plan, const std::map<std::string, std::string> &edits) {
    if (plan.editable) return -EINVAL;
    return edits.empty() ? 0 : -EINVAL;
}

// ---------------------------------------------------------------------------
// 3. Force Sensor Specification
// ---------------------------------------------------------------------------
ForceSensorSpec resolveForceSensorSpec(MenuEdition edition, const std::string &dmiProduct) {
    ForceSensorSpec spec;
    spec.edition = edition;
    spec.chartTitle = "Mounting Pressure";
    spec.yAxisTitle = "Tightness (%)";
    if (edition == MenuEdition::LinuxElf) {
        spec.menuCaption = "Force Sensor";
        spec.startupVisible = contains(dmiProduct, "EDITION 20");
        spec.widgetClass = "PressureChartWidget";
        spec.windowTitle = "Mounting Pressure";
        spec.hasLedModeCombo = true;
        spec.sensorLabels = {"NW", "NE", "SW", "SE"};
    } else if (edition == MenuEdition::LinuxElfR8) {
        spec.menuCaption = "Force Sensor";
        spec.startupVisible = contains(dmiProduct, "Z990") &&
                              (contains(dmiProduct, "APEX") || contains(dmiProduct, "EXTREME"));
        spec.widgetClass = "NVLPressureChartWidget";
        spec.windowTitle = "Mount Compass";
        spec.hasLedModeCombo = false;
        spec.sensorLabels = {"Inner_NW", "Inner_NE", "Inner_SW", "Inner_SE",
                             "Outer_NW", "Outer_NE", "Outer_SW", "Outer_SE"};
    } else {
        spec.menuCaption = "Mount Compass";
        spec.startupVisible = true;
        spec.widgetClass = "unobserved";
        spec.windowTitle = "Mount Compass";
        spec.hasLedModeCombo = false;
    }
    return spec;
}

// ---------------------------------------------------------------------------
// 4. Fixed disable_enable_device & Safe intel_ctl6::npu_clicked
// ---------------------------------------------------------------------------
PciDeviceToggleResult disableEnablePciDevice(R8SysfsTransport &sysfs,
                                             std::uint16_t vendor,
                                             std::uint16_t device,
                                             bool enable) {
    PciDeviceToggleResult res;
    res.expectedVendor = formatHex16(vendor);
    res.expectedDevice = formatHex16(device);

    std::vector<MockPciSysfsDevice> devices;
    const int listErr = sysfs.listPciDevices(devices);
    if (listErr != 0) {
        res.error = listErr;
        res.notice = "Failed to enumerate PCI sysfs devices";
        return res;
    }

    for (std::size_t i = 0; i < devices.size(); ++i) {
        const MockPciSysfsDevice &dev = devices[i];
        if (!dev.readable) continue;
        const std::string v = trimWhitespace(dev.vendorText);
        const std::string d = trimWhitespace(dev.deviceText);
        if (v != res.expectedVendor || d != res.expectedDevice) continue;

        res.matched = true;
        res.matchedBdf = dev.bdf;
        res.wasBound = dev.hasBoundDriver;
        const std::string devPath = "/sys/bus/pci/devices/" + dev.bdf;

        if (!enable) {
            if (dev.hasBoundDriver) {
                const std::string unbindPath = devPath + "/driver/unbind";
                const int rc = sysfs.writeSysfs(unbindPath, dev.bdf);
                res.writes.emplace_back(unbindPath, dev.bdf, rc);
                if (rc != 0) {
                    res.error = rc;
                    res.notice = "Failed to unbind PCI device " + dev.bdf;
                    return res;
                }
                res.notice = "Unbound PCI device " + dev.bdf;
            } else {
                res.notice = "Device has no bound driver.";
            }
            return res;
        }

        if (dev.hasEnableFile) {
            const std::string enablePath = devPath + "/enable";
            const int rc = sysfs.writeSysfs(enablePath, "1");
            res.writes.emplace_back(enablePath, "1", rc);
            if (rc != 0) {
                res.error = rc;
                res.notice = "Failed to enable PCI device " + dev.bdf;
                return res;
            }
        }
        const std::string probePath = "/sys/bus/pci/drivers_probe";
        const int rc = sysfs.writeSysfs(probePath, dev.bdf);
        res.writes.emplace_back(probePath, dev.bdf, rc);
        if (rc != 0) {
            res.error = rc;
            res.notice = "Failed to re-probe PCI driver for " + dev.bdf;
            return res;
        }
        res.notice = "Re-enabled PCI device " + dev.bdf;
        return res;
    }

    res.error = -ENOENT;
    res.notice = "Matching PCI device " + res.expectedVendor + ":" + res.expectedDevice + " not found";
    return res;
}

NpuApplyResult executeNpuRatioApply(const std::string &ratioText,
                                    R8LowLevelBus &bus,
                                    R8SysfsTransport &sysfs,
                                    const NpuApplyConfig &cfg) {
    NpuApplyResult res;
    res.setMailboxCmdHigh = NpuMailboxSetHigh;

    const std::string trimmed = trimWhitespace(ratioText);
    if (trimmed.empty()) {
        res.error = -EINVAL;
        res.feedbackTitle = "Error";
        res.feedbackMessage = "Nothing to Write!";
        return res;
    }
    if (!parseStrictUint8Decimal(trimmed, res.requestedRatio)) {
        res.error = -EINVAL;
        res.feedbackTitle = "Error";
        res.feedbackMessage = "Invalid NPU ratio value (expected 0..255)";
        return res;
    }
    if (cfg.requireApplyConfirmation && !cfg.applyConfirmed) {
        res.error = -EPERM;
        res.feedbackTitle = "Error";
        res.feedbackMessage = "Explicit apply confirmation required before NPU sysfs/MSR write";
        return res;
    }
    if (cfg.maxGetBusyPolls == 0u || cfg.maxSetBusyPolls == 0u) {
        res.error = -EINVAL;
        res.feedbackTitle = "Error";
        res.feedbackMessage = "Bounded MSR poll limits must be non-zero";
        return res;
    }

    // Step 1: Unbind Intel NPU (0x8086:0xd71d) via fixed disableEnablePciDevice
    const PciDeviceToggleResult unbind = disableEnablePciDevice(sysfs, cfg.npuVendor, cfg.npuDevice, false);
    res.sysfsWrites.insert(res.sysfsWrites.end(), unbind.writes.begin(), unbind.writes.end());
    if (unbind.error != 0) {
        res.error = unbind.error;
        res.feedbackTitle = "Error";
        res.feedbackMessage = unbind.notice;
        return res;
    }
    res.unbindPerformed = unbind.wasBound;

    auto rollbackRebind = [&]() {
        res.rebindAttempted = true;
        const PciDeviceToggleResult rb = disableEnablePciDevice(sysfs, cfg.npuVendor, cfg.npuDevice, true);
        res.sysfsWrites.insert(res.sysfsWrites.end(), rb.writes.begin(), rb.writes.end());
        res.rebindSucceeded = (rb.error == 0);
        res.rollbackError = rb.error;
    };

    // Step 2: Bounded MSR 0x150 GET (0x80000810, Domain 8 = NPU)
    int rc = bus.msrWrite(cfg.cpu, MsrOcMailbox, static_cast<std::uint64_t>(NpuMailboxGetHigh) << 32u);
    if (rc != 0) {
        res.error = rc;
        res.feedbackTitle = "Error";
        res.feedbackMessage = "MSR 0x150 NPU GET write failed";
        rollbackRebind();
        return res;
    }

    std::uint64_t msrVal = 0;
    bool getReady = false;
    for (unsigned i = 0; i < cfg.maxGetBusyPolls; ++i) {
        ++res.getPolls;
        rc = bus.msrRead(cfg.cpu, MsrOcMailbox, msrVal);
        if (rc != 0) {
            res.error = rc;
            res.feedbackTitle = "Error";
            res.feedbackMessage = "MSR 0x150 NPU GET poll read failed";
            rollbackRebind();
            return res;
        }
        if ((msrVal & (std::uint64_t(1) << 63u)) == 0u) {
            getReady = true;
            break;
        }
        if (i + 1u < cfg.maxGetBusyPolls) {
            rc = bus.clock().delayUs(cfg.pollDelayUs);
            if (rc != 0) {
                res.error = rc;
                res.feedbackTitle = "Error";
                res.feedbackMessage = "MSR 0x150 NPU GET poll cancelled";
                rollbackRebind();
                return res;
            }
        }
    }
    if (!getReady) {
        res.error = -ETIMEDOUT;
        res.feedbackTitle = "Error";
        res.feedbackMessage = "MSR 0x150 NPU GET busy timeout";
        rollbackRebind();
        return res;
    }
    const std::uint32_t getCode = static_cast<std::uint32_t>((msrVal >> 32u) & 0xffu);
    if (getCode != 0u) {
        res.error = -EIO;
        res.feedbackTitle = "Error";
        res.feedbackMessage = "MSR 0x150 NPU GET returned non-zero mailbox completion code";
        rollbackRebind();
        return res;
    }
    res.msrGetDone = true;
    res.getReadbackLow = static_cast<std::uint32_t>(msrVal & 0xffffffffu);

    // Step 3: Build SET payload preserving exact 0x26600 default upper-bit template when bits[31:8] == 0
    const std::uint32_t upper = res.getReadbackLow & 0xffffff00u;
    std::uint32_t payload = upper | (res.requestedRatio & 0xffu);
    if (upper == 0u) payload |= NpuDefaultUpperTemplate;
    res.setPayloadLow = payload;

    // Step 4: Bounded MSR 0x150 SET (0x80000811, Domain 8 = NPU -- fixes old 0x80000111 bug!)
    const std::uint64_t setWord = (static_cast<std::uint64_t>(NpuMailboxSetHigh) << 32u) | payload;
    rc = bus.msrWrite(cfg.cpu, MsrOcMailbox, setWord);
    if (rc != 0) {
        res.error = rc;
        res.feedbackTitle = "Error";
        res.feedbackMessage = "MSR 0x150 NPU SET write failed";
        rollbackRebind();
        return res;
    }

    bool setReady = false;
    for (unsigned i = 0; i < cfg.maxSetBusyPolls; ++i) {
        ++res.setPolls;
        rc = bus.msrRead(cfg.cpu, MsrOcMailbox, msrVal);
        if (rc != 0) {
            res.error = rc;
            res.feedbackTitle = "Error";
            res.feedbackMessage = "MSR 0x150 NPU SET completion poll failed";
            rollbackRebind();
            return res;
        }
        if ((msrVal & (std::uint64_t(1) << 63u)) == 0u) {
            setReady = true;
            break;
        }
        if (i + 1u < cfg.maxSetBusyPolls) {
            rc = bus.clock().delayUs(cfg.pollDelayUs);
            if (rc != 0) {
                res.error = rc;
                res.feedbackTitle = "Error";
                res.feedbackMessage = "MSR 0x150 NPU SET poll cancelled";
                rollbackRebind();
                return res;
            }
        }
    }
    if (!setReady) {
        res.error = -ETIMEDOUT;
        res.feedbackTitle = "Error";
        res.feedbackMessage = "MSR 0x150 NPU SET busy timeout";
        rollbackRebind();
        return res;
    }
    res.setCompletionCode = static_cast<std::uint32_t>((msrVal >> 32u) & 0xffu);
    if (res.setCompletionCode != 0u) {
        res.error = -EIO;
        res.feedbackTitle = "Error";
        res.feedbackMessage = "MSR 0x150 NPU SET returned non-zero mailbox completion code";
        rollbackRebind();
        return res;
    }
    res.msrSetDone = true;

    // Step 5: Re-enable and re-probe Intel NPU (0x8086:0xd71d)
    res.rebindAttempted = true;
    const PciDeviceToggleResult rebind = disableEnablePciDevice(sysfs, cfg.npuVendor, cfg.npuDevice, true);
    res.sysfsWrites.insert(res.sysfsWrites.end(), rebind.writes.begin(), rebind.writes.end());
    if (rebind.error != 0) {
        res.error = rebind.error;
        res.rebindSucceeded = false;
        res.applied = false;
        res.feedbackTitle = "Error";
        res.feedbackMessage = "NPU ratio set on MSR 0x150, but PCI rebind failed: " + rebind.notice;
        return res;
    }

    res.rebindSucceeded = true;
    res.applied = true;
    res.error = 0;
    res.feedbackTitle = "Write";
    res.feedbackMessage = "Applied!";
    return res;
}

// ---------------------------------------------------------------------------
// 5. Modular Registry Hook (matches board_panel.cpp::RegistryFn)
// ---------------------------------------------------------------------------
PanelActionTable r8RouteActions() {
    static const PanelAction actions[] = {
        {"global", "r8-raw-vrm-plan", false, decodeR8RawVrmAction},
        {"global", "r8-force-sensor", false, decodeR8ForceSensorAction},
        {"global", "r8-npu-apply", true, decodeR8NpuApplyAction},
        {"global", "r8-platform-detect", false, decodeR8PlatformDetectAction},
    };
    return PanelActionTable{actions, sizeof(actions) / sizeof(actions[0])};
}

} }
