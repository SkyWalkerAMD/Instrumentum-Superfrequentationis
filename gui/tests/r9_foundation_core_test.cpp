// SPDX-License-Identifier: GPL-2.0-only
#include "r9_live_transport.h"
#include "r9_parity_catalog.h"

#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace octool::core;

namespace {

class VirtualClock final : public R8Clock {
public:
    VirtualClock() : now_(1000u), delays_(0u) {}
    std::uint64_t nowUs() const override { return now_.load(); }
    int delayUs(std::uint32_t us) override {
        now_.fetch_add(us);
        delays_.fetch_add(1u);
        return 0;
    }
    unsigned delayCount() const { return delays_.load(); }

private:
    std::atomic<std::uint64_t> now_;
    std::atomic<unsigned> delays_;
};

void testNullCallbacksReturnEacces() {
    R9CallbackLowLevelBus bus(nullptr, nullptr);

    assert(bus.checkpoint() == -EACCES);

    std::uint32_t u32 = 0xdeadbeefu;
    std::uint8_t u8 = 0xaau;
    std::uint64_t u64 = 0x123456789abcdef0ULL;

    assert(bus.ioRead(0x66u, 1, u32) == -EACCES && u32 == 0u);
    assert(bus.ioWrite(0x66u, 1, 0x80u) == -EACCES);
    assert(bus.ecRead(0x10u, u8) == -EACCES && u8 == 0u);
    assert(bus.ecWrite(0x10u, 0x55u) == -EACCES);
    assert(bus.memRead(0xfed10000ULL, 4, u64) == -EACCES && u64 == 0ULL);
    assert(bus.memWrite(0xfed10000ULL, 4, 0x1234u) == -EACCES);
    assert(bus.pciRead(0u, 0x1fu, 4u, 0x10u, 4, u32) == -EACCES && u32 == 0u);
    assert(bus.pciWrite(0u, 0x1fu, 4u, 0x10u, 4, 0x55u) == -EACCES);
    assert(bus.msrRead(0u, 0x150u, u64) == -EACCES && u64 == 0ULL);
    assert(bus.msrWrite(0u, 0x150u, 0x99u) == -EACCES);

    const CpuIdReply cid = bus.cpuid(0u, 1u, 0u);
    assert(cid.error == -EACCES);
    assert(cid.words[0] == 0u && cid.words[1] == 0u && cid.words[2] == 0u && cid.words[3] == 0u);

    // Default clock is a valid R8SystemClock.
    assert(bus.clock().delayUs(0u) == 0);
}

void testPartialCallbacksAndCheckpoint() {
    std::atomic<unsigned> execCalls(0u);
    std::atomic<unsigned> cpuidCalls(0u);

    // Exec only, no CpuId callback.
    R9CallbackLowLevelBus execOnly(
        [&](const Request &req) -> Reply {
            execCalls.fetch_add(1u);
            Reply r;
            r.value = req.address + 1u;
            return r;
        },
        R9CallbackLowLevelBus::CpuIdFn());
    assert(execOnly.checkpoint() == 0);
    std::uint32_t v = 0;
    assert(execOnly.ioRead(0x80u, 1, v) == 0 && v == 0x81u);
    assert(execOnly.cpuid(0u, 0u, 0u).error == -EACCES);
    assert(execCalls.load() == 1u);

    // CpuId only, no Exec callback.
    R9CallbackLowLevelBus cpuidOnly(
        R9CallbackLowLevelBus::ExecFn(),
        [&](unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf) -> CpuIdReply {
            cpuidCalls.fetch_add(1u);
            CpuIdReply r;
            r.words[0] = cpu;
            r.words[1] = leaf;
            r.words[2] = subleaf;
            r.words[3] = 0x5a5au;
            return r;
        });
    assert(cpuidOnly.checkpoint() == 0);
    assert(cpuidOnly.ioRead(0x80u, 1, v) == -EACCES);
    const CpuIdReply cid = cpuidOnly.cpuid(3u, 0x0bu, 1u);
    assert(cid.error == 0 && cid.words[0] == 3u && cid.words[1] == 0x0bu &&
           cid.words[2] == 1u && cid.words[3] == 0x5a5au);
    assert(cpuidCalls.load() == 1u);

    // Checkpoint cancellation short-circuits before callbacks execute.
    std::atomic<bool> cancelled(true);
    std::atomic<unsigned> blockedCalls(0u);
    R9CallbackLowLevelBus guarded(
        [&](const Request &) -> Reply {
            blockedCalls.fetch_add(1u);
            return Reply();
        },
        [&](unsigned, std::uint32_t, std::uint32_t) -> CpuIdReply {
            blockedCalls.fetch_add(1u);
            return CpuIdReply();
        },
        [&]() -> int { return cancelled.load() ? -ECANCELED : 0; });

    assert(guarded.checkpoint() == -ECANCELED);
    assert(guarded.ioRead(0x80u, 1, v) == -ECANCELED);
    assert(guarded.ioWrite(0x80u, 1, 1u) == -ECANCELED);
    assert(guarded.cpuid(0u, 0u, 0u).error == -ECANCELED);
    assert(blockedCalls.load() == 0u);

    cancelled.store(false);
    assert(guarded.checkpoint() == 0);
    assert(guarded.ioRead(0x80u, 1, v) == 0);
    assert(blockedCalls.load() == 1u);
}

void testAllFiveSpacesAndCpuIdRouting() {
    std::vector<Request> log;
    auto vclock = std::make_shared<VirtualClock>();
    bool injectError = false;

    R9CallbackLowLevelBus bus(
        [&](const Request &req) -> Reply {
            log.push_back(req);
            Reply r;
            if (injectError) {
                r.error = -EIO;
                r.value = 0xfeedfaceULL;
                return r;
            }
            if (!req.write) {
                switch (req.space) {
                case Space::Io: r.value = 0x12345678ULL; break;
                case Space::Ec: r.value = 0xabULL; break;
                case Space::Memory: r.value = 0x0102030405060708ULL; break;
                case Space::Pci: r.value = 0x80866e23ULL; break;
                case Space::Msr: r.value = 0xdeadbeefcafebabeULL; break;
                }
            } else {
                r.value = req.value;
            }
            return r;
        },
        [&](unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf) -> CpuIdReply {
            CpuIdReply r;
            if (injectError) {
                r.error = -ENODEV;
                r.words[0] = 0x1111u;
                return r;
            }
            r.words[0] = cpu + 10u;
            r.words[1] = leaf;
            r.words[2] = subleaf;
            r.words[3] = 0x42u;
            return r;
        },
        R9CallbackLowLevelBus::CheckpointFn(),
        vclock);

    // 1. Space::Io
    std::uint32_t ioVal = 0;
    assert(bus.ioRead(0xefa0u, 2, ioVal) == 0 && ioVal == 0x12345678u);
    assert(log.back().space == Space::Io && !log.back().write &&
           log.back().address == 0xefa0u && log.back().width == 2);
    assert(bus.ioWrite(0xefa4u, 4, 0xaa55u) == 0);
    assert(log.back().space == Space::Io && log.back().write &&
           log.back().address == 0xefa4u && log.back().width == 4 && log.back().value == 0xaa55u);

    // 2. Space::Ec
    std::uint8_t ecVal = 0;
    assert(bus.ecRead(0x40u, ecVal) == 0 && ecVal == 0xabu);
    assert(log.back().space == Space::Ec && !log.back().write &&
           log.back().address == 0x40u && log.back().width == 1);
    assert(bus.ecWrite(0x41u, 0x7fu) == 0);
    assert(log.back().space == Space::Ec && log.back().write &&
           log.back().address == 0x41u && log.back().width == 1 && log.back().value == 0x7fu);

    // 3. Space::Memory
    std::uint64_t memVal = 0;
    assert(bus.memRead(0x2000029b000ULL, 8, memVal) == 0 && memVal == 0x0102030405060708ULL);
    assert(log.back().space == Space::Memory && !log.back().write &&
           log.back().address == 0x2000029b000ULL && log.back().width == 8);
    assert(bus.memWrite(0xfed15da0ULL, 4, 0x80000022u) == 0);
    assert(log.back().space == Space::Memory && log.back().write &&
           log.back().address == 0xfed15da0ULL && log.back().width == 4 && log.back().value == 0x80000022u);

    // 4. Space::Pci
    std::uint32_t pciVal = 0;
    assert(bus.pciRead(0x80u, 0x15u, 2u, 0x10u, 4, pciVal) == 0 && pciVal == 0x80866e23u);
    assert(log.back().space == Space::Pci && !log.back().write &&
           log.back().bus == 0x80u && log.back().device == 0x15u &&
           log.back().function == 2u && log.back().address == 0x10u && log.back().width == 4);
    assert(bus.pciWrite(0u, 0x1fu, 4u, 0x04u, 2, 0x0007u) == 0);
    assert(log.back().space == Space::Pci && log.back().write &&
           log.back().bus == 0u && log.back().device == 0x1fu &&
           log.back().function == 4u && log.back().address == 0x04u &&
           log.back().width == 2 && log.back().value == 0x0007u);

    // 5. Space::Msr
    std::uint64_t msrVal = 0;
    assert(bus.msrRead(7u, 0x150u, msrVal) == 0 && msrVal == 0xdeadbeefcafebabeULL);
    assert(log.back().space == Space::Msr && !log.back().write &&
           log.back().cpu == 7u && log.back().address == 0x150u && log.back().width == 8);
    assert(bus.msrWrite(12u, 0x199u, 0x3200ULL) == 0);
    assert(log.back().space == Space::Msr && log.back().write &&
           log.back().cpu == 12u && log.back().address == 0x199u &&
           log.back().width == 8 && log.back().value == 0x3200ULL);

    // 6. CpuId
    const CpuIdReply cid = bus.cpuid(5u, 0x80000001u, 2u);
    assert(cid.error == 0 && cid.words[0] == 15u && cid.words[1] == 0x80000001u &&
           cid.words[2] == 2u && cid.words[3] == 0x42u);

    // 7. Error propagation zeros output values
    injectError = true;
    ioVal = 99u;
    assert(bus.ioRead(0x80u, 1, ioVal) == -EIO && ioVal == 0u);
    msrVal = 99u;
    assert(bus.msrRead(0u, 0x150u, msrVal) == -EIO && msrVal == 0u);
    const CpuIdReply badCid = bus.cpuid(0u, 1u, 0u);
    assert(badCid.error == -ENODEV && badCid.words[0] == 0u);

    // 8. Virtual clock check
    assert(bus.clock().nowUs() == 1000u);
    assert(bus.clock().delayUs(50u) == 0);
    assert(bus.clock().nowUs() == 1050u && vclock->delayCount() == 1u);
}

void testCallbackBusThreadSafety() {
    std::atomic<unsigned> totalOps(0u);
    auto vclock = std::make_shared<VirtualClock>();
    R9CallbackLowLevelBus bus(
        [&](const Request &req) -> Reply {
            totalOps.fetch_add(1u);
            Reply r;
            r.value = req.address ^ 0x55u;
            return r;
        },
        [&](unsigned cpu, std::uint32_t leaf, std::uint32_t) -> CpuIdReply {
            totalOps.fetch_add(1u);
            CpuIdReply r;
            r.words[0] = cpu;
            r.words[1] = leaf;
            return r;
        },
        R9CallbackLowLevelBus::CheckpointFn(),
        vclock);

    std::vector<std::thread> workers;
    for (unsigned t = 0; t < 4u; ++t) {
        workers.emplace_back([&, t]() {
            for (unsigned i = 0; i < 100u; ++i) {
                std::uint64_t val = 0;
                assert(bus.msrRead(t, 0x100u + i, val) == 0);
                assert(val == ((0x100u + i) ^ 0x55u));
                const CpuIdReply c = bus.cpuid(t, i, 0u);
                assert(c.error == 0 && c.words[0] == t && c.words[1] == i);
            }
        });
    }
    for (std::size_t i = 0; i < workers.size(); ++i) workers[i].join();
    assert(totalOps.load() == 800u);
}

void testLiveTransportBundleAndLifetime() {
    std::atomic<unsigned> hwCalls(0u);
    auto vclock = std::make_shared<VirtualClock>();

    R9LiveTransportConfig cfg;
    cfg.ecConfig.cmdPort = 0x66u;
    cfg.ecConfig.dataPort = 0x62u;
    cfg.ecConfig.limits.maxStatusPolls = 10u;
    cfg.ecConfig.limits.pollDelayUs = 1u;
    cfg.mbSmbConfig.ioBase = 0xefa0u;
    cfg.nvlI2cConfig.mmioBase = 0x000002000029b000ULL;

    std::shared_ptr<R8EcTransport> detachedEc;
    std::shared_ptr<R8SmbusI2cTransport> detachedMbSmb;
    std::shared_ptr<R8SmbusI2cTransport> detachedNvlI2c;

    {
        R9LiveTransportBundle bundle = makeR9LiveTransportBundle(
            [&](const Request &req) -> Reply {
                hwCalls.fetch_add(1u);
                Reply r;
                if (req.space == Space::Io && !req.write && req.address == 0x66u) {
                    // OBF=1 (0x01), IBF=0 (0x00) so EC port poll completes immediately.
                    r.value = 0x01u;
                } else if (req.space == Space::Io && !req.write && req.address == 0x62u) {
                    r.value = 0x5au;
                } else if (req.space == Space::Io && !req.write && req.address == 0xefa0u) {
                    // Intel PCH SMBus INTR (0x02) completion.
                    r.value = 0x02u;
                } else if (req.space == Space::Io && !req.write && req.address == 0xefa5u) {
                    r.value = 0x3cu;
                } else {
                    r.value = 0u;
                }
                return r;
            },
            [](unsigned, std::uint32_t, std::uint32_t) -> CpuIdReply {
                return CpuIdReply();
            },
            R9CallbackLowLevelBus::CheckpointFn(),
            cfg,
            vclock);

        // Construction MUST perform zero hardware I/O.
        assert(hwCalls.load() == 0u);
        assert(bundle.hasLowLevel());
        assert(bundle.clock != nullptr);
        assert(bundle.lowLevel != nullptr);
        assert(bundle.ecPort != nullptr);
        assert(bundle.ec != nullptr);
        assert(bundle.ecSmbusConcrete != nullptr);
        assert(bundle.ecSmbus != nullptr);
        assert(bundle.mbSmbConcrete != nullptr);
        assert(bundle.mbSmb != nullptr);
        assert(bundle.nvlI2cConcrete != nullptr);
        assert(bundle.nvlI2c != nullptr);

        // Optional OS-device pointers default null in pure portable core.
        assert(bundle.serial == nullptr);
        assert(bundle.cryo == nullptr);
        assert(bundle.whea == nullptr);
        assert(bundle.igcl == nullptr);
        assert(bundle.i2cDev == nullptr);

        const R8VrmFactoryDeps deps = bundle.makeVrmFactoryDeps(true);
        assert(deps.ec == bundle.ec.get());
        assert(deps.ecPort == bundle.ecPort.get());
        assert(deps.ecSmbus == bundle.ecSmbus.get());
        assert(deps.ecSmbusConcrete == bundle.ecSmbusConcrete.get());
        assert(deps.nvlI2c == bundle.nvlI2c.get());
        assert(deps.mbSmb == bundle.mbSmb.get());
        assert(deps.isStrixHalo);

        // Keep only subset shared_ptrs after bundle scope ends to verify aliasing ownership.
        detachedEc = bundle.ec;
        detachedMbSmb = bundle.mbSmb;
        detachedNvlI2c = bundle.nvlI2c;
    }

    // `bundle` is destroyed, yet graph owner must stay alive via aliased shared_ptrs.
    std::uint8_t ecByte = 0;
    assert(detachedEc->readEcRamByte(2u, 0x0bu, ecByte) == 0);
    assert(ecByte == 0x5au);
    assert(hwCalls.load() > 0u);

    std::uint8_t smbByte = 0;
    assert(detachedMbSmb->readByte(0x20u, 0x01u, smbByte) == 0);
    assert(smbByte == 0x3cu);

    assert(detachedNvlI2c->resetController() == 0);

    // Null bus produces safe empty bundle.
    const R9LiveTransportBundle empty = makeR9LiveTransportBundleFromBus(std::shared_ptr<R8LowLevelBus>());
    assert(!empty.hasLowLevel());
    assert(empty.ec == nullptr && empty.ecSmbus == nullptr && empty.mbSmb == nullptr && empty.nvlI2c == nullptr);
}

void testParityCatalogInvariants() {
    const std::vector<R9ParityEntry> &entries = listR9ParityEntries();
    assert(entries.size() == 27u);

    std::set<std::string> featureIds;
    std::set<std::string> guiObjects;
    std::set<std::string> cliCommands;
    std::set<std::string> domains;
    bool seenReadOnly = false;
    bool seenApply = false;
    bool seenHardBlocked = false;

    for (std::size_t i = 0; i < entries.size(); ++i) {
        const R9ParityEntry &e = entries[i];
        assert(!e.featureId.empty());
        assert(!e.domain.empty());
        assert(!e.title.empty());
        assert(!e.guiTabGroup.empty());
        assert(!e.guiObjectName.empty());
        assert(!e.cliCommand.empty());
        assert(e.cliCommand.compare(0, 3, "r9-") == 0);
        assert(!e.cliSubcommands.empty());

        // Strict uniqueness across entire catalog.
        assert(featureIds.insert(e.featureId).second);
        assert(guiObjects.insert(e.guiObjectName).second);
        assert(cliCommands.insert(e.cliCommand).second);
        domains.insert(e.domain);

        // Non-empty unique subcommands per entry.
        std::set<std::string> subs;
        for (std::size_t j = 0; j < e.cliSubcommands.size(); ++j) {
            assert(!e.cliSubcommands[j].empty());
            assert(subs.insert(e.cliSubcommands[j]).second);
        }

        // Exact lookup parity.
        assert(findR9ParityByFeatureId(e.featureId) == &e);
        assert(findR9ParityByCliCommand(e.cliCommand) == &e);
        assert(findR9ParityByGuiObject(e.guiObjectName) == &e);

        if (e.safety == R9WriteSafety::ReadOnly) {
            seenReadOnly = true;
            assert(std::string(r9WriteSafetyName(e.safety)) == "read_only");
        } else if (e.safety == R9WriteSafety::ExplicitApplyConfirm) {
            seenApply = true;
            assert(std::string(r9WriteSafetyName(e.safety)) == "explicit_apply_confirm");
        } else if (e.safety == R9WriteSafety::HardBlocked) {
            seenHardBlocked = true;
            assert(std::string(r9WriteSafetyName(e.safety)) == "hard_blocked");
        }
    }

    assert(seenReadOnly && seenApply && seenHardBlocked);

    // Every domain D01..D13 MUST be represented, and nothing outside D01..D13.
    const char *const kExpectedDomains[13] = {
        "D01", "D02", "D03", "D04", "D05", "D06", "D07",
        "D08", "D09", "D10", "D11", "D12", "D13"
    };
    assert(domains.size() == 13u);
    for (int i = 0; i < 13; ++i) {
        const std::string dom(kExpectedDomains[i]);
        assert(domains.count(dom) == 1u);
        assert(!listR9ParityByDomain(dom).empty());
    }

    // D01 (9) + D02 (4) == all 13 R8.3 panels individually represented.
    assert(listR9ParityByDomain("D01").size() == 9u);
    assert(listR9ParityByDomain("D02").size() == 4u);

    // H01 invariant: Flash EC is permanently HardBlocked on live hardware.
    const R9ParityEntry *flashec = findR9ParityByFeatureId("r9.d05.flashec");
    assert(flashec != nullptr);
    assert(flashec->safety == R9WriteSafety::HardBlocked);
    assert(!flashec->supportsLive && flashec->supportsOffline);

    // Unknown lookups return null/empty cleanly.
    assert(findR9ParityByFeatureId("r9.does.not.exist") == nullptr);
    assert(findR9ParityByCliCommand("r9-nonexistent") == nullptr);
    assert(findR9ParityByGuiObject("r9NonexistentPanel") == nullptr);
    assert(listR9ParityByDomain("D99").empty());
}

} // namespace

int main() {
    testNullCallbacksReturnEacces();
    testPartialCallbacksAndCheckpoint();
    testAllFiveSpacesAndCpuIdRouting();
    testCallbackBusThreadSafety();
    testLiveTransportBundleAndLifetime();
    testParityCatalogInvariants();
    std::cout << "r9_foundation_core_test: ALL PASS ("
              << listR9ParityEntries().size() << " parity entries across 13 domains)\n";
    return 0;
}
