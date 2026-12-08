// SPDX-License-Identifier: GPL-2.0-only
#include "r4_w890_b.h"
#include "board_panel.h"
#include "bounded_json.h"

namespace octool { namespace core {
void decodeW890AddressProbe(const capture_json::Json &inputs, BoardPanelResult &result) {
    using namespace capture_json;
    check(inputs.kind == Json::Object && inputs.members.size() == 1, "Expected W890 probe transactions");
    const auto &trace = inputs.at("transactions");
    check(trace.kind == Json::Array && trace.items.size() == 5,
          "W890 B4 probe requires four EC RAM writes followed by one status read");

    // is_device_ecsmb @ 0x3a3cb0. The low-level EC transport selects bank
    // from argument two and the register from argument one (0xa7d996/0xa7d9c5).
    struct Write { unsigned reg, value; };
    static const Write writes[] = {{0x28, 0}, {2, 0xb4}, {3, 0}, {0, 7}};
    for (unsigned i = 0; i < 4; ++i) {
        const auto &op = trace.items[i];
        const bool hasOutcome = op.has("accepted");
        check(op.kind == Json::Object && op.members.size() == (hasOutcome ? 5u : 4u) &&
              equals(op.at("op"), Json::String, "write-ecram") &&
              uint(op.at("register"), 255) == writes[i].reg && uint(op.at("bank"), 255) == 0 &&
              uint(op.at("value"), 255) == writes[i].value,
              "Unexpected W890 B4 probe write or write order");
        // legacy_quirk: w890_probe_uses_status_after_unchecked_writes. The caller
        // has no per-write outcome check and decides from the final status byte.
        if (hasOutcome) check(op.at("accepted").kind == Json::Boolean, "Expected a boolean write outcome");
    }
    const auto &read = trace.items[4];
    check(read.kind == Json::Object && read.members.size() == 4 &&
          equals(read.at("op"), Json::String, "read-ecram") &&
          uint(read.at("register"), 255) == 1 && uint(read.at("bank"), 255) == 0,
          "Expected W890 B4 probe status read");
    const unsigned status = uint(read.at("value"), 255);
    const bool found = (status & 0x1f) == 0;

    result.panel = "w890_mb";
    result.fields.emplace_back("is_device_ecsmb", "0xb4 probe status", std::to_string(status),
                               found ? "Detected" : "Not detected");
    // legacy_quirk: w890_b4_probe_also_routes_b0. The motherboard constructor
    // remaps the unprobed B0 together with B4, then joins at 0xa3ebe2.
    // The separate VRM dialog has its own controller objects.
    result.fields.emplace_back("0x78c", "VCore controller address", "0xa0", "0xa0");
    result.fields.emplace_back("0x78d", "FAON / FIVRA controller address", "0xa4", found ? "0xb0" : "0xa4");
    result.fields.emplace_back("0x78e", "EHV controller address", "0xa8", found ? "0xb4" : "0xa8");
    result.fields.emplace_back("0x78f", "MC_VDD0 / MC_VDD1 controller address", "0xac", "0xac");
    for (const auto *control : {"label_49", "d1_5", "pushButton_7", "label_48", "d1_6"})
        result.fields.emplace_back(control, "setHidden", "1", "", false);
    result.detail = "W890 motherboard constructor at the call to refresh. Controller addresses show the "
                    "initial and selected destinations. Both branches hide five widgets.";
}
} }
