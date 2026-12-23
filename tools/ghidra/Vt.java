// Vt.java -- read-only: print a vtable (array of pointers) with the function
// name and entry point of each slot, so a class's draw method can be found.
//
// Use:  analyzeHeadless <proj> <name> -process empires.exe -noanalysis -readOnly \
//         -scriptPath tools/ghidra -postScript Vt.java 0x54f7b0 [0x...]
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionManager;

public class Vt extends GhidraScript {
    @Override
    public void run() throws Exception {
        FunctionManager fm = currentProgram.getFunctionManager();
        for (String s : getScriptArgs()) {
            long va = Long.parseLong(s.replace("0x", ""), 16);
            Address a = currentProgram.getAddressFactory().getDefaultAddressSpace().getAddress(va);
            println("=== vtable " + s + " ===");
            for (int i = 0; i < 24; ++i) {
                Address e = a.add((long) i * 4);
                long v;
                try { v = getInt(e) & 0xFFFFFFFFL; } catch (Exception ex) { println("  +" + i + " unreadable"); break; }
                if (v == 0) { println("  +" + (i * 4) + " 0"); continue; }
                Address t = currentProgram.getAddressFactory().getDefaultAddressSpace().getAddress(v);
                Function f = fm.getFunctionContaining(t);
                println(String.format("  +%02x  0x%08x  %s  entry=%s", i * 4, v,
                        f == null ? "-" : f.getName(), f == null ? "-" : f.getEntryPoint().toString()));
            }
        }
        println("Vt done");
    }
}
