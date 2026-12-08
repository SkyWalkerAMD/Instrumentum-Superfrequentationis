// SPDX-License-Identifier: GPL-2.0-only
#include "r5_z790_a.h"
#include "r6_z790_a.h"
#include <cerrno>

namespace octool { namespace core { namespace adl_reset {
const char Format[] = "octool-intel-adl-reset-rows-v1";
namespace {
struct TimingPair {
    const char *key;
    IntelAdlTimingField mailbox;
    std::uint32_t mmioOffset, followingOffset;
};
const TimingPair &pairFor(unsigned version) {
    static const TimingPair reset{"trefsbrd_sources", {"trefsbrd", 8, 24, 31, 0}, 0xe008, 0xe074};
    static const TimingPair refresh{"trefi_sources", {"tREFi", 1, 0, 17, 0}, 0xe43c, 0xe440};
    return version == adl_refresh::Version ? refresh : reset;
}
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
    const bool refresh = capture.version == adl_refresh::Version;
    const auto &pair = pairFor(capture.version);
    if (refresh) adl_refresh::parseContext(data,capture);
    if (data.has("following_read")) capture.followingMmio = adl_mmio::parseRowObservation(data.at("following_read"),false);
    if (refresh) check(!data.has("trefsbrd_sources"), "Timing source pair belongs to a different capture format");
    if (!data.has(pair.key)) return;
    const auto &sources = data.at(pair.key);
    check(sources.kind == Json::Object && (sources.has("mmio") || sources.has("mailbox")) &&
          sources.members.size() == unsigned(sources.has("mmio")) + unsigned(sources.has("mailbox")),
          "Expected an MMIO or ADL Times observation");
    (refresh ? capture.hasTrefiSources : capture.hasTrefsbrdSources) = true;
    auto &mmio = refresh ? capture.trefiMmio : capture.trefsbrdMmio;
    if (sources.has("mmio")) mmio = adl_mmio::parseRowObservation(sources.at("mmio"),false);
    if (!sources.has("mailbox")) return;
    const auto &item = sources.at("mailbox");
    check(item.members.size() == 4u + unsigned(item.has("read_error")), "Unexpected mailbox capture member");
    const auto &rtl = item.at("rtl");
    auto &mailboxRtl = refresh ? capture.trefiMailboxRtl : capture.trefsbrdMailboxRtl;
    check(rtl.kind == Json::Array && rtl.items.size() == mailboxRtl.size(),
          "Expected four independent ADL Times RTL words");
    for (unsigned i = 0; i < rtl.items.size(); ++i)
        mailboxRtl[i] = adl_mmio::word64(rtl.items[i]);
    capture.hasSelection = true;
    capture.selectedRow = uint(item.at("selected_row"),3);
    IntelAdlTimingTransaction transaction;
    transaction.request = adl_mmio::word64(item.at("request"));
    const auto &reads = item.at("reads");
    check(reads.kind == Json::Array && reads.items.size() <= 101, "Invalid timing mailbox read sequence");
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
    const bool refresh = capture.version == adl_refresh::Version;
    const auto &pair = pairFor(capture.version);
    const auto &mmio = refresh ? capture.trefiMmio : capture.trefsbrdMmio;
    const auto mmioRow = adl_mmio::fields(capture.version).size();
    const auto mailboxRow = mmioRow + 1;
    const auto bank = s.adlTppdOffset - 0xe000u;
    const bool published = capture.mmioSetTextObserved;
    const bool sawNext = next.state != IntelAdlTimingMmio::Missing;
    for (std::size_t i = 0; i < reads.size(); ++i)
        check(!stops(reads[i]) || (i + 1 == reads.size() && !sawNext && !published),
              "Reset timing sequence continues past the end of a read observation");
    if (sawNext) {
        // E074 follows the five reset fields. E440 (tXSDLL) follows the
        // extended group of eleven. A pending call leaves the old widget intact.
        check(reads.size() == mmioRow && next.offset == bank + pair.followingOffset,
              "Following MMIO call must follow the complete timing group at its original bank offset");
        check(!stops(next) || !published, "Final setText follows an unfinished MMIO read");
    }
    if (!(refresh ? capture.hasTrefiSources : capture.hasTrefsbrdSources)) return;
    check(mmio.state != IntelAdlTimingMmio::Missing || capture.hasSelection,
          "Empty timing source comparison");
    s.values.resize(mailboxRow + 1u);
    auto &mmioResult = s.adlResults[mmioRow];
    if (mmio.state != IntelAdlTimingMmio::Missing) {
        check(mmio.offset == bank + pair.mmioOffset, "Timing MMIO offset does not match the RTL-selected bank");
        check(!stops(mmio) || (reads.empty() && !published), "Timing group follows an unfinished earlier MMIO read");
    }
    adl_mmio::decodeAccessor(mmio,pair.mailbox.low,pair.mailbox.high,s.values[mmioRow],mmioResult);
    mmioResult.originalDisplayReached = published && mmio.state != IntelAdlTimingMmio::Missing;
    s.values[mailboxRow].error = -ENODATA;
    if (!capture.hasSelection) return;
    check(s.adlTargetId && capture.transactions.size() == 1, "Timing mailbox request requires a present selected row");
    const auto &tx = capture.transactions.front();
    const auto command = 0x8000001eu | (pair.mailbox.index << 8) | (s.adlTargetId << 16);
    check(tx.request == (std::uint64_t(command) << 32), "Timing mailbox request does not match the original index and target");
    decodeIntelAdlTimingReply(tx,pair.mailbox,s.values[mailboxRow],s.adlResults[mailboxRow]);
}

const char *comparison(const IntelMemorySnapshot &s) {
    const bool paired = (s.version == Version && s.adl.hasTrefsbrdSources) ||
                        (s.version == adl_refresh::Version && s.adl.hasTrefiSources);
    const auto mmioRow = adl_mmio::fields(s.version).size();
    const auto mailboxRow = mmioRow + 1;
    if (!paired || s.values.size() <= mailboxRow) return "missing";
    const auto &mmio = s.adlResults[mmioRow];
    const auto &mailbox = s.adlResults[mailboxRow];
    if (!mmio.hasReply || !mailbox.hasReply) return "missing";
    if (!mmio.originalDisplayReached || !mailbox.originalDisplayReached) return "unpublished";
    if (s.values[mmioRow].error || s.values[mailboxRow].error) return "unconfirmed";
    return s.values[mmioRow].encoded == s.values[mailboxRow].encoded ? "same" : "different";
}

std::string captureJson(const IntelAdlTimingCapture &c) {
    const bool refresh = c.version == adl_refresh::Version;
    std::string out = refresh ? adl_refresh::contextJson(c) : "";
    if (c.followingMmio.state != IntelAdlTimingMmio::Missing)
        out += ",\"following_read\":" + adl_mmio::observationJson(c.followingMmio);
    if (!(refresh ? c.hasTrefiSources : c.hasTrefsbrdSources)) return out;
    out += std::string(",\"") + pairFor(c.version).key + "\":{";
    const auto &mmio = refresh ? c.trefiMmio : c.trefsbrdMmio;
    const bool hasMmio = mmio.state != IntelAdlTimingMmio::Missing;
    if (hasMmio) out += "\"mmio\":" + adl_mmio::observationJson(mmio);
    if (c.hasSelection) {
        if (hasMmio) out += ',';
        const auto &tx = c.transactions.front();
        out += "\"mailbox\":{\"rtl\":[";
        for (const auto rtl : (refresh ? c.trefiMailboxRtl : c.trefsbrdMailboxRtl)) {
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
    const auto &pair = pairFor(s.version);
    const auto mmioRow = adl_mmio::fields(s.version).size();
    const auto mailboxRow = mmioRow + 1;
    for (const auto i : {mmioRow,mailboxRow}) {
        const bool mailbox = i == mailboxRow;
        const auto &r = s.adlResults[i];
        const auto &value = s.values[i];
        const auto buffered = trefsbrdBuffered(r,mailbox) ? std::to_string(value.encoded) : "null";
        out += std::string(",{\"name\":\"") + pair.mailbox.name + "\",\"source\":";
        out += mailbox ? "\"intel_adl_memtime::timings_adl3\",\"index\":" + adl_mmio::hex(pair.mailbox.index,2) + ",\"target_id\":" +
                         (s.adlTargetId ? std::to_string(s.adlTargetId) : "null") :
                         "\"intel_memtime::timings_adl\",\"offset\":" + adl_mmio::hex(s.adlTppdOffset - 0xe000 + pair.mmioOffset,8);
        if (s.version == adl_refresh::Version)
            out += mailbox ? ",\"display_scope\":\"method_formatter\"" : ",\"display_scope\":\"window_set_text\"";
        out += ",\"low\":" + std::to_string(pair.mailbox.low) + ",\"high\":" + std::to_string(pair.mailbox.high) + ",\"buffered\":" + buffered +
               ",\"display\":" + (r.originalDisplayReached ? buffered : "null") +
               ",\"original_display_reached\":" + (r.originalDisplayReached ? "true" : "false") +
               ",\"confirmed\":" + (value.error ? "false" : "true") + ",\"error\":" + std::to_string(value.error) +
               ",\"last_reply\":" + (r.hasReply ? adl_mmio::hex(r.lastReply,mailbox ? 16 : 8) : "null") + '}';
    }
    return out;
}
} } }
