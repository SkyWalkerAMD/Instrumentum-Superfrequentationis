// SPDX-License-Identifier: GPL-2.0-only
#include "r5_trx50_a.h"
#include "board_clock_generator.h"
#include "board_panel.h"
#include "board_qt_number.h"
#include "board_tr5.h"
#include "bounded_json.h"
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <set>
#include <sstream>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;

std::int32_t truncateInt32(double value) {
    const double integer = std::trunc(value);
    if (!(integer >= -2147483648.0 && integer < 2147483648.0))
        return std::numeric_limits<std::int32_t>::min(); // CVTTSD2SI indefinite result.
    return static_cast<std::int32_t>(integer);
}

std::string hexWord(std::uint32_t value, unsigned width = 8) {
    std::ostringstream stream;
    stream.imbue(std::locale::classic());
    stream << "0x" << std::hex << std::setfill('0') << std::setw(static_cast<int>(width)) << value;
    return stream.str();
}

unsigned rawWord(const Json &v) {
    return v.kind == Json::String ? capture_json::word(v) :
           capture_json::uint(v, std::numeric_limits<std::uint32_t>::max());
}

bool flag(const Json &v) {
    check(v.kind == Json::Boolean, "Expected a boolean TR5 capture option");
    return v.text == "true";
}

std::string text(const Json &v) {
    check(v.kind == Json::String, "Expected a TR5 capture string");
    return v.text;
}

bool hasLinuxBdf(const Json &v) {
    if (v.kind == Json::Number && !v.text.empty() && v.text.front() == '-') {
        Json magnitude = v;
        magnitude.text.erase(0, 1);
        return capture_json::uint(magnitude, 0x80000000u) != 1u;
    }
    return rawWord(v) != 0xffffffffu;
}

}

void checkTr5FallbackRoute(const Json &inputs, const BoardPanelResult &result, bool windows) {
    check(result.board == "tr5" && (result.pciVendor == 0x1022 || result.pciVendor == 0x1002) &&
          matchTr5Board(result.pciVendor, result.dmiProduct) == Tr5Board::Unsupported,
          "The original vendor and case-sensitive DMI route did not select the fallback TR5 window");
    if (windows) {
        if (result.pciVendor == 0x1022 && capture_json::uint(inputs.at("root_device_id"), 0xffff) == 0x14a4)
            return;
        const auto &gate = inputs.at("tr5_menu_flag");
        check(gate.kind == Json::Boolean ? flag(gate) : rawWord(gate) != 0,
              "Windows tr5_mb requires the root 1022:14a4 device or its nonzero menu DWORD");
    } else {
        check(hasLinuxBdf(inputs.at("tr5_bdf")) || flag(inputs.at("shimada")),
              "Linux tr5_mb requires a TR5 BDF or the Shimada flag");
    }
}

namespace {
struct ClockPage {
    std::uint8_t fd1, fd0;
    std::uint32_t fraction;
    std::uint32_t fd1Fraction;
    bool fd1FractionKnown;
};

// Each selected page is a separate simulated register bank. A rejected FD=1
// selection leaves the previous bank available to the next transfer.
class Generator {
    BoardPanelResult &result;
    unsigned page;
    std::map<unsigned, ClockPage> pages;
    std::set<std::string> refusals;
    std::string wait;
    bool windows;
    bool pending = false;

    bool reached(const std::string &event) {
        if (wait != event) return true;
        pending = true;
        result.fields.emplace_back("clock_wait", "Pending EC transfer", event, "Waiting");
        return false;
    }

    bool select(const std::string &phase) {
        const auto event = phase + "/select";
        if (!reached(event)) return false;
        const bool accepted = !refusals.count(event);
        result.fields.emplace_back(phase + "-select", "D2 page select", std::to_string(page),
                                   accepted ? "Accepted" : "Rejected");
        if (accepted) page = 1;
        return true;
    }

    ClockPage &registers() {
        const auto it = pages.find(page);
        check(it != pages.end(), "No simulated clock-generator registers for the selected page");
        return it->second;
    }

public:
    Generator(const Json &inputs, BoardPanelResult &out, bool fromWindows)
        : result(out), page(inputs.has("initial_page") ? capture_json::uint(inputs.at("initial_page"), 255) : 0),
          windows(fromWindows) {
        if (inputs.has("pages")) {
            const auto &arr = inputs.at("pages");
            check(arr.kind == Json::Array && arr.items.size() <= 256, "Expected an array of clock-generator pages");
            for (const auto &item : arr.items) {
                const auto number = capture_json::uint(item.at("page"), 255);
                ClockPage state{static_cast<std::uint8_t>(capture_json::uint(item.at("fd1"), 255)),
                                static_cast<std::uint8_t>(capture_json::uint(item.at("fd0"), 255)),
                                rawWord(item.at("fraction")),
                                item.has("fd1_fraction") ? rawWord(item.at("fd1_fraction")) : 0u,
                                item.has("fd1_fraction")};
                check(pages.emplace(number, state).second, "Duplicate clock-generator page");
            }
        }
        if (inputs.has("wait")) wait = text(inputs.at("wait"));
        if (inputs.has("refused")) {
            const auto &arr = inputs.at("refused");
            check(arr.kind == Json::Array, "Expected an array of simulated clock-generator refusals");
            const std::set<std::string> allowed{
                "pre-fd1/select", "write-fd1/select", "write-fd1/block", "write-fd0/select",
                "write-fd0/block", "refresh-fd1/select", "refresh-fd0/select"};
            for (const auto &item : arr.items) {
                const auto name = text(item);
                check(allowed.count(name) && refusals.insert(name).second, "Invalid or repeated clock-generator refusal");
            }
        }
    }

    bool read(const std::string &phase, bool first, bool visible, bool publish) {
        if (!select(phase)) return false;
        const std::array<unsigned, 5> regs{{0xe7, 0xe6, 0xe5, 0xe4, first ? 0xf0u : 0xe0u}};
        std::vector<std::uint8_t> bytes;
        for (const auto reg : regs) {
            if (!reached(phase + "/" + hexWord(reg, 2).substr(2))) return false;
            const auto &state = registers();
            // legacy_quirk tr5_manual_fd1_read_uses_fd0_fraction: both readers take
            // E7..E4. Writing F7..F4 cannot change those bytes on a linear device.
            const auto byte = reg >= 0xe4 && reg <= 0xe7
                ? static_cast<std::uint8_t>((state.fraction >> (8 * (reg - 0xe4))) & 0xffu)
                : (first ? state.fd1 : state.fd0);
            bytes.push_back(byte);
        }
        if (publish) {
            ClockGeneratorFixture fixture;
            (first ? fixture.fd1 : fixture.fd0) = bytes;
            appendBoardClockChannel(fixture, first, visible, -1, result);
        }
        return true;
    }

    bool write(bool first, double clock) {
        const std::string phase = first ? "write-fd1" : "write-fd0";
        if (!select(phase) || !reached(phase + "/block")) return false;
        const auto packet = tr5ManualClockPacket(clock, windows);
        std::string encoded;
        for (auto byte : packet) encoded += hexWord(byte, 2).substr(2);
        const bool accepted = !refusals.count(phase + "/block");
        result.fields.emplace_back(phase, first ? "D2 block F0" : "D2 block E0", encoded,
                                   accepted ? "Accepted" : "Rejected");
        if (accepted) {
            auto &state = registers();
            const auto fraction = std::uint32_t(packet[4]) | (std::uint32_t(packet[5]) << 8) |
                                  (std::uint32_t(packet[6]) << 16) | (std::uint32_t(packet[7]) << 24);
            if (first) {
                state.fd1 = packet[0];
                state.fd1Fraction = fraction;
                state.fd1FractionKnown = true;
            }
            else {
                state.fd0 = packet[0];
                state.fraction = fraction;
            }
        }
        return true; // The slot ignores the device's acceptance result.
    }

    void finish() {
        check(wait.empty() || pending, "The specified clock wait is outside the observed operation");
        result.fields.emplace_back("selected_page", "Final D2 page", "0xfd", std::to_string(page));
        for (const auto &bank : pages) {
            if (!bank.second.fd1FractionKnown) continue;
            result.fields.emplace_back("fd1_fraction_page_" + std::to_string(bank.first), "Stored FD1 fraction",
                                       "F7..F4", hexWord(bank.second.fd1Fraction));
        }
    }
};

}

std::uint32_t tr5ProgramInternalClock(double clock, const Json &inputs, BoardPanelResult &result) {
    const auto &initial = inputs.at("fch");
    std::map<unsigned, std::uint32_t> regs{{8, rawWord(initial.at("08"))}, {16, rawWord(initial.at("10"))},
                                           {64, rawWord(initial.at("40"))}};
    std::set<unsigned> refused;
    if (inputs.has("refused_mmio_writes")) {
        const auto &values = inputs.at("refused_mmio_writes");
        check(values.kind == Json::Array, "Expected FCH write-refusal indices");
        for (const auto &v : values.items)
            check(refused.insert(capture_json::uint(v, 7)).second, "Duplicate FCH write-refusal index");
    }
    unsigned sequence = 0;
    const auto write = [&](unsigned reg, unsigned bit, unsigned mask, unsigned field) {
        const auto before = regs.at(reg);
        const auto next = (before & ~(mask << bit)) | ((field & mask) << bit);
        const bool accepted = !refused.count(sequence);
        result.fields.emplace_back("fch_write_" + std::to_string(sequence++), "FCH " + hexWord(reg, 2),
                                   hexWord(next), accepted ? "Accepted" : "Rejected");
        if (accepted) regs[reg] = next;
    };
    const auto field = [&](unsigned offset, unsigned bit, unsigned mask, unsigned value) {
        result.fields.emplace_back("fch_field_" + std::to_string(sequence / 2), "FCH field request",
                                   hexWord(offset, 2) + " >> " + std::to_string(bit), hexWord(value));
        write(offset, bit, mask, value);
        // Each field RMW is followed by a separate read/modify/write for bit 30,
        // even when the simulated device rejected the preceding field.
        write(0x40, 30, 1, 1);
    };
    const auto whole = truncateInt32(clock);
    const auto index = (std::min(151, std::max(96, static_cast<int>(whole))) - 96) ^ 4;
    const auto fraction = clock - whole;
    field(8, 0, 1, 0);
    field(0x40, 25, 1, 1);
    field(0x10, 4, 0x1ff, static_cast<unsigned>(index));
    field(0x10, 25, 15, fraction > 0 ? static_cast<unsigned>(truncateInt32(fraction * 16)) : 0u);
    for (const auto &r : regs)
        result.fields.emplace_back("fch_" + hexWord(r.first, 2).substr(2), "Final FCH register",
                                   hexWord(r.first, 2), hexWord(r.second));
    return regs.at(0x10);
}

namespace {
bool externalClock(const Json &inputs, const std::array<std::string, 2> &edits,
                   Generator &device, BoardPanelResult &result) {
    const double clk1 = boardQtToDouble(edits[0]);
    bool done = device.read("pre-fd1", true, true, false) && device.write(true, clk1);
    // The scratch and strap accesses are downstream of the FD1 transfer.
    // A terminated capture need not include observations the slot never reached.
    if (!done && !inputs.has("scratch")) return false;
    const auto &initial = inputs.at("scratch");
    check(initial.kind == Json::Array && initial.items.size() == 2, "Expected two captured scratch words");
    std::uint32_t s0 = rawWord(initial.items[0]), s1 = rawWord(initial.items[1]);
    const auto writeScratch = [&](bool first, double clock) {
        auto &word = first ? s0 : s1;
        word = tr5ManualScratchWord(first, clock);
        result.fields.emplace_back(first ? "scratch_write_0" : "scratch_write_1", "Scratch write",
                                   first ? "0x13b00068" : "0x13b0006c", hexWord(word));
    };
    if (done) {
        const unsigned strap = rawWord(inputs.at("strap"));
        // legacy_quirk tr5_manual_clock_scratch_ignores_fd_refusal.
        const bool scratch1 = tr5ManualScratch1FromClk1(s0, strap);
        if (tr5ManualScratch0Enabled(s0)) writeScratch(true, clk1);
        if (scratch1) writeScratch(false, clk1);
        if (!edits[1].empty()) {
            const double clk0 = boardQtToDouble(edits[1]);
            done = device.write(false, clk0);
            if (done && tr5ManualScratch1FromClk0(s1, strap)) writeScratch(false, clk0);
        }
    }
    result.fields.emplace_back("scratch0", "Final Scratch0", "0x13b00068", hexWord(s0));
    result.fields.emplace_back("scratch1", "Final Scratch1", "0x13b0006c", hexWord(s1));
    return done;
}
}

std::array<std::uint8_t, 8> tr5ManualClockPacket(double clock, bool windows) {
    const double q = clock == 0 ? std::numeric_limits<double>::infinity() : 10000.0 / clock;
    const auto whole = truncateInt32(q);
    const double scaled = std::ldexp(q - whole, 28);
    std::uint32_t fraction = 0;
    // legacy_quirk tr5_manual_out_of_range_divider_abi_rounding. ELF uses x87
    // for (q - INT_MIN) * 2^28 after an indefinite integer conversion. Preserve
    // its low bits without depending on the host compiler's long double width.
    if (!windows && whole == std::numeric_limits<std::int32_t>::min() &&
        q >= -std::ldexp(1.0, 35) - 2147483648.0 && q < std::ldexp(1.0, 36) - 2147483648.0) {
        const double low = std::ldexp(std::fmod(q, 16.0), 28);
        fraction = static_cast<std::uint32_t>(static_cast<std::int64_t>(low));
    } else if (scaled >= -std::ldexp(1.0, 63) && scaled < std::ldexp(1.0, 64)) {
        const auto low = std::fmod(std::trunc(scaled), 4294967296.0);
        fraction = static_cast<std::uint32_t>(static_cast<std::int64_t>(low));
    }
    return {{static_cast<std::uint8_t>(static_cast<std::uint32_t>(whole) & 255u), 0, 0, 0,
             static_cast<std::uint8_t>(fraction & 255u), static_cast<std::uint8_t>((fraction >> 8) & 255u),
             static_cast<std::uint8_t>((fraction >> 16) & 255u), static_cast<std::uint8_t>(fraction >> 24)}};
}

bool tr5ManualScratch0Enabled(std::uint32_t scratch0) { return (scratch0 >> 16) == 0x4d43; }
bool tr5ManualScratch1FromClk1(std::uint32_t scratch0, unsigned strap) {
    return tr5ManualScratch0Enabled(scratch0) && strap != 1;
}
bool tr5ManualScratch1FromClk0(std::uint32_t scratch1, unsigned strap) {
    return (scratch1 >> 16) == 0x4243 && strap == 1;
}
std::uint32_t tr5ManualScratchWord(bool scratch0, double clock) {
    const double scaled = std::trunc(clock * 100);
    // In both binaries CVTTSD2SI r64 returns 0x8000000000000000 on overflow.
    const auto low = scaled >= -std::ldexp(1.0, 63) && scaled < std::ldexp(1.0, 63)
        ? static_cast<std::uint32_t>(static_cast<std::int64_t>(scaled)) : 0u;
    // legacy_quirk tr5_manual_scratch_value_overwrites_tag: OR the original
    // 32-bit value without masking it to the 16-bit payload field.
    return (scratch0 ? 0x4d430000u : 0x42430000u) | low;
}

void decodeTr5ManualClock(const Json &inputs, BoardPanelResult &result,
                          const std::map<std::string, std::string> *overrides) {
    const bool apply = result.action == "manual-bclk-apply";
    check(apply || result.action == "manual-bclk-refresh", "Unknown fallback TR5 clock action");
    const auto source = text(inputs.at("source"));
    check(source == "linux" || source == "windows", "Expected the Linux or Windows fallback TR5 slot");
    checkTr5FallbackRoute(inputs, result, source == "windows");
    const bool external = (capture_json::uint(inputs.at("d2_status"), 255) & 0x1fu) == 0;
    const auto &initial = inputs.at("edits");
    std::array<std::string, 2> edits{{text(initial.at("d1_5")), text(initial.at("d1_6"))}};
    if (overrides) {
        for (const auto &e : *overrides) {
            check(apply && (e.first == "d1_5" || (external && e.first == "d1_6")),
                  "The fallback clock control is hidden or not editable in this capture");
            edits[e.first == "d1_5" ? 0 : 1] = e.second;
        }
    }
    if (apply) {
        result.panelTextEdits.push_back({"d1_5", "CLK1", edits[0]});
        if (external) result.panelTextEdits.push_back({"d1_6", "CLK0", edits[1]});
    }
    const bool later = inputs.has("refresh_after_apply") && flag(inputs.at("refresh_after_apply"));
    check(apply || !later, "A standalone refresh cannot request another post-Apply refresh");
    result.panel = "tr5_mb";
    result.fields.emplace_back("clock_mode", "Constructor D2 probe", hexWord(capture_json::uint(inputs.at("d2_status"),255),2),
                               external ? "External" : "Internal");
    Generator device(inputs, result, source == "windows");
    bool returned = true;
    if (apply) {
        if (external) returned = externalClock(inputs, edits, device, result);
        else tr5ProgramInternalClock(boardQtToDouble(edits[0]), inputs, result);
        result.fields.emplace_back("pushButton_7", "Apply BCLK", source == "windows" ? "0xce09a0" : "0x9c6140",
                                   returned ? "Returned" : "Waiting");
    }
    // legacy_quirk tr5_manual_internal_refresh_reads_external. Refresh is its own
    // Qt slot. Only that slot publishes clock text, even for the hidden CLK0.
    const bool read1 = returned && (!apply || later) && device.read("refresh-fd1", true, true, true);
    const bool read0 = read1 && device.read("refresh-fd0", false, external, true);
    if (!read1) result.fields.emplace_back("d1_5", "CLK1", "Retained edit", edits[0]);
    if (!read0) result.fields.emplace_back("d1_6", "CLK0", "Retained edit", edits[1], external);
    device.finish();
    result.detail = "Simulated tr5_mb manual-clock slot and captured generator state";
}
} }
