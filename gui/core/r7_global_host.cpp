// SPDX-License-Identifier: GPL-2.0-only
#include "r7_global_host.h"
#include "board_panel.h"
#include "bounded_json.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <limits>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using capture_json::uint;

constexpr int Unreported = -4096; // Outside the Linux errno range.
constexpr unsigned IntelVendor = 0x8086;
const char HexDigits[] = "0123456789abcdef";

void keys(const Json &object, std::initializer_list<const char *> allowed) {
    check(object.kind == Json::Object, "Expected a host capture object");
    for (const auto &member : object.members)
        check(std::find(allowed.begin(), allowed.end(), member.first) != allowed.end(),
              "Unknown host capture member");
}

const std::string &string(const Json &object, const char *key) {
    const auto &value = object.at(key);
    check(value.kind == Json::String, "Expected host capture text");
    return value.text;
}

void field(BoardPanelResult &r, const std::string &key, const std::string &label, const std::string &text) {
    r.fields.emplace_back(key, label, text, text);
}

void reading(BoardPanelResult &r, const std::string &key, const std::string &label, const std::string &raw,
             const char *missing = "unreported") {
    r.fields.emplace_back(key, label, raw, raw.empty() ? missing : raw);
}

std::string number(int value) { return value == Unreported ? "" : std::to_string(value); }
const char *yes(bool value) { return value ? "true" : "false"; }

std::string hex(std::uint64_t value, unsigned digits) {
    std::string result(digits + 2u, '0');
    result[1] = 'x';
    for (unsigned i = digits; i > 0; --i, value >>= 4)
        result[i + 1u] = HexDigits[value & 15u];
    return result;
}

int signedResult(const Json &value, unsigned negativeLimit, unsigned positiveLimit) {
    if (value.kind == Json::Null) return Unreported;
    check(value.kind == Json::Number && !value.text.empty(), "Expected a reported return or null");
    if (value.text[0] != '-') return static_cast<int>(uint(value, positiveLimit));
    Json magnitude;
    magnitude.kind = Json::Number;
    magnitude.text = value.text.substr(1);
    return -static_cast<int>(uint(magnitude, negativeLimit));
}

struct Prefix {
    std::array<std::uint8_t, 32> bytes{};
    unsigned size = 0;
    std::string text;

    std::uint64_t word(unsigned offset, unsigned count) const {
        check(count <= 8 && offset + count <= size, "Missing captured bytes for a host field");
        std::uint64_t value = 0;
        for (unsigned i = 0; i < count; ++i)
            value |= static_cast<std::uint64_t>(bytes[offset + i]) << (8u * i);
        return value;
    }
};

Prefix prefix(const Json &object, unsigned maximum) {
    const auto &text = string(object, "captured_le");
    check(text.size() <= 2u * maximum && text.size() % 2u == 0, "Invalid host capture prefix length");
    Prefix result;
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const unsigned high = capture_json::hexDigit(text[i]), low = capture_json::hexDigit(text[i + 1]);
        check(high < 16 && low < 16, "Invalid host capture hex byte");
        result.bytes[result.size++] = static_cast<std::uint8_t>((high << 4) | low);
        result.text += HexDigits[high];
        result.text += HexDigits[low];
    }
    return result;
}

void byteFields(BoardPanelResult &r, const std::string &id, const std::string &label, const Prefix &bytes) {
    field(r, id + "_captured_bytes", label + " captured bytes", std::to_string(bytes.size));
    r.fields.emplace_back(id + "_captured_le", label + " captured bytes (LE)", bytes.text,
                          bytes.size ? bytes.text : "none");
}

struct Module {
    const char *edition, *file, *version, *kernel, *srcversion, *reader;
};
const Module Modules[] = {
    {"legacy-6.2", "peter_kernel_old.ko", "1.0.0", "6.2.0-20-generic", "20CB101F4098232D252C707", ".text+0x1240"},
    {"legacy-6.8", "peter_kernel.ko", "1.0.0", "6.8.0-94-generic", "598106F2BE0260C240677A8", ".text+0x1350"},
    {"legacy-6.17", "peter_kernel_new.ko", "1.0.0", "6.17.0-14-generic", "598106F2BE0260C240677A8", ".text+0x1380"},
    {"project-port", "port/kmod/octool_hwio.c", "2.0.1", nullptr, nullptr, "hwio_read"}
};

const Module &moduleInfo(const Json &input, BoardPanelResult &r) {
    const auto &edition = string(input, "edition");
    const auto *module = std::find_if(std::begin(Modules), std::end(Modules),
                                      [&](const Module &m) { return edition == m.edition; });
    check(module != std::end(Modules), "Unknown Linux module edition");
    field(r, "edition", "Module edition", edition);
    field(r, "module_source", "Module version source", module->file);
    field(r, "module_version", "Module version", module->version);
    if (module->kernel) {
        field(r, "srcversion", "Packaged srcversion", module->srcversion);
        field(r, "vermagic", "Packaged vermagic", std::string(module->kernel) + " SMP preempt mod_unload modversions");
    }
    field(r, "caps_callback", "Metadata query callback", module->kernel ? "absent" : "GET_CAPS_V1");
    return *module;
}

void firstRead(const Json &input, BoardPanelResult &r) {
    keys(input, {"edition", "requested_bytes", "kernel_return", "captured_le"});
    const Module &module = moduleInfo(input, r);
    const int requested = static_cast<int>(uint(input.at("requested_bytes"), 4096));
    const int rc = signedResult(input.at("kernel_return"), 4095, 4096);
    const Prefix bytes = prefix(input, 8);
    if (module.kernel) {
        check(requested == 8 || requested == 4096, "Expected an observed packaged first-read capacity");
        check(rc == Unreported || rc == requested, "Unexpected packaged first-read result");
    } else {
        check(rc == Unreported || (requested < 8 ? rc == -22 : (rc == 8 || rc == -14)),
              "Return disagrees with the project token reader");
    }
    check(bytes.size <= static_cast<unsigned>(requested) &&
          (rc < 0 || bytes.size <= static_cast<unsigned>(rc)), "Token prefix exceeds the read result");
    check(rc != -22 || bytes.size == 0, "A rejected token capacity has no copied bytes");
    field(r, "read_source", "First-read implementation", std::string(module.file) + " / " + module.reader);
    field(r, "requested_bytes", "Requested bytes at position zero", std::to_string(requested));
    reading(r, "kernel_return", "Kernel read return", number(rc));
    field(r, "read_status", "Read status", rc == Unreported ? "unknown" : (rc < 0 ? "error" : "ok"));
    reading(r, "native_length", "Returned byte count", rc >= 0 ? std::to_string(rc) : "");
    byteFields(r, "token", "Token", bytes);
    const std::string token = bytes.size == 8 ? hex(bytes.word(0, 8), 16) : "";
    reading(r, "token", "Token from captured bytes", token);
    field(r, "token_complete_ok", "Complete successful token", yes(rc >= 8 && bytes.size == 8));
    // The original ELF consumes only the first qword at the 4096-byte GUI call site.
    if (requested == 4096)
        reading(r, "gui_token", "Original GUI token (ELF 0x36e0ed)", rc >= 8 ? token : "");
}

struct LibcResult {
    int rc, error;
    Prefix data;
};

LibcResult libcResult(const Json &in, unsigned width, unsigned maxReturn) {
    keys(in, {"libc_return", "errno", "captured_le"});
    LibcResult result{signedResult(in.at("libc_return"), 1, maxReturn),
                      static_cast<int>(uint(in.at("errno"), 4095)), prefix(in, width)};
    check((result.rc == -1) == (result.error != 0), "A libc failure requires its positive errno");
    return result;
}

void showLibc(BoardPanelResult &r, const std::string &id, const std::string &label, const LibcResult &reply) {
    reading(r, id + "_libc_return", label + " libc return", number(reply.rc));
    field(r, id + "_errno", label + " errno", std::to_string(reply.error));
    byteFields(r, id, label, reply.data);
}

constexpr std::uint64_t KnownFeatures = 0x3f;
void capabilityFields(BoardPanelResult &r, const Prefix &data) {
    if (data.size >= 4) field(r, "caps_magic", "Captured magic", hex(data.word(0, 4), 8));
    if (data.size >= 6) field(r, "caps_version", "Captured ABI version", std::to_string(data.word(4, 2)));
    if (data.size >= 8) field(r, "caps_size", "Declared structure size", std::to_string(data.word(6, 2)));
    if (data.size >= 16) {
        const auto features = data.word(8, 8);
        field(r, "caps_features", "Captured feature bits", hex(features, 16));
        const char *const names[] = {"MSR", "MMIO", "IO", "PCI", "EC", "CPU"};
        std::string labels;
        for (unsigned i = 0; i < 6; ++i) {
            if ((features & (std::uint64_t(1) << i)) == 0) continue;
            if (!labels.empty()) labels += ", ";
            labels += names[i];
        }
        field(r, "known_features", "Reported command families", labels.empty() ? "none" : labels);
        field(r, "unknown_features", "Other reported bits", hex(features & ~KnownFeatures, 16));
    }
    if (data.size >= 24) field(r, "caps_reserved0", "Captured reserved word 0", hex(data.word(16, 8), 16));
    if (data.size == 32) field(r, "caps_reserved1", "Captured reserved word 1", hex(data.word(24, 8), 16));
}

bool invalidCapsBits(const Prefix &data) {
    // Fixed LE magic, ABI version and size. Any recorded wrong byte rules
    // out this version, even when the saved copy ends before the structure.
    const std::uint8_t header[] = {0x32, 0x54, 0x43, 0x4f, 1, 0, 32, 0};
    const unsigned headerBytes = std::min(8u, data.size);
    if (!std::equal(header, header + headerBytes, data.bytes.begin())) return true;
    if (data.size > 8 && (data.bytes[8] & KnownFeatures) == 0) return true;
    for (unsigned i = 16; i < data.size; ++i)
        if (data.bytes[i] != 0) return true;
    return false;
}

void kernelCaps(const Json &in, BoardPanelResult &r) {
    keys(in, {"edition", "layer", "query", "kernel_status", "captured_le"});
    const auto &query = string(in, "query");
    check(query == "caps-v1" || query == "unsupported-metadata-query", "Unknown fixed metadata query");
    const int rc = signedResult(in.at("kernel_status"), 4095, 0);
    const auto bytes = prefix(in, 32);
    const bool supported = query == "caps-v1";
    check(rc == Unreported || (supported ? rc == 0 || rc == -14 : rc == -25),
          "Unexpected project metadata status");
    check(supported || bytes.size == 0, "Unsupported query has no reply");
    field(r, "query", "Metadata query", query);
    reading(r, "kernel_status", "Kernel query status", number(rc));
    field(r, "query_copy_attempted", "Output copy attempted", yes(supported));
    // ioctl returns a status. It does not return the size of the userspace buffer.
    reading(r, "query_native_length", "Query native byte count", "");
    byteFields(r, "query", "Reply", bytes);
    field(r, "query_complete_ok", "Complete successful reply", yes(rc == 0 && bytes.size == 32));
    capabilityFields(r, bytes);
}

void halCaps(const Json &in, BoardPanelResult &r) {
    keys(in, {"edition", "layer", "query", "token_read"});
    const auto query = libcResult(in.at("query"), 32, static_cast<unsigned>(std::numeric_limits<int>::max()));
    showLibc(r, "query", "Query", query);
    reading(r, "query_native_length", "Query native byte count", "");
    field(r, "query_complete_ok", "Complete successful reply", yes(query.rc == 0 && query.data.size == 32));
    capabilityFields(r, query.data);
    int status = Unreported;
    std::string mask, publishedToken;
    const bool invalidBits = invalidCapsBits(query.data);
    if (query.rc == -1) status = -query.error;
    else if (query.rc > 0 || (query.rc == 0 && invalidBits)) status = -71; // Linux EPROTO
    else if (query.rc == 0 && query.data.size == 32) mask = hex(query.data.word(8, 8), 16);
    const bool queryRejected = status != Unreported;
    // A recorded token read witnesses the intervening successful mapping. A
    // capture can end after validation, before the private HAL path finishes.
    if (in.has("token_read")) {
        check(!queryRejected && !invalidBits, "Token read follows a rejected capability query");
        const auto token = libcResult(in.at("token_read"), 8, 8);
        check(token.rc < 0 || token.data.size <= static_cast<unsigned>(token.rc),
              "Token prefix exceeds the libc byte count");
        showLibc(r, "token", "Token read", token);
        reading(r, "token_native_length", "Token read byte count", token.rc >= 0 ? number(token.rc) : "");
        if (query.data.size >= 16) mask = hex(query.data.word(8, 8), 16);
        if (token.rc != Unreported) {
            status = token.rc == -1 ? -token.error : (token.rc == 8 ? 0 : -5); // Linux EIO
            if (status == 0 && token.data.size == 8) publishedToken = hex(token.data.word(0, 8), 16);
        }
    }
    reading(r, "validated_features", "Features validated before token read", mask, queryRejected ? "none" : "unreported");
    reading(r, "hal_status", "Private module transport result", number(status));
    reading(r, "transport_installed", "Module transport installed", status == Unreported ? "" : yes(status == 0));
    reading(r, "published_token", "Installed transport token", publishedToken,
            status != Unreported && status != 0 ? "none" : "unreported");
}

struct RegisterField {
    const char *id, *label;
    unsigned width, high, low;
};
const RegisterField Vendor{"host_bridge_vendor", "Host bridge vendor", 2, 15, 0};
const RegisterField Device{"host_bridge_device", "Host bridge device", 2, 15, 0};
const RegisterField Trfc{"adl_trfc", "tRFC", 4, 30, 18};
const RegisterField Trefi{"adl_trefi", "tREFi", 4, 17, 0};
const RegisterField Tcc{"default_tcc", "Default TCC target (C)", 8, 23, 16};

struct Observation {
    std::string status;
    Prefix data;
    int nativeLength;
    bool complete(const RegisterField &f) const { return status == "ok" && data.size == f.width; }
};

Observation observation(const Json &in, const RegisterField &f) {
    keys(in, {"status", "captured_le", "native_length"});
    Observation sample{string(in, "status"), prefix(in, f.width), Unreported};
    if (in.has("native_length") && in.at("native_length").kind != Json::Null)
        sample.nativeLength = static_cast<int>(uint(in.at("native_length"), f.width));
    check(sample.nativeLength == Unreported || static_cast<int>(sample.data.size) <= sample.nativeLength,
          "Captured prefix exceeds the native byte count");
    if (sample.status == "pending" || sample.status == "unavailable" || sample.status == "not_attempted")
        check(!sample.data.size && sample.nativeLength == Unreported, "Unfinished read has a payload or byte count");
    else check(sample.status == "ok" || sample.status == "error" || sample.status == "unknown",
               "Unknown named read status");
    return sample;
}

void showRegister(BoardPanelResult &r, const RegisterField &f, const Observation &sample) {
    const std::string id = f.id, label = f.label;
    const unsigned needed = f.high / 8 + 1;
    std::string raw;
    if (sample.data.size >= needed) {
        const std::uint64_t mask = (std::uint64_t(1) << (f.high - f.low + 1)) - 1;
        raw = std::to_string((sample.data.word(0, needed) >> f.low) & mask);
    }
    reading(r, id, label, raw);
    field(r, id + "_status", label + " read status", sample.status);
    byteFields(r, id, label, sample.data);
    field(r, id + "_payload_coverage", label + " saved word",
          sample.data.size == f.width ? "complete" : (sample.data.size == 0 ? "none" : "prefix"));
    reading(r, id + "_native_length", label + " native byte count", number(sample.nativeLength));
    const char *extent = "unreported";
    if (sample.nativeLength != Unreported)
        extent = sample.nativeLength == static_cast<int>(f.width) ? "full" : (sample.nativeLength == 0 ? "zero" : "short");
    field(r, id + "_native_extent", label + " reported transfer", extent);
    field(r, id + "_complete_ok", label + " complete successful result", yes(sample.complete(f)));
}

void registerProvenance(const Json &in, BoardPanelResult &r, const char *elf, const char *windows) {
    const auto &edition = string(in, "edition");
    check(edition == "elf" || edition == "windows", "Unknown original host application edition");
    field(r, "edition", "Original application edition", edition);
    field(r, "source", "Original result consumer", edition == "elf" ? elf : windows);
}

void identity(const Json &in, BoardPanelResult &r) {
    keys(in, {"edition", "host_bridge_vendor", "host_bridge_device"});
    registerProvenance(in, r, "isit_adl (ELF 0x378b30)", "Host bridge selector (PE 0x2780a0)");
    const auto vendor = observation(in.at(Vendor.id), Vendor);
    const bool vendorKnown = vendor.complete(Vendor);
    if (vendorKnown)
        check(vendor.data.word(0, 2) == r.pciVendor, "Host vendor capture disagrees with the board envelope");
    const bool skipped = vendorKnown && r.pciVendor != IntelVendor;
    const auto device = in.has(Device.id) ? observation(in.at(Device.id), Device) :
                        Observation{skipped ? "not_attempted" : "unknown", {}, Unreported};
    check(!skipped || device.status == "not_attempted", "Non-Intel host selector skips the device read");
    showRegister(r, Vendor, vendor);
    showRegister(r, Device, device);
    std::string selected;
    if (skipped) selected = "false";
    else if (vendorKnown && device.complete(Device))
        selected = yes(hostBridgeSelectsAdl(r.pciVendor, static_cast<std::uint16_t>(device.data.word(0, 2))));
    reading(r, "adl_selected", "Original ADL selector", selected);
}

void timings(const Json &in, BoardPanelResult &r) {
    keys(in, {"edition", "bank", "adl_trfc", "adl_trefi"});
    check(r.pciVendor == IntelVendor, "ADL timing capture requires Intel host identity");
    registerProvenance(in, r, "timings_adl (ELF 0x8aa9e0)", "ADL timing report (PE 0x938f80)");
    const unsigned bank = uint(in.at("bank"), 1);
    field(r, "timing_bank", "Timing bank", std::to_string(bank));
    field(r, "adl_trfc_ordinal", "tRFC row ordinal", "2");
    showRegister(r, Trfc, observation(in.at(Trfc.id), Trfc));
    field(r, "adl_trefi_ordinal", "tREFi row ordinal", "3");
    showRegister(r, Trefi, observation(in.at(Trefi.id), Trefi));
}
} // namespace

bool hostBridgeSelectsAdl(std::uint16_t vendor, std::uint16_t device) {
    return vendor == IntelVendor && (device == 0x4648 || device == 0x4660 || device == 0x4668 ||
                                     (device >= 0xa700 && device <= 0xa780));
}

void decodeR7GlobalHost(const Json &in, BoardPanelResult &r, const std::map<std::string, std::string> *overrides) {
    check(r.board == "global" && (!overrides || overrides->empty()), "Expected a read-only global host capture");
    if (r.action == "linux-module-version" || r.action == "linux-token-first-read" || r.action == "linux-port-caps-v1") {
        r.panel = "Linux module metadata";
        if (r.action == "linux-module-version") {
            keys(in, {"edition"});
            moduleInfo(in, r);
        } else if (r.action == "linux-token-first-read") firstRead(in, r);
        else {
            const auto &module = moduleInfo(in, r);
            check(!module.kernel, "GET_CAPS_V1 belongs to the project port");
            const auto &layer = string(in, "layer");
            field(r, "layer", "Captured interface", layer);
            field(r, "abi_source", "Capability structure definition", "port/abi/octool_hwio_caps.h");
            if (layer == "kernel") {
                field(r, "source", "Metadata result source", "port/kmod/octool_hwio.c / hwio_ioctl");
                kernelCaps(in, r);
            } else {
                check(layer == "hal", "Unknown capability capture interface");
                field(r, "source", "Metadata result consumer", "port/hal/octool_hwio.c / module_transport");
                halCaps(in, r);
            }
        }
    } else {
        r.panel = "Host identity and telemetry";
        if (r.action == "host-bridge-identity") identity(in, r);
        else if (r.action == "adl-timing-reads") timings(in, r);
        else {
            check(r.action == "default-tcc-target", "Unknown global host action");
            keys(in, {"edition", "default_tcc"});
            check(r.pciVendor == IntelVendor, "Default TCC capture requires Intel host identity");
            registerProvenance(in, r, "Get_TCC_Activation_Temperature (ELF 0x3712f0)", "Default TCC getter (PE 0x25f290)");
            showRegister(r, Tcc, observation(in.at(Tcc.id), Tcc));
        }
    }
}
} }
