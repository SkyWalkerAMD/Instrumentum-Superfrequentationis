// SPDX-License-Identifier: GPL-2.0-only
#include "r7_w890_b.h"
#include "board_ec.h"
#include "board_panel.h"
#include <array>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using capture_json::uint;

struct Rail {
    const char *control, *caption;
    unsigned address, command;
    int base;
};

// w890_mb::refresh, ELF 0xa3e080 and PE 0xd66680. SetupUi member offsets
// differ across editions, but these object names, captions and read order agree.
const std::array<Rail, 5> rails{{
    {"label_14", "PCH_V105", 0x22, 1, 1050}, {"label_13", "PCH_V082", 0x22, 2, 820},
    {"label_16", "VNN Main", 0x20, 3, 1020}, {"label_20", "CPU 3.3V", 0x20, 2, 3300},
    {"label_22", "PCH_V18A", 0x20, 1, 1800}
}};
const std::array<std::size_t, 5> publicationOrder{{1, 0, 2, 3, 4}};

struct ByteRead {
    std::size_t launches = 1, polls = 0, delays = 0;
    bool reachedData = false, ready = false;
    std::string raw, staged;
};

ByteRead readRail(const Json &row, const Rail &rail) {
    check(row.kind == Json::Object && row.members.size() == 5 &&
          capture_json::equals(row.at("label"), Json::String, rail.control) &&
          uint(row.at("address"), 255) == rail.address && uint(row.at("command"), 255) == rail.command,
          "Expected the next fixed W890 EC rail, address and command");
    const auto &status = row.at("status");
    check(status.kind == Json::Array, "Expected a sequence of captured W890 EC status bytes");
    ByteRead read;
    unsigned busy = 0;
    for (const auto &byte : status.items) {
        check(!read.reachedData, "Extra W890 EC status after the data register was reached");
        ++read.polls;
        read.ready = (uint(byte, 255) & 0x80u) != 0;
        // legacy_quirk w790_rail_ec_byte_timeout: both boards use Rd_ECSMB_Byte.
        // Ready on poll 51 repeats the fixed launch. A 52nd busy poll proceeds to data.
        if (read.ready && busy == 50) {
            ++read.launches;
            busy = 0;
        } else if (read.ready || busy == 51) {
            read.reachedData = true;
        } else {
            ++busy;
            ++read.delays;
        }
    }
    const auto &data = row.at("data_reg4");
    if (data.kind != Json::Null) {
        check(read.reachedData, "W890 EC data precedes completion of its status transcript");
        const auto byte = static_cast<std::uint8_t>(uint(data, 255));
        read.raw = std::to_string(byte);
        read.staged = std::to_string(boardEcDisplayValue(rail.base, byte));
    }
    return read;
}

void countField(BoardPanelResult &result, const char *id, const char *label, std::size_t count) {
    const auto value = std::to_string(count);
    result.fields.emplace_back(id, label, value, value);
}
}

void decodeR7W890B(const Json &inputs, BoardPanelResult &result,
                   const std::map<std::string, std::string> *overrides) {
    check(result.action == "board-ec-rails-refresh" && (!overrides || overrides->empty()),
          "Expected the read-only W890 EC rail refresh");
    const bool cutGetter = inputs.has("before_vrm_return");
    const bool cutSetter = inputs.has("after_qt_setters");
    check(inputs.kind == Json::Object && !(cutGetter && cutSetter) &&
          inputs.members.size() == (cutGetter || cutSetter ? 4u : 3u), "Unexpected W890 EC rail capture members");
    const auto &build = inputs.at("source_build");
    const bool windows = capture_json::equals(build, Json::String, "windows-1506");
    check(windows || capture_json::equals(build, Json::String, "linux-1506"), "Unknown W890 EC rail source build");
    const auto &prior = inputs.at("prior_labels");
    check(prior.kind == Json::Object && prior.members.size() == rails.size(),
          "Expected prior text for the five named W890 EC labels");
    for (const auto &rail : rails)
        check(prior.at(rail.control).kind == Json::String, "Expected a W890 EC label text");
    const auto &reads = inputs.at("reads");
    check(reads.kind == Json::Array && reads.items.size() <= rails.size(), "Expected up to five W890 EC rail reads");

    std::vector<ByteRead> observed;
    std::size_t returned = 0;
    std::string rawList, stagedList;
    for (const auto &row : reads.items) {
        check(returned == observed.size(), "A W890 EC read follows an incomplete rail");
        observed.push_back(readRail(row, rails[returned]));
        const auto &read = observed.back();
        if (read.raw.empty()) continue;
        if (returned != 0) { rawList += ' '; stagedList += ' '; }
        rawList += read.raw;
        stagedList += read.staged;
        ++returned;
    }

    unsigned getterCalls = 0, getterReturns = 0, setters = 0;
    std::string boundary;
    if (returned < rails.size()) {
        check(!cutGetter && !cutSetter, "The W890 EC capture ended before the specified later boundary");
        if (returned == observed.size()) boundary = "capture-ended-before-next-read";
        else boundary = observed.back().reachedData ? "capture-ended-at-data" : "capture-ended-at-status";
    } else if (cutGetter) {
        getterCalls = uint(inputs.at("before_vrm_return"), 14);
        check(getterCalls > 0, "W890 VRM getter ordinals start at one");
        getterReturns = getterCalls - 1;
        boundary = "before-getter-return";
    } else {
        getterCalls = getterReturns = 14;
        setters = cutSetter ? uint(inputs.at("after_qt_setters"), 18) : 19u;
        boundary = cutSetter ? "before-qt-setter" : "returned";
    }

    result.panel = "w890_mb";
    const unsigned published = setters > 14 ? setters - 14 : 0;
    for (std::size_t i = 0; i < publicationOrder.size(); ++i) {
        const auto index = publicationOrder[i];
        const Rail &rail = rails[index];
        if (i < published)
            result.fields.emplace_back(rail.control, rail.caption, observed[index].raw, observed[index].staged);
        else
            result.fields.emplace_back(rail.control, rail.caption, "", prior.at(rail.control).text);
    }
    result.fields.emplace_back("staged", "Staged EC values in read order", rawList, stagedList);
    result.fields.emplace_back("source_build", "EC byte helper", build.text,
                               windows ? "PE selector 0xff = 0x00" : "ELF bank argument 0");
    // The PE selects its bank once per helper entry, even if the fixed command is reissued.
    countField(result, "selector_writes", "Explicit selector writes at the EC callback", windows ? observed.size() : 0);
    for (std::size_t i = 0; i < observed.size(); ++i) {
        const auto &read = observed[i];
        const auto &rail = rails[i];
        const auto counts = "launches=" + std::to_string(read.launches) + " polls=" + std::to_string(read.polls) +
                            " delays=" + std::to_string(read.delays);
        const char *state = !read.reachedData ? "Awaiting status" : read.raw.empty() ? "Awaiting data" :
                            read.ready ? "Ready" : "Busy limit reached";
        result.fields.emplace_back(std::string(rail.control) + "_poll", std::string(rail.caption) + " EC read",
                                   counts, state);
    }
    countField(result, "ec_byte_returns", "EC byte helpers returned", returned);
    countField(result, "vrm_getter_calls", "Subsequent VRM getters entered", getterCalls);
    countField(result, "vrm_getter_returns", "Subsequent VRM getters returned", getterReturns);
    countField(result, "qt_setters", "Qt label setters observed", setters);
    result.fields.emplace_back("outcome", "Refresh boundary", boundary, boundary);
    result.detail = "W890 EC refresh published " + std::to_string(published) + " of 5 rail labels.";
}
} }
