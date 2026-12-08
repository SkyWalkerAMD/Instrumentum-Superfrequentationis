// SPDX-License-Identifier: GPL-2.0-only
#include "r7_w790_d.h"
#include "board_qt_number.h"
#include "bounded_json.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <initializer_list>
#include <limits>
#include <locale>
#include <sstream>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;

const char *const channels[] = {"CLK1", "CLK0"};
const char *const controls[] = {"d1_5", "d1_6"};

void keys(const Json &object, std::initializer_list<const char *> allowed) {
    check(object.kind == Json::Object, "Expected a W790 BCLK object");
    for (const auto &entry : object.members)
        check(std::find(allowed.begin(), allowed.end(), entry.first) != allowed.end(),
              "Unknown W790 BCLK capture member");
}

std::string exact(double value) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setprecision(std::numeric_limits<double>::max_digits10) << value;
    return out.str();
}

struct Reading {
    bool present;
    double mhz;
};

Reading readDivider(const Json &reply) {
    if (reply.kind == Json::Null) return {false, 0};
    check(reply.kind == Json::Array && reply.items.size() == 5,
          "A W790 clock requires five captured bytes or null for a missing reply");
    std::uint32_t fraction = 0;
    for (std::size_t i = 0; i < 4; ++i)
        fraction = (fraction << 8) | capture_json::uint(reply.items[i], 255);
    const unsigned whole = capture_json::uint(reply.items[4], 255);
    // E7..E4 form a 32-bit word scaled by 2^-28. Each helper has its own
    // complete snapshot, even when the other helper has not returned.
    const long double divisor = whole + std::ldexp(static_cast<long double>(fraction), -28);
    const double value = divisor == 0 ? std::numeric_limits<double>::infinity()
                                      : static_cast<double>(10000.0L / divisor);
    return {true, value};
}

double normalMHz(double value) {
    // The original evidence uses ordinary values. This bounds the number of
    // simulated steps independently of what a physical oscillator may support.
    check(value >= 98.0 && value <= 102.0, "W790 BCLK Apply simulation covers 98 through 102 MHz");
    return value;
}

std::array<std::string, 2> formValues(const Json &inputs, bool apply,
                                      const std::map<std::string, std::string> *overrides) {
    std::array<std::string, 2> form{{"Not captured", "Not captured"}};
    if (apply || inputs.has("edits")) {
        const auto &edits = inputs.at("edits");
        keys(edits, {"d1_5", "d1_6"});
        for (std::size_t i = 0; i < form.size(); ++i) {
            const auto &value = edits.at(controls[i]);
            check(value.kind == Json::String, "Expected text for each W790 clock edit");
            form[i] = value.text;
        }
    }
    if (overrides) {
        check(apply, "Only a W790 BCLK Apply capture accepts edits");
        for (const auto &item : *overrides) {
            check(item.first == controls[0] || item.first == controls[1], "Unknown W790 BCLK edit");
            check(item.second.size() <= BoardPanelCaptureMaxBytes, "W790 BCLK edit exceeds the capture limit");
            form[item.first == controls[0] ? 0u : 1u] = item.second;
        }
    }
    return form;
}

struct Trace {
    BoardPanelResult &result;
    bool enabled;
    void add(const char *event, const std::string &a = {}, const std::string &b = {}) {
        if (enabled) result.fields.emplace_back("bclk_event", event, a, b);
    }
};

struct Requests {
    unsigned count = 0, delays = 0;
    std::string arguments;
    void add(const char *name, double mhz, Trace &trace) {
        const auto value = exact(mhz);
        if (count++) arguments += ", ";
        arguments += value;
        trace.add("request_mhz", name, value);
    }
};

void requestFrequency(std::size_t lane, double current, double target, Requests &requests, Trace &trace) {
    const bool first = lane == 0;
    // legacy_quirk w790_board_bclk_clk0_equal_and_falling_single_request.
    if (first && current == target) return;
    const bool rising = current < target;
    const double step = rising ? 0.1 : -0.1;
    while (rising ? current < target : first && current > target) {
        requests.add(channels[lane], current, trace);
        trace.add("delay_us", "10000");
        ++requests.delays;
        // The slot compares the accumulated binary64 sum to the parsed target.
        // Rounding to tenths here would drop the last intermediate request.
        current += step;
    }
    requests.add(channels[lane], target, trace);
}
}

void decodeR7W790D(const Json &inputs, BoardPanelResult &result,
                   const std::map<std::string, std::string> *overrides) {
    const bool apply = result.action == "mb-bclk-apply";
    check(result.board == "w790" && (apply || result.action == "mb-bclk-refresh"),
          "Expected a W790 motherboard BCLK action");
    keys(inputs, {"source_build", "fd1", "fd0", "edits", "include_trace"});
    const auto &build = inputs.at("source_build");
    check(capture_json::equals(build, Json::String, "linux-1506") ||
          capture_json::equals(build, Json::String, "windows-1506"), "Unknown W790 BCLK source build");
    if (inputs.has("include_trace"))
        check(inputs.at("include_trace").kind == Json::Boolean, "Expected a Boolean W790 BCLK trace switch");

    const std::array<Reading, 2> readings{{readDivider(inputs.at("fd1")), readDivider(inputs.at("fd0"))}};
    auto form = formValues(inputs, apply, overrides);
    const bool complete = readings[0].present && readings[1].present;
    const double firstTarget = apply ? normalMHz(boardQtToDouble(form[0])) : 0;
    double secondTarget = 0;
    if (apply && complete) {
        normalMHz(readings[0].mhz);
        if (!form[1].empty()) {
            normalMHz(readings[1].mhz);
            secondTarget = normalMHz(boardQtToDouble(form[1]));
        }
    }

    result.panel = "w790_mb";
    Trace trace{result, inputs.has("include_trace") && inputs.at("include_trace").text == "true"};
    trace.add(apply ? "apply" : "refresh");
    if (apply) {
        trace.add("text", controls[0], form[0]);
        trace.add("parse_mhz", controls[0], exact(firstTarget));
    }
    std::array<bool, 2> published{{false, false}};
    const char *endpoint = apply ? "pushButton_7" : "d1_6";
    for (std::size_t i = 0; i < readings.size(); ++i) {
        if (!readings[i].present) {
            endpoint = channels[i];
            trace.add("await_capture", endpoint);
            break;
        }
        const auto value = exact(readings[i].mhz);
        trace.add("read_mhz", channels[i], value);
        if (!apply) {
            form[i] = boardQtNumber(readings[i].mhz);
            published[i] = true;
            trace.add("format_g6", value, form[i]);
            trace.add("publish", controls[i], form[i]);
        }
    }
    if (apply) {
        std::array<Requests, 2> requests;
        if (complete) {
            requestFrequency(0, readings[0].mhz, firstTarget, requests[0], trace);
            trace.add("text", controls[1], form[1]);
            if (!form[1].empty()) {
                trace.add("text", controls[1], form[1]);
                trace.add("parse_mhz", controls[1], exact(secondTarget));
                requestFrequency(1, readings[1].mhz, secondTarget, requests[1], trace);
            }
        }
        for (std::size_t i = 0; i < requests.size(); ++i) {
            result.panelTextEdits.emplace_back(controls[i], channels[i], form[i]);
            result.fields.emplace_back(i == 0 ? "clk1_requests" : "clk0_requests",
                                       std::string(channels[i]) + " simulated requests (MHz)",
                                       requests[i].arguments, std::to_string(requests[i].count));
        }
        const unsigned delays = requests[0].delays + requests[1].delays;
        result.fields.emplace_back("bclk_delay_us", "Requested delay (us)",
                                   std::to_string(delays) + " x 10000 us", std::to_string(delays * 10000u));
        result.fields.emplace_back("pushButton_7", "Apply BCLK", "Qt method 3", complete ? "Returned" : "Awaiting capture");
    }
    for (std::size_t i = 0; i < form.size(); ++i) {
        const std::string source = published[i] ? exact(readings[i].mhz) : "Previous edit";
        result.fields.emplace_back(controls[i], channels[i], source, form[i]);
    }
    result.fields.emplace_back("capture_state", "Capture state", endpoint, complete ? "returned" : "awaiting_capture");
}
} }
