// SPDX-License-Identifier: GPL-2.0-only
#include "intel_memory_fixture.h"
#include <algorithm>
#include <cassert>
#include <iomanip>
#include <iostream>
#include <sstream>

using namespace octool::core;
using intel_memory_fixture::Device;
namespace {
struct Borrowed : HardwareBackend {
    Device &d;
    explicit Borrowed(Device &device) : d(device) {}
    Reply execute(const Request &r) override { return d.execute(r); }
    CpuIdReply cpuid(unsigned c, std::uint32_t l, std::uint32_t s) override { return d.cpuid(c,l,s); }
    Backend backend(Space s) const override { return d.backend(s); }
};
IntelMemorySnapshot read(Device &d, const std::atomic<bool> *cancelled = nullptr) {
    HardwareService service(std::unique_ptr<HardwareBackend>(new Borrowed(d)));
    IntelMemoryTarget t; t.cpu = d.expectedCpu; t.controller = d.controller; t.channel = d.channel;
    IntelMemorySnapshot out;
    const int error = service.transaction([&](HardwareSession &s) { out = readIntelMemory(s,t); return out.error; },10000,cancelled);
    if (error) out.error = error;
    return out;
}
void golden() {
    for (unsigned type = 0; type < 2; ++type) {
        const auto s = decodeIntelMemory(IntelMemoryTarget{},intel_memory_fixture::registers(type));
        assert(s.valid && !s.error && s.version == 6 && s.values.size() == 83 && s.rankMask == 3 && s.dramType == type);
        assert(s.gear2 && !s.gear4 && s.commandStretch == 1 && s.nTo1 == 3);
        for (unsigned i = 0; i < 43; ++i) {
            const bool unused = ((i == 7 || i == 39 || i == 42) && type == 1) || (i == 11 && type == 0);
            assert(s.values[i].error == (unused ? -ENOTSUP : i == 32 || i == 33 ? -ENODEV : 0));
            assert(s.values[i].encoded == intel_memory_fixture::expected(i));
        }
    }
}
void routing() {
    for (unsigned mc = 0; mc < 2; ++mc) for (unsigned channel = 0; channel < 2; ++channel) {
        IntelMemoryTarget t; t.controller = mc; t.channel = channel;
        assert(intelMemoryOffset(t,0xd800) == 0xd800+mc*0x10000);
        assert(intelMemoryOffset(t,0xd80c) == 0xd80c+mc*0x10000+channel*4);
        assert(intelMemoryOffset(t,0xe014) == 0xe014+mc*0x10000+channel*0x800);
        assert(intelMemoryOffset(t,0xe020) == 0xe020+mc*0x10000+channel*0x800);
        assert(intelMemoryOffset(t,0xe050) == 0xe050+mc*0x10000+channel*0x800);
        for (const auto offset : {0xe438u,0xe440u,0xe448u,0xe4c0u,0xe0b8u,0xe080u,0xe478u,0xe428u})
            assert(intelMemoryOffset(t,offset) == offset+mc*0x10000+channel*0x800);
        assert(!decodeIntelMemory(t,intel_memory_fixture::registers()).error);
        assert(decodeIntelMemory(t,intel_memory_fixture::registers(0)).error == (channel ? -ENODEV : 0));
    }
}
void malformedRegisters() {
    const auto initial = intel_memory_fixture::registers();
    for (unsigned i = 0; i < initial.size(); ++i) {
        auto v = initial; v.erase(v.begin()+i); assert(decodeIntelMemory({},v).error == -EINVAL);
        v = initial; v.push_back(initial[i]); assert(decodeIntelMemory({},v).error == -EINVAL);
        v = initial; v[i].offset = 0xfff0; assert(decodeIntelMemory({},v).error == -EINVAL);
        v = initial; v[i].raw = UINT64_MAX; assert(decodeIntelMemory({},v).error);
        if (intelMemoryRegisters()[i].width == 4) {
            v = initial; v[i].raw |= UINT64_C(1)<<32; assert(decodeIntelMemory({},v).error == -EINVAL);
        }
    }
    auto v = initial; v[1].offset = v[0].offset; assert(decodeIntelMemory({},v).error == -EINVAL);
}
void presenceAndType() {
    for (unsigned type = 0; type < 8; ++type) for (unsigned ranks = 0; ranks < 256; ++ranks) {
        auto v = intel_memory_fixture::registers(type); v[2].raw = ranks;
        const auto s = decodeIntelMemory({},v);
        assert(s.valid == (type < 2 && ranks > 0 && ranks < 16));
        if (!s.valid) assert(s.values.empty());
    }
}
void zerosAndUnused() {
    for (const auto absent : {UINT64_C(0),UINT64_C(0x10001800)}) {
        auto v = intel_memory_fixture::registers(); v[1].raw = absent; v[2].raw = 15;
        assert(decodeIntelMemory({},v).error == -ENODATA);
        Device d; d.memory[0xd80c] = absent; d.memory[0xe454] = 15;
        assert(read(d).error == -ENODATA && d.reads == 7);
    }
    auto sizeOnly = intel_memory_fixture::registers(); sizeOnly[1].raw = 1u<<16;
    assert(decodeIntelMemory({},sizeOnly).valid);

    for (unsigned i = 4; i < 14; ++i) {
        auto v = intel_memory_fixture::registers(); v[i].raw = 0;
        const auto s = decodeIntelMemory({},v); assert(s.error == -ENODATA && s.values.empty());
    }
    auto v = intel_memory_fixture::registers(); v[4].raw &= ~UINT64_C(0xf00000);
    assert(!decodeIntelMemory({},v).error); // DDR5 does not use tPPD.
    v[0].raw = 0; assert(decodeIntelMemory({},v).error == -ENODATA);
    v = intel_memory_fixture::registers(0); v[5].raw &= 0xffffff;
    assert(!decodeIntelMemory({},v).error); // DDR4 does not use tREFSBRD.
}
void gearEncodings() {
    for (unsigned bits = 0; bits < 16; ++bits) {
        auto v = intel_memory_fixture::registers(); v[3].raw = 0;
        for (unsigned i = 0; i < 4; ++i) if (bits & (1u<<i)) v[3].raw |= UINT64_C(1) << (i == 0 ? 31 : i == 1 ? 15 : i == 2 ? 30 : 16);
        const auto s = decodeIntelMemory({},v); assert(s.valid);
        assert(s.gear2 == bool(bits&1) && s.gear4 == bool(bits&2));
        assert(s.noGear2Divide == bool(bits&4) && s.noGear4Divide == bool(bits&8));
        const auto json = intelMemoryJson(s);
        assert(std::string(intelMemoryUnit(s,intelMemoryFields()[0])) == (bits&12 ? "encoded" : "tCK"));
        assert((json.find("\"unit\":\"tCK\"") != std::string::npos) == !bool(bits&12));
    }
}
void roundtrip() {
    auto s = decodeIntelMemory({},intel_memory_fixture::registers()); s.offline = false;
    const auto json = intelMemoryJson(s);
    assert(json.find("0x814160500042402a") != std::string::npos);
    const auto parsed = parseIntelMemoryCapture(json);
    assert(parsed.valid && parsed.offline && parsed.registers[4].raw == UINT64_C(0x814160500042402a));
    auto forged = json; const auto pos = forged.find("\"encoded\":36"); assert(pos != std::string::npos);
    forged.replace(pos,12,"\"encoded\":99");
    assert(parseIntelMemoryCapture(forged).values[0].encoded == 36);
    for (const auto *command : {"intel-memory-read","intel-memory-decode"}) {
        const auto report = "{\"schema_version\":1,\"ok\":true,\"error\":0,\"command\":\"" + std::string(command) + "\",\"data\":{\"memory\":"+json+"}}";
        assert(parseIntelMemoryCapture(report).valid);
    }
}
void malformedJson() {
    const auto json = intelMemoryJson(decodeIntelMemory({},intel_memory_fixture::registers()));
    for (const auto &text : {std::string(),std::string("{}"),json+"x",json.substr(0,json.size()-1),std::string(65537,' '),
            std::string("{\"format\":1,\"format\":2}"),std::string("{\"schema_version\":1,\"ok\":false,\"error\":0}")}) {
        const auto s = parseIntelMemoryCapture(text); assert(s.error && !s.valid && s.values.empty());
    }
    for (const auto *bad : {"0x814160500042402", "0x814160500042402a0", "0x814160500042402g", "814160500042402a", "9007199254740993"}) {
        auto text = json; const auto p = text.find("0x814160500042402a"); text.replace(p,18,bad);
        assert(parseIntelMemoryCapture(text).error);
    }
    auto text = json; text.replace(text.find("raptor-lake-s-743846-001"),22,"wrong-layout"); assert(parseIntelMemoryCapture(text).error);
    text = json; text.replace(text.find("\"channel\":0"),11,"\"channel\":0.00001"); assert(parseIntelMemoryCapture(text).error);
}
void liveSuccess() {
    for (unsigned type = 0; type < 2; ++type) for (unsigned mc = 0; mc < 2; ++mc) for (unsigned ch = 0; ch < (type ? 2u : 1u); ++ch) {
        Device d; d.controller = mc; d.channel = ch; d.memory[0xd800] = type;
        const auto s = read(d); assert(s.valid && !s.offline && !s.error && s.mchbar == d.bar && s.identity.model == 0xb7);
        assert(d.reads == 59 && !d.writes && d.cpuCalls == 3 && !d.wrongCpu);
        for (const auto &r : d.requests) assert(!r.write && r.space != Space::Msr);
        assert(s.values[0].encoded == 36 && s.values[13].encoded == 24000);
    }
}
void identityGates() {
    for (unsigned mode = 0; mode < 5; ++mode) {
        Device d;
        if (!mode) d.amd = true; else if (mode == 1) d.model = 0xba;
        else if (mode == 2) d.hypervisor = true; else if (mode == 3) d.pciId = 0xa7068086; else d.pciClass = 0x03000001;
        const auto s = read(d); assert(s.error && !s.valid && s.values.empty() && !d.writes);
        for (const auto &r : d.requests) assert(r.space == Space::Pci);
    }
}
void barGates() {
    for (const auto bar : {UINT64_C(0),UINT64_C(1),UINT64_C(0xfedc0000),UINT64_C(0xfedc0003),UINT64_C(0x400fedc0001),UINT64_MAX}) {
        Device d; d.bar = bar; const auto s = read(d); assert(s.error && !s.valid);
        for (const auto &r : d.requests) assert(r.space == Space::Pci);
    }
    Device d; d.afterRequest = [&](const Request &r) { if (r.space == Space::Pci && r.address == 0x48) d.bar += UINT64_C(1)<<32; };
    assert(read(d).error == -EAGAIN && d.reads == 5);
}
void failurePositions() {
    for (int call = 0; call < 3; ++call) { Device d; d.failCpuid = call; const auto s = read(d); assert(s.error == -EACCES && d.requests.empty()); }
    for (int call = 0; call < 59; ++call) {
        Device d; d.failRead = call; const auto s = read(d);
        assert(s.error == -EACCES && !s.valid && s.values.empty() && s.registers.empty() && int(d.reads) == call+1 && !d.writes);
    }
}
void races() {
    for (unsigned i = 0; i < 22; ++i) {
        Device d; d.afterRequest = [&](const Request &) { if (d.reads == 27) d.memory[intelMemoryRegisters()[i].offset] ^= 1; };
        assert(read(d).error && !d.writes);
    }
    Device d; d.afterRequest = [&](const Request &) { if (d.reads == 27) d.bar ^= 0x20000; };
    assert(read(d).error == -EAGAIN);
}
void invalidAndCancelled() {
    Device d; d.controller = 2; assert(read(d).error == -EINVAL && !d.cpuCalls);
    d.controller = 0; d.channel = 2; assert(read(d).error == -EINVAL && !d.cpuCalls);
    d.channel = 1; d.memory[0xd800] = 0; assert(read(d).error == -ENODEV && d.reads == 6);
    Device cancelled; std::atomic<bool> stop{true}; assert(read(cancelled,&stop).error == -ECANCELED && !cancelled.cpuCalls);
    Device active; stop = false; active.afterRequest = [&](const Request &) { if (active.reads == 7) stop = true; };
    assert(read(active,&stop).error == -ECANCELED && active.reads == 7 && !active.writes);
}
void legacySnapshots() {
    for (unsigned type = 0; type < 2; ++type) {
        auto registers = intel_memory_fixture::registers(type,1);
        registers[3].raw = UINT64_C(0x180000068); // Original v1 fixture.
        const auto s = decodeIntelMemory({},registers,1);
        assert(s.valid && s.version == 1 && s.values.size() == 30);
        const auto json = intelMemoryJson(s);
        assert(json.find("octool-intel-memory-v1") != std::string::npos && json.find("RTL_Rank") == std::string::npos);
        const auto restored = parseIntelMemoryCapture(json);
        assert(restored.valid && restored.offline && restored.version == 1 && restored.registers.size() == 12);
        assert(intelMemoryJson(restored) == json);
        assert(decodeIntelMemory({},registers,2).error == -EINVAL);
        auto bad = json; bad.replace(bad.find("memory-v1"),9,"memory-v2");
        assert(parseIntelMemoryCapture(bad).error == -EINVAL);
        bad = json; bad.replace(bad.find("memory-v1"),9,"memory-v3");
        assert(parseIntelMemoryCapture(bad).error == -EINVAL);
    }
    const auto registers = intel_memory_fixture::registers();
    assert(decodeIntelMemory({},registers,1).error == -EINVAL);
    for (unsigned version : {0u,7u,UINT32_MAX}) {
        assert(intelMemoryRegisters(version).empty() && intelMemoryFields(version).empty());
        assert(decodeIntelMemory({},registers,version).error == -EINVAL);
        assert(decodeIntelMemory({}, {},version).error == -EINVAL);
    }
    auto json = intelMemoryJson(decodeIntelMemory({},registers));
    json.replace(json.find("memory-v6"),9,"memory-v1");
    assert(parseIntelMemoryCapture(json).error == -EINVAL);
}
void rankLatencyPresence() {
    for (unsigned type = 0; type < 2; ++type) for (unsigned ranks = 1; ranks < 16; ++ranks) {
        auto v = intel_memory_fixture::registers(type); v[2].raw = ranks;
        // Unoccupied ranks and the LPDDR-only high half may contain any value.
        for (unsigned rank = 0; rank < 4; ++rank) if (!(ranks & (1u<<rank))) v[12].raw &= ~(UINT64_C(255) << (rank*8));
        const auto s = decodeIntelMemory({},v); assert(s.valid);
        for (unsigned rank = 0; rank < 4; ++rank) {
            assert(s.values[30+rank].error == (ranks & (1u<<rank) ? 0 : -ENODEV));
            if (ranks & (1u<<rank)) {
                auto bad = v; bad[12].raw &= ~(UINT64_C(255) << (rank*8));
                const auto invalid = decodeIntelMemory({},bad);
                assert(invalid.error == -ENODATA && invalid.values.empty());
            }
        }
        const auto parsed = parseIntelMemoryCapture(intelMemoryJson(s));
        assert(parsed.valid && parsed.rankMask == ranks && parsed.values.size() == 83);
    }
}
void powerDownFields() {
    for (unsigned type = 0; type < 2; ++type) for (unsigned index = 34; index < 43; ++index) {
        auto regs = intel_memory_fixture::registers(type);
        const auto &field = intelMemoryFields()[index];
        for (auto &r : regs) if (r.offset == field.offset) r.raw &= ~(((UINT64_C(1) << (field.high-field.low+1))-1) << field.low);
        const auto s = decodeIntelMemory({},regs);
        const bool unused = type == 1 && (index == 39 || index == 42);
        assert(s.valid == (unused || index == 42));
        if (s.valid) assert(s.values[index].error == (unused ? -ENOTSUP : 0) && !s.values[index].encoded);
        else assert(s.error == -ENODATA && s.values.empty());
    }
    auto regs = intel_memory_fixture::registers(0);
    // Only reserved bits change, including bits next to the 10-bit tWRPDEN.
    regs[13].raw ^= (UINT64_C(31)<<54) | (UINT64_C(7)<<29);
    const auto s = decodeIntelMemory({},regs); assert(s.valid);
    for (unsigned i = 34; i < 43; ++i) assert(s.values[i].encoded == intel_memory_fixture::expected(i));
}
void extendedUnits() {
    for (unsigned overrides = 0; overrides < 4; ++overrides) {
        auto regs = intel_memory_fixture::registers(0);
        if (overrides & 1) regs[3].raw |= UINT64_C(1)<<30;
        if (overrides & 2) regs[3].raw |= UINT64_C(1)<<16;
        const auto s = decodeIntelMemory({},regs); assert(s.valid);
        const auto &fields = intelMemoryFields();
        for (unsigned i = 0; i < 43; ++i) {
            const std::string expected = i >= 30 && i <= 33 ? "QCLK" : i == 35 || i == 36 ? "MC_DCLK" : overrides ? "encoded" : "tCK";
            assert(intelMemoryUnit(s,fields[i]) == expected);
        }
        auto json = intelMemoryJson(s);
        const auto position = json.find("\"encoded\":40",json.find("\"name\":\"RTL_Rank0\""));
        assert(position != std::string::npos); json.replace(position,12,"\"encoded\":99");
        json.replace(json.find("\"unit\":\"QCLK\""),13,"\"unit\":\"ns\"");
        const auto parsed = parseIntelMemoryCapture(json); assert(parsed.valid && parsed.values[30].encoded == 40);
        assert(std::string(intelMemoryUnit(parsed,fields[30])) == "QCLK");
    }
}
void refreshGoldenAndUnits() {
    const char *units[] = {"1024_DCLK","MC_DCLK","count","flag","flag","tREFI_count","tREFI_count","DCLK","encoded","2*tCK","tCK","tCK","encoded","encoded"};
    for (unsigned type = 0; type < 2; ++type) for (unsigned overrides = 0; overrides < 4; ++overrides) {
        auto regs = intel_memory_fixture::registers(type);
        if (overrides & 1) regs[3].raw |= UINT64_C(1)<<30;
        if (overrides & 2) regs[3].raw |= UINT64_C(1)<<16;
        const auto s = decodeIntelMemory({},regs); assert(s.valid && s.values.size() == 83);
        for (unsigned i = 43; i < 57; ++i) {
            const bool unused = type ? i == 53 || i == 55 : i == 52 || i == 54 || i == 56;
            assert(s.values[i].error == (unused ? -ENOTSUP : 0));
            assert(s.values[i].encoded == intel_memory_fixture::expected(i));
            const std::string expected = overrides && i >= 52 && i <= 54 ? "encoded" : units[i-43];
            assert(std::string(intelMemoryUnit(s,intelMemoryFields()[i])) == expected);
        }
    }
}
void refreshZeroAndBoundaries() {
    // Preserve raw configuration, including disabled flags and zero delays.
    // Existing channel presence / primary timing checks still apply.
    for (unsigned type = 0; type < 2; ++type) {
        auto regs = intel_memory_fixture::registers(type);
        for (unsigned i = 14; i < 18; ++i) regs[i].raw = 0;
        const auto s = decodeIntelMemory({},regs); assert(s.valid);
        for (unsigned i = 43; i < 57; ++i) assert(!s.values[i].encoded);
        regs[4].raw = 0; assert(decodeIntelMemory({},regs).error == -ENODATA);
    }
    // Sweep every representable code independently, including codes outside
    // firmware recommendations. This reader is not a configuration validator.
    for (unsigned i = 43; i < 57; ++i) {
        const auto &f = intelMemoryFields()[i];
        const unsigned maximum = (1u << (f.high-f.low+1))-1;
        const unsigned type = f.dramTypes == 1 ? 0 : 1;
        for (unsigned code = 0; code <= maximum; ++code) {
            auto regs = intel_memory_fixture::registers(type);
            for (auto &r : regs) if (r.offset == f.offset) r.raw = (r.raw & ~(std::uint64_t(maximum)<<f.low)) | (std::uint64_t(code)<<f.low);
            const auto s = decodeIntelMemory({},regs);
            assert(s.valid && !s.values[i].error && s.values[i].encoded == code);
        }
    }
}
void refreshReservedAndAliases() {
    for (unsigned type = 0; type < 2; ++type) {
        auto regs = intel_memory_fixture::registers(type);
        regs[15].raw ^= UINT64_C(0xffffe000);
        regs[16].raw ^= UINT64_C(0xffffe000ffe003ff);
        // Ignore TXSR: the desktop DDR4/5 interpretation is not established.
        regs[17].raw ^= UINT64_C(0xfc0fffffffffffff);
        const auto s = decodeIntelMemory({},regs); assert(s.valid);
        for (unsigned i = 43; i < 57; ++i) assert(s.values[i].encoded == intel_memory_fixture::expected(i));
        const auto json = intelMemoryJson(s); const auto parsed = parseIntelMemoryCapture(json);
        assert(parsed.valid && parsed.version == 6 && parsed.registers.size() == 22);
        for (unsigned i = 14; i < 18; ++i) assert(parsed.registers[i].raw == regs[i].raw);
        // DDR4 does not consume the high TZQCAL field at all.
        if (!type) { regs[16].raw &= ~(UINT64_C(0x1fff)<<32); assert(decodeIntelMemory({},regs).valid); }
    }
}
void allCaptureVersions() {
    for (unsigned version = 1; version <= 6; ++version) for (unsigned type = 0; type < 2; ++type) {
        const auto regs = intel_memory_fixture::registers(type,version);
        const auto s = decodeIntelMemory({},regs,version); assert(s.valid);
        assert(s.values.size() == (version == 1 ? 30u : version == 2 ? 43u : version == 3 ? 57u : version == 4 ? 68u : version == 5 ? 79u : 83u));
        const auto json = intelMemoryJson(s);
        const auto parsed = parseIntelMemoryCapture(json);
        assert(parsed.valid && parsed.version == version && intelMemoryJson(parsed) == json);
        for (unsigned other = 1; other <= 7; ++other) if (other != version) {
            assert(decodeIntelMemory({},regs,other).error == -EINVAL);
            auto bad = json; const auto key = "memory-v"+std::to_string(version);
            bad.replace(bad.find(key),key.size(),"memory-v"+std::to_string(other));
            assert(parseIntelMemoryCapture(bad).error == -EINVAL);
        }
    }
}
void ddrioGoldenAndUnits() {
    const char *units[] = {"flag","flag","flag","flag","DCLK","MC_DCLK","8*tCK","MC_DCLK","tCK","encoded","flag"};
    for (unsigned type = 0; type < 2; ++type) for (unsigned overrides = 0; overrides < 4; ++overrides) {
        auto regs = intel_memory_fixture::registers(type);
        if (overrides & 1) regs[3].raw |= UINT64_C(1)<<30;
        if (overrides & 2) regs[3].raw |= UINT64_C(1)<<16;
        const auto s = decodeIntelMemory({},regs);
        assert(s.valid && s.version == 6 && s.registers.size() == 22 && s.values.size() == 83);
        for (unsigned i = 57; i < 68; ++i) {
            assert(!s.values[i].error && s.values[i].encoded == intel_memory_fixture::expected(i));
            const std::string unit = overrides && (i == 63 || i == 65) ? "encoded" : units[i-57];
            assert(intelMemoryUnit(s,intelMemoryFields()[i]) == unit);
        }
        assert(s.values[63].encoded == 21); // 21 stored units of 8*tCK, not 21 tCK or 168 ns.
    }
}
void ddrioBoundaryAndIsolation() {
    const unsigned lows[] = {31,30,29,28,24,20,14,10,5,1,0};
    const unsigned widths[] = {1,1,1,1,4,4,6,4,5,4,1};
    for (unsigned type = 0; type < 2; ++type) {
        auto regs = intel_memory_fixture::registers(type); regs[18].raw = 0;
        const auto zero = decodeIntelMemory({},regs); assert(zero.valid);
        for (unsigned i = 57; i < 68; ++i) assert(!zero.values[i].encoded && !zero.values[i].error);
        // A reader preserves zero latency even where firmware recommends nonzero.
        for (unsigned f = 0; f < 11; ++f) for (unsigned code = 0; code < (1u<<widths[f]); ++code) {
            regs[18].raw = std::uint64_t(code)<<lows[f];
            const auto s = decodeIntelMemory({},regs); assert(s.valid);
            for (unsigned other = 0; other < 11; ++other) assert(s.values[57+other].encoded == (f == other ? code : 0));
        }
        regs[18].raw = UINT32_MAX; assert(decodeIntelMemory({},regs).error == -ENODATA);
        regs[18].raw = UINT64_C(1)<<32; assert(decodeIntelMemory({},regs).error == -EINVAL);
    }
}
void ddrioCaptureAndFailure() {
    const auto original = intelMemoryJson(decodeIntelMemory({},intel_memory_fixture::registers()));
    auto forged = original;
    const auto p = forged.find("\"encoded\":21",forged.find("DDRIO_self_refresh_latency")); assert(p != std::string::npos);
    forged.replace(p,12,"\"encoded\":99");
    forged.replace(forged.find("8*tCK"),5,"ns");
    const auto parsed = parseIntelMemoryCapture(forged);
    assert(parsed.valid && intelMemoryJson(parsed) == original);
    // Both DDRIO reads participate in the complete capture. Errors and changes must
    // discard the complete sample, not publish an otherwise valid older table.
    for (int failure : {23,50}) {
        Device d; d.failRead = failure; const auto s = read(d);
        assert(s.error == -EACCES && s.values.empty() && s.registers.empty() && !d.writes);
    }
    Device changing; changing.afterRequest = [&](const Request &) { if (changing.reads == 27) changing.memory[0xe0b8] ^= 1; };
    assert(read(changing).error == -EAGAIN && !changing.writes);
    for (unsigned call : {24u,51u}) {
        Device d; std::atomic<bool> stop{false}; d.afterRequest = [&](const Request &) { if (d.reads == call) stop = true; };
        const auto s = read(d,&stop); assert(s.error == -ECANCELED && s.values.empty() && s.registers.empty() && !d.writes);
    }
}
void refreshRecomputedAndCancelled() {
    auto json = intelMemoryJson(decodeIntelMemory({},intel_memory_fixture::registers()));
    const auto p = json.find("\"encoded\":66",json.find("\"name\":\"tREFIx9\"")); assert(p != std::string::npos);
    json.replace(p,12,"\"encoded\":99");
    const auto u = json.find("1024_DCLK"); assert(u != std::string::npos); json.replace(u,9,"ns");
    const auto parsed = parseIntelMemoryCapture(json); assert(parsed.valid && parsed.values[43].encoded == 66);
    assert(intelMemoryJson(parsed).find("\"unit\":\"1024_DCLK\"") != std::string::npos);
    for (unsigned call : {19u,20u,21u,22u,23u,44u,45u,46u,47u,48u}) {
        Device d; std::atomic<bool> stop{false}; d.afterRequest = [&](const Request &) { if (d.reads == call) stop = true; };
        const auto s = read(d,&stop);
        assert(s.error == -ECANCELED && s.values.empty() && s.registers.empty() && d.reads == call && !d.writes);
    }
}
void odtRanksAndGolden() {
    const unsigned masks[] = {2,1,8,4,14,13,11,7};
    for (unsigned type = 0; type < 2; ++type) for (unsigned ranks = 1; ranks < 16; ++ranks) {
        auto regs = intel_memory_fixture::registers(type); regs[2].raw = ranks;
        const auto s = decodeIntelMemory({},regs); assert(s.valid && s.version == 6 && s.values.size() == 83);
        for (unsigned i = 0; i < 8; ++i) {
            assert(s.values[68+i].encoded == masks[i]);
            assert(s.values[68+i].error == (ranks & (1u<<(i%4)) ? 0 : -ENODEV));
            assert(std::string(intelMemoryUnit(s,intelMemoryFields()[68+i])) == "odt_pin_mask");
        }
        assert(s.values[76].encoded == 45 && s.values[77].encoded == 13 && s.values[78].encoded == 1);
        const auto parsed = parseIntelMemoryCapture(intelMemoryJson(s)); assert(parsed.valid && parsed.rankMask == ranks);
        for (unsigned i = 68; i < 79; ++i) assert(parsed.values[i].error == s.values[i].error && parsed.values[i].encoded == s.values[i].encoded);
        // The reset matrix is all zero; no termination pins are requested.
        regs[19].raw = regs[20].raw = 0;
        const auto zero = decodeIntelMemory({},regs); assert(zero.valid);
        for (unsigned i = 68; i < 79; ++i) assert(!zero.values[i].encoded);
    }
}
void odtPinIsolation() {
    // Independent shift oracle, including masks outside firmware advice.
    // Decoding a mask does not validate its electrical configuration.
    const unsigned shifts[] = {0,4,8,12,16,20,24,28};
    for (unsigned type = 0; type < 2; ++type) for (unsigned field = 0; field < 8; ++field) for (unsigned mask = 0; mask < 16; ++mask) {
        auto regs = intel_memory_fixture::registers(type); regs[2].raw = 15;
        regs[19].raw = std::uint64_t(mask)<<shifts[field];
        const auto s = decodeIntelMemory({},regs); assert(s.valid);
        for (unsigned other = 0; other < 8; ++other) {
            assert(!s.values[68+other].error && s.values[68+other].encoded == (other == field ? mask : 0));
        }
        assert(s.registers[19].raw == regs[19].raw && s.values[76].encoded == 45 && s.values[77].encoded == 13);
    }
}
void writeDelayBoundariesAndUnits() {
    const unsigned shifts[] = {6,0,12}, widths[] = {6,6,1};
    const char *units[] = {"DCLK","DCLK","flag"};
    for (unsigned type = 0; type < 2; ++type) for (unsigned gear = 0; gear < 16; ++gear) {
        for (unsigned field = 0; field < 3; ++field) for (unsigned code = 0; code < (1u<<widths[field]); ++code) {
            auto regs = intel_memory_fixture::registers(type);
            regs[3].raw &= ~((UINT64_C(3)<<30)|(UINT64_C(3)<<15));
            if (gear&1) regs[3].raw |= UINT64_C(1)<<31;
            if (gear&2) regs[3].raw |= UINT64_C(1)<<15;
            if (gear&4) regs[3].raw |= UINT64_C(1)<<30;
            if (gear&8) regs[3].raw |= UINT64_C(1)<<16;
            regs[20].raw = UINT64_C(0xffffe000) | (std::uint64_t(code)<<shifts[field]);
            const auto s = decodeIntelMemory({},regs); assert(s.valid);
            for (unsigned other = 0; other < 3; ++other) {
                assert(!s.values[76+other].error && s.values[76+other].encoded == (other == field ? code : 0));
                assert(std::string(intelMemoryUnit(s,intelMemoryFields()[76+other])) == units[other]);
            }
            assert(s.values[4].encoded == 34); // Do not rewrite tCWL or combine different clock domains.
            assert(s.values[68].encoded == 2 && s.registers[20].raw == regs[20].raw);
        }
    }
}
void odtCaptureIntegrity() {
    const auto original = intelMemoryJson(decodeIntelMemory({},intel_memory_fixture::registers()));
    auto forged = original;
    const auto mask = forged.find("\"encoded\":2",forged.find("ODT_read_rank0_mask")); assert(mask != std::string::npos);
    forged.replace(mask,11,"\"encoded\":15");
    const auto delay = forged.find("\"encoded\":45",forged.find("Write_delay_add_tCWL")); assert(delay != std::string::npos);
    forged.replace(delay,12,"\"encoded\":99");
    forged.replace(forged.find("odt_pin_mask"),12,"ohms");
    const auto parsed = parseIntelMemoryCapture(forged);
    assert(parsed.valid && parsed.version == 6 && intelMemoryJson(parsed) == original);
    assert(original.find("\"encoded\":null,\"unit\":null",original.find("ODT_read_rank2_mask")) != std::string::npos);
    // Versions 1-4 keep their exact register sets and never synthesize v5 data.
    for (unsigned version = 1; version < 5; ++version) {
        const auto old = intelMemoryJson(decodeIntelMemory({},intel_memory_fixture::registers(1,version),version));
        assert(old.find("ODT_read_rank") == std::string::npos && old.find("Write_delay_") == std::string::npos);
        assert(intelMemoryJson(parseIntelMemoryCapture(old)) == old);
    }
}
void odtLiveFailuresAndCancellation() {
    for (int failure : {24,25,51,52}) {
        Device d; d.failRead = failure; const auto s = read(d);
        assert(s.error == -EACCES && !s.valid && s.values.empty() && s.registers.empty() && !d.writes);
    }
    for (unsigned offset : {0xe080u,0xe478u,0xe428u}) {
        Device d; d.afterRequest = [&](const Request &) { if (d.reads == 27) d.memory[offset] ^= 1; };
        const auto s = read(d);
        assert(s.error == -EAGAIN && s.values.empty() && s.registers.empty() && !d.writes);
    }
    for (unsigned call : {25u,26u,52u,53u}) {
        Device d; std::atomic<bool> stop{false}; d.afterRequest = [&](const Request &) { if (d.reads == call) stop = true; };
        const auto s = read(d,&stop);
        assert(s.error == -ECANCELED && d.reads == call && s.values.empty() && s.registers.empty() && !d.writes);
    }
}
void temperatureCodesAndPresence() {
    const char *names[] = {"cold","normal","hot"};
    for (unsigned type = 0; type < 2; ++type) for (unsigned ranks = 1; ranks < 16; ++ranks) for (unsigned code = 0; code < 4; ++code) {
        auto regs = intel_memory_fixture::registers(type); regs[2].raw = ranks;
        regs[21].raw = UINT64_C(0x01010101)*code;
        const auto s = decodeIntelMemory({},regs); assert(s.valid && s.values.size() == 83);
        for (unsigned rank = 0; rank < 4; ++rank) {
            const auto &v = s.values[79+rank];
            const int error = type ? -ENOTSUP : !(ranks&(1u<<rank)) ? -ENODEV : code == 3 ? -ENODATA : 0;
            assert(v.error == error && v.encoded == code);
            const auto *category = intelMemoryTemperature(intelMemoryFields()[79+rank],v);
            assert(bool(category) == !error);
            if (category) { assert(std::string(category->name) == names[code]); assert(category->requiredRefreshMultiplier == (code == 2 ? 2u : 1u)); }
        }
        // One unknown thermal code must not erase the timing capture.
        assert(s.values[0].encoded == 36 && s.registers[21].raw == regs[21].raw);
        assert(intelMemoryTemperature(intelMemoryFields()[0],s.values[0]) == nullptr);
    }
}
void temperatureIsolationAndUnits() {
    for (unsigned overrideBits = 0; overrideBits < 4; ++overrideBits) for (unsigned rank = 0; rank < 4; ++rank) for (unsigned code = 0; code < 4; ++code) {
        auto regs = intel_memory_fixture::registers(0); regs[2].raw = 15;
        if (overrideBits&1) regs[3].raw |= UINT64_C(1)<<30;
        if (overrideBits&2) regs[3].raw |= UINT64_C(1)<<16;
        regs[21].raw = UINT64_C(0xfcfcfcfc) | (std::uint64_t(code)<<(rank*8));
        const auto s = decodeIntelMemory({},regs); assert(s.valid);
        for (unsigned other = 0; other < 4; ++other) {
            assert(s.values[79+other].encoded == (rank == other ? code : 0));
            assert(s.values[79+other].error == (rank == other && code == 3 ? -ENODATA : 0));
            assert(std::string(intelMemoryUnit(s,intelMemoryFields()[79+other])) == "temperature_class");
        }
        assert(s.registers[21].raw == regs[21].raw);
    }
    auto regs = intel_memory_fixture::registers(0);
    regs[21].raw = 0; assert(decodeIntelMemory({},regs).valid); // All cold is valid.
    regs[21].raw = UINT32_MAX; assert(decodeIntelMemory({},regs).error == -ENODATA);
    regs[21].raw = UINT64_C(1)<<32; assert(decodeIntelMemory({},regs).error == -EINVAL);
}
void temperatureCaptureIntegrity() {
    auto regs = intel_memory_fixture::registers(0); regs[2].raw = 15;
    const auto original = intelMemoryJson(decodeIntelMemory({},regs));
    assert(original.find("\"temperature_freshness_verified\":false") != std::string::npos);
    auto forged = original;
    const auto replace = [&](const std::string &from, const std::string &to) {
        const auto p = forged.find(from); assert(p != std::string::npos); forged.replace(p,from.size(),to);
    };
    replace("\"temperature_class\":\"hot\"","\"temperature_class\":\"cold\"");
    replace("\"required_refresh_multiplier\":2","\"required_refresh_multiplier\":1");
    replace("\"temperature_freshness_verified\":false","\"temperature_freshness_verified\":true");
    const auto parsed = parseIntelMemoryCapture(forged);
    assert(parsed.valid && intelMemoryJson(parsed) == original);
    assert(original.find("\"temperature_class\":null,\"required_refresh_multiplier\":null") != std::string::npos);
    for (unsigned version = 1; version < 6; ++version) {
        const auto legacy = intelMemoryJson(decodeIntelMemory({},intel_memory_fixture::registers(0,version),version));
        assert(legacy.find("DDR4_temperature") == std::string::npos && legacy.find("temperature_freshness") == std::string::npos);
        assert(intelMemoryJson(parseIntelMemoryCapture(legacy)) == legacy);
    }
}
void temperatureLiveCoherency() {
    for (unsigned mc = 0; mc < 2; ++mc) {
        Device d; d.controller = mc; d.memory[0xd800] = 0; d.memory[0xe454] = 15;
        const auto s = read(d); assert(s.valid && d.reads == 59 && !d.writes);
        assert(s.values[79].encoded == 0 && s.values[80].encoded == 1 && s.values[81].encoded == 2 && s.values[82].error == -ENODATA);
    }
    for (int failure : {26,53}) {
        Device d; d.failRead = failure; const auto s = read(d);
        assert(s.error == -EACCES && s.registers.empty() && s.values.empty() && !d.writes);
    }
    Device changing; changing.afterRequest = [&](const Request &) { if (changing.reads == 27) changing.memory[0xe428] ^= 1; };
    const auto changed = read(changing); assert(changed.error == -EAGAIN && changed.values.empty() && !changing.writes);
    for (unsigned call : {27u,54u}) {
        Device d; std::atomic<bool> stop{false}; d.afterRequest = [&](const Request &) { if (d.reads == call) stop = true; };
        const auto s = read(d,&stop); assert(s.error == -ECANCELED && d.reads == call && s.registers.empty() && s.values.empty() && !d.writes);
    }
}
std::string quotedWord(std::uint64_t value) {
    std::ostringstream s;
    s << "\"0x" << std::hex << std::setw(16) << std::setfill('0') << value << '\"';
    return s.str();
}
std::string adlCapture(unsigned mask, unsigned row, const std::string &transactions) {
    std::string rtl;
    // The two middle channels exercise a zero low byte and a top-byte-only hit.
    const std::uint64_t present[] = {0,UINT64_C(0x1919191919191900),UINT64_C(0x2219191919191919),UINT64_C(0xff00ffffffffffff)};
    for (unsigned i = 0; i < 4; ++i) {
        if (i) rtl += ',';
        rtl += quotedWord(mask & (1u << i) ? present[i] : UINT64_C(0xff19ff1919ff19ff));
    }
    return "{\"format\":\"octool-intel-adl-timings-v1\",\"cpu\":\"intel-06_b7\",\"host_bridge\":\"8086:a700\",\"rtl\":[" +
        rtl + "],\"selected_row\":" + std::to_string(row) + ",\"transactions\":[" + transactions + "]}";
}
std::string adlCmd(const std::string &reads, bool fail = false) {
    return "{\"request\":\"0x8003171e00000000\",\"reads\":[" + reads + (fail ? "],\"read_error\":true}" : "]}");
}
void adlSelectorAndFields() {
    const unsigned ids[] = {1,3,2,4};
    for (unsigned mask = 0; mask < 16; ++mask) {
        unsigned row = 0;
        for (unsigned slot = 0; slot < 4; ++slot) {
            if (!(mask & (1u << slot))) continue;
            const auto s = parseIntelMemoryCapture(adlCapture(mask,row++,""));
            assert(s.valid && s.offline && s.adlMailbox && s.adlPresenceMask == mask && s.adlTargetId == ids[slot]);
            assert(s.target.controller == slot/2 && s.target.channel == slot%2);
            assert(s.registers.empty() && s.values.size() == 2 && s.values[0].error == -ENODATA && s.values[1].error == -ENODATA);
        }
        if (row < 4) assert(parseIntelMemoryCapture(adlCapture(mask,row,"")).error == -ENODEV);
    }
    for (unsigned code = 0; code < 4; ++code) for (unsigned ext = 0; ext < 32; ++ext) {
        const auto other = "{\"request\":\"0x8003061e00000000\",\"reads\":[" + quotedWord(0xffffe0ff | (ext << 8)) + "]}";
        const auto cmd = adlCmd("\"0x80000000ffffffff\"," + quotedWord(0xffffffe7 | (code << 3)));
        const auto s = parseIntelMemoryCapture(adlCapture(6,0,other+","+cmd));
        assert(s.valid && s.adlMailbox && s.adlTargetId == 3);
        assert(!s.values[0].error && !s.values[1].error && s.values[0].encoded == code && s.values[1].encoded == ext);
        const auto json = intelMemoryJson(s);
        assert(json.find("\"display\":"+std::to_string(code+1)+",\"error\":0,\"confirmed\":true") != std::string::npos);
        assert(json.find("\"display\":"+std::to_string(ext)+",\"error\":0,\"confirmed\":true") != std::string::npos);
        assert(intelMemoryJson(parseIntelMemoryCapture(json)) == json);
    }
}
void adlTraceErrors() {
    const std::string busy = "\"0x80000000ffffffff\"", ready = "\"0x0000000000000010\"";
    std::string polls;
    for (unsigned i = 0; i < 100; ++i) { if (i) polls += ','; polls += busy; }
    const auto parse = [](const std::string &tx) { return parseIntelMemoryCapture(adlCapture(6,0,tx)); };
    const auto lastReady = parse(adlCmd(polls+","+ready));
    assert(!lastReady.values[0].error && lastReady.values[0].encoded == 2 && lastReady.adlResults[0].originalDisplayReached);
    const auto partial = parse(adlCmd(polls));
    assert(partial.values[0].error == -ENODATA && partial.values[0].encoded == 3 && !partial.adlResults[0].originalDisplayReached);
    const auto timeout = parse(adlCmd(polls+",\"0x8000000000000008\""));
    assert(timeout.values[0].error == -ETIMEDOUT && timeout.values[0].encoded == 1 && timeout.adlResults[0].originalDisplayReached);
    const auto denied = parse("{\"request\":\"0x8003061e00000000\",\"reads\":[\"0x0000000300001b00\"]}");
    assert(denied.values[1].error == -EIO && denied.values[1].encoded == 27 && denied.adlResults[1].originalDisplayReached);
    const auto deniedJson = intelMemoryJson(denied);
    assert(deniedJson.find("\"encoded\":27,\"display\":27") != std::string::npos);
    assert(deniedJson.find("\"confirmed\":false,\"original_display_reached\":true") != std::string::npos);
    assert(deniedJson.find("\"completion_code\":3") != std::string::npos);
    assert(parse(adlCmd(polls+","+busy+","+ready)).error == -EINVAL);
    assert(parse(adlCmd(ready+","+busy)).error == -EINVAL);
    assert(parse(adlCmd(ready,true)).error == -EINVAL);
    assert(parse(adlCmd(polls+","+busy,true)).error == -EINVAL);
    const auto failed = parse(adlCmd(busy,true));
    assert(failed.valid && failed.values[0].error == -EIO && failed.values[1].error == -ENODATA);
    assert(failed.adlResults[0].hasReply && !failed.adlResults[0].originalDisplayReached && !failed.adlResults[1].hasReply);
    assert(intelMemoryJson(failed).find("\"encoded\":3,\"display\":4") != std::string::npos);
    assert(intelMemoryJson(failed).find("\"encoded\":null,\"display\":null") != std::string::npos);
    assert(parse(adlCmd(ready)+","+adlCmd(ready)).error == -EINVAL);
    assert(parseIntelMemoryCapture(adlCapture(6,1,adlCmd(ready))).error == -EINVAL);
    const auto raw = adlCapture(6,0,adlCmd(ready));
    assert(parseIntelMemoryCapture(raw.substr(0,raw.size()-1)).error == -EINVAL);
    for (const auto *id : {"06_b7", "a700"}) {
        auto wrong = raw; wrong.replace(wrong.find(id), std::string(id).size(), "other");
        assert(parseIntelMemoryCapture(wrong).error == -ENOTSUP);
    }
    for (const auto *from : {"8003171e00000000","8003171e","8003","171e"}) {
        auto wrong = raw; wrong[wrong.find(from)+std::string(from).size()-1] = 'f';
        assert(parseIntelMemoryCapture(wrong).error == -EINVAL);
    }
    const auto serialized = intelMemoryJson(parseIntelMemoryCapture(raw));
    auto forged = serialized; forged.replace(forged.find("\"display\":3"),11,"\"display\":9");
    assert(intelMemoryJson(parseIntelMemoryCapture(forged)) == serialized);
    const auto wrapped = "{\"schema_version\":1,\"command\":\"intel-memory-decode\",\"ok\":true,\"error\":0,\"data\":{\"memory\":" + serialized + "}}";
    assert(intelMemoryJson(parseIntelMemoryCapture(wrapped)) == serialized);
    auto live = wrapped; live.replace(live.find("memory-decode"),13,"memory-read");
    assert(parseIntelMemoryCapture(live).error == -EINVAL);
}
std::string adlTwoWindows(unsigned mask, unsigned row, const std::string &tx, const std::string &mmio) {
    auto text = adlCapture(mask,row,tx);
    text.replace(text.find("timings-v1"),10,"timings-v2");
    if (!mmio.empty()) text.insert(text.size()-1,",\"tppd_mmio\":"+mmio);
    return text;
}
void adlTppdSources() {
    const std::string ext = "{\"request\":\"0x8003061e00000000\",\"field\":\"tRPab_ext\",\"reads\":[\"0x0000000000401a00\"]}";
    const std::string ppd = "{\"request\":\"0x8003061e00000000\",\"field\":\"tPPD\",\"reads\":[\"0x80000000ffffffff\",\"0x0000000000701b00\"]}";
    const std::string mc0 = "{\"offset\":\"0x0000e000\",\"raw\":\"0x00b00000\"}";
    const std::string mc1 = "{\"offset\":\"0x0001e000\",\"raw\":\"0x00000000\"}";
    const auto parse = [&](const std::string &tx, const std::string &mmio) { return parseIntelMemoryCapture(adlTwoWindows(6,0,tx,mmio)); };
    const auto s = parse(ext+","+ppd,mc0);
    assert(s.valid && s.version == 2 && s.values.size() == 4 && s.adlTargetId == 3 && s.target.channel == 1);
    assert(s.values[1].encoded == 26 && s.values[2].encoded == 7 && s.values[3].encoded == 11);
    assert(s.adlResults[1].lastReply == 0x401a00 && s.adlResults[2].lastReply == 0x701b00 && s.adlResults[3].lastReply == 0xb00000);
    assert(std::string(intelAdlTppdComparison(s)) == "different");
    const auto json = intelMemoryJson(s);
    assert(json.find("\"source\":\"intel_adl_memtime::timings_adl3\"") != std::string::npos && json.find("\"source\":\"intel_memtime::timings_adl\"") != std::string::npos);
    assert(intelMemoryJson(parseIntelMemoryCapture(json)) == json);
    auto forged = json; forged.replace(forged.find("\"different\""),11,"\"same\"");
    assert(intelMemoryJson(parseIntelMemoryCapture(forged)) == json);
    const auto onlyMmio = parse(ext,mc0);
    assert(onlyMmio.values[2].error == -ENODATA && !onlyMmio.adlResults[2].hasReply && onlyMmio.values[3].encoded == 11);
    assert(std::string(intelAdlTppdComparison(onlyMmio)) == "missing");
    auto noMailboxWindow = adlTwoWindows(6,0,"",mc0);
    const std::string absentWindow = ",\"selected_row\":0,\"transactions\":[]";
    noMailboxWindow.erase(noMailboxWindow.find(absentWindow),absentWindow.size());
    const auto unselected = parseIntelMemoryCapture(noMailboxWindow);
    assert(unselected.valid && !unselected.adl.hasSelection && !unselected.adlTargetId && !unselected.values[3].error && unselected.values[3].encoded == 11);
    assert(intelMemoryJson(parseIntelMemoryCapture(intelMemoryJson(unselected))) == intelMemoryJson(unselected));
    const auto onlyMailbox = parse(ppd,"");
    assert(onlyMailbox.values[1].error == -ENODATA && onlyMailbox.values[2].encoded == 7 && onlyMailbox.values[3].error == -ENODATA);
    auto incompleteFirst = ext;
    incompleteFirst.replace(incompleteFirst.find("0000000000401a00"),16,"8000000000401a00");
    const auto discontinuous = parse(incompleteFirst+","+ppd,mc0);
    assert(discontinuous.valid && discontinuous.adlTppdPreviousRowIncomplete && !discontinuous.adlResults[2].originalDisplayReached);
    assert(discontinuous.values[2].error == -EAGAIN && discontinuous.values[2].encoded == 7 && !discontinuous.values[3].error);
    assert(std::string(intelAdlTppdComparison(discontinuous)) == "unconfirmed");
    assert(parse(ppd+","+ppd,mc0).error == -EINVAL && parse(ext+","+ext,mc0).error == -EINVAL);
    assert(parse(ppd,mc1).error == -EINVAL);
    const auto match = parse(ppd,"{\"offset\":\"0x0000e000\",\"raw\":\"0xff7fffff\"}");
    assert(std::string(intelAdlTppdComparison(match)) == "same");
    for (unsigned mask = 0; mask < 16; ++mask) {
        const auto selected = parseIntelMemoryCapture(adlTwoWindows(mask,0,"",mask & 3u ? mc0 : mc1));
        assert(selected.valid && selected.adlTppdOffset == (mask & 3u ? 0xe000u : 0x1e000u));
        assert(selected.values[3].error == 0 && selected.values[3].encoded == (mask & 3u ? 11u : 0u));
        if (!mask) assert(!selected.adlTargetId && selected.values[2].error == -ENODEV);
        assert(intelMemoryJson(parseIntelMemoryCapture(intelMemoryJson(selected))) == intelMemoryJson(selected));
    }
    assert(parseIntelMemoryCapture(adlTwoWindows(0,0,ppd,mc1)).error == -EINVAL);
    assert(parse(ppd,"{\"offset\":\"0x0000e800\",\"raw\":\"0x00b00000\"}").error == -EINVAL);
    auto wrongTx = ppd; wrongTx.replace(wrongTx.find("tPPD"),4,"CMD Rate");
    assert(parse(wrongTx,mc0).error == -EINVAL);
    auto failedTx = ppd; failedTx.replace(failedTx.find("0000000000701b00"),16,"0000000300701b00");
    const auto rejected = parse(failedTx,mc0);
    assert(rejected.values[2].encoded == 7 && rejected.values[2].error == -EIO && std::string(intelAdlTppdComparison(rejected)) == "unconfirmed");
    const auto mappingFailure = parse(ppd,"{\"offset\":\"0x0000e000\",\"mapping_failed\":true}");
    assert(mappingFailure.values[3].error == -EIO && mappingFailure.adlResults[3].hasReply && !mappingFailure.adlResults[3].lastReply);
    assert(std::string(intelAdlTppdComparison(mappingFailure)) == "unconfirmed");
    assert(intelMemoryJson(mappingFailure).find("\"raw\":null,\"accessor_return\":\"0x00000000\"") != std::string::npos);
    const auto readFailure = parse(ppd,"{\"offset\":\"0x0000e000\",\"read_error\":true}");
    assert(readFailure.values[3].error == -EIO && !readFailure.adlResults[3].hasReply && std::string(intelAdlTppdComparison(readFailure)) == "missing");
    for (const auto *bad : {"{\"offset\":\"0x0000e000\"}","{\"offset\":\"0x0000e000\",\"raw\":\"0x0000000000000000\"}",
             "{\"offset\":\"0x0000e000\",\"raw\":\"0x00000000\",\"read_error\":true}"}) assert(parse(ppd,bad).error == -EINVAL);
}
void adlKmodTppd() {
    const auto parse = [](const std::string &record) {
        return parseIntelMemoryCapture(adlTwoWindows(1,0,"","{\"offset\":\"0x0000e000\",\"kmod_result\":{" + record + "}}"));
    };
    const std::string ready = "\"completion_reads\":[\"0x0000000000000001\"]";
    const std::string explicitWord = ",\"returned_word\":\"0xdeadbeef00b00000\"";
    const auto failed = parse("\"completion_reads\":[\"0x0000000100000001\",\"0x0000000000000001\"]" + explicitWord + ",\"request_status\":\"error\"");
    assert(failed.valid && failed.adl.tppdMmio.kmodCompleted() && failed.adlResults[3].originalDisplayReached);
    assert(failed.values[3].encoded == 11 && failed.values[3].error == -EIO && failed.adlResults[3].lastReply == 0x00b00000);
    const auto failedJson = intelMemoryJson(failed);
    assert(failedJson.find("\"raw\":\"0x00b00000\",\"accessor_return\":\"0x00b00000\"") != std::string::npos);
    assert(failedJson.find("\"backend\":\"kmod\",\"request_status\":\"error\",\"completion_reached\":true") != std::string::npos);
    assert(intelMemoryJson(parseIntelMemoryCapture(failedJson)) == failedJson);
    for (unsigned code = 0; code < 16; ++code) {
        const auto word = UINT64_C(0xfffffffff00fffff) | (std::uint64_t(code) << 20);
        const auto s = parse(ready + ",\"returned_word\":" + quotedWord(word) + ",\"request_status\":\"ok\"");
        assert(s.valid && s.adl.tppdMmio.hasReturnedWord && s.values[3].encoded == code && !s.values[3].error);
        assert(s.adlResults[3].hasReply && s.adlResults[3].lastReply == std::uint32_t(word));
    }
    const auto zero = parse(ready + ",\"returned_word\":\"0x0000000000000000\"");
    assert(zero.valid && !zero.values[3].error && zero.adlResults[3].hasReply && zero.values[3].encoded == 0);
    const auto unobserved = parse(ready + ",\"returned_word\":null");
    assert(unobserved.valid && unobserved.adl.tppdMmio.kmodCompleted() && unobserved.values[3].error == -ENODATA);
    assert(!unobserved.adlResults[3].hasReply && !unobserved.adlResults[3].originalDisplayReached);
    const auto unknownJson = intelMemoryJson(unobserved);
    assert(unknownJson.find("\"raw\":null,\"accessor_return\":null,\"encoded\":null,\"display\":null") != std::string::npos);
    assert(intelMemoryJson(parse(ready)) == unknownJson);
    const auto noStatus = parse("\"completion_reads\":[]" + explicitWord);
    assert(noStatus.valid && !noStatus.adlResults[3].hasReply && noStatus.values[3].error == -ENODATA);
    std::string pending;
    for (unsigned i = 0; i < 125; ++i) {
        if (i) pending += ',';
        pending += quotedWord(i % 3 == 0 ? UINT64_C(0x100000001) : i % 3 == 1 ? 2 : UINT64_MAX);
    }
    const auto stillWaiting = parse("\"completion_reads\":["+pending+"]"+explicitWord);
    assert(stillWaiting.valid && stillWaiting.values[3].error == -EAGAIN && !stillWaiting.adlResults[3].originalDisplayReached);
    const auto finallyReady = parse("\"completion_reads\":["+pending+",\"0x0000000000000001\"]"+explicitWord);
    assert(finallyReady.valid && !finallyReady.values[3].error && finallyReady.values[3].encoded == 11);
    const auto earlyReady = parse("\"completion_reads\":[\"0x0000000000000001\",\"0x0000000000000002\"]"+explicitWord);
    assert(earlyReady.valid && earlyReady.adl.tppdMmio.kmodSamplesConsumed() == 1 && earlyReady.values[3].encoded == 11);
    assert(intelMemoryJson(earlyReady).find("\"samples_consumed\":1,\"last_completion\":\"0x0000000000000001\"") != std::string::npos);
    for (const auto &bad : {ready+",\"request_status\":\"unknown\"", ready+",\"returned_word\":0", ready+",\"returned_word\":\"0x00000000\"",
                            ready+",\"unrecognized\":false",
                            std::string("\"completion_reads\":\"0x0000000000000001\"")}) assert(parse(bad).error == -EINVAL);
    const auto mixed = adlTwoWindows(1,0,"","{\"offset\":\"0x0000e000\",\"mapping_failed\":true,\"kmod_result\":{ "+ready+"}}");
    assert(parseIntelMemoryCapture(mixed).error == -EINVAL);
    std::string large;
    for (unsigned i = 0; i < 3085; ++i) { if (i) large += ','; large += "\"0x0000000000000002\""; }
    const auto tooLarge = parse("\"completion_reads\":["+large+"]");
    assert(tooLarge.error == -EINVAL && tooLarge.detail.find("64 KiB") != std::string::npos);
}
}
int main() {
    golden(); routing(); malformedRegisters(); presenceAndType(); zerosAndUnused(); gearEncodings(); roundtrip(); malformedJson();
    liveSuccess(); identityGates(); barGates(); failurePositions(); races(); invalidAndCancelled();
    legacySnapshots(); rankLatencyPresence(); powerDownFields(); extendedUnits();
    refreshGoldenAndUnits(); refreshZeroAndBoundaries(); refreshReservedAndAliases(); allCaptureVersions(); refreshRecomputedAndCancelled();
    ddrioGoldenAndUnits(); ddrioBoundaryAndIsolation(); ddrioCaptureAndFailure();
    odtRanksAndGolden(); odtPinIsolation(); writeDelayBoundariesAndUnits(); odtCaptureIntegrity(); odtLiveFailuresAndCancellation();
    temperatureCodesAndPresence(); temperatureIsolationAndUnits(); temperatureCaptureIntegrity(); temperatureLiveCoherency();
    adlSelectorAndFields(); adlTraceErrors(); adlTppdSources(); adlKmodTppd();
    std::cout << "39 Intel memory scenario groups passed\n";
}
