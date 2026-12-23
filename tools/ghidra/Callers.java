// Callers.java -- read-only: list the call sites of the given functions, with
// the enclosing function of each call site.
//
// Use:  analyzeHeadless <proj> <name> -process empires.exe -noanalysis -readOnly \
//         -scriptPath tools/ghidra -postScript Callers.java 0x4f3ab0 [0x...]
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionManager;
import ghidra.program.model.symbol.Reference;

public class Callers extends GhidraScript {
    @Override
    public void run() throws Exception {
        FunctionManager fm = currentProgram.getFunctionManager();
        for (String s : getScriptArgs()) {
            long va = Long.parseLong(s.replace("0x", ""), 16);
            Address a = currentProgram.getAddressFactory().getDefaultAddressSpace().getAddress(va);
            println("=== callers of " + s + " ===");
            for (Reference r : getReferencesTo(a)) {
                Address from = r.getFromAddress();
                Function f = fm.getFunctionContaining(from);
                println("  " + from + "  in " +
                        (f == null ? "-" : (f.getName() + " @" + f.getEntryPoint())));
            }
        }
        println("Callers done");
    }
}
