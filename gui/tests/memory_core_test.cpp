// SPDX-License-Identifier: GPL-2.0-only
#include "amd_umc.h"
#include "amd_topology.h"
#include "amd_topology_fixture.h"
#include "amd_9950x3d_topology_fixture.h"
#include <cassert>
#include <cerrno>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <atomic>

using namespace octool::core;
namespace {
#include "amd_umc_vectors.inc"
void originalVectors() {
    assert(amdUmcFields().size()==212 && amdUmcOffsets(0).size()==56);
    for(unsigned scenario=0;scenario<5;++scenario) {
        std::vector<UmcRegister> registers;
        for(auto offset:amdUmcOffsets(0)) {
            UmcRegister r; r.offset=offset;
            if(scenario==1) r.value=UINT32_MAX;
            if(scenario==2) r.value=0x12345678;
            if(scenario==3) r.value=offset*0x01010101u;
            if(scenario==4) {
                if(offset==0x1204) r.value=0xfff;
                if(offset==0x1208) r.value=0xffff;
                if(offset==0x120c) r.value=0x20000;
                if(offset==0x1210) r.value=(63u<<12)|(63u<<20);
            }
            registers.push_back(r);
        }
        const auto decoded=decodeAmdUmc(registers,0);
        assert(!decoded.error && decoded.values.size()==212);
        for(unsigned i=0;i<212;++i) {
            assert(decoded.values[i].id==i && !decoded.values[i].error);
            assert(decoded.values[i].encoded==originalValues[scenario][i]);
        }
    }
    // The original string search returned the first Tcl for BOTH display groups.
    // The rebuilt view retains both physical fields with stable IDs.
    assert(std::string(amdUmcFields()[32].name)=="Tcl" && amdUmcFields()[32].group==0);
    assert(std::string(amdUmcFields()[203].name)=="Tcl" && amdUmcFields()[203].group==11);
    assert(originalValues[4][32]==0 && originalValues[4][203]==63);
    const unsigned counts[]={7,12,14,15,18,20,17,22,10,27,33,17};
    for(unsigned g=0;g<12;++g) {
        unsigned count=0; for(const auto &f:amdUmcFields()) if(f.group==g) ++count;
        assert(count==counts[g]);
    }
}
void offlineBoundaries() {
    UmcRegister r; r.offset=0x204; r.value=34;
    const auto partial=decodeAmdUmc({r},0);
    assert(!partial.error && partial.values[32].encoded==34);
    assert(partial.values[203].error==-ENODATA && partial.values[203].encoded==0);
    assert(decodeAmdUmc({r,r},0).error==-EINVAL);
    r.offset=0x205; assert(decodeAmdUmc({r},0).error==-EINVAL);
    assert(decodeAmdUmc({},16).error==-EINVAL && amdUmcOffsets(16).empty());
    assert(decodeAmdUmc(std::vector<UmcRegister>(57),0).error==-EINVAL);
}
void refreshSelections() {
    for(unsigned slot=0;slot<16;++slot) {
        UmcRegister r; r.offset=0x260+(slot/4)*0x100+(slot%4)*4; r.value=(123u<<16)|456u;
        const auto d=decodeAmdUmc({r},slot);
        assert(!d.error && !d.values[99].error && !d.values[100].error);
        assert(d.values[99].encoded==123 && d.values[100].encoded==456);
        assert(d.values[100].offset==r.offset);
        assert(d.values[141].error==-ENODATA);
    }
}
struct Fake : HardwareBackend {
    bool amd=true;
    std::uint32_t signature=0x00b00f20, pciId=0x153a1022, index=0, clock=1200;
    unsigned cpuidCalls=0, failAt=UINT32_MAX;
    std::vector<Request> calls;
    std::atomic<bool> *cancel=nullptr;
    Reply execute(const Request &r) override {
        calls.push_back(r); Reply out;
        assert(r.space==Space::Pci && r.width==4 && r.bus==2 && r.device==3 && r.function==1);
        if(calls.size()==failAt) { out.error=-EACCES; out.value=UINT32_MAX; return out; }
        if(r.address==0) { assert(!r.write); out.value=pciId; return out; }
        if(r.address==0xe0) { assert(r.write); index=std::uint32_t(r.value); if(cancel) cancel->store(true); return out; }
        assert(r.address==0xe4 && !r.write);
        out.value=(index&0xfffff)==0x50200 ? clock : 0x12345678;
        return out;
    }
    CpuIdReply cpuid(unsigned cpu,std::uint32_t leaf,std::uint32_t subleaf) override {
        ++cpuidCalls; assert(cpu==7 && !subleaf); CpuIdReply r;
        if(!leaf) { r.words[0]=1; r.words[1]=amd?0x68747541:0x756e6547; r.words[3]=amd?0x69746e65:0x49656e69; r.words[2]=amd?0x444d4163:0x6c65746e; }
        if(leaf==1) r.words[0]=signature;
        return r;
    }
    Backend backend(Space) const override { return Backend::Module; }
};
struct Device {
    Fake *fake; HardwareService service; UmcTarget target;
    Device():fake(new Fake),service(std::unique_ptr<HardwareBackend>(fake)) {
        target.cpu=7; target.bus=2; target.device=3; target.function=1;
    }
    UmcSnapshot read() {
        UmcSnapshot result;
        service.transaction([&](HardwareSession &s) { result=readAmdUmc(s,target); return result.error; });
        return result;
    }
};
void identityGates() {
    Device d; d.target.bank=23;
    assert(d.read().error==-EINVAL && !d.fake->cpuidCalls && d.fake->calls.empty());
    d.target.bank=0; d.target.refreshSlot=16;
    assert(d.read().error==-EINVAL && d.fake->calls.empty());
    d.target.refreshSlot=0; d.fake->amd=false;
    assert(d.read().error==-ENOTSUP && d.fake->calls.empty());
    d.fake->amd=true; d.fake->signature=0x00a00f20;
    assert(d.read().error==-ENOTSUP && d.fake->calls.empty());
    d.fake->signature=0x00b00f20; d.fake->pciId=0x14801022;
    assert(d.read().error==-ENODEV && d.fake->calls.size()==1 && !d.fake->calls[0].write);
}
void explicitRead() {
    for(auto identity:{0x153a1022u,0x14d81022u}) {
        Device d; d.fake->pciId=identity; d.target.bank=22; d.target.refreshSlot=15;
        const auto r=d.read(); assert(!r.error && r.registers.size()==56 && r.decoded.values.size()==212);
        std::set<std::uint64_t> indices;
        for(const auto &request:d.fake->calls) if(request.write) indices.insert(request.value);
        assert(indices.size()==56 && d.fake->calls.size()==113);
        assert(indices.count(0x1650200) && indices.count(0x165056c) && indices.count(0x16505cc));
        assert(!indices.count(0x1650260));
    }
}
void failedReadsStop() {
    for(unsigned failAt=1;failAt<=113;++failAt) {
        Device d; d.fake->failAt=failAt;
        const auto r=d.read(); assert(r.error==-EACCES && r.decoded.values.empty());
        assert(d.fake->calls.size()==failAt);
    }
    for(auto value:{0u,65001u,65535u,UINT32_MAX}) {
        Device d; d.fake->clock=value; const auto r=d.read();
        assert(r.error==-ENODATA && r.decoded.values.empty() && d.fake->calls.size()==3);
    }
}
void cancellationStopsBeforeDataRead() {
    Device d; std::atomic<bool> cancelled{false}; d.fake->cancel=&cancelled;
    UmcSnapshot out;
    const auto error=d.service.transaction([&](HardwareSession &s) {
        out=readAmdUmc(s,d.target); return out.error;
    },10000,&cancelled);
    assert(error==-ECANCELED && d.fake->calls.size()==2 && out.decoded.values.empty());
}
void liveUnmapped0xFFFFFFFFGuard() {
    struct GraniteFake : HardwareBackend {
        Reply execute(const Request &r) override {
            Reply out;
            assert(r.space==Space::Pci && r.width==4);
            if(r.address==0) { out.value=0x14d81022u; return out; }
            if(r.address==0xe0) { assert(r.write); index=std::uint32_t(r.value); return out; }
            assert(r.address==0xe4 && !r.write);
            const std::uint32_t off = index & 0xffffu;
            if(off>=0x11acu && off<=0x121cu) { out.value=UINT32_MAX; return out; }
            switch(off) {
            case 0x200u: out.value=0x00050c80u; break; // 3200 MHz, GDM=1, Cmd2t=0
            case 0x204u: out.value=0x26263a20u; break; // CL32-38-38-58
            case 0x208u: out.value=0x0026009cu; break; // tRP=38, tRC=156
            case 0x230u: out.value=0x00c0ffffu; break; // tREFI=65535
            default: out.value=0x00000000u; break;
            }
            return out;
        }
        CpuIdReply cpuid(unsigned,std::uint32_t leaf,std::uint32_t) override {
            CpuIdReply r;
            if(!leaf) { r.words[0]=1; r.words[1]=0x68747541; r.words[3]=0x69746e65; r.words[2]=0x444d4163; }
            if(leaf==1) r.words[0]=0x00b40f40u; // Granite Ridge 1Ah/44h
            return r;
        }
        Backend backend(Space) const override { return Backend::Module; }
        std::uint32_t index=0;
    };
    HardwareService service(std::unique_ptr<HardwareBackend>(new GraniteFake));
    UmcTarget t; t.cpu=0; t.bank=0; t.refreshSlot=0;
    UmcSnapshot r;
    service.transaction([&](HardwareSession &s) { r=readAmdUmc(s,t); return r.error; });
    assert(!r.error && r.registers.size()==56 && r.decoded.values.size()==212);
    // Primary mapped fields decode cleanly
    assert(!r.decoded.values[28].error && !r.decoded.values[28].unmapped && r.decoded.values[28].encoded==3200);
    assert(!r.decoded.values[32].error && !r.decoded.values[32].unmapped && r.decoded.values[32].encoded==32);
    assert(!r.decoded.values[65].error && !r.decoded.values[65].unmapped && r.decoded.values[65].encoded==65535);
    // All 68 unmapped 0x11ac..0x121c fields marked unmapped & -ENODATA (no Tcl=63 / Txs=4095 garbage)
    unsigned unmappedCount=0;
    for(const auto &v:r.decoded.values) {
        if(v.offset>=0x11acu && v.offset<=0x121cu) {
            assert(v.unmapped && v.error==-ENODATA && v.encoded==0 && v.raw==UINT32_MAX);
            ++unmappedCount;
        } else {
            assert(!v.unmapped && !v.error);
        }
    }
    assert(unmappedCount==68);
    // Offline decodeAmdUmc still preserves pinned raw vectors while setting unmapped=true
    const auto offline=decodeAmdUmc(r.registers,0);
    assert(!offline.error && !offline.values[203].error && offline.values[203].unmapped && offline.values[203].encoded==63);
}
void amdUmcMemtimeAutoScanAndGuards() {
    struct VirtualClock final : R8Clock {
        std::uint64_t now=0;
        std::uint64_t nowUs() const override { return now; }
        int delayUs(std::uint32_t us) override { now+=us; return 0; }
    };
    struct MockSmnBus final : R8LowLevelBus {
        VirtualClock clk;
        std::uint32_t pci000=0x14d81022u;
        std::uint32_t smnIndex=0;
        std::map<std::uint32_t,std::uint32_t> smn;
        unsigned pciReads=0, pciWrites=0, smnE0Writes=0, smnE4Writes=0, memOps=0;
        int checkpoint() const override { return 0; }
        int ioRead(std::uint16_t,int,std::uint32_t &out) override { out=0; return -ENOTSUP; }
        int ioWrite(std::uint16_t,int,std::uint32_t) override { return -ENOTSUP; }
        int ecRead(std::uint8_t,std::uint8_t &out) override { out=0; return -ENOTSUP; }
        int ecWrite(std::uint8_t,std::uint8_t) override { return -ENOTSUP; }
        int memRead(std::uint64_t,int,std::uint64_t &out) override { ++memOps; out=0; return -ENOTSUP; }
        int memWrite(std::uint64_t,int,std::uint64_t) override { ++memOps; return -ENOTSUP; }
        int pciRead(unsigned b,unsigned d,unsigned f,std::uint16_t off,int,std::uint32_t &out) override {
            ++pciReads;
            if(b==0 && d==0 && f==0 && off==0) { out=pci000; return 0; }
            if(b==0 && d==0 && f==0 && off==0xe4) {
                const auto it=smn.find(smnIndex);
                out=(it!=smn.end()) ? it->second : UINT32_MAX;
                return 0;
            }
            out=UINT32_MAX; return 0;
        }
        int pciWrite(unsigned b,unsigned d,unsigned f,std::uint16_t off,int,std::uint32_t v) override {
            ++pciWrites;
            if(b==0 && d==0 && f==0 && off==0xe0) { ++smnE0Writes; smnIndex=v; return 0; }
            if(off==0xe4) ++smnE4Writes;
            return 0;
        }
        int msrRead(unsigned,std::uint32_t,std::uint64_t &out) override { out=0; return -ENOTSUP; }
        int msrWrite(unsigned,std::uint32_t,std::uint64_t) override { return -ENOTSUP; }
        CpuIdReply cpuid(unsigned,std::uint32_t,std::uint32_t) override { return CpuIdReply(); }
        R8Clock &clock() override { return clk; }
    };

    // 1. Invalid options rejected before any PCI access
    {
        MockSmnBus bus;
        AmdUmcMemtimeOptions bad; bad.explicitBank=true; bad.bank=23;
        assert(readAmdUmcMemtime(bus,bad).error==-EINVAL && bus.pciReads==0 && bus.pciWrites==0);
        bad=AmdUmcMemtimeOptions(); bad.explicitRefreshSlot=true; bad.refreshSlot=16;
        assert(readAmdUmcMemtime(bus,bad).error==-EINVAL && bus.pciReads==0);
        bad=AmdUmcMemtimeOptions(); bad.maxScanBanks=0;
        assert(readAmdUmcMemtime(bus,bad).error==-EINVAL && bus.pciReads==0);
    }

    // 2. Non-AMD host (Intel 0x8086 / invalid 0xFFFFFFFF) refused with -ENODEV and ZERO SMN/MMIO ops
    for(std::uint32_t id:{0x7d008086u,UINT32_MAX,0u}) {
        MockSmnBus bus; bus.pci000=id;
        const auto res=readAmdUmcMemtime(bus);
        assert(res.error==-ENODEV && bus.smnE0Writes==0 && bus.memOps==0);
    }

    // 3. Live 9950X3D2 Granite Ridge profile: banks 0 & 1 active, A2/B2 refresh slot 2 populated,
    //    banks 2..11 unmapped 0xFFFFFFFF
    {
        MockSmnBus bus;
        for(unsigned bank:{0u,1u}) {
            const std::uint32_t base=0x50000u + bank*0x100000u;
            bus.smn[base+0x200u]=0x00050c80u; // 3200 MHz, GearDownEn=1, Cmd2t=0
            bus.smn[base+0x204u]=0x26263a20u; // CL32, tRAS=58, tRCDRD=38, tRCDWR=38
            bus.smn[base+0x208u]=0x0026009cu; // tRP=38, tRC=156
            bus.smn[base+0x20cu]=0x18001008u; // tRTP=24, tRRD_L=16, tRRD_S=8
            bus.smn[base+0x210u]=0x00000020u; // tFAW=32
            bus.smn[base+0x214u]=0x0020081eu; // tWTR_L=32, tWTR_S=8, tCWL=30
            bus.smn[base+0x218u]=0x00000060u; // tWR=96
            bus.smn[base+0x230u]=0x00c0ffffu; // tREFI=65535
            bus.smn[base+0x260u]=0x00c00138u; // slot 0 unpopulated default (0x138)
            bus.smn[base+0x264u]=0x00c00138u; // slot 1 unpopulated default (0x138)
            bus.smn[base+0x268u]=0x020003b0u; // slot 2 populated: tRFC=944, tRFC2=512
            bus.smn[base+0x2c8u]=0x000001a0u; // tRFCsb=416
        }
        const auto res=readAmdUmcMemtime(bus);
        assert(!res.error && res.pciIdentity==0x14d81022u && res.banks.size()==2u);
        assert(res.primaryBank==0u && res.banks[0].bank==0u && res.banks[1].bank==1u);
        assert(res.refreshSlot==2u && res.refreshSlotAutoDetected && res.trfcValid);
        assert(res.mclkMhz==3200u && res.mtS==6400u);
        assert(res.tcl==32u && res.trcdrd==38u && res.trcdwr==38u && res.trp==38u && res.tras==58u && res.trc==156u);
        assert(res.tfaw==32u && res.trfc==944u && res.trfc2==512u && res.trfcsb==416u && res.trefi==65535u);
        assert(res.twr==96u && res.trtp==24u && res.trrdL==16u && res.trrdS==8u);
        assert(res.twtrL==32u && res.twtrS==8u && res.tcwl==30u);
        assert(res.gearDownEn && !res.cmd2t && res.unmappedRegistersSkipped==0u);
        assert(bus.smnE4Writes==0u && bus.memOps==0u);
    }

    // 4. Unmapped 0xFFFFFFFF timing register inside active bank skipped safely (no all-1s garbage)
    {
        MockSmnBus bus;
        bus.smn[0x50200u]=0x00050c80u;
        bus.smn[0x50204u]=0x26263a20u;
        // Leave 0x50214 and all refresh slots unmapped (0xFFFFFFFF)
        const auto res=readAmdUmcMemtime(bus);
        assert(!res.error && res.banks.size()==1u);
        assert(res.tcl==32u && res.twtrL==0u && res.twtrS==0u && res.tcwl==0u);
        assert(!res.trfcValid && res.trfc==0u && res.unmappedRegistersSkipped>=3u);
    }

    // 5. No active banks -> -ENODATA
    {
        MockSmnBus bus;
        const auto res=readAmdUmcMemtime(bus);
        assert(res.error==-ENODATA && res.banks.empty());
    }
}
struct TopologyFake : HardwareBackend {
    bool amd=true;
    unsigned calls=0,failAt=UINT32_MAX;
    std::uint32_t maximum=0x80000026;
    std::vector<std::array<std::uint32_t,4>> levels;
    TopologyFake() {
        // Sparse ID: socket 1, CCD 10, core 7, thread 1. Counts intentionally
        // exclude fused cores; shifts (not counts) determine identity.
        levels={{{1,2,0x100,0x1af}},{{4,12,0x201,0x1af}},
                {{4,12,0x302,0x1af}},{{8,144,0x403,0x1af}}};
    }
    Reply execute(const Request &) override { assert(false); return {}; }
    CpuIdReply cpuid(unsigned cpu,std::uint32_t leaf,std::uint32_t subleaf) override {
        assert(cpu==4095); CpuIdReply r;
        if(++calls==failAt) { r.error=-EACCES; return r; }
        if(!leaf) { r.words[0]=1; r.words[1]=amd?0x68747541:0x756e6547; r.words[3]=amd?0x69746e65:0x49656e69; r.words[2]=amd?0x444d4163:0x6c65746e; }
        else if(leaf==1) r.words[0]=0x00b00f20;
        else if(leaf==0x80000000) r.words[0]=maximum;
        else {
            assert(leaf==0x80000026);
            if(subleaf<levels.size()) for(unsigned i=0;i<4;++i) r.words[i]=levels[subleaf][i];
        }
        return r;
    }
    Backend backend(Space) const override { return Backend::Unavailable; }
};
AmdTopology topology(TopologyFake &fake) {
    // Borrowed test adapter; the owning service keeps its normal validation.
    struct Adapter : HardwareBackend {
        TopologyFake &f; explicit Adapter(TopologyFake &value):f(value) {}
        Reply execute(const Request &r) override { return f.execute(r); }
        CpuIdReply cpuid(unsigned c,std::uint32_t l,std::uint32_t sub) override { return f.cpuid(c,l,sub); }
        Backend backend(Space s) const override { return f.backend(s); }
    };
    HardwareService service{std::unique_ptr<HardwareBackend>(new Adapter(fake))};
    AmdTopology out; service.transaction([&](HardwareSession &s) { out=readAmdTopology(s,4095); return out.error; });
    return out;
}
void topologyUsesShiftsAndSparseIds() {
    TopologyFake fake; auto t=topology(fake);
    assert(!t.error && t.apicId==0x1af && t.socketId==1 && t.ccdInSocket==10 && t.coreInCcd==7 && t.threadInCore==1);
    assert(t.levels.size()==4 && t.levels[1].logicalCount==12 && t.levels[1].globalId==26);
    fake.levels={{{0,1,0x100,0}},{{3,8,0x201,0}},{{3,8,0x302,0}},{{3,8,0x403,0}}};
    t=topology(fake); assert(!t.error && !t.socketId && !t.ccdInSocket && !t.threadInCore);
}
void topologyRejectsMalformedAndUnavailableLeaves() {
    for(unsigned failure=1;failure<=8;++failure) {
        TopologyFake fake; fake.failAt=failure; const auto t=topology(fake);
        assert(t.error==-EACCES && fake.calls==failure);
    }
    for(unsigned variant=0;variant<9;++variant) {
        TopologyFake fake;
        switch(variant) {
        case 0: fake.amd=false; break;
        case 1: fake.maximum=0x80000025; break;
        case 2: fake.levels.clear(); break;
        case 3: fake.levels[1][0]=0; break;
        case 4: fake.levels[2][2]=0x202; break;
        case 5: fake.levels[3][2]=0x503; break;
        case 6: fake.levels[2][3]=0x1ae; break;
        case 7: fake.levels[1][1]=32; break;
        case 8: fake.levels[3][2]=0x402; break;
        }
        const auto t=topology(fake); assert(t.error && !t.socketId && !t.ccdInSocket && !t.coreInCcd);
    }
}
 AmdTopology l3Topology(amd_topology_fixture::Device &fake,bool include=true) {
    struct Adapter : HardwareBackend {
        amd_topology_fixture::Device &f;
        explicit Adapter(amd_topology_fixture::Device &value):f(value) {}
        Reply execute(const Request &r) override { return f.execute(r); }
        CpuIdReply cpuid(unsigned c,std::uint32_t l,std::uint32_t sub) override { return f.cpuid(c,l,sub); }
        Backend backend(Space s) const override { return f.backend(s); }
    };
    HardwareService service{std::unique_ptr<HardwareBackend>(new Adapter(fake))}; AmdTopology out;
    service.transaction([&](HardwareSession &s) { out=readAmdTopology(s,fake.expectedCpu,include); return out.error; });
    return out;
}
void topologyDistinguishesL3CapacityWithoutPmMapping() {
    for(unsigned ccd=0;ccd<2;++ccd) for(unsigned core=0;core<8;++core) for(unsigned thread=0;thread<2;++thread) {
        amd_topology_fixture::Device d; d.apic=0x80+(ccd<<4)+(core<<1)+thread;
        d.caches[2][1]=63u|((ccd?15u:47u)<<22);
        const auto t=l3Topology(d); assert(!t.error && t.l3Valid && !d.registerRequests);
        assert(t.socketId==4 && t.ccdInSocket==ccd && t.coreInCcd==core && t.threadInCore==thread);
        assert(t.ccdLevelType==2 && t.levels.size()==3);
        assert(t.l3.bytes==(ccd?32:96)*UINT64_C(1048576) && t.l3.cacheId==(d.apic>>4));
        assert(t.l3.sharingCapacity==16 && t.l3.sharingShift==4 && t.l3.subleaf==2);
        const auto json=amdTopologyJson(t);
        assert(json.find("\"pm_slot_mapping_verified\":false")!=std::string::npos);
        assert(json.find("\"ccd_level_type\":2")!=std::string::npos);
    }
    amd_topology_fixture::Device d; assert(!l3Topology(d,false).l3Valid && !d.l3Reads);
    // Missing-CCD fallback is model-specific, not a guess for every AMD CPU.
    for(unsigned mode=0;mode<4;++mode) {
        amd_topology_fixture::Device bad;
        if(mode==0) bad.signature=0x00b00f80; // Shimada still requires type 3
        if(mode==1) bad.signature=0x00a40f40; // family 19h, model 44h
        if(mode==2) bad.levels={{{1,2,0x100}},{{5,32,0x401}}};
        if(mode==3) bad.levels={{{1,2,0x100}},{{4,16,0x201}},{{5,16,0x302}},{{5,32,0x403}}};
        const auto t=l3Topology(bad); assert(t.error==-ENOTSUP && !t.l3Valid && !bad.registerRequests);
    }
    // Disabled SMT and sparse core IDs keep the APIC bit partition intact.
    amd_topology_fixture::Device single;
    single.apic=5; single.levels={{{0,1,0x100}},{{3,6,0x201}},{{3,6,0x402}}};
    single.caches[2][0]=3u|(3u<<5)|(7u<<14);
    const auto t=l3Topology(single);
    assert(!t.error && t.ccdLevelType==2 && t.ccdInSocket==0 && t.coreInCcd==5 && !t.threadInCore);
}
void topologyCacheFailuresDiscardGeometry() {
    amd_topology_fixture::Device good; assert(!l3Topology(good).error);
    for(unsigned fault=0;fault<good.calls;++fault) {
        amd_topology_fixture::Device d; d.failAt=fault; const auto t=l3Topology(d);
        assert(t.error==-EACCES && !t.l3Valid && !t.l3.bytes && d.calls==fault+1);
        assert(amdTopologyJson(t).find("\"l3\":null")!=std::string::npos);
    }
    for(unsigned mode=0;mode<8;++mode) {
        amd_topology_fixture::Device d;
        if(mode==0) d.extension=false;
        if(mode==1) d.caches.pop_back();
        if(mode==2) d.caches.push_back(d.caches.back());
        if(mode==3) d.caches[2][0]=3u|(3u<<5)|(31u<<14);
        if(mode==4) { d.caches[2][1]=UINT32_MAX; d.caches[2][2]=UINT32_MAX; }
        if(mode==5) d.caches[0][0]=4u|(1u<<5);
        if(mode==6) d.changeApic=true;
        if(mode==7) d.changeCache=true;
        const auto t=l3Topology(d); assert(t.error && !t.l3Valid && !t.l3.bytes);
    }
}
void topologyAcceptsPublished9950x3dLevels() {
    for(bool includeL3:{false,true}) for(unsigned captureCpu=0;captureCpu<32;++captureCpu) {
        amd_topology_fixture::Device d; amd_topology_fixture::published9950x3d(d,captureCpu);
        // Deliberately unrelated OS CPU numbering, never copied from APIC.
        d.expectedCpu=4095-7*captureCpu;
        const auto t=l3Topology(d,includeL3);
        assert(!t.error && t.redundantCcdLevel && t.ccdLevelType==3 && t.levels.size()==4);
        assert(t.cpu==d.expectedCpu && t.apicId==captureCpu && t.socketId==0);
        assert(t.ccdInSocket==captureCpu/16 && t.coreInCcd==(captureCpu%16)/2 && t.threadInCore==captureCpu%2);
        assert(t.l3Valid==includeL3 && !d.registerRequests);
        if(includeL3) assert(t.l3.subleaf==3 && t.l3.bytes==(captureCpu<16?100663296u:33554432u) && t.l3.cacheId==captureCpu/16);
        const auto json=amdTopologyJson(t);
        assert(json.find("\"redundant_ccd_level\":true")!=std::string::npos);
        assert(json.find("\"pm_slot_mapping_verified\":false")!=std::string::npos);
    }
    amd_topology_fixture::Device good; amd_topology_fixture::published9950x3d(good,31);
    assert(!l3Topology(good).error);
    for(unsigned fault=0;fault<good.calls;++fault) {
        amd_topology_fixture::Device d; amd_topology_fixture::published9950x3d(d,31); d.failAt=fault;
        const auto t=l3Topology(d); assert(t.error==-EACCES && !t.l3Valid && !d.registerRequests);
        const auto json=amdTopologyJson(t);
        assert(json.find("\"redundant_ccd_level\":null")!=std::string::npos && json.find("\"apic_id\":null")!=std::string::npos);
    }
    for(unsigned mode=0;mode<3;++mode) {
        amd_topology_fixture::Device d; amd_topology_fixture::published9950x3d(d,0);
        if(mode==0) d.levels[2][0]=5; // Type 3 boundary disagrees with Complex.
        if(mode==1) d.levels[1][1]=12; // Same boundary, different count.
        if(mode==2) { d.levels.erase(d.levels.begin()+1); d.levels[1][2]=0x301; d.levels[2][2]=0x402; }
        const auto t=l3Topology(d); assert(t.error==-ENOTSUP && !t.l3Valid && !d.registerRequests);
    }
}
void topologyCacheEnumerationBoundedAndSparse() {
    amd_topology_fixture::Device d;
    // assign may release the vector's storage before copying the fill value.
    const auto l1=d.caches.front(); d.caches.assign(8,l1);
    const auto bounded=l3Topology(d);
    if(bounded.error!=-ENOTSUP || d.calls>=20)
        std::cerr << "Unterminated cache enumeration: error=" << bounded.error << " calls=" << d.calls << '\n';
    assert(bounded.error==-ENOTSUP && d.calls<20);
    amd_topology_fixture::Device sparse; sparse.caches[2][0]=3u|(3u<<5)|(11u<<14);
    const auto t=l3Topology(sparse); assert(!t.error && t.l3.sharingCapacity==12 && t.l3.sharingShift==4 && t.l3.cacheId==1);
}
}
AmdTopologyCatalog catalogTopology(amd_topology_fixture::CatalogDevice &fake,const std::vector<unsigned> &cpus,bool include=true) {
    struct Adapter : HardwareBackend {
        amd_topology_fixture::CatalogDevice &f;
        explicit Adapter(amd_topology_fixture::CatalogDevice &v):f(v) {}
        Reply execute(const Request &r) override { return f.execute(r); }
        CpuIdReply cpuid(unsigned c,std::uint32_t l,std::uint32_t sub) override { return f.cpuid(c,l,sub); }
        Backend backend(Space s) const override { return f.backend(s); }
    };
    HardwareService service{std::unique_ptr<HardwareBackend>(new Adapter(fake))}; AmdTopologyCatalog out;
    service.transaction([&](HardwareSession &s) { out=readAmdTopologyCatalog(s,cpus,include); return out.error; });
    return out;
}
void topologyCatalogPreservesOsIdsAndCacheGroups() {
    const std::vector<unsigned> cpus={4095,0,130,7};
    amd_topology_fixture::CatalogDevice d(cpus);
    const std::uint32_t apics[]={0x91,0x80,0x90,0x81};
    for(unsigned i=0;i<cpus.size();++i) {
        d.devices[cpus[i]].apic=apics[i];
        d.devices[cpus[i]].caches[2][1]=63u|(((apics[i]&16)?15u:47u)<<22);
    }
    const auto t=catalogTopology(d,cpus); assert(!t.error && t.rechecked && t.cpus.size()==4 && !d.registerRequests);
    assert(t.requestedCpus==cpus);
    for(unsigned i=0;i<4;++i) {
        const auto &c=t.cpus[i]; assert(c.cpu==cpus[i] && c.apicId==apics[i]);
        assert(c.socketId==4 && c.ccdInSocket==((apics[i]>>4)&1) && c.coreInCcd==0 && c.threadInCore==(apics[i]&1));
        assert(c.l3.bytes==((apics[i]&16)?33554432u:100663296u));
    }
    const auto json=amdTopologyCatalogJson(t);
    assert(json.find("\"requested_cpus\":[4095,0,130,7]")!=std::string::npos);
    assert(json.find("\"pm_slot_mapping_verified\":false")!=std::string::npos);
    assert(json.find("\"complete\":true")!=std::string::npos);
    amd_topology_fixture::CatalogDevice noCache(cpus); const auto minimal=catalogTopology(noCache,cpus,false);
    assert(!minimal.error && minimal.rechecked);
    for(const auto &entry:noCache.devices) assert(!entry.second.l3Reads);
}
void topologyCatalogRejectsIncompleteAndChangingSets() {
    const std::vector<unsigned> cpus={7,130};
    amd_topology_fixture::CatalogDevice good(cpus); assert(!catalogTopology(good,cpus).error);
    for(unsigned fault=0;fault<good.calls;++fault) {
        amd_topology_fixture::CatalogDevice d(cpus); d.failAt=fault;
        const auto t=catalogTopology(d,cpus); assert(t.error==-EACCES && t.cpus.empty() && !t.rechecked && t.hasFailedCpu);
        assert(amdTopologyCatalogJson(t).find("\"cpus\":[]")!=std::string::npos);
    }
    for(unsigned mode=0;mode<5;++mode) {
        amd_topology_fixture::CatalogDevice d(cpus);
        if(mode==0) d.devices[130].apic=d.devices[7].apic;
        if(mode==1) d.devices[130].caches[2][1]=63u|(15u<<22);
        if(mode==2) d.devices[130].signature^=1;
        if(mode==3) d.devices[130].levels[2][0]=6;
        if(mode==4) d.changeCpu=7;
        const auto t=catalogTopology(d,cpus); assert(t.error && t.cpus.empty() && !t.rechecked);
        if(mode==4) assert(t.error==-EAGAIN && d.changed);
    }
    for(const auto &invalid:std::vector<std::vector<unsigned>>{{},{7,7},{1048576},std::vector<unsigned>(4097,0)}) {
        amd_topology_fixture::CatalogDevice d(cpus); const auto t=catalogTopology(d,invalid);
        assert(t.error==-EINVAL && t.cpus.empty() && !d.calls);
    }
}
void topologyCatalogPreservesPublished9950x3dBoundaries() {
    std::vector<unsigned> cpus;
    for(unsigned i=0;i<32;++i) cpus.push_back(4095-7*i);
    amd_topology_fixture::CatalogDevice d(cpus);
    for(unsigned i=0;i<32;++i) amd_topology_fixture::published9950x3d(d.devices.at(cpus[i]),31-i);
    const auto t=catalogTopology(d,cpus);
    assert(!t.error && t.rechecked && t.cpus.size()==32 && !d.registerRequests);
    for(unsigned i=0;i<32;++i) {
        const auto &c=t.cpus[i]; assert(c.cpu==cpus[i] && c.apicId==31-i && c.redundantCcdLevel);
        assert(c.l3.bytes==(i<16?33554432u:100663296u));
    }
    d.devices.at(cpus.back()).levels[1][1]=12;
    const auto bad=catalogTopology(d,cpus);
    assert(bad.error==-ENOTSUP && bad.cpus.empty() && !bad.rechecked && bad.failedCpu==cpus.back());
}
int main() {
    originalVectors(); offlineBoundaries(); refreshSelections(); identityGates(); explicitRead();
    failedReadsStop(); cancellationStopsBeforeDataRead();
    liveUnmapped0xFFFFFFFFGuard(); amdUmcMemtimeAutoScanAndGuards();
    topologyUsesShiftsAndSparseIds(); topologyRejectsMalformedAndUnavailableLeaves();
    topologyDistinguishesL3CapacityWithoutPmMapping(); topologyCacheFailuresDiscardGeometry(); topologyCacheEnumerationBoundedAndSparse();
    topologyCatalogPreservesOsIdsAndCacheGroups(); topologyCatalogRejectsIncompleteAndChangingSets();
    topologyAcceptsPublished9950x3dLevels(); topologyCatalogPreservesPublished9950x3dBoundaries();
    std::cout << "18 memory and topology scenario groups passed\n";
}
