// SPDX-License-Identifier: GPL-2.0-only
#include "r5_w890_b.h"
#include "board_panel.h"
#include "board_qt_integer.h"
#include "bounded_json.h"
#include "r5_w890_a.h"
#include <algorithm>
#include <array>
#include <initializer_list>
#include <limits>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using capture_json::uint;
using Edits = std::map<std::string, std::string>;

void keys(const Json &j, std::initializer_list<const char *> allowed) {
    check(j.kind == Json::Object, "Expected a W890 capture object");
    for (const auto &p : j.members)
        check(std::find(allowed.begin(), allowed.end(), p.first) != allowed.end(), "Unknown W890 capture input");
}

const std::vector<Json> &array(const Json &j, std::size_t size) {
    check(j.kind == Json::Array && j.items.size() == size, "Wrong W890 capture array length");
    return j.items;
}

bool boolean(const Json &j) {
    check(j.kind == Json::Boolean, "Expected a W890 transfer outcome");
    return j.text == "true";
}

std::string addressText(unsigned value) {
    const char digits[] = "0123456789abcdef";
    return std::string("0x") + digits[(value >> 4) & 15u] + digits[value & 15u];
}

void field(BoardPanelResult &r, const std::string &control, const std::string &label, const std::string &value) {
    r.fields.emplace_back(control, label, value, value);
}

std::string edit(const Json &edits, const Edits *overrides, const char *control, const char *label,
                 BoardPanelResult &r) {
    const auto &original = edits.at(control);
    check(original.kind == Json::String, "Expected W890 QLineEdit text");
    const std::string value = overrides && overrides->count(control) ? overrides->at(control) : original.text;
    r.panelTextEdits.push_back({control, label, value});
    return value;
}

void validateEdits(const Json &edits, const Edits *overrides, std::size_t count) {
    check(edits.kind == Json::Object && edits.members.size() == count, "Wrong set of W890 edits");
    if (overrides) {
        for (const auto &entry : *overrides)
            check(edits.members.count(entry.first) != 0, "Unknown edit for this W890 button");
    }
}

struct OcpControl {
    const char *edit, *label, *rail;
    unsigned device, page;
};
constexpr std::array<OcpControl, 4> controls{{
    {"lineEdit_14","label_26","VCore OCP",0,0}, {"lineEdit_15","label_27","FIVRA OCP",1,1},
    {"lineEdit_22","label_46","FAON OCP",1,0}, {"lineEdit_23","label_47","EHV OCP",2,0}
}};
struct Device {
    unsigned address, page;
    std::array<unsigned, 2> words;
};

std::array<bool, 4> outcomes(const Json &in, const char *name) {
    std::array<bool, 4> result{{true, true, true, true}};
    if (in.has(name)) {
        const auto &list = array(in.at(name), result.size());
        for (std::size_t i = 0; i < result.size(); ++i) result[i] = boolean(list[i]);
    }
    return result;
}

void boardOcp(const Json &in, BoardPanelResult &r, const Edits *overrides) {
    keys(in, {"b4_probe_status","devices","prior_labels","edits","read_select_accepted",
              "write_select_accepted","write_accepted","busy_polls","read_cut","missing_b0_voltage",
              "refresh_entry_pages","b0_voltage_select_accepted"});
    const bool apply = r.action == "board-ocp-apply";
    check(apply == in.has("edits") && (apply || (!overrides && !in.has("write_select_accepted") &&
          !in.has("write_accepted"))), "W890 write inputs require the OCP Apply button");
    // w890_mb constructor @ 0xa3ea90 uses the result of the B4 probe for both addresses.
    const bool rerouted = (uint(in.at("b4_probe_status"), 255) & 31u) == 0;
    const std::array<unsigned, 3> expected{{0xa0, rerouted ? 0xb0u : 0xa4u, rerouted ? 0xb4u : 0xa8u}};
    const auto &sources = array(in.at("devices"), expected.size());
    std::array<Device, 3> devices{};
    for (std::size_t i = 0; i < devices.size(); ++i) {
        const auto &src = sources[i];
        keys(src, {"address","selected_page","words"});
        const auto &words = array(src.at("words"), 2);
        devices[i] = {uint(src.at("address"), 255), uint(src.at("selected_page"), 1),
                      {{uint(words[0], 65535), uint(words[1], 65535)}}};
        check(devices[i].address == expected[i], "OCP device disagrees with the W890 motherboard probe");
    }
    const auto readSelect = outcomes(in, "read_select_accepted");
    const auto writeSelect = outcomes(in, "write_select_accepted");
    const auto wordAccept = outcomes(in, "write_accepted");
    const auto &prior = array(in.at("prior_labels"), controls.size());
    std::array<unsigned, 4> busy{}, collected{};
    for (const auto &p : prior) check(p.kind == Json::String, "Expected prior OCP labels");
    if (in.has("busy_polls")) {
        const auto &polls = array(in.at("busy_polls"), busy.size());
        for (std::size_t i = 0; i < busy.size(); ++i)
            busy[i] = uint(polls[i], std::numeric_limits<unsigned>::max());
    }
    std::size_t cutRow = controls.size();
    unsigned cutRegister = 0;
    if (in.has("read_cut")) {
        const auto &cut = in.at("read_cut");
        keys(cut, {"row","register"});
        cutRow = uint(cut.at("row"), 3);
        cutRegister = uint(cut.at("register"), 5);
        check(cutRegister >= 4, "Expected EC low/high register 4 or 5");
    }
    const bool cutVoltage = in.has("missing_b0_voltage") && boolean(in.at("missing_b0_voltage"));
    check(!cutVoltage || (rerouted && !in.has("read_cut")), "Missing B0 voltage requires the detected B4 route");
    check(cutVoltage || !in.has("b0_voltage_select_accepted"),
          "B0 voltage page selection requires a missing B0 voltage block");
    check(!in.has("refresh_entry_pages") || (apply && !cutVoltage),
          "Refresh entry pages require an Apply followed by the OCP read window");
    r.panel = "w890_mb";
    if (apply) {
        const auto &edits = in.at("edits");
        validateEdits(edits, overrides, controls.size());
        for (std::size_t i = 0; i < controls.size(); ++i) {
            const auto &c = controls[i];
            const auto text = edit(edits, overrides, c.edit, c.rail, r);
            if (text.empty()) continue;
            auto &d = devices[c.device];
            if (writeSelect[i]) d.page = c.page;
            const auto word = static_cast<unsigned>(boardQtEditNumber(text, false)) & 0xffffu;
            if (wordAccept[i]) d.words[d.page] = word;
            r.fields.emplace_back("ocp_write_" + std::to_string(i), addressText(d.address) + " / 0x46 page " +
                                  std::to_string(d.page), std::to_string(word), wordAccept[i] ? "accepted" : "rejected");
        }
        // w890_mb::on_pushButton_2_clicked @ 0xa3fec8 displays before refresh, even on refusal.
        field(r, "QMessageBox", "Write", "Applied!");
    }
    std::string outcome = "returned";
    unsigned completed = 0;
    if (cutVoltage) {
        // legacy_quirk w890_b0_voltage_request_ignores_refused_page:
        // rd_vcore2 @ 0xa3e192 requests page 1, then sends CD 00 00 00 20
        // and reads four bytes regardless of the page-selection outcome.
        if (!in.has("b0_voltage_select_accepted") || boolean(in.at("b0_voltage_select_accepted")))
            devices[1].page = 1;
        r.fields.emplace_back("b0_voltage_read", "0xb0 / 0xcd page " + std::to_string(devices[1].page),
                              "00 00 00 20", "4-byte read requested");
        outcome = "capture-ended-before-B0-voltage-block";
    } else {
        // Voltage and load-line callbacks precede the OCP reads in w890_mb.
        // The OCP-only capture leaves their mock callbacks side-effect free
        // unless it supplies the observed pages at this second entry point.
        if (in.has("refresh_entry_pages")) {
            const auto &pages = array(in.at("refresh_entry_pages"), devices.size());
            for (std::size_t i = 0; i < devices.size(); ++i) devices[i].page = uint(pages[i], 1);
        }
        for (std::size_t i = 0; i < controls.size(); ++i) {
            const auto &c = controls[i];
            auto &d = devices[c.device];
            if (readSelect[i]) d.page = c.page;
            const auto word = d.words[d.page];
            const std::string key = std::to_string(i);
            const unsigned polls = busy[i] < 50 ? busy[i] + 1 : 52;
            // Rd_ECSMB_Word @ 0x3a4250 reissues on exactly 50 busy replies and
            // uses the EC data registers after the 51-delay limit.
            r.fields.emplace_back("ocp_poll_" + key, "Command launches / status polls",
                                  std::to_string(busy[i] == 50 ? 2 : 1), std::to_string(polls));
            if (i == cutRow) {
                if (cutRegister == 5) field(r, "ocp_low_" + key, "Captured EC low byte", std::to_string(word & 255u));
                outcome = "capture-ended-before-EC-data-" + std::to_string(cutRegister);
                break;
            }
            // legacy_quirk w890_vrm1929_ocp2_retains_high_nibble: the page-1
            // function @ 0x3aed4b returns AX. Page-0 masks AX at 0x3af220.
            collected[i] = c.page == 1 ? word : word & 4095u;
            field(r, "ocp_read_" + key, addressText(d.address) + " / 0x46 page " + std::to_string(d.page),
                  std::to_string(word));
            ++completed;
        }
    }
    const bool published = completed == controls.size();
    for (std::size_t i = 0; i < controls.size(); ++i) {
        r.fields.emplace_back(controls[i].label, controls[i].rail, published ? std::to_string(collected[i]) : "",
                              published ? std::to_string(collected[i]) : prior[i].text);
    }
    for (const auto &d : devices) {
        field(r, "selected_" + addressText(d.address), "Selected controller page", std::to_string(d.page));
        for (std::size_t page = 0; page < d.words.size(); ++page)
            field(r, "ocp_" + addressText(d.address) + "_page" + std::to_string(page), "Simulated register 0x46",
                  std::to_string(d.words[page]));
    }
    field(r, "outcome", "Observed refresh boundary", outcome);
    field(r, "ec_gate", "EC bank 4 register 0", published ? "2" : "0");
    r.detail = published ? "All four OCP labels published after the last word returned." :
                            "Capture ended during refresh. All four OCP labels retain their prior text.";
}

struct VminControl { const char *button, *edit; unsigned address, page; };
constexpr std::array<VminControl, 3> vminControls{{
    {"pushButton_4","lineEdit_10",0xa4,0}, {"pushButton_2","lineEdit_4",0xa4,1},
    {"pushButton_3","lineEdit_7",0xa8,0}
}};

void dialogVmin(const Json &in, BoardPanelResult &r, const Edits *overrides) {
    keys(in, {"button","edits","base_vout_mode","base_words","base_selected_page","select_accepted",
              "word_accepted","independent_refresh","b4_probe_status"});
    if (in.has("b4_probe_status")) uint(in.at("b4_probe_status"), 255); // belongs to the other window.
    const auto &button = in.at("button");
    const auto c = std::find_if(vminControls.begin(), vminControls.end(), [&](const VminControl &v) {
        return capture_json::equals(button, Json::String, v.button);
    });
    check(c != vminControls.end(), "Unknown independent VRM VMin button");
    const auto &edits = in.at("edits");
    validateEdits(edits, overrides, 1);
    const std::string text = edit(edits, overrides, c->edit, "VMin", r);
    const auto &initial = array(in.at("base_words"), 2);
    std::array<unsigned, 2> words{{uint(initial[0], 65535), uint(initial[1], 65535)}};
    unsigned page = uint(in.at("base_selected_page"), 1);
    const int exponent = static_cast<int>(uint(in.at("base_vout_mode"), 255) & 31u) - 32;
    const bool select = !in.has("select_accepted") || boolean(in.at("select_accepted"));
    const bool accepted = !in.has("word_accepted") || boolean(in.at("word_accepted"));
    // legacy_quirk w890_dialog_vmin_uses_base_address_80: inherited wr_vmin
    // @ 0x3adca8 / wr_vmin2 @ 0x3addc8 take this+8, not the derived +0x20a.
    r.panel = "w890_vrm_module";
    if (!text.empty()) {
        if (select) page = c->page;
        const auto word = w890BaseVoltageWord(text, exponent);
        if (accepted) words[page] = word;
        r.fields.emplace_back("vmin_word", "0x80 / 0x2b page " + std::to_string(page), std::to_string(word),
                              accepted ? "accepted" : "rejected");
    }
    for (std::size_t i = 0; i < words.size(); ++i)
        field(r, "base_word_" + std::to_string(i), "0x80 VMin word", std::to_string(words[i]));
    field(r, "refresh_address", "Independent VRM refresh target", addressText(c->address));
    // The original VMin instruction slice ends at the next edit. A supplied
    // refresh is a separate observation, never an implied write acknowledgment.
    r.detail = "Original VMin slot through its next edit. The separate VRM reader uses the derived address.";
    if (in.has("independent_refresh")) {
        const auto &input = in.at("independent_refresh");
        check(input.has("ec_trace"), "Expected address-qualified independent VRM refresh transactions");
        BoardPanelResult next;
        try {
            decodeW890BoardAction(c->address == 0xa4 ? "vrm-dual-refresh" : "vrm-ehv-refresh", input, next);
            r.fields.insert(r.fields.end(), next.fields.begin(), next.fields.end());
            field(r, "vrm_refresh", "Independent capture", "returned");
        } catch (const std::invalid_argument &e) {
            if (std::string(e.what()) != "VRM EC read-block is missing index 3") throw;
            checkW890ShortVrmTrace(input);
            field(r, "vrm_refresh", "Independent capture", "short-block-before-index-3");
        }
    }
}
}

void decodeR5W890B(const Json &inputs, BoardPanelResult &r, const Edits *overrides) {
    if (r.action == "vrm-vmin-apply") dialogVmin(inputs, r, overrides);
    else {
        check(r.action == "board-ocp-apply" || r.action == "board-ocp-refresh", "Unsupported W890 OCP action");
        boardOcp(inputs, r, overrides);
    }
}
} }
