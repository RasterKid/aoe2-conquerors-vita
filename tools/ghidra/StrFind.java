// StrFind.java -- read-only: list defined strings matching a regex, with the
// first code references to each one. Nothing in the program is changed.
//
// Use:  analyzeHeadless <proj> <name> -process empires.exe -noanalysis -readOnly \
//         -scriptPath tools/ghidra -postScript StrFind.java '<regex>' [<regex> ...]
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Data;
import ghidra.program.model.listing.DataIterator;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionManager;
import ghidra.program.model.symbol.Reference;

import java.util.regex.Pattern;

public class StrFind extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] pats = getScriptArgs();
        Pattern[] ps = new Pattern[pats.length];
        for (int i = 0; i < pats.length; ++i)
            ps[i] = Pattern.compile(pats[i], Pattern.CASE_INSENSITIVE);
        FunctionManager fm = currentProgram.getFunctionManager();
        DataIterator di = currentProgram.getListing().getDefinedData(true);
        int n = 0;
        while (di.hasNext() && n < 2000) {
            Data d = di.next();
            if (d == null || !d.hasStringValue()) continue;
            Object v = d.getValue();
            if (v == null) continue;
            String s = v.toString();
            if (s.length() < 3) continue;
            boolean hit = false;
            for (Pattern p : ps) if (p.matcher(s).find()) { hit = true; break; }
            if (!hit) continue;
            ++n;
            String shown = s.length() > 80 ? s.substring(0, 80) : s;
            println("str " + d.getAddress() + "  " + shown);
            Reference[] refs = getReferencesTo(d.getAddress());
            int c = 0;
            for (Reference r : refs) {
                if (c++ >= 4) break;
                Address from = r.getFromAddress();
                Function f = fm.getFunctionContaining(from);
                println("    <- " + from + "  " +
                        (f == null ? "-" : (f.getName() + " @" + f.getEntryPoint())));
            }
        }
        println("StrFind done, " + n + " string(s)");
    }
}
