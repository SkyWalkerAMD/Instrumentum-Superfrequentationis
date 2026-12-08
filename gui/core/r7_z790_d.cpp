// SPDX-License-Identifier: GPL-2.0-only
#include "r7_z790_d.h"
#include "bounded_json.h"
#include "intel_oc.h"

#include <algorithm>
#include <initializer_list>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
const unsigned MaxPoints = 15;

void keys(const Json &value, std::initializer_list<const char *> names) {
    check(value.kind == Json::Object, "Expected a VF Points capture object");
    for (const auto &member : value.members)
        check(std::find(names.begin(), names.end(), member.first) != names.end(), "Unknown VF Points capture member");
}

const Json *member(const Json &value, const char *name) {
    const auto it = value.members.find(name);
    return it == value.members.end() ? nullptr : &it->second;
}

struct Point {
    std::string raw;
    unsigned ratio;
    int millivolts;
};

struct Sweep {
    std::vector<Point> points;
    unsigned returned = 0, reads = 0;
    bool typedCount = false;
    std::string state = "complete", waiting;
};

void waitFor(Sweep &sweep, std::size_t point, bool afterReady, const Json *fault) {
    sweep.state = fault ? fault->text : "awaiting_capture";
    sweep.waiting = "point " + std::to_string(point) + (afterReady ? " post-ready reply" : " ready reply");
}

Point decodePoint(const Json &sample, unsigned word, bool afterReady) {
    // The fixed originals were exercised across this range of signed 1/1024 V steps.
    const double mv = intelOcOffsetMillivolts(word);
    check(mv >= -125.0 && mv <= 125.0, "VF Points capture offset exceeds the verified range");
    int integerMv = static_cast<int>(mv);
    // ELF ring and both PE lists use the sign of the truncated quotient. Thus -1 step becomes +1mv.
    if (afterReady && mv != integerMv) integerMv += integerMv < 0 ? -1 : 1;
    return {sample.text, word & 255u, integerMv};
}

Sweep readSweep(const Json *value, bool afterReady, bool menuProbe = false) {
    Sweep sweep;
    if (!value) {
        waitFor(sweep, 1, false, nullptr);
        return sweep;
    }
    if (menuProbe && value->has("returned_rows")) {
        // The menu branches on a returned vector's size. A recorded count contains no response samples.
        keys(*value, {"returned_rows"});
        sweep.returned = capture_json::uint(value->at("returned_rows"), MaxPoints);
        sweep.typedCount = true;
        return sweep;
    }
    keys(*value, {"points"});
    const auto &points = value->at("points");
    check(points.kind == Json::Array && points.items.size() <= MaxPoints, "Expected at most 15 sequential VF Points observations");
    for (std::size_t i = 0; i < points.items.size(); ++i) {
        const auto &point = points.items[i];
        keys(point, {"busy", "ready", "after_ready", "fault"});
        if (point.has("busy")) sweep.reads += capture_json::uint(point.at("busy"), 64);
        const auto *ready = member(point, "ready");
        const auto *later = member(point, "after_ready");
        const auto *fault = member(point, "fault");
        check(!later || (ready && afterReady), "Unexpected VF Points post-ready reply");
        check(!fault || capture_json::equals(*fault, Json::String, "denied") ||
              capture_json::equals(*fault, Json::String, "timeout"), "Unknown VF Points capture fault");
        unsigned word = 0;
        if (ready) { word = capture_json::word(*ready); ++sweep.reads; }
        if (later) { word = capture_json::word(*later); ++sweep.reads; }
        if (!ready || (afterReady && !later)) {
            check(i + 1 == points.items.size(), "VF Points observations follow an unfinished point");
            waitFor(sweep, i + 1, ready != nullptr, fault);
            return sweep;
        }
        check(!fault, "A completed VF Points observation also records a failure");
        sweep.points.push_back(decodePoint(later ? *later : *ready, word, afterReady));
    }
    if (points.items.size() < MaxPoints) waitFor(sweep, points.items.size() + 1, false, nullptr);
    else sweep.returned = MaxPoints;
    return sweep;
}

struct DomainCapture {
    Sweep menu, constructor, list;
};

DomainCapture readDomain(const Json &domain, bool pe, bool ring) {
    keys(domain, {"menu", "constructor", "list"});
    check(!domain.has("constructor") || (pe && !ring), "Only the Windows core constructor takes another scan");
    const bool afterReady = pe || ring;
    DomainCapture capture;
    capture.menu = readSweep(member(domain, "menu"), afterReady, true);
    check(!capture.menu.typedCount || capture.menu.returned || (!domain.has("constructor") && !domain.has("list")),
          "Captured scans follow a closed VF Points domain");
    if (pe && !ring) capture.constructor = readSweep(member(domain, "constructor"), afterReady);
    capture.list = readSweep(member(domain, "list"), afterReady);
    return capture;
}

void count(BoardPanelResult &out, const std::string &key, const char *label, std::size_t number) {
    const auto text = std::to_string(number);
    out.fields.emplace_back(key, label, text, text, false);
}

bool acquired(BoardPanelResult &out, const std::string &prefix, const Sweep &sweep) {
    if (!sweep.typedCount) count(out, prefix + ".reads", "Captured replies consumed", sweep.reads);
    if (sweep.state == "complete") {
        count(out, prefix + ".rows", "Rows returned by scan", sweep.returned);
        return true;
    }
    out.detail = prefix + " " + sweep.waiting;
    out.fields.emplace_back("capture_state", "Capture state", out.detail, sweep.state);
    return false;
}

const char *domainLabel(const std::string &domain) {
    return domain == "core" ? "Core Domain" : "Ring Domain";
}

const char *windowClass(const std::string &domain) {
    return domain == "core" ? "vfpoints" : "vfpoints_ring";
}

void publish(BoardPanelResult &out, const std::string &domain, const Sweep &list, bool staysVisible) {
    for (std::size_t i = 0; i < list.points.size(); ++i) {
        const auto &point = list.points[i];
        const std::string ordinal = std::to_string(i + 1);
        const std::string name = "VF Point " + ordinal;
        out.fields.emplace_back(domain + ".listWidget." + ordinal, std::string(domainLabel(domain)) + " / " + name, point.raw,
            name + " : " + std::to_string(point.ratio * 100u) + "MHz : " + std::to_string(point.millivolts) + "mv", staysVisible);
    }
    out.fields.emplace_back(domain + (staysVisible ? ".selected_row" : ".published_selection"),
                            std::string(domainLabel(domain)) + " selected row", "0", "0", staysVisible);
}

bool showFromMenu(BoardPanelResult &out, const std::string &domain, const DomainCapture &capture, bool pe) {
    if (!acquired(out, domain + ".menu", capture.menu)) return false;
    if (!capture.menu.returned) return true;
    out.fields.emplace_back(domain + ".title", domainLabel(domain), windowClass(domain), "VF Points");
    if (domain == "ring") out.fields.emplace_back("ring.domain_selector", "Ring domain selector", "hidden", "hidden", false);
    if (pe && domain == "core" && !acquired(out, "core.constructor", capture.constructor)) return false;
    count(out, domain + ".show_me.1", "Rows on entry to list publisher", 0);
    if (!acquired(out, domain + ".list", capture.list)) return false;
    publish(out, domain, capture.list, true);
    out.fields.emplace_back(domain + ".window", "Shown window", windowClass(domain), domainLabel(domain), false);
    return true;
}

bool refresh(BoardPanelResult &out, const std::string &domain, unsigned previous, const Sweep &list) {
    count(out, domain + ".show_me.1", "Rows on first Refresh call", previous);
    if (previous) {
        count(out, domain + ".cleared_rows", "Removed first rows", previous);
        count(out, domain + ".show_me.2", "Rows on second Refresh call", 0);
    }
    if (!acquired(out, domain + ".list", list)) return false;
    publish(out, domain, list, previous != 0);
    if (!previous) {
        // Starting empty reverses the two passes: append/select, then remove the populated list.
        count(out, domain + ".show_me.2", "Rows on second Refresh call", list.returned);
        count(out, domain + ".cleared_rows", "Removed first rows", list.returned);
        out.fields.emplace_back(domain + ".selected_row", std::string(domainLabel(domain)) + " selected row", "-1", "No selection");
    }
    return true;
}
}

void decodeR7Z790D(const Json &in, BoardPanelResult &out, const std::map<std::string, std::string> *overrides) {
    check(out.board == "z790" && out.pciVendor == 0x8086 && capture_json::uint(in.at("pci_device"), UINT16_MAX) == 0xa700 &&
          capture_json::equals(in.at("cpu"), Json::String, "intel-06_b7"), "Expected a captured Intel 06_B7 / 8086:A700 client");
    check(!overrides || overrides->empty(), "VF Points list and Refresh are read-only");
    const auto &build = in.at("source_build");
    const bool pe = capture_json::equals(build, Json::String, "windows-1506");
    check(pe || capture_json::equals(build, Json::String, "linux-1506"), "Unknown VF Points source build");
    if (out.action == "vf-points-list") {
        keys(in, {"cpu", "pci_device", "source_build", "core", "ring"});
        const auto core = readDomain(in.at("core"), pe, false);
        const auto ring = readDomain(in.at("ring"), pe, true);
        out.panel = "VF Points";
        if (!showFromMenu(out, "core", core, pe) || !showFromMenu(out, "ring", ring, pe)) return;
    } else {
        check(out.action == "vf-points-refresh", "Unknown VF Points action");
        keys(in, {"cpu", "pci_device", "source_build", "domain", "previous_rows", "list"});
        const auto &name = in.at("domain");
        const bool ring = capture_json::equals(name, Json::String, "ring");
        check(ring || capture_json::equals(name, Json::String, "core"), "Unknown VF Points domain");
        const unsigned previous = capture_json::uint(in.at("previous_rows"), MaxPoints);
        const auto list = readSweep(member(in, "list"), pe || ring);
        out.panel = windowClass(name.text);
        if (!refresh(out, name.text, previous, list)) return;
    }
    out.detail = out.action == "vf-points-list" ? "VF Points" : "Refresh";
    out.fields.emplace_back("capture_state", "Capture state", out.detail, "complete");
}
} }
