// Decode fixed R7 firmware instruction starts without following control flow.
// @category OCTool
import ghidra.app.script.GhidraScript;
import ghidra.app.util.PseudoDisassembler;
import ghidra.framework.Application;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Instruction;
import java.util.HexFormat;

public class R7FirmwareSites extends GhidraScript {
    public void run() throws Exception {
        String[] args = getScriptArgs();
        String digest = currentProgram.getExecutableSHA256();
        String language = currentProgram.getLanguageID().toString();
        if (args.length < 3 || !digest.equalsIgnoreCase(args[0]) || !language.equals(args[1])) {
            throw new IllegalArgumentException("Unexpected input image or language");
        }
        println("R7-IMAGE " + Application.getApplicationVersion() + " " + language + " " + digest);
        PseudoDisassembler decoder = new PseudoDisassembler(currentProgram);
        for (int index = 2; index < args.length; index++) {
            long offset = Long.parseUnsignedLong(args[index], 16);
            Address pc = currentProgram.getAddressFactory().getDefaultAddressSpace().getAddress(offset);
            Instruction ins = decoder.disassemble(pc);
            if (ins == null || ins.getLength() == 0) {
                throw new IllegalStateException("No instruction at " + pc);
            }
            println(String.format("R7-INS %x %s %s", offset, HexFormat.of().formatHex(ins.getBytes()), ins));
        }
        println("R7-END " + (args.length - 2));
    }
}
