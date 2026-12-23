// Recon.java - headless reconnaissance helpers for the AoE deep dive.
//
// Run with:
//   analyzeHeadless /home/herbert/ghidra_proj AoE -noanalysis -readOnly \
//       -scriptPath <repo>/tools/ghidra -postScript Recon.java <cmd>...
//
// Commands (all addresses are Ghidra addresses; guest = ghidra - 0x400000 + 0x3900000):
//   fn:0xADDR[:maxlines]  decompile the function that contains ADDR
//   ent:0xADDR[:max]      decompile the function that starts at ADDR
//   callers:0xADDR        direct callers of the function containing ADDR
//   callees:0xADDR        functions called by the function containing ADDR
//   xrefs:NAME            references to the symbol NAME (import thunk or label)
//   refs:0xADDR           all references to the address
//   dis:0xADDR:count      disassembly
//   bytes:0xADDR:count    raw bytes
//   str:REGEX             strings (ascii and utf16) matching REGEX, with users
//   strs:REGEX            same, but address + text only
//   ext                   external (import) symbols with reference counts
//   funcs:REGEX           function names matching REGEX
//   who:0xADDR            address -> function name/entry

import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileResults;
import ghidra.program.model.address.Address;
import ghidra.program.model.address.AddressSet;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionIterator;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.listing.InstructionIterator;
import ghidra.program.model.mem.Memory;
import ghidra.program.model.mem.MemoryBlock;
import ghidra.program.model.symbol.ExternalManager;
import ghidra.program.model.symbol.Reference;
import ghidra.program.model.symbol.ReferenceIterator;
import ghidra.program.model.symbol.ReferenceManager;
import ghidra.program.model.symbol.Symbol;
import ghidra.program.model.symbol.SymbolIterator;
import ghidra.program.model.symbol.SymbolTable;
import java.util.ArrayList;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

public class Recon extends GhidraScript {

    private DecompInterface dec;

    @Override
    public void run() throws Exception {
        dec = new DecompInterface();
        dec.toggleCCode(true);
        dec.toggleSyntaxTree(false);
        dec.openProgram(currentProgram);

        for (String arg : getScriptArgs()) {
            try {
                doArg(arg);
            } catch (Exception e) {
                println("!! " + arg + " : " + e);
            }
        }
        dec.dispose();
    }

    private void doArg(String arg) throws Exception {
        int c = arg.indexOf(':');
        String cmd = c < 0 ? arg : arg.substring(0, c);
        String rest = c < 0 ? "" : arg.substring(c + 1);

        if (cmd.equals("fn")) {
            String[] p = rest.split(":");
            Address a = addr(p[0]);
            Function f = currentProgram.getFunctionManager().getFunctionContaining(a);
            if (f == null) { println("NOFUNC " + p[0]); return; }
            decompile(f, p.length > 1 ? Integer.parseInt(p[1]) : 900);
        } else if (cmd.equals("ent")) {
            String[] p = rest.split(":");
            Address a = addr(p[0]);
            Function f = currentProgram.getFunctionManager().getFunctionAt(a);
            if (f == null) { println("NOFUNC@ " + p[0]); return; }
            decompile(f, p.length > 1 ? Integer.parseInt(p[1]) : 900);
        } else if (cmd.equals("callers")) {
            Function f = containing(rest);
            if (f == null) return;
            Set<Function> cs = f.getCallingFunctions(monitor);
            println("CALLERS of " + f.getName() + " @" + f.getEntryPoint() + " : " + cs.size());
            for (Function x : cs) {
                println("  " + x.getEntryPoint() + " " + x.getName()
                        + (x.getEntryPoint().getOffset() > 0 ? "" : ""));
                ghidra.program.model.address.AddressIterator sites = x.getBody().getAddresses(true);
                while (sites.hasNext()) {
                    Address s = sites.next();
                    for (Reference r : currentProgram.getReferenceManager().getReferencesFrom(s)) {
                        if (r.getToAddress().equals(f.getEntryPoint())) {
                            println("      site " + s);
                        }
                    }
                }
            }
        } else if (cmd.equals("callees")) {
            Function f = containing(rest);
            if (f == null) return;
            Set<Function> cs = f.getCalledFunctions(monitor);
            println("CALLEES of " + f.getName() + " @" + f.getEntryPoint() + " : " + cs.size());
            for (Function x : cs) {
                println("  " + x.getEntryPoint() + " " + x.getName());
            }
        } else if (cmd.equals("xrefs")) {
            SymbolTable st = currentProgram.getSymbolTable();
            SymbolIterator it = st.getSymbols(rest);
            while (it.hasNext()) {
                Symbol s = it.next();
                Address a = s.getAddress();
                println("SYM " + s.getName() + " @" + a + "  type=" + s.getSymbolType());
                ReferenceIterator ri = currentProgram.getReferenceManager().getReferencesTo(a);
                int n = 0;
                while (ri.hasNext() && n < 80) {
                    Reference r = ri.next();
                    n++;
                    Address from = r.getFromAddress();
                    Function cf = currentProgram.getFunctionManager().getFunctionContaining(from);
                    println("   from " + from + " in " + (cf == null ? "?" : cf.getName() + "@" + cf.getEntryPoint())
                            + " type=" + r.getReferenceType());
                }
            }
        } else if (cmd.equals("refs")) {
            Address a = addr(rest);
            ReferenceIterator ri = currentProgram.getReferenceManager().getReferencesTo(a);
            int n = 0;
            while (ri.hasNext() && n < 200) {
                Reference r = ri.next();
                n++;
                Address from = r.getFromAddress();
                Function cf = currentProgram.getFunctionManager().getFunctionContaining(from);
                println("REF " + from + " -> " + r.getToAddress() + " in "
                        + (cf == null ? "?" : cf.getName() + "@" + cf.getEntryPoint()) + " " + r.getReferenceType());
            }
            println("REFS total shown=" + n);
        } else if (cmd.equals("dis")) {
            String[] p = rest.split(":");
            Address a = addr(p[0]);
            int n = p.length > 1 ? Integer.parseInt(p[1]) : 40;
            InstructionIterator ii = currentProgram.getListing().getInstructions(a, true);
            int i = 0;
            while (ii.hasNext() && i < n) {
                Instruction ins = ii.next();
                println(ins.getAddress() + "  " + ins);
                i++;
            }
        } else if (cmd.equals("bytes")) {
            String[] p = rest.split(":");
            Address a = addr(p[0]);
            int n = p.length > 1 ? Integer.parseInt(p[1]) : 64;
            byte[] b = new byte[n];
            int got = currentProgram.getMemory().getBytes(a, b);
            StringBuilder sb = new StringBuilder();
            for (int i = 0; i < got; i++) sb.append(String.format("%02x ", b[i]));
            println("BYTES " + a + " : " + sb);
        } else if (cmd.equals("str") || cmd.equals("strs")) {
            scanStrings(rest, cmd.equals("str"));
        } else if (cmd.equals("ext")) {
            ExternalManager em = currentProgram.getExternalManager();
            for (String lib : em.getExternalLibraryNames()) {
                println("LIB " + lib);
            }
            FunctionIterator fi = currentProgram.getFunctionManager().getExternalFunctions();
            int n = 0;
            while (fi.hasNext()) {
                Function f = fi.next();
                String nm = f.getName();
                int cnt = 0;
                ReferenceIterator ri = currentProgram.getReferenceManager().getReferencesTo(f.getEntryPoint());
                while (ri.hasNext()) { ri.next(); cnt++; }
                println(String.format("EXT %-34s n=%d %s", nm, cnt, f.getEntryPoint()));
                n++;
            }
            println("EXT total=" + n);
        } else if (cmd.equals("funcs")) {
            Pattern p = Pattern.compile(rest);
            FunctionIterator fi = currentProgram.getFunctionManager().getFunctions(true);
            int n = 0;
            while (fi.hasNext()) {
                Function f = fi.next();
                if (p.matcher(f.getName()).find()) { println("FUNC " + f.getEntryPoint() + " " + f.getName()); n++; }
            }
            println("FUNCS matched=" + n);
        } else if (cmd.equals("who")) {
            containing(rest);
        } else if (cmd.equals("ins")) {
            Pattern p = Pattern.compile(rest);
            InstructionIterator ii = currentProgram.getListing().getInstructions(true);
            int n = 0;
            while (ii.hasNext() && n < 200) {
                Instruction ins = ii.next();
                if (p.matcher(ins.toString()).find()) {
                    Function cf = currentProgram.getFunctionManager().getFunctionContaining(ins.getAddress());
                    println(ins.getAddress() + "  " + ins + "  [" + (cf == null ? "?" : cf.getName()) + "]");
                    n++;
                }
            }
            println("INS matched=" + n);
        } else {
            println("?? " + arg);
        }
    }

    private Function containing(String s) {
        Address a = addr(s);
        Function f = currentProgram.getFunctionManager().getFunctionContaining(a);
        println("WHO " + a + " -> " + (f == null ? "no function" : f.getName() + " @" + f.getEntryPoint()
                + " body=" + f.getBody().getNumAddresses()));
        return f;
    }

    private Address addr(String s) {
        String t = s.trim().toLowerCase().replace("0x", "");
        return currentProgram.getAddressFactory().getDefaultAddressSpace().getAddress(Long.parseLong(t, 16));
    }

    private void decompile(Function f, int maxLines) throws Exception {
        println("=== FN " + f.getName() + " @" + f.getEntryPoint() + " body=" + f.getBody().getNumAddresses() + " ===");
        DecompileResults r = dec.decompileFunction(f, 180, monitor);
        if (r == null || r.getDecompiledFunction() == null) {
            println("DECOMP FAIL " + (r == null ? "null" : r.getErrorMessage()));
            return;
        }
        String[] lines = r.getDecompiledFunction().getC().split("\n");
        int n = Math.min(lines.length, maxLines);
        for (int i = 0; i < n; i++) println(lines[i]);
        if (lines.length > n) println("... (" + (lines.length - n) + " more lines)");
    }

    private void scanStrings(String regex, boolean withUsers) throws Exception {
        Pattern pat = Pattern.compile(regex);
        Memory mem = currentProgram.getMemory();
        Set<Long> seen = new LinkedHashSet<>();
        for (MemoryBlock b : mem.getBlocks()) {
            if (!b.isInitialized() || !b.isLoaded()) continue;
            long start = b.getStart().getOffset();
            long size = b.getSize();
            byte[] buf = new byte[(int) Math.min(size, 8 * 1024 * 1024)];
            int got;
            try { got = mem.getBytes(b.getStart(), buf); } catch (Exception e) { continue; }
            // ASCII runs
            int i = 0;
            while (i < got) {
                int st = i;
                StringBuilder sb = new StringBuilder();
                while (i < got && buf[i] >= 0x20 && buf[i] < 0x7f) { sb.append((char) buf[i]); i++; }
                if (sb.length() >= 4 && i < got && buf[i] == 0) {
                    String s = sb.toString();
                    if (pat.matcher(s).find()) {
                        long a = start + st;
                        if (seen.add(a)) emit(a, s, withUsers, "a");
                    }
                }
                if (sb.length() == 0) i++;
            }
            // UTF-16LE runs
            i = 0;
            while (i + 1 < got) {
                int st = i;
                StringBuilder sb = new StringBuilder();
                while (i + 1 < got && buf[i] >= 0x20 && buf[i] < 0x7f && buf[i + 1] == 0) {
                    sb.append((char) buf[i]); i += 2;
                }
                if (sb.length() >= 4 && i + 1 < got && buf[i] == 0 && buf[i + 1] == 0) {
                    String s = sb.toString();
                    if (pat.matcher(s).find()) {
                        long a = start + st;
                        if (seen.add(a)) emit(a, s, withUsers, "u");
                    }
                }
                i += 2;
            }
        }
    }

    private void emit(long off, String s, boolean withUsers, String kind) {
        if (!withUsers) {
            println(String.format("STR %08x %s", off, s));
            return;
        }
        StringBuilder sb = new StringBuilder();
        sb.append(String.format("STR %08x %s '%s'", off, kind, s));
        ReferenceIterator ri = currentProgram.getReferenceManager()
                .getReferencesTo(currentProgram.getAddressFactory().getDefaultAddressSpace().getAddress(off));
        int n = 0;
        while (ri.hasNext() && n < 12) {
            Reference r = ri.next();
            Address from = r.getFromAddress();
            Function f = currentProgram.getFunctionManager().getFunctionContaining(from);
            sb.append("\n     used at " + from + " in "
                    + (f == null ? "?" : f.getName() + "@" + f.getEntryPoint()));
            n++;
        }
        println(sb.toString());
    }
}
