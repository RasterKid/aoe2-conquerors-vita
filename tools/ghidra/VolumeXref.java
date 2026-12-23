// VolumeXref.java -- read-only query for the "Music Volume" / "Sound Volume"
// option path of this port.
//
// Use:  analyzeHeadless <proj> <name> -process empires.exe -noanalysis -readOnly \
//         -scriptPath tools/ghidra -postScript VolumeXref.java
//
// Prints:
//   1. every defined string that contains "Music Volume" or "Sound Volume",
//      the references to it, and the DECOMPILED function holding each
//      reference (that function is the one that reads the volume);
//   2. every call site of FUN_004254d0 (the DWORD option getter that wraps
//      RegQueryValueExA), with its enclosing function -- so the option names
//      seen in boot_progress can be matched to a routine.
// It changes nothing in the program: no rename, no comment, no bookmark.
import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;

import java.util.HashSet;
import java.util.Set;

public class VolumeXref extends GhidraScript {

    static final String[] WANT = { "Music Volume", "Sound Volume" };

    private void dump(DecompInterface d, Function f, Set<Long> seen) throws Exception {
        if (f == null) return;
        long key = f.getEntryPoint().getOffset();
        if (!seen.add(key)) return;
        println("---- function " + f.getName() + " @" + f.getEntryPoint() + " ----");
        DecompileResults res = d.decompileFunction(f, 240, monitor);
        String c = res.getDecompiledFunction() == null ? "" : res.getDecompiledFunction().getC();
        println(c.isEmpty() ? ("EMPTY " + res.getErrorMessage()) : c);
    }

    @Override
    public void run() throws Exception {
        DecompInterface d = new DecompInterface();
        d.openProgram(currentProgram);
        Listing lst = currentProgram.getListing();
        FunctionManager fm = currentProgram.getFunctionManager();
        Set<Long> seen = new HashSet<>();

        // 1. the volume option strings and their readers
        int hits = 0;
        for (Data dd : lst.getDefinedData(true)) {
            if (dd == null || !dd.hasStringValue()) continue;
            Object v = dd.getValue();
            if (v == null) continue;
            String s = v.toString();
            boolean want = false;
            for (String k : WANT) if (s.contains(k)) want = true;
            if (!want) continue;
            ++hits;
            println("STR " + dd.getAddress() + " = \"" + s + "\"");
            for (Reference r : getReferencesTo(dd.getAddress())) {
                Address from = r.getFromAddress();
                Function f = fm.getFunctionContaining(from);
                println("  ref " + from + " in "
                        + (f == null ? "-" : (f.getName() + " @" + f.getEntryPoint())));
                dump(d, f, seen);
            }
        }
        if (hits == 0) println("NO STRING FOUND");

        // 2. callers of the option getter
        Address getter = currentProgram.getAddressFactory().getDefaultAddressSpace()
                .getAddress(0x004254d0L);
        println("# callers of FUN_004254d0");
        for (Reference r : getReferencesTo(getter)) {
            if (!r.getReferenceType().isCall()) continue;
            Function f = fm.getFunctionContaining(r.getFromAddress());
            println("CALL " + r.getFromAddress() + " from "
                    + (f == null ? "-" : (f.getName() + " @" + f.getEntryPoint())));
        }
    }
}
