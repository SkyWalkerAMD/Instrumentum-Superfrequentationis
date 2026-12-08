// SPDX-License-Identifier: GPL-2.0-only
#include "r4_z790_b.h"
#include "bounded_json.h"

namespace octool { namespace core { namespace adl_primary {
const char Format[] = "octool-intel-adl-primary-v1";

const std::vector<IntelAdlTimingField> &fields() {
    // intel_adl_memtime::timings_adl3, ELF 0x3043b0. The two index 0x07
    // entries are separate calls and may return different payloads.
    static const std::vector<IntelAdlTimingField> primary{
        {"TCL",  0x11, 16, 22, 0},
        {"tRCD", 0x07, 19, 26, 0},
        {"tRP",  0x06,  0,  7, 0},
        {"tRAS", 0x07, 10, 18, 0}
    };
    return primary;
}

void validateSequence(const IntelAdlTimingCapture &capture, unsigned pollLimit) {
    // This capture carries a contiguous prefix. No row may borrow a reply
    // from the earlier call that happened to request the same mailbox index.
    const auto &layout = fields();
    capture_json::check(capture.transactions.size() <= layout.size(), "Too many ADL primary timing transactions");
    for (std::size_t i = 0; i < capture.transactions.size(); ++i) {
        const auto &transaction = capture.transactions[i];
        capture_json::check(transaction.field == layout[i].name, "Unexpected ADL primary timing field or order");
        if (i + 1 < capture.transactions.size()) {
            // legacy_quirk: z790_adl_mailbox_unconfirmed_value_printed.
            // The helper returns even when the 101st read is still busy.
            // An earlier end to the observations cannot prove
            // that the next request in this contiguous capture was issued.
            const bool helperReturned = !transaction.reads.empty() &&
                (!(transaction.reads.back() >> 63) || transaction.reads.size() == pollLimit);
            capture_json::check(!transaction.readError && helperReturned,
                                "Next ADL primary timing request follows an incomplete observation");
        }
    }
}
} } }
