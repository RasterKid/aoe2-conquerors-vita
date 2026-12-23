// AoeProbe.java -- read-only Ghidra query for the Age of Empires port.
//
// Use:  analyzeHeadless <proj> <name> -process <program> -noanalysis -readOnly \
//         -scriptPath tools/ghidra -postScript AoeProbe.java <out.txt>
//
// Prints, for a fixed list of APIs that matter to this port (MCI, video,
// cursor, GDI text), each import with the first call sites found, and then
// every defined string that mentions the media files these shims stand in for.
// It changes nothing in the program: no rename, no comment, no bookmark.
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Data;
import ghidra.program.model.listing.DataIterator;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionManager;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.listing.Listing;
import ghidra.program.model.symbol.Reference;
import ghidra.program.model.symbol.Symbol;
import ghidra.program.model.symbol.SymbolIterator;
import ghidra.program.model.symbol.SymbolTable;

import java.io.BufferedWriter;
import java.io.FileWriter;
import java.io.PrintWriter;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.TreeMap;

public class AoeProbe extends GhidraScript {

    static final String[] WANT = {
        "mciSendCommandA", "mciSendStringA", "midiOutOpen", "midiOutShortMsg",
        "MCIWndCreateA", "ICInfo", "ICDecompress", "ICOpen",
        "LoadCursorA", "SetCursor", "ShowCursor", "SetCursorPos", "GetCursorPos",
        "TextOutA", "ExtTextOutA", "DrawTextA", "CreateFontA",
        "CreateFontIndirectA", "GetTextMetricsA", "SetTextColor",
        "CreatePalette", "SetPaletteEntries", "AnimatePalette"
    };

    static final String[] KWS = {
        "interfac", "copperplate", "coprg", "sequencer", "cdaudio", "music",
        ".mid", "mciwnd", "cursor", "fonts", "system\\fonts", "aoe\\sound"
    };

    private boolean wanted(String n) {
        for (String k : WANT) if (n.equalsIgnoreCase(k)) return true;
        return false;
    }

    @Override
    public void run() throws Exception {
        final String out = getScriptArgs().length > 0 ? getScriptArgs()[0] : "/tmp/aoe_probe.txt";
        PrintWriter w = new PrintWriter(new BufferedWriter(new FileWriter(out)));
        w.println("# program: " + currentProgram.getName() + "  imagebase="
                  + currentProgram.getImageBase());

        SymbolTable st = currentProgram.getSymbolTable();
        FunctionManager fm = currentProgram.getFunctionManager();
        Listing lst = currentProgram.getListing();

        Map<String, List<String>> hits = new TreeMap<>();
        SymbolIterator it = st.getAllSymbols(true);
        while (it.hasNext()) {
            Symbol s = it.next();
            if (!s.isExternal()) continue;
            final String n = s.getName();
            if (!wanted(n)) continue;
            final String key = (s.getParentNamespace() == null ? "?"
                                : s.getParentNamespace().getName()) + "!" + n;
            List<String> lines = hits.get(key);
            if (lines == null) { lines = new ArrayList<>(); hits.put(key, lines); }
            Reference[] refs = getReferencesTo(s.getAddress());
            lines.add("  refs=" + refs.length);
            int c = 0;
            for (Reference r : refs) {
                if (c++ >= 10) break;
                Address from = r.getFromAddress();
                String ins = "-";
                Instruction i = lst.getInstructionAt(from);
                if (i != null) ins = i.toString();
                Function f = fm.getFunctionContaining(from);
                lines.add(String.format("   %s  %-40s %s", from, ins,
                          f == null ? "-" : (f.getName() + " @" + f.getEntryPoint())));
            }
        }
        for (Map.Entry<String, List<String>> e : hits.entrySet()) {
            w.println("== " + e.getKey());
            for (String l : e.getValue()) w.println(l);
        }

        w.println("# strings");
        DataIterator di = lst.getDefinedData(true);
        int nstr = 0;
        while (di.hasNext() && nstr < 400) {
            Data d = di.next();
            if (d == null || !d.hasStringValue()) continue;
            Object v = d.getValue();
            if (v == null) continue;
            String s = v.toString();
            if (s.length() < 4) continue;
            final String low = s.toLowerCase();
            boolean hit = false;
            for (String k : KWS) if (low.contains(k)) { hit = true; break; }
            if (!hit) continue;
            ++nstr;
            w.println("str " + d.getAddress() + " "
                      + (s.length() > 90 ? s.substring(0, 90) : s));
        }
        w.flush();
        w.close();
        println("AoeProbe wrote " + out);
    }
}
