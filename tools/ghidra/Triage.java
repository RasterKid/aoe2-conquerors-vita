// Ghidra headless triage for the D2Vita / Age of Empires port.
//
// Use:  analyzeHeadless <proj> <name> -process empires.exe -noanalysis \
//         -scriptPath <dir> -postScript Triage.java <outDir>
//
// What it does, in this order:
//   1. Walks every function once. For each, collects what it touches: external
//      API names (imports) and string literals (data refs with a String value).
//   2. Scores a function against 3 known-bad-area keyword groups. A function
//      that matches no keyword but has many callers lands in group 04.
//   3. Puts the function in a group: a Function Tag, plus a Bookmark with the
//      group name as category. Comments are prefixed "TRIAGE:".
//   4. Writes <outDir>/ghidra_triage.csv and ghidra_triage.md, sorted by score.
//
// Safety / idempotency:
//   - It never renames a function, an argument or a label. User renames survive.
//   - A bookmark is written once per (address, category): re-running updates it.
//   - The pre-comment is replaced, not appended twice (marker "TRIAGE:").
//   - Tags are created only if missing. It is safe to run many times.
//   - Everything written is additive metadata: delete the tags/bookmarks or run
//     with "-Dclear" (arg 2) to remove the marks this script added.
//
//@category D2Vita
//@keybinding
//@menupath
//@toolbar

import java.io.PrintWriter;
import java.util.*;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import ghidra.util.task.ConsoleTaskMonitor;

public class Triage extends GhidraScript {

    // Group names double as bookmark categories and function tag names, so the
    // order of this array is the display order in Ghidra's trees.
    static final String G1 = "01_Display_Palette_Cursor";
    static final String G2 = "02_File_AVI_Handling";
    static final String G3 = "03_Timer_Dispatch_Loop";
    static final String G4 = "04_Unclassified_High_XREF";

    // Keyword -> weight. Match is case-insensitive, on API names and strings.
    static final Map<String, Integer> KW1 = new LinkedHashMap<>();
    static final Map<String, Integer> KW2 = new LinkedHashMap<>();
    static final Map<String, Integer> KW3 = new LinkedHashMap<>();
    static {
        // Display: DirectDraw, palette, surface, cursor/crosshair, present.
        KW1.put("SetEntries", 10);   KW1.put("GetEntries", 8);
        KW1.put("SetPalette", 10);   KW1.put("CreatePalette", 10);
        KW1.put("RealizePalette", 8);KW1.put("SetSystemPaletteUse", 8);
        KW1.put("GetSystemPaletteEntries", 8);
        KW1.put("DirectDrawCreate", 12); KW1.put("CreateSurface", 10);
        KW1.put("SetDisplayMode", 8);    KW1.put("SetCooperativeLevel", 6);
        KW1.put("SetColorKey", 5);       KW1.put("Blt", 4);
        KW1.put("BltFast", 4);           KW1.put("Flip", 5);
        KW1.put("Lock", 3);              KW1.put("Unlock", 3);
        KW1.put("GetDC", 4);             KW1.put("ReleaseDC", 3);
        KW1.put("GetCursorPos", 6);      KW1.put("SetCursorPos", 6);
        KW1.put("LoadCursor", 6);        KW1.put("SetCursor", 8);
        KW1.put("ShowCursor", 6);        KW1.put("GetCursor", 5);
        KW1.put("DestroyCursor", 4);     KW1.put("cursor", 3);
        KW1.put("crosshair", 6);         KW1.put("palette", 4);
        KW1.put("surface", 3);           KW1.put("primary", 2);
        KW1.put("DIB", 3);               KW1.put("BITMAPINFO", 3);

        // Files, archives (DRS/NFO), missing media, AVI/Indeo playback.
        KW2.put("logo1.avi", 20);  KW2.put("logo2.avi", 20);
        KW2.put("intro.avi", 20);  KW2.put(".avi", 8);
        KW2.put(".drs", 12);       KW2.put(".nfo", 12);
        KW2.put("DRS", 6);         KW2.put("MPQ", 6);
        KW2.put("CreateFileA", 8); KW2.put("OpenFile", 6);
        KW2.put("_open", 5);       KW2.put("fopen", 5);
        KW2.put("ReadFile", 6);    KW2.put("GetFileSize", 6);
        KW2.put("SetFilePointer", 6); KW2.put("FindFirstFileA", 4);
        KW2.put("GetLastError", 5);   KW2.put("errno", 5);
        KW2.put("MCI", 8);            KW2.put("mciSendStringA", 10);
        KW2.put("DrawDib", 8);        KW2.put("ICDecompress", 8);
        KW2.put("AVIStream", 8);      KW2.put("AVIFile", 8);
        KW2.put("not found", 6);      KW2.put("missing", 5);

        // Message pump, timer, 50 ms tick, WM_ messages, quit paths.
        KW3.put("SetTimer", 10);        KW3.put("KillTimer", 8);
        KW3.put("WM_TIMER", 10);        KW3.put("GetMessageA", 8);
        KW3.put("PeekMessageA", 8);     KW3.put("DispatchMessageA", 8);
        KW3.put("TranslateMessage", 6); KW3.put("PostQuitMessage", 10);
        KW3.put("PostMessageA", 6);     KW3.put("SendMessageA", 5);
        KW3.put("WM_QUIT", 8);          KW3.put("WM_PAINT", 8);
        KW3.put("WM_ACTIVATE", 6);      KW3.put("WM_SIZE", 6);
        KW3.put("WM_USER", 4);          KW3.put("timeGetTime", 4);
        KW3.put("Sleep", 3);            KW3.put("WaitForSingleObject", 4);
    }

    // Functions we already know matter in this port. They seed the ranking and
    // are reported even when their own keyword hits are low.
    static final Map<Long, String> SEED = new LinkedHashMap<>();
    static {
        SEED.put(0x0052b990L, "palette installer, calls SetEntries");
        SEED.put(0x0052b8f0L, "palette wrapper");
        SEED.put(0x004e9880L, "frame WndProc, vtable +0x48");
        SEED.put(0x004e9f50L, "frame tick, vtable +0x4c");
        SEED.put(0x004e5fb0L, "startup chain, writes state [app+0x40]");
        SEED.put(0x0048dea0L, "AVI player");
        SEED.put(0x0052aab6L, "first SetEntries caller (log ret=03a2aab6)");
    }

    static class Hit {
        Function fn;
        Map<String, Integer> perGroup = new LinkedHashMap<>();
        Set<String> marks = new TreeSet<>();
        int calls;        // incoming callers
        int score;
        String group = "";
    }

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        String outDir = args.length > 0 ? args[0] : System.getProperty("user.home");
        boolean clear = args.length > 1 && args[1].equalsIgnoreCase("clear");

        FunctionManager fm = currentProgram.getFunctionManager();
        ReferenceManager rm = currentProgram.getReferenceManager();
        ConsoleTaskMonitor mon = new ConsoleTaskMonitor();

        // ---- 1. score every function -------------------------------------
        // Thunk table: PE import stubs (JMP [IAT]) mapped to the API name, so a
        // caller's CALL to a thunk still counts as "calls SetTimer".
        Map<Address, String> thunk2api = new HashMap<>();
        SymbolTable st = currentProgram.getSymbolTable();
        for (Function f : fm.getFunctions(true)) {
            if (!f.isThunk()) continue;
            for (Instruction i : iterIns(f)) {
                for (Reference r : i.getReferencesFrom()) {
                    Address to = r.getToAddress();
                    if (to == null || !to.isExternalAddress()) continue;
                    Symbol s = st.getPrimarySymbol(to);
                    if (s != null) thunk2api.put(f.getEntryPoint(), s.getName(true));
                }
            }
        }

        Map<Long, Hit> hits = new LinkedHashMap<>();
        int seen = 0;
        for (Function f : fm.getFunctions(true)) {
            if (mon.isCancelled()) break;
            if (SEED.containsKey(f.getEntryPoint().getOffset())) {
                // seed functions always get a row, even with no keyword
            }
            seen++;
            Set<String> names = new LinkedHashSet<>();
            for (Instruction ins : iterIns(f)) {
                for (Reference r : ins.getReferencesFrom()) {
                    Address to = r.getToAddress();
                    if (to == null) continue;
                    if (to.isExternalAddress()) {
                        Symbol s = st.getPrimarySymbol(to);
                        if (s != null) names.add(s.getName(true));
                        continue;
                    }
                    String api = thunk2api.get(to);
                    if (api != null) { names.add(api); continue; }
                    Data d = getDataAt(to);
                    if (d != null && d.getValue() instanceof String)
                        names.add((String) d.getValue());
                }
            }
            if (names.isEmpty()) continue;

            Map<String, Integer> per = new LinkedHashMap<>();
            for (String n : names) {
                for (int g = 1; g <= 3; g++) {
                    Map<String, Integer> kw = g == 1 ? KW1 : g == 2 ? KW2 : KW3;
                    for (Map.Entry<String, Integer> e : kw.entrySet()) {
                        if (n.toLowerCase().contains(e.getKey().toLowerCase())) {
                            String gname = g == 1 ? G1 : g == 2 ? G2 : G3;
                            per.merge(gname, e.getValue(), Integer::sum);
                            // record the indicator for the comment/report
                            addMark(hits, f, gname, e.getKey());
                        }
                    }
                }
            }
            if (per.isEmpty()) continue;
            Hit h = hits.get(f.getEntryPoint().getOffset());
            if (h == null) { h = new Hit(); h.fn = f; hits.put(f.getEntryPoint().getOffset(), h); }
            for (Map.Entry<String, Integer> e : per.entrySet()) h.perGroup.merge(e.getKey(), e.getValue(), Integer::sum);
        }

        // ---- 2. incoming callers, then pick the group and the score ------
        for (Hit h : hits.values()) {
            h.calls = rm.getReferenceCountTo(h.fn.getEntryPoint());
            String best = ""; int bestW = 0;
            for (Map.Entry<String, Integer> e : h.perGroup.entrySet()) {
                if (e.getValue() > bestW) { bestW = e.getValue(); best = e.getKey(); }
            }
            h.group = best;
            // Score: keyword weight (capped) + caller count (capped) + seed bonus.
            h.score = Math.min(80, bestW) + Math.min(20, h.calls)
                    + (SEED.containsKey(h.fn.getEntryPoint().getOffset()) ? 30 : 0);
        }

        // ---- 3. catch-all: high xref, no keyword -------------------------
        for (Function f : fm.getFunctions(true)) {
            if (mon.isCancelled()) break;
            long off = f.getEntryPoint().getOffset();
            if (hits.containsKey(off)) continue;
            int n = rm.getReferenceCountTo(f.getEntryPoint());
            if (n >= 20) {
                Hit h = new Hit(); h.fn = f; h.calls = n; h.group = G4;
                h.score = Math.min(20, n);
                h.marks.add("xref=" + n);
                hits.put(off, h);
            }
        }

        List<Hit> all = new ArrayList<>(hits.values());
        all.sort((a, b) -> Integer.compare(b.score, a.score));
        println("Triage: " + seen + " functions scanned, " + all.size() + " candidates");

        // ---- 4. marks: tag, bookmark, pre-comment ------------------------
        FunctionTagManager tm = fm.getFunctionTagManager();
        BookmarkManager bm = currentProgram.getBookmarkManager();
        for (Hit h : all) {
            Function f = h.fn;
            if (clear) {
                f.setComment(null);
                for (String g : new String[]{G1, G2, G3, G4}) f.removeTag(g);
                continue;
            }
            String g = h.group;
            try {
                if (tm.getFunctionTag(g) == null)
                    tm.createFunctionTag(g, g.substring(3).replace('_', ' ') + " (D2Vita triage)");
                f.addTag(g);
            } catch (Exception e) { /* duplicate tag: ignore */ }

            StringBuilder sb = new StringBuilder();
            sb.append("TRIAGE ").append(g).append(" score=").append(h.score)
              .append(" callers=").append(h.calls);
            if (!h.marks.isEmpty()) sb.append(" | ").append(String.join(", ", h.marks));
            if (SEED.containsKey(h.fn.getEntryPoint().getOffset()))
                sb.append(" | KNOWN: ").append(SEED.get(h.fn.getEntryPoint().getOffset()));
            String txt = sb.toString();

            // Bookmark type "Note" as a string: no BookmarkType import needed and
            // re-writing the same (address, category) replaces the old note.
            Address a = f.getEntryPoint();
            bm.setBookmark(a, "Note", g, txt);

            String c = f.getComment();
            if (c == null || !c.startsWith("TRIAGE ")) f.setComment(txt + (c == null ? "" : "\n" + c));
        }

        // ---- 5. reports --------------------------------------------------
        java.io.File dir = new java.io.File(outDir);
        dir.mkdirs();
        try (PrintWriter csv = new PrintWriter(new java.io.File(dir, "ghidra_triage.csv"))) {
            csv.println("rank,entry,function,category,score,callers,indicators,known");
            int r = 1;
            for (Hit h : all) {
                csv.println(r++ + "," + h.fn.getEntryPoint() + "," + csv(h.fn.getName()) + ","
                        + h.group + "," + h.score + "," + h.calls + ","
                        + csv(String.join(" ", h.marks)) + ","
                        + csv(SEED.getOrDefault(h.fn.getEntryPoint().getOffset(), "")));
            }
        }
        try (PrintWriter md = new PrintWriter(new java.io.File(dir, "ghidra_triage.md"))) {
            md.println("# Ghidra triage — empires.exe (D2Vita)");
            md.println();
            md.println("Generated by `tools/ghidra/Triage.java`. Program: "
                    + currentProgram.getName() + ". Functions scanned: " + seen
                    + ". Candidates: " + all.size() + ".");
            md.println();
            md.println("Guest address = Ghidra address - 0x00400000 + 0x03900000.");
            md.println("Rank is by score: keyword weight (max 80) + callers (max 20) + 30 for known.");
            md.println();
            for (String g : new String[]{G1, G2, G3, G4}) {
                List<Hit> sub = new ArrayList<>();
                for (Hit h : all) if (h.group.equals(g)) sub.add(h);
                if (sub.isEmpty()) continue;
                md.println("## " + g + "  (" + sub.size() + ")");
                md.println();
                md.println("| # | entry | function | score | callers | indicators |");
                md.println("|---|-------|----------|-------|---------|------------|");
                int i = 1;
                for (Hit h : sub) {
                    if (i > 40) { md.println("| … | | " + (sub.size() - 40) + " more in CSV | | | |"); break; }
                    md.println("| " + i++ + " | " + h.fn.getEntryPoint() + " | `" + h.fn.getName()
                            + "` | " + h.score + " | " + h.calls + " | "
                            + String.join(", ", h.marks) + " |");
                }
                md.println();
            }
        }
        println("Triage: wrote " + new java.io.File(dir, "ghidra_triage.csv")
                + " and ghidra_triage.md");
    }

    static String csv(String s) {
        if (s == null) return "";
        return "\"" + s.replace("\"", "\"\"") + "\"";
    }

    static void addMark(Map<Long, Hit> hits, Function f, String g, String mark) {
        long off = f.getEntryPoint().getOffset();
        Hit h = hits.get(off);
        if (h == null) { h = new Hit(); h.fn = f; hits.put(off, h); }
        h.marks.add(mark);
        h.perGroup.merge(g, 0, Integer::sum);  // keep the group present
    }

    // Instructions of one function. Instance method: it needs currentProgram.
    List<Instruction> iterIns(Function f) {
        List<Instruction> out = new ArrayList<>();
        Listing lst = currentProgram.getListing();
        for (Address a : f.getBody().getAddresses(true)) {
            Instruction i = lst.getInstructionAt(a);
            if (i != null) out.add(i);
        }
        return out;
    }
}
