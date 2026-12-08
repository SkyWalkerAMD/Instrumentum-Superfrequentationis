// SPDX-License-Identifier: GPL-2.0-only
#include "r7_global_bus.h"
#include "board_ec.h"
#include "board_panel.h"

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using Bytes = std::vector<std::uint8_t>;

enum class Conversion { Offset, McVccd, Ocp, Fivra };
struct Channel {
    const char *widget, *caption, *deviceCommand;
    unsigned width;
    Conversion conversion;
    int base;
};

// The same command 22/01 feeds different PCH labels on the two motherboards.
const Channel w790Pch1{"label_13", "PCH_V082", "22/01", 1, Conversion::Offset, 820};
const Channel w790Pch2{"label_14", "PCH_V105", "22/02", 1, Conversion::Offset, 1050};
const Channel w790Vnn{"label_16", "VNN Main", "22/03", 1, Conversion::Offset, 1020};
const Channel mcVccd{"label_12", "MC_VCCD", "c4/4c page 20", 2, Conversion::McVccd, 1100};
const Channel w890Pch1{"label_14", "PCH_V105", "22/01", 1, Conversion::Offset, 1050};
const Channel w890Pch2{"label_13", "PCH_V082", "22/02", 1, Conversion::Offset, 820};
const Channel w890Vnn{"label_16", "VNN Main", "20/03", 1, Conversion::Offset, 1020};
const Channel cpu3v3{"label_20", "CPU 3.3V", "20/02", 1, Conversion::Offset, 3300};
const Channel pch1v8{"label_22", "PCH_V18A", "20/01", 1, Conversion::Offset, 1800};
const Channel vcoreOcp{"label_26", "VCore OCP", "be/46", 2, Conversion::Ocp, 0};
const Channel fivraIn{"label_9", "FIVRA_1.8V_In", "a4/cd page 01 (GNR)", 4, Conversion::Fivra, 0};

struct Profile {
    const char *name, *action, *panel;
    std::vector<const Channel *> reads;
    std::vector<std::size_t> publication;
};

const Profile &profileFor(const std::string &action, const Json &name) {
    static const Profile profiles[] = {
        {"w790-motherboard-rails", "ec-rail-telemetry", "w790_mb",
         {&w790Pch1, &w790Pch2, &w790Vnn, &mcVccd}, {3, 0, 1, 2}},
        {"w890-motherboard-rails", "ec-rail-telemetry", "w890_mb",
         {&w890Pch1, &w890Pch2, &w890Vnn, &cpu3v3, &pch1v8}, {1, 0, 2, 3, 4}},
        {"w890-pch-v105", "smbus-telemetry", "w890_mb", {&w890Pch1}, {0}},
        {"w790-vcore-ocp", "smbus-telemetry", "w790_mb", {&vcoreOcp}, {0}},
        {"w890-fivra-input", "smbus-telemetry", "w890_mb", {&fivraIn}, {0}}
    };
    for (const auto &profile : profiles)
        if (action == profile.action && capture_json::equals(name, Json::String, profile.name)) return profile;
    throw std::invalid_argument("Unknown fixed EC telemetry profile for this action");
}

Bytes bytes(const Json &value, std::size_t maximum) {
    check(value.kind == Json::Array && value.items.size() <= maximum, "Invalid fixed EC telemetry byte sequence");
    Bytes output;
    for (const auto &n : value.items) output.push_back(static_cast<std::uint8_t>(capture_json::uint(n, 255)));
    return output;
}

std::string hexBytes(const Bytes &bytes) {
    const char digits[] = "0123456789abcdef";
    std::string text;
    for (auto byte : bytes) {
        text += digits[byte >> 4];
        text += digits[byte & 15];
    }
    return text;
}

unsigned littleWord(const Bytes &bytes, std::size_t i) {
    return unsigned(bytes[i]) | (unsigned(bytes[i + 1]) << 8);
}

struct Read {
    std::string boundary = "status", pollExit = "status-unobserved", status, payload, rawReturn, staged;
    unsigned launches = 0, polls = 0, delays = 0, bytesObserved = 0, lengthSetups = 0;
};

void decodePayload(const Channel &channel, const Bytes &data, Read &read) {
    read.rawReturn = channel.width == 1 ? std::to_string(data[0]) :
                     channel.width == 2 ? std::to_string(littleWord(data, 0)) : read.payload;
    switch (channel.conversion) {
    case Conversion::Offset:
        read.staged = std::to_string(boardEcDisplayValue(channel.base, data[0]));
        break;
    case Conversion::McVccd:
        read.staged = std::to_string(channel.base + static_cast<int>((littleWord(data, 0) >> 6) * 5u / 4u));
        break;
    case Conversion::Ocp:
        read.staged = std::to_string(littleWord(data, 0) & 0xfffu);
        break;
    case Conversion::Fivra: {
        const unsigned code = littleWord(data, 2) & 0xfffu;
        read.staged = std::to_string(code == 0 ? 0u : (code + 49u) * 10u);
        break;
    }
    }
}

// Rd_ECSMB_{Byte,Word,Block}, ELF 3a4180/3a4250/3a55f0, PE 28db10/28df20/28d7c0.
// All three readers consume the same finite status transcript. available_data is a
// fixture value at the data registers. Only reaching those registers observes it.
Read readTelemetry(const Json &row, const Channel &channel) {
    check(row.kind == Json::Object && capture_json::equals(row.at("control"), Json::String, channel.widget),
          "Expected the next fixed telemetry control in read order");
    Read read;
    if (row.has("denied")) {
        check(row.members.size() == 2 && capture_json::equals(row.at("denied"), Json::Boolean, "true"),
              "A denied mock read accepts only its control and denied flag");
        read.boundary = read.pollExit = "mock-denied";
        return read;
    }
    check(row.members.size() == 3, "Expected a control, status and available_data in a fixed telemetry read");
    const auto status = bytes(row.at("status"), 103);
    const auto data = bytes(row.at("available_data"), channel.width);
    const bool block = channel.width == 4;
    read.status = hexBytes(status);
    read.launches = 1;
    read.lengthSetups = block ? 1u : 0u;
    unsigned sample = 0;
    for (auto byte : status) {
        ++read.polls;
        ++sample;
        const bool ready = (byte & 0x80u) != 0;
        // legacy_quirk word_ready_on_poll_51_reissues: the next attempt starts with a fresh sample count.
        if (ready && sample == 51) {
            ++read.launches;
            if (block) ++read.lengthSetups;
            sample = 0;
        } else if (ready || sample == 52) {
            // legacy_quirk word_timeout_uses_return_registers: an expired busy loop can still return a payload.
            check(read.polls == status.size(), "Extra EC status after the data registers were reached");
            read.pollExit = ready ? "ready" : "poll-limit";
            if (block) ++read.lengthSetups;
            read.payload = hexBytes(data);
            read.bytesObserved = static_cast<unsigned>(data.size());
            if (data.size() < channel.width) {
                read.boundary = "data";
            } else {
                read.boundary = "returned";
                decodePayload(channel, data, read);
            }
            break;
        } else {
            ++read.delays;
        }
    }
    return read;
}

void field(BoardPanelResult &r, const std::string &id, const std::string &label, const std::string &value) {
    r.fields.emplace_back(id, label, value, value);
}

void showRead(BoardPanelResult &r, const Channel &channel, const Read &read) {
    const std::string id = std::string(channel.widget) + "_";
    const std::string caption = std::string(channel.caption) + " ";
    const char *reader = channel.width == 1 ? "Rd_ECSMB_Byte" : channel.width == 2 ? "Rd_ECSMB_Word" : "Rd_ECSMB_Block";
    r.fields.emplace_back(id + "source", caption + "device / command (hex)", channel.deviceCommand, reader);
    r.fields.emplace_back(id + "status", caption + "status bytes / poll exit", read.status, read.pollExit);
    field(r, id + "counts", caption + "launches / polls / delays",
          std::to_string(read.launches) + "/" + std::to_string(read.polls) + "/" + std::to_string(read.delays));
    r.fields.emplace_back(id + "payload", caption + "observed data bytes (hex)", read.payload,
                          std::to_string(read.bytesObserved) + "/" + std::to_string(channel.width));
    const char *stagedLabel = channel.conversion == Conversion::Ocp ? "staged 12-bit OCP" : "staged mV";
    r.fields.emplace_back(id + "return", caption + "reader return / " + stagedLabel, read.rawReturn, read.staged);
    if (channel.width == 4)
        field(r, id + "length_setups", "Four-byte length setups in the read helper", std::to_string(read.lengthSetups));
    if (channel.conversion == Conversion::McVccd && read.launches != 0)
        field(r, "mc_read_envelope", "MC_VCCD read envelope",
              read.boundary == "returned" ? "hold select-read-page restore" : "hold select-read-page");
}
}

void decodeR7GlobalBus(const Json &inputs, BoardPanelResult &r,
                       const std::map<std::string, std::string> *overrides) {
    check(r.board == "global" && r.pciVendor == 0x8086 && (!overrides || overrides->empty()),
          "Fixed EC telemetry requires an Intel, read-only global capture");
    const bool hasCut = inputs.has("cut");
    check(inputs.kind == Json::Object && inputs.members.size() == (hasCut ? 5u : 4u),
          "Unknown or missing EC telemetry input member");
    const auto &profile = profileFor(r.action, inputs.at("profile"));
    const auto &source = inputs.at("source_build");
    const bool windows = capture_json::equals(source, Json::String, "windows-1506");
    check(windows || capture_json::equals(source, Json::String, "linux-1506"), "Unknown EC telemetry source build");
    const auto &prior = inputs.at("prior_labels");
    check(prior.kind == Json::Object && prior.members.size() == profile.reads.size(),
          "Expected prior text for every named telemetry label");
    for (const auto *channel : profile.reads)
        check(prior.at(channel->widget).kind == Json::String, "Expected prior EC telemetry label text");
    const auto &rows = inputs.at("reads");
    check(rows.kind == Json::Array && rows.items.size() <= profile.reads.size(), "Invalid EC telemetry read prefix");

    std::vector<Read> observed;
    std::string outcome = "returned";
    unsigned entered = 0;
    for (const auto &row : rows.items) {
        check(outcome == "returned", "Telemetry recording continues after a stopped read");
        const auto &channel = *profile.reads[observed.size()];
        observed.push_back(readTelemetry(row, channel));
        const auto &read = observed.back();
        if (read.launches) ++entered;
        if (read.boundary != "returned") outcome = read.boundary + "/" + channel.widget;
    }
    if (outcome == "returned" && observed.size() < profile.reads.size())
        outcome = std::string("before-read/") + profile.reads[observed.size()]->widget;

    bool cutPch = false, cutOcp = false;
    if (hasCut) {
        check(outcome == "returned", "The telemetry read prefix ended before the requested panel boundary");
        const auto &cut = inputs.at("cut");
        cutPch = capture_json::equals(cut, Json::String, "before-pch-v105-setter") &&
                 (r.action == "ec-rail-telemetry" || profile.reads.front() == &w890Pch1);
        cutOcp = capture_json::equals(cut, Json::String, "before-final-ocp") && profile.reads.front() == &fivraIn;
        check(cutPch || cutOcp, "Unobserved panel cutoff for this telemetry profile");
        if (cutOcp) outcome = "before-final-ocp";
    }

    r.panel = profile.panel;
    std::string published;
    for (auto index : profile.publication) {
        const auto &channel = *profile.reads[index];
        if (cutPch && std::string(channel.widget) == "label_14") outcome = "before-setter/PCH_V105";
        if (outcome == "returned") {
            if (!published.empty()) published += ' ';
            published += channel.widget;
            r.fields.emplace_back(channel.widget, channel.caption, observed[index].rawReturn, observed[index].staged);
        } else {
            r.fields.emplace_back(channel.widget, channel.caption, "", prior.at(channel.widget).text);
        }
    }
    field(r, "profile", "Fixed original telemetry profile", profile.name);
    r.fields.emplace_back("payload_provenance", "Payload source / electrical freshness",
                          "finite mock data registers", "unverified");
    r.fields.emplace_back("source_build", "Original EC reader", source.text,
                          windows ? "PE, bank zero selected at reader entry" : "ELF, bank zero passed to each EC callback");
    field(r, "bank_selects", "Explicit bank-zero selects in the mock trace", std::to_string(windows ? entered : 0u));
    for (std::size_t i = 0; i < observed.size(); ++i) showRead(r, *profile.reads[i], observed[i]);
    field(r, "published_controls", "Named Qt setters in observed order", published);
    if (r.panel == "w890_mb")
        field(r, "qt_setters", "All Qt setters in the fixed W890 refresh",
              outcome == "returned" ? "19" : cutPch ? "15" : "0");
    field(r, "outcome", "Refresh boundary", outcome);
    r.detail = "Offline telemetry from finite mock replies. Unpublished labels retain the supplied prior text.";
}
} }
