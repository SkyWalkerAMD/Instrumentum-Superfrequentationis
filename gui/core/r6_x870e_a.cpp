// SPDX-License-Identifier: GPL-2.0-only
#include "r6_x870e_a.h"
#include "bounded_json.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <limits>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using Word = std::uint32_t;

void keys(const Json &object, std::initializer_list<const char *> allowed) {
    check(object.kind == Json::Object, "Expected a Granite firmware input object");
    for (const auto &item : object.members)
        check(std::find(allowed.begin(), allowed.end(), item.first) != allowed.end(),
              "Unknown Granite firmware input member");
}
const std::vector<Json> &array(const Json &value, std::size_t minimum, std::size_t maximum) {
    check(value.kind == Json::Array && value.items.size() >= minimum && value.items.size() <= maximum,
          "Invalid Granite firmware input array length");
    return value.items;
}
void append(std::string &items, const std::string &value) {
    if (items.size() > 1) items += ',';
    items += value;
}

// All object names have been checked against the capture schema. Numerical inputs
// are unsigned words, arrays, or null for an unavailable word. Preserve reimport.
std::string inputJson(const Json &value) {
    switch (value.kind) {
    case Json::Object: {
        std::string out = "{";
        for (const auto &item : value.members)
            append(out, '"' + item.first + "\":" + inputJson(item.second));
        return out + '}';
    }
    case Json::Array: {
        std::string out = "[";
        for (const auto &item : value.items) append(out, inputJson(item));
        return out + ']';
    }
    case Json::Null: return "null";
    default: return std::to_string(capture_json::uint(value, UINT32_MAX));
    }
}

struct Sample {
    bool known;
    Word word;
    Sample() : known(false), word(0) {}
    explicit Sample(Word raw) : known(true), word(raw) {}
    std::string json() const { return known ? std::to_string(word) : "null"; }
    std::string hex() const {
        if (!known) return "unknown";
        static const char digits[] = "0123456789abcdef";
        std::string out = "0x00000000";
        for (unsigned nibble = 0; nibble < 8; ++nibble)
            out[9-nibble] = digits[(word >> (nibble*4)) & 15u];
        return out;
    }
};
Sample sample(const Json &item) {
    return item.kind == Json::Null ? Sample() : Sample(capture_json::uint(item, UINT32_MAX));
}
struct Fp {
    bool known;
    float value;
    Fp() : known(false), value(0) {}
    explicit Fp(float f) : known(std::isfinite(f)), value(f) {}
    explicit Fp(Sample input) : known(input.known), value(0) {
        static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559, "binary32 required");
        std::memcpy(&value, &input.word, sizeof(value));
        known = known && std::isfinite(value);
    }
    Sample bits() const {
        if (!known) return Sample();
        Word word = 0;
        std::memcpy(&word, &value, sizeof(word));
        return Sample(word);
    }
};
Fp add(Fp a, Fp b) { return a.known && b.known ? Fp(a.value + b.value) : Fp(); }
Fp sub(Fp a, Fp b) { return a.known && b.known ? Fp(a.value - b.value) : Fp(); }
Fp mul(Fp a, Fp b) { return a.known && b.known ? Fp(a.value * b.value) : Fp(); }
Fp madd(Fp a, Fp b, Fp acc) {
    return a.known && b.known && acc.known ? Fp(std::fma(a.value, b.value, acc.value)) : Fp();
}
Fp reciprocal(Fp denominator, const Json *supplied) {
    const Fp capture = supplied ? Fp(sample(*supplied)) : Fp();
    int exponent = 0;
    if (denominator.known && std::frexp(std::fabs(denominator.value), &exponent) == 0.5f
        && exponent >= -125 && exponent <= 127) {
        const Fp exact(1.0f / denominator.value);
        check(!capture.known || capture.bits().word == exact.bits().word,
              "Captured MP5 reciprocal disagrees with the exact dyadic input");
        return exact;
    }
    // 0x327b0 is an external numerical boundary: other replies need a capture.
    return capture;
}
template <typename Values> std::string bitArray(const Values &values) {
    std::string out = "[";
    for (const auto &v : values) append(out, v.bits().json());
    return out + ']';
}

std::string context(const Json &input, std::string &summary) {
    keys(input, {"save_mask","restore_mask","before_save","previous_save","before_restore","zero_slots"});
    const unsigned save = capture_json::uint(input.at("save_mask"), 3);
    const unsigned restore = capture_json::uint(input.at("restore_mask"), 3);
    const auto &before = array(input.at("before_save"), 2, 2);
    const auto &previous = array(input.at("previous_save"), 2, 2);
    const auto &live = array(input.at("before_restore"), 2, 2);
    std::array<bool, 43> zero{};
    for (const auto &entry : array(input.at("zero_slots"), 0, 25)) {
        const auto slot = capture_json::uint(entry, 0x2a);
        check(slot >= 0x12, "Granite context directory slot precedes descriptor 0x12");
        zero[slot] = true;
    }
    std::array<Sample, 2> saved, after;
    for (unsigned t = 0; t < 2; ++t) {
        const auto current = sample(before[t]), earlier = sample(previous[t]);
        saved[t] = (save & (1u << t)) ? current : earlier;
        after[t] = sample(live[t]);
    }
    // Descriptor 7 spans 0x7820..0xc42f. Its 0x48c word goes to MP5
    // 0xf8207cac or 0xf8307cac. 0x6816 selects targets in numerical order.
    // legacy_quirk x870e_smu_restore_zero_offset_spins: 0x353c6 branches to
    // itself. Earlier copies remain visible, while the final 0x78 is unreached.
    unsigned stopped = zero[0x12] ? 0x12u : 0u;
    std::string targets = "[";
    for (unsigned t = 0; t < 2 && !stopped; ++t) {
        if (!(restore & (1u << t))) continue;
        for (unsigned i = 0; i < 12; ++i) {
            const auto slot = 0x13u + 12u*t + i;
            if (zero[slot]) { stopped = slot; break; }
            if (i == 7) {
                after[t] = saved[t];
                append(targets, std::to_string(t));
            }
        }
    }
    std::string words = "[", factors = "[";
    for (const auto &w : after) {
        append(words, w.json());
        // 0x2d8b1..0x2d8c1, with the ROM literal 0.05f. This describes a
        // separate initialization from the resulting word, including after a wait.
        append(factors, mul(Fp(w), Fp(0.05f)).bits().json());
    }
    summary = stopped ? "MP5 context waiting at directory slot " + std::to_string(stopped) + "."
                      : "MP5 context restore reached broadcast 0x78.";
    summary += " Target 0/1 words at 0x7cac are " + after[0].hex() + " / " + after[1].hex() + ".";
    return "{\"stopped_slot\":" + (stopped ? std::to_string(stopped) : "null") +
           ",\"restored_targets\":" + targets + "],\"target_words\":" + words +
           "],\"factor_words_if_reinitialized\":" + factors +
           "],\"broadcasts\":" + (stopped ? "[146]" : "[146,120]") +
           ",\"legacy_quirk\":" + (stopped ? "[\"x870e_smu_restore_zero_offset_spins\"]" : "[]") + "}";
}

struct Common {
    std::array<Fp, 3> temperatures;
    std::array<Fp, 2> invTemp, selected;
    bool selectsAdjacentReciprocal = false;
    Fp invSelected;
    std::array<Fp, 5> frequencies;
    std::array<Fp, 15> active, slopes;
};

int signedFuse(unsigned raw, unsigned width) {
    const unsigned boundary = 1u << (width - 1u);
    return static_cast<int>(raw) - (raw >= boundary ? static_cast<int>(2u * boundary) : 0);
}

Common commonModel(const Json &model) {
    Common out{};
    const auto &temperatures = array(model.at("temperature_codes"), 3, 3);
    const auto &selectors = array(model.at("temperature_selectors"), 2, 2);
    const auto &freq = array(model.at("frequency_codes"), 5, 5);
    const auto &fuses = array(model.at("margin_codes"), 15, 15);
    const auto &table = array(model.at("receiver_words"), 15, 15);
    const std::vector<Json> *recips = model.has("reciprocal_words")
        ? &array(model.at("reciprocal_words"), 7, 7) : nullptr;
    for (unsigned i = 0; i < 3; ++i)
        out.temperatures[i] = Fp(static_cast<float>(signedFuse(capture_json::uint(temperatures[i], 255), 8)));
    for (unsigned i = 0; i < 2; ++i) {
        out.invTemp[i] = reciprocal(sub(out.temperatures[i+1], out.temperatures[i]),
                                    recips ? &(*recips)[i] : nullptr);
    }
    for (unsigned i = 0; i < 2; ++i) {
        const unsigned ix = capture_json::uint(selectors[i], 3);
        // legacy_quirk x870e_mp5_temperature_selector_three_reads_reciprocal.
        // 0x29b74/0x29b77 use the unbounded two-bit fuse as a word index.
        // Index 3 lands on 0x19aec, the first temperature interval's reciprocal.
        if (ix == 3) out.selectsAdjacentReciprocal = true;
        out.selected[i] = ix == 3 ? out.invTemp[0] : out.temperatures[ix];
    }
    out.invSelected = reciprocal(sub(out.selected[1], out.selected[0]), recips ? &(*recips)[2] : nullptr);
    for (unsigned k = 0; k < 5; ++k)
        out.frequencies[k] = Fp(static_cast<float>(capture_json::uint(freq[k], 63)) * 0.1f);
    for (unsigned i = 0; i < 15; ++i) {
        const auto margin = signedFuse(capture_json::uint(fuses[i], 1023), 10);
        out.active[i] = add(Fp(static_cast<float>(margin)), Fp(sample(table[i])));
    }
    for (unsigned k = 0; k < 4; ++k) {
        const Fp inv = reciprocal(sub(out.frequencies[k+1], out.frequencies[k]), recips ? &(*recips)[3+k] : nullptr);
        for (unsigned row = 0; row < 3; ++row) {
            const unsigned i = row*5 + k;
            out.slopes[i] = mul(inv, sub(out.active[i+1], out.active[i]));
        }
    }
    for (unsigned row = 0; row < 3; ++row) out.slopes[row*5+4] = out.slopes[row*5+3];
    return out;
}

struct Slot {
    std::array<Fp, 36> input{};
    std::array<std::array<Sample, 17>, 5> columns{};
    Fp get(unsigned base, int index) const {
        // Offsets are signed here: for n<2 the original 0x297a0 reads n-2.
        const int offset = static_cast<int>(base) + 4 * index - 0x194;
        check(offset >= 0 && offset <= 0x8c && (offset % 4) == 0, "Outside captured MP5 slot word range");
        return input[static_cast<std::size_t>(offset/4)];
    }
};
Slot readSlot(const Json &obj) {
    keys(obj, {"record_words","prior_columns"});
    Slot slot;
    const auto &words = array(obj.at("record_words"), 0, slot.input.size());
    for (std::size_t i = 0; i < words.size(); ++i) slot.input[i] = Fp(sample(words[i]));
    if (obj.has("prior_columns")) {
        const auto &prior = array(obj.at("prior_columns"), 5, 5);
        for (unsigned col = 0; col < 5; ++col) {
            const auto &values = array(prior[col], 0, 17);
            for (std::size_t i = 0; i < values.size(); ++i) slot.columns[col][i] = sample(values[i]);
        }
    }
    return slot;
}

Fp perSlotBase(const Slot &slot, int n, unsigned row, Fp frequency) {
    constexpr unsigned axes[] = {0x19c,0x1b4}, anchors[] = {0x1cc,0x1e4}, slopes[] = {0x1fc,0x210};
    // legacy_quirk x870e_mp5_short_fuse_prefix_uses_preceding_anchor. n-2
    // reaches records immediately before each array for n=0 or n=1.
    int segment = n - 2;
    while (segment > 0) {
        const Fp knot = slot.get(axes[row], segment);
        if (!knot.known) return Fp();
        if (knot.value < frequency.value) break;
        --segment;
    }
    return madd(slot.get(slopes[row], segment), sub(frequency, slot.get(axes[row], segment)),
                slot.get(anchors[row], segment));
}

Fp sharedAt(const Common &m, unsigned row, Fp frequency) {
    // The firmware scans all five knots backwards, including the fifth (whose
    // slope is the last segment's). Equality selects the previous segment.
    for (int k = 4; k >= 0; --k) {
        const auto col = static_cast<unsigned>(k);
        if (m.frequencies[col].value < frequency.value) {
            const auto pos = row * 5 + col;
            return madd(m.slopes[pos], sub(frequency, m.frequencies[col]), m.active[pos]);
        }
    }
    return m.active[row*5];
}
Fp evaluate(const Common &m, Fp temp, const std::array<Fp,3> &shared,
            Fp baseLow, Fp baseHigh) {
    const unsigned row = temp.value < m.temperatures[1].value ? 0u : 1u;
    const Fp sharedValue = madd(m.invTemp[row],
        mul(sub(temp, m.temperatures[row]), sub(shared[row+1], shared[row])), shared[row]);
    const Fp base = madd(sub(temp, m.selected[0]), mul(m.invSelected, sub(baseHigh, baseLow)), baseLow);
    return add(sharedValue, base);
}

std::string slotColumns(Slot &slot, int n, const Common &m) {
    std::vector<Fp> coords;
    for (const unsigned axis : {0x19cu,0x1b4u})
        for (int k = 0; k < n; ++k) coords.push_back(slot.get(axis, k));
    coords.insert(coords.end(), m.frequencies.begin(), m.frequencies.end());
    const bool sorted = std::all_of(coords.begin(), coords.end(), [](Fp x) {return x.known;});
    if (sorted) {
        std::stable_sort(coords.begin(), coords.end(), [](Fp lhs, Fp rhs){return lhs.value < rhs.value;});
        for (std::size_t k = 0; k < coords.size(); ++k) {
            const auto x = coords[k];
            const std::array<Fp,3> shared = {{sharedAt(m,0,x),sharedAt(m,1,x),sharedAt(m,2,x)}};
            const auto low = perSlotBase(slot,n,0,x), high = perSlotBase(slot,n,1,x);
            const Fp t0 = evaluate(m,m.temperatures[0],shared,low,high);
            const Fp t1 = evaluate(m,m.temperatures[1],shared,low,high);
            const Fp t2 = evaluate(m,m.temperatures[2],shared,low,high);
            slot.columns[0][k] = x.bits(); slot.columns[1][k] = t0.bits(); slot.columns[2][k] = t1.bits();
            slot.columns[3][k] = sub(t1,t0).bits(); slot.columns[4][k] = sub(t2,t1).bits();
        }
    } else {
        for (auto &col : slot.columns) std::fill_n(col.begin(), coords.size(), Sample());
    }
    std::string output = "[";
    for (const auto &column : slot.columns) {
        std::string values = "[";
        for (const auto &v : column) append(values, v.json());
        append(output, values + ']');
    }
    return output + ']';
}

std::string rebuild(const Json &input, std::string &summary) {
    keys(input, {"fuse_pairs","temperature_codes","temperature_selectors","frequency_codes","margin_codes",
                 "receiver_words","reciprocal_words","slots"});
    const auto &pairs = array(input.at("fuse_pairs"), 0, 6);
    int n = 0;
    bool ended = false;
    for (const auto &pair : pairs) {
        const auto &p = array(pair, 2, 2);
        const auto a = capture_json::uint(p[0], 8191), b = capture_json::uint(p[1], 8191);
        if (!ended) { ended = !a || !b; if (!ended) ++n; }
    }
    const auto &slots = array(input.at("slots"), 8, 8);
    const auto m = commonModel(input);
    const bool known = ended || n == 6;
    std::string values = "[";
    for (const auto &in : slots) {
        auto slot = readSlot(in);
        if (known) append(values, slotColumns(slot,n,m));
    }
    const unsigned points = static_cast<unsigned>(2*n+5);
    if (!summary.empty()) summary += ' ';
    summary += known ? ("MP5 Curve Shaper rebuilt " + std::to_string(points) + " requested points in each of 8 slots.")
                     : "MP5 Curve Shaper fuse prefix is incomplete.";
    summary += " The first active word from 0x29b14 is " + m.active[0].bits().hex() + ".";
    std::string quirks = "[";
    if (known && n < 2) append(quirks, "\"x870e_mp5_short_fuse_prefix_uses_preceding_anchor\"");
    if (m.selectsAdjacentReciprocal)
        append(quirks, "\"x870e_mp5_temperature_selector_three_reads_reciprocal\"");
    return "{\"common_words\":" + bitArray(m.active) + ",\"slope_words\":" + bitArray(m.slopes) +
        ",\"temperature_words\":" + bitArray(m.temperatures) + ",\"frequency_words\":" + bitArray(m.frequencies) +
        ",\"selected_temperature_words\":" + bitArray(m.selected) +
        ",\"point_count\":" + (known ? std::to_string(points) : "null") +
        ",\"last_base_index\":" + (known ? std::to_string(n-2) : "null") +
        ",\"tail_words_per_column\":" + (known ? std::to_string(17u-points) : "null") +
        ",\"slot_columns\":" + (known ? values + ']' : "null") +
        ",\"legacy_quirk\":" + quirks + "]}";
}
} // namespace

GranitePmProducerComparison compareGraniteContextModel(const Json &input) {
    keys(input, {"context","model"});
    check(input.has("context") || input.has("model"), "Missing MP5 firmware observations");
    GranitePmProducerComparison out;
    std::string result = "{\"same_boot_verified\":false,\"mp5_commit_verified\":false";
    if (input.has("context")) result += ",\"context\":" + context(input.at("context"),out.summary);
    if (input.has("model")) result += ",\"model\":" + rebuild(input.at("model"),out.summary);
    out.resultJson = result + '}';
    out.inputJson = inputJson(input);
    return out;
}
} } // namespace octool::core
