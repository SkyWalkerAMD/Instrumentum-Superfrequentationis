// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace octool { namespace core {
namespace capture_json { struct Json; }
struct BoardPanelResult;

enum class MenuEdition { LinuxElf, WindowsPe };
enum class OriginalMenuAction { IntelWBoard, AmdBoard, IntelZBoard, MemoryTimings,
                                IntelControls, RawVrm, AmdMonitor, VermeerPm };
enum class MenuInvocation { FromMenu, IndependentSlot };
enum class MenuAdmission { Unobserved, Rejected, Accepted };
enum class MenuAvailability { Unobserved, StartupRejected, Unattached, Hidden, Reachable };
enum class MenuBoundary { NotInvoked, MissingObservation, Unsupported, WindowsShown,
                          Constructor, Branch, Unresolved };

// An absent observation is different from a captured false, zero or empty value.
template<class T> struct MenuObservation {
    bool present = false;
    T value{};
    MenuObservation() = default;
    MenuObservation(const T &v) : present(true), value(v) {}
};

struct MenuBaseboard { std::string manufacturer, product; };
// The two index bytes come from offsets 4 and 5 of the first ordinary Type 2 record.
// strings contains the record's individual byte strings, in their original order.
MenuBaseboard decodeMenuBaseboard(MenuEdition edition, std::uint8_t manufacturerIndex,
                                  std::uint8_t productIndex, const std::vector<std::string> &strings);

struct MenuRouteCapture {
    MenuEdition edition;
    std::uint16_t pciVendor;
    MenuObservation<MenuBaseboard> baseboard;
    bool fromType2 = false;
    MenuObservation<std::uint16_t> pciDevice;
    MenuObservation<std::uint32_t> vrmCode, topologySpanBytes;
    MenuObservation<std::int32_t> coreCount;
    MenuObservation<bool> nvl, gnr, arl, rkl, hedtFound;
    MenuObservation<bool> linuxTr5Found, linuxShimada;
    MenuObservation<bool> windowsAdmissionBlock, windowsAdmissionNvl, windowsTr5Flag, windowsExtraBoard;
    MenuRouteCapture(MenuEdition edition, std::uint16_t vendor) : edition(edition), pciVendor(vendor) {}
};

struct MenuWindow {
    std::string panel, title;
    int member38 = -1;
    explicit MenuWindow(const std::string &panel, const std::string &title = {}, int member = -1)
        : panel(panel), title(title), member38(member) {}
};

struct OriginalMenuResult {
    MenuAdmission admission = MenuAdmission::Unobserved;
    std::string admissionReason;
    std::vector<std::string> admissionReads;
    MenuAvailability availability = MenuAvailability::Unobserved;
    MenuBoundary boundary = MenuBoundary::NotInvoked;
    std::string detail;
    std::vector<MenuWindow> windows;
    std::vector<std::string> railLabels;
};

OriginalMenuResult routeOriginalMenu(const MenuRouteCapture &capture, OriginalMenuAction action,
                                     MenuInvocation invocation = MenuInvocation::FromMenu);
void decodeR7GlobalRoute(const capture_json::Json &inputs, BoardPanelResult &result,
                         const std::map<std::string, std::string> *overrides = nullptr);
} }
