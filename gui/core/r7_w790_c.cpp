// SPDX-License-Identifier: GPL-2.0-only
#include "r7_w790_c.h"
#include "board_panel.h"
#include "bounded_json.h"

#include <array>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using capture_json::uint;
using WordPair = std::array<unsigned, 2>;

const char *const chips[] = {"vrm152c", "vrm1528"};
const char *const quantities[] = {"VMin", "VMax"};
const char *const keys[] = {"vmin", "vmax"};
struct Rail {
    const char *key, *title;
    const char *edits[2];
};
const Rail rails[] = {
    {"vcore", "VCore_1.8V_In", {"lineEdit", "lineEdit_2"}},
    {"fivra", "FIVRA_1.8V_In", {"lineEdit_4", "lineEdit_5"}},
    {"faon", "FAON_1.0v_In", {"lineEdit_10", "lineEdit_11"}},
    {"ehv", "EHV_1.8v_In", {"lineEdit_7", "lineEdit_8"}}
};

struct ModeProbe {
    bool accepted;
    unsigned page, busy;
    int mode; // A null scalar marks the point where the capture ends.

    // legacy_quirk w790_dialog_vout_exponent_always_negative.
    int exponent() const { return (mode & 31) - 32; }
};

ModeProbe readProbe(const Json &in) {
    check(in.kind == Json::Object && in.members.size() == 4, "Expected W790 controller probe inputs");
    const auto &accepted = in.at("select_zero_accepted");
    check(accepted.kind == Json::Boolean, "Expected a W790 page selection result");
    const unsigned initial = uint(in.at("initial_page"), 1);
    const unsigned busy = uint(in.at("busy_before_ready"), std::numeric_limits<unsigned>::max());
    const auto &modes = in.at("vout_mode_by_page");
    check(modes.kind == Json::Array && modes.items.size() == 2, "Expected VOUT_MODE for pages zero and one");
    std::array<int, 2> bytes{};
    for (std::size_t p = 0; p < bytes.size(); ++p)
        bytes[p] = modes.items[p].kind == Json::Null ? -1 : static_cast<int>(uint(modes.items[p], 255));
    const bool selected = accepted.text == "true";
    const unsigned page = selected ? 0u : initial;
    return {selected, page, busy, bytes[page]};
}

std::array<WordPair, 4> readWords(const Json &in) {
    std::array<WordPair, 4> values{};
    check(in.kind == Json::Object && in.members.size() == values.size(), "Expected four named W790 voltage rails");
    for (std::size_t row = 0; row < values.size(); ++row) {
        const auto &pair = in.at(rails[row].key);
        check(pair.kind == Json::Object && pair.members.size() == 2, "Expected VMin and VMax words for a W790 rail");
        for (std::size_t k = 0; k < values[row].size(); ++k)
            values[row][k] = uint(pair.at(keys[k]), 65535);
    }
    return values;
}

std::string millivoltText(float value) {
    // The original read-settings routine widens each scalar float to double.
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setprecision(std::numeric_limits<double>::max_digits10) << static_cast<double>(value);
    return out.str();
}
}

void decodeR7W790C(const Json &in, BoardPanelResult &result, const std::map<std::string, std::string> *overrides) {
    check(result.board == "w790" && result.action == "vrm-voltage-startup" && !overrides,
          "Expected a read-only W790 VRM voltage startup capture");
    const bool hasWords = in.has("first_refresh_words");
    check(in.kind == Json::Object && in.members.size() == (hasWords ? 3u : 2u), "Unexpected W790 VRM startup input");
    const auto &build = in.at("source_build");
    check(build.kind == Json::String && (build.text == "linux-1506" || build.text == "windows-1506"),
          "Expected an original W790 software build");
    const auto &devices = in.at("devices");
    check(devices.kind == Json::Object && devices.members.size() == 2, "Expected named vrm152c and vrm1528 devices");
    const std::array<ModeProbe, 2> probes{{readProbe(devices.at(chips[0])), readProbe(devices.at(chips[1]))}};
    check(hasWords || probes[0].mode < 0 || probes[1].mode < 0, "Expected words for the first W790 VRM refresh");
    const auto words = hasWords ? readWords(in.at("first_refresh_words")) : std::array<WordPair, 4>{};

    result.panel = "w790_vrm_module";
    for (std::size_t chip = 0; chip < probes.size(); ++chip) {
        const auto &probe = probes[chip];
        const std::string name = chips[chip];
        const std::string page = std::to_string(probe.page);
        result.fields.emplace_back(name + "_mode_page", name + " VOUT_MODE selected page",
                                   probe.accepted ? "accepted" : "refused", page);
        result.fields.emplace_back(name + "_mode_polls", name + " VOUT_MODE status polls (raw busy count)",
                                   std::to_string(probe.busy), std::to_string(1ULL + probe.busy));
        if (probe.mode < 0) {
            result.fields.emplace_back("capture_state", "Constructor capture state", name + "/page" + page, "waiting-mode");
            result.detail = "W790 VRM Tuners awaits the captured " + name + " VOUT_MODE byte.";
            return;
        }
        const std::string byte = std::to_string(probe.mode);
        result.fields.emplace_back(name + "_mode_format", name + " VOUT_MODE format", byte, std::to_string(probe.mode >> 5));
        result.fields.emplace_back(name + "_mode_exponent", name + " VOUT_MODE exponent", byte, std::to_string(probe.exponent()));
    }

    result.fields.emplace_back("first_refresh", "W790 VRM Tuners", "w790_vrm_module::refresh", "First refresh");
    std::array<std::array<float, 2>, 4> millivolts{};
    for (std::size_t chip = 0; chip < probes.size(); ++chip) {
        // legacy_quirk w790_dialog_single_mode_scales_both_pages.
        const float scale = std::ldexp(1.0f, probes[chip].exponent());
        for (std::size_t page = 0; page < 2; ++page) {
            const std::size_t row = chip * 2 + page;
            const auto &rail = rails[row];
            for (std::size_t k = 0; k < words[row].size(); ++k) {
                const unsigned word = words[row][k];
                millivolts[row][k] = (static_cast<float>(word) * scale) * 1000.0f;
                result.fields.emplace_back(std::string(rail.key) + "_" + keys[k] + "_readback",
                                           std::string(rail.title) + " returned " + quantities[k] + " (mV), " +
                                               chips[chip] + " page " + std::to_string(page),
                                           std::to_string(word), millivoltText(millivolts[row][k]));
            }
        }
        // legacy_quirk w790_dialog_bc_rows_display_be. After this chip's two
        // pages return, the original Qt setters always consume vrm152c's data.
        for (std::size_t page = 0; page < 2; ++page) {
            const auto &rail = rails[chip * 2 + page];
            for (std::size_t k = 0; k < words[page].size(); ++k) {
                std::string label = std::string(rail.title) + " " + quantities[k] + " (mV), original display";
                if (chip == 1) label += std::string(" from ") + rails[page].title;
                result.fields.emplace_back(rail.edits[k], label, std::to_string(words[page][k]),
                                           std::to_string(static_cast<unsigned>(millivolts[page][k])));
            }
        }
    }
    result.fields.emplace_back("capture_state", "First refresh state", "w790_vrm_module::refresh", "returned");
    result.detail = "W790 VRM Tuners read all four rails. Its FAON and EHV controls display VCore and FIVRA respectively.";
}
} }
