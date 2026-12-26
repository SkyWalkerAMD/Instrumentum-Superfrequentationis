// SPDX-License-Identifier: GPL-2.0-only
#include "commands.h"
#include <iostream>
#include <sstream>
#include <stdexcept>

// Batch the same offline command entry points as octool-cli in a single process.
// Each line is command<TAB>file, optionally followed by <TAB>control=value.
int main() {
    bool backendRequested = false;
    const auto rejectBackend = [&backendRequested]() -> std::unique_ptr<octool::core::HardwareBackend> {
        backendRequested = true;
        throw std::logic_error("An offline command requested a hardware backend");
    };
    for (std::string request; std::getline(std::cin, request);) {
        std::istringstream parts(request);
        std::string command, path, edit;
        if (!std::getline(parts, command, '\t') || !std::getline(parts, path, '\t') || path.empty() ||
            (command != "board-panel-decode" && command != "intel-memory-decode")) return 1;
        std::vector<std::string> args{command, "--file", path};
        if (std::getline(parts, edit)) {
            if (command != "board-panel-decode" || edit.empty() || edit.find('\t') != std::string::npos) return 1;
            args.push_back("--panel-edit");
            args.push_back(edit);
        }
        std::ostringstream output;
        const int code = octool::cli::run(args, output, rejectBackend);
        if (backendRequested) return 1;
        std::cout << code << '\t' << output.str();
    }
    return std::cin.eof() && std::cout ? 0 : 1;
}
