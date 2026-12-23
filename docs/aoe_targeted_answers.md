# AoE targeted answers — archives, CRT scans, campaign start, audio rate

Static analysis (Ghidra project `AoE`, program `empires.exe`) plus the 2026-12-10
20:xx hardware log. Guest address = Ghidra address + `0x03500000`.
Companion to `docs/ghidra_aoe_deepdive.md`. Nothing in this file was measured on
the console unless it says "log".

---

## 1. MapViewOfFile is the DRS archive opener, and it needs the whole file

One function loads every archive at startup: `FUN_0048c240` (RVA `0x48c240`,
1 caller, guard `param_1[0x10] != 0` -> archives already loaded):

```
FUN_0045d020("sounds.drs",   "tribe", ..., 1);   // read path
FUN_0045d020("graphics.drs", "tribe", ..., 0);   // MapViewOfFile, whole file
FUN_0045d020("Terrain.drs",  "tribe", ..., 0);
FUN_0045d020("Border.drs",   "tribe", ..., 0);
FUN_0045d020("Interfac.drs", "tribe", ..., 0);
```

`FUN_0045d020` (RVA `0x45d020`), `param_4 == 0`:

```
CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_ALWAYS, 0x80, 0)
CreateFileMappingA(hFile, 0, PAGE_READONLY, 0, 0, 0);   CloseHandle(hFile)
view = MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 0);     CloseHandle(hMap)
```

`param_4 != 0` (only `sounds.drs`): `__open` + `__read(0x40)` header +
`__read(whole file)` into a heap buffer.

Either way the result becomes one node of a linked list
(`{data, fd, name, next}`, head `DAT_00562760`) that is searched by name and
**kept for the whole session** — the game never calls `UnmapViewOfFile`.

Not negotiable, therefore:

* the game reads archive members through **plain memory loads** from that view,
  so the bytes must really sit at the guest VA. A lazy or paged view cannot
  work: JIT loads go straight to arena memory, there is no fault hook;
* the cost is paid once per archive, at startup. Log: 16,871,914 B in 4401 ms
  and 26,925,693 B in 7462 ms (3.8 MB/s), with `blocage(5s)` twice because the
  copy held the GIL.

What the wrapper can fix (in this build):

1. **One copy instead of two.** `c.hostptr(buf, sz)` gives the host address of
   the guest view, so `fread` writes straight into the arena. Before, the bytes
   went file -> `std::vector` (256 KiB blocks) -> `c.write()` -> arena.
2. **No GIL hold.** With `D2_IOGIL=1` (`io_gil_on()`) the read runs with the GIL
   released, exactly like `ra_raw` in `io_stat.cpp`. The destination was just
   allocated for this view and no other thread can see it, so nothing shared is
   touched while the GIL is down; audio and render threads keep running.
3. **The log names the file and splits the time:**
   `map: MapViewOfFile sz=16871914 en 4401 ms (lecture 4380 ms, gil=relache)
   file=graphics.drs`. The old line had no path, so the two big maps could only
   be guessed from their size.

Not done, and why: mapping the file into the guest VA without a copy. The arena
is one flat anonymous block, the guest reads it as ordinary memory, and there is
no page-fault hook — a file-backed page there would have to be resident anyway.
`a) the view is read-only and the game never writes it` does not help either:
the JIT still needs real bytes at that address.

---

## 2. `0x03a35a49` is `__read`; the `*.cpn` / `*.scn` scans are CRT

| guest EIP | Ghidra | symbol |
|---|---|---|
| `0x03a35a49` | `0x00535a49` | `__read` @`0x5359b0` (611 B, VS 1998 CRT, 22 callers) |
| `0x03a3594b` | `0x0053594b` | `__close` @`0x5358e0` |
| `0x03a364d9` | `0x005364d9` | `__findnext` @`0x5364c0` |
| `0x03a32121` | `0x00532121` | `FUN_00532110` (CRT helper, 50 B) |

So the 33-48 s "hot loop" is the C runtime: buffered `__read` on the archive
handles plus `_findfirst`/`_findnext` walking `campaign\*.cpn` and
`scenario\*.scn`. There is no game loop to throttle there. A wrapper-side
directory-listing cache would save at most one listing per pattern (the log
shows each pattern scanned twice), so it is not worth a change.

---

## 3. What really runs after a campaign starts

From the log, in order:

| s | event |
|---|---|
| 174, 189 | `Blt -> primaire (800x600x8)` present |
| 190 | `SetDisplayMode -> 640x480x8`, new primary + back surface |
| 192, 194 | presents at 640x480 |
| 196 | `SetDisplayMode -> 800x600x8`, new primary + back surface |
| 198 | `DirectSoundCreate` again — the in-game sound system is rebuilt |
| 200-275 | no present; guest inside `FUN_00510880` (word wrap), ~53 extents/s |

That is neither a hang nor a missing asset: the game changed mode twice, rebuilt
its audio, and now lays out the briefing text. `menu: extent` proves progress —
the measured strings move on: `'techno'`, `'To assign a vi'`, `'Town Cent'`,
`'Villager button '`, `'red if you canno'`, `'the o'`, `'skills are excel'`.

`FUN_00510880` is the panel word wrap (see the deep-dive, section 1.3): one
`GetTextExtentPoint32A` per character of every line. In the log the shim body
costs 0.13 ms per call (`natif`), yet the game asks only ~53 extents per second,
so ~18 ms of each iteration is spent **outside** the shim. The extent line now
carries `dt=<us>` — the mean gap between two calls. That single field decides
between "guest code is slow" and "our trap/GIL handoff is slow", instead of
guessing.

---

## 4. Audio: the guest asks 22050 Hz, the port mixes at 44100

* `[son] puits=vita-bgm cadence=temps-reel grain=512 (44100 Hz 2ch)` — the port's
  mixed rate is `ops.mix_rate`, set in `tools/rt_boot.cpp` (`44100`, `D2_MIXRATE`
  overrides).
* `[son] tampon a 22050 Hz (attendu 44100) : REECHANTILLONNAGE actif` at 26 s.
* `resamp=258` per 10 s window, `us/grain` 2400-3700 over the whole run.

Nothing in EMPIRES asks for 44100 in this run, so the nearest-neighbour resampler
runs on every mixed grain. `D2_MIXRATE=22050` in `env.txt` removes it — no
rebuild, and the Vita sink supports 22050 natively (`vita_audio.cpp`,
`kFallbackRate`). `famine=` counts the sink buffer being empty at write time
(`rest_samples() == 0`), which is the normal state of a self-paced sink; it is
not an error by itself.

---

## 5. Build of these changes (`0.2.3+e4ea3d6a8a80`)

VPK `build-vita/d2vita.vpk`, md5 `d2e302a6d93e88856f78e14aaf8e4eb7`,
8,391,268 B; `eboot.bin` 24,739,190 B. `tools/syntax_check.sh` -> `ALL_RC=0`,
nothing was run on hardware.

| file | change |
|---|---|
| `src/runtime/kernel32_filemapping.cpp` | `MapViewOfFile` reads through `c.hostptr()` (one copy, not two), releases the GIL for the card read when `D2_IOGIL=1`, and logs `sz`, total time, read time, `gil=` and the file name |
| `third_party/winx86/src/runtime/win32_shims_gdi32.cpp` | `menu: extent` now also prints `dt=<us>`, the mean gap between two extent calls |
| `tools/syntax_check.sh` | `kernel32_filemapping.cpp` added to the compile check |
