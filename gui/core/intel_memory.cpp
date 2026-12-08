// SPDX-License-Identifier: GPL-2.0-only
#include "intel_memory.h"
#include "intel_mchbar.h"
#include "bounded_json.h"
#include <cerrno>
#include <iomanip>
#include <locale>
#include <map>
#include <sstream>

namespace octool { namespace core {
namespace {
using intel_mchbar::baseMask;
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

const char adlTimingFormat[] = "octool-intel-adl-timings-v1";
const char adlTimingFormatV2[] = "octool-intel-adl-timings-v2";
const unsigned adlReadLimit = 101; // One initial Rdmsr followed by at most 100 busy polls.

IntelMemorySnapshot decodeAdlTimings(const IntelAdlTimingCapture &capture) {
    using capture_json::check;
    IntelMemorySnapshot out;
    out.adlMailbox = true;
    out.version = capture.version;
    check(out.version == 1 || out.version == 2, "Unsupported original timing capture version");
    out.adl = capture;
    // adl_channel_prescence treats a channel as present if any of its eight
    // RTL bytes differs from both sentinel bytes. Zero is a present byte.
    const unsigned targets[] = {1, 3, 2, 4};
    unsigned rows = 0;
    for (unsigned slot = 0; slot < capture.rtl.size(); ++slot) {
        auto rtl = capture.rtl[slot];
        for (unsigned byte = 0; byte < 8; ++byte, rtl >>= 8) {
            const unsigned value = unsigned(rtl & 0xff);
            if (value == 0x19 || value == 0xff) continue;
            out.adlPresenceMask |= 1u << slot;
            if (capture.hasSelection && rows == capture.selectedRow) {
                out.adlTargetId = targets[slot];
                out.target.controller = slot / 2;
                out.target.channel = slot % 2;
            }
            ++rows;
            break;
        }
    }
    if (!out.adlTargetId && out.version == 1) {
        out.error = -ENODEV;
        out.detail = "Selected original timing row is absent";
        return out;
    }
    const auto &fields = intelAdlTimingFields(out.version);
    out.values.resize(out.version == 2 ? 4 : 2);
    for (auto &v : out.values) v.error = out.adlTargetId ? -ENODATA : -ENODEV;
    std::array<bool, 3> seen{};
    for (const auto &tx : capture.transactions) {
        check(out.adlTargetId != 0, "Mailbox request supplied for an absent timing row");
        unsigned field = 0;
        for (; field < fields.size(); ++field) {
            const auto command = 0x8000001eu | (out.adlTargetId << 16) | (fields[field].index << 8);
            if (tx.request == (std::uint64_t(command) << 32) && (tx.field.empty() || tx.field == fields[field].name)) break;
        }
        check(field < fields.size(), "Mailbox request does not match this row and timing field");
        check(!seen[field], "Duplicate timing mailbox request");
        seen[field] = true;
        check(tx.reads.size() <= adlReadLimit && !(tx.readError && tx.reads.size() == adlReadLimit),
              "Timing trace exceeds original poll limit");
        auto &v = out.values[field];
        auto &result = out.adlResults[field];
        const auto &f = fields[field];
        for (std::size_t i = 0; i < tx.reads.size(); ++i) {
            const auto reply = tx.reads[i];
            result.hasReply = true;
            result.lastReply = reply;
            v.encoded = (std::uint32_t(reply) >> f.low) & ((1u << (f.high - f.low + 1)) - 1);
            if (reply >> 63) continue;
            check(i + 1 == tx.reads.size() && !tx.readError, "Timing trace continues after a completed read");
            result.originalDisplayReached = true;
            v.error = ((reply >> 32) & 0xff) ? -EIO : 0;
        }
        if (tx.readError) v.error = -EIO;
        else if (!result.originalDisplayReached && tx.reads.size() == adlReadLimit) {
            // The original still formats the last low dword when the poll limit expires.
            result.originalDisplayReached = true;
            v.error = -ETIMEDOUT;
        }
    }
    if (out.version == 2) {
        if (seen[1] && seen[2] && !out.adlResults[1].originalDisplayReached) {
            // The native loop cannot issue the second 0x06 request until the
            // first row exits its poll. Keep supplied words for inspection.
            out.adlTppdPreviousRowIncomplete = true;
            out.adlResults[2].originalDisplayReached = false;
            if (out.adlResults[2].hasReply) out.values[2].error = -EAGAIN;
        }
        // The MMIO window scans only MC0's two RTL words. It always reads
        // channel zero of its chosen controller, independent of the combo box.
        out.adlTppdOffset = out.adlPresenceMask & 3u ? 0xe000u : 0x1e000u;
        const auto &mmio = capture.tppdMmio;
        auto &v = out.values[3];
        v.error = -ENODATA;
        if (mmio.state != IntelAdlTimingMmio::Missing) {
            check(mmio.offset == out.adlTppdOffset, "MMIO offset does not match the original RTL bank selection");
            auto &result = out.adlResults[3];
            if (mmio.state == IntelAdlTimingMmio::KmodResult) {
                if (!mmio.kmodCompleted()) {
                    if (!mmio.completionReads.empty()) v.error = -EAGAIN;
                } else if (mmio.hasReturnedWord) {
                    result.lastReply = std::uint32_t(mmio.returnedWord);
                    result.hasReply = true;
                    v.error = mmio.requestStatus == IntelAdlTimingMmio::Error ? -EIO : 0;
                }
            } else {
                v.error = mmio.state == IntelAdlTimingMmio::Read ? 0 : -EIO;
                result.hasReply = mmio.state != IntelAdlTimingMmio::ReadError;
                // Only the non-kmod mapping failure has a demonstrated zero fallback.
                result.lastReply = mmio.state == IntelAdlTimingMmio::Read ? mmio.raw : 0;
            }
            result.originalDisplayReached = result.hasReply;
            v.encoded = (std::uint32_t(result.lastReply) >> 20) & 15;
        }
    }
    out.valid = true;
    return out;
}

IntelMemorySnapshot parseAdlTimings(const capture_json::Json &data, unsigned version) {
    using namespace capture_json;
    if (!equals(data.at("cpu"), Json::String, "intel-06_b7") || !equals(data.at("host_bridge"), Json::String, "8086:a700")) {
        IntelMemorySnapshot out;
        out.error = -ENOTSUP;
        out.detail = "This offline timing capture requires Intel 06_B7 and host bridge 8086:A700";
        return out;
    }
    IntelAdlTimingCapture capture;
    capture.version = version;
    const auto &rtl = data.at("rtl");
    check(rtl.kind == Json::Array && rtl.items.size() == capture.rtl.size(), "Expected four original RTL words");
    for (unsigned i = 0; i < capture.rtl.size(); ++i) capture.rtl[i] = word64(rtl.items[i]);
    capture.hasSelection = version == 1 || (data.has("selected_row") && data.at("selected_row").kind != Json::Null);
    if (capture.hasSelection) capture.selectedRow = uint(data.at("selected_row"), 3);
    Json omitted;
    omitted.kind = Json::Array;
    const auto &transactions = version == 2 && !data.has("transactions") ? omitted : data.at("transactions");
    check(transactions.kind == Json::Array && transactions.items.size() <= intelAdlTimingFields(version).size(), "Invalid original timing transaction list");
    for (const auto &item : transactions.items) {
        IntelAdlTimingTransaction tx;
        tx.request = word64(item.at("request"));
        if (version == 2 && item.has("field")) {
            const auto &field = item.at("field");
            check(field.kind == Json::String && !field.text.empty(), "Expected an original timing field name");
            tx.field = field.text;
        }
        const auto &reads = item.at("reads");
        check(reads.kind == Json::Array && reads.items.size() <= adlReadLimit, "Invalid timing read trace");
        for (const auto &read : reads.items) tx.reads.push_back(word64(read));
        if (item.has("read_error")) {
            const auto &error = item.at("read_error");
            check(error.kind == Json::Boolean, "Expected a boolean read_error");
            tx.readError = error.text == "true";
        }
        capture.transactions.push_back(std::move(tx));
    }
    if (version == 2 && data.has("tppd_mmio")) {
        const auto &item = data.at("tppd_mmio");
        auto &mmio = capture.tppdMmio;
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
    }
    return decodeAdlTimings(capture);
}

std::string adlTimingJson(const IntelMemorySnapshot &s) {
    std::string out = std::string("{\"format\":\"") + (s.version == 2 ? adlTimingFormatV2 : adlTimingFormat) + "\",\"cpu\":\"intel-06_b7\",\"host_bridge\":\"8086:a700\",\"rtl\":[";
    for (unsigned i = 0; i < s.adl.rtl.size(); ++i) {
        if (i) out += ',';
        out += hex(s.adl.rtl[i], 16);
    }
    out += "],\"selected_row\":" + (s.adl.hasSelection ? std::to_string(s.adl.selectedRow) : "null") + ",\"transactions\":[";
    for (const auto &tx : s.adl.transactions) {
        if (out.back() != '[') out += ',';
        out += "{\"request\":" + hex(tx.request,16);
        if (!tx.field.empty()) out += ",\"field\":\"" + tx.field + '"';
        out += ",\"reads\":[";
        for (const auto read : tx.reads) {
            if (out.back() != '[') out += ',';
            out += hex(read,16);
        }
        out += tx.readError ? "],\"read_error\":true}" : "]}";
    }
    out += "]";
    const auto &mmio = s.adl.tppdMmio;
    const char *requestStatus = mmio.requestStatus == IntelAdlTimingMmio::Ok ? "\"ok\"" : mmio.requestStatus == IntelAdlTimingMmio::Error ? "\"error\"" : "null";
    if (s.version == 2 && mmio.state != IntelAdlTimingMmio::Missing) {
        out += ",\"tppd_mmio\":{\"offset\":" + hex(mmio.offset,8);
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
        else out += mmio.state == IntelAdlTimingMmio::MappingFailed ? ",\"mapping_failed\":true" : ",\"read_error\":true";
        out += '}';
    }
    out += ",\"offline\":true,\"origin_verified\":false,\"presence_mask\":" + std::to_string(s.adlPresenceMask) +
        ",\"target_id\":" + (s.adlTargetId ? std::to_string(s.adlTargetId) : "null") +
        ",\"controller\":" + (s.adlTargetId ? std::to_string(s.target.controller) : "null") +
        ",\"channel\":" + (s.adlTargetId ? std::to_string(s.target.channel) : "null") + ",\"fields\":[";
    const auto &fields = intelAdlTimingFields(s.version);
    for (unsigned i = 0; i < fields.size(); ++i) {
        if (i) out += ',';
        const auto &f = fields[i];
        const auto &v = s.values[i];
        const auto &result = s.adlResults[i];
        const bool completed = result.hasReply && !(result.lastReply >> 63);
        out += "{\"name\":\"" + std::string(f.name) + '"';
        if (s.version == 2) out += ",\"source\":\"intel_adl_memtime::timings_adl3\"";
        out += ",\"index\":" + hex(f.index,2) + ",\"low\":" + std::to_string(f.low) +
            ",\"high\":" + std::to_string(f.high) + ",\"encoded\":" + (result.hasReply ? std::to_string(v.encoded) : "null") +
            ",\"display\":" + (result.hasReply ? std::to_string(v.encoded + f.displayBias) : "null") + ",\"error\":" + std::to_string(v.error) +
            ",\"confirmed\":" + (v.error ? "false" : "true") + ",\"original_display_reached\":" + (result.originalDisplayReached ? "true" : "false") +
            ",\"last_reply\":" + (result.hasReply ? hex(result.lastReply,16) : "null") +
            ",\"completion_code\":" + (completed ? std::to_string((result.lastReply >> 32) & 0xff) : "null");
        if (s.version == 2 && i == 2) out += std::string(",\"previous_row_incomplete\":") + (s.adlTppdPreviousRowIncomplete ? "true" : "false");
        out += '}';
    }
    if (s.version == 2) {
        const auto &v = s.values[3];
        const auto &result = s.adlResults[3];
        const auto display = result.hasReply ? std::to_string(v.encoded) : "null";
        const bool rawWord = mmio.state == IntelAdlTimingMmio::Read || (mmio.state == IntelAdlTimingMmio::KmodResult && result.hasReply);
        out += ",{\"name\":\"tPPD\",\"source\":\"intel_memtime::timings_adl\",\"offset\":" + hex(s.adlTppdOffset,8) +
            ",\"controller\":" + std::to_string(s.adlTppdOffset == 0xe000 ? 0 : 1) + ",\"channel\":0,\"low\":20,\"high\":23,\"raw\":" +
            (rawWord ? hex(result.lastReply,8) : "null") + ",\"accessor_return\":" +
            (result.hasReply ? hex(result.lastReply,8) : "null") + ",\"encoded\":" + display + ",\"display\":" + display +
            ",\"error\":" + std::to_string(v.error) + ",\"confirmed\":" + (v.error ? "false" : "true") +
            ",\"original_display_reached\":" + (result.originalDisplayReached ? "true" : "false");
        if (mmio.state == IntelAdlTimingMmio::KmodResult) {
            const auto consumed = mmio.kmodSamplesConsumed();
            out += std::string(",\"backend\":\"kmod\",\"request_status\":") + requestStatus +
                ",\"completion_reached\":" + (mmio.kmodCompleted() ? "true" : "false") + ",\"samples_consumed\":" + std::to_string(consumed) +
                ",\"last_completion\":" + (consumed ? hex(mmio.completionReads[consumed-1],16) : "null") +
                ",\"returned_word\":" + (mmio.hasReturnedWord ? hex(mmio.returnedWord,16) : "null");
        }
        out += '}';
        return out + "],\"tppd_comparison\":\"" + intelAdlTppdComparison(s) + "\"}";
    }
    return out + "]}";
}
}
std::size_t IntelAdlTimingMmio::kmodSamplesConsumed() const {
    for (std::size_t i = 0; i < completionReads.size(); ++i) {
        if (completionReads[i] == 1) return i+1;
    }
    return completionReads.size();
}
bool IntelAdlTimingMmio::kmodCompleted() const {
    const auto n = kmodSamplesConsumed();
    return n && completionReads[n-1] == 1;
}
const std::array<IntelAdlTimingField, 2> &intelAdlTimingFields() {
    static const std::array<IntelAdlTimingField, 2> fields{{{"CMD Rate", 0x17, 3, 4, 1}, {"tRPab_ext", 0x06, 8, 12, 0}}};
    return fields;
}
const std::vector<IntelAdlTimingField> &intelAdlTimingFields(unsigned version) {
    const auto &original = intelAdlTimingFields();
    static const std::vector<IntelAdlTimingField> v1(original.begin(), original.end());
    static const std::vector<IntelAdlTimingField> v2{original[0], original[1], {"tPPD", 0x06, 20, 23, 0}};
    return version == 2 ? v2 : v1;
}
const char *intelAdlTppdComparison(const IntelMemorySnapshot &s) {
    if (!s.valid || !s.adlMailbox || s.version != 2 || s.values.size() != 4) return "missing";
    if (!s.adlResults[2].hasReply || !s.adlResults[3].hasReply) return "missing";
    if (s.values[2].error || s.values[3].error) return "unconfirmed";
    return s.values[2].encoded == s.values[3].encoded ? "same" : "different";
}
const std::vector<IntelMemoryRegisterSpec> &intelMemoryRegisters(unsigned version) {
    // Intel 743846-001, sections 3.2.46, 3.2.49-50, 3.2.70-76, 3.2.79-83,
    // 3.2.88-91, 3.2.93-94, 3.2.100 and 3.2.103. Context precedes timing registers.
    static const std::vector<IntelMemoryRegisterSpec> specs = {
        {0xd800,4}, {0xd80c,4}, {0xe454,4}, {0xe088,8}, {0xe000,8}, {0xe008,4},
        {0xe00c,4}, {0xe010,4}, {0xe014,4}, {0xe018,4}, {0xe070,8}, {0xe43c,4},
        {0xe020,8}, {0xe050,8}, {0xe438,4}, {0xe440,4}, {0xe448,8}, {0xe4c0,8}, {0xe0b8,4},
        {0xe080,4}, {0xe478,4}, {0xe428,4}
    };
    static const std::vector<IntelMemoryRegisterSpec> v1(specs.begin(), specs.begin()+12), v2(specs.begin(), specs.begin()+14),
        v3(specs.begin(), specs.begin()+18), v4(specs.begin(), specs.begin()+19), v5(specs.begin(), specs.begin()+21), empty;
    return version == 6 ? specs : version == 5 ? v5 : version == 4 ? v4 : version == 3 ? v3 : version == 2 ? v2 : version == 1 ? v1 : empty;
}
const std::vector<IntelMemoryField> &intelMemoryFields(unsigned version) {
    static const std::vector<IntelMemoryField> fields = {
        {"tCL",0xe070,16,22,3}, {"tRCD",0xe000,51,58,3}, {"tRP",0xe000,0,7,3},
        {"tRAS",0xe000,42,50,3}, {"tCWL",0xe070,24,31,3},
        {"tWRPRE",0xe000,32,41,3}, {"tRDPRE",0xe000,13,19,3}, {"tPPD",0xe000,20,23,1},
        {"tFAW",0xe008,0,8,3}, {"tRRD_SG",0xe008,9,14,3}, {"tRRD_DG",0xe008,15,21,3},
        {"tREFSBRD",0xe008,24,31,2}, {"tRFC",0xe43c,18,30,3}, {"tREFI",0xe43c,0,17,3},
        {"tRDRD_SG",0xe00c,0,6,3}, {"tRDRD_DG",0xe00c,8,14,3},
        {"tRDRD_DR",0xe00c,16,23,3}, {"tRDRD_DD",0xe00c,24,31,3},
        {"tRDWR_SG",0xe010,0,7,3}, {"tRDWR_DG",0xe010,8,15,3},
        {"tRDWR_DR",0xe010,16,23,3}, {"tRDWR_DD",0xe010,24,31,3},
        {"tWRRD_SG",0xe014,0,8,3}, {"tWRRD_DG",0xe014,9,17,3},
        {"tWRRD_DR",0xe014,18,24,3}, {"tWRRD_DD",0xe014,25,31,3},
        {"tWRWR_SG",0xe018,0,6,3}, {"tWRWR_DG",0xe018,8,14,3},
        {"tWRWR_DR",0xe018,16,22,3}, {"tWRWR_DD",0xe018,24,31,3},
        {"RTL_Rank0",0xe020,0,7,3,"QCLK",1}, {"RTL_Rank1",0xe020,8,15,3,"QCLK",2},
        {"RTL_Rank2",0xe020,16,23,3,"QCLK",4}, {"RTL_Rank3",0xe020,24,31,3,"QCLK",8},
        {"tPRPDEN",0xe050,59,63,3}, {"tCSL",0xe050,48,53,3,"MC_DCLK"},
        {"tCSH",0xe050,42,47,3,"MC_DCLK"}, {"tWRPDEN",0xe050,32,41,3},
        {"tRDPDEN",0xe050,21,28,3}, {"tXPDLL",0xe050,14,20,1},
        {"tXP",0xe050,7,13,3}, {"tCKE",0xe050,0,6,3},
        {"tCPDED",0xe088,56,60,1,"tCK",0,true},
        // These are programmed policy/delay codes, including zero. Reading
        // them does not validate firmware configuration against recommendations.
        {"tREFIx9",0xe438,24,31,3,"1024_DCLK",0,true},
        {"Refresh_block_wait",0xe438,20,23,3,"MC_DCLK",0,true},
        {"Self_refresh_exit_debits",0xe438,18,19,3,"count",0,true},
        {"High_priority_refresh_on_MRS",0xe438,17,17,3,"flag",0,true},
        {"Count_tREFI_when_refresh_disabled",0xe438,16,16,3,"flag",0,true},
        {"Refresh_panic_watermark",0xe438,12,15,3,"tREFI_count",0,true},
        {"Refresh_high_priority_watermark",0xe438,8,11,3,"tREFI_count",0,true},
        {"Opportunistic_refresh_idle",0xe438,0,7,3,"DCLK",0,true},
        // 3.2.91 and 3.2.103 do not specify units for TXSDLL / TSR.
        {"tXSDLL",0xe440,0,12,3,"encoded",0,true},
        {"tZQCAL",0xe448,32,44,2,"2*tCK",0,true},
        {"tZQCS",0xe448,10,20,1,"tCK",0,true},
        {"tZQLAT",0xe448,10,20,2,"tCK",0,true},
        {"tCKESR",0xe4c0,52,57,1,"encoded",0,true},
        {"Self_refresh_tCSL",0xe4c0,52,57,2,"encoded",0,true},
        // 3.2.83: these are permission/configuration bits and programmed
        // durations, not evidence that a power state is currently active.
        {"DDRIO_self_refresh_enable",0xe0b8,31,31,3,"flag",0,true},
        {"DDRIO_power_down_enable",0xe0b8,30,30,3,"flag",0,true},
        {"DDRIO_idle_enable",0xe0b8,29,29,3,"flag",0,true},
        {"DDRIO_CKE_valid_enable",0xe0b8,28,28,3,"flag",0,true},
        {"DDRIO_CKE_valid_length",0xe0b8,24,27,3,"DCLK",0,true},
        {"DDRIO_self_refresh_length",0xe0b8,20,23,3,"MC_DCLK",0,true},
        {"DDRIO_self_refresh_latency",0xe0b8,14,19,3,"8*tCK",0,true},
        {"DDRIO_power_down_length",0xe0b8,10,13,3,"MC_DCLK",0,true},
        {"DDRIO_power_down_latency",0xe0b8,5,9,3,"tCK",0,true},
        {"DDRIO_idle_length",0xe0b8,1,4,3,"encoded",0,true},
        {"DDRIO_raise_CKE_after_exit",0xe0b8,0,0,3,"flag",0,true},
        // 3.2.81: each mask selects ODT pins 3:0 when accessing this target
        // rank. These are stored masks; the matrix enable bit is not defined
        // in the published SC_GS_CFG table. No active termination is inferred.
        {"ODT_read_rank0_mask",0xe080,0,3,3,"odt_pin_mask",1,true},
        {"ODT_read_rank1_mask",0xe080,4,7,3,"odt_pin_mask",2,true},
        {"ODT_read_rank2_mask",0xe080,8,11,3,"odt_pin_mask",4,true},
        {"ODT_read_rank3_mask",0xe080,12,15,3,"odt_pin_mask",8,true},
        {"ODT_write_rank0_mask",0xe080,16,19,3,"odt_pin_mask",1,true},
        {"ODT_write_rank1_mask",0xe080,20,23,3,"odt_pin_mask",2,true},
        {"ODT_write_rank2_mask",0xe080,24,27,3,"odt_pin_mask",4,true},
        {"ODT_write_rank3_mask",0xe080,28,31,3,"odt_pin_mask",8,true},
        // 3.2.100: additions/subtractions are DCLK counts. The Gear2 1QCLK
        // option is a configuration flag, not a duration in this clock domain.
        // Do not combine these with tCWL to claim an effective delay or IOL.
        {"Write_delay_add_tCWL",0xe478,6,11,3,"DCLK",0,true},
        {"Write_delay_subtract_tCWL",0xe478,0,5,3,"DCLK",0,true},
        {"Write_delay_add_1QCLK",0xe478,12,12,3,"flag",0,true},
        // 3.2.88: cached DDR4 MPR categories. Zero means cold; 3 is reserved.
        // Reading this register neither triggers MPR nor establishes freshness.
        {"DDR4_temperature_rank0",0xe428,0,1,1,"temperature_class",1,true},
        {"DDR4_temperature_rank1",0xe428,8,9,1,"temperature_class",2,true},
        {"DDR4_temperature_rank2",0xe428,16,17,1,"temperature_class",4,true},
        {"DDR4_temperature_rank3",0xe428,24,25,1,"temperature_class",8,true}
    };
    static const std::vector<IntelMemoryField> v1(fields.begin(), fields.begin()+30), v2(fields.begin(), fields.begin()+43),
        v3(fields.begin(), fields.begin()+57), v4(fields.begin(), fields.begin()+68), v5(fields.begin(), fields.begin()+79), empty;
    return version == 6 ? fields : version == 5 ? v5 : version == 4 ? v4 : version == 3 ? v3 : version == 2 ? v2 : version == 1 ? v1 : empty;
}
const IntelMemoryTemperatureClass *intelMemoryTemperature(const IntelMemoryField &field, const IntelMemoryValue &value) {
    static const IntelMemoryTemperatureClass classes[] = {
        {"cold","Cold (<45 C)",1}, {"normal","Normal (45-85 C)",1}, {"hot","Hot (>85 C)",2}
    };
    return field.offset == 0xe428 && !value.error && value.encoded < 3 ? &classes[value.encoded] : nullptr;
}
const char *intelMemoryUnit(const IntelMemorySnapshot &s, const IntelMemoryField &f) {
    // QCLK and MC DCLK are already controller-domain quantities. Do not apply
    // the DRAM timing divide override, or guess a tCK/ns conversion, to them.
    const std::string unit = f.unit;
    return (unit == "tCK" || unit == "2*tCK" || unit == "8*tCK") && (s.noGear2Divide || s.noGear4Divide) ? "encoded" : f.unit;
}
std::uint32_t intelMemoryOffset(const IntelMemoryTarget &t, std::uint32_t offset) {
    return offset + t.controller * 0x10000 + (offset == 0xd800 ? 0 : t.channel * (offset == 0xd80c ? 4 : 0x800));
}
IntelMemorySnapshot decodeIntelMemory(const IntelMemoryTarget &t, const std::vector<IntelMemoryRegister> &registers, unsigned version) {
    IntelMemorySnapshot out; out.target = t; out.version = version;
    const auto &specs = intelMemoryRegisters(version);
    if (specs.empty() || t.controller > 1 || t.channel > 1 || registers.size() != specs.size()) { out.error = -EINVAL; return out; }
    std::map<std::uint32_t, std::uint64_t> raw;
    for (const auto &r : registers) {
        if (!raw.emplace(r.offset, r.raw).second) { out.error = -EINVAL; return out; }
    }
    for (const auto &spec : specs) {
        const auto it = raw.find(spec.offset);
        if (it == raw.end() || (spec.width == 4 && it->second > UINT32_MAX)) { out.error = -EINVAL; return out; }
        const auto full = spec.width == 4 ? UINT64_C(0xffffffff) : UINT64_MAX;
        const bool policy = spec.offset == 0xe438 || spec.offset == 0xe440 || spec.offset == 0xe448 || spec.offset == 0xe4c0 ||
            spec.offset == 0xe0b8 || spec.offset == 0xe080 || spec.offset == 0xe478 || spec.offset == 0xe428;
        if (it->second == full || (!it->second && spec.offset != 0xd800 && spec.offset != 0xe088 && !policy)) { out.error = -ENODATA; return out; }
    }
    out.dramType = unsigned(raw[0xd800] & 7);
    if (out.dramType > 1) { out.error = -ENOTSUP; return out; }
    if (!out.dramType && t.channel) { out.error = -ENODEV; return out; }
    // Rank occupancy resets to 0x0f even for an unpopulated channel. A real
    // channel also requires a nonzero DIMM L or S size (section 3.2.49).
    if (!(raw[0xd80c] & 0x007f007f)) { out.error = -ENODATA; return out; }
    const auto occupancy = raw[0xe454];
    if (!occupancy || (occupancy & ~UINT64_C(15))) { out.error = -ENODATA; return out; }
    out.rankMask = unsigned(occupancy);
    const auto scheduler = raw[0xe088];
    out.gear2 = (scheduler & (UINT64_C(1) << 31)) != 0;
    out.gear4 = (scheduler & (UINT64_C(1) << 15)) != 0;
    out.noGear2Divide = (scheduler & (UINT64_C(1) << 30)) != 0;
    out.noGear4Divide = (scheduler & (UINT64_C(1) << 16)) != 0;
    out.commandStretch = unsigned((scheduler >> 3) & 3); out.nTo1 = unsigned((scheduler >> 5) & 7);
    for (const auto &field : intelMemoryFields(version)) {
        IntelMemoryValue v;
        v.encoded = unsigned((raw[field.offset] >> field.low) & ((UINT64_C(1) << (field.high - field.low + 1)) - 1));
        if (!(field.dramTypes & (1u << out.dramType))) v.error = -ENOTSUP;
        else if (field.rankBit && !(out.rankMask & field.rankBit)) v.error = -ENODEV;
        else if (field.offset == 0xe428 && v.encoded == 3) v.error = -ENODATA;
        // Do not turn an uninitialized register into a timing measurement.
        // tCPDED and subsequent policy/delay codes preserve zero as configured.
        // Absent ranks have no RTL measurement or applicable ODT target mask.
        else if (!v.encoded && !field.zeroAllowed) { out.error = -ENODATA; out.values.clear(); return out; }
        out.values.push_back(v);
    }
    out.registers = registers; out.valid = true; return out;
}
IntelMemorySnapshot readIntelMemory(HardwareSession &s, const IntelMemoryTarget &t) {
    IntelMemorySnapshot out; out.target = t; out.offline = false;
    if (t.controller > 1 || t.channel > 1) { out.error = -EINVAL; return out; }
    if ((out.error = intel_mchbar::identify(s,t.cpu,out.identity))) return out;
    if ((out.error = intel_mchbar::readContext(s,out.mchbar))) return out;
    out.pciIdentity = 0xa7008086;
    std::vector<IntelMemoryRegister> registers;
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (const auto &spec : intelMemoryRegisters()) {
            if ((out.error = s.checkpoint())) return out;
            Request req; req.space = Space::Memory; req.width = spec.width;
            req.address = (out.mchbar & baseMask) + intelMemoryOffset(t, spec.offset);
            const auto r = s.execute(req); if ((out.error = r.error)) return out;
            if (spec.offset == 0xd800) {
                if (r.value == UINT32_MAX || (r.value & 7) > 1) { out.error = -ENOTSUP; return out; }
                if (!(r.value & 7) && t.channel) { out.error = -ENODEV; return out; }
            }
            if (spec.offset == 0xe454 && (!r.value || (r.value & ~UINT64_C(15)))) { out.error = -ENODATA; return out; }
            if (spec.offset == 0xd80c && (r.value == UINT32_MAX || !(r.value & 0x007f007f))) { out.error = -ENODATA; return out; }
            if (!pass) { IntelMemoryRegister v; v.offset = spec.offset; v.raw = r.value; registers.push_back(v); }
            else {
                for (const auto &v : registers) if (v.offset == spec.offset && v.raw != r.value) { out.error = -EAGAIN; return out; }
            }
        }
        std::uint64_t bar = 0;
        if ((out.error = intel_mchbar::readContext(s,bar))) return out;
        if (bar != out.mchbar) { out.error = -EAGAIN; return out; }
    }
    const auto decoded = decodeIntelMemory(t, registers); out.error = decoded.error;
    if (!out.error) {
        const auto id = out.identity; const auto bar = out.mchbar;
        out = decoded; out.offline = false; out.identity = id; out.mchbar = bar; out.pciIdentity = 0xa7008086;
    }
    return out;
}
std::string intelMemoryJson(const IntelMemorySnapshot &s) {
    if (!s.valid || s.error) return "null";
    if (s.adlMailbox) {
        try {
            const auto decoded = decodeAdlTimings(s.adl);
            return decoded.valid ? adlTimingJson(decoded) : "null";
        } catch (const std::invalid_argument &) { return "null"; }
    }
    const auto d = decodeIntelMemory(s.target, s.registers, s.version);
    if (d.error) return "null";
    const auto boolean = [](bool v) { return v ? "true" : "false"; };
    std::string out = "{\"format\":\"octool-intel-memory-v" + std::to_string(d.version) + "\",\"layout\":\"raptor-lake-s-743846-001\",\"controller\":" + std::to_string(s.target.controller) +
        ",\"channel\":" + std::to_string(s.target.channel) + ",\"dram_type\":\"" + (d.dramType ? "DDR5" : "DDR4") +
        "\",\"rank_mask\":" + std::to_string(d.rankMask) + ",\"gear2\":" + boolean(d.gear2) + ",\"gear4\":" + boolean(d.gear4) +
        ",\"no_gear2_divide\":" + boolean(d.noGear2Divide) + ",\"no_gear4_divide\":" + boolean(d.noGear4Divide) +
        ",\"command_stretch_encoded\":" + std::to_string(d.commandStretch) + ",\"n_to_1_encoded\":" + std::to_string(d.nTo1) +
        ",\"offline\":" + boolean(s.offline) + ",\"origin_verified\":false,\"atomic_snapshot_guaranteed\":false";
    if (d.version >= 6) out += ",\"temperature_freshness_verified\":false";
    out += ",\"registers\":[";
    for (const auto &r : s.registers) {
        if (out.back() != '[') out += ',';
        out += "{\"offset\":" + hex(r.offset, 8) + ",\"raw\":" + hex(r.raw, 16) + '}';
    }
    out += "],\"fields\":[";
    const auto &fields = intelMemoryFields(d.version);
    for (std::size_t i = 0; i < fields.size(); ++i) {
        if (i) out += ',';
        const auto &v = d.values[i]; const auto &f = fields[i];
        out += "{\"name\":\"" + std::string(f.name) + "\",\"offset\":" + hex(f.offset, 8) + ",\"low\":" + std::to_string(f.low) +
            ",\"high\":" + std::to_string(f.high) + ",\"error\":" + std::to_string(v.error) + ",\"encoded\":" +
            (v.error ? "null" : std::to_string(v.encoded)) + ",\"unit\":" + (v.error ? "null" : "\"" + std::string(intelMemoryUnit(d,f)) + "\"");
        if (f.offset == 0xe428) {
            const auto *temperature = intelMemoryTemperature(f,v);
            out += ",\"temperature_class\":" + (temperature ? "\"" + std::string(temperature->name) + "\"" : "null") +
                ",\"required_refresh_multiplier\":" + (temperature ? std::to_string(temperature->requiredRefreshMultiplier) : "null");
        }
        out += '}';
    }
    return out + "]}";
}
IntelMemorySnapshot parseIntelMemoryCapture(const std::string &json) {
    using namespace capture_json;
    IntelMemorySnapshot out;
    try {
        const auto root = Parser(json).parse(); const Json *data = &root;
        check(root.kind == Json::Object, "Expected snapshot object");
        if (root.has("schema_version")) {
            check(!root.has("format") && uint(root.at("schema_version"), 1) == 1 && equals(root.at("ok"), Json::Boolean, "true") &&
                uint(root.at("error"), 0) == 0, "Only successful schema v1 reports can be imported");
            check(equals(root.at("command"), Json::String, "intel-memory-read") || equals(root.at("command"), Json::String, "intel-memory-decode"), "Not an Intel memory report");
            data = &root.at("data").at("memory");
        }
        const bool adlV2 = equals(data->at("format"), Json::String, adlTimingFormatV2);
        if (adlV2 || equals(data->at("format"), Json::String, adlTimingFormat)) {
            check(!root.has("schema_version") || equals(root.at("command"), Json::String, "intel-memory-decode"),
                  "Original timing mailbox captures require an offline report");
            out = parseAdlTimings(*data, adlV2 ? 2 : 1);
            // Saved traces include derived fields. Keep them importable by
            // both 64 KiB file readers even for long pending observations.
            if (out.valid && out.adl.tppdMmio.state == IntelAdlTimingMmio::KmodResult)
                check(adlTimingJson(out).size() <= 65536, "Rendered timing capture exceeds the 64 KiB snapshot limit");
            return out;
        }
        const unsigned version = equals(data->at("format"), Json::String, "octool-intel-memory-v1") ? 1 :
            equals(data->at("format"), Json::String, "octool-intel-memory-v2") ? 2 :
            equals(data->at("format"), Json::String, "octool-intel-memory-v3") ? 3 :
            equals(data->at("format"), Json::String, "octool-intel-memory-v4") ? 4 :
            equals(data->at("format"), Json::String, "octool-intel-memory-v5") ? 5 :
            equals(data->at("format"), Json::String, "octool-intel-memory-v6") ? 6 : 0;
        check(version &&
            equals(data->at("layout"), Json::String, "raptor-lake-s-743846-001"), "Unsupported Intel memory layout");
        IntelMemoryTarget t; t.controller = uint(data->at("controller"), 1); t.channel = uint(data->at("channel"), 1);
        const auto &regs = data->at("registers");
        check(regs.kind == Json::Array && regs.items.size() == intelMemoryRegisters(version).size(), "Expected a complete register snapshot for the declared version");
        std::vector<IntelMemoryRegister> registers;
        for (const auto &item : regs.items) { IntelMemoryRegister r; r.offset = word(item.at("offset")); r.raw = word64(item.at("raw")); registers.push_back(r); }
        out = decodeIntelMemory(t, registers, version);
        if (out.error) out.detail = "Invalid, absent or unsupported channel register geometry";
    } catch (const std::invalid_argument &e) { out = IntelMemorySnapshot{}; out.error = -EINVAL; out.detail = e.what(); }
    return out;
}
} }
