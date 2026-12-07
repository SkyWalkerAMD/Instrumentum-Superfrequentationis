// SPDX-License-Identifier: GPL-2.0-only
#include "tr5_first_enable.h"
#include "tr5_first_apply.h"

namespace octool { namespace core {
void applyTr5FirstEnable(Tr5FirstApplyBus &bus, bool checked) {
    // tr5_mb2::on_pushButton_clicked, 0x9ceef0..0x9cef4b. Both branches
    // perform all four reads. Only the old 5c and 5d values feed the writes.
    const auto old5c = bus.read(2, 0x5c);
    bus.read(2, 0x58);
    const auto old5d = bus.read(2, 0x5d);
    bus.read(2, 0x59);
    if (checked) {
        bus.write(2, 0x58, 2);
        bus.write(2, 0x5c, static_cast<std::uint8_t>(old5c & 0xfd));
    }
    bus.write(2, 0x59, 8);
    bus.write(2, 0x5d, static_cast<std::uint8_t>(checked ? old5d | 8 : old5d & 0xf7));
}
} }
