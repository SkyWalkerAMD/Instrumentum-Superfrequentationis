// SPDX-License-Identifier: GPL-2.0-only
#include "commands.h"
#include "json.h"
#include "r8_commands.h"
#include "core/amd_curve.h"
#include "core/amd_pbo.h"
#include "core/amd_pm.h"
#include "core/amd_pm_native.h"
#include "core/amd_granite_mapping.h"
#include "core/amd_granite_core_status.h"
#include "core/r4_x870e_a.h"
#include "core/r4_x870e_b.h"
#include "core/r7_x870e_d.h"
#include "core/amd_pstates.h"
#include "core/amd_smu.h"
#include "core/amd_topology.h"
#include "core/amd_umc.h"
#include "core/board_panel.h"
#include "core/umc_capture.h"
#include "core/intel_controls.h"
#include "core/intel_oc.h"
#include "core/intel_turbo.h"
#include "core/intel_uncore.h"
#include "core/intel_energy.h"
#include "core/intel_avx.h"
#include "core/intel_bclk_voltage.h"
#include "core/intel_iccmax.h"
#include "core/intel_thermal.h"
#include "core/intel_limits.h"
#include "core/intel_memory.h"
#include "core/intel_clock.h"
#include "core/intel_tvb.h"
#include "core/spd.h"
#include "platform/linux_inventory_native.h"
#include "platform/linux_amd_pm.h"
#include "platform/system_info.h"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <locale>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <sys/utsname.h>
#include <unistd.h>

namespace octool { namespace cli {
namespace {
using namespace core;
using Options = std::map<std::string, std::string>;
struct Result { int error = 0; Fields data; };
std::string hex(std::uint64_t n, unsigned width = 8) {
    std::ostringstream out; out.imbue(std::locale::classic());
    out << "0x" << std::hex << std::setw(int(width)) << std::setfill('0') << n; return quote(out.str());
}
void require(bool condition, const std::string &message) {
    if (!condition) throw std::invalid_argument(message);
}
std::string get(const Options &o, const std::string &key) {
    auto i = o.find(key); require(i != o.end(), "Required option: " + key); return i->second;
}
std::uint64_t wideInteger(const std::string &text, std::uint64_t maximum, const std::string &key) {
    const bool hexadecimal = text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
    std::uint64_t value = 0; const unsigned base = hexadecimal ? 16 : 10;
    require(!text.empty(), "Empty number: " + key);
    for (std::size_t i = hexadecimal ? 2 : 0; i < text.size(); ++i) {
        const char c = text[i];
        const unsigned digit = c >= '0' && c <= '9' ? unsigned(c - '0') : c >= 'a' && c <= 'f' ? unsigned(c - 'a' + 10) : c >= 'A' && c <= 'F' ? unsigned(c - 'A' + 10) : 255;
        require(digit < base, "Invalid unsigned number: " + key);
        require(digit <= maximum && value <= (maximum - digit) / base, "Number out of range: " + key);
        value = value * base + digit;
    }
    return value;
}
unsigned uintOption(const Options &o, const std::string &key, unsigned max) { return unsigned(wideInteger(get(o, key), max, key)); }
unsigned optional(const Options &o, const std::string &key, unsigned max, unsigned fallback = 0) {
    return o.count(key) ? uintOption(o, key, max) : fallback;
}
double decimal(const std::string &text, const std::string &key = "--value") {
    std::istringstream in(text); in.imbue(std::locale::classic()); double value = 0;
    require(!text.empty() && text.find_first_of(" \t\r\n") == std::string::npos &&
        bool(in >> value) && in.eof() && std::isfinite(value), key + " must be a finite decimal number");
    return value;
}
const std::map<std::string, IntelField> intelFields = {
    {"pl1", IntelField::Pl1}, {"pl2", IntelField::Pl2}, {"pl1-enable", IntelField::Pl1Enable},
    {"pl2-enable", IntelField::Pl2Enable}, {"pl1-clamp", IntelField::Pl1Clamp}, {"pl2-clamp", IntelField::Pl2Clamp},
    {"pl1-window", IntelField::Pl1Window}, {"pl2-window", IntelField::Pl2Window},
    {"hwp-min", IntelField::HwpMin}, {"hwp-max", IntelField::HwpMax}, {"hwp-desired", IntelField::HwpDesired}, {"hwp-epp", IntelField::HwpEpp},
    {"hwp-window-us", IntelField::HwpActivityWindow}, {"pl4", IntelField::Pl4},
    {"hwp-package-min", IntelField::HwpPackageMin}, {"hwp-package-max", IntelField::HwpPackageMax},
    {"hwp-package-desired", IntelField::HwpPackageDesired}, {"hwp-package-epp", IntelField::HwpPackageEpp},
    {"hwp-package-window-us", IntelField::HwpPackageActivityWindow}
};
const std::map<std::string, IntelEnergyField> energyFields = {
    {"efficient-turbo", IntelEnergyField::EfficientTurbo}, {"race-to-halt", IntelEnergyField::RaceToHalt}
};
const std::map<std::string, IntelTvbField> tvbFields = {
    {"ratio-clipping", IntelTvbField::RatioClipping}, {"voltage-optimization", IntelTvbField::VoltageOptimization},
    {"ring-down-bin", IntelTvbField::RingDownBin}
};
const std::map<std::string, IntelTvbTableField> tvbTableFields = {
    {"temperature-a", IntelTvbTableField::TemperatureA}, {"down-bins-a", IntelTvbTableField::DownBinsA},
    {"temperature-b", IntelTvbTableField::TemperatureB}, {"down-bins-b", IntelTvbTableField::DownBinsB}
};
enum class ShaperInput { Configuration, SaveArea, SmuLocal };
struct Command {
    std::string name, path, otherPath, field;
    bool editBoardLoadline = false;
    std::string vcore0Input, vcore1Input;
    std::map<std::string, std::string> w790Edits;
    std::map<std::string, std::string> panelEdits;
    Tr5FirstEdits boardFirst;
    unsigned cpu = 0, timeout = 10000, ccd = 0, core = 0, point = 0, group = 0;
    unsigned minimumRatio = 0, maximumRatio = 0;
    double value = 0;
    bool forEdit = false, pmMapCcds = false, pmGranite = false, topologyL3 = false, topologyAll = false;
    bool hasApobInstance = false;
    bool coreStatusPmProjection = false, coreStatusHobList = false, coreStatusTargetRow = false;
    unsigned coreStatusPmRow = 0;
    std::uint32_t apobInstance = 0;
    std::uint32_t pmVersion = 0;
    unsigned pmCaptured = 0, pmFusedCcds = 0;
    AmdPmOptions pmOptions;
    AmdGraniteMappingInput graniteMapping;
    AmdCurveSnapshot curve;
    unsigned pboScalar = 0, pboFmax = 0, pboExpectedMHz = 0, rail0 = 0, rail1 = 0;
    std::uint32_t pboExpected = 0, pboExpectedCaps = 0;
    std::uint32_t powerExpectedRaw = 0;
    unsigned shaperTier = 0;
    ShaperInput shaperInput = ShaperInput::Configuration;
    std::string shaperHostPath;
    std::array<std::uint32_t, 5> shaperExpected{};
    std::array<int, 3> shaperCounts{};
    unsigned firmwareIndex = 0;
    AmdPboLimit pboLimit = AmdPboLimit::Ppt;
    unsigned pboLimitValue = 0;
    bool ocEnabled = false;
    AmdOcFrequencyScope ocFrequencyScope = AmdOcFrequencyScope::AllCores;
    unsigned ocMHz = 0, ocCoreMask = 0;
    int margin = 0;
    bool multipleCores = false;
    SmuTarget smu; SmuCommand message; UmcTarget umc;
    IntelMemoryTarget memory;
    Request reg;
    IntelOcDomain domain = IntelOcDomain::Core;
    IntelOcVoltageMode mode = IntelOcVoltageMode::Adaptive;
    IntelTurboKind turboKind = IntelTurboKind::Primary;
};
Command parse(const std::vector<std::string> &args) {
    Command c; c.name = args.at(0);
    const std::set<std::string> hardware = {"amd-pm-native-read", "intel-iccmax-read", "intel-iccmax-set", "cpu", "amd-pstates", "intel-read", "intel-set", "intel-oc-read", "intel-oc-set", "intel-vf-read", "intel-vf-set", "intel-turbo-read", "intel-turbo-set",
        "intel-memory-read", "intel-clock-read", "intel-tvb-read", "intel-tvb-set", "intel-tvb-table", "intel-tvb-table-set", "intel-energy-read", "intel-energy-set", "intel-avx-read", "intel-avx-set", "intel-bclk-voltage-read", "intel-bclk-voltage-set", "intel-thermal-read", "intel-thermal-set", "intel-limits-read", "intel-limits-clear", "intel-uncore-read", "intel-uncore-set", "amd-smu-probe", "amd-smu-read", "amd-smu-send", "amd-curve-read", "amd-curve-set", "amd-pbo-scalar-read", "amd-pbo-scalar-set", "amd-topology", "amd-umc-read", "register-read", "register-write"};
    const bool memoryOffline = c.name == "intel-memory-decode";
    const bool boardOffline = c.name == "board-panel-decode";
    const bool clockOffline = c.name == "intel-clock-decode";
    const bool topologyOffline = c.name == "amd-topology-decode";
    const bool coreStatusOffline = c.name == "amd-core-status-decode";
    const bool shaperOffline = c.name == "amd-curve-shaper-preview";
    const bool umcOffline = c.name == "amd-umc-decode" || c.name == "amd-umc-diff";
    const bool pm = c.name == "amd-pm-read" || c.name == "amd-pm-decode";
    const bool pboCapabilityCommand = c.name == "amd-pbo-capabilities" || c.name == "amd-pbo-fmax-read" || c.name == "amd-pbo-fmax-set" || c.name == "amd-pbo-limit-set" ||
        c.name == "amd-oc-mode-set" || c.name == "amd-oc-frequency-set" || c.name == "amd-curve-all-set" ||
        c.name == "amd-ln2-read" || c.name == "amd-core-performance-read" ||
        c.name == "amd-power-adjustment-read" || c.name == "amd-power-adjustment-set" || c.name == "amd-curve-shaper-read" || c.name == "amd-curve-shaper-set";
    const bool rails = c.name == "amd-pbo-rails-encode";
    const bool layoutAudit = c.name == "amd-pm-layout-audit";
    const bool graniteMap = c.name == "amd-granite-map";
    require(hardware.count(c.name) || pboCapabilityCommand || rails || layoutAudit || graniteMap || c.name == "diagnose" || c.name == "inventory" || c.name == "spd-decode" || umcOffline || memoryOffline || boardOffline || clockOffline || topologyOffline || coreStatusOffline || shaperOffline || pm, "Unknown command: " + c.name);
    std::set<std::string> keys = {"--json"};
    if (hardware.count(c.name) || pboCapabilityCommand) { keys.insert("--cpu"); keys.insert("--timeout-ms"); }
    const bool rawRegister = c.name == "register-read" || c.name == "register-write";
    const bool writing = c.name == "amd-pbo-scalar-set" || c.name == "amd-curve-set" || c.name == "intel-iccmax-set" || c.name == "intel-bclk-voltage-set" || c.name == "intel-limits-clear" || c.name == "intel-thermal-set" || c.name == "intel-avx-set" || c.name == "intel-set" || c.name == "intel-oc-set" || c.name == "intel-vf-set" || c.name == "intel-turbo-set" || c.name == "intel-tvb-set" || c.name == "intel-tvb-table-set" || c.name == "intel-energy-set" || c.name == "intel-uncore-set" || c.name == "amd-smu-send" || c.name == "register-write";
    if (c.name == "intel-iccmax-set") keys.insert("--amps");
    const bool vf = c.name == "intel-vf-read" || c.name == "intel-vf-set";
    const bool turbo = c.name == "intel-turbo-read" || c.name == "intel-turbo-set";
    if (turbo) keys.insert("--core-type");
    if (c.name == "intel-turbo-set") { keys.insert("--group"); keys.insert("--value"); keys.insert("--field"); }
    if (c.name == "intel-uncore-set") { keys.insert("--minimum-ratio"); keys.insert("--maximum-ratio"); }
    if (c.name == "intel-avx-set") keys.insert("--offset");
    if (c.name == "intel-bclk-voltage-set") keys.insert("--enabled");
    if (c.name == "intel-thermal-set") keys.insert("--offset-degrees");
    if (c.name == "intel-limits-clear") keys.insert("--reason");
    if (c.name == "intel-energy-set" || c.name == "intel-tvb-set" || c.name == "intel-tvb-table-set") { keys.insert("--field"); keys.insert("--value"); }
    if (c.name == "intel-tvb-table" || c.name == "intel-tvb-table-set") keys.insert("--active-cores");
    if (c.name == "intel-tvb-table") keys.insert("--for-edit");
    if (rawRegister) {
        for (const char *key : {"--space", "--address", "--width", "--bus", "--device", "--function"}) keys.insert(key);
        if (writing) keys.insert("--value");
    }
    if (writing) keys.insert("--apply");
    if (c.name == "amd-pbo-fmax-set") { keys.insert("--mhz"); keys.insert("--expect-mhz"); keys.insert("--expect-caps"); keys.insert("--apply"); }
    if (c.name == "amd-pbo-limit-set") { keys.insert("--limit"); keys.insert("--value"); keys.insert("--expect-caps"); keys.insert("--apply"); }
    if (c.name == "amd-curve-all-set") for (const char *key : {"--margin","--expect-caps","--apply"}) keys.insert(key);
    if (c.name == "amd-core-performance-read") keys.insert("--firmware-index");
    if (c.name == "amd-power-adjustment-set") for (const char *key : {"--counts","--expect-raw","--expect-caps","--apply"}) keys.insert(key);
    if (c.name == "amd-oc-mode-set") for (const char *key : {"--enabled","--expect-caps","--apply"}) keys.insert(key);
    if (c.name == "amd-oc-frequency-set") for (const char *key : {"--scope","--ccd","--core","--cores","--mhz","--expect-caps","--apply"}) keys.insert(key);
    if (rails) { keys.insert("--rail0-mv"); keys.insert("--rail1-mv"); }
    if (layoutAudit) { keys.insert("--version"); keys.insert("--bytes"); keys.insert("--fused-ccds"); }
    if (graniteMap) for(const char *key:{"--version","--presence-mask","--core-mask0","--core-mask1","--smt"}) keys.insert(key);
    if (c.name == "intel-set" || c.name == "intel-oc-set") { keys.insert("--field"); keys.insert("--value"); }
    if (c.name == "intel-oc-read" || c.name == "intel-oc-set" || vf) keys.insert("--domain");
    if (c.name == "intel-oc-set") keys.insert("--mode");
    if (vf) keys.insert("--point");
    if (c.name == "intel-vf-read") keys.insert("--for-edit");
    if (c.name == "intel-vf-set") keys.insert("--value");
    const bool smu = c.name == "amd-smu-probe" || c.name == "amd-smu-read" || c.name == "amd-smu-send";
    if (smu) keys.insert("--profile");
    if (smu || c.name == "amd-umc-read") for (const char *key : {"--bus", "--device", "--function"}) keys.insert(key);
    if (c.name == "amd-smu-read" || c.name == "amd-smu-send") keys.insert("--message");
    if (c.name == "amd-smu-send") for (unsigned i = 0; i < 6; ++i) keys.insert("--arg" + std::to_string(i));
    if (c.name == "amd-curve-read" || c.name == "amd-curve-set") {
        keys.insert("--ccd"); keys.insert("--core"); keys.insert("--cores");
    }
    if (c.name == "amd-curve-set") { keys.insert("--margin"); keys.insert("--expect-raw"); }
    if (c.name == "amd-pbo-scalar-set") { keys.insert("--scalar"); keys.insert("--expect-raw"); keys.insert("--expect-caps"); }
    if (c.name == "amd-umc-read") { keys.insert("--bank"); keys.insert("--refresh-slot"); }
    if (c.name == "amd-topology") { keys.insert("--l3"); keys.insert("--all-cpus"); keys.insert("--apob"); }
    if (c.name == "amd-topology" || topologyOffline) keys.insert("--apob-instance");
    if (topologyOffline) keys.insert("--descriptor-hob");
    if (c.name == "spd-decode" || topologyOffline || coreStatusOffline || shaperOffline) keys.insert("--file");
    if (coreStatusOffline) { keys.insert("--hob-list"); keys.insert("--pm-version"); keys.insert("--pm-file"); keys.insert("--pm-row"); keys.insert("--pm-target-row"); }
    if (shaperOffline) { keys.insert("--save-area"); keys.insert("--smu-local"); keys.insert("--mp5-file"); keys.insert("--host-config"); }
    if (pm || c.name == "amd-pm-native-read") keys.insert("--bclk-mhz");
    if (c.name == "amd-pm-native-read") { keys.insert("--map-ccd"); keys.insert("--platform"); }
    if (c.name == "amd-pbo-fmax-read" || c.name == "amd-pbo-fmax-set" ||
        c.name == "amd-pbo-scalar-read" || c.name == "amd-pbo-scalar-set" ||
        c.name == "amd-pbo-capabilities" || c.name == "amd-pbo-limit-set" || c.name == "amd-oc-mode-set" || c.name == "amd-curve-all-set" || c.name == "amd-curve-shaper-read" || c.name == "amd-curve-shaper-set") keys.insert("--platform");
    if (c.name == "amd-curve-shaper-set")
        for (const char *key : {"--tier", "--counts", "--expect-words", "--expect-caps", "--apply"}) keys.insert(key);
    if (c.name == "amd-pm-decode") { keys.insert("--file"); keys.insert("--version"); }
    if (umcOffline || memoryOffline || clockOffline || boardOffline) keys.insert("--file");
    if (boardOffline) {
        for (const char *key : {"--vcore0", "--vcore1", "--vcore0-value", "--core0-offset", "--enable", "--field",
                                "--read-tmc-grid"})
            keys.insert(key);
        for (const auto &control : w790EditControls()) keys.insert(control.option);
        keys.insert("--panel-edit");
    }
    if (c.name == "intel-memory-read") { keys.insert("--controller"); keys.insert("--channel"); }
    if (c.name == "amd-umc-diff") keys.insert("--compare");
    Options options;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const auto key = args[i];
        require(keys.count(key) != 0, "Unknown option for " + c.name + ": " + key);
        if (boardOffline && (key == "--field" || key == "--panel-edit")) {
            require(i + 1 < args.size(), key + " requires CONTROL=TEXT");
            const auto &entry = args[++i];
            const auto equals = entry.find('=');
            require(equals != std::string::npos && equals > 0 && entry.compare(0, 2, "--") != 0,
                    key + " requires CONTROL=TEXT");
            auto &fields = key == "--field" ? c.boardFirst.fields : c.panelEdits;
            require(fields.emplace(entry.substr(0, equals), entry.substr(equals + 1)).second,
                    key == "--field" ? "Duplicate first Apply control" : "Duplicate panel control");
            continue;
        }
        require(!options.count(key), "Duplicate option: " + key);
        const bool flag = key == "--json" || key == "--apply" || key == "--for-edit" || key == "--map-ccd" ||
                          key == "--l3" || key == "--all-cpus" || key == "--read-tmc-grid";
        if (!flag) require(i + 1 < args.size() && args[i + 1].compare(0, 2, "--") != 0, "Missing value: " + key);
        options[key] = flag ? "true" : args[++i];
    }
    if (rawRegister) {
        const auto space = get(options, "--space");
        require(space == "msr" || space == "mmio" || space == "pci", "--space must be msr, mmio or pci");
        c.reg.space = space == "msr" ? Space::Msr : space == "pci" ? Space::Pci : Space::Memory;
        c.reg.write = writing;
        c.reg.width = c.reg.space == Space::Msr ? int(optional(options, "--width", 8, 8)) : int(uintOption(options, "--width", 8));
        c.reg.address = wideInteger(get(options, "--address"), c.reg.space == Space::Msr ? UINT32_MAX : c.reg.space == Space::Pci ? 255 : UINT64_MAX, "--address");
        if (writing) c.reg.value = wideInteger(get(options, "--value"), UINT64_MAX, "--value");
        if (c.reg.space == Space::Pci) {
            c.reg.bus = uintOption(options, "--bus", 255); c.reg.device = uintOption(options, "--device", 31);
            c.reg.function = uintOption(options, "--function", 7);
        } else {
            require(!options.count("--bus") && !options.count("--device") && !options.count("--function"), "PCI target options require --space pci");
        }
        require(validateRequest(c.reg) == ValidationError::None, "Invalid register width, alignment, address range or value width");
    }
    if (hardware.count(c.name) || pboCapabilityCommand) {
        c.topologyAll=options.count("--all-cpus")!=0;
        require(!c.topologyAll || !options.count("--cpu"), "--all-cpus and --cpu are mutually exclusive");
        if (c.topologyAll) c.cpu=0;
        else if (!rawRegister || c.reg.space == Space::Msr) c.cpu = uintOption(options, "--cpu", 1048575);
        else require(!options.count("--cpu"), "--cpu is only used with MSR registers; select an address or PCI target instead");
        c.reg.cpu = c.cpu;
        c.timeout = optional(options, "--timeout-ms", 120000, 10000);
        require(c.timeout > 0, "--timeout-ms must be 1..120000");
    }
    if (writing) require(options.count("--apply") != 0, "Settings commands require --apply; nothing was opened or changed");
    c.topologyL3=options.count("--l3")!=0;
    if(options.count("--apob")) {
        require(c.topologyAll,"--apob requires --all-cpus");
        c.path=get(options,"--apob"); require(!c.path.empty(),"Empty APOB path");
    }
    if (options.count("--apob-instance")) {
        require(topologyOffline || (c.topologyAll && options.count("--apob")),
            "--apob-instance requires --file or --all-cpus --apob");
        c.apobInstance = std::uint32_t(wideInteger(get(options, "--apob-instance"), UINT32_MAX, "--apob-instance"));
        c.hasApobInstance = true;
    }
    if (c.name == "intel-iccmax-set") {
        c.value = decimal(get(options, "--amps"), "--amps"); std::uint32_t encoded = 0;
        require(!encodeIntelIccMax(c.value, 0, encoded), "--amps must be 1..511.75 in exact 0.25 A steps");
    }
    if (c.name == "intel-tvb-table" || c.name == "intel-tvb-table-set") {
        c.forEdit = options.count("--for-edit") != 0;
        if (c.forEdit || writing) require(options.count("--active-cores"), "Editing requires one explicit --active-cores entry");
        if (options.count("--active-cores")) {
        c.point = uintOption(options, "--active-cores", 8);
        require(c.point >= 1, "--active-cores must be 1..8; omit to scan all candidates");
        }
        if (writing) {
            c.field = get(options, "--field");
            require(tvbTableFields.count(c.field), "TVB table field must be temperature-a, down-bins-a, temperature-b or down-bins-b");
            c.value = uintOption(options, "--value", c.field.compare(0,11,"temperature") == 0 ? 100 : 10);
        }
    }
    if (c.name == "intel-avx-set") c.value = uintOption(options, "--offset", 31);
    if (c.name == "intel-bclk-voltage-set") c.value = uintOption(options, "--enabled", 1);
    if (c.name == "intel-thermal-set") c.value = uintOption(options, "--offset-degrees", 63);
    if (c.name == "intel-limits-clear") {
        c.field=get(options,"--reason");
        require(intelLimitLogMask(c.field)!=0,"Unknown limit reason; use a listed key or all");
    }
    if (c.name == "intel-energy-set") {
        c.field = get(options, "--field");
        require(energyFields.count(c.field), "Field must be efficient-turbo or race-to-halt");
        c.value = uintOption(options, "--value", 1);
    }
    if (c.name == "intel-tvb-set") {
        c.field = get(options, "--field");
        require(tvbFields.count(c.field), "Field must be ratio-clipping, voltage-optimization or ring-down-bin");
        c.value = uintOption(options, "--value", 1);
    }
    if (c.name == "intel-uncore-set") {
        c.minimumRatio = uintOption(options, "--minimum-ratio", 127);
        c.maximumRatio = uintOption(options, "--maximum-ratio", 127);
        std::uint64_t encoded = 0;
        require(!encodeIntelUncoreRange(0, c.minimumRatio, c.maximumRatio, encoded), "Ring / LLC range requires 1 <= minimum <= maximum <= 127");
    }
    if (turbo) {
        const auto kind = get(options, "--core-type");
        require(kind == "p" || kind == "e", "--core-type must be p or e");
        c.turboKind = kind == "p" ? IntelTurboKind::Primary : IntelTurboKind::Secondary;
        if (writing) {
            c.group = uintOption(options, "--group", 7); c.value = decimal(get(options, "--value"));
            c.field = options.count("--field") ? get(options, "--field") : "ratio";
            require(c.field == "ratio" || c.field == "active-cores", "Turbo field must be ratio or active-cores");
            require(c.value >= 1 && c.value <= (c.field == "active-cores" ? 255 : 85) && std::floor(c.value) == c.value,
                c.field == "active-cores" ? "Active-core threshold must be an integer 1..255; the terminal group is protected" : "Turbo group ratio must be an integer 1..85");
        }
    }
    if (c.name == "intel-set" || c.name == "intel-oc-set") {
        c.field = get(options, "--field"); c.value = decimal(get(options, "--value"));
        if (c.name == "intel-set") {
            const auto field = intelFields.find(c.field);
            require(field != intelFields.end(), "Unknown Intel control field: " + c.field);
            const auto f = field->second;
            if (f == IntelField::Pl1 || f == IntelField::Pl2) require(c.value > 0 && c.value <= 32767, "Power must be >0 and <=32767 W; hardware units impose further limits");
            else if (f == IntelField::Pl4) require(c.value > 0 && c.value <= 8191, "PL4 must be >0 and <=8191 W; hardware units impose further limits");
            else if (f == IntelField::Pl1Window || f == IntelField::Pl2Window) require(c.value > 0 && c.value <= raplWindowSeconds(127, 0), "Averaging window is out of range");
            else if (f <= IntelField::Pl2Clamp) require(c.value == 0 || c.value == 1, "Enable/clamp must be 0 or 1");
            else if (f == IntelField::HwpActivityWindow || f == IntelField::HwpPackageActivityWindow) require(c.value >= 0 && c.value <= 1270000000 && std::floor(c.value) == c.value, "HWP window must be an integer 0..1270000000 us (0 = automatic)");
            else require(c.value >= 0 && c.value <= 255 && std::floor(c.value) == c.value, "HWP value must be an integer 0..255");
        } else {
            require(c.field == "offset-mv" || c.field == "max-ratio" || c.field == "target-mv", "OC field must be offset-mv, max-ratio or target-mv");
            std::uint32_t encoded = 0;
            if (c.field == "target-mv") {
                const auto mode = get(options, "--mode");
                require(mode == "adaptive" || mode == "override", "--mode must be adaptive or override");
                c.mode = mode == "adaptive" ? IntelOcVoltageMode::Adaptive : IntelOcVoltageMode::Override;
                require(c.value >= 1 && c.value <= 2000 && std::floor(c.value) == c.value, "Voltage target must be an integer 1..2000 mV");
                require(!encodeIntelOcVoltage(unsigned(c.value), c.mode, 0, encoded), "Invalid voltage target or mode");
            } else {
                require(!options.count("--mode"), "--mode is only valid with --field target-mv");
                if (c.field == "offset-mv") require(!encodeIntelOcOffset(c.value, 0, encoded), "Voltage offset is out of range");
                else require(c.value >= 1 && c.value <= 85 && std::floor(c.value) == c.value, "Maximum ratio must be an integer 1..85");
            }
        }
    }
    if (c.name == "intel-oc-read" || c.name == "intel-oc-set" || vf) {
        const auto domain = get(options, "--domain");
        require(domain == "core" || domain == "cache", "--domain must be core or cache");
        c.domain = domain == "core" ? IntelOcDomain::Core : IntelOcDomain::Cache;
    }
    if (vf && (writing || options.count("--point"))) {
        c.point = uintOption(options, "--point", 15);
        require(c.point > 0, "--point must be 1..15; omit it to query all candidates");
    }
    c.forEdit = options.count("--for-edit") != 0;
    if (c.forEdit) require(c.point > 0, "--for-edit requires one explicit --point (1..15)");
    if (c.name == "intel-vf-set") {
        c.value = decimal(get(options, "--value")); std::uint32_t encoded = 0;
        require(!encodeIntelOcOffset(c.value, 0, encoded), "V/F offset is out of range");
    }
    c.smu.cpu = c.umc.cpu = c.memory.cpu = c.cpu;
    if (c.name == "intel-memory-read") { c.memory.controller = uintOption(options,"--controller",1); c.memory.channel = uintOption(options,"--channel",1); }
    if (smu || c.name == "amd-umc-read") {
        c.smu.bus = c.umc.bus = optional(options, "--bus", 255);
        c.smu.device = c.umc.device = optional(options, "--device", 31);
        c.smu.function = c.umc.function = optional(options, "--function", 7);
    }
    if (smu) {
        const auto profile = get(options, "--profile");
        const bool graniteAllowed = c.name == "amd-smu-probe" || c.name == "amd-smu-read";
        require(profile == "shimada" || profile == "phoenix" || profile == "gpt" ||
                (graniteAllowed && profile == "granite-ridge"),
                graniteAllowed ? "--profile must be shimada, phoenix, gpt or granite-ridge"
                               : "--profile must be shimada, phoenix or gpt");
        c.smu.profile = profile == "shimada" ? SmuProfile::Shimada :
                        profile == "phoenix" ? SmuProfile::Phoenix :
                        profile == "granite-ridge" ? SmuProfile::GraniteRidge : SmuProfile::Gpt;
    }
    if (c.name == "amd-smu-read") {
        c.message.message = uintOption(options, "--message", UINT32_MAX);
        require(allowedSmuReadMessage(c.smu.profile, c.message.message),
                c.smu.profile == SmuProfile::GraniteRidge
                    ? "Granite Ridge read-only query message must be 1, 2 or 5"
                    : "Query message must be 1 or 2");
    } else if (c.name == "amd-smu-send") {
        c.message.message = uintOption(options, "--message", UINT32_MAX);
        require(allowedSmuMessage(c.smu.profile, c.message.message), "Message is not in the recovered profile allowlist");
        c.message.args[0] = uintOption(options, "--arg0", UINT32_MAX);
        for (unsigned i = 1; i < 6; ++i) c.message.args[i] = optional(options, "--arg" + std::to_string(i), UINT32_MAX);
    }
    if (c.name == "amd-curve-read" || c.name == "amd-curve-set") {
        c.ccd = c.curve.ccd = uintOption(options, "--ccd", 15);
        require(options.count("--core") + options.count("--cores") == 1, "Choose exactly one of --core and --cores");
        c.multipleCores = options.count("--cores") != 0;
        if (c.multipleCores) require(parseAmdCurveCores(get(options, "--cores"), c.curve.coreMask), "--cores requires ascending unique indices 0..7, e.g. 0,2,7");
        else { c.core = uintOption(options, "--core", 7); c.curve.coreMask = 1u << c.core; }
        c.smu.profile = SmuProfile::Shimada;
        if (c.name == "amd-curve-set") {
            const auto value = get(options, "--margin");
            const auto start = !value.empty() && value[0] == '-' ? 1u : 0u;
            require(start < value.size() && value.find_first_not_of("0123456789", start) == std::string::npos,
                    "--margin requires an integer CO count -50..50, not mV");
            const auto magnitude = wideInteger(value.substr(start), 50, "--margin");
            c.margin = start ? -int(magnitude) : int(magnitude);
            const auto values = get(options, "--expect-raw"); std::size_t begin = 0;
            for (unsigned core = 0; core < 8; ++core) if (c.curve.coreMask & (1u << core)) {
                require(begin < values.size(), "--expect-raw needs one raw value per selected core in ascending order");
                const auto end = values.find(',', begin);
                const auto raw = std::uint32_t(wideInteger(values.substr(begin, end == std::string::npos ? end : end-begin), UINT32_MAX, "--expect-raw"));
                require(raw <= 50 || raw >= UINT32_MAX-49, "--expect-raw must encode a signed 32-bit CO count -50..50");
                c.curve.raw[core] = raw;
                begin = end == std::string::npos ? values.size()+1 : end+1;
            }
            require(begin == values.size()+1, "--expect-raw has extra values or a trailing separator");
            c.curve.valid = true;
        }
    }
    if (c.name == "amd-pbo-scalar-read" || c.name == "amd-pbo-scalar-set") {
        c.smu.profile = SmuProfile::Shimada;
        if (c.name == "amd-pbo-scalar-set") {
            c.pboScalar = uintOption(options, "--scalar", 10);
            require(c.pboScalar >= 1, "--scalar requires an integer multiplier 1..10");
            c.pboExpected = uintOption(options, "--expect-raw", UINT32_MAX);
            double decoded = 0;
            require(decodeAmdPboScalar(c.pboExpected, decoded), "--expect-raw must be the exact nonnegative finite binary32 query word in 0..10");
        }
    }
    if (pboCapabilityCommand) {
        c.smu.profile = SmuProfile::Shimada;
        if (c.name == "amd-power-adjustment-set") {
            require(options.count("--apply"), "Power adjustment requires --apply");
            const auto text = get(options,"--counts");
            const auto start = !text.empty() && text[0] == '-' ? 1u : 0u;
            require(start < text.size() && text.find_first_not_of("0123456789",start) == std::string::npos,
                    "--counts requires a decimal integer -10..5; physical units are unverified");
            const auto magnitude = wideInteger(text.substr(start),start ? 10 : 5,"--counts");
            c.margin = start ? -int(magnitude) : int(magnitude);
            c.powerExpectedRaw = uintOption(options,"--expect-raw",UINT32_MAX);
            int previous = 0;
            require(decodeAmdPowerAdjustment(c.powerExpectedRaw,previous), "--expect-raw must be a sign-extended 8-bit query word");
            c.pboExpected = uintOption(options,"--expect-caps",UINT32_MAX);
            require(amdPboFmaxAvailable(c.pboExpected), "Power adjustment requires PBO available and manual OC disabled");
        }
        if (c.name == "amd-core-performance-read") c.firmwareIndex = uintOption(options,"--firmware-index",127);
        if (c.name == "amd-oc-mode-set" || c.name == "amd-oc-frequency-set") {
            require(options.count("--apply"), "Manual OC settings require --apply");
            c.pboExpected = uintOption(options, "--expect-caps", UINT32_MAX);
        }
        if (c.name == "amd-oc-mode-set") {
            const auto enabled = get(options,"--enabled");
            require(enabled == "0" || enabled == "1", "--enabled must be 0 or 1");
            c.ocEnabled = enabled == "1";
        }
        if (c.name == "amd-oc-frequency-set") {
            const auto scope = get(options,"--scope");
            require(scope == "all-cores" || scope == "core" || scope == "cores", "--scope must be all-cores, core or cores");
            c.ocFrequencyScope = scope == "core" ? AmdOcFrequencyScope::Core : scope == "cores" ? AmdOcFrequencyScope::Cores : AmdOcFrequencyScope::AllCores;
            if (c.ocFrequencyScope == AmdOcFrequencyScope::Core) {
                require(!options.count("--cores"), "Single-core scope does not accept --cores");
                c.ccd = uintOption(options,"--ccd",15); c.core = uintOption(options,"--core",7);
            } else if (c.ocFrequencyScope == AmdOcFrequencyScope::Cores) {
                require(!options.count("--core"), "Selected-core scope does not accept --core");
                c.ccd = uintOption(options,"--ccd",15);
                require(parseAmdCurveCores(get(options,"--cores"),c.ocCoreMask), "--cores requires an explicit ascending list of firmware indices 0..7, e.g. 0,2,7");
            } else require(!options.count("--ccd") && !options.count("--core") && !options.count("--cores"), "All-core scope does not accept individual CCD/core selectors");
            const auto mhz = get(options,"--mhz");
            require(!mhz.empty() && mhz.find_first_not_of("0123456789") == std::string::npos, "--mhz requires an unsigned decimal integer");
            c.ocMHz = uintOption(options,"--mhz",0xfffff);
            require(c.ocMHz != 0, "--mhz must be 1..1048575 (encoding range, not operating recommendations)");
            require(amdManualOcEnabled(c.pboExpected), "Manual OC must already be enabled; the frequency command never changes mode");
        }
        if (c.name == "amd-pbo-limit-set") {
            require(options.count("--apply"), "Setting a PBO limit requires --apply; acknowledgement does not verify the effective limit");
            const auto kind = get(options, "--limit");
            require(kind == "ppt" || kind == "tdc" || kind == "edc" || kind == "temperature", "--limit must be ppt, tdc, edc or temperature");
            c.pboLimit = kind == "ppt" ? AmdPboLimit::Ppt : kind == "tdc" ? AmdPboLimit::Tdc : kind == "edc" ? AmdPboLimit::Edc : AmdPboLimit::Temperature;
            const auto value = get(options, "--value");
            require(!value.empty() && value.find_first_not_of("0123456789") == std::string::npos, "--value requires an unsigned decimal integer");
            c.pboLimitValue = uintOption(options, "--value", amdPboLimitMaximum(c.pboLimit));
            require(c.pboLimitValue != 0, "PPT/TDC/EDC require 1..2000 W/A; temperature requires 1..100 C. These are application bounds, not operating recommendations");
            c.pboExpected = uintOption(options, "--expect-caps", UINT32_MAX);
            require(amdPboLimitsAvailable(c.pboExpected), "Expected capabilities must report power limits available and manual OC disabled");
        }
        if (c.name == "amd-curve-all-set") {
            require(options.count("--apply"), "All-core curve settings require --apply");
            const auto text = get(options,"--margin");
            const auto start = !text.empty() && text[0] == '-' ? 1u : 0u;
            require(start < text.size() && text.find_first_not_of("0123456789",start) == std::string::npos,
                    "--margin requires an integer CO count -50..50, not mV");
            const auto magnitude = wideInteger(text.substr(start),50,"--margin");
            c.margin = start ? -int(magnitude) : int(magnitude);
            c.pboExpected = uintOption(options,"--expect-caps",UINT32_MAX);
            require(amdAllCoreCurveAvailable(c.pboExpected), "All-core curve requires PBO available and manual OC disabled");
        }
        if (c.name == "amd-pbo-fmax-set") {
            require(options.count("--apply"), "Setting Fmax requires --apply; only the stored ceiling is read back, not operating clocks");
            c.pboFmax = uintOption(options, "--mhz", 0xfffff);
            require(c.pboFmax != 0, "--mhz must be 1..1048575 (encoding range, not an operating recommendation)");
            c.pboExpectedMHz = uintOption(options, "--expect-mhz", 0xfffff);
            c.pboExpected = uintOption(options, "--expect-caps", UINT32_MAX);
            require(amdPboFmaxAvailable(c.pboExpected), "Expected capabilities must report PBO available and manual OC disabled");
        }
    }
    if (rails) {
        c.rail0 = uintOption(options, "--rail0-mv", 2800); c.rail1 = uintOption(options, "--rail1-mv", 2800);
        require(!encodeLegacyAmdPboRails(c.rail0, c.rail1).error, "Nonzero rails must be 250..2800 mV in exact 5 mV steps (encoding only)");
    }
    if (layoutAudit) {
        c.pmVersion = uintOption(options, "--version", UINT32_MAX);
        c.pmCaptured = uintOption(options, "--bytes", UINT32_MAX);
        c.pmFusedCcds = uintOption(options, "--fused-ccds", 16);
        require(c.pmFusedCcds > 0, "--fused-ccds requires explicit original-constructor input 1..16; physical topology is not inferred");
    }
    if (c.name == "amd-umc-read") { c.umc.bank = uintOption(options, "--bank", 22); c.umc.refreshSlot = uintOption(options, "--refresh-slot", 15); }
    if (c.name == "spd-decode") { c.path = get(options, "--file"); require(!c.path.empty(), "Empty SPD path"); }
    if (topologyOffline) {
        c.path=get(options,"--file"); require(!c.path.empty(),"Empty topology record path");
        if (options.count("--descriptor-hob")) {
            c.otherPath = get(options,"--descriptor-hob");
            require(!c.otherPath.empty(),"Empty APOB descriptor HOB list path");
        }
    }
    if (coreStatusOffline) {
        require(options.count("--file") + options.count("--hob-list") == 1, "Choose --file or --hob-list");
        c.coreStatusHobList = options.count("--hob-list") != 0;
        c.path=get(options,c.coreStatusHobList ? "--hob-list" : "--file"); require(!c.path.empty(),"Empty core-status record path");
        c.coreStatusPmProjection=options.count("--pm-version")!=0;
        if(c.coreStatusPmProjection) c.pmVersion=uintOption(options,"--pm-version",UINT32_MAX);
        if (options.count("--pm-file")) {
            c.otherPath = get(options, "--pm-file");
            require(c.coreStatusPmProjection && !c.otherPath.empty(), "--pm-file requires a PM path and --pm-version");
        }
        c.coreStatusTargetRow = options.count("--pm-target-row") != 0;
        if (c.coreStatusTargetRow || options.count("--pm-row")) {
            require(!(c.coreStatusTargetRow && options.count("--pm-row")), "Choose one PM row type");
            require(!c.otherPath.empty(), "PM row selection requires --pm-file");
            c.coreStatusPmRow = c.coreStatusTargetRow ?
                uintOption(options, "--pm-target-row", GraniteHobPmTargetRowCount - 1) :
                uintOption(options, "--pm-row", GraniteHobPmRowCount - 1);
        }
    }
    if (shaperOffline) {
        require(options.count("--file") + options.count("--save-area") + options.count("--smu-local") == 1,
                "Use exactly one of --file, --save-area or --smu-local");
        if (options.count("--smu-local")) {
            c.shaperInput = ShaperInput::SmuLocal;
            c.path = get(options, "--smu-local");
        } else if (options.count("--save-area")) {
            c.shaperInput = ShaperInput::SaveArea;
            c.path = get(options, "--save-area");
        } else {
            c.path = get(options, "--file");
        }
        require(!c.path.empty(), "Empty Shaper input path");
        if (options.count("--mp5-file")) {
            c.otherPath = get(options, "--mp5-file");
            require(!c.otherPath.empty(), "Empty MP5 receiver table path");
        }
        if (options.count("--host-config")) {
            require(c.shaperInput == ShaperInput::SmuLocal, "--host-config requires a base-zero --smu-local image");
            c.shaperHostPath = get(options, "--host-config");
            require(!c.shaperHostPath.empty(), "Empty host configuration path");
        }
    }
    c.pmMapCcds = options.count("--map-ccd") != 0;
    if ((pm || c.name == "amd-pm-native-read") && options.count("--bclk-mhz")) {
        c.pmOptions.hasBclk = true; c.pmOptions.bclkMHz = decimal(get(options, "--bclk-mhz"), "--bclk-mhz");
        require(c.pmOptions.bclkMHz > 0, "--bclk-mhz must be positive");
    }
    if ((c.name == "amd-pbo-fmax-read" || c.name == "amd-pbo-fmax-set" ||
         c.name == "amd-pbo-scalar-read" || c.name == "amd-pbo-scalar-set" ||
         c.name == "amd-pbo-capabilities" || c.name == "amd-pbo-limit-set" || c.name == "amd-oc-mode-set" || c.name == "amd-curve-all-set" || c.name == "amd-curve-shaper-read" || c.name == "amd-curve-shaper-set") && options.count("--platform")) {
        const auto platform = get(options,"--platform");
        require(platform == "shimada" || platform == "granite-ridge", "--platform must be shimada or granite-ridge");
        c.smu.profile = platform == "granite-ridge" ? SmuProfile::GraniteRidge : SmuProfile::Shimada;
    }
    if(c.name=="amd-curve-all-set" && c.smu.profile==SmuProfile::GraniteRidge)
        require(c.margin<=30,"Granite all-core curve requires -50..30 CO counts, not mV");
    if(c.name=="amd-curve-shaper-read" || c.name=="amd-curve-shaper-set")
        require(c.smu.profile==SmuProfile::GraniteRidge,"Curve Shaper requires explicit --platform granite-ridge");
    if(c.name=="amd-curve-shaper-set") {
        require(options.count("--apply"),"Curve Shaper settings require --apply; verification covers saved offsets only");
        c.shaperTier=uintOption(options,"--tier",4);
        c.pboExpectedCaps=uintOption(options,"--expect-caps",UINT32_MAX);
        require(amdAllCoreCurveAvailable(c.pboExpectedCaps),"Curve Shaper editing requires PBO available and manual OC disabled");
        const auto list=[](const std::string &text,std::size_t count,const std::string &key) {
            std::vector<std::string> parts;
            std::size_t begin=0;
            for(;;) {
                const auto end=text.find(',',begin);
                const auto part=text.substr(begin,end==std::string::npos?end:end-begin);
                require(!part.empty(),"Empty item in "+key);
                parts.push_back(part);
                if(end==std::string::npos)break;
                begin=end+1;
            }
            require(parts.size()==count,key+" requires exactly "+std::to_string(count)+" comma-separated values");
            return parts;
        };
        const auto words=list(get(options,"--expect-words"),5,"--expect-words");
        for(unsigned i=0;i<5;++i)c.shaperExpected[i]=std::uint32_t(wideInteger(words[i],UINT32_MAX,"--expect-words"));
        std::array<std::array<int,3>,5> previous{};
        require(decodeAmdCurveShaper(c.shaperExpected,previous),"--expect-words must preserve all five tier tags in order");
        std::uint32_t encoded=0;
        for(unsigned i=0;i<5;++i)
            require(!encodeAmdCurveShaper(i,previous[i],encoded),"All 15 previous offsets must be in -50..30; refusing implicit normalization of another tier");
        const auto counts=list(get(options,"--counts"),3,"--counts");
        for(unsigned i=0;i<3;++i) {
            const auto &v=counts[i];const bool negative=v[0]=='-';const std::size_t start=negative?1:0;
            require(start<v.size() && v.find_first_not_of("0123456789",start)==std::string::npos,
                "--counts requires three decimal integers -50..30; these are counts, not mV");
            const int magnitude=int(wideInteger(v.substr(start),negative?50:30,"--counts"));
            c.shaperCounts[i]=negative?-magnitude:magnitude;
        }
        require(!encodeAmdCurveShaper(c.shaperTier,c.shaperCounts,encoded),"Invalid Curve Shaper tier or count");
    }
    if (c.name == "amd-pbo-scalar-set") {
        if (c.smu.profile == SmuProfile::GraniteRidge) {
            c.pboExpectedCaps = uintOption(options,"--expect-caps",UINT32_MAX);
            require(amdPboFmaxAvailable(c.pboExpectedCaps),"Granite scalar requires PBO available and manual OC disabled");
        } else require(!options.count("--expect-caps"),"--expect-caps for scalar requires --platform granite-ridge");
    }
    if (c.name == "amd-pm-native-read" && options.count("--platform")) {
        const auto platform = get(options,"--platform");
        require(platform == "shimada" || platform == "granite-ridge", "--platform must be shimada or granite-ridge");
        c.pmGranite = platform == "granite-ridge";
        require(!c.pmGranite || !c.pmOptions.hasBclk, "Granite Ridge does not support --bclk-mhz");
    }
    if (c.name == "amd-pm-decode") {
        c.path = get(options, "--file"); require(!c.path.empty(), "Empty PM capture path");
        if (options.count("--version")) {
            c.pmVersion = uintOption(options, "--version", UINT32_MAX);
            require(amdPmTableSize(c.pmVersion) != 0, "Unsupported exact PM table version");
        }
    }
    if (boardOffline && (options.count("--vcore0") || options.count("--vcore1"))) {
        c.editBoardLoadline = true;
        if (options.count("--vcore0")) c.vcore0Input = get(options, "--vcore0");
        if (options.count("--vcore1")) c.vcore1Input = get(options, "--vcore1");
    }
    if (boardOffline) {
        const std::pair<const char *, const char *> firstEntries[] = {
            {"--vcore0-value", "lineEdit"},
            {"--core0-offset", "lineEdit_20"}
        };
        for (const auto &entry : firstEntries) {
            if (options.count(entry.first))
                require(c.boardFirst.fields.emplace(entry.second, get(options, entry.first)).second,
                        "Duplicate first Apply control");
        }
        if (options.count("--enable")) {
            const auto value = get(options, "--enable");
            require(value == "on" || value == "off", "--enable must be on or off");
            c.boardFirst.checked = value == "on" ? 1 : 0;
        }
        if (options.count("--read-tmc-grid")) c.boardFirst.readTmcGrid = 1;
        std::map<std::string, std::size_t> matchedByAction;
        for (const auto &control : w790EditControls()) {
            if (!options.count(control.option)) continue;
            ++matchedByAction[control.action];
            c.w790Edits.emplace(control.control, get(options, control.option));
        }
        require(c.w790Edits.empty() || std::any_of(matchedByAction.begin(), matchedByAction.end(),
                [&](const std::pair<const std::string, std::size_t> &entry) { return entry.second == c.w790Edits.size(); }),
                "Choose edits for a single W790 capture");
        const bool first = !c.boardFirst.fields.empty() || c.boardFirst.checked != -1 || c.boardFirst.readTmcGrid != -1;
        require(int(first) + int(c.editBoardLoadline) + int(!c.w790Edits.empty()) + int(!c.panelEdits.empty()) <= 1,
                "Choose edits for a single original board action");
    }
    if (umcOffline || memoryOffline || clockOffline || boardOffline) {
        c.path = get(options, "--file"); require(!c.path.empty(), "Empty snapshot path");
        if (c.name == "amd-umc-diff") { c.otherPath = get(options, "--compare"); require(!c.otherPath.empty(), "Empty comparison path"); }
    }
    if (graniteMap) {
        c.graniteMapping.tableVersion=uintOption(options,"--version",UINT32_MAX);
        c.graniteMapping.presenceMask=uintOption(options,"--presence-mask",UINT32_MAX);
        c.graniteMapping.coreMasks[0]=uintOption(options,"--core-mask0",UINT32_MAX);
        c.graniteMapping.coreMasks[1]=uintOption(options,"--core-mask1",UINT32_MAX);
        const auto smt=get(options,"--smt"); require(smt=="on" || smt=="off","--smt must be explicitly on or off");
        c.graniteMapping.smt=smt=="on";
    }
    return c;
}
std::string identity(const CpuIdentity &id) {
    if (id.error) return "null";
    return object({{"vendor", quote(id.amd ? "AuthenticAMD" : id.intel ? "GenuineIntel" : "unknown")},
        {"family", number(id.family)}, {"model", number(id.model)}, {"stepping", number(id.stepping)}, {"signature", hex(id.signature)}});
}
std::string pci(unsigned bus, unsigned device, unsigned function) {
    return object({{"domain", "0"}, {"bus", number(bus)}, {"device", number(device)}, {"function", number(function)}});
}
std::string ocSnapshot(const IntelOcSnapshot &s) {
    const bool valid = s.valid && !s.error;
    return object({{"valid", boolean(valid)}, {"error", number(s.error)}, {"identity", identity(s.identity)},
        {"editable", boolean(valid && hasIntelOcProfile(s.identity) && !s.locked)},
        {"locked", boolean(s.locked)}, {"firmware_status", number(s.response.firmwareStatus)},
        {"raw", valid ? hex(s.response.data) : "null"},
        {"offset_mv", valid ? number(intelOcOffsetMillivolts(s.response.data)) : "null"},
        {"target_mv", valid ? number(intelOcTargetMillivolts(s.response.data)) : "null"},
        {"target_mode", valid ? quote(intelOcVoltageMode(s.response.data) == IntelOcVoltageMode::Adaptive ? "adaptive" : "override") : "null"},
        {"max_ratio", valid ? number(s.response.data & 255) : "null"}});
}
std::string tvbSnapshot(const IntelTvbSnapshot &s) {
    const bool valid = s.valid && !s.error;
    return object({{"error", number(s.error)}, {"valid", boolean(valid)}, {"identity", identity(s.identity)},
        {"editable", boolean(intelTvbEditable(s))}, {"raw", valid ? hex(s.response.data) : "null"},
        {"query_attempted", boolean(s.response.commandAttempted)}, {"query_completed", boolean(s.response.completed)},
        {"firmware_status", s.response.completed ? number(s.response.firmwareStatus) : "null"},
        {"locked", valid ? boolean((s.flexRatio & (UINT64_C(1) << 20)) != 0) : "null"},
        {"ratio_clipping_enabled", valid ? boolean(intelTvbRatioClipping(s.response.data)) : "null"},
        {"voltage_optimization_enabled", valid ? boolean(intelTvbVoltageOptimization(s.response.data)) : "null"},
        {"ring_down_bin_enabled", valid ? boolean(intelRingDownBin(s.response.data)) : "null"}});
}
std::string tvbTableEditSnapshot(const IntelTvbTableEditSnapshot &s) {
    const bool valid = s.valid && !s.error;
    const auto fields = decodeIntelTvbThresholds(s.value.data);
    return object({{"error", number(s.error)}, {"valid", boolean(valid)}, {"active_cores", number(s.activeCores)},
        {"editable", boolean(intelTvbTableEditable(s))}, {"configuration", tvbSnapshot(s.configuration)},
        {"raw", valid ? hex(s.value.data) : "null"}, {"query_attempted", boolean(s.value.commandAttempted)},
        {"query_completed", boolean(s.value.completed)},
        {"firmware_status", s.value.completed ? number(s.value.firmwareStatus) : "null"},
        {"within_editing_profile", valid ? boolean(intelTvbTableValuesEditable(s.value.data)) : "null"},
        {"temperature_a_c", valid ? number(fields.temperatureA) : "null"},
        {"down_bins_a", valid ? number(fields.downBinsA) : "null"},
        {"temperature_b_c", valid ? number(fields.temperatureB) : "null"},
        {"down_bins_b", valid ? number(fields.downBinsB) : "null"}});
}
std::string limitsSnapshot(const IntelLimitsSnapshot &s) {
    const bool valid=intelLimitsValid(s); std::vector<std::string> rows;
    if (valid) for (const auto &r:intelLimitReasons()) rows.push_back(object({
        {"key",quote(r.key)},{"label",quote(r.label)},{"status_bit",number(r.bit)},{"log_bit",number(r.bit+16)},
        {"active",boolean((s.raw & (UINT64_C(1)<<r.bit))!=0)},
        {"logged",boolean((s.raw & (UINT64_C(1)<<(r.bit+16)))!=0)}}));
    return object({{"error",number(s.error)},{"valid",boolean(valid)},{"identity",identity(s.identity)},
        {"raw",valid?hex(s.raw,16):"null"},{"reasons",array(rows)}});
}
std::string thermalSnapshot(const IntelThermalSnapshot &s) {
    const bool valid=s.valid && !s.error;
    return object({{"error",number(s.error)},{"valid",boolean(valid)},{"identity",identity(s.identity)},
        {"editable",boolean(intelThermalEditable(s))},{"raw",valid?hex(s.raw):"null"},
        {"platform_info_raw",valid?hex(s.platformInfo):"null"},
        {"locked",valid?boolean((s.raw & (UINT64_C(1)<<31))!=0):"null"},
        {"offset_programmable",valid?boolean((s.platformInfo & (UINT64_C(1)<<30))!=0):"null"},
        {"default_tcc_c",valid?number(intelDefaultTccTemperature(s.raw)):"null"},
        {"offset_c",valid?number(intelTccOffset(s.raw)):"null"},
        {"activation_c",valid?number(intelTccTemperature(s.raw)):"null"}});
}
std::string avxSnapshot(const IntelAvxSnapshot &s) {
    const bool valid=s.valid && !s.error;
    return object({{"error",number(s.error)},{"valid",boolean(valid)},{"identity",identity(s.identity)},
        {"editable",boolean(intelAvxEditable(s))},{"raw",valid?hex(s.response.data):"null"},
        {"query_attempted",boolean(s.response.commandAttempted)},{"query_completed",boolean(s.response.completed)},
        {"firmware_status",s.response.completed?number(s.response.firmwareStatus):"null"},
        {"locked",valid?boolean((s.flexRatio & (UINT64_C(1)<<20))!=0):"null"},
        {"avx2_offset_bins",valid?number(intelAvx2Offset(s.response.data)):"null"}});
}
std::string bclkVoltageSnapshot(const IntelBclkVoltageSnapshot &s) {
    const bool valid=s.valid && !s.error;
    return object({{"error",number(s.error)},{"valid",boolean(valid)},{"identity",identity(s.identity)},
        {"editable",boolean(intelBclkVoltageEditable(s))},{"raw",valid?hex(s.response.data):"null"},
        {"query_attempted",boolean(s.response.commandAttempted)},{"query_completed",boolean(s.response.completed)},
        {"firmware_status",s.response.completed?number(s.response.firmwareStatus):"null"},
        {"locked",valid?boolean((s.flexRatio & (UINT64_C(1)<<20))!=0):"null"},
        {"enabled",valid?boolean(intelBclkVoltageEnabled(s.response.data)):"null"}});
}
std::string iccMaxSnapshot(const IntelIccMaxSnapshot &s) {
    const bool valid = s.valid && !s.error;
    const bool modeBit = intelIccMaxModeBit31(s.response.data);
    return object({{"error",number(s.error)},{"valid",boolean(valid)},{"identity",identity(s.identity)},
        {"editable",boolean(intelIccMaxEditable(s))},{"raw",valid?hex(s.response.data):"null"},
        {"topology_raw",valid?hex(s.topology.data):"null"},{"ia_svid_address",valid?number(s.address):"null"},
        {"query_attempted",boolean(s.response.commandAttempted)},{"query_completed",boolean(s.response.completed)},
        {"topology_firmware_status",s.topology.completed?number(s.topology.firmwareStatus):"null"},
        {"firmware_status",s.response.completed?number(s.response.firmwareStatus):"null"},
        {"locked",valid?boolean((s.flexRatio & (UINT64_C(1)<<20))!=0):"null"},
        {"mode_bit31",valid?boolean(modeBit):"null"},{"unlimited_mode","null"},{"mode_semantics_verified","false"},
        {"encoded_limit_amps",valid?number(intelIccMaxAmps(s.response.data)):"null"},
        {"effective_limit_amps","null"}});
}
std::string energySnapshot(const IntelEnergySnapshot &s) {
    const bool valid = s.valid && !s.error;
    return object({{"error", number(s.error)}, {"valid", boolean(valid)}, {"identity", identity(s.identity)},
        {"editable", boolean(intelEnergyEditable(s))}, {"raw", valid ? hex(s.raw, 16) : "null"},
        {"efficient_turbo_enabled", valid ? boolean(intelEfficientTurbo(s.raw)) : "null"},
        {"race_to_halt_enabled", valid ? boolean(intelRaceToHalt(s.raw)) : "null"}});
}
std::string uncoreSnapshot(const IntelUncoreSnapshot &s) {
    const bool valid = s.valid && !s.error;
    return object({{"error", number(s.error)}, {"valid", boolean(valid)}, {"identity", identity(s.identity)},
        {"editable", boolean(intelUncoreEditable(s))}, {"raw", valid ? hex(s.raw, 16) : "null"},
        {"minimum_ratio", valid ? number(intelUncoreMinimum(s.raw)) : "null"},
        {"maximum_ratio", valid ? number(intelUncoreMaximum(s.raw)) : "null"}});
}
std::string turboSnapshot(const IntelTurboSnapshot &s) {
    const bool valid = s.valid && !s.error;
    const bool writeSupported = hasIntelTurboProfile(s.identity);
    std::vector<std::string> groups;
    if (valid) for (unsigned i = 0; i < 8; ++i) {
        const unsigned count = intelTurboByte(s.coreCounts, i);
        groups.push_back(object({{"group", number(i)}, {"active_core_threshold", number(count)},
            {"ratio", number(intelTurboByte(s.ratios, i))}, {"active", boolean(count != 0)},
            {"editable", boolean(writeSupported && count && s.layoutValid && s.programmable && !s.locked)},
            {"threshold_editable", boolean(writeSupported && s.programmable && !s.locked && intelTurboThresholdEditable(s, i))}}));
    }
    return object({{"error", number(s.error)}, {"valid", boolean(valid)}, {"identity", identity(s.identity)},
        {"hybrid", valid ? boolean(s.hybrid) : "null"}, {"programmable", valid ? boolean(s.programmable) : "null"},
        {"locked", valid ? boolean(s.locked) : "null"}, {"layout_valid", valid ? boolean(s.layoutValid) : "null"},
        {"ratios_raw", valid ? hex(s.ratios, 16) : "null"}, {"core_counts_raw", valid ? hex(s.coreCounts, 16) : "null"},
        {"groups", array(groups)}});
}
std::string vfEditSnapshot(const IntelVfEditSnapshot &s) {
    const bool valid = s.valid && !s.error;
    const auto response = [](const IntelOcResponse &r) {
        return object({{"error", number(r.error)}, {"query_attempted", boolean(r.commandAttempted)},
            {"completed", boolean(r.completed)}, {"firmware_status", r.completed ? number(r.firmwareStatus) : "null"}});
    };
    return object({{"valid", boolean(valid)}, {"error", number(s.error)}, {"identity", identity(s.identity)},
        {"editable", boolean(intelVfEditable(s))}, {"locked", valid ? boolean((s.flexRatio & (UINT64_C(1) << 20)) != 0) : "null"},
        {"per_core_override", valid ? boolean((s.control.data & 8) != 0) : "null"},
        {"domain_configuration_default", valid ? boolean(intelVfDomainDefault(s)) : "null"},
        {"flex_ratio_raw", valid ? hex(s.flexRatio, 16) : "null"}, {"control_raw", valid ? hex(s.control.data) : "null"},
        {"domain_raw", valid ? hex(s.legacy.data) : "null"}, {"point_raw", valid ? hex(s.value.data) : "null"},
        {"ratio", valid ? number(s.value.data & 255) : "null"},
        {"offset_mv", valid ? number(intelOcOffsetMillivolts(s.value.data)) : "null"},
        {"control_query", response(s.control)}, {"domain_query", response(s.legacy)}, {"point_query", response(s.value)}});
}
class Pstates final : public PstateReader {
public:
    explicit Pstates(HardwareSession &s) : s_(s) {}
    int cpuid(unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf, std::uint32_t words[4]) override {
        const auto r = s_.cpuid(cpu, leaf, subleaf);
        if (!r.error) for (unsigned i = 0; i < 4; ++i) words[i] = r.words[i];
        return r.error;
    }
    int readMsr(unsigned cpu, std::uint32_t index, std::uint64_t &value) override {
        const auto r = s_.execute(msrRequest(cpu, index)); if (!r.error) value = r.value; return r.error;
    }
private: HardwareSession &s_;
};
std::string graniteReadSmuVersionsJson() {
    std::vector<std::string> items;
    for (std::uint32_t v : amdGraniteReadSmuVersions()) items.push_back(hex(v));
    return array(items);
}
Fields curveShaperState(const AmdCurveShaper &r) {
    std::vector<std::string> rows,words;
    bool ready=r.valid && !r.error && r.rawValid && r.firmwareValid &&
        isSupportedGraniteWriteSmuVersion(r.firmwareVersion) && amdAllCoreCurveAvailable(r.capabilities.raw);
    if(r.valid && !r.error)for(unsigned tier=0;tier<5;++tier) {
        std::vector<std::string> counts;
        for(unsigned point=0;point<3;++point)counts.push_back(number(r.counts[tier][point]));
        words.push_back(hex(r.raw[tier]));
        rows.push_back(object({{"frequency_tier",number(tier)},{"counts",array(counts)}}));
        std::uint32_t unused=0;
        if(encodeAmdCurveShaper(tier,r.counts[tier],unused))ready=false;
    }
    return {{"platform",quote("granite-ridge")},{"supported_firmware_version",hex(amdGraniteWriteSmuVersion)},
        {"write_supported_firmware_version",hex(amdGraniteWriteSmuVersion)},
        {"read_supported_firmware_versions",graniteReadSmuVersionsJson()},
        {"error",number(r.error)},{"firmware_version",r.firmwareValid?hex(r.firmwareVersion):"null"},
        {"capabilities_raw",r.capabilities.valid?hex(r.capabilities.raw):"null"},
        {"capabilities_after",r.capabilitiesAfter.valid?hex(r.capabilitiesAfter.raw):"null"},
        {"command",hex(0x84)},{"response",hex(r.response)},{"query_attempted",boolean(r.messageAttempted)},
        {"words_read",number(r.wordsRead)},{"raw_valid",boolean(r.rawValid)},
        {"valid",boolean(r.valid && !r.error)},{"raw_words",r.valid && !r.error?array(words):"null"},
        {"stored_offsets",array(rows)},{"unit",quote("count")},
        {"temperature_point_order",quote("firmware columns 0, 1, 2")},
        {"frequency_anchors_ghz","null"},{"temperature_anchors_celsius","null"},
        {"baseline_included","false"},{"effective_offset_verified","false"},
        {"hardware_effect_measured","false"},{"write_supported","true"},{"write_ready",boolean(ready)},
        {"write_requires_full_snapshot","true"},{"setting_commands_sent","false"},
        {"physical_mapping_verified","false"},
        {"detail",quote("Five frequency tiers by three temperature points: saved signed-byte count offsets only (read-only SMU 98.84.0 / 98.87.0; writes strictly SMU 98.84.0 only). Hidden baselines, fuse anchors and interpolated effects are not read here. The separate setter requires all 15 previous offsets in -50..30 and compares the entire table; values outside that range remain readable.")}};
}
Result hardware(const Command &c, HardwareSession &s) {
    Result out;
    const bool rawRegister = c.name == "register-read" || c.name == "register-write";
    if (!rawRegister || c.reg.space == Space::Msr) out.data.push_back({"cpu", number(c.cpu)});
    if (c.name == "amd-pm-native-read") {
        SmuTarget target; target.cpu = c.cpu; target.profile = SmuProfile::Shimada;
        const auto r = c.pmGranite ? readGranitePmNative(s,c.cpu,c.pmOptions,c.pmMapCcds) : readShimadaPmNative(s, target, c.pmOptions, c.pmMapCcds); out.error = r.error;
        out.data.push_back({"native", amdPmNativeJson(r)});
        out.data.push_back({"pm", amdPmJson(r.snapshot)});
    } else if (rawRegister) {
        const auto &r = c.reg;
        out.data.push_back({"space", quote(r.space == Space::Msr ? "msr" : r.space == Space::Pci ? "pci" : "mmio")});
        out.data.push_back({"address", hex(r.address, r.space == Space::Memory ? 16 : 8)});
        out.data.push_back({"width", number(r.width)});
        if (r.space == Space::Pci) out.data.push_back({"pci", pci(r.bus, r.device, r.function)});
        const int ready = s.checkpoint();
        Reply reply;
        if (ready) reply.error = ready;
        else reply = s.execute(r);
        out.error = reply.error;
        out.data.push_back({"value", !r.write && !out.error ? hex(reply.value, unsigned(r.width) * 2) : "null"});
        out.data.push_back({"write_attempted", boolean(r.write && !ready)});
        out.data.push_back({"completed_writes", number(r.write && !out.error ? 1 : 0)});
        out.data.push_back({"submitted", r.write && !out.error ? hex(r.value, unsigned(r.width) * 2) : "null"});
        // Arbitrary registers can be write-only, volatile, W1C or commands.
        // An automatic read, comparison or replay would change their semantics.
        out.data.push_back({"verified", "false"});
    } else if (c.name == "cpu") {
        const auto id = identifyCpu(s, c.cpu); out.error = id.error; out.data.push_back({"identity", identity(id)});
    } else if (c.name == "amd-pstates") {
        Pstates reader(s); const auto p = readAmdPstates(reader, c.cpu);
        static const char *const statuses[] = {"cpu_read_failed", "not_amd", "unsupported_family", "capability_unavailable", "capability_not_advertised", "limit_read_failed", "complete", "inconsistent_limit"};
        static const char *const rows[] = {"not_read", "above_limit", "read_failed", "read"};
        out.error = p.error ? p.error : p.status != PstateStatus::Complete ? -ENOTSUP : 0;
        out.data.push_back({"status", quote(statuses[unsigned(p.status)])});
        out.data.push_back({"family", p.hasIdentity ? number(p.family) : "null"});
        out.data.push_back({"model", p.hasIdentity ? number(p.model) : "null"});
        out.data.push_back({"stepping", p.hasIdentity ? number(p.stepping) : "null"});
        out.data.push_back({"layout", p.hasIdentity ? quote(amdPstateLayout(p.family)) : "null"});
        out.data.push_back({"frequency_is_measurement", "false"});
        out.data.push_back({"hypervisor", p.hasIdentity ? boolean(p.hypervisor) : "null"});
        out.data.push_back({"electrical_encoding", p.hasIdentity ?
            quote(pstateElectricalEncodingName(amdPstateElectricalEncoding(p.family, p.model))) : "null"});
        out.data.push_back({"electrical_is_measurement", "false"});
        out.data.push_back({"current_descriptor_scope", quote("expected_maximum_single_core_acpi_pss")});
        out.data.push_back({"vid_bit_positions", p.hasIdentity && p.family == 0x1a ? quote("32,21:14") :
            p.hasIdentity && (p.family == 0x17 || p.family == 0x19) ? quote("21:14") : "null"});
        out.data.push_back({"limit_raw", p.hasLimit ? hex(p.limitRaw, 16) : "null"});
        out.data.push_back({"minimum", p.status == PstateStatus::Complete ? number(p.minimum) : "null"});
        out.data.push_back({"maximum", p.status == PstateStatus::Complete ? number(p.maximum) : "null"});
        std::vector<std::string> values;
        for (unsigned i = 0; i < p.rows.size(); ++i) {
            const auto &r = p.rows[i]; const auto d = decodeAmdPstate(p.family, r.raw);
            const bool valid = r.status == PstateRowStatus::Read;
            const auto e = decodeAmdPstateElectrical(p.family, p.model, p.hypervisor, r.raw);
            if (r.error && !out.error) out.error = r.error;
            values.push_back(object({{"pstate", number(i)}, {"status", quote(rows[unsigned(r.status)])}, {"error", number(r.error)},
                {"raw", valid ? hex(r.raw, 16) : "null"}, {"enabled", valid ? boolean(d.enabled) : "null"},
                {"frequency_mhz", valid && d.validFrequency ? number(d.frequencyMHz) : "null"},
                {"frequency_status", valid ? quote(pstateFrequencyStatusName(d.frequencyStatus)) : "null"},
                {"frequency_id", valid ? number(d.frequencyId) : "null"},
                {"divider_id", valid && d.hasDivider ? number(d.dividerId) : "null"},
                {"raw_bit_32", valid ? boolean(d.rawBit32) : "null"},
                {"vid_bits", valid ? number(d.vidBits) : "null"}, {"idd_value_bits", valid ? number(d.iddValueBits) : "null"},
                {"idd_div_bits", valid ? number(d.iddDivBits) : "null"},
                {"electrical", valid ? object({
                    {"vid_bits", e.hasVid ? number(e.vid) : "null"},
                    {"voltage_mv", e.hasVoltage ? number(e.voltageMv) : "null"},
                    {"voltage_status", quote(pstateElectricalStatusName(e.voltageStatus))},
                    {"expected_core_current_a", e.hasCurrent ? number(e.expectedCoreCurrentA) : "null"},
                    {"current_status", quote(pstateElectricalStatusName(e.currentStatus))}}) : "null"}}));
        }
        out.data.push_back({"rows", array(values)});
    } else if (c.name == "intel-read" || c.name == "intel-set") {
        const auto snapshot = readIntelControls(s, c.cpu); out.error = snapshot.error;
        out.data.push_back({"identity", identity(snapshot.identity)});
        if (c.name == "intel-set") {
            IntelControlUpdate result;
            if (!out.error) { result = applyIntelControl(s, snapshot, intelFields.at(c.field), c.value); out.error = result.error; }
            out.data.push_back({"field", quote(c.field)}); out.data.push_back({"requested", number(c.value)});
            out.data.push_back({"shared_package_hint", boolean(isIntelHwpPackageField(intelFields.at(c.field)))});
            if (isIntelHwpPackageField(intelFields.at(c.field))) {
                out.data.push_back({"selection_flags_changed", "false"});
                out.data.push_back({"capability_reference_cpu", number(c.cpu)});
            }
            out.data.push_back({"write_attempted", boolean(result.writeAttempted)});
            out.data.push_back({"completed_writes", number(result.completed)});
            out.data.push_back({"verified", boolean(result.verified && !out.error)});
            out.data.push_back({"unchanged", boolean(result.unchanged)});
            out.data.push_back({"msr", result.msr ? hex(result.msr) : "null"});
            out.data.push_back({"readback_value", result.verified && !out.error ? number(result.readbackValue) : "null"});
            out.data.push_back({"expected_raw", result.msr ? hex(result.expected, 16) : "null"});
            const auto &observed = result.msr == 0x601 ? result.after.peakPowerLimit : result.msr == 0x610 ? result.after.powerLimit : result.msr == 0x772 ? result.after.hwpPackageRequest : result.after.hwpRequest;
            out.data.push_back({"readback_raw", result.readbackValid ? hex(observed.value, 16) : "null"});
            std::vector<std::string> submitted;
            for (auto v : result.submitted) submitted.push_back(hex(v, 16));
            out.data.push_back({"submitted", array(submitted)});
            out.data.push_back({"hardware_effect_measured", "false"});
        } else {
            std::vector<std::string> values;
            for (const auto &r : snapshot.readings) {
                if (r.error && !out.error) out.error = r.error;
                values.push_back(object({{"name", quote(r.name)}, {"unit", quote(r.unit)}, {"msr", hex(r.msr)},
                    {"error", number(r.error)}, {"raw", r.error ? "null" : hex(r.raw, 16)},
                    {"value", r.decoded && !r.error ? number(r.value) : "null"}, {"editable", boolean(r.editable)}}));
            }
            if (values.empty() && !out.error) out.error = -ENOTSUP;
            out.data.push_back({"readings", array(values)});
            out.data.push_back({"energy_counters_are_instantaneous_power", "false"});
            out.data.push_back({"energy_counters_include_wrap_history", "false"});
            out.data.push_back({"hwp_status_is_history", "true"});
            out.data.push_back({"hwp_requests_are_stored_hints", "true"});
            out.data.push_back({"hwp_request_snapshot_atomic", "false"});
        }
    } else if (c.name == "intel-oc-read" || c.name == "intel-oc-set") {
        const auto snapshot = c.name == "intel-oc-read"
            ? readIntelOcReadOnly(s, c.cpu, c.domain)
            : readIntelOc(s, c.cpu, c.domain);
        out.error = snapshot.error;
        out.data.push_back({"domain", quote(c.domain == IntelOcDomain::Core ? "core" : "cache")});
        out.data.push_back({"before", ocSnapshot(snapshot)});
        if (c.name == "intel-oc-set") {
            IntelOcUpdate result;
            if (!out.error) {
                result = c.field == "target-mv" ? applyIntelOcVoltage(s, snapshot, unsigned(c.value), c.mode)
                    : c.field == "offset-mv" ? applyIntelOcOffset(s, snapshot, c.value) : applyIntelOcRatio(s, snapshot, unsigned(c.value));
                out.error = result.error;
            }
            out.data.push_back({"field", quote(c.field)}); out.data.push_back({"requested", number(c.value)});
            if (c.field == "target-mv") out.data.push_back({"requested_mode", quote(c.mode == IntelOcVoltageMode::Adaptive ? "adaptive" : "override")});
            out.data.push_back({"write_attempted", boolean(result.writeAttempted)}); out.data.push_back({"verified", boolean(result.verified)});
            out.data.push_back({"stage", number(unsigned(result.stage))}); out.data.push_back({"after", ocSnapshot(result.readback)});
        }
    } else if (c.name == "intel-tvb-table-set" || (c.name == "intel-tvb-table" && c.forEdit)) {
        const auto snapshot = readIntelTvbTableEdit(s,c.cpu,c.point); out.error = snapshot.error;
        out.data.push_back({"scope", quote("one TVB active P-core count entry; not a physical core ID")});
        out.data.push_back({"hardware_effect_measured", "false"});
        out.data.push_back({"atomic_snapshot", "false"});
        out.data.push_back({"before", tvbTableEditSnapshot(snapshot)});
        if (c.name == "intel-tvb-table-set") {
            IntelTvbTableUpdate result;
            if (!out.error) {
                result = applyIntelTvbTable(s,snapshot,tvbTableFields.at(c.field),unsigned(c.value)); out.error = result.error;
            }
            out.data.push_back({"field", quote(c.field)}); out.data.push_back({"requested_value", number(c.value)});
            out.data.push_back({"write_attempted", boolean(result.writeAttempted)});
            out.data.push_back({"verified", boolean(result.verified && !out.error)});
            out.data.push_back({"unchanged", boolean(result.unchanged)});
            out.data.push_back({"stage", number(unsigned(result.stage))});
            out.data.push_back({"firmware_status", result.response.completed ? number(result.response.firmwareStatus) : "null"});
            out.data.push_back({"after", tvbTableEditSnapshot(result.readback)});
        } else out.data.push_back({"settings_write_attempted", "false"});
    } else if (c.name == "intel-tvb-table") {
        const auto snapshot = readIntelTvbTable(s,c.cpu,c.point); out.error = snapshot.error;
        out.data.push_back({"identity", identity(snapshot.identity)});
        out.data.push_back({"scope", quote("TVB active P-core count candidates; not physical core IDs or a capability enumeration")});
        out.data.push_back({"settings_write_attempted", "false"});
        out.data.push_back({"hardware_effect_measured", "false"});
        out.data.push_back({"atomic_snapshot", "false"});
        out.data.push_back({"selected_active_cores", c.point ? number(c.point) : "null"});
        out.data.push_back({"scan_completed", boolean(snapshot.scanCompleted)});
        std::vector<std::string> rows;
        for (const auto &row : snapshot.rows) {
            const auto fields = decodeIntelTvbThresholds(row.response.data);
            const bool valid = intelTvbTableRowValid(row);
            rows.push_back(object({{"active_cores", number(row.activeCores)}, {"valid", boolean(valid)},
                {"error", number(row.response.error)}, {"query_attempted", boolean(row.response.commandAttempted)},
                {"query_completed", boolean(row.response.completed)},
                {"firmware_status", row.response.completed ? number(row.response.firmwareStatus) : "null"},
                {"raw", valid ? hex(row.response.data) : "null"},
                {"temperature_a_c", valid ? number(fields.temperatureA) : "null"},
                {"down_bins_a", valid ? number(fields.downBinsA) : "null"},
                {"temperature_b_c", valid ? number(fields.temperatureB) : "null"},
                {"down_bins_b", valid ? number(fields.downBinsB) : "null"}}));
        }
        out.data.push_back({"rows", array(rows)});
    } else if (c.name == "intel-tvb-read" || c.name == "intel-tvb-set") {
        const auto snapshot = readIntelTvb(s, c.cpu); out.error = snapshot.error;
        out.data.push_back({"scope", quote("shared processor TVB and Ring DownBin configuration via selected CPU")});
        out.data.push_back({"hardware_effect_measured", "false"});
        out.data.push_back({"before", tvbSnapshot(snapshot)});
        if (c.name == "intel-tvb-set") {
            IntelTvbUpdate result;
            if (!out.error) {
                result = applyIntelTvb(s, snapshot, tvbFields.at(c.field), unsigned(c.value)); out.error = result.error;
            }
            out.data.push_back({"field", quote(c.field)}); out.data.push_back({"requested_enabled", boolean(c.value != 0)});
            out.data.push_back({"write_attempted", boolean(result.writeAttempted)});
            out.data.push_back({"verified", boolean(result.verified && !out.error)});
            out.data.push_back({"unchanged", boolean(result.unchanged)});
            out.data.push_back({"stage", number(unsigned(result.stage))});
            out.data.push_back({"firmware_status", result.response.completed ? number(result.response.firmwareStatus) : "null"});
            out.data.push_back({"after", tvbSnapshot(result.readback)});
        }
    } else if (c.name == "intel-limits-read" || c.name == "intel-limits-clear") {
        const auto snapshot=readIntelLimits(s,c.cpu); out.error=snapshot.error;
        out.data.push_back({"scope",quote("package limit status and recorded events through selected CPU")});
        out.data.push_back({"continuous_monitoring","false"});
        out.data.push_back({"before",limitsSnapshot(snapshot)});
        if (c.name == "intel-limits-clear") {
            IntelLimitsClear result;
            if (!out.error) { result=clearIntelLimitLogs(s,snapshot,c.field); out.error=result.error; }
            out.data.push_back({"reason",quote(c.field)});
            out.data.push_back({"write_attempted",boolean(result.writeAttempted)});
            out.data.push_back({"verified",boolean(result.verified && !out.error)});
            out.data.push_back({"unchanged",boolean(result.unchanged)});
            out.data.push_back({"selected_mask",hex(intelLimitLogMask(c.field),16)});
            out.data.push_back({"submitted_raw",result.writeAttempted?hex(result.submitted,16):"null"});
            out.data.push_back({"still_set_mask",hex(result.stillSetMask,16)});
            out.data.push_back({"after",limitsSnapshot(result.after)});
        }
    } else if (c.name == "intel-thermal-read" || c.name == "intel-thermal-set") {
        const auto snapshot=readIntelThermal(s,c.cpu); out.error=snapshot.error;
        out.data.push_back({"scope",quote("thermal configuration accessed through the selected logical CPU")});
        out.data.push_back({"hardware_effect_measured","false"});
        out.data.push_back({"before",thermalSnapshot(snapshot)});
        if (c.name == "intel-thermal-set") {
            IntelThermalUpdate result;
            if (!out.error) { result=applyIntelThermal(s,snapshot,unsigned(c.value)); out.error=result.error; }
            out.data.push_back({"requested_offset_c",number(unsigned(c.value))});
            out.data.push_back({"write_attempted",boolean(result.writeAttempted)});
            out.data.push_back({"verified",boolean(result.verified && !out.error)});
            out.data.push_back({"unchanged",boolean(result.unchanged)});
            out.data.push_back({"expected_raw",result.expectedValid?hex(result.expected):"null"});
            out.data.push_back({"after",thermalSnapshot(result.after)});
        }
    } else if (c.name == "intel-avx-read" || c.name == "intel-avx-set") {
        const auto snapshot=readIntelAvx(s,c.cpu); out.error=snapshot.error;
        out.data.push_back({"scope",quote("shared processor AVX2 ratio offset via selected CPU")});
        out.data.push_back({"hardware_effect_measured","false"});
        out.data.push_back({"before",avxSnapshot(snapshot)});
        if (c.name == "intel-avx-set") {
            IntelAvxUpdate result;
            if (!out.error) { result=applyIntelAvx(s,snapshot,unsigned(c.value)); out.error=result.error; }
            out.data.push_back({"requested_offset_bins",number(unsigned(c.value))});
            out.data.push_back({"write_attempted",boolean(result.writeAttempted)});
            out.data.push_back({"verified",boolean(result.verified && !out.error)});
            out.data.push_back({"unchanged",boolean(result.unchanged)});
            out.data.push_back({"expected_raw",result.expectedValid?hex(result.expected):"null"});
            out.data.push_back({"stage",number(unsigned(result.stage))});
            out.data.push_back({"firmware_status",result.response.completed?number(result.response.firmwareStatus):"null"});
            out.data.push_back({"after",avxSnapshot(result.after)});
        }
    } else if (c.name == "intel-bclk-voltage-read" || c.name == "intel-bclk-voltage-set") {
        const auto snapshot=readIntelBclkVoltage(s,c.cpu); out.error=snapshot.error;
        out.data.push_back({"scope",quote("shared processor BCLK adaptive voltage via selected CPU")});
        out.data.push_back({"hardware_effect_measured","false"});
        out.data.push_back({"before",bclkVoltageSnapshot(snapshot)});
        if (c.name == "intel-bclk-voltage-set") {
            IntelBclkVoltageUpdate result;
            if (!out.error) { result=applyIntelBclkVoltage(s,snapshot,unsigned(c.value)); out.error=result.error; }
            out.data.push_back({"requested_enabled",boolean(c.value!=0)});
            out.data.push_back({"write_attempted",boolean(result.writeAttempted)});
            out.data.push_back({"verified",boolean(result.verified && !out.error)});
            out.data.push_back({"unchanged",boolean(result.unchanged)});
            out.data.push_back({"expected_raw",result.expectedValid?hex(result.expected):"null"});
            out.data.push_back({"stage",number(unsigned(result.stage))});
            out.data.push_back({"firmware_status",result.response.completed?number(result.response.firmwareStatus):"null"});
            out.data.push_back({"after",bclkVoltageSnapshot(result.after)});
        }
    } else if (c.name == "intel-iccmax-read" || c.name == "intel-iccmax-set") {
        const auto snapshot=readIntelIccMax(s,c.cpu); out.error=snapshot.error;
        out.data.push_back({"scope",quote("Alder Lake shared IA rail: P cores, E cores and ring; selected CPU locates mailbox")});
        out.data.push_back({"hardware_effect_measured","false"});
        out.data.push_back({"before",iccMaxSnapshot(snapshot)});
        if (c.name == "intel-iccmax-set") {
            IntelIccMaxUpdate result;
            if (!out.error) { result=applyIntelIccMax(s,snapshot,c.value); out.error=result.error; }
            out.data.push_back({"requested_amps",number(c.value)});
            out.data.push_back({"write_attempted",boolean(result.writeAttempted)});
            out.data.push_back({"verified",boolean(result.verified && !out.error)});
            out.data.push_back({"unchanged",boolean(result.unchanged)});
            out.data.push_back({"expected_raw",result.expectedValid?hex(result.expected):"null"});
            out.data.push_back({"firmware_status",result.response.completed?number(result.response.firmwareStatus):"null"});
            out.data.push_back({"after",iccMaxSnapshot(result.after)});
        }
    } else if (c.name == "intel-energy-read" || c.name == "intel-energy-set") {
        const auto snapshot = c.name == "intel-energy-read"
            ? readIntelEnergyReadOnly(s, c.cpu)
            : readIntelEnergy(s, c.cpu);
        out.error = snapshot.error;
        out.data.push_back({"msr", hex(0x1fc)});
        out.data.push_back({"scope", quote("energy configuration via selected logical CPU; other CPUs not verified")});
        out.data.push_back({"hardware_effect_measured", "false"});
        out.data.push_back({"before", energySnapshot(snapshot)});
        if (c.name == "intel-energy-set") {
            IntelEnergyUpdate result;
            if (!out.error) { result = applyIntelEnergy(s, snapshot, energyFields.at(c.field), unsigned(c.value)); out.error = result.error; }
            out.data.push_back({"field", quote(c.field)}); out.data.push_back({"requested_enabled", boolean(c.value != 0)});
            out.data.push_back({"write_attempted", boolean(result.writeAttempted)});
            out.data.push_back({"completed_writes", number(result.completed)});
            out.data.push_back({"verified", boolean(result.verified && !out.error)});
            out.data.push_back({"unchanged", boolean(result.unchanged)});
            out.data.push_back({"expected_raw", result.expectedValid ? hex(result.expected, 16) : "null"});
            out.data.push_back({"after", energySnapshot(result.after)});
        }
    } else if (c.name == "intel-uncore-read" || c.name == "intel-uncore-set") {
        const auto snapshot = readIntelUncore(s, c.cpu); out.error = snapshot.error;
        out.data.push_back({"msr", hex(0x620)});
        out.data.push_back({"scope", quote("shared Ring / LLC domain of selected CPU")});
        out.data.push_back({"before", uncoreSnapshot(snapshot)});
        out.data.push_back({"hardware_effect_measured", "false"});
        if (c.name == "intel-uncore-set") {
            IntelUncoreUpdate result;
            if (!out.error) { result = applyIntelUncoreRange(s, snapshot, c.minimumRatio, c.maximumRatio); out.error = result.error; }
            out.data.push_back({"requested_minimum_ratio", number(c.minimumRatio)});
            out.data.push_back({"requested_maximum_ratio", number(c.maximumRatio)});
            out.data.push_back({"write_attempted", boolean(result.writeAttempted)});
            out.data.push_back({"completed_writes", number(result.completed)});
            out.data.push_back({"verified", boolean(result.verified && !out.error)});
            out.data.push_back({"unchanged", boolean(result.unchanged)});
            out.data.push_back({"expected_raw", result.expected ? hex(result.expected, 16) : "null"});
            out.data.push_back({"after", uncoreSnapshot(result.after)});
        }
    } else if (c.name == "intel-turbo-read" || c.name == "intel-turbo-set") {
        const auto snapshot = c.name == "intel-turbo-read"
            ? readIntelTurboReadOnly(s, c.cpu, c.turboKind)
            : readIntelTurbo(s, c.cpu, c.turboKind);
        out.error = snapshot.error;
        out.data.push_back({"core_type", quote(c.turboKind == IntelTurboKind::Primary ? "p" : "e")});
        out.data.push_back({"ratio_msr", hex(intelTurboRatioMsr(c.turboKind))});
        out.data.push_back({"core_count_msr", hex(intelTurboCountMsr(c.turboKind))});
        out.data.push_back({"before", turboSnapshot(snapshot)});
        out.data.push_back({"hardware_effect_measured", "false"});
        if (c.name == "intel-turbo-set") {
            const bool threshold = c.field == "active-cores";
            IntelTurboUpdate result;
            if (!out.error) { result = threshold ? applyIntelTurboThreshold(s, snapshot, c.group, unsigned(c.value)) : applyIntelTurboRatio(s, snapshot, c.group, unsigned(c.value)); out.error = result.error; }
            out.data.push_back({"field", quote(c.field)});
            out.data.push_back({"group", number(c.group)});
            out.data.push_back({threshold ? "requested_active_cores" : "requested_ratio", number(c.value)});
            out.data.push_back({"write_attempted", boolean(result.writeAttempted)});
            out.data.push_back({"completed_writes", number(result.completed)});
            out.data.push_back({"verified", boolean(result.verified && !out.error)});
            out.data.push_back({"unchanged", boolean(result.unchanged)});
            out.data.push_back({"expected_raw", result.expected ? hex(result.expected, 16) : "null"});
            out.data.push_back({"after", turboSnapshot(result.after)});
        }
    } else if (c.name == "intel-vf-set" || (c.name == "intel-vf-read" && c.forEdit)) {
        const auto before = readIntelVfEdit(s, c.cpu, c.domain, c.point); out.error = before.error;
        out.data.push_back({"domain", quote(c.domain == IntelOcDomain::Core ? "core" : "cache")});
        out.data.push_back({"selected_point", number(c.point)});
        out.data.push_back({"edit_context", vfEditSnapshot(before)});
        out.data.push_back({"hardware_effect_measured", "false"});
        if (c.name == "intel-vf-set") {
            IntelVfUpdate result;
            if (!out.error) { result = applyIntelVfOffset(s, before, c.value); out.error = result.error; }
            out.data.push_back({"requested_offset_mv", number(c.value)});
            out.data.push_back({"write_attempted", boolean(result.writeAttempted)});
            out.data.push_back({"verified", boolean(result.verified && !out.error)});
            out.data.push_back({"unchanged", boolean(result.unchanged)});
            out.data.push_back({"stage", number(unsigned(result.stage))});
            out.data.push_back({"submitted_raw", result.writeAttempted ? hex(result.submitted) : "null"});
            out.data.push_back({"expected_point_raw", before.valid ? hex(result.expected) : "null"});
            out.data.push_back({"settings_completed", boolean(result.response.completed)});
            out.data.push_back({"settings_firmware_status", result.response.completed ? number(result.response.firmwareStatus) : "null"});
            out.data.push_back({"after", vfEditSnapshot(result.readback)});
        }
    } else if (c.name == "intel-vf-read") {
        const auto snapshot = readIntelVf(s, c.cpu, c.domain, c.point); out.error = snapshot.error;
        out.data.push_back({"domain", quote(c.domain == IntelOcDomain::Core ? "core" : "cache")});
        out.data.push_back({"identity", identity(snapshot.identity)});
        out.data.push_back({"selected_point", c.point ? number(c.point) : "null"});
        out.data.push_back({"requested_points", number(c.point ? 1 : 15)});
        out.data.push_back({"scan_completed", boolean(snapshot.scanCompleted)});
        std::vector<std::string> values;
        for (const auto &point : snapshot.points) {
            const auto &r = point.response; const bool valid = r.completed && !r.error;
            values.push_back(object({{"point", number(point.point)}, {"valid", boolean(valid)},
                {"error", number(r.error)}, {"query_attempted", boolean(r.commandAttempted)},
                {"completed", boolean(r.completed)}, {"firmware_status", r.completed ? number(r.firmwareStatus) : "null"},
                {"raw", valid ? hex(r.data) : "null"}, {"ratio", valid ? number(r.data & 255) : "null"},
                {"offset_mv", valid ? number(intelOcOffsetMillivolts(r.data)) : "null"}}));
        }
        out.data.push_back({"points", array(values)});
    } else if (c.name == "amd-smu-probe" || c.name == "amd-smu-read" || c.name == "amd-smu-send") {
        out.data.push_back({"pci", pci(c.smu.bus, c.smu.device, c.smu.function)});
        out.data.push_back({"profile", quote(c.smu.profile == SmuProfile::Shimada ? "shimada" :
            c.smu.profile == SmuProfile::Phoenix ? "phoenix" :
            c.smu.profile == SmuProfile::GraniteRidge ? "granite-ridge" : "gpt")});
        if (c.name == "amd-smu-probe") {
            const auto p = probeSmu(s, c.smu); out.error = p.error;
            out.data.push_back({"identity", identity(p.identity)}); out.data.push_back({"pci_identity", p.error ? "null" : hex(p.pciIdentity)});
        } else {
            const auto r = c.name == "amd-smu-read"
                ? readSmu(s, c.smu, c.message.message)
                : sendSmu(s, c.smu, c.message);
            out.error = r.error;
            out.data.push_back({"message", hex(c.message.message)}); out.data.push_back({"message_attempted", boolean(r.messageAttempted)});
            out.data.push_back({"response", hex(r.response)}); out.data.push_back({"completed_commands", number(r.completedCommands)});
            out.data.push_back({"hardware_effect_measured", "false"});
            std::vector<std::string> values, requested;
            for (auto v : c.message.args) requested.push_back(hex(v));
            out.data.push_back({"requested_args", array(requested)});
            if (!r.error) for (auto v : r.args) values.push_back(hex(v));
            out.data.push_back({"args", r.error ? "null" : array(values)});
        }
    } else if (c.name == "amd-power-adjustment-read" || c.name == "amd-power-adjustment-set") {
        const auto snapshot = [](const AmdPowerAdjustment &v) {
            return object({{"error",number(v.error)},{"valid",boolean(v.valid && !v.error)},
                {"firmware_version",v.firmwareValid ? hex(v.firmwareVersion) : "null"},
                {"capabilities_raw",v.capabilities.valid ? hex(v.capabilities.raw) : "null"},
                {"raw_valid",boolean(v.rawValid)},{"raw",v.rawValid ? hex(v.raw) : "null"},
                {"counts",v.valid && !v.error ? number(v.counts) : "null"},
                {"query_attempted",boolean(v.messageAttempted)},{"response",hex(v.response)},
                {"write_available",boolean(v.valid && !v.error && amdPboFmaxAvailable(v.capabilities.raw))}});
        };
        out.data = {{"scope",quote("shared")},{"physical_units_verified","false"},
            {"hardware_effect_measured","false"},{"query_command",hex(0xa8)},
            {"detail",quote("Signed firmware adjustment, not a PM buffer offset or measured watts. Only SMU 115.46.0 is supported; verification covers the stored value.")}};
        if (c.name == "amd-power-adjustment-read") {
            const auto r = readShimadaPowerAdjustment(s,c.smu); out.error = r.error;
            out.data.push_back({"state",snapshot(r)});
            out.data.push_back({"setting_commands_sent","false"});
        } else {
            const auto r = setShimadaPowerAdjustment(s,c.smu,c.pboExpected,c.powerExpectedRaw,c.margin); out.error = r.error;
            const Fields update = {{"requested_counts",number(c.margin)},{"expected_raw",hex(c.powerExpectedRaw)},
                {"expected_capabilities",hex(c.pboExpected)},{"before",snapshot(r.before)},{"after",snapshot(r.after)},
                {"command",hex(0xa7)},{"argument",hex(r.argument)},{"response",hex(r.response)},
                {"phase",quote(amdPboPhaseName(r.phase))},{"write_attempted",boolean(r.writeAttempted)},
                {"accepted",boolean(r.accepted)},{"verified",boolean(r.verified && !r.error)},{"unchanged",boolean(r.unchanged)}};
            out.data.insert(out.data.end(),update.begin(),update.end());
        }
    } else if (c.name == "amd-ln2-read" || c.name == "amd-core-performance-read") {
        const bool ln2 = c.name == "amd-ln2-read";
        const auto r = readShimadaPboQuery(s,c.smu,ln2 ? AmdPboQuery::Ln2Mode : AmdPboQuery::CorePerformance,c.firmwareIndex);
        out.error = r.error;
        out.data = {{"query",quote(ln2 ? "ln2-mode" : "core-performance")},
            {"firmware_index",ln2 ? "null" : number(c.firmwareIndex)},{"command",hex(r.command)},
            {"message_attempted",boolean(r.messageAttempted)},{"response",hex(r.response)},
            {"raw_valid",boolean(r.rawValid)},{"raw",r.rawValid ? hex(r.raw) : "null"},{"valid",boolean(r.valid)},
            {"ln2_enabled",ln2 && r.valid ? boolean(r.ln2Enabled) : "null"},
            {"physical_mapping_verified","false"},{"setting_commands_sent","false"},
            {"detail",quote(ln2 ? "Firmware LN2 state only; no EC access or LN2 setting." :
                "Opaque firmware performance word. Index is not a Linux CPU ID; no power, ranking or physical core mapping is inferred.")}};
    } else if (c.name == "amd-curve-shaper-read") {
        const auto r=readAmdCurveShaper(s,c.smu);out.error=r.error;
        out.data=curveShaperState(r);
    } else if(c.name == "amd-curve-shaper-set") {
        const auto r=setAmdCurveShaper(s,c.smu,c.pboExpectedCaps,c.shaperExpected,c.shaperTier,c.shaperCounts);
        out.error=r.error;
        std::vector<std::string> expected,requested,counts;
        for(auto v:c.shaperExpected)expected.push_back(hex(v));
        for(auto v:r.requestedRaw)requested.push_back(hex(v));
        for(auto v:c.shaperCounts)counts.push_back(number(v));
        out.data={{"platform",quote("granite-ridge")},{"supported_firmware_version",hex(amdGraniteWriteSmuVersion)},
            {"write_supported_firmware_version",hex(amdGraniteWriteSmuVersion)},
            {"read_supported_firmware_versions",graniteReadSmuVersionsJson()},
            {"frequency_tier",number(c.shaperTier)},{"requested_counts",array(counts)},{"unit",quote("count")},
            {"expected_words",array(expected)},{"expected_capabilities",hex(c.pboExpectedCaps)},
            {"requested_words",array(requested)},{"before",object(curveShaperState(r.before))},
            {"after",object(curveShaperState(r.after))},{"command",hex(0xa6)},{"argument",hex(r.argument)},
            {"response",hex(r.response)},{"phase",quote(amdPboPhaseName(r.phase))},
            {"write_attempted",boolean(r.writeAttempted)},{"accepted",boolean(r.accepted)},
            {"verified",boolean(r.verified && !r.error)},{"unchanged",boolean(r.unchanged)},
            {"verification_scope",quote("complete saved offset table only")},
            {"baseline_included","false"},{"effective_offset_verified","false"},
            {"hardware_effect_measured","false"},{"physical_mapping_verified","false"},
            {"atomic_against_external_writers","false"},{"retry_performed","false"},{"rollback_performed","false"},
            {"detail",quote("One tier of saved count offsets, guarded by two complete pre-write snapshots and full-table readback. Firmware resends all five tiers and commits to its targets; saved values and host ACK do not prove downstream success, voltage, stability or hidden-baseline bounds. A failed attempted write can have changed state. No automatic retry or rollback.")}};
    } else if (c.name == "amd-pbo-capabilities") {
        const auto r = readAmdPboCapabilities(s, c.smu); out.error = r.error;
        const bool granite=c.smu.profile==SmuProfile::GraniteRidge;
        const bool graniteWriteVersion=!granite || (r.firmwareValid && isSupportedGraniteWriteSmuVersion(r.firmwareVersion));
        out.data = {{"capabilities_raw", r.valid ? hex(r.raw) : "null"}, {"valid", boolean(r.valid)},
            {"platform",quote(granite?"granite-ridge":"shimada")},
            {"firmware_version",r.firmwareValid?hex(r.firmwareVersion):"null"},
            {"write_supported_firmware_version",granite?hex(amdGraniteWriteSmuVersion):"null"},
            {"read_supported_firmware_versions",granite?graniteReadSmuVersionsJson():"null"},
            {"pbo_available", r.valid ? boolean(r.raw & 4u) : "null"},
            {"manual_oc_available", r.valid ? boolean(amdManualOcAvailable(r.raw)) : "null"},
            {"manual_oc_enabled", r.valid ? boolean(amdManualOcEnabled(r.raw)) : "null"},
            {"power_limits_available", r.valid ? boolean(r.raw & 2u) : "null"},
            {"limit_commands_available", boolean(r.valid && graniteWriteVersion && amdPboLimitsAvailable(r.raw))},
            {"fmax_command_available", boolean(r.valid && graniteWriteVersion && amdPboFmaxAvailable(r.raw))},
            {"all_core_curve_command_available", boolean(r.valid && graniteWriteVersion && amdAllCoreCurveAvailable(r.raw))},
            {"manual_oc_frequency_command_available",boolean(!granite && r.valid && amdManualOcEnabled(r.raw))},
            {"current_fmax_mhz", "null"}, {"readback_supported", "null"},
            {"fmax_readback_command",quote("amd-pbo-fmax-read")},
            {"detail",quote(granite?"Granite Ridge capability flags (read-only SMU 98.84.0 / 98.87.0; writes strictly SMU 98.84.0 only). Effective power/current/temperature limits are unverified. Scalar and Fmax require separate stored-policy reads.":
                "Capability bits only. Fmax readback requires a separate SMU 115.46.0 version check.")},
            {"response", hex(r.response)}};
    } else if (c.name == "amd-oc-mode-set") {
        const auto r = setAmdOcMode(s,c.smu,c.pboExpected,c.ocEnabled); out.error = r.error;
        const bool granite=c.smu.profile==SmuProfile::GraniteRidge;
        const auto snapshot = [](const AmdPboCapabilities &v) {
            const bool valid = v.valid && !v.error;
            return object({{"valid",boolean(valid)},{"error",number(v.error)},
                {"firmware_version",v.firmwareValid?hex(v.firmwareVersion):"null"},
                {"capabilities_raw",valid?hex(v.raw):"null"},
                {"manual_oc_available",valid?boolean(amdManualOcAvailable(v.raw)):"null"},
                {"manual_oc_enabled",valid?boolean(amdManualOcEnabled(v.raw)):"null"}});
        };
        out.data = {{"requested_enabled",boolean(c.ocEnabled)},{"expected_capabilities",hex(c.pboExpected)},
            {"platform",quote(granite?"granite-ridge":"shimada")},
            {"supported_firmware_version",granite?hex(amdGraniteWriteSmuVersion):"null"},
            {"write_supported_firmware_version",granite?hex(amdGraniteWriteSmuVersion):"null"},
            {"read_supported_firmware_versions",granite?graniteReadSmuVersionsJson():"null"},
            {"before",snapshot(r.before)},{"after",snapshot(r.after)},{"command",hex(r.command)},
            {"phase",quote(amdPboPhaseName(r.phase))},{"write_attempted",boolean(r.writeAttempted)},
            {"accepted",boolean(r.accepted)},{"verified",boolean(r.verified && !r.error)},{"unchanged",boolean(r.unchanged)},
            {"response",hex(r.response)},{"hardware_effect_measured","false"},{"scalar_reset_requested","false"},
            {"detail",quote("Verification covers the firmware manual-OC mode bit only. No frequency, voltage or scalar command is sent; disabling does not guarantee all defaults have been restored.")}};
    } else if (c.name == "amd-oc-frequency-set" && c.ocFrequencyScope == AmdOcFrequencyScope::Cores) {
        const auto r = setShimadaOcCoreFrequencies(s,c.smu,c.pboExpected,c.ccd,c.ocCoreMask,c.ocMHz); out.error = r.error;
        std::vector<std::string> rows;
        for (unsigned core = 0; core < 8; ++core) if (c.ocCoreMask & (1u << core)) {
            const auto &v = r.cores[core]; const bool visited = (r.visitedMask & (1u << core)) != 0;
            rows.push_back(object({{"firmware_core",number(core)},{"visited",boolean(visited)},
                {"error",visited?number(v.error):"null"},{"phase",visited?quote(amdPboPhaseName(v.phase)):"null"},
                {"capabilities_raw",visited && v.before.valid?hex(v.before.raw):"null"},
                {"argument",visited?hex(v.argument):"null"},{"response",visited?hex(v.response):"null"},
                {"write_attempted",boolean(v.writeAttempted)},{"accepted",boolean(v.accepted)},
                {"verified","false"},{"current_frequency_mhz","null"}}));
        }
        out.data = {{"scope",quote("cores")},{"firmware_ccd",number(c.ccd)},{"core_mask",hex(c.ocCoreMask)},
            {"requested_mhz",number(c.ocMHz)},{"expected_capabilities",hex(c.pboExpected)},
            {"visited_mask",hex(r.visitedMask)},{"attempted_mask",hex(r.attemptedMask)},{"accepted_mask",hex(r.acceptedMask)},
            {"failed_core",r.failedCore<8?number(r.failedCore):"null"},{"phase",quote(amdPboPhaseName(r.phase))},
            {"write_attempted",boolean(r.attemptedMask!=0)},{"accepted",boolean(r.acceptedMask==c.ocCoreMask)},
            {"completed",boolean(!r.error && r.phase==AmdPboPhase::Complete)},{"verified","false"},
            {"readback_supported","false"},{"physical_mapping_verified","false"},{"hardware_effect_measured","false"},
            {"cores",array(rows)},
            {"detail",quote("Explicit firmware indices within one CCD, processed in ascending order. Full capability and identity checks before every core. Stop on first failure; partial changes remain. Acknowledgement only; no mode, VID or scalar command, automatic retry or rollback.")}};
    } else if (c.name == "amd-oc-frequency-set") {
        const auto r = setShimadaOcFrequency(s,c.smu,c.pboExpected,c.ocFrequencyScope,c.ccd,c.core,c.ocMHz); out.error = r.error;
        const bool single = c.ocFrequencyScope == AmdOcFrequencyScope::Core;
        out.data = {{"scope",quote(amdOcFrequencyScopeName(c.ocFrequencyScope))},{"firmware_ccd",single?number(c.ccd):"null"},
            {"firmware_core",single?number(c.core):"null"},{"requested_mhz",number(c.ocMHz)},
            {"expected_capabilities",hex(c.pboExpected)},{"capabilities_raw",r.before.valid?hex(r.before.raw):"null"},
            {"command",hex(r.command)},{"argument",hex(r.argument)},{"phase",quote(amdPboPhaseName(r.phase))},
            {"write_attempted",boolean(r.writeAttempted)},{"accepted",boolean(r.accepted)},{"verified","false"},
            {"current_frequency_mhz","null"},{"readback_supported","false"},{"physical_mapping_verified","false"},
            {"hardware_effect_measured","false"},{"response",hex(r.response)},
            {"detail",quote("Firmware acknowledgement only. Explicit firmware indices are not Linux CPU IDs. No mode, VID or scalar command, automatic retry or rollback.")}};
    } else if (c.name == "amd-curve-all-set") {
        const auto r = setAmdAllCoreCurve(s,c.smu,c.pboExpected,c.margin); out.error = r.error;
        const bool granite = c.smu.profile == SmuProfile::GraniteRidge;
        out.data = {{"scope",quote("all-cores")},{"margin_counts",number(c.margin)},
            {"platform",quote(granite?"granite-ridge":"shimada")},
            {"firmware_version",r.before.firmwareValid?hex(r.before.firmwareVersion):"null"},
            {"write_supported_firmware_version",granite?hex(amdGraniteWriteSmuVersion):"null"},
            {"read_supported_firmware_versions",granite?graniteReadSmuVersionsJson():"null"},
            {"expected_capabilities",hex(c.pboExpected)},{"capabilities_raw",r.before.valid?hex(r.before.raw):"null"},
            {"command",hex(7)},{"argument",hex(r.argument)},{"phase",quote(amdPboPhaseName(r.phase))},
            {"write_attempted",boolean(r.writeAttempted)},{"accepted",boolean(r.accepted)},
            {"response",hex(r.response)},{"verified","false"},{"physical_mapping_verified","false"},
            {"current_margin_counts","null"},{"affected_core_count","null"},
            {"readback_supported","false"},{"hardware_effect_measured","false"},
            {"detail",quote("Host acknowledgement only. Per-target application, physical core identities and current margins are unverified. No automatic retry or rollback.")}};
    } else if (c.name == "amd-pbo-limit-set") {
        const auto r = setAmdPboLimit(s, c.smu, c.pboExpected, c.pboLimit, c.pboLimitValue); out.error = r.error;
        const bool granite = c.smu.profile == SmuProfile::GraniteRidge;
        out.data = {{"limit", quote(amdPboLimitName(c.pboLimit))}, {"unit", quote(amdPboLimitUnit(c.pboLimit))},
            {"platform",quote(granite?"granite-ridge":"shimada")},
            {"firmware_version",r.before.firmwareValid?hex(r.before.firmwareVersion):"null"},
            {"write_supported_firmware_version",granite?hex(amdGraniteWriteSmuVersion):"null"},
            {"read_supported_firmware_versions",granite?graniteReadSmuVersionsJson():"null"},
            {"requested_value", number(c.pboLimitValue)}, {"expected_capabilities", hex(c.pboExpected)},
            {"capabilities_raw", r.before.valid ? hex(r.before.raw) : "null"},
            {"command", hex(r.command)}, {"argument", hex(r.argument)}, {"phase", quote(amdPboPhaseName(r.phase))},
            {"write_attempted", boolean(r.writeAttempted)}, {"accepted", boolean(r.accepted)}, {"verified", "false"},
            {"current_limit", "null"}, {"readback_supported", "false"}, {"hardware_effect_measured", "false"}, {"response", hex(r.response)},
            {"scope", quote("Shared package limit via selected CPU and domain 0 / BDF 0")},
            {"detail", quote("Firmware acknowledgement only; effective limit is unverified. One limit per operation; no automatic mode change, retry or rollback.")}};
    } else if (c.name == "amd-pbo-fmax-read" || c.name == "amd-pbo-fmax-set") {
        const auto snapshot = [](const AmdPboFmax &r) {
            return object({{"valid",boolean(r.valid && !r.error)},{"error",number(r.error)},
                {"firmware_version",r.firmwareValid?hex(r.firmwareVersion):"null"},
                {"capabilities_raw",r.capabilities.valid?hex(r.capabilities.raw):"null"},
                {"raw",r.rawValid?hex(r.raw):"null"},{"ceiling_mhz",r.valid && !r.error?number(r.raw):"null"},
                {"query_attempted",boolean(r.messageAttempted)},{"response",hex(r.response)}});
        };
        const bool granite = c.smu.profile == SmuProfile::GraniteRidge;
        out.data={{"scope",quote("shared firmware ceiling")},{"hardware_effect_measured","false"},
            {"operating_frequency_mhz","null"},{"readback_supported","true"},
            {"platform",quote(granite ? "granite-ridge" : "shimada")},
            {"supported_firmware_version",hex(granite ? amdGraniteWriteSmuVersion : 0x00732e00u)},
            {"write_supported_firmware_version",hex(granite ? amdGraniteWriteSmuVersion : 0x00732e00u)},
            {"read_supported_firmware_versions",granite ? graniteReadSmuVersionsJson() : array({hex(0x00732e00u)})},
            {"detail",quote(granite ?
                "Stored ceiling in integer MHz (read-only SMU 98.84.0 / 98.87.0; writes strictly SMU 98.84.0 only); firmware may clamp requests. Operating clocks are not measured. No retry or rollback." :
                "Stored ceiling in integer MHz; firmware may clamp requests. Operating clocks are not measured. No retry or rollback.")}};
        if (c.name == "amd-pbo-fmax-read") {
            const auto r=readAmdPboFmax(s,c.smu); out.error=r.error;
            out.data.push_back({"fmax",snapshot(r)});
            out.data.push_back({"current_fmax_mhz",r.valid && !r.error?number(r.raw):"null"});
        } else {
            const auto r=setAmdPboFmax(s,c.smu,c.pboExpected,c.pboFmax,c.pboExpectedMHz); out.error=r.error;
            out.data.push_back({"expected_capabilities",hex(c.pboExpected)});
            out.data.push_back({"capabilities_raw",r.before.valid?hex(r.before.raw):"null"});
            out.data.push_back({"expected_mhz",number(c.pboExpectedMHz)});
            out.data.push_back({"requested_mhz",number(c.pboFmax)});
            out.data.push_back({"phase",quote(amdPboPhaseName(r.phase))});
            out.data.push_back({"before",snapshot(r.previous)}); out.data.push_back({"after",snapshot(r.after)});
            out.data.push_back({"write_attempted",boolean(r.writeAttempted)}); out.data.push_back({"accepted",boolean(r.accepted)});
            out.data.push_back({"verified",boolean(r.verified && !r.error)}); out.data.push_back({"unchanged",boolean(r.unchanged)});
            out.data.push_back({"current_fmax_mhz",r.after.valid?number(r.after.raw):"null"});
            out.data.push_back({"response",hex(r.response)});
        }
    } else if (c.name == "amd-pbo-scalar-read" || c.name == "amd-pbo-scalar-set") {
        const auto scalar = [](const AmdPboScalar &r) {
            return object({{"valid", boolean(r.valid && !r.error)}, {"error", number(r.error)},
                {"query_attempted", boolean(r.messageAttempted)}, {"response", hex(r.response)},
                {"raw", r.rawValid ? hex(r.raw) : "null"}, {"multiplier", r.valid && !r.error ? number(r.multiplier) : "null"},
                {"firmware_version",r.firmwareValid?hex(r.firmwareVersion):"null"},
                {"capabilities",r.capabilities.valid?hex(r.capabilities.raw):"null"},
                {"write_available",boolean(r.valid && !r.error && (!r.firmwareValid || (isSupportedGraniteWriteSmuVersion(r.firmwareVersion) && amdPboFmaxAvailable(r.capabilities.raw))))}});
        };
        const bool granite = c.smu.profile == SmuProfile::GraniteRidge;
        out.data.push_back({"platform",quote(granite?"granite-ridge":"shimada")});
        out.data.push_back({"scope", quote("Shared PBO scalar via selected CPU and domain 0 / BDF 0")});
        out.data.push_back({"supported_firmware_version",granite?hex(amdGraniteWriteSmuVersion):"null"});
        out.data.push_back({"write_supported_firmware_version",granite?hex(amdGraniteWriteSmuVersion):"null"});
        out.data.push_back({"read_supported_firmware_versions",granite?graniteReadSmuVersionsJson():"null"});
        out.data.push_back({"readback_supported","true"});
        out.data.push_back({"detail",quote(granite?
            "Granite Ridge stored policy readback (read-only SMU 98.84.0 / 98.87.0; writes strictly SMU 98.84.0 only); manual OC returns zero. Firmware may clamp or override an accepted request. Electrical effects are not measured.":
            "Shimada stored scalar readback; zero's policy meaning is unverified. Electrical effects are not measured.")});
        out.data.push_back({"hardware_effect_measured", "false"});
        if (c.name == "amd-pbo-scalar-read") {
            const auto r = readAmdPboScalar(s, c.smu); out.error = r.error;
            out.data.push_back({"scalar", scalar(r)});
        } else {
            const auto r = setAmdPboScalar(s, c.smu, c.pboExpectedCaps, c.pboExpected, c.pboScalar); out.error = r.error;
            out.data.push_back({"expected_capabilities",granite?hex(c.pboExpectedCaps):"null"});
            out.data.push_back({"expected_raw", hex(c.pboExpected)});
            out.data.push_back({"requested_multiplier", number(c.pboScalar)});
            out.data.push_back({"argument", hex(r.argument)});
            out.data.push_back({"phase", quote(amdPboPhaseName(r.phase))});
            out.data.push_back({"before", scalar(r.before)}); out.data.push_back({"after", scalar(r.after)});
            out.data.push_back({"write_attempted", boolean(r.writeAttempted)});
            out.data.push_back({"accepted", boolean(r.accepted)});
            out.data.push_back({"verified", boolean(r.verified && !r.error)});
            out.data.push_back({"unchanged", boolean(r.unchanged)});
            out.data.push_back({"response", hex(r.response)});
        }
    } else if (c.name == "amd-curve-set") {
        const auto r = setShimadaCurves(s, c.smu, c.curve, c.margin); out.error = r.error;
        out.data.push_back({"firmware_ccd", number(c.ccd)});
        out.data.push_back({"physical_mapping_verified", "false"});
        out.data.push_back({"margin_counts", number(c.margin)});
        out.data.push_back({"core_mask", hex(c.curve.coreMask)});
        out.data.push_back({"phase", quote(amdCurvePhaseName(r.phase))});
        out.data.push_back({"stopped_core", r.core < 8 ? number(r.core) : "null"});
        out.data.push_back({"response", hex(r.response)});
        out.data.push_back({"attempted_mask", hex(r.attemptedMask)});
        out.data.push_back({"accepted_mask", hex(r.acceptedMask)});
        out.data.push_back({"verified_mask", hex(r.verifiedMask)});
        out.data.push_back({"unchanged_mask", hex(r.unchangedMask)});
        out.data.push_back({"verified", boolean(!out.error && r.verifiedMask == c.curve.coreMask)});
        out.data.push_back({"hardware_effect_measured", "false"});
        std::vector<std::string> cores;
        for (unsigned core = 0; core < 8; ++core) if (c.curve.coreMask & (1u << core)) {
            const unsigned bit = 1u << core;
            cores.push_back(object({{"firmware_core", number(core)}, {"expected_raw", hex(c.curve.raw[core])},
                {"before_raw", r.beforeMask & bit ? hex(r.before[core]) : "null"},
                {"readback_raw", r.afterMask & bit ? hex(r.after[core]) : "null"},
                {"attempted", boolean(r.attemptedMask & bit)}, {"accepted", boolean(r.acceptedMask & bit)},
                {"verified", boolean(r.verifiedMask & bit)}, {"unchanged", boolean(r.unchangedMask & bit)}}));
        }
        out.data.push_back({"cores", array(cores)});
    } else if (c.name == "amd-curve-read" && c.multipleCores) {
        const auto r = readShimadaCurves(s, c.smu, c.ccd, c.curve.coreMask); out.error = r.error;
        out.data.push_back({"firmware_ccd", number(c.ccd)}); out.data.push_back({"core_mask", hex(c.curve.coreMask)});
        out.data.push_back({"physical_mapping_verified", "false"});
        std::vector<std::string> cores;
        if (r.valid) for (unsigned core = 0; core < 8; ++core) if (r.coreMask & (1u << core))
            cores.push_back(object({{"firmware_core", number(core)}, {"raw", hex(r.raw[core])},
                {"raw_signed", number(r.raw[core] <= 0x7fffffff ? double(r.raw[core]) : double(r.raw[core])-4294967296.0)}}));
        out.data.push_back({"cores", r.valid ? array(cores) : "null"});
    } else if (c.name == "amd-curve-read") {
        const auto r = readShimadaCurve(s, c.smu, c.ccd, c.core); out.error = r.error ? r.error : !r.valid ? -EIO : 0;
        out.data.push_back({"firmware_ccd", number(c.ccd)}); out.data.push_back({"firmware_core", number(c.core)});
        out.data.push_back({"physical_mapping_verified", "false"}); out.data.push_back({"message_attempted", boolean(r.messageAttempted)});
        out.data.push_back({"response", hex(r.response)}); out.data.push_back({"raw", out.error ? "null" : hex(r.raw)});
        out.data.push_back({"raw_signed", out.error ? "null" : number(r.raw <= 0x7fffffff ? double(r.raw) : double(r.raw) - 4294967296.0)});
    } else if (c.name == "amd-topology") {
        if(c.topologyAll) {
            const auto before=platform::systemInfo(); AmdTopologyCatalog t;
            t.l3Requested=c.topologyL3; t.requestedCpus=before.allowedCpus;
            t.error=before.affinityError;
            if(!t.error) t=readAmdTopologyCatalog(s,before.allowedCpus,c.topologyL3);
            if(!t.error) {
                const auto after=platform::systemInfo();
                if(after.affinityError || before.allowedCpus!=after.allowedCpus) {
                    t.error=after.affinityError?after.affinityError:-EAGAIN; t.cpus.clear(); t.rechecked=false;
                }
            }
            out.error=t.error; out.data.push_back({"topology_catalog",amdTopologyCatalogJson(t)});
        } else {
            const auto t = readAmdTopology(s, c.cpu, c.topologyL3); out.error = t.error;
            out.data.push_back({"topology",amdTopologyJson(t)});
            out.data.push_back({"identity", identity(t.identity)});
            if (!out.error) {
                out.data.push_back({"apic_id", hex(t.apicId)}); out.data.push_back({"socket_id", number(t.socketId)});
                out.data.push_back({"ccd_in_socket", number(t.ccdInSocket)}); out.data.push_back({"core_in_ccd", number(t.coreInCcd)});
                out.data.push_back({"thread_in_core", number(t.threadInCore)});
            }
        }
        out.data.push_back({"firmware_mapping_verified", "false"});
    } else if (c.name == "intel-clock-read") {
        const auto r = readIntelClock(s,c.cpu); out.error = r.error;
        out.data.push_back({"identity",identity(r.identity)});
        out.data.push_back({"pci",pci(0,0,0)}); out.data.push_back({"pci_identity",r.valid ? hex(r.pciIdentity) : "null"});
        out.data.push_back({"mchbar",r.valid ? hex(r.mchbar,16) : "null"});
        out.data.push_back({"clock",intelClockJson(r)});
    } else if (c.name == "intel-memory-read") {
        const auto r = readIntelMemory(s,c.memory); out.error = r.error;
        out.data.push_back({"identity",identity(r.identity)});
        out.data.push_back({"controller",number(c.memory.controller)}); out.data.push_back({"channel",number(c.memory.channel)});
        out.data.push_back({"pci",pci(0,0,0)}); out.data.push_back({"pci_identity",r.valid ? hex(r.pciIdentity) : "null"});
        out.data.push_back({"mchbar",r.valid ? hex(r.mchbar,16) : "null"});
        out.data.push_back({"memory",intelMemoryJson(r)});
    } else if (c.name == "amd-umc-read") {
        const auto r = readAmdUmc(s, c.umc); out.error = r.error;
        out.data.push_back({"pci", pci(c.umc.bus, c.umc.device, c.umc.function)});
        out.data.push_back({"bank", number(c.umc.bank)}); out.data.push_back({"refresh_slot", number(c.umc.refreshSlot)});
        std::vector<std::string> registers, fields;
        // A failed bank read must not present an incomplete bank as a snapshot.
        if (!out.error) {
            for (const auto &v : r.registers) registers.push_back(object({{"offset", hex(v.offset)}, {"raw", hex(v.value)}}));
            for (const auto &v : r.decoded.values) {
                const auto &f = amdUmcFields().at(v.id);
                fields.push_back(object({{"id", number(v.id)}, {"group", quote(amdUmcGroupName(f.group))}, {"name", quote(f.name)},
                    {"offset", hex(v.offset)}, {"error", number(v.error)}, {"encoded", v.error ? "null" : number(v.encoded)}}));
            }
        }
        out.data.push_back({"registers", out.error ? "null" : array(registers)}); out.data.push_back({"fields", out.error ? "null" : array(fields)});
    }
    return out;
}
std::string spd(const std::string &path, const std::vector<std::uint8_t> &bytes, int &error) {
    SpdSnapshot decoded;
    if (!error) { decoded = decodeSpd(bytes); error = decoded.error; }
    if (!error) error = decoded.xmp.error;
    if (!error) error = decoded.expo.error;
    std::vector<std::string> fields;
    for (const auto &field : decoded.fields) fields.push_back(object({{"name", quote(field.name)}, {"value", quote(field.value)}}));
    const auto crcJson = [](const SpdCrc &crc) {
        return object({{"checked", boolean(crc.checked)}, {"valid", crc.checked ? boolean(crc.valid) : "null"},
            {"stored", crc.checked ? number(crc.stored) : "null"}, {"computed", crc.checked ? number(crc.computed) : "null"}});
    };
    const auto &xmp = decoded.xmp;
    const auto rawHex = [](const std::vector<std::uint8_t> &bytes) {
        std::string raw; const char digits[] = "0123456789abcdef";
        for (auto b : bytes) { raw += digits[b >> 4]; raw += digits[b & 15]; }
        return raw.empty() ? std::string("null") : quote(raw);
    };
    const auto casJson = [&rawHex](const SpdCas &cas) {
        if (!cas.captured) return std::string("null");
        std::vector<std::string> latencies;
        for (auto cl : cas.latencies) latencies.push_back(number(cl));
        return object({{"decoded", boolean(cas.decoded)}, {"offset", number(cas.offset)}, {"raw_hex", rawHex(cas.raw)},
            {"encoding", cas.decoded ? quote(cas.encoding) : "null"},
            {"reserved_bits_set", cas.decoded ? boolean(cas.reservedBitsSet) : "null"},
            {"latencies_nck", cas.decoded ? array(latencies) : "null"}});
    };
    const auto profileJson = [&](const SpdXmpProfile &p) {
        std::vector<std::string> values;
        for (const auto &v : p.values) values.push_back(object({{"name", quote(v.name)}, {"value", number(v.value)}, {"unit", quote(v.unit)}}));
        std::string raw;
        const char digits[] = "0123456789abcdef";
        for (auto b : p.raw) { raw += digits[b >> 4]; raw += digits[b & 15]; }
        return object({{"index", number(p.index)}, {"offset", number(p.offset)},
            {"enabled", p.enableKnown ? boolean(p.enabled) : "null"},
            {"storage_state", p.storageState.empty() ? "null" : quote(p.storageState)},
            {"captured_bytes", number(double(p.raw.size()))},
            {"blocked_by_expo", boolean(p.blockedByExpo)}, {"error", number(p.error)},
            {"name_supported", boolean(p.nameSupported)}, {"name_valid", p.nameSupported ? boolean(p.nameValid) : "null"},
            {"name", p.nameValid ? quote(p.name) : "null"}, {"timebase_raw", p.timebaseRaw >= 0 ? number(p.timebaseRaw) : "null"},
            {"recommended_dimms_per_channel", p.recommendedDimmsPerChannel >= 0 ? number(p.recommendedDimmsPerChannel) : "null"},
            {"crc", crcJson(p.crc)}, {"raw_hex", raw.empty() ? "null" : quote(raw)}, {"values", array(values)},
            {"cas", casJson(p.cas)}, {"command_rate", !p.commandRate.captured ? "null" : object({
                {"raw", number(p.commandRate.raw)}, {"code", number(p.commandRate.code)},
                {"recognized", boolean(p.commandRate.recognized)},
                {"cycles", p.commandRate.recognized && p.commandRate.code ? number(p.commandRate.code) : "null"}})}});
    };
    std::vector<std::string> profiles, userProfiles;
    for (const auto &p : xmp.profiles) profiles.push_back(profileJson(p));
    for (const auto &p : xmp.userProfiles) userProfiles.push_back(profileJson(p));
    const auto &expo = decoded.expo;
    std::vector<std::string> expoProfiles;
    bool enhancedDecoded = false;
    for (const auto &p : expo.profiles) {
        std::vector<std::string> values;
        for (const auto &v : p.values) values.push_back(object({{"name", quote(v.name)}, {"value", number(v.value)}, {"unit", quote(v.unit)}}));
        std::vector<std::string> enhanced;
        for (const auto &v : p.storedEnhancedTimings) enhanced.push_back(object({{"name", quote(v.name)}, {"value", number(v.value)}, {"unit", quote(v.unit)}}));
        enhancedDecoded = enhancedDecoded || !enhanced.empty();
        expoProfiles.push_back(object({{"index", number(p.index)}, {"offset", number(p.offset)}, {"enabled", boolean(p.enabled)},
            {"error", number(p.error)}, {"raw_hex", rawHex(p.raw)}, {"values", array(values)},
            {"enhanced_timings_enabled", "null"}, {"stored_enhanced_timings", array(enhanced)}}));
    }
    return object({{"path", quote(path)}, {"error", number(error)}, {"captured_bytes", number(double(bytes.size()))},
        {"memory_type", number(decoded.memoryType)}, {"crc_checked", boolean(decoded.crcChecked)},
        {"crc_valid", decoded.crcChecked ? boolean(decoded.crcValid) : "null"}, {"fields", array(fields)}, {"cas", casJson(decoded.cas)},
        {"xmp", object({{"inspected", boolean(xmp.inspected)}, {"present", xmp.inspected ? boolean(xmp.present) : "null"},
            {"header_captured", boolean(xmp.headerCaptured)}, {"revision", xmp.headerCaptured ? number(xmp.revision) : "null"},
            {"configuration_raw", xmp.headerCaptured ? number(xmp.configurationRaw) : "null"}, {"raw_hex", rawHex(xmp.raw)},
            {"crc_supported", xmp.inspected ? boolean(xmp.crcSupported) : "null"}, {"error", number(xmp.error)}, {"crc", crcJson(xmp.crc)},
            {"expo_present", xmp.expoInspected ? boolean(xmp.expoPresent) : "null"},
            {"active_configuration_measured", "false"}, {"profiles", array(profiles)}, {"user_profiles", array(userProfiles)}})},
        {"expo", object({{"inspected", boolean(expo.inspected)}, {"present", expo.inspected ? boolean(expo.present) : "null"},
            {"revision", expo.crc.checked ? number(expo.revision) : "null"}, {"error", number(expo.error)}, {"crc", crcJson(expo.crc)},
            {"configuration_raw", expo.crc.checked ? number(expo.configurationRaw) : "null"},
            {"features_raw", expo.crc.checked ? number(expo.featuresRaw) : "null"}, {"raw_hex", rawHex(expo.raw)},
            {"enhanced_timings_decoded", boolean(enhancedDecoded)}, {"active_configuration_measured", "false"}, {"profiles", array(expoProfiles)}})}});
}
Result offlineUmc(const Command &c) {
    Result out;
    out.data = {{"offline", "true"}, {"hardware_accessed", "false"}, {"origin_verified", "false"}, {"path", quote(c.path)}};
    auto load = [](const std::string &path) {
        std::vector<std::uint8_t> bytes; UmcCapture capture;
        capture.error = platform::readBoundedFile(path, bytes, 65536);
        if (!capture.error) capture = parseUmcCapture(std::string(bytes.begin(), bytes.end()));
        return capture;
    };
    const auto before = load(c.path); out.error = before.error;
    if (out.error) { out.data.push_back({"detail", quote(before.detail)}); return out; }
    out.data.push_back({"bank", number(before.target.bank)}); out.data.push_back({"refresh_slot", number(before.target.refreshSlot)});
    out.data.push_back({"cpu", before.hasCpu ? number(before.target.cpu) : "null"});
    out.data.push_back({"pci", before.hasPci ? pci(before.target.bus, before.target.device, before.target.function) : "null"});
    out.data.push_back({"complete", boolean(before.registers.size() == 56)});
    std::vector<std::string> fields;
    if (c.name == "amd-umc-decode") {
        std::vector<std::string> registers;
        for (const auto &r : before.registers) registers.push_back(object({{"offset", hex(r.offset)}, {"raw", hex(r.value)}}));
        out.data.push_back({"registers", array(registers)});
        for (const auto &v : before.decoded.values) {
            const auto &f = amdUmcFields().at(v.id);
            fields.push_back(object({{"id", number(v.id)}, {"group", quote(amdUmcGroupName(f.group))}, {"name", quote(f.name)},
                {"offset", hex(v.offset)}, {"error", number(v.error)}, {"encoded", v.error ? "null" : number(v.encoded)}}));
        }
    } else {
        out.data.push_back({"compare_path", quote(c.otherPath)});
        const auto after = load(c.otherPath); out.error = after.error;
        if (out.error) { out.data.push_back({"detail", quote(after.detail)}); return out; }
        const auto comparison = compareUmcCaptures(before, after); out.error = comparison.error;
        if (out.error) { out.data.push_back({"detail", quote("Both snapshots must use the same bank and refresh slot")}); return out; }
        out.data.push_back({"compared_complete", boolean(after.registers.size() == 56)});
        out.data.push_back({"physical_channel_verified", "false"});
        Fields counts;
        for (unsigned i = 0; i < comparison.counts.size(); ++i) counts.push_back({umcChangeName(UmcChange(i)), number(comparison.counts[i])});
        out.data.push_back({"counts", object(counts)});
        for (const auto &v : comparison.fields) {
            const auto &f = amdUmcFields().at(v.before.id);
            fields.push_back(object({{"id", number(f.id)}, {"group", quote(amdUmcGroupName(f.group))}, {"name", quote(f.name)},
                {"offset", hex(v.before.offset)}, {"state", quote(umcChangeName(v.state))},
                {"before_raw", v.before.error ? "null" : hex(v.before.raw)}, {"after_raw", v.after.error ? "null" : hex(v.after.raw)},
                {"before_encoded", v.before.error ? "null" : number(v.before.encoded)}, {"after_encoded", v.after.error ? "null" : number(v.after.encoded)},
                {"encoded_delta", v.before.error || v.after.error ? "null" : number(double(v.after.encoded) - double(v.before.encoded))}}));
        }
    }
    out.data.push_back({"fields", array(fields)}); return out;
}
Result pmTable(const Command &c) {
    Result out; AmdPmSnapshot snapshot;
    const bool offline = c.name == "amd-pm-decode";
    bool attempted = false;
    if (offline) {
        std::vector<std::uint8_t> bytes;
        snapshot.error = platform::readBoundedFile(c.path, bytes, c.pmVersion ? amdPmTableSize(c.pmVersion) : amdPmCaptureMaximumBytes);
        if (snapshot.error) snapshot.detail = "Cannot read bounded PM capture file";
        else if (c.pmVersion) snapshot = decodeAmdPm(bytes, c.pmVersion, c.pmOptions);
        else {
            snapshot = parseAmdPmCapture(std::string(bytes.begin(), bytes.end()));
            if (c.pmOptions.hasBclk && snapshot.expectedBytes && snapshot.raw.size() == snapshot.expectedBytes)
                snapshot = decodeAmdPm(snapshot.raw, snapshot.version, c.pmOptions);
        }
    } else {
        const auto result = readAmdPmDriver(platform::linuxAmdPmReader(), c.pmOptions);
        snapshot = result.snapshot; attempted = result.tableReadAttempted;
    }
    out.error = snapshot.error;
    out.data = {{"offline", boolean(offline)}, {"origin_verified", "false"},
        {"path", quote(offline ? c.path : "/sys/kernel/ryzen_smu_drv")},
        {"table_read_attempted", boolean(attempted)}, {"direct_register_access", "false"},
        {"atomic_snapshot_guaranteed", "false"}, {"pm", amdPmJson(snapshot)}};
    return out;
}
std::string hobPmComparisonJson(const AmdGraniteCoreStatus &hob, const AmdGraniteHobPmRow &row,
                                std::uint32_t version) {
    std::vector<std::string> cells;
    for (const auto &target : hob.targets) {
        for (unsigned core = 0; core < target.states.size(); ++core) {
            const auto &cell = row.targets[target.index][core];
            const auto token = amdGraniteCoreDisplayToken(target.present, target.states[core]);
            const bool mapped = cell.pmSlot >= 0;
            cells.push_back(object({{"firmware_target_index",number(target.index)}, {"core_bit",number(core)},
                {"hob_state",target.present ? number(target.states[core]) : "null"}, {"pei_display",token ? quote(token) : "null"},
                {"pm_core_slot",mapped ? number(cell.pmSlot) : "null"}, {"byte_offset",mapped ? number(cell.byteOffset) : "null"},
                {"raw_word",mapped ? hex(cell.raw) : "null"}}));
        }
    }
    return object({{"table_version",hex(version)}, {"row",number(row.row)}, {"cells",array(cells)},
                   {"same_boot_verified","false"}});
}

void appendHobGuidLookups(Fields &data, const std::vector<std::uint8_t> &list) {
    const auto lookups = inspectGraniteHobLookups(list);
    if (!lookups.error) data.emplace_back("hob_guid_lookups", graniteHobLookupsJson(lookups));
}

std::string hobPmTargetRowJson(const AmdGraniteHobPmTargetRow &row, std::uint32_t version) {
    std::vector<std::string> cells;
    for (unsigned index = 0; index < row.targets.size(); ++index) {
        const auto &cell = row.targets[index];
        const bool mapped = cell.pmSlot >= 0;
        cells.push_back(object({{"firmware_target_index", number(index)}, {"pm_ccd_slot", mapped ? number(cell.pmSlot) : "null"},
            {"byte_offset", mapped ? number(cell.byteOffset) : "null"}, {"raw_word", mapped ? hex(cell.raw) : "null"}}));
    }
    return object({{"table_version", hex(version)}, {"row", number(row.row)}, {"cells", array(cells)},
        {"mp5_source_address", hex(row.mp5SourceAddress)}, {"accumulator_offset", number(row.accumulatorOffset)},
        {"source_operation", quote(row.sourceOperation)}, {"post_average_multiplier", number(row.postAverageMultiplier)},
        {"common_service_words", granitePmCommonWordsJson(row.commonServiceWords)},
        {"common_word_295", object({{"byte_offset", number(GranitePmPowerTagOffset)}, {"byte_count", number(row.commonPowerTag.byteCount)},
            {"raw_bytes", quote(row.commonPowerTag.bytesHex)},
            {"firmware_label", row.commonPowerTag.label.empty() ? "null" : quote(row.commonPowerTag.label)},
            {"physical_power_source_verified", "false"}})},
        {"legacy_quirk", *row.legacyQuirk ? quote(row.legacyQuirk) : "null"}, {"same_boot_verified", "false"}});
}

Result execute(const Command &c, const BackendFactory &factory) {
    Result out;
    const std::uint32_t *instance = c.hasApobInstance ? &c.apobInstance : nullptr;
    if(c.name=="amd-topology" && !c.path.empty()) {
        std::vector<std::uint8_t> bytes; AmdApobComparison comparison;
        int error=platform::readBoundedFile(c.path,bytes,1048576);
        if (!error) {
            const auto record = decodeAmdApobTopology(bytes, instance);
            error = record.error;
            if (error && instance) comparison.detail = record.detail;
            if (!error && instance && record.instance) {
                error = -ENOTSUP;
                comparison.detail = "Reference comparison requires instance 0, one or two unambiguous groups and prefix thread flags.";
            }
        }
        if(!error) {
            const auto before=platform::systemInfo(); error=before.affinityError;
            if(!error) {
                HardwareService service(factory());
                error=service.transaction([&](HardwareSession &s) {
                    comparison=readAmdApobComparison(s,bytes,before.allowedCpus,c.topologyL3,instance); return comparison.error;
                },int(c.timeout));
                const auto after=platform::systemInfo();
                if(!error && (after.affinityError || before.allowedCpus!=after.allowedCpus))
                    error=after.affinityError?after.affinityError:-EAGAIN;
            }
        }
        if(error) {
            const auto detail=comparison.detail;
            comparison=AmdApobComparison{}; comparison.error=error; comparison.catalog.error=error;
            comparison.detail=detail.empty()?"Cannot read or consistently compare the APOB file and available CPUs.":detail;
        }
        out.error=error;
        out.data={{"path",quote(c.path)},{"detail",quote(comparison.detail)},
            {"register_accessed","false"},{"firmware_mapping_verified","false"},
            {"apob_comparison",amdApobComparisonJson(comparison)}};
    } else if (c.name == "diagnose") {
        const auto info = platform::systemInfo(); struct utsname uts{};
        out.error = info.affinityError;
        if (uname(&uts) && !out.error) out.error = -errno;
        std::vector<std::string> cpus;
        for (auto cpu : info.allowedCpus) cpus.push_back(number(cpu));
        out.data = {{"version", quote(OCTOOL_VERSION)}, {"kernel", quote(uts.release)}, {"architecture", quote(uts.machine)},
            {"cpu_model", quote(info.cpuModel)}, {"online_cpus", number(double(info.onlineCpus))}, {"allowed_cpus", array(cpus)},
            {"affinity_error", number(info.affinityError)}, {"module_loaded", boolean(info.moduleLoaded)},
            {"effective_uid", number(geteuid())}, {"register_access_tested", "false"}, {"display_required", "false"}};
    } else if (c.name == "inventory") {
        const auto native = platform::linuxInventoryNative(); std::vector<std::string> rows, devices;
        for (const auto &r : native.rows) {
            if (r.error && !out.error) out.error = r.error;
            rows.push_back(object({{"group", quote(r.group)}, {"name", quote(r.name)}, {"value", r.error ? "null" : quote(r.value)},
                {"unit", quote(r.unit)}, {"source", quote(r.source)}, {"status", quote(r.status)}, {"error", number(r.error)}}));
        }
        for (const auto &r : native.spd) { int error = r.error; devices.push_back(spd(r.path, r.bytes, error)); if (error && !out.error) out.error = error; }
        out.data = {{"rows", array(rows)}, {"spd", array(devices)}, {"partial", boolean(out.error != 0)}};
    } else if (c.name == "amd-granite-map") {
        const auto r=diagnoseAmdGraniteMapping(c.graniteMapping); out.error=r.error;
        out.data={{"offline","true"},{"hardware_accessed","false"},{"mapping",amdGraniteMappingJson(r)}};
    } else if (c.name == "amd-pm-layout-audit") {
        const auto r = auditLegacyAmdPmLayout(c.pmVersion, c.pmCaptured, c.pmFusedCcds); out.error = r.error;
        out.data = {{"offline", "true"}, {"hardware_accessed", "false"}, {"layout_audit", amdPmLayoutAuditJson(r)},
            {"detail", quote("Original default-constructor range diagnostic only. Matching lengths or non-overlapping ranges do not establish firmware layout or enable telemetry decoding.")}};
    } else if (c.name == "amd-pbo-rails-encode") {
        const auto r = encodeLegacyAmdPboRails(c.rail0, c.rail1); out.error = r.error;
        out.data = {{"offline", "true"}, {"hardware_accessed", "false"}, {"write_supported", "false"},
            {"physical_rail_mapping_verified", "false"}, {"rail0_mv", number(r.rail0Millivolts)},
            {"rail1_mv", number(r.rail1Millivolts)}, {"argument", r.empty ? "null" : hex(r.argument)},
            {"mirrored", boolean(r.mirrored)}, {"empty", boolean(r.empty)},
            {"detail", quote("Original SVI3 encoding preview only. Dual-rail firmware semantics and operating limits are unverified.")}};
    } else if (c.name == "amd-curve-shaper-preview") {
        std::vector<std::uint8_t> bytes;
        const auto limit = c.shaperInput == ShaperInput::Configuration ? GraniteShaperConfigurationBytes : GraniteShaperCaptureMaxBytes;
        out.error = platform::readBoundedFile(c.path, bytes, limit);
        AmdCurveShaperPreview preview;
        auto decode = previewAmdCurveShaper;
        const char *detail = "Supply the 1428-byte Granite reference configuration payload. Preview adds its baseline to each normalized saved count and interprets the low byte as signed. File origin and current device settings are unknown.";
        if (c.shaperInput == ShaperInput::SaveArea) {
            decode = previewAmdCurveShaperSaveArea;
            detail = "Slot 5 supplies the Granite configuration. The complete used prefix of the save area is required. File origin and current device settings are unknown.";
        } else if (c.shaperInput == ShaperInput::SmuLocal) {
            decode = previewAmdCurveShaperLocal;
            detail = "Supply a flat SMU-local image starting at address zero, from 0x13a58 bytes through 1 MiB. The gate byte selects the rebuild branch if the firmware invokes the feature 8 callback. File origin and callback execution are unverified.";
        }
        if (!out.error) {
            preview = decode(bytes);
            out.error = preview.error;
        }
        const bool compare = !c.otherPath.empty();
        AmdCurveShaperComparison comparison;
        if (compare && !out.error) {
            std::vector<std::uint8_t> table;
            out.error = platform::readBoundedFile(c.otherPath, table, GraniteShaperMp5TableBytes);
            if (!out.error) {
                comparison = compareAmdCurveShaper(preview, table);
                out.error = comparison.error;
            }
        }
        const bool compareHost = !c.shaperHostPath.empty();
        AmdCurveShaperHostComparison hostComparison;
        if (compareHost && !out.error) {
            std::vector<std::uint8_t> host;
            out.error = platform::readBoundedFile(c.shaperHostPath, host, GraniteShaperHostMaxBytes);
            if (!out.error) {
                hostComparison = compareAmdCurveShaperHost(host, bytes);
                out.error = hostComparison.error;
            }
        }
        std::vector<std::string> points;
        if (!out.error) {
            for (unsigned tier = 0; tier < preview.tiers.size(); ++tier) {
                for (unsigned point = 0; point < preview.tiers[tier].size(); ++point) {
                    const auto &row = preview.tiers[tier][point];
                    Fields fields{{"tier", number(tier)}, {"point", number(point)},
                        {"baseline_count", number(row.baseline)}, {"saved_count", number(row.saved)},
                        {"normalized_count", number(row.normalized)}, {"forwarded_count", number(row.forwarded)},
                        {"wrapped", boolean(row.wrapped)}};
                    if (compare) {
                        const int count = comparison.mp5Counts[tier][point];
                        fields.emplace_back("mp5_count", number(count));
                        fields.emplace_back("mp5_matches", boolean(count == row.forwarded));
                    }
                    if (compareHost) {
                        const auto &host = hostComparison.tiers[tier][point];
                        fields.emplace_back("host_baseline_count", number(host.hostBaseline));
                        fields.emplace_back("host_saved_count", number(host.hostSaved));
                        fields.emplace_back("baseline_matches", boolean(host.hostBaseline == host.smuBaseline));
                        fields.emplace_back("saved_offset_matches", boolean(host.hostSaved == host.smuSaved));
                    }
                    points.push_back(object(fields));
                }
            }
        }
        const bool localImage = c.shaperInput == ShaperInput::SmuLocal;
        out.data = {{"path", quote(c.path)}, {"captured_bytes", std::to_string(bytes.size())},
            {localImage ? "minimum_image_bytes" : "expected_bytes",
                std::to_string(localImage ? GraniteShaperLocalMinimumBytes : GraniteShaperConfigurationBytes)}, {"unit", quote("count")},
            {"reference_smu_version", quote("98.84.0")}, {"offline", "true"}, {"origin_verified", "false"},
            {"hardware_accessed", "false"}, {"device_application_verified", "false"}, {"points", array(points)},
            {"detail", quote(detail)}, {"baseline_reference", quote(graniteShaperBaselineReference())}};
        if (c.shaperInput == ShaperInput::SaveArea) {
            out.data.emplace_back("save_area_slot", number(GraniteShaperSaveAreaSlot));
            out.data.emplace_back("save_area_offset", !out.error && preview.saveAreaOffset ? number(preview.saveAreaOffset) : "null");
            const bool hasMask = !out.error && preview.savedFeatureMaskOffset != 0;
            out.data.emplace_back("saved_feature_mask_offset", hasMask ? number(preview.savedFeatureMaskOffset) : "null");
            out.data.emplace_back("saved_feature_mask", hasMask ? hex(preview.savedFeatureMask, 16) : "null");
            out.data.emplace_back("saved_feature_8", hasMask ? boolean((preview.savedFeatureMask & 0x100u) != 0) : "null");
        }
        if (localImage) {
            const bool gateValid = !out.error && preview.callbackGateValid;
            out.data.emplace_back("callback_gate_byte", gateValid ? number(preview.callbackGate) : "null");
            out.data.emplace_back("rebuild_if_feature_8_callback_runs", gateValid ? boolean(preview.callbackGate == 0) : "null");
        }
        if (compareHost) {
            out.data.emplace_back("host_config", quote(c.shaperHostPath));
            out.data.emplace_back("host_baseline_offset", number(GraniteShaperBaselineOffset));
            out.data.emplace_back("host_saved_offset", number(GraniteShaperSavedOffset));
            out.data.emplace_back("smu_baseline_offset", number(GraniteShaperLocalConfigOffset + GraniteShaperBaselineOffset));
            out.data.emplace_back("smu_saved_offset", number(GraniteShaperLocalConfigOffset + GraniteShaperSavedOffset));
            out.data.emplace_back("host_matching_baselines", out.error ? "null" : number(hostComparison.matchingBaselines));
            out.data.emplace_back("host_matching_saved_offsets", out.error ? "null" : number(hostComparison.matchingSavedOffsets));
            out.data.emplace_back("upload_prefix_matches", out.error ? "null" : boolean(hostComparison.uploadPrefixMatches));
        }
        if (compareHost || compare) out.data.emplace_back("same_boot_verified", "false");
        if (compare) {
            std::vector<std::string> masks;
            for (const auto mask : comparison.tierMatchMasks) masks.push_back(number(mask));
            out.data.emplace_back("mp5_file", quote(c.otherPath));
            out.data.emplace_back("mp5_matched_points", out.error ? "null" : number(comparison.matchingPoints));
            out.data.emplace_back("mp5_tier_match_masks", out.error ? "null" : array(masks));
            out.data.emplace_back("mp5_max_possible_completed_tiers", out.error ? "null" : number(comparison.maxCompletedPrefix));
            out.data.emplace_back("mp5_prefix_assumption", quote("One in-order send with an unknown initial table and no intervening writes."));
            out.data.emplace_back("mp5_capture_identity_verified", "false");
            out.data.emplace_back("mp5_commit_verified", "false");
        }
    } else if(c.name == "amd-core-status-decode") {
        std::vector<std::uint8_t> bytes;out.error=platform::readBoundedFile(c.path,bytes,c.coreStatusHobList ? GraniteHobListMaxBytes : 528);
        AmdGraniteCoreStatus r;
        AmdGraniteCoreStatusLookup lookup;
        const bool readHobList = !out.error && c.coreStatusHobList;
        if (readHobList) {
            lookup=locateAmdGraniteCoreStatus(bytes); r=lookup.status; out.error=lookup.error;
        } else if (!out.error) { r=decodeAmdGraniteCoreStatus(bytes); out.error=r.error; }
        AmdGranitePmSlotLayout projection;
        if(c.coreStatusPmProjection && !out.error) {
            projection=amdGranitePmSlotLayout(c.pmVersion,r.presenceMask);
            out.error=projection.error;
        }
        AmdGraniteHobPmRow comparison;
        AmdGraniteHobPmTargetRow targetRow;
        const bool hasPmFile = !c.otherPath.empty();
        bool pmReadError = false;
        if (hasPmFile && !out.error) {
            std::vector<std::uint8_t> pm;
            out.error = platform::readBoundedFile(c.otherPath, pm, GraniteHobPmMaxBytes);
            pmReadError = out.error != 0;
            if (!out.error && c.coreStatusTargetRow) {
                targetRow = compareAmdGraniteHobPmTargetRow(r, pm, c.pmVersion, c.coreStatusPmRow);
                out.error = targetRow.error;
            } else if (!out.error) {
                comparison = compareAmdGraniteHobPmRow(r, pm, c.pmVersion, c.coreStatusPmRow);
                out.error = comparison.error;
            }
        }
        const bool valid=r.valid && !out.error;
        const char *detail="Caller-supplied 528-byte firmware status HOB, not acquired from hardware. The 524-byte allocation request is rounded to eight-byte alignment; the last four padding bytes have no decoded meaning. Two target indexes and eight core-bit positions per target. Absent targets contain ff/0/zero-state sentinel rows, not measured fuse states. For present targets, fuse-disabled takes precedence over runtime-enabled; overlapping masks are retained. Only low eight mask bits were stored, so this record cannot reconstruct the SMU mapper's low sixteen bits or establish PM, APOB, physical CCD or OS identities. The two flags are not decoded as SMT.";
        if (lookup.error) detail=lookup.detail;
        else if (pmReadError) detail="Cannot read the complete PM table file";
        else if (targetRow.error) detail=targetRow.detail;
        else if (comparison.error) detail=comparison.detail;
        else if(projection.error) detail=projection.detail;
        else if (hasPmFile && valid) detail="Raw words from the supplied PM row at reference slots projected from the HOB. Capture origin and core identity remain unverified.";
        else if(c.coreStatusPmProjection && valid)
            detail="Reference PM storage positions derived from the HOB presence mask and the supplied table version. Same-boot applicability and physical identities remain unverified.";
        std::vector<std::string> targets;
        if(valid)for(const auto &target:r.targets) {
            std::vector<std::string> states;
            for(unsigned bit=0;bit<target.states.size();++bit)
                states.push_back(object({{"core_bit",number(bit)},{"code",number(target.states[bit])},
                    {"state",quote(target.present?amdGraniteCoreStateName(target.states[bit]):"absent")}}));
            targets.push_back(object({{"firmware_target_index",number(target.index)},{"present",boolean(target.present)},
                {"disabled_fuse_mask",hex(target.disabledMask)},{"runtime_enabled_mask",hex(target.enabledMask)},
                {"overlap_mask",hex(target.overlapMask)},{"cores",array(states)},
                {"consumer_nonzero_states",target.present ? number(target.consumerNonzeroStates) : "null"}}));
        }
        out.data={{"path",quote(c.path)},{"captured_bytes",std::to_string(bytes.size())},{"expected_bytes",number(528)},
            {"payload_bytes",number(500)},{"allocation_request_bytes",number(524)},{"alignment_padding_bytes",number(4)},
            {"format",quote("Granite reference GUID HOB")},{"reference_guid",quote("0cdfa7da-0d0b-41f0-b98b-0f6359c0857f")},
            {"valid",boolean(valid)},{"presence_mask",valid?hex(r.presenceMask):"null"},
            {"fuse_flag",valid?number(r.fuseFlag):"null"},{"inverse_control_flag",valid?number(r.inverseControlFlag):"null"},
            {"targets",array(targets)},{"stored_mask_bits",number(8)},
            {"consumer_nonzero_states",valid ? number(r.consumerNonzeroStates) : "null"},
            {"offline","true"},{"hardware_accessed","false"},{"origin_verified","false"},
            {"flags_are_smt","false"},{"mapper_upper_bits_available","false"},
            {"smu_enabled_mask_equivalence_verified","false"},{"pm_slot_mapping_verified","false"},
            {"apob_binding_verified","false"},{"physical_ccd_mapping_verified","false"},{"os_cpu_mapping_verified","false"},
            {"detail",quote(detail)}};
        if (c.coreStatusHobList) out.data.emplace_back("record_offset", r.valid ? std::to_string(lookup.recordOffset) : "null");
        if (readHobList) appendHobGuidLookups(out.data, bytes);
        if (hasPmFile) {
            out.data.emplace_back("pm_path", quote(c.otherPath));
            if (c.coreStatusTargetRow) {
                out.data.emplace_back("pm_target_row_comparison", valid ? hobPmTargetRowJson(targetRow,c.pmVersion) : "null");
                if (!valid && targetRow.error == -EMSGSIZE && targetRow.commonServiceWords.word288.byteCount)
                    out.data.emplace_back("pm_target_common_service_words", granitePmCommonWordsJson(targetRow.commonServiceWords));
            } else out.data.emplace_back("pm_row_comparison", valid ? hobPmComparisonJson(r,comparison,c.pmVersion) : "null");
        }
        if(c.coreStatusPmProjection) {
            std::string value="null";
            if(valid) {
                std::vector<std::string> slots;
                for(unsigned target=0;target<projection.targetSlots.size();++target) {
                    const int slot=projection.targetSlots[target];
                    if(slot<0) continue;
                    slots.push_back(object({{"firmware_target_index",number(target)},
                        {"pm_ccd_slot",number(slot)},{"first_pm_core_slot",number(8*slot)}}));
                }
                value=object({{"table_version",hex(c.pmVersion)},{"pm_ccd_slots",number(projection.width)},
                    {"same_boot_verified","false"},{"target_slots",array(slots)}});
            }
            out.data.emplace_back("pm_storage_projection",std::move(value));
        }
    } else if (c.name == "amd-topology-decode") {
        std::vector<std::uint8_t> bytes; out.error=platform::readBoundedFile(c.path,bytes,1048576);
        AmdApobTopology topology;
        AmdGraniteApobPair pair;
        bool compared = false;
        std::vector<std::uint8_t> list;
        if (!out.error && !c.otherPath.empty()) {
            out.error = platform::readBoundedFile(c.otherPath, list, GraniteHobListMaxBytes);
            if (!out.error) {
                compared = true;
                pair = compareAmdGraniteApobDescriptor(list, bytes, instance);
                out.error = pair.error;
                topology = pair.topology;
            }
            if (out.error) {
                topology.error = out.error;
                topology.detail = compared ? pair.detail : "Cannot read APOB descriptor HOB list.";
            }
        } else if(!out.error) { topology=decodeAmdApobTopology(bytes,instance); out.error=topology.error; }
        else { topology.error=out.error; topology.detail="Cannot read topology record."; }
        out.data={{"offline","true"},{"hardware_accessed","false"},{"path",quote(c.path)},
            {"detail",quote(topology.detail)},{"topology_record",amdApobTopologyJson(topology)}};
        if (!c.otherPath.empty()) {
            out.data.emplace_back("descriptor_hob",quote(c.otherPath));
            out.data.emplace_back("apob_pair",compared ? amdGraniteApobPairJson(pair) : "null");
            out.data.emplace_back("same_boot_verified","false");
            if (compared) appendHobGuidLookups(out.data, list);
        }
    } else if (c.name == "board-panel-decode") {
        std::vector<std::uint8_t> bytes;
        out.error = platform::readBoundedFile(c.path, bytes, BoardPanelCaptureMaxBytes);
        BoardPanelResult result;
        if (out.error) result.detail = "Cannot read board capture file";
        else {
            const std::string json(bytes.begin(), bytes.end());
            if (c.editBoardLoadline)
                result = simulateBoardLoadlineEdit(json, c.vcore0Input, c.vcore1Input);
            else if (!c.w790Edits.empty())
                result = simulateW790PanelEdit(json, {}, c.w790Edits);
            else if (!c.panelEdits.empty())
                result = simulateBoardPanelEdit(json, c.panelEdits);
            else if (!c.boardFirst.fields.empty() || c.boardFirst.checked != -1 || c.boardFirst.readTmcGrid != -1)
                result = simulateBoardFirstEdit(json, c.boardFirst);
            else
                result = decodeBoardPanelCapture(json);
            out.error = result.error;
        }
        std::vector<std::string> fields;
        for (const auto &field : result.fields)
            fields.push_back(object({{"control", quote(field.control)}, {"label", quote(field.label)},
                {"raw", quote(field.raw)}, {"display", quote(field.display)}, {"visible", boolean(field.visible)}}));
        out.data = {{"offline", "true"}, {"hardware_accessed", "false"}, {"path", quote(c.path)},
            {"board", quote(result.board)}, {"panel", quote(result.panel)}, {"action", quote(result.action)},
            {"detail", quote(result.detail)}, {"fields", array(fields)}};
        if (!out.error && result.board == "x870e") {
            out.data.emplace_back("same_boot_verified", "false");
            out.data.emplace_back("mp5_commit_verified", "false");
        }
        if (!out.error && result.action == "first-apply") {
            Fields inputs;
            for (const auto &field : result.firstEdits.fields) inputs.emplace_back(field.first, quote(field.second));
            out.data.emplace_back("first_apply_inputs", object(inputs));
            out.data.emplace_back("requested_enable", boolean(result.firstEdits.checked == 1));
            out.data.emplace_back("enable_readback", result.firstEnableReadback < 0 ? "null" : boolean(result.firstEnableReadback == 1));
            const auto &tmc = result.tmcState;
            if (tmc.available) {
                out.data.emplace_back("tmc_state", object({
                    {"initial_word",hex(tmc.initialWord,4)}, {"requested_word",tmc.requested ? hex(tmc.requestedWord,4) : "null"},
                    {"high_write_accepted",tmc.requested ? boolean(tmc.highAccepted) : "null"},
                    {"low_write_accepted",tmc.requested ? boolean(tmc.lowAccepted) : "null"},
                    {"simulated_stored_word",hex(tmc.storedWord,4)}, {"grid_requested",boolean(result.firstEdits.readTmcGrid == 1)},
                    {"grid_read",boolean(tmc.gridRead)}, {"grid_wait_at",tmc.gridWaitAt >= 0 ? number(tmc.gridWaitAt) : "null"},
                    {"grid_6e",tmc.gridRead ? quote(tmc.gridHighText) : "null"},
                    {"grid_6f",tmc.gridRead ? quote(tmc.gridLowText) : "null"}}));
            }
        }
        if (!out.error && !result.w790EditValues().empty()) {
            Fields form;
            for (const auto &edit : result.w790EditValues()) form.emplace_back(edit.first, quote(edit.second));
            const char *key = result.action == "faon-ehv-combined-apply" ? "combined_inputs" :
                              result.action == "rails-apply" ? "rail_inputs" :
                              result.action == "faon-ehv-ocp-apply" || result.action == "vcore-fivra-ocp-apply"
                              ? "ocp_inputs" : "loadline_inputs";
            out.data.emplace_back(key, object(form));
        }
        if (!out.error && result.w890McRow >= 0) {
            Fields form;
            for (const auto &edit : result.w890McEdits) form.emplace_back(edit.first, quote(edit.second));
            out.data.emplace_back("mc_row", number(result.w890McRow));
            out.data.emplace_back("mc_inputs", object(form));
        }
        if (!out.error && !result.panelTextEdits.empty()) {
            Fields form;
            for (const auto &edit : result.panelTextEdits) form.emplace_back(edit.control, quote(edit.value));
            out.data.emplace_back("panel_inputs", object(form));
        }
    } else if (c.name == "spd-decode") {
        std::vector<std::uint8_t> bytes; out.error = platform::readBoundedFile(c.path, bytes);
        out.data.push_back({"spd", spd(c.path, bytes, out.error)});
    } else if (c.name == "intel-clock-decode") {
        std::vector<std::uint8_t> bytes; out.error = platform::readBoundedFile(c.path,bytes,65536);
        IntelClockSnapshot snapshot;
        if (!out.error) { snapshot = parseIntelClockCapture(std::string(bytes.begin(),bytes.end())); out.error = snapshot.error; }
        out.data = {{"offline","true"},{"hardware_accessed","false"},{"path",quote(c.path)},
            {"detail",quote(snapshot.detail)},{"clock",intelClockJson(snapshot)}};
    } else if (c.name == "intel-memory-decode") {
        std::vector<std::uint8_t> bytes; out.error = platform::readBoundedFile(c.path,bytes,65536);
        IntelMemorySnapshot snapshot;
        if (!out.error) { snapshot = parseIntelMemoryCapture(std::string(bytes.begin(),bytes.end())); out.error = snapshot.error; }
        out.data = {{"offline","true"},{"hardware_accessed","false"},{"path",quote(c.path)},
            {"detail",quote(snapshot.detail)},{"memory",intelMemoryJson(snapshot)}};
    } else if (c.name == "amd-umc-decode" || c.name == "amd-umc-diff") {
        out = offlineUmc(c);
    } else if (c.name == "amd-pm-read" || c.name == "amd-pm-decode") {
        out = pmTable(c);
    } else {
        HardwareService service(factory());
        const int error = service.transaction([&](HardwareSession &s) { out = hardware(c, s); return out.error; }, int(c.timeout));
        if (error) out.error = error;
    }
    if (instance) out.data.emplace_back("requested_apob_instance", number(*instance));
    return out;
}
const char *help = R"HELP(octool-cli: Linux x86_64, no Qt or display server required
Usage: octool-cli COMMAND [OPTIONS]

  diagnose                         OS/CPU affinity/driver presence, no device open
  inventory                        BIOS, hwmon and bound-driver DDR4/DDR5 SPD
  spd-decode --file PATH            Decode a bounded offline SPD file
  board-panel-decode --file PATH    Replay W790, W890, WRX90E, TRX50, Z790, X870E or shared panel captures offline
      [--faon-ll TEXT] [--ehv-ll TEXT]  Override W790 second Apply inputs
      [--faon-ocp TEXT] [--ehv-ocp TEXT]  Override W790 FAON/EHV OCP inputs
      [--vcore-ocp TEXT] [--fivra-ocp TEXT]  Override W790 VCore/FIVRA OCP inputs
      [--panel-edit CONTROL=VALUE]  Override a control exposed by an editable panel (repeatable)
      [--pch-v082 TEXT] [--pch-v105 TEXT] [--vnn-main TEXT]  Override W790 voltage rail inputs
      [--read-tmc-grid]  Read TMC cells in the simulated EC grid after TR5 first Apply
      [--vcore0 TEXT] [--vcore1 TEXT]  Simulate a TR5 load-line edit starting from the capture
      [--vcore0-value TEXT] [--core0-offset TEXT] [--enable on|off]  Override TR5 first Apply inputs
      [--field CONTROL=TEXT]  Override a captured first Apply edit by its original Qt name (repeatable)
  amd-topology-decode --file PATH [--apob-instance ID] [--descriptor-hob HOB_LIST]
    Decode a raw APOB record or select one record from a reference-layout container.
    Instance IDs are raw unsigned 32-bit values in decimal or hexadecimal.
    Complete descriptor HOB lists also report the first core-status and descriptor GUID matches.
  amd-core-status-decode (--file HOB | --hob-list LIST) [--pm-version 0x620105|0x620205 [--pm-file PATH [--pm-row 0..17 | --pm-target-row 0..11]]]
    Decode an exact 528-byte Granite reference core-status GUID HOB offline.
    Display stored fuse/runtime masks and three-state core bits. Optionally
    project reference PM storage slots from the presence mask and supplied version.
    Complete HOB lists include both GUID lookup traces and their selected records.
  cpu --cpu N                      CPU identity
  register-read --space msr --cpu N --address A
  register-read --space mmio --address A --width 1|2|4|8
  register-read --space pci --address A --width 1|2|4 --bus B --device D --function F
  register-write [same target options] --value V --apply
  amd-pm-native-read --cpu N [--bclk-mhz MHz] [--map-ccd]  Native PM capture (default Shimada)
    --platform granite-ridge      1Ah/44h, SMU 98.84.0; 620105/620205 only; --map-ccd requires 620205
  amd-pstates --cpu N               Family 17h/19h/1Ah P0..P7 definitions (read only)
  intel-read --cpu N                RAPL, HWP, temperatures, package events and non-turbo ratio
  intel-set --cpu N --field F --value V --apply
  intel-oc-read --cpu N --domain core|cache
  intel-vf-read --cpu N --domain core|cache [--point 1..15 [--for-edit]]
  intel-vf-set --cpu N --domain core|cache --point 1..15 --value MV --apply
  intel-turbo-read --cpu N --core-type p|e
  intel-memory-read --cpu N --controller 0|1 --channel 0|1
  intel-memory-decode --file SNAPSHOT   Decode the shared GUI/CLI snapshot offline
  intel-clock-read --cpu N             Reported BCLK and last MRC request; not current memory speed
  intel-clock-decode --file SNAPSHOT   Decode the shared GUI/CLI clock snapshot offline
  intel-tvb-read --cpu N
  intel-tvb-table --cpu N [--active-cores 1..8]   Read thresholds; omit selection to scan all 8 candidates
  intel-tvb-table --cpu N --active-cores 1..8 --for-edit   Read one entry and editing context
  intel-tvb-table-set --cpu N --active-cores 1..8 --field temperature-a|down-bins-a|temperature-b|down-bins-b --value N --apply
      Temperatures: 0..100 C; down bins: 0..10. Preserve other fields and verify the complete entry.
  intel-tvb-set --cpu N --field ratio-clipping|voltage-optimization|ring-down-bin --value 0|1 --apply
    Ring DownBin: 1 enables automatic ring ratio reduction; 0 disables it. Shared B7 processor configuration.
  intel-limits-read --cpu N
  intel-limits-clear --cpu N --reason all|prochot|thermal|residency|ratl|vr-thermal|vr-current|other|pl1|pl2|turbo|transition --apply
      Clear recorded history only; active limits remain in effect; 06_B7 only.
  intel-thermal-read --cpu N
  intel-thermal-set --cpu N --offset-degrees 0..63 --apply   TCC offset below TjMax; 06_B7/8F/CF
  intel-bclk-voltage-read --cpu N
  intel-iccmax-read --cpu N                             Alder Lake shared IA rail
  intel-iccmax-set --cpu N --amps A --apply              1..511.75 A, exact 0.25 A steps
  intel-bclk-voltage-set --cpu N --enabled 0|1 --apply   BCLK adaptive voltage, 06_B7 only
  intel-avx-read --cpu N
  intel-avx-set --cpu N --offset 0..31 --apply   AVX2 negative ratio offset, 06_B7 only
  intel-energy-read --cpu N
  intel-energy-set --cpu N --field efficient-turbo|race-to-halt --value 0|1 --apply
  intel-uncore-read --cpu N
  intel-uncore-set --cpu N --minimum-ratio MIN --maximum-ratio MAX --apply
  intel-turbo-set --cpu N --core-type p|e --group 0..7 --value RATIO --apply
  intel-turbo-set --cpu N --core-type p|e --group 0..7 --field active-cores --value COUNT --apply
  intel-oc-set --cpu N --domain core|cache --field offset-mv|max-ratio --value V --apply
  intel-oc-set --cpu N --domain core|cache --field target-mv --value INTEGER_MV --mode adaptive|override --apply
  amd-smu-probe --cpu N --profile shimada|phoenix|gpt|granite-ridge [PCI]
  amd-smu-read --cpu N --profile shimada|phoenix|gpt|granite-ridge --message 1|2|5 [PCI]
    Read-only SMU queries: 1|2 for all profiles; 5 (PM table version/size) for granite-ridge.
  amd-smu-send --cpu N --profile shimada|phoenix|gpt --message M --arg0 A [--arg1 A ... --arg5 A] [PCI] --apply
  amd-pbo-scalar-read --cpu N [--platform shimada|granite-ridge]
  amd-pbo-scalar-set --cpu N [--platform shimada|granite-ridge] --scalar 1..10 --expect-raw RAW --apply
    Granite SMU 98.84.0 also requires --expect-caps RAW from a fresh scalar read.
    Writes require PBO available/manual OC off; firmware clamping is reported as a readback mismatch.
  amd-pbo-capabilities --cpu N [--platform shimada|granite-ridge]
  amd-curve-shaper-read --cpu N --platform granite-ridge
    Read the 5x3 saved count-offset table on SMU 98.84.0 / 98.87.0 (writes strictly 98.84.0); no anchors or baseline.
  amd-curve-shaper-preview (--file PATH | --save-area PATH | --smu-local PATH) [--mp5-file PATH] [--host-config PATH]
    Preview counts from a Granite SMU 98.84.0 configuration (1428 bytes), save-area slot 5 or SMU-local image.
    For --smu-local, file byte zero is local address zero. Supply 0x13a58 bytes through 1 MiB for the callback gate.
    Optionally compare against a 60-byte MP5 receiver table.
    With --smu-local, --host-config compares the host upload prefix and all 15 baseline and saved counts.
    File contents alone cannot establish a common boot.
  amd-curve-shaper-set --cpu N --platform granite-ridge --tier 0..4 --counts LOW,MID,HIGH --expect-words W0,W1,W2,W3,W4 --expect-caps RAW --apply
    Each count and all 15 previous offsets must be -50..30. Compare all five words
    from a fresh read and the complete capability word. PBO available / manual OC off.
    Verify only the entire saved table; firmware resends all tiers. No retry or rollback.
  amd-oc-mode-set --cpu N [--platform shimada|granite-ridge] --enabled 0|1 --expect-caps RAW --apply
                                   Change mode explicitly; re-read the mode bit
  amd-oc-frequency-set --cpu N --scope all-cores --mhz N --expect-caps RAW --apply
  amd-oc-frequency-set --cpu N --scope core --ccd N --core N --mhz N --expect-caps RAW --apply
  amd-oc-frequency-set --cpu N --scope cores --ccd N --cores 0,2,7 --mhz N --expect-caps RAW --apply
    Shimada 1Ah/08h only. Manual OC must already be enabled for frequency commands.
    CCD 0..15/core 0..7 are firmware indices, not Linux CPU IDs or verified physical
    targets. MHz 1..1048575 is an encoding range, not an operating recommendation.
    Frequency has acknowledgement only, with no current-frequency readback.
    Mode changes do not send VID, frequency or scalar resets; disabling mode is
    not an assurance that all firmware settings have returned to defaults.
  amd-pbo-fmax-read --cpu N [--platform shimada|granite-ridge]
  amd-pbo-fmax-set --cpu N [--platform shimada|granite-ridge] --mhz N --expect-mhz PREVIOUS --expect-caps RAW --apply
                                   Stored ceiling readback; operating clocks not measured
                                   Shimada SMU 115.46.0 / Granite Ridge SMU 98.84.0 (read-only 98.87.0)
  amd-pbo-limit-set --cpu N [--platform shimada|granite-ridge] --limit ppt|tdc|edc|temperature --value N --expect-caps RAW --apply
                                   One shared limit; firmware acknowledgement only
    Shimada 1Ah/08h or Granite Ridge SMU 98.84.0 at domain 0 / BDF 0 only.
    Read capabilities first: power limits
    must be available and manual OC disabled. PPT uses W, TDC/EDC use A; integer
    1..2000. Temperature uses integer 1..100 C. These are application input bounds,
    not operating recommendations. Current limit and actual effect are unverified.
  amd-ln2-read --cpu N                Read firmware LN2 state (0/1 only)
  amd-power-adjustment-read --cpu N   Read signed shared adjustment (SMU 115.46.0)
  amd-power-adjustment-set --cpu N --counts -10..5 --expect-raw U32 --expect-caps U32 --apply
                                     Compare and read back firmware counts; units unverified
  amd-core-performance-read --cpu N --firmware-index 0..127
                                    Read opaque performance word; no physical mapping
  amd-pbo-rails-encode --rail0-mv N --rail1-mv N
                                   Offline encoding preview; no hardware access
  amd-curve-read --cpu N --ccd N --core N
  amd-curve-all-set --cpu N [--platform shimada|granite-ridge] --margin N --expect-caps RAW --apply
    Shimada -50..50; Granite -50..30 counts on exact SMU 98.84.0. Acknowledgement only.
                                    All-core CO counts; firmware acknowledgement only
  amd-curve-read --cpu N --ccd N --cores 0,2,7
  amd-curve-set --cpu N --ccd N (--core N | --cores 0,2,7)
    --margin -50..50 --expect-raw RAW[,RAW...] --apply
    Shimada 1Ah/08h only; explicit firmware indices. Expected raw values follow
    ascending core order. CO counts, not mV. Recheck and readback per core;
    stop on first failure, report partial completion, no retry or rollback.
  amd-topology (--cpu N | --all-cpus) [--l3]
  amd-topology --all-cpus --apob FILE [--apob-instance 0] [--l3]
    Compare a reference APOB record/container with available OS CPUs via CPUID.
    Select instance 0 explicitly when the container has multiple instances.
    Model 44h SMT2 reference only; reports unmatched APICs/CPUs. Matching does
    not verify record origin, installed provider, physical targets or PM slots.
  amd-pm-read [--bclk-mhz N]        Read an already installed ryzen_smu driver
  amd-pm-layout-audit --version V --bytes N --fused-ccds N
  amd-granite-map --version 0x620105|0x620205 --presence-mask MASK --core-mask0 MASK --core-mask1 MASK --smt on|off
    Offline reference diagnostic using explicitly supplied masks. No hardware access;
    PM slots, sparse command indexes and OS CPU numbers are different coordinates.
                                   Offline core/CCD range and conflict diagnostic
  amd-pm-decode --file SNAPSHOT     Decode GUI/CLI PM JSON offline
  amd-pm-decode --file RAW --version V [--bclk-mhz N]  Decode a raw PM table
  amd-umc-read --cpu N --bank N --refresh-slot N [PCI]
  amd-umc-decode --file SNAPSHOT     Decode GUI/CLI JSON offline, no privileges
  amd-umc-diff --file BEFORE --compare AFTER   Compare the same bank/refresh slot

PCI: --bus N --device N --function N (domain 0; defaults 0:0.0).
Intel fields: pl1/pl2 (W), pl4 (W, 06_B7 only, >0; register-unit range applies),
  pl1-window/pl2-window (s), pl1-enable/pl2-enable,
  pl1-clamp/pl2-clamp (0 or 1), hwp-min/hwp-max/hwp-desired/hwp-epp (0..255).
  hwp-window-us (0 = automatic; integer 1..1270000000 us, rounds down) requires
  CPUID activity-window support and HWP desired = 0. RAPL/HWP changes check full
  register readback; these are configured hints, not measured performance.
  hwp-package-min/max/desired/epp and hwp-package-window-us use the same units
  and edit a shared physical-package hint. They require package-request support
  and enabled HWP. PECI overrides block the affected field; selection flags stay
  unchanged. Performance bounds use the selected CPU's capabilities. Other CPUs
  using package control may be affected; effective policy is not sampled atomically.
CPU commands require explicit --cpu; raw MMIO/PCI commands select their own target.
All hardware commands accept --timeout-ms 1..120000. PCI raw access is domain 0,
first 256 bytes only; all three BDF components and the access width are required.
Unsigned indices and raw register values accept decimal or 0x-prefixed hex.
Tuning --value uses decimal. Raw writes submit exactly once, without a readback;
they have no model/lock/bit-preservation checks and are intended for known registers.
Voltage target requires integer 1..2000 mV and an explicit mode; this is not a safe operating range.
Turbo --field defaults to ratio (integer 1..85); active-cores changes a single
intermediate threshold (1..255, strictly increasing). The final active threshold
and unused groups are protected; one field is written, all others are preserved.
Active-group ratios must not increase as core counts increase. This B7 profile
checks programmable capability, OC lock, stale values and full readback.
TVB values are 0 = disabled, 1 = enabled; the 06_B7 bare-metal profile preserves
other bits and verifies configuration readback. Temperature tables and actual
TVB activity are not measured or modified by these two configuration switches.
Results are JSON (optional --json); raw registers are exact hexadecimal strings.
Exit: 0 success, 2 invalid command/options, 3 failed operation or partial read.
Run diagnose first; choose a CPU from allowed_cpus. Device access may need sudo.
Firmware queries can write mailbox/index registers; settings require --apply.
amd-pm-read uses the installed driver's sysfs ABI and does not open a register
backend. amd-pm-native-read uses the OCTool backend, RSMU metadata/transfer and
bounded physical reads on 1Ah/08h (Shimada) by default.
--platform granite-ridge selects 1Ah/44h with PCI 1022:14d8 and SMU 98.84.0.
Only 0x620105/1828 and 0x620205/2452 are accepted; BCLK scaling is unavailable.
With --map-ccd, only 0x620205/2452 is accepted: its pinned two-target initializer
implies firmware IDs [0,1]. No presence query is sent. A one-slot table remains
ambiguous. These IDs are not associated with CPUID CCD IDs or OS core numbers.
Temperature and three residency-percent rows have static unit evidence.
Firmware must report an exact known version
and matching nonzero byte count. Transfer acceptance does not prove freshness;
metadata changes or read failures discard the buffer. No driver is auto-loaded.
For Shimada, --map-ccd requires SMU 115.46.0 and queries all 16 CCD targets
before and after capture. Present-mask order maps table slots to firmware IDs;
it does not establish active cores or OS CPU/APIC IDs. A changing mask, unknown
firmware or count mismatch discards the buffer. Imported captures do not certify
these mapping claims. A5 clock query payloads are not decoded as rail readback.
Eight exact Shimada and two exact Granite Ridge PM versions are supported; files do not identify physical
cores. PM captures have no checksum. BCLK is caller supplied, not measured here;
raw clock values remain separate from scaled values. Non-finite fields are null.
original_limits contains 24 original monitor values with unverified units and
physical targets; these are not PBO settings or measured W/A/C values.
PM JSON from either frontend can be imported by both; displayed fields are
recomputed from raw bytes. --version selects a raw binary file, not a JSON report.
CCD/core are firmware indices, not Linux CPU IDs; UMC values are raw encodings.
UMC offline commands accept regular JSON files up to 64 KiB, including partial
GUI snapshots. Missing fields stay null. Diff separates field and raw-only changes;
equal indices do not certify the same physical channel. No device is opened.
The shared core retains model/identity/lock checks. There are no automatic retries,
rollback, module loading, polkit dialogs or background service. Do not run another
tuning application concurrently; transaction locks are local to this process.
)HELP";
}
int run(const std::vector<std::string> &args, std::ostream &out, const BackendFactory &factory) {
    if (args.empty() || (args.size() == 1 && (args[0] == "--help" || args[0] == "help"))) { out << help << r8HelpAppendix(); return 0; }
    if (args.size() == 1 && args[0] == "--version") { out << OCTOOL_VERSION << '\n'; return 0; }
    if (isR8Command(args[0])) return runR8Command(args, out, factory);
    Result result; std::string detail; int code = 0;
    try {
        const auto command = parse(args); result = execute(command, factory);
        if (result.error) { code = 3; detail = std::strerror(-result.error); }
    } catch (const std::invalid_argument &error) {
        result.error = -EINVAL; detail = error.what(); code = 2;
    } catch (const std::exception &error) {
        result.error = -EIO; detail = error.what(); code = 3;
    }
    out << object({{"schema_version", "1"}, {"command", quote(args[0])}, {"ok", boolean(code == 0)},
        {"error", number(result.error)}, {"error_message", quote(detail)}, {"data", object(result.data)}}) << '\n';
    if (!out) return 3;
    return code;
}
} }
