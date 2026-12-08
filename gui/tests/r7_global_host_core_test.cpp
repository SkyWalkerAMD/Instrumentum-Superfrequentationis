// SPDX-License-Identifier: GPL-2.0-only
#include "../core/board_panel.h"
#include "../core/bounded_json.h"
#include "../core/r7_global_host.h"
#include <algorithm>
#include <cassert>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <sstream>

namespace {
using namespace octool::core;
using capture_json::Json;
unsigned direct = 0, rejected = 0, publicCaptures = 0;

std::string file(const std::string &relative) {
    const std::string source = __FILE__;
    const auto path = source.substr(0, source.find_last_of("/\\") + 1) + "../../" + relative;
    std::ifstream stream(path, std::ios::binary);
    assert(stream);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

Json parse(const std::string &text) { return capture_json::Parser(text, 262144, 32768).parse(); }
std::string fixtureFile(const std::string &name) { return file("analysis/fixtures/r7-global-host-" + name + ".json"); }
Json inputs(const std::string &name) { return parse(fixtureFile(name)).at("inputs"); }
Json text(const std::string &v) { Json j; j.kind = Json::String; j.text = v; return j; }

std::string le(std::uint64_t v, unsigned width) {
    std::ostringstream s;
    s << std::hex << std::setfill('0');
    for (unsigned i = 0; i < width; ++i, v >>= 8)
        s << std::setw(2) << (v & 255u);
    return s.str();
}

std::string padded(std::uint64_t value) {
    std::ostringstream s;
    s << "0x" << std::hex << std::setw(16) << std::setfill('0') << value;
    return s.str();
}

std::string padded(const std::string &input) {
    return input.empty() ? "" : padded(std::stoull(input, nullptr, 16));
}

std::string optional(const Json &v) { return v.kind == Json::Null ? "" : v.text; }
Json sample(const std::string &value) {
    auto r = parse(R"({"status":"ok","native_length":null})");
    r.members["captured_le"] = text(value);
    return r;
}

BoardPanelResult run(const std::string &action, const Json &in, std::uint16_t vendor = 0) {
    BoardPanelResult r;
    r.board = "global"; r.action = action; r.pciVendor = vendor;
    decodeR7GlobalHost(in, r);
    assert(!r.error && r.panelTextEdits.empty());
    ++direct;
    return r;
}

const BoardPanelField &field(const BoardPanelResult &r, const std::string &id) {
    const auto it = std::find_if(r.fields.begin(), r.fields.end(),
                                 [&](const BoardPanelField &f) { return f.control == id; });
    assert(it != r.fields.end());
    return *it;
}

void expect(const BoardPanelResult &r, const std::string &id, const std::string &value) {
    assert(field(r, id).raw == value);
}

void compareRegisters(const Json &report) {
    const auto &cases = report.at("original_cases");
    for (const char *edition : {"elf", "windows"}) {
        auto in = inputs("identity");
        in.members["edition"] = text(edition);
        for (const auto &row : cases.at("identity").items) {
            const auto vendor = static_cast<std::uint16_t>(std::stoul(row.at("vendor").text, nullptr, 16));
            in.members["host_bridge_vendor"] = sample(le(vendor, 2));
            const auto &original = row.at("original").at(edition);
            if (original.at("consumed").items.size() == 2) {
                const auto device = std::stoul(row.at("device").text, nullptr, 16);
                in.members["host_bridge_device"] = sample(le(device, 2));
            } else in.members.erase("host_bridge_device");
            const auto result = run("host-bridge-identity", in, vendor);
            expect(result, "adl_selected", original.at("selected").text);
            expect(result, "host_bridge_device_status", original.at("consumed").items.size() == 2 ? "ok" : "not_attempted");
        }
        in = inputs("thermal");
        in.members["edition"] = text(edition);
        for (const auto &row : cases.at("thermal").items) {
            in.members["default_tcc"] = sample(row.at("fixed_sample_le").text);
            expect(run("default-tcc-target", in, 0x8086), "default_tcc", row.at("original").at(edition).at("value").text);
        }
        in = inputs("timings");
        in.members["edition"] = text(edition);
        const auto &rows = cases.at("timing").items;
        for (std::size_t i = 0; i < rows.size(); i += 2) {
            const auto &rf = rows.at(i), &ri = rows.at(i + 1);
            assert(rf.at("bank").text == ri.at("bank").text && rf.at("sequence").text == ri.at("sequence").text);
            in.members["bank"] = rf.at("bank");
            in.members["adl_trfc"] = sample(rf.at("fixed_sample_le").text);
            in.members["adl_trefi"] = sample(ri.at("fixed_sample_le").text);
            const auto result = run("adl-timing-reads", in, 0x8086);
            expect(result, "adl_trfc", rf.at("original").at(edition).at("value").text);
            expect(result, "adl_trefi", ri.at("original").at(edition).at("value").text);
            expect(result, "adl_trfc_ordinal", rf.at("ordinal").text);
            expect(result, "adl_trefi_ordinal", ri.at("ordinal").text);
        }
    }
}

void compareRecordedStates(const Json &report) {
    for (const auto &row : report.at("fixed_snapshot").at("model_cases").items) {
        const std::string &id = row.at("field").text;
        const bool identity = id == "host_bridge_vendor" || id == "host_bridge_device";
        const char *fixture = identity ? "identity" : (id == "default_tcc" ? "thermal" : "timings");
        const char *action = identity ? "host-bridge-identity" : (id == "default_tcc" ? "default-tcc-target" : "adl-timing-reads");
        auto in = inputs(fixture);
        auto record = sample(row.at("captured_le").text);
        record.members["native_length"] = row.at("native_length");
        record.members["status"] = row.at("status");
        in.members[id] = record;
        std::uint16_t vendor = 0x8086;
        if (id == "host_bridge_vendor") {
            in.members.erase("host_bridge_device");
            if (row.at("complete_ok").text == "true")
                vendor = static_cast<std::uint16_t>(capture_json::uint(row.at("value_from_captured_bits"), 65535));
        }
        const auto result = run(action, in, vendor);
        expect(result, id, optional(row.at("value_from_captured_bits")));
        for (const char *property : {"status", "captured_le", "captured_bytes", "native_length", "complete_ok", "payload_coverage", "native_extent"})
            expect(result, id + "_" + property, optional(row.at(property)));
    }
}

std::string edition(const std::string &name) {
    if (name == "peter_kernel.ko") return "legacy-6.8";
    if (name == "peter_kernel_new.ko") return "legacy-6.17";
    assert(name == "peter_kernel_old.ko");
    return "legacy-6.2";
}

void compareModuleReads(const Json &report) {
    auto version = inputs("module-version");
    for (const auto &module : report.at("packaged_modules").members) {
        version.members["edition"] = text(edition(module.first));
        const auto result = run("linux-module-version", version);
        const auto &metadata = module.second.at("modinfo");
        expect(result, "module_version", metadata.at("version").text);
        expect(result, "srcversion", metadata.at("srcversion").text);
        expect(result, "vermagic", metadata.at("vermagic").text);
        expect(result, "caps_callback", "absent");
        auto read = inputs("token");
        read.members["edition"] = version.at("edition");
        for (const auto &row : module.second.at("first_reads").items) {
            const auto n = capture_json::uint(row.at("returned_token_u64"), 65535);
            read.members["requested_bytes"] = row.at("requested_bytes");
            read.members["kernel_return"] = row.at("returned_bytes");
            read.members["captured_le"] = text(le(n, 8));
            const auto token = run("linux-token-first-read", read);
            expect(token, "native_length", row.at("returned_bytes").text);
            expect(token, "token", padded(n));
            expect(token, "token_complete_ok", "true");
        }
    }
    version.members["edition"] = text("project-port");
    expect(run("linux-module-version", version), "module_version", report.at("port_uapi").at("module_version").text);
    for (const auto &row : report.at("original_gui").at("normal_publications").items) {
        const auto &source = row.at("source").text, &value = row.at("published_token_u64").text;
        auto read = inputs("token");
        read.members["edition"] = text(source == "port-model-eight-byte-reply" ? "project-port" : edition(source));
        read.members["requested_bytes"] = row.at("gui_requested_bytes");
        read.members["kernel_return"] = row.at("read_return_bytes");
        read.members["captured_le"] = text(le(std::stoull(value, nullptr, 16), 8));
        expect(run("linux-token-first-read", read), "gui_token", value);
    }
}

std::string capsWire(const Json &reply) {
    return le(capture_json::uint(reply.at("magic"), UINT32_MAX), 4) +
           le(capture_json::uint(reply.at("version"), 65535), 2) + le(capture_json::uint(reply.at("size"), 65535), 2) +
           le(std::stoull(reply.at("features").text, nullptr, 16), 8) + le(capture_json::uint(reply.at("reserved0"), 1), 8) +
           le(capture_json::uint(reply.at("reserved1"), 1), 8);
}

void comparePort(const Json &report) {
    const auto &cases = report.at("typed_port_fixtures");
    for (const auto &row : cases.at("kernel_token_read").items) {
        auto in = inputs("token");
        const auto &i = row.at("input"), &e = row.at("expected");
        in.members["edition"] = text("project-port");
        in.members["requested_bytes"] = i.at("requested_bytes");
        in.members["kernel_return"] = e.at("kernel_return");
        const bool valid = e.at("complete_token").kind != Json::Null;
        in.members["captured_le"] = text(valid ? le(capture_json::uint(e.at("complete_token"), 255), 8) : "");
        const auto result = run("linux-token-first-read", in);
        expect(result, "kernel_return", e.at("kernel_return").text);
        expect(result, "native_length", valid ? "8" : "");
        expect(result, "token_complete_ok", valid ? "true" : "false");
    }
    for (const auto &row : cases.at("kernel_metadata_query").items) {
        auto in = inputs("caps-kernel");
        const auto &i = row.at("input"), &e = row.at("expected");
        in.members["query"] = i.at("command");
        in.members["kernel_status"] = e.at("kernel_status");
        in.members["captured_le"] = text(optional(e.at("wire_hex_if_complete")));
        const auto result = run("linux-port-caps-v1", in);
        expect(result, "kernel_status", e.at("kernel_status").text);
        expect(result, "query_copy_attempted", e.at("copy_attempted").text);
        expect(result, "query_complete_ok", e.at("capture_complete").text);
        if (e.at("capture_complete").text == "true")
            expect(result, "caps_features", padded(i.at("configured_acpi").text == "true" ? "3f" : "2f"));
    }
    for (const auto &row : cases.at("hal_module_negotiation").items) {
        auto in = inputs("caps");
        const auto &i = row.at("input"), &e = row.at("expected");
        auto &query = in.members.at("query");
        query.members["libc_return"] = i.at("ioctl_return");
        query.members["errno"] = i.at("ioctl_errno");
        query.members["captured_le"] = text(capsWire(i.at("reply")));
        const auto &events = e.at("events").items;
        const bool read = std::any_of(events.begin(), events.end(), [](const Json &event) { return event.text == "read-token"; });
        if (read) {
            auto &token = in.members.at("token_read");
            token.members["libc_return"] = i.at("token_read_return");
            token.members["errno"] = i.at("token_read_errno");
            const int n = std::stoi(i.at("token_read_return").text);
            token.members["captured_le"] = text(n >= 0 ? le(std::stoull(i.at("token").text, nullptr, 16), static_cast<unsigned>(n)) : "");
        } else in.members.erase("token_read");
        const auto result = run("linux-port-caps-v1", in);
        expect(result, "hal_status", e.at("status").text);
        expect(result, "validated_features", padded(optional(e.at("validated_features_before_token"))));
        expect(result, "transport_installed", e.at("published_transport").text);
        expect(result, "published_token", optional(e.at("published_token")));
    }
}

void partialCaptures() {
    auto in = inputs("caps");
    const auto full = in.at("query").at("captured_le").text;
    for (unsigned n = 0; n <= 32; ++n) {
        in.members.at("query").members["captured_le"] = text(full.substr(0, n * 2u));
        const auto withToken = run("linux-port-caps-v1", in);
        expect(withToken, "transport_installed", "true");
        expect(withToken, "published_token", "0xfedcba9876543210");
        expect(withToken, "validated_features", n >= 16 ? padded("2f") : "");
        auto cut = in;
        cut.members.erase("token_read");
        const auto stopped = run("linux-port-caps-v1", cut);
        expect(stopped, "transport_installed", "");
        expect(stopped, "validated_features", n == 32 ? padded("2f") : "");
    }
    in = inputs("caps");
    for (unsigned n = 0; n <= 8; ++n) {
        in.members.at("token_read").members["captured_le"] = text(std::string(n * 2u, '0'));
        const auto result = run("linux-port-caps-v1", in);
        expect(result, "hal_status", "0");
        expect(result, "published_token", n == 8 ? padded("0") : "");
    }
    in = inputs("caps-short");
    assert(field(run("linux-port-caps-v1", in), "published_token").display == "none");
    in = inputs("caps");
    in.members.erase("token_read");
    in.members.at("query").members["captured_le"] = text("00");
    const auto bad = run("linux-port-caps-v1", in);
    expect(bad, "hal_status", "-71");
    assert(field(bad, "validated_features").display == "none");
    for (const char *positive : {"2", "2147483647"}) {
        in.members.at("query").members["libc_return"] = parse(positive);
        expect(run("linux-port-caps-v1", in), "hal_status", "-71");
    }
    in = inputs("thermal");
    in.members.at("default_tcc").members["status"] = text("error");
    const auto failed = run("default-tcc-target", in, 0x8086);
    expect(failed, "default_tcc", "100");
    expect(failed, "default_tcc_complete_ok", "false");
    in = inputs("token");
    in.members["kernel_return"] = parse("null");
    const auto unknown = run("linux-token-first-read", in);
    expect(unknown, "token", padded("7"));
    expect(unknown, "gui_token", "");
    expect(unknown, "read_status", "unknown");
    expect(unknown, "native_length", "");
    for (const auto device : {0x4647u, 0x4648u, 0x4660u, 0x4668u, 0x4669u,
                              0xa6ffu, 0xa700u, 0xa77fu, 0xa780u, 0xa781u}) {
        const bool selected = (device & 0xffdfu) == 0x4648u || device == 0x4660u ||
                              (device >= 0xa700u && device <= 0xa780u);
        const auto word = static_cast<std::uint16_t>(device);
        assert(hostBridgeSelectsAdl(0x8086, word) == selected);
        assert(!hostBridgeSelectsAdl(0x1022, word));
    }
}

void deny(const std::string &action, const Json &input, std::uint16_t vendor = 0x8086) {
    try { run(action, input, vendor); }
    catch (const std::invalid_argument &) { ++rejected; return; }
    assert(false);
}

void invalidCaptures() {
    auto in = inputs("thermal");
    for (const char *invalid : {R"({"status":"ok","captured_le":"000"})", R"({"status":"ok","captured_le":"gg"})",
         R"({"status":"ok","captured_le":"000000000000000000"})", R"({"status":"ok","captured_le":"ffaa","native_length":1})",
         R"({"status":"ok","captured_le":"","native_length":9})", R"({"status":"pending","captured_le":"00"})",
         R"({"status":"unavailable","captured_le":"","native_length":0})", R"({"status":"finished","captured_le":""})",
         R"({"status":"ok","captured_le":"","address":0})", R"({"status":"ok"})", R"({"captured_le":""})"}) {
        in.members["default_tcc"] = parse(invalid);
        deny("default-tcc-target", in);
    }
    in = inputs("thermal"); deny("default-tcc-target", in, 0x1022);
    in.members["edition"] = text("project-port"); deny("default-tcc-target", in);
    in = inputs("timings"); deny("adl-timing-reads", in, 0x1022);
    in.members["bank"] = parse("2"); deny("adl-timing-reads", in);
    in = inputs("timings"); in.members.erase("adl_trefi"); deny("adl-timing-reads", in);
    in = inputs("identity"); deny("host-bridge-identity", in, 0x1022);
    in.members["host_bridge_vendor"] = sample("2210"); deny("host-bridge-identity", in, 0x1022);
    in = inputs("module-version"); in.members["edition"] = text("latest"); deny("linux-module-version", in);
    in = inputs("token"); in.members["requested_bytes"] = parse("9"); deny("linux-token-first-read", in);
    in = inputs("token"); in.members["kernel_return"] = parse("-14"); deny("linux-token-first-read", in);
    in = inputs("token"); in.members["edition"] = text("project-port"); deny("linux-token-first-read", in);
    in = inputs("caps-kernel"); in.members["edition"] = text("legacy-6.8"); deny("linux-port-caps-v1", in);
    in = inputs("caps-kernel"); in.members["query"] = text("arbitrary"); deny("linux-port-caps-v1", in);
    in = inputs("caps-kernel"); in.members["kernel_status"] = parse("1"); deny("linux-port-caps-v1", in);
    in = inputs("caps"); in.members.at("query").members["captured_le"] = text("ff"); deny("linux-port-caps-v1", in);
    in = inputs("caps"); in.members.at("query").members["errno"] = parse("13"); deny("linux-port-caps-v1", in);
    in = inputs("caps"); in.members.at("query").members["libc_return"] = parse("-1"); deny("linux-port-caps-v1", in);
    in = inputs("caps"); in.members.at("query").members["libc_return"] = parse("2147483648"); deny("linux-port-caps-v1", in);
    in = inputs("caps"); in.members.at("token_read").members["libc_return"] = parse("7"); deny("linux-port-caps-v1", in);
    in = inputs("caps-kernel"); in.members["offset"] = parse("0"); deny("linux-port-caps-v1", in);
    deny("host-register-read", inputs("thermal"));
}

void publicFixtures() {
    struct Example { const char *name, *id, *value; };
    const Example examples[] = {
        {"module-version", "module_version", "1.0.0"}, {"token", "gui_token", "0x0000000000000007"},
        {"caps", "published_token", "0xfedcba9876543210"}, {"caps-kernel", "caps_features", "0x000000000000003f"},
        {"caps-short", "hal_status", "-5"}, {"identity", "adl_selected", "true"},
        {"timings", "adl_trefi", "31200"}, {"thermal", "default_tcc", "100"}
    };
    for (const auto &e : examples) {
        const auto wire = fixtureFile(e.name);
        const auto result = decodeBoardPanelCapture(wire);
        assert(!result.error && result.board == "global" && result.panelTextEdits.empty());
        expect(result, e.id, e.value);
        ++publicCaptures;
        const auto edit = simulateBoardPanelEdit(wire, {{"unregistered", "1"}});
        assert(edit.error && edit.fields.empty());
        ++rejected;
    }
}
} // namespace

int main() {
    const auto registerReport = parse(file("docs/validation/r7-global-registers-rea.json"));
    const auto moduleReport = parse(file("docs/validation/r7-global-ioctl-rea.json"));
    compareRegisters(registerReport);
    compareRecordedStates(registerReport);
    compareModuleReads(moduleReport);
    comparePort(moduleReport);
    partialCaptures();
    invalidCaptures();
    publicFixtures();
    std::cout << direct << " direct host captures, " << publicCaptures << " public fixture captures, "
              << rejected << " rejected inputs/edits\n";
}
