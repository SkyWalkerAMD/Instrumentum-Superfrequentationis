// SPDX-License-Identifier: GPL-2.0-only
#include "r4_trx50_a.h"
#include "board_panel.h"
#include "bounded_json.h"
#include <cassert>
#include <iostream>

using namespace octool::core;
using capture_json::Json;

namespace {
const char baseConfig[] = R"({
  "initial_page": 0,
  "pages": [
    {"page":0,"c0":4388,"c2":61166,"fd1":[0,0,0,0,20],"fd0":[0,0,0,0,40]},
    {"page":1,"c0":40960,"c2":21064,"fd1":[16,0,0,0,99],"fd0":[16,0,0,0,49]},
    {"page":2,"c0":4097,"c2":17185,"fd1":[0,0,0,0,25],"fd0":[0,0,0,0,125]}
  ]
})";

Json parse(const std::string &text) { return capture_json::Parser(text).parse(); }

const BoardPanelField &named(const BoardPanelResult &result, const char *label) {
    for (const auto &field : result.fields) if (field.label == label) return field;
    throw std::runtime_error(std::string("Missing test field ") + label);
}

unsigned rejectionMatrix() {
    const char *operations[] = {"step-page", "step-c0", "step-c2", "fd1-page", "fd0-page"};
    const char *clk1[] = {"500", "100", "400"}, *clk0[] = {"250", "200", "80"};
    unsigned cases = 0;
    for (bool present : {true, false}) {
        for (unsigned rejected = 0; rejected != 32; ++rejected) {
            auto config = parse(baseConfig);
            auto &list = config.members["reject_writes"] = parse("[]");
            for (unsigned i = 0; i < 5; ++i)
                if (rejected & (1u << i)) list.items.push_back(parse(std::string("\"") + operations[i] + "\""));
            Tr5ClockSimulation device(config);
            BoardPanelResult result;
            unsigned page = 0;
            if (present) {
                assert(device.appendFd1Stepsize(result));
                page = (rejected & 1) ? 0 : 2;
                const std::string expectedC0 = page == 2 ? "0x1281" : "0x13a4";
                const std::string oldC0 = page == 2 ? "0x1001" : "0x1124";
                const std::string oldC2 = page == 2 ? "0x4321" : "0xeeee";
                const auto &fields = result.fields;
                assert(fields.size() == 4 && fields[0].label == "step-page" &&
                       fields[1].label == "step-read-c0" && fields[2].label == "step-c0" &&
                       fields[3].label == "step-c2");
                assert(fields[1].display == oldC0 && fields[2].raw.find(expectedC0) != std::string::npos);
                assert(fields[2].display == ((rejected & 2) ? "Rejected by simulation, stored " + oldC0
                                                            : "Accepted by simulation, stored " + expectedC0));
                assert(fields[3].display == ((rejected & 4) ? "Rejected by simulation, stored " + oldC2
                                                            : "Accepted by simulation, stored 0x0060"));
            }
            assert(device.appendReadback(present, result) && result.detail.empty());
            assert(result.fields.size() == (present ? 8u : 4u));
            const auto start = result.fields.size() - 4;
            assert(result.fields[start].label == "fd1-page" && result.fields[start + 1].control == "d1_5" &&
                   result.fields[start + 2].label == "fd0-page" && result.fields[start + 3].control == "d1_6");
            if (!(rejected & 8)) page = 1;
            assert(named(result, "CLK1").display == clk1[page] && named(result, "CLK1").visible);
            if (!(rejected & 16)) page = 1;
            assert(named(result, "CLK0").display == clk0[page] && named(result, "CLK0").visible == present);
            ++cases;
        }
    }
    return cases;
}

unsigned pendingReadbacks() {
    unsigned cases = 0;
    for (bool present : {true, false}) {
        for (bool fd1 : {true, false}) {
            const char *phase = fd1 ? "fd1" : "fd0";
            const int regs[] = {0xe7, 0xe6, 0xe5, 0xe4, fd1 ? 0xf0 : 0xe0};
            const char *regNames[] = {"0xe7", "0xe6", "0xe5", "0xe4", fd1 ? "0xf0" : "0xe0"};
            for (unsigned count = 0; count < 5; ++count) {
                for (bool truncated : {true, false}) {
                    auto config = parse(baseConfig);
                    if (truncated) {
                        auto &bytes = config.members["pages"].items[1].members[phase].items;
                        bytes.resize(count);
                    } else {
                        config.members["wait"] = parse(std::string("{\"phase\":\"") + phase +
                                                       "\",\"reg\":" + std::to_string(regs[count]) + "}");
                    }
                    Tr5ClockSimulation device(config);
                    BoardPanelResult result;
                    if (present) assert(device.appendFd1Stepsize(result));
                    assert(!device.appendReadback(present, result));
                    assert(named(result, "CLK1").display == (fd1 ? "" : "100"));
                    assert(named(result, "CLK0").display.empty() && named(result, "CLK0").visible == present);
                    assert(result.fields.back().raw == std::string("D2 page=0x01 reg=") + regNames[count]);
                    if (fd1)
                        for (const auto &field : result.fields) assert(field.label != "fd0-page");
                    ++cases;
                }
            }
        }
    }
    auto config = parse(baseConfig);
    config.members["wait"] = parse(R"({"phase":"step","reg":192})");
    Tr5ClockSimulation device(config);
    BoardPanelResult result;
    assert(!device.appendFd1Stepsize(result));
    assert(result.fields.size() == 2 && result.fields.back().display == "Waiting for data" &&
           result.fields.back().raw == "D2 page=0x02 reg=0xc0");
    ++cases;
    for (const auto &word : {"[]", "[1]", "[1,16]"}) {
        config = parse(baseConfig);
        config.members["pages"].items[2].members["c0"] = parse(word);
        Tr5ClockSimulation split(config);
        BoardPanelResult splitResult;
        const auto bytes = config.at("pages").items[2].at("c0").items.size();
        assert(split.appendFd1Stepsize(splitResult) == (bytes == 2));
        if (bytes == 2) {
            assert(named(splitResult, "step-read-c0").display == "0x1001");
            assert(named(splitResult, "step-c0").display == "Accepted by simulation, stored 0x1281");
        } else {
            assert(splitResult.fields.size() == 2 && splitResult.fields.back().display == "Waiting for data");
            assert((splitResult.fields.back().raw.find("low=0x01") != std::string::npos) == (bytes == 1));
        }
        ++cases;
    }
    return cases;
}

unsigned completionAndPriorText() {
    struct StatusCase {
        unsigned busy, ready, commands, delays;
        const char *display;
    };
    const StatusCase sequences[] = {
        {0, 0, 1, 0, "Waiting for data"}, {1, 0, 1, 1, "Waiting for data"},
        {0, 1, 1, 0, "Completion bit set"}, {49, 1, 1, 49, "Completion bit set"},
        {50, 1, 2, 50, "Waiting for data"}, {50, 2, 2, 50, "Completion bit set"},
        {51, 1, 1, 51, "Completion bit set"}, {52, 0, 1, 51, "Reading data with completion bit clear"}
    };
    unsigned cases = 0;
    const auto prior = parse(R"({"d1_5":"111.25","d1_6":"222.50"})");
    for (const auto &test : sequences) {
        auto config = parse(baseConfig);
        config.members["prior_display"] = prior;
        auto &statuses = config.members["c0_statuses"] = parse("[]");
        statuses.items.assign(test.busy, parse("0"));
        statuses.items.insert(statuses.items.end(), test.ready, parse("128"));
        Tr5ClockSimulation device(config);
        BoardPanelResult result;
        const bool completed = device.appendFd1Stepsize(result);
        const auto &status = named(result, "step-c0-completion");
        assert(status.display == test.display);
        assert(status.raw == "commands=" + std::to_string(test.commands) + " delays_100us=" +
                             std::to_string(test.delays));
        assert(completed == (status.display != "Waiting for data"));
        if (completed) {
            assert(named(result, "step-c0").display == "Accepted by simulation, stored 0x1281");
            assert(device.appendReadback(true, result));
            assert(named(result, "CLK1").display == "100" && named(result, "CLK0").display == "200");
        } else {
            assert(named(result, "CLK1").display == "111.25" && named(result, "CLK0").display == "222.50");
        }
        ++cases;
    }
    for (int phase = 0; phase < 3; ++phase) {
        auto config = parse(baseConfig);
        config.members["prior_display"] = prior;
        if (phase == 0) config.members["pages"].items[2].members["c0"] = parse("[1]");
        else config.members["pages"].items[1].members[phase == 1 ? "fd1" : "fd0"].items.clear();
        Tr5ClockSimulation device(config);
        BoardPanelResult result;
        if (phase == 0) assert(!device.appendFd1Stepsize(result));
        else assert(!device.appendReadback(false, result));
        assert(named(result, "CLK1").display == (phase == 2 ? "100" : "111.25"));
        assert(named(result, "CLK0").display == "222.50" && named(result, "CLK0").visible == (phase == 0));
        ++cases;
    }
    return cases;
}

void expectInvalid(const Json &config) {
    try {
        BoardPanelResult result;
        Tr5ClockSimulation device(config);
        device.appendFd1Stepsize(result);
        device.appendReadback(true, result);
    } catch (const std::invalid_argument &) {
        return;
    }
    throw std::runtime_error("Invalid clock fixture accepted");
}

unsigned invalidCaptures() {
    auto config = parse(baseConfig);
    for (const auto &wait : {R"({"phase":"step","reg":194})", R"({"phase":"fd0","reg":240})",
                              R"({"phase":"fd1","reg":224})", R"({"phase":"clk","reg":231})"}) {
        config.members["wait"] = parse(wait);
        expectInvalid(config);
    }
    config.members.erase("wait");
    for (const auto &reject : {R"(["step-c0","step-c0"])", R"(["step-c1"])", "false"}) {
        config.members["reject_writes"] = parse(reject);
        expectInvalid(config);
    }
    config.members.erase("reject_writes");
    for (const auto &bad : {"[0,0,0,0,0,0]", "[256]", "[-1]", "[0.1]"}) {
        config.members["pages"].items[0].members["fd1"] = parse(bad);
        expectInvalid(config);
    }
    config = parse(baseConfig);
    config.members["pages"].items[1].members["page"] = parse("0");
    expectInvalid(config);
    config = parse(baseConfig);
    config.members["pages"].items.pop_back(); // page 2 is selected and read
    expectInvalid(config);
    config = parse(baseConfig);
    for (const auto &bad : {"[0,0,0]", "[256]", "[-1]"}) {
        config.members["pages"].items[2].members["c0"] = parse(bad);
        expectInvalid(config);
    }
    config = parse(baseConfig);
    config.members["c0_statuses"] = parse("[256]");
    expectInvalid(config);
    config.members.erase("c0_statuses");
    for (const auto &bad : {R"({"d1_5":25})", R"({"d1_1":"1"})"}) {
        config.members["prior_display"] = parse(bad);
        expectInvalid(config);
    }
    return 19;
}
}

int main() {
    const unsigned writes = rejectionMatrix();
    const unsigned waits = pendingReadbacks();
    const unsigned completion = completionAndPriorText();
    const unsigned invalid = invalidCaptures();
    std::cout << "TR5 constructor clock simulation: " << writes << " write masks, "
              << waits << " pending or split reads, " << completion << " completion / prior text cases, "
              << invalid << " invalid captures\n";
}
