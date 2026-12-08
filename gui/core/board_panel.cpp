// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "board_tr5.h"
#include "bounded_json.h"
#include "r4_w790_a.h"
#include "r4_w790_b.h"
#include "r4_w890_b.h"
#include "r4_wrx90_a.h"
#include "r4_wrx90_b.h"
#include "tr5_first_apply.h"
#include "tr5_loadline.h"
#include <cerrno>

namespace octool { namespace core {
namespace {
BoardPanelResult decodeCapture(const std::string &json, const std::array<std::string, 2> *loadline,
                               const Tr5FirstEdits *first, const std::map<std::string,std::string> *w790Edits = nullptr,
                               const std::string &w790Action = {}) {
    using namespace capture_json;
    BoardPanelResult result;
    try {
        const auto root = Parser(json, BoardPanelCaptureMaxBytes).parse();
        check(uint(root.at("schema"), 1) == 1, "Unsupported board capture schema");
        const auto &board = root.at("board");
        const auto &action = root.at("action");
        const auto &inputs = root.at("inputs");
        check(board.kind == Json::String && action.kind == Json::String && inputs.kind == Json::Object,
              "Expected board and action names and an inputs object");
        result.board = board.text;
        result.action = action.text;
        if (loadline)
            check((result.board == "wrx90e" || result.board == "trx50") &&
                  (result.action == "loadline-refresh" || result.action == "loadline-apply"),
                  "Editing requires a TR5 load-line capture");
        if (first)
            check((result.board == "wrx90e" || result.board == "trx50") && result.action == "first-apply",
                  "Editing the first Apply requires a TR5 first-apply capture");
        if (w790Edits)
            check(result.board == "w790" && result.action == w790Action &&
                  (w790Action == "faon-ehv-loadline-apply" || w790Action == "faon-ehv-ocp-apply" ||
                   w790Action == "rails-apply"), "W790 edits require the corresponding Apply capture");
        result.pciVendor = static_cast<std::uint16_t>(uint(root.at("pci_vendor"), 65535));
        const bool amd = result.pciVendor == 0x1022 || result.pciVendor == 0x1002;
        if (result.board == "w790" || result.board == "w890") {
            const auto &gnr = root.at("gnr_sp");
            check(!amd && gnr.kind == Json::Boolean && (gnr.text == "true") == (result.board == "w890"),
                  "Board disagrees with the original PCI vendor / Granite Rapids selector");
            if (result.board == "w790") {
                if (result.action == "faon-ehv-ocp-apply" || result.action == "faon-ehv-ocp-refresh")
                    result.w790PanelEdits = decodeW790OcpAction(result.action, inputs, result, w790Edits);
                else if (result.action == "rails-apply")
                    result.w790PanelEdits = decodeW790RailsApply(inputs, result, w790Edits);
                else decodeW790BoardAction(result.action, inputs, result, w790Edits);
            } else if (result.action == "vrm-address-probe") decodeW890AddressProbe(inputs, result);
            else decodeW890BoardAction(result.action, inputs, result);
        } else {
            check(result.board == "wrx90e" || result.board == "trx50", "Unsupported board capture");
            const auto &dmi = root.at("dmi_product");
            check(dmi.kind == Json::String, "Expected DMI product string");
            result.dmiProduct = dmi.text;
            const auto expected = result.board == "wrx90e" ? Tr5Board::Wrx90e : Tr5Board::Trx50;
            check(matchTr5Board(result.pciVendor, result.dmiProduct) == expected,
                  "Board disagrees with the original PCI vendor / DMI selector");
            if (first) decodeTr5FirstApply(inputs, result, first);
            else if (loadline) decodeTr5LoadlineAction(result.action, inputs, result, loadline);
            else if (result.action == "constructor-probes" || result.action == "clocks-init-refresh")
                decodeTr5ConstructorProbes(inputs, result);
            else decodeTr5BoardAction(result.action, inputs, result);
        }
        if (!result.error && inputs.has("tmc_firmware_1405"))
            decodeWrx90TmcFirmware1405(inputs, result);
    } catch (const std::invalid_argument &e) {
        result.error = -EINVAL;
        result.detail = e.what();
    }
    if (result.error) {
        result.fields.clear();
        result.vcore0Input.clear();
        result.vcore1Input.clear();
        result.w790LoadlineEdits.clear();
        result.w790PanelEdits.clear();
        result.firstEdits = {};
        result.firstEnableReadback = -1;
        result.tmcState = {};
    }
    return result;
}
}

const std::vector<W790EditControl> &w790EditControls() {
    static const std::vector<W790EditControl> controls{
        {"faon-ehv-loadline-apply", "lineEdit_20", "FAON LL", "--faon-ll"},
        {"faon-ehv-loadline-apply", "lineEdit_21", "EHV LL", "--ehv-ll"},
        {"faon-ehv-ocp-apply", "lineEdit_22", "FAON OCP", "--faon-ocp"},
        {"faon-ehv-ocp-apply", "lineEdit_23", "EHV OCP", "--ehv-ocp"},
        {"rails-apply", "lineEdit_6", "PCH_V082", "--pch-v082"},
        {"rails-apply", "lineEdit_7", "PCH_V105", "--pch-v105"},
        {"rails-apply", "lineEdit_8", "VNN Main", "--vnn-main"},
    };
    return controls;
}

BoardPanelResult decodeBoardPanelCapture(const std::string &json) { return decodeCapture(json, nullptr, nullptr); }

BoardPanelResult simulateBoardLoadlineEdit(const std::string &json, const std::string &vcore0, const std::string &vcore1) {
    const std::array<std::string, 2> edits{{vcore0, vcore1}};
    return decodeCapture(json, &edits, nullptr);
}

BoardPanelResult simulateBoardFirstEdit(const std::string &json, const Tr5FirstEdits &edits) {
    return decodeCapture(json, nullptr, &edits);
}

BoardPanelResult simulateW790LoadlineEdit(const std::string &json, const std::map<std::string,std::string> &edits) {
    return simulateW790PanelEdit(json, "faon-ehv-loadline-apply", edits);
}

BoardPanelResult simulateW790PanelEdit(const std::string &json, const std::string &action,
                                       const std::map<std::string,std::string> &edits) {
    return decodeCapture(json, nullptr, nullptr, &edits, action);
}
} }
