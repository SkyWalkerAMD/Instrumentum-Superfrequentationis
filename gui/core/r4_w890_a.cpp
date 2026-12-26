// SPDX-License-Identifier: GPL-2.0-only
#include "r4_w890_a.h"
#include "bounded_json.h"

namespace octool { namespace core {

void decodeW890McRefresh(const capture_json::Json &inputs, BoardPanelResult &result) {
    using namespace capture_json;
    const bool ec = inputs.has("ec_trace");
    check(inputs.kind == Json::Object && inputs.members.size() == (ec ? 1u : 2u),
          "Expected an MC VRM EC trace or a selector-tagged return matrix");
    if (!ec)
        check(uint(inputs.at("selector"), 65535) == 0x78f, "Expected MC VRM selector 0x78f");

    // legacy_quirk: refresh at 0xa48362 reuses MC_VDD0's Temp Scale (element 4)
    // for both DVID nibbles. MC_VDD1 takes its own element 5 at 0xa4839c.
    const auto rows = readW890DualVrmFields(inputs, W890VrmAddress::McVdd,
                                            {"MC_VDD0", 17, 13, 4}, {"MC_VDD1", 21, 16, 5});
    result.panel = "w890_vrm_module";
    // All bounds checks precede the first setter. The two MC groups are
    // published consecutively, each group's four combos before its three edits.
    for (const auto &row : rows)
        result.fields.insert(result.fields.end(), row.begin(), row.end());
    result.detail = "MC_VDD0 and MC_VDD1 (selector 0x78f). Raw combo values are requested indices.";
    if (ec) result.detail += " Raw text-field values are the simulated EC words.";
}

} }
