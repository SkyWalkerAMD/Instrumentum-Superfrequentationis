// SPDX-License-Identifier: GPL-2.0-only
#include "r7_x870e_a.h"
#include "board_panel.h"
#include "bounded_json.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <initializer_list>
#include <limits>
#include <locale>
#include <sstream>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using capture_json::uint;
using capture_json::word;
using Word = std::uint32_t;

constexpr char firmware[] = "ProArt X870E-CREATOR WIFI 2503 / 98.84.0";

void keys(const Json &value, std::initializer_list<const char *> names) {
    check(value.kind == Json::Object && value.members.size() == names.size(),
          "Unexpected members in the X870E firmware capture");
    for (const auto name : names) check(value.has(name), "Missing X870E firmware capture member");
}

std::string hex(Word n, unsigned digits = 8) {
    static const char alphabet[] = "0123456789abcdef";
    std::string value(digits + 2u, '0');
    value[1] = 'x';
    for (unsigned i = 0; i < digits; ++i) {
        value[digits + 1u - i] = alphabet[n & 15u];
        n >>= 4;
    }
    return value;
}

float binary32(Word bits) {
    static_assert(sizeof(float) == sizeof(Word) && std::numeric_limits<float>::is_iec559, "IEEE binary32 required");
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

Word bitsOf(float value) {
    Word bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

void field(BoardPanelResult &r, const char *key, const char *label, const std::string &value) {
    r.fields.emplace_back(key, label, value, value);
}

void binaryField(BoardPanelResult &r, const char *key, const char *label, Word bits) {
    std::ostringstream value;
    value.imbue(std::locale::classic());
    value << std::setprecision(std::numeric_limits<float>::max_digits10) << binary32(bits);
    r.fields.emplace_back(key, label, hex(bits), value.str());
}

void append(std::string &values, const std::string &value) {
    if (!values.empty()) values += ',';
    values += value;
}

// SMU 0x38148: low/high/alias tables and image fallback bytes at 0xd224/0xd210/0xd238/0xd24c.
struct SelectorRow { unsigned low, high, alias, fallback; };
constexpr std::array<SelectorRow, 5> rows{{
    {0x73c0, 0x73df, 0, 2}, {0x73e0, 0x73ff, 0, 2}, {0x7440, 0x745f, 0x73bf, 2},
    {0x7460, 0x747f, 0x73df, 2}, {0x7480, 0x749f, 0x73f0, 2}
}};

struct ReplyState {
    Word id = 0, pm = 0, mirror = 0x40a00000u, divided = 0, middle = 0;
    Word lastPacked = 0, first = 0, second = 0;
    unsigned selector = 0, stage = 0, countdown = 5, incomplete = 0, incompleteSends = 0;
    bool valid = false, enabled = false, packed = false, completed = false;
    std::string selections, selectionReplies, enableReplies, fallbackRows, scheduler, reads, replyCodes;
    std::string lastSubmitStatus, lastReplyStatus;
    std::string outcome = "initial";

    bool pending() const { return stage == 3; }
    void tick() {
        append(scheduler, std::to_string(stage) + '/' + std::to_string(countdown) + '/' + (pending() ? "1" : "0"));
    }
    void fallback() {
        append(fallbackRows, std::to_string(selector));
        mirror = bitsOf(static_cast<float>(rows[selector].fallback));
    }
};

void selectRow(ReplyState &s, Word id) {
    s.id = id & 0xffffu;
    // legacy_quirk x870e_smu_selector_first_match_shadows_alias
    const auto match = std::find_if(rows.begin(), rows.end(), [&](const SelectorRow &row) {
        return (s.id >= row.low && s.id <= row.high) || (s.id != 0 && s.id == row.alias);
    });
    s.valid = match != rows.end();
    if (s.valid) s.selector = static_cast<unsigned>(match - rows.begin());
    append(s.selections, s.valid ? std::to_string(s.selector) : "miss");
    append(s.selectionReplies, s.valid ? "1" : "255");
    s.outcome = s.valid ? "selected" : "unsupported selector";
}

void enable(ReplyState &s) {
    append(s.enableReplies, s.valid ? "1" : "255");
    if (!s.valid) { s.outcome = "enable rejected"; return; }
    if (!s.enabled) {
        s.enabled = true;
        s.stage = 2;
        s.countdown = 5;
        s.fallback();
    }
    s.outcome = "enabled";
}

std::array<float, 3> threeFloats(const Json &array) {
    check(array.kind == Json::Array && array.items.size() == 3, "Expected three X870E binary32 source words");
    std::array<float, 3> values{};
    for (unsigned i = 0; i < values.size(); ++i) {
        values[i] = binary32(word(array.items[i]));
        check(std::isfinite(values[i]), "X870E request conversion requires finite source values");
    }
    return values;
}

// Xtensa ROUND.S uses nearest-even for the two signed, representable source values.
Word roundedByte(float value) {
    const double n = value;
    check(n >= -2147483648.0 && n < 2147483648.0, "X870E rounded request source outside signed conversion range");
    const double floor = std::floor(n);
    auto rounded = static_cast<std::int64_t>(floor);
    const double fraction = n - floor;
    if (fraction > 0.5 || (fraction == 0.5 && rounded % 2 != 0)) ++rounded;
    return static_cast<Word>(rounded) & 255u;
}

Word packRequest(const Json &event) {
    const auto factors = threeFloats(event.at("factor_bits"));
    const auto source = threeFloats(event.at("source_bits"));
    const float minimum = std::min(1.0f, *std::min_element(factors.begin(), factors.end()));
    check(minimum >= 0.0f && source[0] >= 0.0f && static_cast<double>(source[0]) < 4294967296.0,
          "X870E unsigned request source outside conversion range");
    const auto count = uint(event.at("active_count"), 65535u);
    const Word first = static_cast<Word>(minimum * 100.0f);
    const Word next = (static_cast<Word>(source[0]) + (count >= 2 ? 30u : 0u)) & 255u;
    return first | (next << 8) | (roundedByte(source[1]) << 16) | (roundedByte(source[2]) << 24);
}

void submit(const Json &event, ReplyState &s) {
    keys(event, {"op", "status", "factor_bits", "source_bits", "active_count"});
    check(s.stage == 2 && s.countdown == 0, "X870E submission requires its five completed scheduler ticks");
    s.lastPacked = packRequest(event);
    s.packed = true;
    s.countdown = 5;
    append(s.reads, "submit-status");
    const Word status = word(event.at("status"));
    s.lastSubmitStatus = hex(status);
    if (status == 1) {
        s.stage = 3;
        s.outcome = "awaiting reply";
    } else {
        ++s.incompleteSends;
        if (status != 0) s.divided = s.middle = 0;
        s.outcome = status == 0 ? "submission busy" : "submission rejected";
    }
    s.tick();
}

void reply(const Json &event, ReplyState &s) {
    if (!s.pending()) {
        keys(event, {"op"});
        append(s.replyCodes, "2");
        s.outcome = "reply gate closed";
        return;
    }
    const Word status = word(event.at("status"));
    s.lastReplyStatus = hex(status);
    append(s.reads, "reply-status");
    if (status == 1) {
        keys(event, {"op", "status", "first_word", "second_word"});
        s.first = word(event.at("first_word"));
        s.second = word(event.at("second_word"));
        s.completed = true;
        append(s.reads, "first-word");
        append(s.reads, "second-word");
        append(s.replyCodes, "1");
        const float divisor = (s.second & (1u << 20)) ? 128.0f : 256.0f;
        s.divided = bitsOf(static_cast<float>(s.first & 0xffffu) / divisor);
        s.middle = bitsOf(static_cast<float>((s.first >> 16) & 255u) * 0.01f);
        const Word upper = s.first >> 24;
        s.pm = bitsOf(static_cast<float>(upper) * 0.1f);
        // legacy_quirk x870e_smu_pending_reply_uses_current_selector
        if (upper == 0) s.fallback();
        else s.mirror = s.pm;
        s.stage = 2;
        s.outcome = "reply ready";
    } else {
        keys(event, {"op", "status"});
        ++s.incomplete;
        if (status == 0) {
            append(s.replyCodes, "3");
            s.outcome = "reply pending";
        } else {
            append(s.replyCodes, "2");
            s.stage = 2;
            s.divided = s.middle = 0;
            s.outcome = "reply rejected";
        }
    }
    s.tick();
}

void applyEvent(const Json &event, ReplyState &s) {
    const auto &op = event.at("op");
    check(op.kind == Json::String, "Expected an X870E service event name");
    if (op.text == "select") {
        keys(event, {"op", "id_word"});
        selectRow(s, word(event.at("id_word")));
    } else if (op.text == "enable") {
        keys(event, {"op"});
        enable(s);
    } else if (op.text == "countdown") {
        keys(event, {"op", "ticks"});
        const auto ticks = uint(event.at("ticks"), 5);
        check(s.stage == 2 && ticks > 0 && ticks <= s.countdown, "X870E countdown exceeds available ticks");
        for (unsigned i = 0; i < ticks; ++i) { --s.countdown; s.tick(); }
        s.outcome = "request countdown";
    } else if (op.text == "submit") submit(event, s);
    else if (op.text == "reply") reply(event, s);
    else check(false, "Unknown X870E PM reply capture event");
}

void decodeReply(const Json &input, BoardPanelResult &r) {
    keys(input, {"firmware", "prior_pm_294_bits", "events"});
    const auto &events = input.at("events");
    check(events.kind == Json::Array && !events.items.empty() && events.items.size() <= 64,
          "Expected one to 64 X870E PM reply capture events");
    ReplyState s;
    s.pm = word(input.at("prior_pm_294_bits"));
    for (const auto &event : events.items) applyEvent(event, s);

    r.panel = "Granite SMU PM reply";
    field(r, "reply_outcome", "Last service event", s.outcome);
    field(r, "selector_id", "Stored selector ID (low 16 bits)", hex(s.id, 4));
    field(r, "selector_row", "Retained selector row", std::to_string(s.selector));
    field(r, "selector_valid", "Last selector query matched", s.valid ? "true" : "false");
    field(r, "selection_rows", "Selector matches in query order", s.selections);
    field(r, "selector_replies", "Selector response codes", s.selectionReplies);
    field(r, "enable_replies", "Enable response codes", s.enableReplies);
    field(r, "pm_fallback_rows", "Image fallback rows used by the three mirrors", s.fallbackRows);
    field(r, "callback_registered", "Scheduler slot 0x2a registered", s.enabled ? "true" : "false");
    field(r, "scheduler_state", "Scheduler state", std::to_string(s.stage));
    field(r, "countdown", "Request countdown", std::to_string(s.countdown));
    field(r, "pending", "Request awaiting a response", s.pending() ? "true" : "false");
    field(r, "scheduler_ticks", "State/countdown/pending after each scheduler tick", s.scheduler);
    field(r, "outgoing_word", "Last packed outbound request", s.packed ? hex(s.lastPacked) : "");
    field(r, "submit_status", "Last captured submission status word", s.lastSubmitStatus);
    field(r, "reply_status", "Last captured reply status word", s.lastReplyStatus);
    field(r, "ordered_reads", "External capture words consumed in order", s.reads);
    field(r, "reply_codes", "Reply helper result codes", s.replyCodes);
    field(r, "incomplete_requests", "Incomplete submission count", std::to_string(s.incompleteSends));
    field(r, "incomplete_replies", "Incomplete reply count", std::to_string(s.incomplete));
    field(r, "reply_first_word", "First word of last completed reply", s.completed ? hex(s.first) : "");
    field(r, "reply_second_word", "Second word of last completed reply", s.completed ? hex(s.second) : "");
    binaryField(r, "reply_divided_bits", "Local value from the low 16 bits", s.divided);
    binaryField(r, "reply_middle_bits", "Local value from bits 16 to 23", s.middle);
    binaryField(r, "pm_294_bits", "Published PM word 294", s.pm);
    binaryField(r, "mirror_bits", "Value in each of the three local mirrors", s.mirror);
    field(r, "external_reply_producer", "Producer of the external reply words", "unresolved");
    r.detail = "Firmware service from selector input through PM word 294. External status and response words come from the capture.";
}

constexpr std::size_t sourceCount = 127, recordCount = 167;

std::array<Word, recordCount> unpack(const Json &source) {
    check(source.kind == Json::Array && source.items.size() == sourceCount,
          "The X870E cold unpacker requires exactly 127 source words");
    std::array<Word, recordCount> record{};
    std::size_t i = 0, out = 0;
    for (; i < 7; ++i) record[out++] = uint(source.items[i], UINT32_MAX);
    for (; i < sourceCount; i += 3) {
        const Word a = uint(source.items[i], UINT32_MAX);
        const Word b = uint(source.items[i + 1], UINT32_MAX);
        const Word c = uint(source.items[i + 2], UINT32_MAX);
        record[out++] = a & 0xffffffu;
        record[out++] = (a >> 24) | ((b & 0xffffu) << 8);
        record[out++] = (b >> 16) | ((c & 0xffu) << 16);
        record[out++] = c >> 8;
    }
    return record;
}

void decodeCold(const Json &input, BoardPanelResult &r) {
    const unsigned mode = uint(input.at("packet_mode"), 1);
    if (mode == 0) {
        keys(input, {"firmware", "packet_mode", "source_words", "record_index"});
        const auto record = unpack(input.at("source_words"));
        const auto index = uint(input.at("record_index"), static_cast<unsigned>(recordCount - 1));
        unsigned tail = 6;
        for (unsigned i = 7; i < record.size(); ++i) if (record[i] != 0) tail = i;
        field(r, "source_bounds", "First and last captured source offsets", "0x010c..0x0304");
        field(r, "record_bounds", "First and last MP5 record word offsets", "0x7858..0x7af0");
        field(r, "record_index", "Selected record index", std::to_string(index));
        field(r, "record_word", "Selected decoded MP5 record word", hex(record[index]));
        field(r, "record_tail_index", "Last nonzero tail index (initialized to 6)", std::to_string(tail));
        field(r, "tail_index_cell", "MP5 location of the final index", "0x7af4");
        const Word copy = bitsOf(binary32(0x4e39e83au) * binary32(0x3d4ccccdu));
        binaryField(r, "coefficient_copy_1", "First image-seeded coefficient copy", copy);
        binaryField(r, "coefficient_copy_2", "Second image-seeded coefficient copy", copy);
        r.detail = "The reference unpacker writes 167 words and a final index. The separate coefficient calculation uses the BIOS image parameter.";
    } else {
        keys(input, {"firmware", "packet_mode", "presence_low16"});
        check(uint(input.at("presence_low16"), 65535) == 0,
              "Only the captured zero-presence alternate boot return is covered");
        r.detail = "Packet mode 1 and zero captured presence followed the alternate MP5 return.";
    }
    r.panel = "Granite MP5 cold calibration";
    field(r, "packet_mode", "Startup packet mode byte at +0x65", std::to_string(mode));
    field(r, "cold_unpacker_entered", "Normal cold unpacker entered", mode == 0 ? "true" : "false");
    field(r, "source_word_count", "Source words consumed by the unpacker", mode == 0 ? "127" : "0");
    field(r, "record_word_count", "Record words emitted by the unpacker", mode == 0 ? "167" : "0");
    field(r, "image_parameter_bits", "BIOS image parameter at MP5 offset 0x7cac", "0x4e39e83a");
    field(r, "unpacker_wrote_parameter", "Unpacker wrote the calibration parameter", "false");
    field(r, "runtime_calibration_source", "Physical calibration source", "unresolved");
}
}

void decodeR7X870eA(const capture_json::Json &input, BoardPanelResult &r,
                    const std::map<std::string, std::string> *overrides) {
    check(!overrides, "X870E firmware observation fields are read-only");
    check(capture_json::equals(input.at("firmware"), Json::String, firmware), "Unsupported X870E firmware reference");
    if (r.action == "smu-pm-reply") decodeReply(input, r);
    else if (r.action == "mp5-cold-calibration") decodeCold(input, r);
    else check(false, "Unsupported X870E firmware observation");
    field(r, "firmware", "BIOS and firmware reference", firmware);
    field(r, "same_boot_verified", "Same-boot identity verified", "false");
    field(r, "mp5_commit_verified", "Physical MP5 commit verified", "false");
}
} }
