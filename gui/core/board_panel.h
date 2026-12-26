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
    int readTmcGrid = -1; // An independent EC grid read after the button and refresh have returned.
};

struct Tr5TmcState {
    bool available = false, requested = false;
    bool highAccepted = false, lowAccepted = false;
    std::uint16_t initialWord = 0, requestedWord = 0, storedWord = 0;
    bool gridRead = false;
    int gridWaitAt = -1;
    std::string gridHighText, gridLowText;
};

struct W790EditControl {
    const char *action, *control, *label, *option;
};
const std::vector<W790EditControl> &w790EditControls();

struct BoardPanelTextEdit {
    std::string control, label, value;
    // Qt serializes a combo selection as an index. A negative maximum denotes a text edit.
    int maximumIndex, minimumIndex;
    BoardPanelTextEdit(const std::string &control, const std::string &label,
                       const std::string &value, int maximumIndex = -1, int minimumIndex = -1)
        : control(control), label(label), value(value), maximumIndex(maximumIndex), minimumIndex(minimumIndex) {}
};

struct BoardPanelResult {
    int error = 0;
    std::string board, panel, action, detail, dmiProduct;
    std::string vcore0Input, vcore1Input;
    std::map<std::string, std::string> w790LoadlineEdits;
    std::map<std::string, std::string> w790PanelEdits;
    int w890McRow = -1;
    std::map<std::string, std::string> w890McEdits;
    std::vector<BoardPanelTextEdit> panelTextEdits;
    const std::map<std::string, std::string> &w790EditValues() const {
        return action == "faon-ehv-loadline-apply" ? w790LoadlineEdits : w790PanelEdits;
    }
    Tr5FirstEdits firstEdits;
    Tr5TmcState tmcState;
    int firstEnableReadback = -1;
    std::uint16_t pciVendor = 0;
    std::vector<BoardPanelField> fields;
};

BoardPanelResult decodeBoardPanelCapture(const std::string &json);
// Each edit starts from the device state recorded in the capture.
BoardPanelResult simulateBoardLoadlineEdit(const std::string &json, const std::string &vcore0, const std::string &vcore1);
BoardPanelResult simulateW790LoadlineEdit(const std::string &json, const std::map<std::string, std::string> &edits);
BoardPanelResult simulateW790PanelEdit(const std::string &json, const std::string &action,
                                       const std::map<std::string, std::string> &edits);
BoardPanelResult simulateBoardPanelEdit(const std::string &json, const std::map<std::string, std::string> &edits);
BoardPanelResult simulateBoardFirstEdit(const std::string &json, const Tr5FirstEdits &edits);
void decodeW790BoardAction(const std::string &action, const capture_json::Json &inputs, BoardPanelResult &result,
                          const std::map<std::string, std::string> *edits = nullptr);
void decodeW890BoardAction(const std::string &action, const capture_json::Json &inputs, BoardPanelResult &result);
void decodeTr5BoardAction(const std::string &action, const capture_json::Json &inputs, BoardPanelResult &result);
} }
