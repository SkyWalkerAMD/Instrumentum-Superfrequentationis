// Check WRX90E BIOS 1405 MBEC instruction anchors with Ghidra's 8051 SLEIGH decoder.
// @category OCTool
import ghidra.app.script.GhidraScript;
import ghidra.app.util.PseudoDisassembler;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Instruction;
import java.util.HexFormat;

public class Wrx90MbecTmc extends GhidraScript {
    public void run() throws Exception {
        String expected = "d060c7323472e33b0d40c73a565ad00cad046acefa2ad310ff3b55c9714af44f";
        if (!expected.equalsIgnoreCase(currentProgram.getExecutableSHA256()) ||
            !"8051:BE:16:default".equals(currentProgram.getLanguageID().toString())) {
            throw new IllegalArgumentException("Expected the unmodified MBEC common-code view and the 8051 language");
        }
        int[] addresses = {0x814a, 0x816a, 0xc5b1, 0xc5c1, 0xc5f5, 0xc038, 0xd900,
            0x8942, 0x8946, 0x894c, 0x8969, 0x8988, 0x89c6, 0x89dd, 0xa776, 0xa790,
            0xa7a5, 0xa7ad, 0x2037, 0x2078, 0x20a7, 0x20c3, 0x20d7, 0x20e4, 0x20fb};
        PseudoDisassembler decoder = new PseudoDisassembler(currentProgram);
        for (int offset : addresses) {
            Address pc = currentProgram.getAddressFactory().getDefaultAddressSpace().getAddress(offset);
            Instruction ins = decoder.disassemble(pc);
            if (ins == null) {
                throw new IllegalStateException("No instruction at " + pc);
            }
            println(String.format("MBEC %04x %s %s", offset,
                HexFormat.of().formatHex(ins.getBytes()), ins));
        }
    }
}
