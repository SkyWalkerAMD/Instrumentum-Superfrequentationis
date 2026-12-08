// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include "r7_w790_c.h"

#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

using namespace octool::core;
namespace {
using capture_json::Json;
using Edits = std::map<std::string, std::string>;
const char *const action = "vrm-voltage-startup";
const char *const editions[] = {"linux-1506", "windows-1506"};
const char *const chips[] = {"vrm152c", "vrm1528"};
const char *const rails[] = {"vcore", "fivra", "faon", "ehv"};
const char *const limits[] = {"vmin", "vmax"};
unsigned checks = 0, decodes = 0, rejects = 0;

void require(bool ok, const std::string &why) {
    ++checks;
    if (!ok) throw std::runtime_error(why);
}

std::string contents(const char *path) {
    std::ifstream file(path, std::ios::binary);
    require(file.good(), std::string("Cannot open ") + path);
    return std::string(std::istreambuf_iterator<char>(file), {});
}

Json parse(const std::string &s) { return capture_json::Parser(s).parse(); }

Json sample() {
    return parse(R"({
      "source_build":"linux-1506",
      "devices":{
        "vrm152c":{"initial_page":1,"select_zero_accepted":true,"busy_before_ready":0,"vout_mode_by_page":[24,22]},
        "vrm1528":{"initial_page":1,"select_zero_accepted":true,"busy_before_ready":0,"vout_mode_by_page":[23,25]}
      },
      "first_refresh_words":{
        "vcore":{"vmin":256,"vmax":384},"fivra":{"vmin":273,"vmax":461},
        "faon":{"vmin":500,"vmax":777},"ehv":{"vmin":701,"vmax":812}
      }})");
}

BoardPanelResult decode(const Json &in) {
    BoardPanelResult out;
    out.board = "w790";
    out.action = action;
    decodeR7W790C(in, out);
    require(!out.error && out.panel == "w790_vrm_module" && out.panelTextEdits.empty(), "Wrong read-only VRM panel");
    ++decodes;
    return out;
}

const BoardPanelField &field(const BoardPanelResult &out, std::size_t i, const std::string &id) {
    require(i < out.fields.size() && out.fields[i].control == id && out.fields[i].visible, "Expected ordered field " + id);
    return out.fields.at(i);
}

void value(const BoardPanelResult &out, std::size_t i, const std::string &id, const std::string &raw,
           const std::string &shown) {
    const auto &f = field(out, i, id);
    require(f.raw == raw && f.display == shown, id + " raw/display was " + f.raw + "/" + f.display);
}

void returned(const BoardPanelResult &out, bool retained) {
    require(out.fields.size() == 26, "Expected both calibrations, eight returns and eight widgets");
    value(out, 2, "vrm152c_mode_format", "24", "0");
    value(out, 3, "vrm152c_mode_exponent", "24", "-8");
    value(out, 4, "vrm1528_mode_page", retained ? "refused" : "accepted", retained ? "1" : "0");
    value(out, 7, "vrm1528_mode_exponent", retained ? "25" : "23", retained ? "-7" : "-9");
    value(out, 11, "fivra_vmin_readback", "273", "1066.40625");
    value(out, 17, "faon_vmin_readback", "500", retained ? "3906.25" : "976.5625");
    value(out, 19, "ehv_vmin_readback", "701", retained ? "5476.5625" : "1369.140625");
    value(out, 21, "lineEdit_10", "256", "1000");
    value(out, 22, "lineEdit_11", "384", "1500");
    value(out, 23, "lineEdit_7", "273", "1066");
    value(out, 24, "lineEdit_8", "461", "1800");
    require(out.fields[17].label.find("vrm1528 page 0") != std::string::npos &&
            out.fields[19].label.find("vrm1528 page 1") != std::string::npos &&
            out.fields[21].label.find("original display from VCore_1.8V_In") != std::string::npos &&
            out.fields[24].label.find("original display from FIVRA_1.8V_In") != std::string::npos,
            "Unlabeled independent readback or original display alias");
    value(out, 25, "capture_state", "w790_vrm_module::refresh", "returned");
}

void pending(const BoardPanelResult &out) {
    require(out.fields.size() == 7, "Pending second constructor reached the first refresh");
    value(out, 3, "vrm152c_mode_exponent", "24", "-8");
    value(out, 4, "vrm1528_mode_page", "refused", "1");
    value(out, 6, "capture_state", "vrm1528/page1", "waiting-mode");
}

void modeCases() {
    for (const char *edition : editions) {
        auto in = sample();
        in.members.at("source_build").text = edition;
        auto &first = in.members.at("devices").members.at(chips[0]);
        auto &second = in.members.at("devices").members.at(chips[1]);
        returned(decode(in), false);
        second.members.at("select_zero_accepted") = parse("false");
        returned(decode(in), true);
        second.members.at("vout_mode_by_page").items[1] = parse("null");
        pending(decode(in));
        in.members.erase("first_refresh_words");
        pending(decode(in));
        first.members.at("vout_mode_by_page").items[0] = parse("null");
        const auto stopped = decode(in);
        require(stopped.fields.size() == 3, "First waiting probe constructed the second device");
        value(stopped, 2, "capture_state", "vrm152c/page0", "waiting-mode");

        auto sweep = sample();
        sweep.members.at("source_build").text = edition;
        auto &devices = sweep.members.at("devices").members;
        for (unsigned be = 0; be <= 255; ++be) {
            const std::array<unsigned, 2> bytes{{be, (73u * be + 19u) & 255u}};
            for (std::size_t c = 0; c < bytes.size(); ++c)
                devices.at(chips[c]).members.at("vout_mode_by_page").items[0].text = std::to_string(bytes[c]);
            const auto out = decode(sweep);
            for (std::size_t c = 0; c < bytes.size(); ++c) {
                const std::string name = chips[c], raw = std::to_string(bytes[c]);
                value(out, c * 4 + 2, name + "_mode_format", raw, std::to_string(bytes[c] / 32u));
                value(out, c * 4 + 3, name + "_mode_exponent", raw, std::to_string(static_cast<int>(bytes[c] % 32u) - 32));
            }
        }
        devices.at(chips[1]).members.at("busy_before_ready") = parse("4294967295");
        const auto delayed = decode(sweep);
        value(delayed, 5, "vrm1528_mode_polls", "4294967295", "4294967296");
    }
}

void reject(const Json &in, const Edits *override = nullptr, const char *board = "w790", const char *operation = action) {
    BoardPanelResult out;
    out.board = board;
    out.action = operation;
    try {
        decodeR7W790C(in, out, override);
    } catch (const std::invalid_argument &) {
        require(out.fields.empty() && out.panelTextEdits.empty(), "Malformed input published partial fields");
        ++rejects;
        return;
    }
    throw std::runtime_error("Accepted malformed capture, edit or route");
}

void badInputs() {
    for (const char *edition : editions) {
        auto base = sample();
        base.members.at("source_build").text = edition;
        for (const char *member : {"devices", "source_build", "first_refresh_words"}) {
            auto in = base;
            in.members.erase(member);
            reject(in);
        }
        auto in = base;
        in.members["address"] = parse("190");
        reject(in);
        in = base;
        in.members.at("source_build") = parse(R"("linux")");
        reject(in);
        in = base;
        in.members.at("devices").members.erase(chips[1]);
        reject(in);
        in.members.at("devices").members["vrm1310"] = base.at("devices").at(chips[1]);
        reject(in);
        for (const char *name : chips) {
            for (const auto &p : std::map<std::string, std::string>{
                    {"initial_page","2"}, {"select_zero_accepted","1"}, {"busy_before_ready","-1"},
                    {"vout_mode_by_page","[1]"}, {"exponent","-8"}}) {
                in = base;
                in.members.at("devices").members.at(name).members[p.first] = parse(p.second);
                reject(in);
            }
            for (const char *invalid : {"[1,-1]", "[256,0]", "[1,2.5]", "[true,0]", "[0,[]]"}) {
                in = base;
                in.members.at("devices").members.at(name).members.at("vout_mode_by_page") = parse(invalid);
                reject(in);
            }
        }
        for (const char *rail : rails) {
            for (const char *badPair : {R"({"vmin":1})", R"({"vmin":4,"mV":3})",
                                        R"({"vmin":-1,"vmax":0})", R"({"vmin":0,"vmax":65536})",
                                        R"({"vmin":"1000","vmax":512})"}) {
                in = base;
                in.members.at("first_refresh_words").members.at(rail) = parse(badPair);
                reject(in);
            }
        }
        in = base;
        in.members.at("devices").members.at(chips[0]).members.at("vout_mode_by_page").items[0] = parse("null");
        in.members.at("first_refresh_words").members.at("ehv").members.at("vmax") = parse("null");
        reject(in);
        const Edits edit{{"lineEdit_10","1250"}}, empty;
        reject(base, &edit);
        reject(base, &empty);
        reject(base, nullptr, "w890");
        reject(base, nullptr, "w790", "vrm-loadline-refresh");
    }
}

Json originalInput(const Json &record, const char *edition) {
    auto in = sample();
    in.members.at("source_build").text = edition;
    for (std::size_t chip = 0; chip < 2; ++chip) {
        auto &probe = in.members.at("devices").members.at(chips[chip]).members;
        probe.at("initial_page") = record.at("initial_page").items.at(chip);
        probe.at("select_zero_accepted") = record.at("constructor_page_accepted").items.at(chip);
        probe.at("busy_before_ready") = record.at("busy_before_ready").items.at(chip);
        probe.at("vout_mode_by_page") = record.at("mode_by_chip_and_page").items.at(chip);
    }
    for (std::size_t row = 0; row < 4; ++row)
        for (std::size_t k = 0; k < 2; ++k)
            in.members.at("first_refresh_words").members.at(rails[row]).members.at(limits[k]) =
                record.at("voltage_words").items.at(row).items.at(k);
    return in;
}

void compareOriginal(const char *path) {
    const auto data = contents(path);
    const auto report = capture_json::Parser(data, 200000, 20000).parse();
    const auto &names = report.at("first_refresh").at("widget_pairs_min_max").items;
    unsigned completed = 0, suspended = 0, readings = 0, widgets = 0;
    for (const auto &record : report.at("cases").items) {
        const auto &input = record.at("input"), &obs = record.at("observation");
        for (const char *edition : editions) {
            const auto out = decode(originalInput(input, edition));
            std::size_t n = 0, event = 0;
            const auto &events = obs.at("calibration_events").items;
            const auto &polls = obs.at("mode_status_reads").items;
            for (std::size_t chip = 0; chip < polls.size(); ++chip) {
                const auto &select = events.at(event++).items;
                const auto &read = events.at(event++).items;
                require(select.at(0).text == "select_zero" && read.at(0).text == "read_mode" &&
                        read.at(1).text == (chip == 0 ? "190" : "188") && read.at(3).text == "32", "Original probe order");
                const std::string name = chips[chip];
                value(out, n++, name + "_mode_page", select.at(2).text == "true" ? "accepted" : "refused", read.at(2).text);
                value(out, n++, name + "_mode_polls", input.at("busy_before_ready").items.at(chip).text, polls[chip].text);
                const auto &reply = events.at(event++).items;
                if (reply.at(0).text == "waiting_mode") {
                    value(out, n++, "capture_state", name + "/page" + reply.at(2).text, "waiting-mode");
                    break;
                }
                const auto &stored = events.at(event++).items;
                require(reply.at(0).text == "mode_data" && stored.at(0).text == "calibrated", "Original calibration order");
                value(out, n++, name + "_mode_format", reply.at(3).text, stored.at(2).text);
                value(out, n++, name + "_mode_exponent", reply.at(3).text, stored.at(3).text);
            }
            require(event == events.size(), "Missed original calibration events");
            if (obs.at("first_refresh_reached").text == "false") {
                require(n == out.fields.size() && obs.at("outcome").text == "waiting-mode", "Published beyond original suspension");
                ++suspended;
                continue;
            }
            const auto &physical = obs.at("physical_device_page_command_word_mV").items;
            value(out, n++, "first_refresh", "w790_vrm_module::refresh", "First refresh");
            for (std::size_t chip = 0; chip < 2; ++chip) {
                for (std::size_t i = 0; i < 4; ++i) {
                    const auto &v = physical.at(chip * 4 + i).items;
                    const auto id = std::string(rails[chip * 2 + i / 2]) + "_" + limits[i % 2] + "_readback";
                    const auto &f = field(out, n++, id);
                    require(v.at(0).text == (chip == 0 ? "190" : "188") && v.at(1).text == std::to_string(i / 2) &&
                            v.at(2).text == (i % 2 == 0 ? "43" : "36") && f.raw == v.at(3).text &&
                            std::stod(f.display) == std::stod(v.at(4).text), "Original calibration disagrees for " + id);
                    ++readings;
                }
                for (std::size_t i = 0; i < 4; ++i) {
                    const auto &name = names.at(chip * 2 + i / 2).items.at(i % 2).text;
                    value(out, n++, name, physical.at(i).items.at(3).text, obs.at("voltage_edits").at(name.c_str()).text);
                    ++widgets;
                }
            }
            value(out, n++, "capture_state", "w790_vrm_module::refresh", obs.at("outcome").text);
            require(n == out.fields.size(), "Extra product fields after original first refresh");
            ++completed;
        }
    }
    const auto &counts = report.at("counts");
    require(completed == capture_json::uint(counts.at("original_completed_dialogs"), 1000) &&
            suspended == capture_json::uint(counts.at("original_waiting_mode_runs"), 1000) &&
            readings == capture_json::uint(counts.at("original_voltage_word_conversions"), 1000) &&
            widgets == capture_json::uint(counts.at("original_named_voltage_setters"), 1000), "Original count mismatch");
    std::cout << completed << " completed, " << suspended << " pending, " << readings << " returned values, "
              << widgets << " original widget strings\n";
}

void publicFixtures(char **paths) {
    const auto normal = contents(paths[0]), retained = contents(paths[1]), wait = contents(paths[2]);
    const auto first = decodeBoardPanelCapture(normal), second = decodeBoardPanelCapture(retained), third = decodeBoardPanelCapture(wait);
    for (const auto *r : {&first, &second, &third})
        require(!r->error && r->board == "w790" && r->panel == "w790_vrm_module" && r->action == action &&
                r->pciVendor == 0x8086 && r->panelTextEdits.empty(), "Public result has the wrong route or editability");
    returned(first, false);
    returned(second, true);
    pending(third);
    const auto rejected = simulateBoardPanelEdit(normal, {{"lineEdit_10","1200"}});
    require(rejected.error && rejected.panelTextEdits.empty() && rejected.fields.empty(), "Public path accepted a startup edit");
    returned(decodeBoardPanelCapture(normal), false);
    std::cout << "3 public fixtures, 1 rejected public edit, 1 successful reimport\n";
}
}

int main(int argc, char **argv) {
    try {
        if (argc == 1) {
            modeCases();
            badInputs();
        } else if (argc == 3 && std::string(argv[1]) == "--original-report") {
            compareOriginal(argv[2]);
        } else if (argc == 5 && std::string(argv[1]) == "--public-fixtures") {
            publicFixtures(argv + 2);
        } else {
            throw std::runtime_error("Expected --original-report FILE or --public-fixtures STARTUP RETAINED PENDING");
        }
        std::cout << decodes << " direct decodes, " << rejects << " rejected direct inputs, " << checks << " checks\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
