// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace {
using namespace octool::core;
using Edits = std::map<std::string, std::string>;
const std::string captureState = "capture_state";
struct Row {
    const char *key, *editor, *grid, *label, *edit, *index, *bytes, *hex, *shown, *prior;
};
const std::array<Row, 4> rows{{
    {"vcore", "lineEdit",   "vcore_write_grid", "label_8",  "1800", "131", "[161, 91, 128, 32]",  "a15b8020", "1770", "1760"},
    {"fivra", "lineEdit_2", "fivra_write_grid", "label_9",  "1819", "132", "[110, 52, 134, 32]",  "6e348620", "1830", "1820"},
    {"faon",  "lineEdit_3", "faon_grid_index",  "label_10", "1004", "151", "[49, 206, 145, 176]", "31ce91b0", "970",  "965"},
    {"ehv",   "lineEdit_4", "ehv_grid_index",   "label_11", "1809", "131", "[88, 167, 131, 224]", "58a783e0", "1800", "1790"}
}};
unsigned decodes = 0, rejections = 0, checks = 0, originalSlots = 0, originalEvents = 0;

void require(bool ok, const std::string &message) {
    ++checks;
    if (!ok) throw std::runtime_error(message);
}

std::string replace(std::string s, const std::string &from, const std::string &to) {
    const auto at = s.find(from);
    require(at != std::string::npos, "Missing fixture value " + from);
    s.replace(at, from.size(), to);
    return s;
}

std::string fixture(const std::string &name) {
    const std::string source = __FILE__;
    const auto path = source.substr(0, source.find_last_of("/\\") + 1) + "../../analysis/fixtures/r7-w790-mb-voltage-" + name + ".json";
    std::ifstream input(path, std::ios::binary);
    require(input.good(), "Cannot open W790 voltage fixture");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

BoardPanelResult decode(const std::string &capture, const Edits *edits = nullptr) {
    const auto r = edits ? simulateBoardPanelEdit(capture, *edits) : decodeBoardPanelCapture(capture);
    require(!r.error && r.board == "w790" && r.panel == "w790_mb" && r.action == "mb-voltage-apply", r.detail);
    require(r.panelTextEdits.size() == rows.size(), "Four editable rows expected");
    for (std::size_t i = 0; i < rows.size(); ++i)
        require(r.panelTextEdits[i].control == rows[i].editor && r.panelTextEdits[i].maximumIndex == -1, "Wrong voltage editor");
    ++decodes;
    return r;
}

const BoardPanelField &next(const BoardPanelResult &r, std::size_t &pos, const std::string &name) {
    require(pos < r.fields.size() && r.fields[pos].control == name && r.fields[pos].visible, "Expected ordered field " + name);
    return r.fields[pos++];
}

void original(const char *path) {
    std::ifstream input(path);
    require(input.good(), "Cannot open original four-rail observations");
    std::string line;
    while (std::getline(input, line)) {
        const auto record = capture_json::Parser(line).parse();
        const auto r = decode(record.at("capture").text);
        std::size_t pos = 0;
        for (const auto &item : record.at("events").items) {
            const auto &event = item.items;
            const auto &op = event.at(0).text;
            if (op == "request") {
                const auto &editor = event.at(1).text;
                const auto it = std::find_if(rows.begin(), rows.end(), [&editor](const Row &row) { return editor == row.editor; });
                require(it != rows.end(), "Unknown observed voltage setter");
                require(next(r, pos, editor).display == event.at(2).text, "Different original voltage argument");
                next(r, pos, it->grid);
            } else if (op == "notice") {
                const std::string button = "pushButton";
                const auto &f = next(r, pos, button);
                require(f.label == event.at(1).text && f.display == event.at(2).text, "Different Apply dialog");
            } else if (op == "refresh") next(r, pos, "refresh");
            else if (op == "read") require(next(r, pos, event.at(1).text + "_reply").raw == event.at(2).text, "Different rail reply");
            else {
                require(op == "label", "Unrecognized original event");
                require(next(r, pos, event.at(1).text).display == event.at(2).text, "Different original QLabel");
            }
            ++originalEvents;
        }
        require(next(r, pos, "capture_state").display == "returned" && pos == r.fields.size(), "Incomplete original comparison");
        ++originalSlots;
    }
    require(originalSlots > 0, "Empty original observations");
}

void stateCases(const std::string &capture) {
    for (unsigned mask = 0; mask < 16; ++mask) {
        Edits edits;
        for (std::size_t i = 0; i < rows.size(); ++i) edits[rows[i].editor] = mask & (1u << i) ? rows[i].edit : "";
        const auto r = decode(capture, &edits);
        std::size_t pos = 0;
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const auto &row = rows[i];
            require(r.panelTextEdits[i].value == edits.at(row.editor), "Edit did not persist");
            if (edits.at(row.editor).empty()) continue;
            require(next(r, pos, row.editor).display == row.edit, "Wrong request");
            require(next(r, pos, row.grid).display == row.index, "Wrong normal writer grid");
        }
        require(next(r, pos, "pushButton").display == "Applied!", "Missing Apply notice");
        next(r, pos, "refresh");
        for (const auto &row : rows) require(next(r, pos, std::string(row.key) + "_reply").raw == row.hex, "Wrong reply");
        for (const auto &row : rows) require(next(r, pos, row.label).display == row.shown, "Wrong independent label");
        require(next(r, pos, "capture_state").display == "returned" && pos == r.fields.size(), "Extra publication");

        std::string partial = capture;
        std::size_t firstMissing = rows.size();
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (mask & (1u << i)) continue;
            partial = replace(partial, rows[i].bytes, "null");
            firstMissing = std::min(firstMissing, i);
        }
        const auto p = decode(partial);
        pos = 0;
        for (const auto &row : rows) { next(p, pos, row.editor); next(p, pos, row.grid); }
        next(p, pos, "pushButton");
        next(p, pos, "refresh");
        for (std::size_t i = 0; i < firstMissing; ++i) require(next(p, pos, std::string(rows[i].key) + "_reply").raw == rows[i].hex, "Lost received reply");
        const bool complete = firstMissing == rows.size();
        for (const auto &row : rows) {
            const std::string labelControl = row.label;
            const auto &label = next(p, pos, labelControl);
            require(label.display == (complete ? row.shown : row.prior) && (complete || label.raw == "Previous display"), "Early label publication");
        }
        const auto &state = next(p, pos, captureState);
        require(state.display == (complete ? "returned" : "awaiting_capture") &&
                state.raw == (complete ? "w790_mb::refresh" : rows[firstMissing].key) && pos == p.fields.size(), "Wrong read boundary");
    }
}

void callerBoundaries(const std::string &capture, bool windows) {
    for (std::size_t cut = 0; cut < rows.size(); ++cut) {
        const auto &row = rows[cut];
        const std::string input = cut == 2 ? "1801" : "2801";
        const Edits edits{{row.editor, input}};
        const auto r = decode(capture, &edits);
        std::size_t pos = 0;
        for (std::size_t i = 0; i < cut; ++i) { next(r, pos, rows[i].editor); next(r, pos, rows[i].grid); }
        require(next(r, pos, row.editor).display == (windows ? (cut == 2 ? "1800" : "2800") : input), "Wrong edition caller argument");
        for (const auto &old : rows) require(next(r, pos, old.label).display == old.prior, "Caller handoff changed a label");
        const auto &state = next(r, pos, captureState);
        require(state.raw == row.editor && state.display == "caller_handoff" && pos == r.fields.size(), "Unobserved later request or dialog");
    }
    const Edits lastCaller{{"lineEdit_4", "2801"}};
    const auto overlap = decode(replace(capture, rows[0].bytes, "null"), &lastCaller);
    std::size_t pos = 0;
    for (std::size_t i = 0; i < 3; ++i) { next(overlap, pos, rows[i].editor); next(overlap, pos, rows[i].grid); }
    next(overlap, pos, "lineEdit_4");
    for (const auto &row : rows) next(overlap, pos, row.label);
    const auto &boundary = next(overlap, pos, captureState);
    require(boundary.raw == "lineEdit_4" && boundary.display == "caller_handoff" && pos == overlap.fields.size(),
            "A missing first read overtook the fourth setter");
}

void pendingFixture() {
    const auto capture = fixture("pending");
    const auto pending = decode(capture);
    std::size_t pos = 0;
    for (std::size_t i : {std::size_t(0), std::size_t(3)}) {
        next(pending, pos, rows[i].editor);
        next(pending, pos, rows[i].grid);
    }
    next(pending, pos, "pushButton");
    next(pending, pos, "refresh");
    for (std::size_t i = 0; i < 3; ++i) next(pending, pos, std::string(rows[i].key) + "_reply");
    for (const auto &row : rows) require(next(pending, pos, row.label).display == row.prior, "Lost a previous display");
    const auto &state = next(pending, pos, captureState);
    require(state.raw == "ehv" && state.display == "awaiting_capture" && pos == pending.fields.size(), "Wrong pending fixture boundary");
    const auto sparse = decode(replace(capture, "\"label_10\": \"965\", ", ""));
    pos = sparse.fields.size() - 3;
    require(next(sparse, pos, "label_10").display == "Not captured", "Invented missing prior label");
    require(next(sparse, pos, "label_11").display == "1790", "Lost an available prior label");
}

void rejected(const BoardPanelResult &r) {
    require(r.error && r.fields.empty() && r.panelTextEdits.empty(), "Invalid capture produced public state");
    ++rejections;
}
}

int main(int argc, char **argv) {
    try {
        if (argc == 3 && std::string(argv[1]) == "--original-jsonl") original(argv[2]);
        else {
            require(argc == 1, "Expected --original-jsonl FILE");
            const std::string file = fixture("apply");
            pendingFixture();
            for (bool windows : {false, true}) {
                const std::string capture = windows ? replace(file, "linux-1506", "windows-1506") : file;
                stateCases(capture);
                callerBoundaries(capture, windows);
                for (const auto &row : rows) {
                    const auto r = decode(replace(capture, row.bytes, "[0,0,0,240]"));
                    std::size_t pos = r.fields.size() - 5;
                    for (const auto &other : rows) require(next(r, pos, other.label).display == (&row == &other ? "0" : other.shown), "Independent reading changed another rail");
                }
            }
            rejected(simulateBoardPanelEdit(file, {{"lineEdit_5", "1100"}}));
            rejected(simulateBoardPanelEdit(file, {{"lineEdit_3", std::string(BoardPanelCaptureMaxBytes + 1, '1')}}));
            rejected(decodeBoardPanelCapture(replace(file, "32902", "4130")));
            rejected(decodeBoardPanelCapture(replace(file, "false", "true")));
            rejected(decodeBoardPanelCapture(replace(file, "linux-1506", "unknown")));
            rejected(decodeBoardPanelCapture(replace(file, "\"lineEdit\":", "\"lineEdit\":\"1800\",\"lineEdit\":")));
            rejected(decodeBoardPanelCapture(replace(file, "\"lineEdit\":", "\"lineEdit_5\":")));
            rejected(decodeBoardPanelCapture(replace(file, "\"vcore\":", "\"fifth\":")));
            rejected(decodeBoardPanelCapture(replace(file, "\"1760\"", "1760")));
            rejected(decodeBoardPanelCapture(replace(replace(file, rows[0].bytes, "null"), rows[3].bytes, "[1,2,3]")));
            rejected(decodeBoardPanelCapture(file.substr(0, file.size() / 2)));
            decode(file);
        }
        std::cout << "public_decodes=" << decodes << " public_rejections=" << rejections << " checks=" << checks
                  << " original_slot_comparisons=" << originalSlots << " ordered_original_events=" << originalEvents << '\n';
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
