// SPDX-License-Identifier: GPL-2.0-only
#include "r5_z790_a.h"
#include <cerrno>

namespace octool { namespace core { namespace adl_reset {
const char Format[] = "octool-intel-adl-reset-rows-v1";
namespace {
constexpr unsigned mmioRow = 5, mailboxRow = 6;
const IntelAdlTimingField mailboxField{"trefsbrd", 8, 24, 31, 0};
}

const std::vector<adl_mmio::Field> &fields() {
    // intel_memtime::timings_adl, ELF 0x8ad309..0x8ada4f. Repeated offsets
    // issue separate rd_mmio calls and can therefore carry different words.
    static const std::vector<adl_mmio::Field> layout{
        {"reset_on_command", 0xe0bc, 1, 4}, {"reset_delay", 0xe0bc, 5, 7},
        {"tCAL", 0xe088, 19, 21}, {"tXPDLL", 0xe050, 14, 20}, {"tXP", 0xe050, 7, 13}
    };
    return layout;
}

bool stops(const IntelAdlTimingMmio &read) {
    return read.state == IntelAdlTimingMmio::MappingUnobserved ||
           (read.state == IntelAdlTimingMmio::KmodResult && !read.kmodCompleted());
}

void parse(const capture_json::Json &data, IntelAdlTimingCapture &capture) {
    using namespace capture_json;
    if (data.has("following_read")) capture.followingMmio = adl_mmio::parseRowObservation(data.at("following_read"),false);
    if (!data.has("trefsbrd_sources")) return;
    const auto &sources = data.at("trefsbrd_sources");
    check(sources.kind == Json::Object && (sources.has("mmio") || sources.has("mailbox")) &&
          sources.members.size() == unsigned(sources.has("mmio")) + unsigned(sources.has("mailbox")),
          "Expected an MMIO or ADL Times trefsbrd observation");
    capture.hasTrefsbrdSources = true;
    if (sources.has("mmio")) capture.trefsbrdMmio = adl_mmio::parseRowObservation(sources.at("mmio"),false);
    if (!sources.has("mailbox")) return;
    const auto &item = sources.at("mailbox");
    check(item.members.size() == 4u + unsigned(item.has("read_error")), "Unexpected trefsbrd mailbox capture member");
    const auto &rtl = item.at("rtl");
    check(rtl.kind == Json::Array && rtl.items.size() == capture.trefsbrdMailboxRtl.size(),
          "Expected four independent ADL Times RTL words");
    for (unsigned i = 0; i < rtl.items.size(); ++i)
        capture.trefsbrdMailboxRtl[i] = adl_mmio::word64(rtl.items[i]);
    capture.hasSelection = true;
    capture.selectedRow = uint(item.at("selected_row"),3);
    IntelAdlTimingTransaction transaction;
    transaction.request = adl_mmio::word64(item.at("request"));
    const auto &reads = item.at("reads");
    check(reads.kind == Json::Array && reads.items.size() <= 101, "Invalid trefsbrd mailbox read sequence");
    for (const auto &entry : reads.items) transaction.reads.push_back(adl_mmio::word64(entry));
    if (item.has("read_error")) {
        const auto &error = item.at("read_error");
        check(error.kind == Json::Boolean, "Expected a boolean mailbox read_error");
        transaction.readError = error.text == "true";
    }
    capture.transactions.push_back(std::move(transaction));
}

void decode(IntelMemorySnapshot &s) {
    using capture_json::check;
    const auto &capture = s.adl;
    const auto &reads = capture.mmioRows;
    const auto &next = capture.followingMmio;
    const auto &mmio = capture.trefsbrdMmio;
    const auto bank = s.adlTppdOffset - 0xe000u;
    const bool published = capture.mmioSetTextObserved;
    const bool sawNext = next.state != IntelAdlTimingMmio::Missing;
    for (std::size_t i = 0; i < reads.size(); ++i)
        check(!stops(reads[i]) || (i + 1 == reads.size() && !sawNext && !published),
              "Reset timing sequence continues past the end of a read observation");
    if (sawNext) {
        // The sixth descriptor is E074 (ELF 0x8ad337). Even with five values
        // buffered, its pending read leaves the previous widget text intact.
        check(reads.size() == fields().size() && next.offset == bank + 0xe074u,
              "Following MMIO call must follow the five reset timing fields at the original bank offset");
        check(!stops(next) || !published, "Final setText follows an unfinished sixth read");
    }
    if (!capture.hasTrefsbrdSources) return;
    check(mmio.state != IntelAdlTimingMmio::Missing || capture.hasSelection,
          "Empty trefsbrd source comparison");
    s.values.resize(mailboxRow + 1u);
    auto &mmioResult = s.adlResults[mmioRow];
    if (mmio.state != IntelAdlTimingMmio::Missing) {
        check(mmio.offset == bank + 0xe008u, "trefsbrd MMIO offset does not match the RTL-selected bank");
        check(!stops(mmio) || (reads.empty() && !published), "Reset group follows an unfinished earlier trefsbrd read");
    }
    adl_mmio::decodeAccessor(mmio,24,31,s.values[mmioRow],mmioResult);
    mmioResult.originalDisplayReached = published && mmio.state != IntelAdlTimingMmio::Missing;
    s.values[mailboxRow].error = -ENODATA;
    if (!capture.hasSelection) return;
    check(s.adlTargetId && capture.transactions.size() == 1, "trefsbrd mailbox request requires a present selected row");
    const auto &tx = capture.transactions.front();
    const auto command = 0x8000081eu | (s.adlTargetId << 16);
    check(tx.request == (std::uint64_t(command) << 32), "trefsbrd mailbox request does not match index 8 and the selected target");
    decodeIntelAdlTimingReply(tx,mailboxField,s.values[mailboxRow],s.adlResults[mailboxRow]);
}

const char *comparison(const IntelMemorySnapshot &s) {
    if (s.version != Version || !s.adl.hasTrefsbrdSources || s.values.size() <= mailboxRow) return "missing";
    const auto &mmio = s.adlResults[mmioRow];
    const auto &mailbox = s.adlResults[mailboxRow];
    if (!mmio.hasReply || !mailbox.hasReply) return "missing";
    if (!mmio.originalDisplayReached || !mailbox.originalDisplayReached) return "unpublished";
    if (s.values[mmioRow].error || s.values[mailboxRow].error) return "unconfirmed";
    return s.values[mmioRow].encoded == s.values[mailboxRow].encoded ? "same" : "different";
}

std::string captureJson(const IntelAdlTimingCapture &c) {
    std::string out;
    if (c.followingMmio.state != IntelAdlTimingMmio::Missing)
        out += ",\"following_read\":" + adl_mmio::observationJson(c.followingMmio);
    if (!c.hasTrefsbrdSources) return out;
    out += ",\"trefsbrd_sources\":{";
    const bool hasMmio = c.trefsbrdMmio.state != IntelAdlTimingMmio::Missing;
    if (hasMmio) out += "\"mmio\":" + adl_mmio::observationJson(c.trefsbrdMmio);
    if (c.hasSelection) {
        if (hasMmio) out += ',';
        const auto &tx = c.transactions.front();
        out += "\"mailbox\":{\"rtl\":[";
        for (const auto rtl : c.trefsbrdMailboxRtl) {
            if (out.back() != '[') out += ',';
            out += adl_mmio::hex(rtl,16);
        }
        out += "],\"selected_row\":" + std::to_string(c.selectedRow) +
               ",\"request\":" + adl_mmio::hex(tx.request,16) + ",\"reads\":[";
        for (const auto word : tx.reads) {
            if (out.back() != '[') out += ',';
            out += adl_mmio::hex(word,16);
        }
        out += tx.readError ? "],\"read_error\":true}" : "]}";
    }
    return out + '}';
}

bool trefsbrdBuffered(const IntelAdlTimingResult &result, bool mailbox) {
    // ADL Times streams the number at 0x305fc4 only after getval_frommem2
    // returns. A busy observation before poll 101 only establishes last_reply.
    return result.hasReply && (!mailbox || result.originalDisplayReached);
}

std::string fieldsJson(const IntelMemorySnapshot &s) {
    std::string out;
    for (const auto i : {mmioRow,mailboxRow}) {
        const bool mailbox = i == mailboxRow;
        const auto &r = s.adlResults[i];
        const auto &value = s.values[i];
        const auto buffered = trefsbrdBuffered(r,mailbox) ? std::to_string(value.encoded) : "null";
        out += ",{\"name\":\"trefsbrd\",\"source\":";
        out += mailbox ? "\"intel_adl_memtime::timings_adl3\",\"index\":\"0x08\",\"target_id\":" +
                         (s.adlTargetId ? std::to_string(s.adlTargetId) : "null") :
                         "\"intel_memtime::timings_adl\",\"offset\":" + adl_mmio::hex(s.adlTppdOffset + 8,8);
        out += ",\"low\":24,\"high\":31,\"buffered\":" + buffered +
               ",\"display\":" + (r.originalDisplayReached ? buffered : "null") +
               ",\"original_display_reached\":" + (r.originalDisplayReached ? "true" : "false") +
               ",\"confirmed\":" + (value.error ? "false" : "true") + ",\"error\":" + std::to_string(value.error) +
               ",\"last_reply\":" + (r.hasReply ? adl_mmio::hex(r.lastReply,mailbox ? 16 : 8) : "null") + '}';
    }
    return out;
}
} } }
