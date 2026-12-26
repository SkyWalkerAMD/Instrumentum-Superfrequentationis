// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include "r7_w790_a.h"

#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

using namespace octool::core;
namespace {
using capture_json::Json;
using Edits = std::map<std::string, std::string>;
const char *const applyAction = "faon-ehv-voltage-apply";
const char *const refreshAction = "faon-ehv-voltage-refresh";
const char *const builds[] = {"linux-1506", "windows-1506"};

void expect(bool condition, const std::string &reason) {
    if (!condition) throw std::runtime_error(reason);
}

Json parse(const std::string &s) { return capture_json::Parser(s).parse(); }

std::string contents(const char *path) {
    std::ifstream file(path, std::ios::binary);
    expect(file.good(), std::string("Cannot open ") + path);
    return std::string(std::istreambuf_iterator<char>(file), {});
}

Json sample(bool apply, const char *build) {
    Json in = parse(R"({"readbacks":{"faon":[49,206,145,176],"ehv":[88,167,131,224]},"source_build":""})");
    in.members["source_build"].text = build;
    if (apply) in.members["edits"] = parse(R"({"lineEdit_3":"1004","lineEdit_4":"1809"})");
    return in;
}

BoardPanelResult run(const Json &in, bool apply, const Edits *edits = nullptr) {
    BoardPanelResult r;
    r.board = "w790";
    r.action = apply ? applyAction : refreshAction;
    decodeR7W790A(in, r, edits);
    expect(r.panel == "w790_mb" && !r.error, "Wrong panel or decoder error");
    return r;
}

const BoardPanelField &at(const BoardPanelResult &r, std::size_t i, const std::string &id) {
    expect(i < r.fields.size() && r.fields[i].control == id, "Expected ordered field " + id);
    return r.fields[i];
}

const BoardPanelField *find(const BoardPanelResult &r, const std::string &id) {
    for (const auto &f : r.fields) if (f.control == id) return &f;
    return nullptr;
}

const BoardPanelField &get(const BoardPanelResult &r, const std::string &id) {
    const auto *f = find(r, id);
    expect(f != nullptr, "Missing field " + id);
    return *f;
}

void fieldIs(const BoardPanelField &field, const std::string &raw, const std::string &display) {
    expect(field.raw == raw && field.display == display && field.visible, "Wrong value for " + field.control);
}

void example(const BoardPanelResult &r) {
    expect(r.panel == "w790_mb" && r.panelTextEdits.size() == 2, "Missing voltage editors");
    const auto &faon = r.panelTextEdits[0];
    const auto &ehv = r.panelTextEdits[1];
    expect(faon.control == "lineEdit_3" && faon.label == "FAON_1.0v_In" && faon.value == "1004" &&
           ehv.control == "lineEdit_4" && ehv.label == "EHV_1.8v_In" && ehv.value == "1809" &&
           faon.maximumIndex == -1 && ehv.maximumIndex == -1, "Wrong FAON/EHV editor binding");
    fieldIs(at(r, 0, "lineEdit_3"), "1004", "1004");
    fieldIs(at(r, 1, "faon_grid_index"), "1004", "151");
    fieldIs(at(r, 2, "lineEdit_4"), "1809", "1809");
    fieldIs(at(r, 3, "ehv_grid_index"), "1809", "131");
    fieldIs(at(r, 4, "pushButton"), "QMessageBox::information", "Applied!");
    fieldIs(at(r, 5, "refresh"), "w790_mb::refresh", "Refresh");
    fieldIs(at(r, 6, "faon_reply"), "31ce91b0", "145");
    fieldIs(at(r, 7, "ehv_reply"), "58a783e0", "131");
    fieldIs(at(r, 8, "label_10"), "145", "970");
    fieldIs(at(r, 9, "label_11"), "131", "1800");
    fieldIs(at(r, 10, "capture_state"), "w790_mb::refresh", "returned");
    expect(r.fields.size() == 11, "Unexpected extra events");
}

void normalCases() {
    unsigned grid = 0, codes = 0, cuts = 0, callers = 0, editCases = 0;
    for (const char *build : builds) {
        auto in = sample(true, build);
        example(run(in, true));
        const Edits onlyEhv{{"lineEdit_3", ""}, {"lineEdit_4", "\t +01810 "}};
        const auto edited = run(in, true, &onlyEhv);
        fieldIs(at(edited, 0, "lineEdit_4"), "\t +01810 ", "1810");
        fieldIs(at(edited, 1, "ehv_grid_index"), "1810", "132");
        expect(edited.panelTextEdits[0].value.empty() && !find(edited, "faon_grid_index"), "Cleared editor submitted");
        ++editCases;
        const Edits bothEmpty{{"lineEdit_3", ""}, {"lineEdit_4", ""}};
        const auto empty = run(in, true, &bothEmpty);
        fieldIs(at(empty, 0, "pushButton"), "QMessageBox::information", "Applied!");
        expect(!find(empty, "lineEdit_3") && !find(empty, "lineEdit_4"), "Empty edits invoked a caller");
        ++editCases;
        auto former = in;
        former.members["prior_labels"] = parse(R"({"label_10":"previous A","label_11":"previous B"})");
        const Edits lateLimit{{"lineEdit_4", "2801"}};
        const auto boundary = run(former, true, &lateLimit);
        fieldIs(at(boundary, 1, "faon_grid_index"), "1004", "151");
        fieldIs(at(boundary, 2, "lineEdit_4"), "2801", std::string(build) == "windows-1506" ? "2800" : "2801");
        fieldIs(at(boundary, 3, "capture_state"), "lineEdit_4", "caller_handoff");
        fieldIs(at(boundary, 4, "label_10"), "", "previous A");
        fieldIs(at(boundary, 5, "label_11"), "", "previous B");
        expect(boundary.fields.size() == 6, "Caller boundary published later events");
        ++editCases;
        in.members["edits"] = parse("{}");
        for (unsigned row = 0; row < 2; ++row) {
            const bool ehv = row != 0;
            const char *rail = ehv ? "ehv" : "faon";
            const char *editor = ehv ? "lineEdit_4" : "lineEdit_3";
            const unsigned first = ehv ? 1700u : 950u;
            const unsigned last = ehv ? 1900u : 1100u;
            for (unsigned mv = first; mv <= last; ++mv) {
                const Edits edit{{editor, std::to_string(mv)}};
                const auto r = run(in, true, &edit);
                const unsigned index = (ehv ? 121u : 141u) + (mv - first) / (ehv ? 10u : 5u);
                fieldIs(at(r, 1, std::string(rail) + "_grid_index"), std::to_string(mv), std::to_string(index));
                expect(r.panelTextEdits[row].value == edit.at(editor), "Partial override lost");
                fieldIs(get(r, "label_10"), "145", "970");
                fieldIs(get(r, "label_11"), "131", "1800");
                ++grid;
            }
            const unsigned ceiling = ehv ? 2800u : 1800u;
            for (unsigned mv = ceiling - 1; mv <= ceiling + 1; ++mv) {
                const Edits edit{{editor, std::to_string(mv)}};
                const auto r = run(in, true, &edit);
                const bool clipped = std::string(build) == "windows-1506" && mv > ceiling;
                fieldIs(at(r, 0, editor), std::to_string(mv), std::to_string(clipped ? ceiling : mv));
                fieldIs(at(r, 1, "capture_state"), editor, "caller_handoff");
                expect(r.fields.size() == 2, "Caller-only observation ran a later step");
                ++callers;
            }
            for (bool apply : {false, true}) {
                for (bool priors : {false, true}) {
                    auto partial = sample(apply, build);
                    partial.members["readbacks"].members[rail] = parse("null");
                    if (priors) partial.members["prior_labels"] = parse(R"({"label_10":"old FAON","label_11":"old EHV"})");
                    const auto r = run(partial, apply);
                    fieldIs(get(r, "capture_state"), rail, "awaiting_capture");
                    expect((find(r, "pushButton") != nullptr) == apply && find(r, "refresh") &&
                           (find(r, "faon_reply") != nullptr) == ehv && !find(r, "ehv_reply"),
                           "Read or modal moved across an unobserved reply");
                    if (priors) {
                        fieldIs(get(r, "label_10"), "", "old FAON");
                        fieldIs(get(r, "label_11"), "", "old EHV");
                    } else {
                        expect(!find(r, "label_10") && !find(r, "label_11"), "Invented label before publication");
                    }
                    ++cuts;
                }
            }
        }
        auto refresh = sample(false, build);
        auto &reads = refresh.members["readbacks"].members;
        for (unsigned code = 0; code < 4096; ++code) {
            const unsigned other = 4095u - code;
            reads["faon"].items[2].text = std::to_string(code & 255u);
            reads["faon"].items[3].text = std::to_string((other & 240u) | (code >> 8));
            reads["ehv"].items[2].text = std::to_string(other & 255u);
            reads["ehv"].items[3].text = std::to_string((code & 240u) | (other >> 8));
            const auto r = run(refresh, false);
            fieldIs(at(r, 3, "label_10"), std::to_string(code), std::to_string(code ? (49u + code) * 5u : 0u));
            fieldIs(at(r, 4, "label_11"), std::to_string(other), std::to_string(other ? (49u + other) * 10u : 0u));
            expect(r.panelTextEdits.empty() && !find(r, "pushButton"), "Read-only refresh opened an editor");
            ++codes;
        }
    }
    std::cout << "2 ordered examples, " << grid << " grid cases, " << codes << " readback cases, "
              << cuts << " missing-reply cases, " << callers << " caller boundaries, " << editCases << " edit transitions\n";
}

unsigned rejected = 0;
void invalid(const Json &in, const char *action, const Edits *edit = nullptr, const char *board = "w790") {
    BoardPanelResult r;
    r.board = board;
    r.action = action;
    try { decodeR7W790A(in, r, edit); }
    catch (const std::invalid_argument &) {
        expect(r.fields.empty() && r.panelTextEdits.empty(), "Malformed capture partially published results");
        ++rejected;
        return;
    }
    throw std::runtime_error("Accepted malformed W790 FAON/EHV capture");
}

void badInputs() {
    const auto good = sample(true, builds[0]);
    for (const char *name : {"source_build", "readbacks", "edits"}) {
        auto in = good;
        in.members.erase(name);
        invalid(in, applyAction);
    }
    for (const auto &kv : std::vector<std::pair<std::string, std::string>>{
             {"source_build", "true"}, {"source_build", R"("windows")"}, {"other_action", "true"},
             {"edits", "[]"}, {"edits", R"({"lineEdit_3":10})"}, {"edits", R"({"lineEdit_2":"1800"})"},
             {"readbacks", "[]"}, {"readbacks", R"({"faon":null})"},
             {"readbacks", R"({"faon":[],"ehv":null})"}, {"readbacks", R"({"faon":[0,1,2,3,4],"ehv":null})"},
             {"readbacks", R"({"faon":null,"ehv":[1,2,true,3]})"}, {"readbacks", R"({"faon":[0,0,0,256],"ehv":null})"},
             {"readbacks", R"({"faon":[0,0,-1,2],"ehv":null})"}, {"readbacks", R"({"faon":[0,0,2.5,0],"ehv":null})"},
             {"readbacks", R"({"faon":null,"ehv":null,"vcore":null})"}, {"prior_labels", R"({"label_10":0,"label_11":"x"})"},
             {"prior_labels", R"({"label_10":"x"})"}, {"prior_labels", R"({"label_10":"x","label_11":"x","label_9":"x"})"}}) {
        auto in = good;
        in.members[kv.first] = parse(kv.second);
        invalid(in, applyAction);
    }
    const Edits alien{{"lineEdit_5", "1004"}}, huge{{"lineEdit_3", std::string(BoardPanelCaptureMaxBytes + 1, '0')}};
    invalid(good, applyAction, &alien);
    invalid(good, applyAction, &huge);
    invalid(good, refreshAction);
    invalid(sample(false, builds[0]), refreshAction, &alien);
    invalid(good, applyAction, nullptr, "w890");
    invalid(good, "faon-ehv-loadline-apply");
    std::cout << rejected << " invalid captures rejected\n";
}

Json bytes(const std::string &value) {
    expect(value.size() == 8, "Expected four original read bytes");
    Json data = parse("[]");
    for (std::size_t i = 0; i < value.size(); i += 2) {
        const unsigned hi = capture_json::hexDigit(value[i]), lo = capture_json::hexDigit(value[i + 1]);
        expect(hi < 16 && lo < 16, "Invalid original reply");
        data.items.push_back(parse(std::to_string(hi * 16 + lo)));
    }
    return data;
}

void compareOriginal(const char *path) {
    // Larger limit only for the trusted evidence report. Product input keeps its normal bound.
    const std::string file = contents(path);
    const auto report = capture_json::Parser(file, 1024u * 1024u, 65536).parse();
    unsigned runs = 0, observations = 0, grid = 0, boundaries = 0;
    for (const char *build : builds) {
        for (const auto &witness : report.at("cases").items) {
            const auto &original = witness.at("input");
            const bool apply = original.at("action").text == "apply";
            auto in = sample(apply, build);
            const auto &reads = original.at("readbacks").items;
            in.members["readbacks"].members["faon"] = bytes(reads.at(2).text);
            in.members["readbacks"].members["ehv"] = bytes(reads.at(3).text);
            if (apply) in.members["edits"] = original.at("edits");
            const auto r = run(in, apply);
            const auto &seen = witness.at("observed_both_abis");
            const auto &events = seen.at("events").items;
            std::size_t cursor = 0;
            for (std::size_t i = 0; i < events.size(); ++i) {
                const auto &args = events[i].items;
                const auto &op = args.at(0).text;
                if (op == "decimal") {
                    expect(events.at(i + 1).items.at(0).text == "suppressed-setter", "Unpaired original decimal");
                    const bool ehv = events.at(i + 1).items.at(1).text == "ehv";
                    fieldIs(at(r, cursor, ehv ? "lineEdit_4" : "lineEdit_3"), args.at(1).text, args.at(2).text);
                } else if (op == "suppressed-setter") {
                    expect(r.fields.at(cursor++).display == args.at(2).text, "Original caller differs");
                    const auto &rail = args.at(1).text;
                    fieldIs(at(r, cursor++, rail + "_grid_index"), args.at(2).text,
                            seen.at("pre_transport_grid_indices").at(rail.c_str()).text);
                    ++grid;
                } else if (op == "notice") {
                    const std::string button = "pushButton";
                    const auto &notice = at(r, cursor++, button);
                    expect(notice.label == args.at(1).text && notice.display == args.at(2).text, "Original notice differs");
                } else if (op == "refresh") {
                    at(r, cursor++, "refresh");
                } else if (op == "read") {
                    const auto &rail = args.at(1).text;
                    if (rail == "vcore" || rail == "fivra") continue;
                    expect(at(r, cursor++, rail + "_reply").raw == args.at(2).text, "Original read bytes differ");
                } else if (op == "label") {
                    const auto &name = args.at(1).text;
                    if (name == "label_8" || name == "label_9") continue;
                    expect(at(r, cursor++, name).display == args.at(2).text, "Original QLabel differs");
                } else throw std::runtime_error("Unrecognized original event " + op);
                ++observations;
            }
            expect(at(r, cursor++, "capture_state").display == "returned" && cursor == r.fields.size(),
                   "Unexpected simulated event");
            ++runs;
        }
        for (const auto &item : report.at("caller_boundary_only").items) {
            auto in = sample(true, build);
            in.members["edits"] = parse("{}");
            const char *name = item.at("rail").text == "faon" ? "lineEdit_3" : "lineEdit_4";
            const auto &decimal = item.at("decimal").text;
            const Edits edit{{name, decimal}};
            const auto r = run(in, true, &edit);
            const char *abi = std::string(build) == "windows-1506" ? "pe" : "elf";
            fieldIs(at(r, 0, name), decimal, item.at("at_writer_call").at(abi).text);
            fieldIs(at(r, 1, "capture_state"), name, "caller_handoff");
            ++boundaries;
        }
    }
    const auto &counts = report.at("counts");
    expect(runs == capture_json::uint(counts.at("original_qt_metacall"), 10000) &&
           grid == capture_json::uint(counts.at("original_grid_slices"), 10000) &&
           boundaries == capture_json::uint(counts.at("original_caller_cap_slices"), 10000),
           "Evidence case counts disagree");
    std::cout << runs << " original panel comparisons, " << observations << " ordered voltage/UI events, "
              << grid << " grid indices, " << boundaries << " original cap comparisons\n";
}

void publicFixtures(const char *applyPath, const char *refreshPath) {
    const auto apply = contents(applyPath), refresh = contents(refreshPath);
    example(decodeBoardPanelCapture(apply));
    const auto readonly = decodeBoardPanelCapture(refresh);
    expect(!readonly.error && readonly.panelTextEdits.empty(), "Public refresh route failed");
    fieldIs(get(readonly, "label_10"), "0", "0");
    fieldIs(get(readonly, "label_11"), "131", "1800");
    const auto edited = simulateBoardPanelEdit(apply, {{"lineEdit_4", "1810"}});
    fieldIs(get(edited, "ehv_grid_index"), "1810", "132");
    fieldIs(get(edited, "label_11"), "131", "1800");
    const auto refused = simulateBoardPanelEdit(refresh, {{"lineEdit_3", "1000"}});
    expect(refused.error && refused.fields.empty() && refused.panelTextEdits.empty(), "Edited a read-only capture");
    std::cout << "2 public fixtures, 1 public edit, 1 rejected refresh edit\n";
}
}

int main(int argc, char **argv) {
    try {
        if (argc == 3 && std::string(argv[1]) == "--original-report") compareOriginal(argv[2]);
        else if (argc == 4 && std::string(argv[1]) == "--public-fixtures") publicFixtures(argv[2], argv[3]);
        else {
            expect(argc == 1, "Expected --original-report FILE or --public-fixtures APPLY REFRESH");
            normalCases();
            badInputs();
        }
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
