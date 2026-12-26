#!/usr/bin/env python3
"""Build a byte-identical static view of the original TR5 and RW ECRAM instruction ranges."""
import argparse
import json
from pathlib import Path
import runpy


FUNCTIONS = {
    'tr5_mb2_refresh': (0x9cd670, 0xbe9),
    'tr5_mb2_first_apply': (0x9ce3e0, 0x12e9),
    'main_open_rw_ecram': (0x8e6ee0, 0x61),
    'rw_ecram_constructor': (0x698460, 0x1e1),
    'rw_ecram_refreshit': (0x698c20, 0x107a),
    'ui_rw_ecram_setup': (0x697be0, 0x87d),
    'ui_rw_ecram_retranslate': (0x697970, 0x262),
    'ec_wait_input_clear': (0xa7d8b0, 0x35),
    'ec_current_bank_read': (0xa7d8f0, 0x65),
    'ec_current_bank_write': (0xa7da00, 0x4f),
    'ec_banked_read_wrapper': (0x4b2920, 0x19),
    'ec_banked_write_wrapper': (0x4b2950, 0x20),
    'get_hex_byte_from_int': (0x36fdd0, 0x55b),
}


def build(elf):
    view = runpy.run_path(str(Path(__file__).with_name('rea-tr5-panel-view.py')))
    view['FUNCTIONS'].clear()
    view['FUNCTIONS'].update(FUNCTIONS)
    view['DATA'].clear()
    return view['build'](elf)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--elf', type=Path, required=True)
    parser.add_argument('--view', type=Path, required=True)
    parser.add_argument('--manifest', type=Path, required=True)
    args = parser.parse_args()
    data, manifest = build(args.elf)
    args.view.write_bytes(data)
    args.manifest.write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')
