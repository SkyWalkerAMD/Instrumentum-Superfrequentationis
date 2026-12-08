// SPDX-License-Identifier: GPL-2.0-only
#include "r6_x870e_b.h"
#include "bounded_json.h"
#include <algorithm>
#include <cstring>
#include <limits>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;

const char *const quirk294 = "granite_smu_common_294_zero_reply_hides_fallback";
const char *const verification = "\"same_boot_verified\":false,\"mp5_commit_verified\":false";

class Record {
public:
    void add(const std::string &key, const std::string &value) {
        if (!members.empty()) members += ',';
        members += '"' + key + "\":" + value;
    }
    std::string json() const { return '{' + members + '}'; }
private:
    std::string members;
};

std::uint32_t number(const Json &input, const char *key, Record &record,
                     unsigned maximum = UINT32_MAX) {
    const auto value = capture_json::uint(input.at(key), maximum);
    record.add(key, std::to_string(value));
    return value;
}

void append(std::string &array, const std::string &value) {
    if (array.size() != 1) array += ',';
    array += value;
}

std::vector<std::uint32_t> words(const Json &input, const char *key, Record &record,
                                 std::size_t maximum = 256) {
    const auto &array = input.at(key);
    check(array.kind == Json::Array && array.items.size() <= maximum, "Invalid common PM word array");
    std::vector<std::uint32_t> result;
    std::string normalized = "[";
    for (const auto &item : array.items) {
        const auto value = capture_json::uint(item, UINT32_MAX);
        result.push_back(value);
        append(normalized, std::to_string(value));
    }
    record.add(key, normalized + ']');
    return result;
}

GranitePmCommonWord readWord(const std::vector<std::uint8_t> &pm, unsigned offset) {
    GranitePmCommonWord word;
    if (offset >= pm.size()) return word;
    word.byteCount = static_cast<unsigned>(std::min<std::size_t>(4, pm.size() - offset));
    static const char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < word.byteCount; ++i) {
        const auto byte = pm[offset + i];
        word.rawWord |= static_cast<std::uint32_t>(byte) << (8 * i);
        word.bytesHex += hex[byte >> 4];
        word.bytesHex += hex[byte & 15];
    }
    return word;
}

std::string wordJson(const GranitePmCommonWord &word, unsigned index, const char *storage) {
    return "{\"byte_offset\":" + std::to_string(index * 4) +
        ",\"byte_count\":" + std::to_string(word.byteCount) +
        ",\"raw_bytes\":\"" + word.bytesHex + "\",\"storage\":\"" + storage +
        "\",\"raw_word\":" + (word.byteCount == 4 ? std::to_string(word.rawWord) : "null") + '}';
}

const char *match(const GranitePmCommonWord &word, std::uint32_t candidate) {
    if (word.byteCount < 4) return "null";
    return word.rawWord == candidate ? "true" : "false";
}

// 0x3d0f2 arms a one-byte latch. In the zero-status path 0x3122f
// reads it again after two calls. A prior nonzero value cannot predict
// the increment if a callback changed the latch between the reads.
std::string service288(const Json &input, const GranitePmCommonWord &observed, Record &record) {
    auto counter = number(input, "before", record);
    auto latch = number(input, "latch", record, 255);
    const auto &events = input.at("events");
    check(events.kind == Json::Array && events.items.size() <= 256, "Invalid PM 288 event count");
    std::string normalized = "[", states = "[";
    const char *stop = nullptr;
    for (const auto &event : events.items) {
        Record source;
        const auto &op = event.at("op");
        if (capture_json::equals(op, Json::String, "arm")) {
            source.add("op", "\"arm\"");
            if (!stop) latch = 1;
        } else {
            check(capture_json::equals(op, Json::String, "service"), "Unknown PM 288 event");
            source.add("op", "\"service\"");
            const auto gate = number(event, "gate", source, 255);
            const bool hasStatus = event.has("status") && event.at("status").kind != Json::Null;
            const auto status = hasStatus ? number(event, "status", source) : 0u;
            if (!hasStatus) source.add("status", "null");
            const auto second = event.has("second_latch") ? number(event, "second_latch", source, 255) : latch;
            if (!stop && !gate) {
                if (!hasStatus) stop = "pending_status";
                else if ((status & 255u) > 5u) stop = "diagnostic_branch";
                else if (!(status & 255u)) {
                    if (second) ++counter;
                    latch = 0;
                }
            }
        }
        append(normalized, source.json());
        if (!stop) append(states, '[' + std::to_string(latch) + ',' + std::to_string(counter) + ']');
    }
    record.add("events", normalized + ']');
    return "{\"counter_at_boundary\":" + std::to_string(counter) +
        ",\"remaining_latch\":" + std::to_string(latch) + ",\"completed_event_states\":" + states +
        "],\"stop\":" + (stop ? '"' + std::string(stop) + '"' : "null") +
        ",\"matches_table\":" + match(observed, counter) + '}';
}

// The caller acknowledges at 0x1f35f before testing its flag. An exhausted
// synthetic register stream ends at the original load, with the flag intact.
std::string service289(const Json &input, const GranitePmCommonWord &observed, Record &record) {
    auto counter = number(input, "before", record);
    auto flag = number(input, "caller_flag", record, 255);
    const auto ready = words(input, "ready", record);
    const auto busy = words(input, "busy", record);
    std::size_t used = 0;
    const char *pending = nullptr;
    if (flag) {
        bool readySeen = false;
        for (const auto value : ready) {
            ++used;
            if (value & 0x80000000u) { readySeen = true; break; }
        }
        if (!readySeen) pending = ready.empty() ? "0x3cdba" : "0x3cdc9";
        else {
            bool idle = false;
            for (const auto value : busy) {
                ++used;
                if (!(value & 0x3000u)) { idle = true; break; }
            }
            if (!idle) pending = busy.empty() ? "0x3ce14" : "0x3ce22";
            else { ++counter; flag = 0; }
        }
    }
    return "{\"ack_seen\":true,\"counter_at_boundary\":" + std::to_string(counter) +
        ",\"remaining_caller_flag\":" + std::to_string(flag) + ",\"consumed_register_replies\":" + std::to_string(used) +
        ",\"pending_read_rva\":" + (pending ? '"' + std::string(pending) + '"' : "null") +
        ",\"matches_table\":" + match(observed, counter) + '}';
}

std::uint32_t floatBits(float value) {
    static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559, "binary32 required");
    std::uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

std::string service294(const Json &input, const GranitePmCommonWord &observed, Record &record,
                       std::string &summary) {
    auto pm = number(input, "before_bits", record);
    auto mirrors = words(input, "before_mirror_bits", record, 3);
    check(mirrors.size() == 3, "PM 294 needs three prior mirror words");
    const auto state = number(input, "state", record, 255);
    const auto status = number(input, "status", record);
    const auto reply = number(input, "reply_word", record);
    const auto index = number(input, "fallback_index", record, 255);
    const auto fallback = number(input, "fallback_byte", record, 255);
    const auto tag = reply >> 24;
    const bool updated = state == 3 && status == 1;
    const bool usesFallback = updated && !tag;
    if (updated) {
        // legacy_quirk granite_smu_common_294_zero_reply_hides_fallback
        // 0x37f05 publishes the +0.0 literal. The three other destinations
        // still take the binary32 conversion of byte[0xd24c + index].
        pm = tag ? floatBits(static_cast<float>(tag) * 0.1f) : 0u;
        std::fill(mirrors.begin(), mirrors.end(), usesFallback ? floatBits(static_cast<float>(fallback)) : pm);
    }
    std::string mirrorJson = "[";
    for (const auto value : mirrors) append(mirrorJson, std::to_string(value));
    summary = "Common PM 294 simulated bits " + std::to_string(pm) + ", internal mirror bits " +
        std::to_string(mirrors[0]) + " / " + std::to_string(mirrors[1]) + " / " + std::to_string(mirrors[2]) + ".";
    return "{\"updated\":" + std::string(updated ? "true" : "false") + ",\"pm_bits\":" + std::to_string(pm) +
        ",\"mirror_bits\":" + mirrorJson + "],\"fallback_address\":" +
        (usesFallback ? std::to_string(0xd24cu + index) : "null") +
        ",\"matches_table\":" + match(observed, pm) + ",\"legacy_quirk\":" +
        (usesFallback ? '"' + std::string(quirk294) + '"' : "null") + '}';
}

std::string display(const GranitePmCommonWord &word) {
    if (!word.byteCount) return "unavailable";
    if (word.byteCount == 4) return std::to_string(word.rawWord);
    return word.bytesHex + " (" + std::to_string(word.byteCount) + " of 4 bytes)";
}
}

GranitePmCommonWords decodeGranitePmCommonWords(const std::vector<std::uint8_t> &pm) {
    GranitePmCommonWords output;
    output.word288 = readWord(pm, 0x480);
    output.word289 = readWord(pm, 0x484);
    output.word294 = readWord(pm, 0x498);
    return output;
}

std::string granitePmCommonWordsJson(const GranitePmCommonWords &words) {
    return "{\"word_288\":" + wordJson(words.word288, 288, "u32") +
        ",\"word_289\":" + wordJson(words.word289, 289, "u32") +
        ",\"word_294\":" + wordJson(words.word294, 294, "binary32_bits") +
        ',' + verification + '}';
}

std::string granitePmCommonWordsSummary(const GranitePmCommonWords &words) {
    if (!words.word288.byteCount && !words.word289.byteCount && !words.word294.byteCount) return {};
    return "Common PM word 288 count " + display(words.word288) + ", word 289 count " +
        display(words.word289) + ", word 294 bits " + display(words.word294) + '.';
}

GranitePmProducerComparison compareGranitePmCommonServices(const Json &input, const GranitePmCommonWords &observed) {
    check(input.has("word_288") || input.has("word_289") || input.has("word_294"), "Missing common PM service input");
    Record source, output;
    GranitePmProducerComparison comparison;
    if (input.has("word_288")) {
        Record item;
        output.add("word_288", service288(input.at("word_288"), observed.word288, item));
        source.add("word_288", item.json());
    }
    if (input.has("word_289")) {
        Record item;
        output.add("word_289", service289(input.at("word_289"), observed.word289, item));
        source.add("word_289", item.json());
    }
    if (input.has("word_294")) {
        Record item;
        output.add("word_294", service294(input.at("word_294"), observed.word294, item, comparison.summary));
        source.add("word_294", item.json());
    }
    output.add("same_boot_verified", "false");
    output.add("mp5_commit_verified", "false");
    comparison.inputJson = source.json();
    comparison.resultJson = output.json();
    return comparison;
}
} }
