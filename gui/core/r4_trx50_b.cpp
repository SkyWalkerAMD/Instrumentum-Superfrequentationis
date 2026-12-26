// SPDX-License-Identifier: GPL-2.0-only
#include "r4_trx50_b.h"
#include "bounded_json.h"
#include "tr5_first_apply.h"
#include "tr5_full_refresh.h"

namespace octool { namespace core {
void appendTr5LoadlinePanelRefresh(const capture_json::Json &inputs, Tr5LoadlineSimulation &loadlines,
                                   BoardPanelResult &result) {
    const auto &full = inputs.at("full_refresh");
    capture_json::check(full.kind == capture_json::Json::Object, "Expected TR5 full_refresh inputs");
    // A load-line capture binds the probe and both devices before the edit. Supplying
    // another set here could overwrite a successful write or change the routed pair.
    capture_json::check(!full.has("devices") && !full.has("probe_status"),
                        "Supply load-line devices and probe_status once, at the top of inputs");
    auto bus = makeTr5RefreshBus(inputs);
    capture_json::check(bus.waitBeforeNotice < 0, "The load-line button has no first-Apply Enable read");
    result.tmcState = bus.tmcState();
    // tr5_mb2::on_pushButton_2_clicked calls refresh at 0x9cf914 after its modal dialog.
    appendTr5FullRefresh(inputs, bus, loadlines, result);
}
} }
