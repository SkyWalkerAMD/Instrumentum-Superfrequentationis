#!/usr/bin/env python3
"""Build the shared byte-preserving R4 disassembly view of the pinned Linux OCTool."""
import argparse
import json
from pathlib import Path
import runpy


# Original virtual addresses and symbol sizes from the 1.5.06 ELF symbol table.
FUNCTIONS = {
    "read_mmio": (0x36ef70, 0xe4),
    "is_device_ecsmb": (0x3a3cb0, 0x96),
    "set_cg_fd1_stepsize": (0x3a50a0, 0x59),
    "rd_cg_bclk_fd0": (0x3a51e0, 0xc8),
    "rd_cg_bclk_fd1": (0x3a52b0, 0xc8),
    "vrm1929_setaddress": (0x3acd00, 0xc),
    "vrm1528_rd_ocp1": (0x3b86c0, 0x45),
    "vrm1528_rd_ocp2": (0x3b8710, 0x48),
    "vrm1528_wr_ocp1": (0x3b8760, 0x65),
    "vrm1528_wr_ocp2": (0x3b87d0, 0x68),
    "vrm1929_return_gamer_values_both": (0x3d4070, 0xa9a),
    "intel_memtime_timings_adl": (0x8aa9e0, 0x61de),
    "tr5_mb_clock_button": (0x9c6140, 0x278),
    "tr5_mb2_refresh": (0x9cd670, 0xbe9),
    "tr5_mb2_constructor": (0x9ce260, 0x17d),
    "tr5_mb2_first_apply": (0x9ce3e0, 0x12e9),
    "tr5_mb2_second_apply": (0x9cf6d0, 0x38b),
    "w790_mb_refresh": (0xa2c390, 0x949),
    "w790_mb_first_apply": (0xa2d180, 0x8f2),
    "w790_mb_second_apply": (0xa2da80, 0x81a),
    "w890_mb_constructor": (0xa3ea90, 0x26d),
    "w890_vrm_module_refresh": (0xa479d0, 0x121b),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--view", type=Path, required=True)
    parser.add_argument("--manifest", type=Path, required=True)
    parser.add_argument("--adl-times", action="store_true",
                        help="Include the distinct ADL Times mailbox path and export its interior instruction anchors.")
    parser.add_argument("--check-evidence", type=Path,
                        help="Verify the archived REA byte windows against the reconstructed view.")
    args = parser.parse_args()
    builder = runpy.run_path(str(Path(__file__).with_name("rea-tr5-panel-view.py")))
    builder["FUNCTIONS"].clear()
    builder["FUNCTIONS"].update(FUNCTIONS)
    instructions = {}
    if args.adl_times:
        builder["FUNCTIONS"].update({
            "intel_adl_memtime_getval_frommem2": (0x23b000, 0xda),
            "intel_adl_memtime_timings_adl3": (0x3043b0, 0x369e),
        })
        instructions = {
            # 0x23b09f is the common exit on ready or poll exhaustion. Its first
            # instruction subtracts the bit indices to form the extraction width.
            "adl_mailbox_poll": 0x23b080, "adl_mailbox_poll_limit": 0x23b09f,
            "adl_tcl_read": 0x30467c, "adl_trcd_read": 0x304762,
            "adl_trp_read": 0x304838, "adl_tras_read": 0x30490e,
        }
        for name, address in instructions.items():
            builder["FUNCTIONS"]["anchor_" + name] = (address, 1)
    builder["DATA"].clear()
    image, manifest = builder["build"](args.elf)
    if instructions:
        manifest["interior_instruction_exports"] = {
            "anchor_" + name: hex(address) for name, address in instructions.items()
        }
    args.view.write_bytes(image)
    args.manifest.write_bytes((json.dumps(manifest, indent=2) + "\n").encode("utf-8"))
    if args.check_evidence:
        evidence = json.loads(args.check_evidence.read_text(encoding="utf-8"))
        if evidence["view"] != manifest or not evidence["anchors"]:
            raise ValueError("The REA report refers to a different or empty view")
        for anchor in evidence["anchors"]:
            address, expected = int(anchor["elf_rva"], 16), bytes.fromhex(anchor["bytes"])
            for section in manifest["sections"]:
                delta = address - int(section["original_va"], 16)
                if 0 <= delta and delta + len(expected) <= section["bytes"]:
                    at = int(section["view_file_offset"], 16) + delta
                    if not expected or image[at:at + len(expected)] != expected:
                        raise ValueError("REA bytes differ at " + hex(address))
                    break
            else:
                raise ValueError("REA bytes outside the pinned ELF ranges at " + hex(address))
    print(manifest["view_sha256"])


if __name__ == "__main__":
    main()
