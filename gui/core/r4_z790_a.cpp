// SPDX-License-Identifier: GPL-2.0-only
#include "r4_z790_a.h"
#include "r5_z790_a.h"
#include "r6_z790_a.h"
#include "r7_z790_a.h"
#include <cerrno>
#include <iomanip>
#include <locale>
#include <sstream>

namespace octool { namespace core { namespace adl_mmio {
std::string hex(std::uint64_t value, unsigned width) {
    std::ostringstream s; s.imbue(std::locale::classic());
    s << "\"0x" << std::hex << std::setw(int(width)) << std::setfill('0') << value << '"'; return s.str();
}
std::uint64_t word64(const capture_json::Json &v) {
    using namespace capture_json;
    check(v.kind == Json::String && v.text.size() == 18 && v.text.compare(0, 2, "0x") == 0, "Expected 64-bit hex word");
    std::uint64_t result = 0;
    for (std::size_t i = 2; i < 18; ++i) { const auto d = hexDigit(v.text[i]); check(d < 16, "Invalid hex word"); result = (result << 4) | d; }
    return result;
}

IntelAdlTimingMmio parseObservation(const capture_json::Json &item) {
    using namespace capture_json;
    IntelAdlTimingMmio mmio;
    mmio.offset = word(item.at("offset"));
    check(unsigned(item.has("raw")) + unsigned(item.has("mapping_failed")) + unsigned(item.has("read_error")) + unsigned(item.has("kmod_result")) == 1,
          "Expected one MMIO observation");
    if (item.has("raw")) {
        mmio.raw = word(item.at("raw"));
        mmio.state = IntelAdlTimingMmio::Read;
    } else if (item.has("kmod_result")) {
        const auto &record = item.at("kmod_result");
        const auto &reads = record.at("completion_reads");
        check(record.members.size() == 1u + unsigned(record.has("returned_word")) + unsigned(record.has("request_status")), "Unknown kmod result member");
        check(reads.kind == Json::Array, "Expected a list of 64-bit completion observations");
        for (const auto &value : reads.items) mmio.completionReads.push_back(word64(value));
        if (record.has("returned_word") && record.at("returned_word").kind != Json::Null) {
            mmio.returnedWord = word64(record.at("returned_word"));
            mmio.hasReturnedWord = true;
        }
        if (record.has("request_status") && record.at("request_status").kind != Json::Null) {
            const auto &status = record.at("request_status");
            check(equals(status,Json::String,"ok") || equals(status,Json::String,"error"), "Expected a recorded request status of ok or error");
            mmio.requestStatus = status.text == "ok" ? IntelAdlTimingMmio::Ok : IntelAdlTimingMmio::Error;
        }
        mmio.state = IntelAdlTimingMmio::KmodResult;
    } else {
        const bool mapping = item.has("mapping_failed");
        check(equals(item.at(mapping ? "mapping_failed" : "read_error"), Json::Boolean, "true"), "Expected a true MMIO failure flag");
        mmio.state = mapping ? IntelAdlTimingMmio::MappingFailed : IntelAdlTimingMmio::ReadError;
    }
    return mmio;
}

std::string observationJson(const IntelAdlTimingMmio &mmio, const char *field) {
    const char *requestStatus = mmio.requestStatus == IntelAdlTimingMmio::Ok ? "\"ok\"" : mmio.requestStatus == IntelAdlTimingMmio::Error ? "\"error\"" : "null";
    std::string out = "{";
    if (field) out += std::string("\"field\":\"") + field + "\",";
    out += "\"offset\":" + hex(mmio.offset,8);
    if (mmio.state == IntelAdlTimingMmio::Read) out += ",\"raw\":" + hex(mmio.raw,8);
    else if (mmio.state == IntelAdlTimingMmio::KmodResult) {
        out += ",\"kmod_result\":{\"completion_reads\":[";
        for (const auto value : mmio.completionReads) {
            if (out.back() != '[') out += ',';
            out += hex(value,16);
        }
        out += ']';
        if (mmio.hasReturnedWord) out += ",\"returned_word\":" + hex(mmio.returnedWord,16);
        if (mmio.requestStatus != IntelAdlTimingMmio::NotRecorded) out += std::string(",\"request_status\":") + requestStatus;
        out += '}';
    }
    else if (mmio.state == IntelAdlTimingMmio::MappingUnobserved) out += ",\"mapping_unobserved\":true";
    else if (mmio.state == IntelAdlTimingMmio::MappedWordMissing) out += ",\"mapped_word_missing\":true";
    else out += mmio.state == IntelAdlTimingMmio::MappingFailed ? ",\"mapping_failed\":true" : ",\"read_error\":true";
    out += '}';
    return out;
}

const char GroupFormat[] = "octool-intel-adl-mmio-rows-v1";

const std::vector<Field> &fields(unsigned version) {
    if (version == adl_self_refresh::Version) return adl_self_refresh::fields();
    if (version == adl_refresh::Version) return adl_refresh::fields();
    if (version == adl_reset::Version) return adl_reset::fields();
    // intel_memtime::timings_adl builds these descriptors at ELF 0x8ac9c8..0x8aca4b.
    static const std::vector<Field> definitions{
        {"tRPab_ext", 0xe000, 8, 12}, {"tPPD", 0xe000, 20, 23},
        {"trefsbrd_A0", 0xe008, 25, 31}, {"trefsbrd", 0xe008, 24, 31}
    };
    return definitions;
}

namespace {
bool optionalFlag(const capture_json::Json &data, const char *name) {
    if (!data.has(name)) return false;
    const auto &value = data.at(name);
    capture_json::check(value.kind == capture_json::Json::Boolean, "Expected a boolean MMIO observation flag");
    return value.text == "true";
}

bool pending(const IntelAdlTimingMmio &read) {
    return read.state == IntelAdlTimingMmio::KmodResult && !read.kmodCompleted();
}
}

void decodeAccessor(const IntelAdlTimingMmio &read, unsigned low, unsigned high,
                    IntelMemoryValue &v, IntelAdlTimingResult &r) {
    v = {};
    r = {};
    v.error = -ENODATA;
    if (read.state == IntelAdlTimingMmio::Missing || read.state == IntelAdlTimingMmio::MappingUnobserved ||
        read.state == IntelAdlTimingMmio::MappedWordMissing) return;
    if (read.state == IntelAdlTimingMmio::KmodResult) {
        // legacy_quirk: unbounded_completion_poll. Only the observer may time out.
        if (!read.kmodCompleted()) {
            if (!read.completionReads.empty()) v.error = -EAGAIN;
            return;
        }
        if (!read.hasReturnedWord) return;
        r.lastReply = std::uint32_t(read.returnedWord);
        v.error = read.requestStatus == IntelAdlTimingMmio::Error ? -EIO : 0;
    } else if (read.state == IntelAdlTimingMmio::Read) {
        r.lastReply = read.raw;
        v.error = 0;
    } else {
        v.error = -EIO;
        if (read.state != IntelAdlTimingMmio::MappingFailed) return;
        // legacy_quirk: null_mapping_streams_zero. The non-kmod accessor returns zero.
        r.lastReply = 0;
    }
    r.hasReply = true;
    v.encoded = (std::uint32_t(r.lastReply) >> low) & ((1u << (high - low + 1)) - 1);
}

IntelAdlTimingMmio parseRowObservation(const capture_json::Json &item, bool named) {
    using namespace capture_json;
    const bool mapped = item.has("mapped_word_missing");
    if (!mapped && !item.has("mapping_unobserved")) return parseObservation(item);
    check(item.members.size() == (named ? 3u : 2u) &&
          equals(item.at(mapped ? "mapped_word_missing" : "mapping_unobserved"), Json::Boolean, "true"),
          "A missing mapping observation has no recorded outcome");
    IntelAdlTimingMmio observation;
    observation.offset = word(item.at("offset"));
    observation.state = mapped ? IntelAdlTimingMmio::MappedWordMissing : IntelAdlTimingMmio::MappingUnobserved;
    return observation;
}

void parseGroup(const capture_json::Json &data, IntelAdlTimingCapture &capture) {
    using namespace capture_json;
    check(!data.has("transactions") && !data.has("tppd_mmio"), "Expected a single MMIO window capture");
    const auto &reads = data.at("mmio_reads");
    const auto &layout = fields(capture.version);
    check(reads.kind == Json::Array && reads.items.size() <= layout.size(), "Too many MMIO calls for this timing group");
    for (const auto &read : reads.items) {
        const auto index = capture.mmioRows.size();
        check(equals(read.at("field"), Json::String, layout[index].name), "MMIO call does not match the original field order");
        capture.mmioRows.push_back(parseRowObservation(read,true));
    }
    // legacy_quirk: z790_adl_settext_restores_only_vertical_scroll. After setText
    // at 0x8afce4 the original explicitly restores only the vertical scrollbar.
    // This capture records the call itself and supplies neither scroll position.
    capture.mmioSetTextObserved = optionalFlag(data, "set_text_observed");
    capture.mmioCaptureTimedOut = optionalFlag(data, "capture_timeout");
}

void decodeGroup(IntelMemorySnapshot &s) {
    using capture_json::check;
    const auto &capture = s.adl;
    const auto &reads = capture.mmioRows;
    const auto &layout = fields(capture.version);
    const auto count = layout.size();
    check(reads.size() <= count, "Too many MMIO calls");
    // Both E000 reads and both E008 reads go through Read_MMIO separately.
    s.adlTppdOffset = (s.adlPresenceMask & 3u) ? 0xe000u : 0x1e000u;
    const auto bank = s.adlTppdOffset - 0xe000u;
    s.values.resize(count);
    for (auto &v : s.values) v.error = -ENODATA;
    for (unsigned i = 0; i < reads.size(); ++i) {
        const auto &read = reads[i];
        const auto &f = layout[i];
        auto &v = s.values[i];
        auto &r = s.adlResults[i];
        check(read.offset == bank + f.offset, "MMIO call offset does not match the field and RTL bank");
        if (pending(read))
            check(i + 1 == reads.size() && !capture.mmioSetTextObserved, "MMIO sequence continues past a pending call");
        decodeAccessor(read,f.low,f.high,v,r);
        r.originalDisplayReached = capture.mmioSetTextObserved;
    }
    check(!capture.mmioSetTextObserved || reads.size() == count, "Final setText requires a complete ordered call group");
    if (capture.version == adl_reset::Version || capture.version == adl_refresh::Version) adl_reset::decode(s);
    check(!capture.mmioCaptureTimedOut || (!reads.empty() && pending(reads.back())) ||
          pending(capture.followingMmio) || pending(capture.trefsbrdMmio) || pending(capture.trefiMmio),
          "Capture timeout requires a final pending kmod observation");
}

const char *rowStatus(const IntelMemorySnapshot &s, unsigned row) {
    const auto &reads = s.adl.mmioRows;
    if (row >= reads.size()) {
        const bool refresh = s.version == adl_refresh::Version;
        const bool extended = refresh || s.version == adl_reset::Version;
        const bool earlierStopped = extended && adl_reset::stops(refresh ? s.adl.trefiMmio : s.adl.trefsbrdMmio);
        const bool stopOnMapping = extended || s.version == adl_self_refresh::Version;
        const bool groupStopped = !reads.empty() && (stopOnMapping ? adl_reset::stops(reads.back()) : pending(reads.back()));
        return earlierStopped || groupStopped ? "not_reached_in_trace" : "unobserved";
    }
    const auto &read = reads[row];
    if (read.state == IntelAdlTimingMmio::MappingFailed) return "null_mapping_streams_zero";
    if (read.state == IntelAdlTimingMmio::MappingUnobserved) return "mapping_unobserved";
    if (read.state == IntelAdlTimingMmio::MappedWordMissing) return "mapped_word_missing";
    if (read.state == IntelAdlTimingMmio::ReadError) return "read_error_value_unknown";
    if (read.state == IntelAdlTimingMmio::KmodResult) {
        if (!read.kmodCompleted()) return s.adl.mmioCaptureTimedOut ? "capture_timeout" :
            (read.completionReads.empty() ? "completion_unobserved" : "poll_pending");
        if (!read.hasReturnedWord) return "completed_value_unknown";
        if (read.requestStatus == IntelAdlTimingMmio::Error) return "request_error_with_value";
    }
    return "confirmed";
}

std::string groupJson(const IntelMemorySnapshot &s) {
    const auto &c = s.adl;
    const bool reset = c.version == adl_reset::Version;
    const bool refresh = c.version == adl_refresh::Version;
    const auto &layout = fields(c.version);
    const char *format = c.version == adl_self_refresh::Version ? adl_self_refresh::Format :
                         refresh ? adl_refresh::Format : reset ? adl_reset::Format : GroupFormat;
    std::string out = std::string("{\"format\":\"") + format + "\",\"cpu\":\"intel-06_b7\",\"host_bridge\":\"8086:a700\",\"rtl\":[";
    for (unsigned i = 0; i < c.rtl.size(); ++i) {
        if (i) out += ',';
        out += hex(c.rtl[i], 16);
    }
    out += "],\"mmio_reads\":[";
    for (unsigned i = 0; i < c.mmioRows.size(); ++i) {
        if (i) out += ',';
        out += observationJson(c.mmioRows[i], layout[i].name);
    }
    out += std::string("],\"capture_timeout\":") + (c.mmioCaptureTimedOut ? "true" : "false") +
        ",\"set_text_observed\":" + (c.mmioSetTextObserved ? "true" : "false") +
        (reset || refresh ? adl_reset::captureJson(c) : "") +
        ",\"source\":\"intel_memtime::timings_adl\",\"offline\":true,\"origin_verified\":false,\"presence_mask\":" +
        std::to_string(s.adlPresenceMask) + ",\"controller\":" + (s.adlTppdOffset == 0xe000 ? "0" : "1") + ",\"channel\":0,\"fields\":[";
    for (unsigned i = 0; i < layout.size(); ++i) {
        if (i) out += ',';
        const auto &f = layout[i];
        const auto &v = s.values[i];
        const auto &r = s.adlResults[i];
        const auto buffered = r.hasReply ? std::to_string(v.encoded) : "null";
        out += "{\"name\":\"" + std::string(f.name) + "\",\"offset\":" + hex(s.adlTppdOffset - 0xe000 + f.offset, 8) +
            ",\"low\":" + std::to_string(f.low) + ",\"high\":" + std::to_string(f.high) +
            ",\"status\":\"" + rowStatus(s,i) + "\",\"accessor_return\":" + (r.hasReply ? hex(r.lastReply, 8) : "null") +
            ",\"buffered\":" + buffered + ",\"display\":" + (c.mmioSetTextObserved ? buffered : "null") +
            ",\"confirmed\":" + (v.error ? "false" : "true") + ",\"error\":" + std::to_string(v.error);
        if (c.version == adl_self_refresh::Version)
            out += ",\"original_line\":" + (c.mmioSetTextObserved && r.hasReply ?
                '"' + adl_self_refresh::originalLine(f, v.encoded) + "\\n\"" : "null");
        if (i < c.mmioRows.size() && c.mmioRows[i].state == IntelAdlTimingMmio::KmodResult) {
            const auto &read = c.mmioRows[i];
            const auto consumed = read.kmodSamplesConsumed();
            out += std::string(",\"completion_reached\":") + (read.kmodCompleted() ? "true" : "false") +
                ",\"samples_consumed\":" + std::to_string(consumed) +
                ",\"last_completion\":" + (consumed ? hex(read.completionReads[consumed-1],16) : "null");
        }
        out += '}';
    }
    if ((reset && c.hasTrefsbrdSources) || (refresh && c.hasTrefiSources)) {
        const char *key = refresh ? "trefi_comparison" : "trefsbrd_comparison";
        return out + adl_reset::fieldsJson(s) + "],\"" + key + "\":\"" + adl_reset::comparison(s) + "\"}";
    }
    return out + "]}";
}
} } }
