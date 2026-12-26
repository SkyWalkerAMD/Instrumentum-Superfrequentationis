// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "board_clock_generator.h"
#include <map>
#include <set>

namespace octool { namespace core {

// Stateful D2 fixture for the common tr5_mb2 constructor and the clock
// prefix of its refresh. The two channels issue independent reads.
class Tr5ClockSimulation {
public:
    explicit Tr5ClockSimulation(const capture_json::Json &config);
    bool appendFd1Stepsize(BoardPanelResult &result);
    bool appendReadback(bool d2Present, BoardPanelResult &result);

private:
    struct Page {
        unsigned c0, c0Bytes, c2;
        ClockGeneratorFixture readings;
    };
    std::map<unsigned, Page> pages_;
    std::set<std::string> rejected_;
    std::map<std::string, std::string> priorDisplay_;
    std::vector<unsigned> c0Statuses_;
    bool capturedC0Statuses_ = false;
    unsigned page_;
    std::string waitPhase_;
    int waitReg_ = -1;

    Page &currentPage();
    bool pollC0(BoardPanelResult &result) const;
    void retainClocks(bool fd1Pending, bool d2Present, BoardPanelResult &result) const;
    void selectPage(unsigned target, const char *operation, BoardPanelResult &result);
    void writeWord(unsigned reg, unsigned value, unsigned &stored, const char *operation,
                   BoardPanelResult &result);
};
} }
