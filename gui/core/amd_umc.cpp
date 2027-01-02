// SPDX-License-Identifier: GPL-2.0-only
#include "amd_umc.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <map>
#include <thread>

namespace octool { namespace core {
namespace {
std::uint32_t slotDelta(unsigned slot) {
    return (slot / 4u) * 0x100u + (slot % 4u) * 4u;
}
std::uint32_t effectiveOffset(const UmcField &f, unsigned slot) {
    return f.offset + ((f.offset == 0x260 || f.offset == 0x2c0) ? slotDelta(slot) : 0u);
}
Request pci(const UmcTarget &t, unsigned offset) {
    Request r; r.space=Space::Pci; r.width=4; r.bus=t.bus; r.device=t.device;
    r.function=t.function; r.address=offset; return r;
}
Reply indirect(HardwareSession &s, const UmcTarget &t, std::uint32_t offset) {
    auto r=pci(t,0xe0); r.write=true; r.value=0x50000+t.bank*0x100000+offset;
    auto result=s.execute(r); if(result.error) return result;
    std::this_thread::sleep_for(std::chrono::milliseconds(4));
    return s.execute(pci(t,0xe4));
}
int readSmnDword(R8LowLevelBus &bus,
                 const AmdUmcMemtimeOptions &opts,
                 std::uint32_t smnAddr,
                 std::uint32_t &out) {
    out = 0u;
    int rc = bus.checkpoint();
    if (rc != 0) return rc;
    // E0 SMN index write; E4 data register is strictly read-only.
    rc = bus.pciWrite(opts.pciBus, opts.pciDevice, opts.pciFunction, 0xE0u, 4, smnAddr);
    if (rc != 0) return rc;
    if (opts.smnDelayUs > 0u) {
        rc = bus.clock().delayUs(opts.smnDelayUs);
        if (rc != 0) return rc;
    }
    rc = bus.checkpoint();
    if (rc != 0) return rc;
    return bus.pciRead(opts.pciBus, opts.pciDevice, opts.pciFunction, 0xE4u, 4, out);
}
bool isPopulatedRefreshWord(std::uint32_t raw) {
    if (isUmcRegisterUnmapped(raw)) return false;
    const std::uint32_t trfc = raw & 0xFFFu;
    // ELF AMD_UMC (0x26a9f8..0x26ab0a): unpopulated slots hold reset default 0x138 (312).
    return (trfc != 0x138u && trfc != 0u);
}
}
bool isUmcRegisterUnmapped(std::uint32_t raw) {
    return raw == UINT32_MAX;
}
const std::vector<UmcField> &amdUmcFields() {
    // Generated from the fixed original ELF, with unique occurrence binding.
    // See analysis/contracts/amd-umc-fields.json and docs/amd-umc-recovery.md.
    static const std::vector<UmcField> fields = {
#include "amd_umc_fields.inc"
    };
    return fields;
}
const char *amdUmcGroupName(unsigned group) {
    static const char *const names[] = {"Clock / primary", "Refresh / activation", "Turnaround",
        "Precharge / mode", "Power / PHY latency", "Clock / power policy", "Self refresh / mode",
        "Refresh policy", "Alerts / delays", "PHY / WCK", "Clock bypass / states", "DF / alternate fields"};
    return group < 12 ? names[group] : "Unknown";
}
std::vector<std::uint32_t> amdUmcOffsets(unsigned slot) {
    std::vector<std::uint32_t> out;
    if(slot>15) return out;
    for(const auto &f:amdUmcFields()) out.push_back(effectiveOffset(f,slot));
    std::sort(out.begin(),out.end());
    out.erase(std::unique(out.begin(),out.end()),out.end());
    return out;
}
UmcDecode decodeAmdUmc(const std::vector<UmcRegister> &registers,unsigned slot) {
    UmcDecode out;
    if(slot>15 || registers.size()>56) { out.error=-EINVAL; return out; }
    const auto offsets=amdUmcOffsets(slot);
    std::map<std::uint32_t,std::uint32_t> raw;
    for(const auto &r:registers) {
        if(!std::binary_search(offsets.begin(),offsets.end(),r.offset) || !raw.emplace(r.offset,r.value).second) {
            out.error=-EINVAL; return out;
        }
    }
    for(const auto &f:amdUmcFields()) {
        UmcValue v; v.id=f.id; v.offset=effectiveOffset(f,slot);
        const auto it=raw.find(v.offset);
        if(it==raw.end()) v.error=-ENODATA;
        else {
            v.raw=it->second;
            v.unmapped=isUmcRegisterUnmapped(v.raw);
            v.encoded=std::uint32_t((std::uint64_t(v.raw)>>f.low)&((UINT64_C(1)<<(f.high-f.low+1))-1));
        }
        out.values.push_back(v);
    }
    return out;
}
UmcSnapshot readAmdUmc(HardwareSession &s,const UmcTarget &t) {
    UmcSnapshot out; out.target=t;
    // The legacy search reaches these encoded banks; the user selects one.
    // Presence is not inferred from an OS CPU, DIMM label or marketing name.
    if(t.bank>22 || t.refreshSlot>15 || validateRequest(pci(t,0))!=ValidationError::None) {
        out.error=-EINVAL; return out;
    }
    out.identity=identifyCpu(s,t.cpu);
    if((out.error=out.identity.error)) return out;
    if(!out.identity.amd || out.identity.family!=0x1a) { out.error=-ENOTSUP; return out; }
    auto r=s.execute(pci(t,0)); if((out.error=r.error)) return out;
    out.pciIdentity=std::uint32_t(r.value);
    if(out.pciIdentity!=0x153a1022 && out.pciIdentity!=0x14d81022) { out.error=-ENODEV; return out; }
    r=indirect(s,t,0x200); if((out.error=r.error)) return out;
    const auto clock=std::uint32_t(r.value);
    if(clock==UINT32_MAX || !(clock&0xffff) || (clock&0xffff)>65000) { out.error=-ENODATA; return out; }
    for(auto offset:amdUmcOffsets(t.refreshSlot)) {
        UmcRegister reg; reg.offset=offset;
        if(offset==0x200) reg.value=clock;
        else {
            r=indirect(s,t,offset); if((out.error=r.error)) return out;
            reg.value=std::uint32_t(r.value);
        }
        out.registers.push_back(reg);
    }
    out.decoded=decodeAmdUmc(out.registers,t.refreshSlot);
    if (!out.decoded.error) {
        // Guard live unmapped 0xFFFFFFFF registers (e.g. Granite Ridge 0x11ac..0x121c)
        // so live reads do not emit garbage all-1s fields (Tcl=63, Txs=4095) while
        // preserving full 56-register raw evidence in out.registers.
        for (auto &v : out.decoded.values) {
            if (!v.error && v.unmapped) {
                v.error = -ENODATA;
                v.encoded = 0u;
            }
        }
    }
    out.error=out.decoded.error;
    return out;
}
AmdUmcMemtimeSnapshot readAmdUmcMemtime(R8LowLevelBus &bus, const AmdUmcMemtimeOptions &opts) {
    AmdUmcMemtimeSnapshot out;
    if (opts.pciBus > 255u || opts.pciDevice > 31u || opts.pciFunction > 7u ||
        (opts.explicitBank && opts.bank > 22u) ||
        (opts.explicitRefreshSlot && opts.refreshSlot > 15u) ||
        (!opts.explicitBank && (opts.maxScanBanks == 0u || opts.maxScanBanks > 23u))) {
        out.error = -EINVAL;
        return out;
    }

    int rc = bus.checkpoint();
    if (rc != 0) {
        out.error = rc;
        return out;
    }

    std::uint32_t pciId = 0u;
    rc = bus.pciRead(opts.pciBus, opts.pciDevice, opts.pciFunction, 0x00u, 4, pciId);
    if (rc != 0) {
        out.error = rc;
        return out;
    }
    out.pciIdentity = pciId;
    const std::uint16_t vendor = static_cast<std::uint16_t>(pciId & 0xFFFFu);
    if (pciId == UINT32_MAX || vendor != 0x1022u) {
        out.error = -ENODEV;
        return out;
    }

    const unsigned firstBank = opts.explicitBank ? opts.bank : 0u;
    const unsigned endBank = opts.explicitBank ? (opts.bank + 1u) : opts.maxScanBanks;

    for (unsigned bank = firstBank; bank < endBank; ++bank) {
        const std::uint32_t bankBase = 0x50000u + bank * 0x100000u;
        std::uint32_t clockReg = 0u;
        rc = readSmnDword(bus, opts, bankBase + 0x200u, clockReg);
        if (rc != 0) {
            out.error = rc;
            out.banks.clear();
            return out;
        }
        const std::uint32_t mclk = clockReg & 0xFFFFu;
        if (isUmcRegisterUnmapped(clockReg) || mclk == 0u || mclk > 65000u) {
            if (opts.explicitBank) {
                out.error = -ENODATA;
                return out;
            }
            continue;
        }

        AmdUmcBankTimings b;
        b.bank = bank;
        b.mclkMhz = mclk;
        b.mtS = mclk * 2u;
        b.gearDownEn = ((clockReg >> 18u) & 1u) != 0u;
        b.cmd2t = ((clockReg >> 17u) & 1u) != 0u;

        auto readTimingReg = [&](std::uint32_t off, std::uint32_t &valOut, bool &mappedOut) -> int {
            mappedOut = false;
            const int rrc = readSmnDword(bus, opts, bankBase + off, valOut);
            if (rrc != 0) return rrc;
            if (isUmcRegisterUnmapped(valOut)) {
                ++b.unmappedRegistersSkipped;
                return 0;
            }
            mappedOut = true;
            return 0;
        };

        std::uint32_t raw = 0u;
        bool mapped = false;

        if ((rc = readTimingReg(0x204u, raw, mapped)) != 0) { out.error = rc; out.banks.clear(); return out; }
        if (mapped) {
            b.tcl = raw & 0x3Fu;
            b.tras = (raw >> 8u) & 0x7Fu;
            b.trcdrd = (raw >> 16u) & 0x3Fu;
            b.trcdwr = (raw >> 24u) & 0x3Fu;
        }

        if ((rc = readTimingReg(0x208u, raw, mapped)) != 0) { out.error = rc; out.banks.clear(); return out; }
        if (mapped) {
            const std::uint32_t trcAb = raw & 0xFFu;
            const std::uint32_t trcPb = (raw >> 8u) & 0xFFu;
            const std::uint32_t trpAb = (raw >> 16u) & 0x3Fu;
            const std::uint32_t trpPb = (raw >> 24u) & 0x3Fu;
            b.trc = (trcAb != 0u) ? trcAb : trcPb;
            b.trp = (trpAb != 0u) ? trpAb : trpPb;
        }

        if ((rc = readTimingReg(0x20Cu, raw, mapped)) != 0) { out.error = rc; out.banks.clear(); return out; }
        if (mapped) {
            b.trrdS = raw & 0x1Fu;
            b.trrdL = (raw >> 8u) & 0x1Fu;
            b.trtp = (raw >> 24u) & 0x1Fu;
        }

        if ((rc = readTimingReg(0x210u, raw, mapped)) != 0) { out.error = rc; out.banks.clear(); return out; }
        if (mapped) {
            b.tfaw = raw & 0x7Fu;
        }

        if ((rc = readTimingReg(0x214u, raw, mapped)) != 0) { out.error = rc; out.banks.clear(); return out; }
        if (mapped) {
            b.tcwl = raw & 0x3Fu;
            b.twtrS = (raw >> 8u) & 0x1Fu;
            b.twtrL = (raw >> 16u) & 0x7Fu;
        }

        if ((rc = readTimingReg(0x218u, raw, mapped)) != 0) { out.error = rc; out.banks.clear(); return out; }
        if (mapped) {
            b.twr = raw & 0x7Fu;
        }

        if ((rc = readTimingReg(0x230u, raw, mapped)) != 0) { out.error = rc; out.banks.clear(); return out; }
        if (mapped) {
            b.trefi = raw & 0xFFFFu;
        }

        if (opts.explicitRefreshSlot) {
            b.refreshSlot = opts.refreshSlot;
            b.refreshSlotAutoDetected = false;
            if ((rc = readTimingReg(0x260u + slotDelta(b.refreshSlot), raw, mapped)) != 0) {
                out.error = rc; out.banks.clear(); return out;
            }
            if (mapped) {
                b.trfc = raw & 0xFFFu;
                b.trfc2 = (raw >> 16u) & 0xFFFu;
                b.trfcValid = true;
            }
        } else {
            std::uint32_t slot0Raw = 0u;
            rc = readSmnDword(bus, opts, bankBase + 0x260u, slot0Raw);
            if (rc != 0) { out.error = rc; out.banks.clear(); return out; }
            if (isPopulatedRefreshWord(slot0Raw)) {
                b.refreshSlot = 0u;
                b.refreshSlotAutoDetected = true;
                b.trfc = slot0Raw & 0xFFFu;
                b.trfc2 = (slot0Raw >> 16u) & 0xFFFu;
                b.trfcValid = true;
            } else {
                bool found = false;
                for (unsigned slot = 1u; slot < 16u; ++slot) {
                    std::uint32_t slotRaw = 0u;
                    rc = readSmnDword(bus, opts, bankBase + 0x260u + slotDelta(slot), slotRaw);
                    if (rc != 0) { out.error = rc; out.banks.clear(); return out; }
                    if (isPopulatedRefreshWord(slotRaw)) {
                        b.refreshSlot = slot;
                        b.refreshSlotAutoDetected = true;
                        b.trfc = slotRaw & 0xFFFu;
                        b.trfc2 = (slotRaw >> 16u) & 0xFFFu;
                        b.trfcValid = true;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    b.refreshSlot = 0u;
                    b.refreshSlotAutoDetected = false;
                    if (!isUmcRegisterUnmapped(slot0Raw)) {
                        b.trfc = slot0Raw & 0xFFFu;
                        b.trfc2 = (slot0Raw >> 16u) & 0xFFFu;
                        b.trfcValid = true;
                    } else {
                        ++b.unmappedRegistersSkipped;
                    }
                }
            }
        }

        if ((rc = readTimingReg(0x2C0u + slotDelta(b.refreshSlot), raw, mapped)) != 0) {
            out.error = rc; out.banks.clear(); return out;
        }
        if (mapped) {
            b.trfcsb = raw & 0x7FFu;
        }

        out.banks.push_back(b);
    }

    if (out.banks.empty()) {
        out.error = -ENODATA;
        return out;
    }

    const AmdUmcBankTimings &p = out.banks.front();
    out.primaryBank = p.bank;
    out.refreshSlot = p.refreshSlot;
    out.refreshSlotAutoDetected = p.refreshSlotAutoDetected;
    out.mclkMhz = p.mclkMhz;
    out.mtS = p.mtS;
    out.tcl = p.tcl;
    out.trcdrd = p.trcdrd;
    out.trcdwr = p.trcdwr;
    out.trp = p.trp;
    out.tras = p.tras;
    out.trc = p.trc;
    out.tfaw = p.tfaw;
    out.trfc = p.trfc;
    out.trfc2 = p.trfc2;
    out.trfcsb = p.trfcsb;
    out.trefi = p.trefi;
    out.twr = p.twr;
    out.trtp = p.trtp;
    out.trrdL = p.trrdL;
    out.trrdS = p.trrdS;
    out.twtrL = p.twtrL;
    out.twtrS = p.twtrS;
    out.tcwl = p.tcwl;
    out.gearDownEn = p.gearDownEn;
    out.cmd2t = p.cmd2t;
    out.trfcValid = p.trfcValid;
    out.unmappedRegistersSkipped = p.unmappedRegistersSkipped;
    out.error = 0;
    return out;
}
} }
