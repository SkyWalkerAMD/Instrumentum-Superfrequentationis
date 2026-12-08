// SPDX-License-Identifier: GPL-2.0-only
#include "r5_w790_b.h"
#include "bounded_json.h"
#include "r5_w790_a.h"
#include "w790_vrm1528.h"
#include "w790_vrm152c.h"

#include <array>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using Edits = std::map<std::string, std::string>;

struct Channel { const char *edit, *label, *name; };
struct Controller {
    unsigned address;
    const char *name;
    std::array<Channel, 4> channels;
    std::array<unsigned, 10> selectPages;
    std::array<unsigned, 4> writeSlots;
    unsigned writeCount;
};
const Controller vrm1528{0xbc, "0xbc", {{
    {"lineEdit_20", "label_44", "FAON LL"}, {"lineEdit_21", "label_45", "EHV LL"},
    {"lineEdit_22", "label_46", "FAON OCP"}, {"lineEdit_23", "label_47", "EHV OCP"}
}}, {{0,0,1,0,0,1,0,1,0,1}}, {{1,2,3,4}}, 5};
const Controller vrm152c{0xbe, "0xbe", {{
    {"lineEdit_12", "label_24", "VCore LL"}, {"lineEdit_13", "label_25", "FIVRA LL"},
    {"lineEdit_14", "label_26", "VCore OCP"}, {"lineEdit_15", "label_27", "FIVRA OCP"}
}}, {{0,0,1,0,0,1,0,0,0,1}}, {{1,3,4,5}}, 6};

void readTexts(const Json &values, const Controller &device, bool labels, Edits &texts) {
    for (const auto &channel : device.channels) {
        const char *key = labels ? channel.label : channel.edit;
        const auto &value = values.at(key);
        check(value.kind == Json::String, "Expected W790 control text");
        texts.emplace(key, value.text);
    }
}

Edits controlTexts(const Json &values, bool labels, bool both) {
    check(values.kind == Json::Object && values.members.size() == (both ? 8u : 4u),
          "Expected all W790 control texts for the selected action");
    Edits texts;
    if (both) readTexts(values, vrm152c, labels, texts);
    readTexts(values, vrm1528, labels, texts);
    return texts;
}

std::array<unsigned, 2> pageWords(const Json &values) {
    check(values.kind == Json::Array && values.items.size() == 2, "Expected words for W790 pages 0 and 1");
    return {{capture_json::uint(values.items[0], 65535), capture_json::uint(values.items[1], 65535)}};
}

std::vector<bool> outcomes(const Json &device, const char *key, std::size_t slots) {
    std::vector<bool> result(slots, true);
    if (device.has(key)) {
        const auto &values = device.at(key);
        check(values.kind == Json::Array && values.items.size() == slots, "Unexpected W790 outcome count");
        for (std::size_t i = 0; i < slots; ++i) {
            check(values.items[i].kind == Json::Boolean, "Expected a Boolean W790 bus outcome");
            result[i] = values.items[i].text == "true";
        }
    }
    return result;
}

const char digits[] = "0123456789abcdef";

std::string hexWord(unsigned value) {
    std::string raw = "0x0000";
    for (unsigned i = 0; i < 4; ++i) {
        raw[5 - i] = digits[value & 15];
        value >>= 4;
    }
    return raw;
}

std::string hexBlock(const std::vector<unsigned> &bytes) {
    std::string text;
    text.reserve(bytes.size() * 2);
    for (unsigned byte : bytes) {
        text += digits[byte >> 4];
        text += digits[byte & 15];
    }
    return text;
}

const char *writeResult(bool accepted) {
    return accepted ? "Accepted by simulation" : "Rejected by simulation";
}

struct Readback {
    const Channel *channel = nullptr;
    std::string source;
    unsigned value = 0;
};

class CombinedDevice {
    const Controller &profile;
    std::array<unsigned, 2> loadline, ocp;
    std::array<std::vector<unsigned>, 2> blocks;
    std::array<bool, 2> blockKnown{{false, false}};
    // Slots are fixed call sites, even when a blank edit bypasses its helper.
    const std::vector<bool> selectAccepts, writeAccepts;
    const Json *readPorts;
    unsigned active;

    std::string select(unsigned slot) {
        const unsigned requested = profile.selectPages[slot];
        if (selectAccepts[slot]) active = requested;
        return "select[" + std::to_string(requested) + (selectAccepts[slot] ? "] " : " rejected] ");
    }

    std::string location() const {
        check(active < 2, "A transfer after a discarded selector requires a known W790 active page");
        return std::string(profile.name) + "/page" + std::to_string(active);
    }

    bool patchBlock(unsigned i, const std::string &firstSelect, BoardPanelResult &result) {
        const auto &channel = profile.channels[i];
        const auto source = firstSelect + location() + "[0xf2]";
        check(blockKnown[active], "Load-line write needs the F2 response of its actual selected page");
        const auto &reply = blocks[active];
        const auto count = " count=20 bytes=" + std::to_string(reply.size());
        result.fields.emplace_back(channel.edit, std::string(channel.name) + " F2 read", source + count + " data=" + hexBlock(reply),
                                   "Read in simulation");
        if (reply.size() < 14) {
            const auto index = std::max<std::size_t>(10, reply.size());
            result.fields.emplace_back("f2_range_error", std::string(channel.name) + " F2 range error", source + count,
                                       "Index " + std::to_string(index));
            result.detail = std::string(channel.name) + " F2 range check stopped the slot before the block transfer. "
                            "The last EC bank 4 register 0 write was 0. The prior panel labels remain.";
            return false;
        }
        auto patched = reply;
        if (profile.address == 0xbe) w790PatchVcoreFivraF2(i, patched);
        else w790PatchFaonF2(patched);
        // set_ll passes count 20 alongside the complete patched vector. The two lengths can differ.
        const bool accepted = writeAccepts[profile.writeSlots[i] - 1];
        result.fields.emplace_back(channel.edit, std::string(channel.name) + " F2 write", source + count + " data=" + hexBlock(patched),
                                   writeResult(accepted));
        if (accepted) blocks[active] = std::move(patched);
        return true;
    }

public:
    CombinedDevice(const Controller &controller, const Json &device)
        : profile(controller), loadline(pageWords(device.at("loadline_words"))), ocp(pageWords(device.at("ocp_words"))),
          selectAccepts(outcomes(device, "select_accepts", controller.selectPages.size())),
          writeAccepts(outcomes(device, "write_accepts", controller.writeCount)),
          readPorts(device.has("read_ports") ? &device.at("read_ports") : nullptr),
          active(device.has("initial_page") ? capture_json::uint(device.at("initial_page"), 1) : 2) {
        check(capture_json::uint(device.at("address"), 255) == profile.address, "Unexpected W790 controller address");
        const std::size_t expected = 3u + device.has("initial_page") + device.has("f2_by_page") +
                                     device.has("select_accepts") + device.has("write_accepts") + (readPorts != nullptr);
        check(device.members.size() == expected, "Unknown W790 combined Apply device member");
        check(!readPorts || (profile.address == 0xbe && readPorts->kind == Json::Array && readPorts->items.size() == 2),
              "Expected read_ports for the two 0xbe OCP word observations");
        if (!device.has("f2_by_page")) return;
        const auto &pages = device.at("f2_by_page");
        check(pages.kind == Json::Array && pages.items.size() == 2, "Expected one F2 response slot for each page");
        for (std::size_t i = 0; i < pages.items.size(); ++i) {
            const auto &reply = pages.items[i];
            if (reply.kind == Json::Null) continue;
            check(reply.kind == Json::Array, "Expected an F2 byte array or null for an unrecorded page");
            blockKnown[i] = true;
            for (const auto &byte : reply.items) blocks[i].push_back(capture_json::uint(byte, 255));
        }
    }

    const std::array<Channel, 4> &channels() const { return profile.channels; }

    bool write(unsigned i, const std::string &text, BoardPanelResult &result) {
        if (text.empty()) return true;
        const bool isLoadline = i < 2;
        std::string selections;
        unsigned value;
        if (isLoadline) {
            selections = select(2 * i);
            if ((i == 0 || profile.address == 0xbe) && !patchBlock(i, selections, result)) return false;
            // legacy_quirk w790_faon_f2_and_word_can_land_on_different_pages:
            // a discarded first select can patch F2 on the old page before this independent word select.
            // legacy_quirk mixed_ehv_loadline_page: EHV requests page 1, then requests 0 here.
            // legacy_quirk w790_fivra_loadline_word_writes_page_zero: 0xbe FIVRA also patches
            // its page-1 block, then requests page 0 at ELF 0x3c4788 or PE RVA 0x447222.
            selections += select(2 * i + 1);
            value = profile.address == 0xbe ? w790VcoreFivraLoadlineWord(i, text) : w790FaonEhvLoadlineWord(text);
        } else {
            selections = select(i + 2);
            value = std::min(static_cast<unsigned>(boardQtEditNumber(text, false)), 3071u);
        }
        const auto source = location() + (isLoadline ? "[0x28]=" : "[0x46]=") + hexWord(value);
        const bool accepted = writeAccepts[profile.writeSlots[i]];
        result.fields.emplace_back(profile.channels[i].edit, std::string(profile.channels[i].name) + " write",
                                   selections + source, writeResult(accepted));
        if (accepted) (isLoadline ? loadline : ocp)[active] = value;
        return true;
    }

    bool read(unsigned i, bool supplied, bool windows, Readback &sample, BoardPanelResult &result) {
        const bool isLoadline = i < 2;
        const auto selection = select(6 + i);
        sample.channel = &profile.channels[i];
        sample.source = selection + location() + (isLoadline ? "[0x28]" : "[0x46]");
        if (!supplied) return false;
        unsigned word = (isLoadline ? loadline : ocp)[active];
        if (!isLoadline && readPorts && readPorts->items[i - 2].kind != Json::Null) {
            if (!readW790VcoreFivraOcp(&readPorts->items[i - 2], windows, i - 2, active, ocp[active], word,
                                      result, selectAccepts[6 + i])) return false;
        }
        sample.source += "=" + hexWord(word);
        if (isLoadline)
            sample.value = profile.address == 0xbe ? w790VcoreFivraLevel(i, word)
                                                  : w790LoadlineLevel(word, w790FaonEhvThresholds());
        else sample.value = word & 0xfffu;
        return true;
    }

    void describePages(bool both, BoardPanelResult &result) const {
        const std::string prefix = both ? "simulated_" + std::string(profile.name + 2) + "_page_" : "simulated_page_";
        for (unsigned i = 0; i < loadline.size(); ++i) {
            const auto block = blockKnown[i] ? hexBlock(blocks[i]) : "unrecorded";
            const auto raw = "0x28=" + hexWord(loadline[i]) + " 0x46=" + hexWord(ocp[i]) + " 0xf2=" + block;
            result.fields.emplace_back(prefix + std::to_string(i), std::string("Simulated ") + profile.name + " page " + std::to_string(i),
                                       raw, active == i ? "Selected" : "Stored");
        }
    }
};

void retainLabels(const std::vector<CombinedDevice *> &devices, const Edits &prior, BoardPanelResult &result) {
    if (prior.empty()) return;
    for (const auto *device : devices) for (const auto &c : device->channels())
        result.fields.emplace_back(c.label, c.name, "Prior display retained", prior.at(c.label));
}

void refresh(const std::vector<CombinedDevice *> &devices, unsigned returned, bool windows,
             const Edits &prior, BoardPanelResult &result) {
    std::vector<std::array<Readback, 4>> byDevice(devices.size());
    std::vector<const Readback *> completed;
    // 0xa2c47c..0xa2c4d7 reads LL for each controller, then OCP for each controller.
    // The later QLabel writes instead publish four controls on 0xbe, then four on 0xbc.
    for (unsigned pairStart : {0u, 2u}) {
        for (std::size_t device = 0; device < devices.size(); ++device) {
            for (unsigned i = pairStart; i < pairStart + 2; ++i) {
                auto &sample = byDevice[device][i];
                if (!devices[device]->read(i, completed.size() < returned, windows, sample, result)) {
                    for (const auto *done : completed)
                        result.fields.emplace_back("refresh_read", std::string(done->channel->name) + " read",
                                                   done->source, "Returned before capture ended");
                    result.fields.emplace_back("refresh_wait", std::string(sample.channel->name) + " read",
                                               sample.source, "Awaiting return word");
                    result.detail = devices.size() == 1
                        ? "The capture ends inside the refresh word read after Applied!. The four 0xbc labels retain their prior display."
                        : "The capture ends inside the refresh word read after Applied!. All eight VRM labels retain their prior display.";
                    retainLabels(devices, prior, result);
                    return;
                }
                completed.push_back(&sample);
            }
        }
    }
    for (const auto &samples : byDevice) for (const auto &sample : samples)
        result.fields.emplace_back(sample.channel->label, sample.channel->name, sample.source, std::to_string(sample.value));
}

Edits execute(const Json &inputs, const std::vector<CombinedDevice *> &devices, bool windows,
              BoardPanelResult &result, const Edits *overrides) {
    const bool both = devices.size() == 2;
    const auto count = both ? 8u : 4u;
    auto edits = controlTexts(inputs.at("edits"), false, both);
    if (overrides) {
        for (const auto &entry : *overrides) {
            check(edits.count(entry.first) != 0, "Unknown W790 combined Apply edit control");
            edits[entry.first] = entry.second;
        }
    }
    const auto prior = inputs.has("prior_labels") ? controlTexts(inputs.at("prior_labels"), true, both) : Edits{};
    const unsigned returned = inputs.has("refresh_words_returned") ? capture_json::uint(inputs.at("refresh_words_returned"), count) : count;
    result.panel = "w790_mb";
    if (both) {
        for (const auto *device : devices) for (const auto &c : device->channels())
            result.panelTextEdits.push_back({c.edit, c.name, edits.at(c.edit)});
    }
    for (auto *device : devices) {
        for (unsigned i = 0; i < device->channels().size(); ++i) {
            if (!device->write(i, edits.at(device->channels()[i].edit), result)) {
                retainLabels(devices, prior, result);
                for (const auto *state : devices) state->describePages(both, result);
                return edits;
            }
        }
    }
    // legacy_quirk applied_after_discard: the notice precedes refresh even when every transfer was refused.
    result.fields.emplace_back("pushButton_2", "Write", "", "Applied!");
    refresh(devices, returned, windows, prior, result);
    for (const auto *state : devices) state->describePages(both, result);
    return edits;
}
}

Edits decodeW790CombinedApply(const Json &inputs, BoardPanelResult &result, const Edits *overrides) {
    check(result.board == "w790" && result.action == "faon-ehv-combined-apply",
          "Expected the W790 combined FAON/EHV Apply capture");
    check(inputs.kind == Json::Object &&
          inputs.members.size() == 2u + inputs.has("prior_labels") + inputs.has("refresh_words_returned"),
          "Unexpected W790 combined Apply inputs");
    CombinedDevice bc(vrm1528, inputs.at("device"));
    return execute(inputs, {&bc}, false, result, overrides);
}

void decodeW790SecondApply(const Json &inputs, BoardPanelResult &result, const Edits *overrides) {
    check(result.board == "w790" && result.action == "vrm-second-apply", "Expected the W790 second Apply capture");
    check(inputs.kind == Json::Object &&
          inputs.members.size() == 4u + inputs.has("prior_labels") + inputs.has("refresh_words_returned"),
          "Unexpected W790 second Apply inputs");
    const auto &build = inputs.at("source_build");
    check(build.kind == Json::String && (build.text == "linux-1506" || build.text == "windows-1506"),
          "Expected the Linux or Windows 1.5.06 second Apply slot");
    CombinedDevice be(vrm152c, inputs.at("device_be"));
    CombinedDevice bc(vrm1528, inputs.at("device_bc"));
    execute(inputs, {&be, &bc}, build.text == "windows-1506", result, overrides);
}
} }
