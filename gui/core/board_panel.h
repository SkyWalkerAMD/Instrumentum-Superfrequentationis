// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace octool { namespace core {
namespace capture_json { struct Json; }

constexpr std::size_t BoardPanelCaptureMaxBytes = 65536;
struct BoardPanelField {
    std::string control, label, raw, display;
    bool visible;
    BoardPanelField(const std::string &control, const std::string &label,
                    const std::string &raw, const std::string &display, bool visible = true)
        : control(control), label(label), raw(raw), display(display), visible(visible) {}
};

struct Tr5FirstEdits {
    std::map<std::string, std::string> fields; // Original QLineEdit object names.
    int checked = -1; // An override of -1 uses the checkbox recorded in the file.
};

struct BoardPanelResult {
    int error = 0;
    std::string board, panel, action, detail, dmiProduct;
    std::string vcore0Input, vcore1Input;
    Tr5FirstEdits firstEdits;
    int firstEnableReadback = -1;
    std::uint16_t pciVendor = 0;
    std::vector<BoardPanelField> fields;
};

BoardPanelResult decodeBoardPanelCapture(const std::string &json);
// Each edit starts from the device state recorded in the capture.
BoardPanelResult simulateBoardLoadlineEdit(const std::string &json, const std::string &vcore0, const std::string &vcore1);
BoardPanelResult simulateBoardFirstEdit(const std::string &json, const Tr5FirstEdits &edits);
void decodeW790BoardAction(const std::string &action, const capture_json::Json &inputs, BoardPanelResult &result);
void decodeW890BoardAction(const std::string &action, const capture_json::Json &inputs, BoardPanelResult &result);
void decodeTr5BoardAction(const std::string &action, const capture_json::Json &inputs, BoardPanelResult &result);
} }
