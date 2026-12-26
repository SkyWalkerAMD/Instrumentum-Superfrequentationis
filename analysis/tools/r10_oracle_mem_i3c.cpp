// SPDX-License-Identifier: GPL-2.0-only
// R10 Track 3 Differential Lockstep Oracle (Worker C):
// DDR5 (RCDRW, PMIC::sum_current, EC_PMIC2 RMW), EffCal (all 10 benchmarks),
// calculate_volt_new, warmthColor (NVL Pressure & Legacy Force Sensor),
// and I3C (0x98 selection kit, update_bus, start_transaction 12 modes,
// update_slave_status 21 fields).
//
// Reads ASCII commands from stdin and prints deterministic results to stdout
// so diff-r10-lockstep-mem-i3c.py can cross-check real ELF Unicorn execution
// against rebuilt gui/core/ C++11 implementations at bit level.

#include "../../gui/core/r84_s06_ddr5_mem.h"
#include "../../gui/core/r84_s08_s09_db_bt.h"
#include "../../gui/core/r84_s10_i3c.h"
#include "../../gui/core/r8_new_panels.h"
#include "../../gui/core/r8_unported_panels.h"

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace octool::core;

class OracleClock final : public R8Clock {
public:
    OracleClock() : now_(0u) {}
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        now_ += static_cast<std::uint64_t>(us);
        return 0;
    }

private:
    std::uint64_t now_;
};

class OracleLowLevelBus final : public R8LowLevelBus {
public:
    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override {
        out = 0u;
        return 0;
    }
    int ioWrite(std::uint16_t port, int width, std::uint32_t value) override {
        ioWrites_.push_back({port, width, value});
        return 0;
    }
    int ecRead(std::uint8_t, std::uint8_t &out) override {
        out = 0u;
        return 0;
    }
    int ecWrite(std::uint8_t, std::uint8_t) override { return 0; }
    int memRead(std::uint64_t, int, std::uint64_t &out) override {
        out = 0u;
        return 0;
    }
    int memWrite(std::uint64_t, int, std::uint64_t) override { return 0; }
    int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override {
        out = 0u;
        return 0;
    }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override {
        return 0;
    }
    int msrRead(unsigned, std::uint32_t, std::uint64_t &out) override {
        out = 0u;
        return 0;
    }
    int msrWrite(unsigned, std::uint32_t, std::uint64_t) override { return 0; }
    CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override {
        return CpuIdReply();
    }
    R8Clock &clock() override { return clock_; }

    struct IoWrite {
        std::uint16_t port;
        int width;
        std::uint32_t value;
    };
    const std::vector<IoWrite> &ioWrites() const { return ioWrites_; }

private:
    OracleClock clock_;
    std::vector<IoWrite> ioWrites_;
};

class OracleSmbus final : public R8SmbusI2cTransport {
public:
    struct RdOp {
        std::uint8_t addr;
        std::uint8_t cmd;
    };
    struct WrOp {
        std::uint8_t addr;
        std::uint8_t cmd;
        std::uint8_t val;
    };

    void setReg(std::uint8_t addr, std::uint8_t reg, std::uint8_t val) {
        regs_[std::make_pair(addr, reg)] = val;
    }
    std::uint8_t getReg(std::uint8_t addr, std::uint8_t reg) const {
        const auto it = regs_.find(std::make_pair(addr, reg));
        return (it == regs_.end()) ? 0u : it->second;
    }
    void pushReadQueue(std::uint8_t val) {
        useQueue_ = true;
        readQueue_.push_back(val);
    }

    R8BusProbeStatus probeAddress(std::uint8_t, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus();
        return R8BusProbeStatus::Hit;
    }
    int readByte(std::uint8_t address, std::uint8_t command,
                 std::uint8_t &out, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus();
        reads_.push_back({address, command});
        if (useQueue_) {
            if (!readQueue_.empty()) {
                out = readQueue_.front();
                readQueue_.pop_front();
            } else {
                out = 0u;
            }
            return 0;
        }
        out = getReg(address, command);
        return 0;
    }
    int writeByte(std::uint8_t address, std::uint8_t command,
                  std::uint8_t value, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus();
        writes_.push_back({address, command, value});
        regs_[std::make_pair(address, command)] = value;
        return 0;
    }
    int readWord(std::uint8_t, std::uint8_t, std::uint16_t &out, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus();
        out = 0u;
        return 0;
    }
    int writeWord(std::uint8_t, std::uint8_t, std::uint16_t, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus();
        return 0;
    }
    int readBlock(std::uint8_t, const std::uint8_t *, std::size_t,
                  std::uint8_t *, std::size_t, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus();
        return 0;
    }
    int writeBlock(std::uint8_t, const std::uint8_t *, std::size_t,
                   const std::uint8_t *, std::size_t, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus();
        return 0;
    }
    int resetController() override { return 0; }

    const std::vector<RdOp> &reads() const { return reads_; }
    const std::vector<WrOp> &writes() const { return writes_; }

private:
    bool useQueue_ = false;
    std::deque<std::uint8_t> readQueue_;
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> regs_;
    std::vector<RdOp> reads_;
    std::vector<WrOp> writes_;
};

class OracleEc final : public R8EcTransport {
public:
    struct WrOp {
        std::uint8_t bank;
        std::uint8_t off;
        std::uint8_t val;
    };

    void setByte(std::uint8_t bank, std::uint8_t off, std::uint8_t val) {
        ram_[std::make_pair(bank, off)] = val;
    }
    std::uint8_t getByte(std::uint8_t bank, std::uint8_t off) const {
        const auto it = ram_.find(std::make_pair(bank, off));
        return (it == ram_.end()) ? 0u : it->second;
    }

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        out = getByte(bank, offset);
        return 0;
    }
    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        writes_.push_back({bank, offset, value});
        ram_[std::make_pair(bank, offset)] = value;
        return 0;
    }
    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override {
        const std::uint8_t lo = getByte(bank, offset);
        const std::uint8_t hi = getByte(bank, static_cast<std::uint8_t>(offset + 1u));
        out = static_cast<std::uint16_t>(lo | (static_cast<std::uint16_t>(hi) << 8u));
        return 0;
    }
    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override {
        (void)writeEcRamByte(bank, offset, static_cast<std::uint8_t>(value & 0xFFu));
        (void)writeEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u),
                             static_cast<std::uint8_t>((value >> 8u) & 0xFFu));
        return 0;
    }
    int stopEc() override { return 0; }
    int startEc() override { return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override {
        return 0;
    }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override {
        return 0;
    }

    const std::vector<WrOp> &writes() const { return writes_; }

private:
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> ram_;
    std::vector<WrOp> writes_;
};

class OracleUart final : public R8I3cUartTransport {
public:
    OracleUart() : connected_(false), autoAckMaster_(false), hasStatusReply_(false) {
        statusPayload16_.fill(0u);
    }

    void setAutoAckMaster(bool en) { autoAckMaster_ = en; }
    void setSlaveStatusReply(const std::array<std::uint8_t, 16> &p16) {
        statusPayload16_ = p16;
        hasStatusReply_ = true;
    }

    std::vector<R8UsbSerialDevice> enumerateDevices() override {
        return {R8UsbSerialDevice("/dev/ttyACM0", kStm32VendorId, kStm32ProductId)};
    }
    int openPort(const std::string &, std::uint32_t, std::uint32_t) override {
        connected_ = true;
        return 3;
    }
    void closePort() override { connected_ = false; }
    bool isConnected() const override { return connected_; }

    int send64(const std::uint8_t frame[64]) override {
        R8I3cFrame64 f;
        std::memcpy(f.data(), frame, 64u);
        sentFrames_.push_back(f);

        const std::uint8_t op = f[4];
        if (autoAckMaster_) {
            if (op == R8I3cMasterController::kOpStaticScan ||
                op == R8I3cMasterController::kOpEntdaa ||
                op == R8I3cMasterController::kOpUpdateStatus) {
                R8I3cFrame64 ack;
                ack.fill(0u);
                ack[0] = 'a';
                ack[1] = 'r';
                ack[2] = 'b';
                ack[3] = 'i';
                ack[4] = op;
                rxFrames_.push_back(ack);
            }
        }
        if (hasStatusReply_ && op == R8I3cSlaveController::kOpUpdateStatus) {
            R8I3cFrame64 ack;
            ack.fill(0u);
            ack[0] = 'a';
            ack[1] = 'r';
            ack[2] = 'b';
            ack[3] = 'i';
            ack[4] = op;
            std::memcpy(&ack[11], statusPayload16_.data(), 16u);
            rxFrames_.push_back(ack);
        }
        return 64;
    }

    int receive64(std::uint8_t out[64], std::size_t maxLen) override {
        if (rxFrames_.empty()) return 0;
        const std::size_t n = (maxLen < 64u) ? maxLen : 64u;
        std::memcpy(out, rxFrames_.front().data(), n);
        rxFrames_.pop_front();
        return static_cast<int>(n);
    }

    R8Clock &clock() override { return clock_; }
    const std::vector<R8I3cFrame64> &sentFrames() const { return sentFrames_; }

private:
    OracleClock clock_;
    bool connected_;
    bool autoAckMaster_;
    bool hasStatusReply_;
    std::array<std::uint8_t, 16> statusPayload16_;
    std::vector<R8I3cFrame64> sentFrames_;
    std::deque<R8I3cFrame64> rxFrames_;
};

std::string hexByte(std::uint8_t v) {
    char buf[4];
    std::snprintf(buf, sizeof(buf), "%02x", static_cast<unsigned>(v));
    return std::string(buf);
}

std::string hexBytes(const std::uint8_t *p, std::size_t n) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(n * 2u);
    for (std::size_t i = 0u; i < n; ++i) {
        out[2u * i] = kHex[(p[i] >> 4u) & 0x0Fu];
        out[2u * i + 1u] = kHex[p[i] & 0x0Fu];
    }
    return out;
}

bool parseHexBytes(const std::string &hex, std::vector<std::uint8_t> &out) {
    out.clear();
    if (hex == "-" || hex.empty()) return true;
    if ((hex.size() & 1u) != 0u) return false;
    out.reserve(hex.size() / 2u);
    for (std::size_t i = 0u; i < hex.size(); i += 2u) {
        const std::string pair = hex.substr(i, 2u);
        char *endp = nullptr;
        const unsigned long v = std::strtoul(pair.c_str(), &endp, 16);
        if (!endp || *endp != '\0' || v > 0xFFul) return false;
        out.push_back(static_cast<std::uint8_t>(v));
    }
    return true;
}

std::uint8_t parseHexU8(const std::string &s) {
    return static_cast<std::uint8_t>(std::strtoul(s.c_str(), nullptr, 16) & 0xFFul);
}

std::uint16_t parseHexU16(const std::string &s) {
    return static_cast<std::uint16_t>(std::strtoul(s.c_str(), nullptr, 16) & 0xFFFFul);
}

std::uint64_t doubleBits(double v) {
    std::uint64_t bits = 0u;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

std::string formatDoubleExact(double v) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.17g", v);
    return std::string(buf);
}

std::string formatHex64(std::uint64_t v) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
    return std::string(buf);
}

std::string formatWrOps(const std::vector<OracleSmbus::WrOp> &ops) {
    if (ops.empty()) return "-";
    std::ostringstream oss;
    for (std::size_t i = 0u; i < ops.size(); ++i) {
        if (i > 0u) oss << ';';
        oss << hexByte(ops[i].addr) << ':' << hexByte(ops[i].cmd) << ':' << hexByte(ops[i].val);
    }
    return oss.str();
}

std::string formatRdOps(const std::vector<OracleSmbus::RdOp> &ops) {
    if (ops.empty()) return "-";
    std::ostringstream oss;
    for (std::size_t i = 0u; i < ops.size(); ++i) {
        if (i > 0u) oss << ';';
        oss << hexByte(ops[i].addr) << ':' << hexByte(ops[i].cmd);
    }
    return oss.str();
}

S06ExecutionPolicy parseS06Policy(const std::string &tok) {
    return (tok == "faithful") ? S06ExecutionPolicy::FaithfulElfReplay
                               : S06ExecutionPolicy::SafeHardwareWrite;
}

R84S08S09Policy parseS08Policy(const std::string &tok) {
    return (tok == "faithful") ? R84S08S09Policy::FaithfulElfReplay
                               : R84S08S09Policy::SafeHardwareWrite;
}

R84S10Mode parseS10Mode(const std::string &tok) {
    return (tok == "faithful") ? R84S10Mode::FaithfulElfReplay
                               : R84S10Mode::SafeHardwareWrite;
}

R8PanelPolicy parsePanelPolicy(const std::string &tok) {
    return (tok == "faithful") ? R8PanelPolicy::FaithfulElfReplay
                               : R8PanelPolicy::SafeHardwareWrite;
}

bool handleCommand(const std::string &line, std::ostream &out) {
    std::istringstream iss(line);
    std::string cmd;
    if (!(iss >> cmd) || cmd.empty() || cmd[0] == '#') {
        return true;
    }
    if (cmd == "QUIT") {
        return false;
    }

    if (cmd == "RCD_READ") {
        std::string sAddr, sReg, sHdr, sB3, sB2, sB1, sB0;
        unsigned ch = 0u, page = 0u;
        if (!(iss >> sAddr >> ch >> page >> sReg >> sHdr >> sB3 >> sB2 >> sB1 >> sB0)) {
            out << "ERR bad_args RCD_READ\n";
            return true;
        }
        OracleSmbus bus;
        bus.pushReadQueue(parseHexU8(sHdr));
        bus.pushReadQueue(parseHexU8(sB3));
        bus.pushReadQueue(parseHexU8(sB2));
        bus.pushReadQueue(parseHexU8(sB1));
        bus.pushReadQueue(parseHexU8(sB0));
        std::array<std::uint8_t, 4> data{{0u, 0u, 0u, 0u}};
        const int rc = readRcdDword(bus, parseHexU8(sAddr),
                                    static_cast<std::uint8_t>(ch),
                                    static_cast<std::uint8_t>(page),
                                    parseHexU8(sReg), data);
        out << "OK rc=" << rc
            << " out=" << hexBytes(data.data(), 4u)
            << " wr=" << formatWrOps(bus.writes())
            << " rd=" << formatRdOps(bus.reads()) << '\n';
        return true;
    }

    if (cmd == "RCD_WRITE") {
        std::string pol, sAddr, sReg, sData;
        unsigned ch = 0u, page = 0u;
        if (!(iss >> pol >> sAddr >> ch >> page >> sReg >> sData)) {
            out << "ERR bad_args RCD_WRITE\n";
            return true;
        }
        std::vector<std::uint8_t> bytes;
        if (!parseHexBytes(sData, bytes)) {
            out << "ERR bad_hex RCD_WRITE\n";
            return true;
        }
        OracleSmbus bus;
        const std::uint8_t *ptr = bytes.empty() ? nullptr : bytes.data();
        const int rc = writeRcdDword(bus, parseHexU8(sAddr),
                                     static_cast<std::uint8_t>(ch),
                                     static_cast<std::uint8_t>(page),
                                     parseHexU8(sReg), ptr, bytes.size(),
                                     parseS06Policy(pol));
        out << "OK rc=" << rc << " wr=" << formatWrOps(bus.writes()) << '\n';
        return true;
    }

    if (cmd == "PMIC_SUM_CUR") {
        std::string pol, sAddr, sR1a, sR1b;
        int enable = 0;
        if (!(iss >> pol >> sAddr >> enable >> sR1a >> sR1b)) {
            out << "ERR bad_args PMIC_SUM_CUR\n";
            return true;
        }
        const std::uint8_t addr = parseHexU8(sAddr);
        OracleSmbus bus;
        bus.setReg(addr, 0x1Au, parseHexU8(sR1a));
        bus.setReg(addr, 0x1Bu, parseHexU8(sR1b));
        const int rc = setPmicSumCurrent(bus, addr, enable != 0, parseS06Policy(pol));
        out << "OK rc=" << rc
            << " r1a=" << hexByte(bus.getReg(addr, 0x1Au))
            << " r1b=" << hexByte(bus.getReg(addr, 0x1Bu))
            << " rd=" << formatRdOps(bus.reads())
            << " wr=" << formatWrOps(bus.writes()) << '\n';
        return true;
    }

    if (cmd == "EC_PMIC2") {
        std::string pol, sEnMask, sInitHex;
        unsigned slot = 0u, swa = 0u, swb = 0u, swc = 0u, v18 = 0u, v10 = 0u;
        unsigned fswA = 0u, fswB = 0u, fswC = 0u;
        int highV = 0, renHack = 0, renVdroop = 0, pwrgd = 0, plrst = 0;
        double ocpA = 0.0;
        if (!(iss >> pol >> slot >> highV >> renHack >> renVdroop >> sEnMask
                  >> swa >> swb >> swc >> v18 >> v10 >> fswA >> fswB >> fswC
                  >> ocpA >> pwrgd >> plrst >> sInitHex)) {
            out << "ERR bad_args EC_PMIC2\n";
            return true;
        }
        std::vector<std::uint8_t> initRegs;
        if (!parseHexBytes(sInitHex, initRegs) || initRegs.size() != 11u) {
            out << "ERR bad_init_regs EC_PMIC2\n";
            return true;
        }
        OracleEc ec;
        for (std::size_t i = 0u; i < 11u; ++i) {
            ec.setByte(1u, static_cast<std::uint8_t>(0x70u + i), initRegs[i]);
        }
        OracleLowLevelBus llBus;
        EcPmic2ApplyRequest req;
        req.slot = static_cast<std::uint8_t>(slot);
        req.highVMode = (highV != 0);
        req.renHack = (renHack != 0);
        req.renHackVdroop = (renVdroop != 0);
        req.enableMask = parseHexU8(sEnMask);
        req.swaMv = swa;
        req.swbMv = swb;
        req.swcMv = swc;
        req.v18Mv = v18;
        req.v10Mv = v10;
        req.fswAKhz = fswA;
        req.fswBKhz = fswB;
        req.fswCKhz = fswC;
        req.ocpA = ocpA;
        req.triggerPwrgd = (pwrgd != 0);
        req.triggerPlRst = (plrst != 0);
        req.requestHardResetCf9 = false;
        EcPmic2ApplyReport rep;
        const int rc = applyEcPmic2(ec, llBus, req, parseS06Policy(pol), &rep);
        std::array<std::uint8_t, 11> finalRegs;
        for (std::size_t i = 0u; i < 11u; ++i) {
            finalRegs[i] = ec.getByte(1u, static_cast<std::uint8_t>(0x70u + i));
        }
        out << "OK rc=" << rc
            << " underflow=" << (rep.lowerUnderflowWrappedWitnessed ? 1 : 0)
            << " regs=" << hexBytes(finalRegs.data(), finalRegs.size())
            << " wr_count=" << ec.writes().size() << '\n';
        return true;
    }

    if (cmd == "EFF_CAL") {
        std::string pol;
        int benchIdx = 0, vendor = 0;
        unsigned cores = 0u, freqMhz = 0u;
        double p1 = 0.0, p2 = 0.0;
        if (!(iss >> pol >> benchIdx >> vendor >> cores >> freqMhz >> p1 >> p2)) {
            out << "ERR bad_args EFF_CAL\n";
            return true;
        }
        R84EffInputs inp;
        inp.benchmark = static_cast<R84EffBenchmark>(benchIdx);
        inp.vendor = (vendor == 0) ? R84EffVendor::Intel : R84EffVendor::Amd;
        inp.cores = cores;
        inp.freqMhz = freqMhz;
        inp.hasCoresField = true;
        inp.hasFreqField = true;
        if (r84EffIsTimeBased(inp.benchmark)) {
            inp.minutes = p1;
            inp.seconds = p2;
            inp.hasMinutesField = true;
            inp.hasSecondsField = true;
        } else {
            inp.score = p1;
            inp.hasScoreField = true;
        }
        R84EffEvaluator eval(parseS08Policy(pol));
        const R84EffResult res = eval.evaluate(inp);
        out << "OK rc=" << res.status.error
            << " computed=" << (res.computed ? 1 : 0)
            << " eff=" << formatDoubleExact(res.efficiency)
            << " eff_hex=" << formatHex64(doubleBits(res.efficiency)) << '\n';
        return true;
    }

    if (cmd == "CALC_VOLT") {
        std::size_t nx = 0u, nc = 0u;
        if (!(iss >> nx >> nc)) {
            out << "ERR bad_args CALC_VOLT\n";
            return true;
        }
        std::vector<double> x(nx, 0.0);
        std::vector<double> c(nc, 0.0);
        for (std::size_t i = 0u; i < nx; ++i) {
            if (!(iss >> x[i])) {
                out << "ERR bad_x CALC_VOLT\n";
                return true;
            }
        }
        for (std::size_t i = 0u; i < nc; ++i) {
            if (!(iss >> c[i])) {
                out << "ERR bad_c CALC_VOLT\n";
                return true;
            }
        }
        double val = 0.0;
        const int rc = r84CalculateVolt(x, c, val);
        out << "OK rc=" << rc
            << " out=" << formatDoubleExact(val)
            << " out_hex=" << formatHex64(doubleBits(val)) << '\n';
        return true;
    }

    if (cmd == "WARMTH_NVL") {
        int val = 0;
        if (!(iss >> val)) {
            out << "ERR bad_args WARMTH_NVL\n";
            return true;
        }
        const R8RgbColor base = r8PressureWarmthBaseColor(val, true);
        const R8RgbColor nvl = r8PressureWarmthColor(val, true);
        const R8ForceSensorRgb compat = r8ForceSensorWarmthColor(
            R8ForceSensorProtocol::Nvl8ZoneEcPage2, val);
        out << "OK base=" << static_cast<unsigned>(base.r) << ','
            << static_cast<unsigned>(base.g) << ',' << static_cast<unsigned>(base.b)
            << " nvl=" << static_cast<unsigned>(nvl.r) << ','
            << static_cast<unsigned>(nvl.g) << ',' << static_cast<unsigned>(nvl.b)
            << " compat=" << static_cast<unsigned>(compat.r) << ','
            << static_cast<unsigned>(compat.g) << ',' << static_cast<unsigned>(compat.b) << '\n';
        return true;
    }

    if (cmd == "WARMTH_OLD") {
        int val = 0;
        if (!(iss >> val)) {
            out << "ERR bad_args WARMTH_OLD\n";
            return true;
        }
        const R8RgbColor base = r8PressureWarmthBaseColor(val, false);
        const R8RgbColor oldc = r8PressureWarmthColor(val, false);
        const R8ForceSensorRgb compat = r8ForceSensorWarmthColor(
            R8ForceSensorProtocol::Legacy4ZoneEcPage3, val);
        out << "OK base=" << static_cast<unsigned>(base.r) << ','
            << static_cast<unsigned>(base.g) << ',' << static_cast<unsigned>(base.b)
            << " old=" << static_cast<unsigned>(oldc.r) << ','
            << static_cast<unsigned>(oldc.g) << ',' << static_cast<unsigned>(oldc.b)
            << " compat=" << static_cast<unsigned>(compat.r) << ','
            << static_cast<unsigned>(compat.g) << ',' << static_cast<unsigned>(compat.b) << '\n';
        return true;
    }

    if (cmd == "FORCE_LEGACY") {
        std::string pol, sRaw16;
        std::size_t corner = 0u;
        if (!(iss >> pol >> corner >> sRaw16)) {
            out << "ERR bad_args FORCE_LEGACY\n";
            return true;
        }
        const std::uint16_t raw16 = parseHexU16(sRaw16);
        const R8OldForceCornerReading r1 = r8OldForceDecodeRaw16(
            corner, raw16, parsePanelPolicy(pol));
        int mv2 = 0, pct2 = 0;
        std::int64_t gf2 = 0;
        r8ForceSensorLegacyConvert(raw16, mv2, pct2, gf2);
        out << "OK mv1=" << r1.millivolts
            << " gf1=" << r1.gfPerCm2
            << " rawgf1=" << r1.rawGfPerCm2
            << " pct1=" << r1.barPercent
            << " rgb1=" << static_cast<unsigned>(r1.color.r) << ','
            << static_cast<unsigned>(r1.color.g) << ',' << static_cast<unsigned>(r1.color.b)
            << " mv2=" << mv2
            << " gf2=" << gf2
            << " pct2=" << pct2 << '\n';
        return true;
    }

    if (cmd == "I3C_KIT_DEFAULTS") {
        const auto raw = R8I3cSelectionKit::makeMainWindowDefaults().serializeTo0x98();
        out << "OK hex=" << hexBytes(raw.data(), raw.size()) << '\n';
        return true;
    }

    if (cmd == "I3C_KIT_ROUNDTRIP") {
        std::string sHex;
        if (!(iss >> sHex)) {
            out << "ERR bad_args I3C_KIT_ROUNDTRIP\n";
            return true;
        }
        std::vector<std::uint8_t> bytes;
        if (!parseHexBytes(sHex, bytes) || bytes.size() != R8I3cSelectionKit::kRawStructBytes) {
            out << "ERR bad_hex I3C_KIT_ROUNDTRIP\n";
            return true;
        }
        std::array<std::uint8_t, R8I3cSelectionKit::kRawStructBytes> inArr;
        std::memcpy(inArr.data(), bytes.data(), inArr.size());
        const R8I3cSelectionKit kit = R8I3cSelectionKit::deserializeFrom0x98(inArr);
        const auto outArr = kit.serializeTo0x98();
        out << "OK hex=" << hexBytes(outArr.data(), outArr.size())
            << " is_master=" << static_cast<unsigned>(kit.isMaster)
            << " dcr=" << kit.masterDcrIndex
            << " timing_w=" << static_cast<unsigned>(kit.slaveTimingWord)
            << " timing_d=" << kit.slaveTimingDword
            << " spike=" << static_cast<unsigned>(kit.spikeFilter) << '\n';
        return true;
    }

    if (cmd == "I3C_UPDATE_BUS") {
        unsigned start7 = 0u, end7 = 0u, hj = 0u, reqM = 0u, ibi = 0u;
        unsigned bcr = 0u, dcr = 0u, spike = 0u;
        if (!(iss >> start7 >> end7 >> hj >> reqM >> ibi >> bcr >> dcr >> spike)) {
            out << "ERR bad_args I3C_UPDATE_BUS\n";
            return true;
        }
        R8I3cSelectionKit kit = R8I3cSelectionKit::makeMainWindowDefaults();
        kit.setStaticAddrRange(static_cast<std::uint8_t>(start7),
                               static_cast<std::uint8_t>(end7));
        kit.setHotJoinPolicy(static_cast<std::uint8_t>(hj));
        kit.setReqMasterPolicy(static_cast<std::uint8_t>(reqM));
        kit.setIbiPolicy(static_cast<std::uint8_t>(ibi));
        kit.masterBcr = static_cast<std::uint8_t>(bcr);
        kit.masterDcrIndex = dcr;
        kit.spikeFilter = static_cast<std::uint8_t>(spike);

        OracleUart uart;
        R8I3cUartSession sess(uart, R84S10Mode::SafeHardwareWrite);
        (void)sess.openMatchingStm32();
        R8I3cMasterController master(sess, kit, R84S10Mode::SafeHardwareWrite);
        const int rc = master.updateBus();
        std::string f0 = "-";
        if (!uart.sentFrames().empty()) {
            f0 = hexBytes(uart.sentFrames()[0].data(), 64u);
        }
        out << "OK rc=" << rc
            << " frames=" << uart.sentFrames().size()
            << " frame0=" << f0 << '\n';
        return true;
    }

    if (cmd == "I3C_START_TX") {
        std::string pol, sAddr7, sPayload;
        unsigned modeId = 0u, isI2c = 0u, wrLen = 0u, rdLen = 0u;
        if (!(iss >> pol >> modeId >> isI2c >> sAddr7 >> wrLen >> rdLen >> sPayload)) {
            out << "ERR bad_args I3C_START_TX\n";
            return true;
        }
        std::vector<std::uint8_t> payload;
        if (!parseHexBytes(sPayload, payload)) {
            out << "ERR bad_hex I3C_START_TX\n";
            return true;
        }
        const R84S10Mode m = parseS10Mode(pol);
        OracleUart uart;
        uart.setAutoAckMaster(true);
        R8I3cUartSession sess(uart, m);
        (void)sess.openMatchingStm32();
        R8I3cMasterController master(sess, R8I3cSelectionKit::makeMainWindowDefaults(), m);
        master.setAckWaitBudget(10000u, 100u);

        R8I3cTransactionRequest req;
        req.startTxMode = modeId;
        req.isI2c = (isI2c != 0u);
        req.addr7 = parseHexU8(sAddr7);
        req.wrLen = static_cast<std::uint8_t>(wrLen);
        req.rdLen = static_cast<std::uint8_t>(rdLen);
        req.wrPayload = payload;

        const R8I3cTransactionResult res = master.startTransaction(req);
        std::string f0 = "-";
        if (!uart.sentFrames().empty()) {
            f0 = hexBytes(uart.sentFrames()[0].data(), 64u);
        }
        out << "OK rc=" << res.error
            << " sent=" << (res.frameSent ? 1 : 0)
            << " op=" << hexByte(res.sentOpcode)
            << " frames=" << uart.sentFrames().size()
            << " frame0=" << f0 << '\n';
        return true;
    }

    if (cmd == "I3C_SLAVE_STATUS") {
        std::string sPayload16;
        if (!(iss >> sPayload16)) {
            out << "ERR bad_args I3C_SLAVE_STATUS\n";
            return true;
        }
        std::vector<std::uint8_t> bytes;
        if (!parseHexBytes(sPayload16, bytes) || bytes.size() != 16u) {
            out << "ERR bad_hex I3C_SLAVE_STATUS\n";
            return true;
        }
        std::array<std::uint8_t, 16> p16;
        std::memcpy(p16.data(), bytes.data(), 16u);

        OracleUart uart;
        uart.setSlaveStatusReply(p16);
        R8I3cUartSession sess(uart, R84S10Mode::SafeHardwareWrite);
        (void)sess.openMatchingStm32();
        R8I3cSlaveController slave(sess, R8I3cSelectionKit::makeMainWindowDefaults(),
                                   R84S10Mode::SafeHardwareWrite);
        slave.setAckWaitBudget(10000u, 100u);
        R8I3cSlaveStatus st;
        const int rc = slave.updateSlaveStatus(&st);
        const R8I3cSlaveStatus direct = R8I3cSlaveController::unpackStatusPayload(p16.data(), 0u);
        const bool directMatch =
            st.currentOffset == direct.currentOffset &&
            st.newAssignedAddress == direct.newAssignedAddress &&
            st.ddrCrcError == direct.ddrCrcError &&
            st.ddrFatalError == direct.ddrFatalError &&
            st.ddrParError == direct.ddrParError &&
            st.addressAssigned == direct.addressAssigned &&
            st.i3cMode == direct.i3cMode &&
            st.parError == direct.parError &&
            st.slaveInRead == direct.slaveInRead &&
            st.slaveReadDone == direct.slaveReadDone &&
            st.roleChanged == direct.roleChanged &&
            st.slaveTBitError == direct.slaveTBitError &&
            st.slaveInWrite == direct.slaveInWrite &&
            st.slaveWriteReady == direct.slaveWriteReady &&
            st.bytesSent == direct.bytesSent &&
            st.bytesWrittenTo == direct.bytesWrittenTo &&
            st.currentOutputDataRate == direct.currentOutputDataRate &&
            st.maxWrLenOut == direct.maxWrLenOut &&
            st.totalSlaves == direct.totalSlaves &&
            st.ibiLenOut == direct.ibiLenOut &&
            st.maxRdLenOut == direct.maxRdLenOut;

        const std::uint8_t txOp = uart.sentFrames().empty() ? 0u : uart.sentFrames()[0][4];
        out << "OK rc=" << rc
            << " direct_match=" << (directMatch ? 1 : 0)
            << " txop=" << hexByte(txOp)
            << " curOff=" << static_cast<unsigned>(st.currentOffset)
            << " newAddr=" << static_cast<unsigned>(st.newAssignedAddress)
            << " ddrCrc=" << (st.ddrCrcError ? 1 : 0)
            << " ddrFatal=" << (st.ddrFatalError ? 1 : 0)
            << " ddrPar=" << (st.ddrParError ? 1 : 0)
            << " addrAss=" << (st.addressAssigned ? 1 : 0)
            << " i3cMode=" << (st.i3cMode ? 1 : 0)
            << " parErr=" << (st.parError ? 1 : 0)
            << " inRd=" << (st.slaveInRead ? 1 : 0)
            << " rdDone=" << (st.slaveReadDone ? 1 : 0)
            << " roleChg=" << (st.roleChanged ? 1 : 0)
            << " tbitErr=" << (st.slaveTBitError ? 1 : 0)
            << " inWr=" << (st.slaveInWrite ? 1 : 0)
            << " wrRdy=" << (st.slaveWriteReady ? 1 : 0)
            << " sent=" << static_cast<unsigned>(st.bytesSent)
            << " written=" << static_cast<unsigned>(st.bytesWrittenTo)
            << " curOdr=" << static_cast<unsigned>(st.currentOutputDataRate)
            << " maxWr=" << static_cast<unsigned>(st.maxWrLenOut)
            << " totSlv=" << static_cast<unsigned>(st.totalSlaves)
            << " ibiLen=" << static_cast<unsigned>(st.ibiLenOut)
            << " maxRd=" << static_cast<unsigned>(st.maxRdLenOut) << '\n';
        return true;
    }

    out << "ERR unknown_cmd " << cmd << '\n';
    return true;
}

int runSelfTest() {
    std::ostringstream oss;
    const char *const kSmoke[] = {
        "RCD_READ b2 1 2 31 04 dd cc bb aa",
        "RCD_WRITE safe b2 1 2 31 aabbccdd",
        "PMIC_SUM_CUR faithful 90 0 54 00",
        "EC_PMIC2 safe 2 1 0 0 ff 1400 1400 1800 1900 1100 1250 1000 750 5.5 1 1 800000c2a5650000030000",
        "EFF_CAL safe 4 0 8 5500 0 11.5",
        "CALC_VOLT 2 3 10.0 20.0 1.5 2.0 3.0",
        "WARMTH_NVL 50",
        "WARMTH_OLD 50",
        "FORCE_LEGACY faithful 0 0350",
        "I3C_KIT_DEFAULTS",
        "I3C_UPDATE_BUS 16 111 1 2 3 85 19 1",
        "I3C_START_TX safe 0 0 24 3 4 aabbcc",
        "I3C_SLAVE_STATUS df1f3352230156040507000180002000"
    };
    for (std::size_t i = 0u; i < sizeof(kSmoke) / sizeof(kSmoke[0]); ++i) {
        if (!handleCommand(kSmoke[i], oss)) return 1;
    }
    const std::string res = oss.str();
    if (res.find("ERR ") != std::string::npos) {
        std::cerr << "selftest failed:\n" << res;
        return 1;
    }
    std::cout << "SELFTEST_OK cmds=" << (sizeof(kSmoke) / sizeof(kSmoke[0])) << '\n';
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    if (argc >= 2 && std::strcmp(argv[1], "--selftest") == 0) {
        return runSelfTest();
    }
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (!handleCommand(line, std::cout)) {
            break;
        }
    }
    std::cout.flush();
    return 0;
}
