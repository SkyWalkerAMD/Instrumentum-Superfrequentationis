// SPDX-License-Identifier: GPL-2.0-only
#include "r4_w790_b.h"
#include "board_ec.h"
#include "board_qt_integer.h"

#include <array>
#include <iomanip>
#include <locale>
#include <sstream>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;

struct Rail {
    const char *edit, *label, *name;
    std::uint32_t base;
};
const std::array<Rail, 3> rails{{
    {"lineEdit_6", "label_13", "PCH_V082", 820},
    {"lineEdit_7", "label_14", "PCH_V105", 1050},
    {"lineEdit_8", "label_16", "VNN Main", 1020}
}};

std::uint8_t writeByte(std::uint32_t value, std::uint32_t base, bool windows) {
    // Tool.exe RVA 0xd5b597 sets the ceiling used by all three unsigned comparisons.
    if (windows && value > 1800) value = 1800;
    // legacy_quirk w790_rail_offset_byte_wrap: Linux JG tests a signed register after QString::toUInt;
    // both differences and division are unsigned. The uncapped magnitude is
    // narrowed to DL, so an upward offset of 1280 writes negative zero.
    const bool below = value < base || value > static_cast<std::uint32_t>(INT32_MAX);
    const auto steps = (below ? base - value : value - base) / 10u;
    return static_cast<std::uint8_t>(below ? (steps | 0x80u) : steps);
}

std::string transferText(std::size_t command, unsigned byte) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "SMB[0x22 cmd=0x" << std::hex << std::setfill('0') << std::setw(2) << command
        << "]=0x" << std::setw(2) << byte;
    return out.str();
}

struct EcPoll {
    unsigned requests = 1, samples = 0, sleeps = 0, data = 0;
    bool ready = false;
};

EcPoll decodePoll(const Json &input, bool read) {
    EcPoll poll;
    if (input.kind == Json::Null) return poll;
    check(input.kind == Json::Object && input.members.size() == (read ? 2u : 1u),
          "W790 EC poll needs status samples and, for a read, the final data register");
    if (read) poll.data = capture_json::uint(input.at("data_reg4"), 255);
    const auto &samples = input.at("status");
    check(samples.kind == Json::Array, "Expected W790 EC status register samples");
    unsigned counter = 0;
    for (const auto &sample : samples.items) {
        ++poll.samples;
        poll.ready = (capture_json::uint(sample, 255) & 0x80) != 0;
        // legacy_quirk w790_rail_ec_byte_timeout: ready at counter 50 reissues the
        // command; 52 busy samples still return register 4 (reads) or void (writes).
        if (poll.ready && counter == 50) {
            ++poll.requests;
            counter = 0;
        } else if (poll.ready || counter == 51) {
            check(poll.samples == samples.items.size(), "Extra W790 EC status after the helper returned");
            return poll;
        } else {
            ++counter;
            ++poll.sleeps;
        }
    }
    throw std::invalid_argument("Truncated W790 EC status before the helper returned");
}

void appendPoll(const EcPoll &poll, const Rail &rail, bool read, BoardPanelResult &result) {
    if (!poll.samples) return;
    const std::string counts = "requests=" + std::to_string(poll.requests) + " status_reads=" +
        std::to_string(poll.samples) + " sleep_calls_100=" + std::to_string(poll.sleeps);
    result.fields.emplace_back(read ? rail.label : rail.edit, std::string(rail.name) + (read ? " read poll" : " write poll"),
                               counts, poll.ready ? "Ready" : "Status timed out");
}
}

std::map<std::string, std::string> decodeW790RailsApply(const Json &inputs, BoardPanelResult &result,
                                                        const std::map<std::string, std::string> *overrides) {
    bool windows = false;
    if (inputs.has("source_build")) {
        const auto &build = inputs.at("source_build");
        windows = capture_json::equals(build, Json::String, "windows-1506");
        check(windows || capture_json::equals(build, Json::String, "linux-1506"),
              "Unknown W790 rail Apply source build");
    }
    const auto &form = inputs.at("edits");
    check(form.kind == Json::Object && form.members.size() == rails.size(),
          "Expected the three W790 rail edit controls");
    std::map<std::string, std::string> edits;
    for (const auto &rail : rails) {
        const auto &text = form.at(rail.edit);
        check(text.kind == Json::String, "Expected W790 rail edit text");
        edits.emplace(rail.edit, text.text);
    }
    if (overrides) for (const auto &entry : *overrides) {
        check(edits.count(entry.first) != 0, "Unknown W790 rail edit control");
        edits.at(entry.first) = entry.second;
    }

    const auto &device = inputs.at("device");
    auto bytes = boardEcReadBytes(device, {{0x22, 1}, {0x22, 2}, {0x22, 3}});
    std::array<bool, 3> accepted{{true, true, true}};
    if (device.has("accepts_writes")) {
        const auto &outcomes = device.at("accepts_writes");
        check(outcomes.kind == Json::Array && outcomes.items.size() == accepted.size(),
              "Expected one simulated write outcome per W790 rail");
        for (std::size_t i = 0; i < accepted.size(); ++i) {
            check(outcomes.items[i].kind == Json::Boolean, "Expected a Boolean W790 rail write outcome");
            accepted[i] = outcomes.items[i].text == "true";
        }
    }
    std::array<EcPoll, 3> writePolls, readPolls;
    if (device.has("ec_polling")) {
        check(!windows, "EC status replay requires the W790 Linux helper");
        const auto &polling = device.at("ec_polling");
        check(polling.kind == Json::Object && polling.members.size() == 2, "Expected W790 read and write poll arrays");
        const auto &writes = polling.at("write");
        const auto &reads = polling.at("read");
        check(writes.kind == Json::Array && reads.kind == Json::Array &&
              writes.items.size() == rails.size() && reads.items.size() == rails.size(),
              "Expected three W790 read and write poll slots");
        for (std::size_t i = 0; i < rails.size(); ++i) {
            writePolls[i] = decodePoll(writes.items[i], false);
            check(!writePolls[i].samples || !edits.at(rails[i].edit).empty(),
                  "A W790 EC write poll requires a nonempty effective edit");
            readPolls[i] = decodePoll(reads.items[i], true);
        }
    }

    result.panel = "w790_mb";
    for (std::size_t i = 0; i < rails.size(); ++i) {
        const auto &rail = rails[i];
        const auto &text = edits.at(rail.edit);
        if (text.empty()) continue;
        // legacy_quirk w790_rail_unchecked_qt_input: invalid nonempty text still takes the zero-value write path.
        const auto byte = writeByte(static_cast<std::uint32_t>(boardQtEditNumber(text, false)), rail.base, windows);
        if (accepted[i]) bytes[i] = byte;
        result.fields.emplace_back(rail.edit, std::string(rail.name) + " write", transferText(i + 1, byte),
                                   accepted[i] ? "Accepted by simulation" : "Rejected by simulation");
        appendPoll(writePolls[i], rail, false, result);
    }
    // legacy_quirk w790_rail_applied_after_refusal: both slots display Applied! before refresh, including when
    // every edit was empty or a returning simulated write left the old byte intact.
    result.fields.emplace_back("pushButton", "Write", "", "Applied!");
    for (std::size_t i = 0; i < rails.size(); ++i) {
        appendPoll(readPolls[i], rails[i], true, result);
        if (readPolls[i].samples) bytes[i] = static_cast<std::uint8_t>(readPolls[i].data);
    }
    for (std::size_t i = 0; i < rails.size(); ++i) {
        const auto &rail = rails[i];
        result.fields.emplace_back(rail.label, rail.name, std::to_string(bytes[i]),
                                   std::to_string(boardEcDisplayValue(static_cast<int>(rail.base), bytes[i])));
    }
    return edits;
}

} }
