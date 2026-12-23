// Decomp.java -- decompile the functions that contain the given addresses.
// Read-only: nothing in the program is changed.
//
// Use:  analyzeHeadless <proj> <name> -process empires.exe -noanalysis -readOnly \
//         -scriptPath tools/ghidra -postScript Decomp.java 0x41f900 0x511b00 ...
import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;

public class Decomp extends GhidraScript {
    @Override
    public void run() throws Exception {
        DecompInterface d = new DecompInterface();
        d.openProgram(currentProgram);
        for (String s : getScriptArgs()) {
            long va = Long.parseLong(s.replace("0x", ""), 16);
            Address a = currentProgram.getAddressFactory().getDefaultAddressSpace().getAddress(va);
            Function f = currentProgram.getFunctionManager().getFunctionContaining(a);
            if (f == null) { println("NOFUNC " + s); continue; }
            println("=== " + s + " fn=" + f.getName() + " entry=" + f.getEntryPoint() + " ===");
            DecompileResults r = d.decompileFunction(f, 240, monitor);
            String c = r.getDecompiledFunction() == null ? "" : r.getDecompiledFunction().getC();
            println(c.isEmpty() ? ("EMPTY " + r.getErrorMessage()) : c);
        }
    }
}
