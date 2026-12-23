
> NOTE (2026-12-16): sections before 41.43 were accidentally erased when this
> file was rewritten with a file-write tool instead of an append. Only this
> section remains. The facts are also in the chat history and the code
> comments.

### 41.43 14:28 log: cursor OK, minimap loader stubs found, cursor reset at match start (build 0.2.3+c418338bb8b5)

Log: `boot_progress.txt` 14:28, 1734 lines, 160 138 B, ends 107 s, built from
`0.2.3+620a48effdbf`.

**Cursor: fixed and confirmed**

* 59 s: `fix curseur: g=1 essai=1 [130]=1 [0]=00000001 [134]=00000001`, then
  `fix curseur: OK [130]=0 ptr=0 essais=1`.
* `ecran f` then: `en=1/1 [4b]=1 [4c]=0 [47]=[48]=04200938 [49]=04200928`.
* The game drew its own cursor: `curseur du jeu: blit cle=1 64x48 dst=(0,0)
  surf=640x480 curseur=0,0 caller=03a07cad` (3 hits, `ptrs` 1 at 69 s), and
  the port arrow hides itself.

**Why the view moves to the black area at match start**

* At 59 s the GAME cursor is (0,0) (blit `dst=(0,0)` and `curseur=0,0`),
  while the port pointer was at 544,420/557,474 (55-56 s). A cursor at (0,0)
  is inside the game's 3 px scroll border, so `FUN_004b2e00` scrolls the view
  to the out-of-map black corner during the 3 s before the first stick move
  (62 s `stick -> 556,471`).
* Ghidra: the game's own SetCursorPos callers are `FUN_00507f90` (0x507fef,
  centres on `GetWindowRect`) and `FUN_0050f060` (0x50f26d/0x50f5c2/0x50f70a,
  `ClientToScreen` + `SetCursorPos([this+0xc4],[this+0xc8])`), plus 0x50f7e9.
  `FUN_0050f060` is the screen object's pointer setter (also applies small
  scroll steps to the view).
* `face` at 71 s: `carte=1452/2270 mini=0/405 prim=2280/3168 zone=3404/5152`;
  at 102 s: `carte=1634/2270 mini=0/405 prim=2358/3168 zone=3840/5152`. So the
  primary map zone is 66-75 % non-zero at these samples (not all black).
* `sonde`: primary `nz=30376/44160` (84 s), `32240/44160` (99 s); map surface
  `20258/31648` then `22162/31648`; minimap `0/5600` every time.
* `heap vue` at 83 and 98 s: `x=23.0 y=24.0`, `vue2 [126..12c]=65376,65499,
  22,11 [130]=1216,-139 [142]=1` (unchanged).

**Minimap: root cause found (Win16 file API stubs)**

* 57 s: `file W tem0101.TMP disp=2 -> h=81000054`, `io: SHORT read
  h=81000054 off=0 want=1 got=0 stdio eof=1 file=.../save/tem0101.TMP`,
  `file C tem0101.TMP h=81000054 (ouverts=5)`.
* Ghidra chain: `0x472610` (called from `FUN_004f3220` via 0x472340) calls
  `0x45d4b0("anib", id, &name, &len)`; 0x45d4b0 extracts the DRS resource to
  the temp file (GetTempPathA, GetTempFileNameA("temp"), `0x535860` ->
  `0x535830` -> `0x53c3c0` game fopen/CreateFileA, `0x537130` fwrite ->
  `0x536060` -> WriteFile IAT 0x7e173c, `0x537090` flush/close). Then
  0x472610 calls `0x45c640(tempname)` to load the BMP.
* `0x45c640` opens with the imported `OpenFile` (IAT 0x7e16a8); on -1 it
  falls back to module resources. Success goes to `0x45c780`: `_llseek`
  (IAT 0x7e16f0) to 0, `_lread` (0x7e16e4) 14 bytes, check 'BM' (0x4d42),
  then `_lread`/`_hread` (0x7e16f4) for the header/palette/bits, `_lclose`
  (0x7e1704). `0x472610` stores the image in `[ESI]`; `FUN_004f3220` only
  sets `[0x128]/[0x12c]/[0xfc]` on success.
* The five imports `OpenFile`, `_lread`, `_hread`, `_llseek`, `_lclose` were
  only failure stubs in `win32_shims_aoe.cpp` (-1), and that unit installs
  AFTER `kernel32_files.cpp`, so the stubs won. `0x45c640` could never load
  any BMP: this explains the minimap image 048207f0 (280x140, surface
  04200948) with no pixels: `heap diam [3f]=[4a]=[4b]=0, f4=07a102e0,
  [150]=08023c78`, image `[0]=04830760 [6]=280 [7]=140 [3c]=04200948`.
* IAT map (Ghidra VAs): 0x7e16a8 OpenFile, 0x7e16cc GetTempFileNameA,
  0x7e16d4 GetTempPathA, 0x7e16d8 CreateFileMappingA, 0x7e16dc
  UnmapViewOfFile, 0x7e16e0 CreateFileA, 0x7e16e4 _lread, 0x7e16e8
  CloseHandle, 0x7e16ec MapViewOfFile, 0x7e16f0 _llseek, 0x7e16f4 _hread,
  0x7e16f8 GetModuleHandleA, 0x7e16fc GlobalReAlloc, 0x7e1704 _lclose,
  0x7e1718 SetFilePointer, 0x7e1720 GlobalLock, 0x7e1738 ReadFile,
  0x7e173c WriteFile.

**Changes (build 0.2.3+c418338bb8b5)**

* `src/runtime/kernel32_files.cpp`: real `OpenFile`, `_lread`, `_hread`,
  `_llseek`, `_lclose` shims sharing `g_files`/`g_fpos`/`host_path()`
  (write-root first). `OpenFile` fills the 136-byte OFSTRUCT and logs
  `io: OpenFile <name> -> h=... (<host path>)` (8 max) or `io: OpenFile MISS`
  (8 max). WriteFile logs `io: ecrit temp n=.. pos=.. -> ..` (8 max) for
  files under `/save/tem` to prove the DRS extraction writes bytes. The SHORT
  read caller is not logged.
* `src/runtime/win32_shims_aoe.cpp`: removed the 5 failure stubs (they
  overwrote the real ones because this unit installs later).
* `src/platform/vita_present.cpp`: `d2vita_cursor_band_clamp(uint32_t* x,
  uint32_t* y)` clamps a cursor the game sets into the scroll-guard rectangle
  (band+2 inside every edge) using `g_scrollBandGuard`; in the input tick,
  inside the band block, if `wx86_get_cursor()` differs from the port pointer
  `g_cx/g_cy`, publish the port pointer again and log `input: curseur du jeu
  X,Y remis au pointeur X,Y` (6 max). Revert: delete both blocks.
* `third_party/winx86/src/runtime/win32_shims_window.cpp`: `SetCursorPos`
  calls the weak hook `d2vita_cursor_band_clamp` and logs
  `curseur: SetCursorPos(x,y)->x,y appel=%08x` (16 max).
* `third_party/winx86/src/runtime/ddraw_emul.cpp`: heap scan starts at t=38 s
  (first 3 scans 4 s apart, then 15 s) to read the view x/y right at match
  start (was 60 s / 15 s).

Build 0.2.3+c418338bb8b5, VPK 8 539 143 B, md5
`747fca1f9c7812411435898163c602d6`, 0 errors, 0 warnings; strings `io:
OpenFile`, `io: ecrit temp`, `curseur du jeu %u,%u remis`, `SetCursorPos(%u,%u)->`,
`d2vita_cursor_band_clamp` in the eboot. No env.txt change. Not run on hardware
for this entry. Cursor fix confirmed by the 14:28 log; minimap fix and startup
pan fix are not yet confirmed on hardware.

---

### 41.44 Build 0.2.3+1094e932825c: BMP Global* + dialog cursor

Log 15:15 (`boot_progress.txt`): cursor band fix works (79 s
`SetCursorPos(0,0)->5,5`, game cursor blits at 559,471); startup pan fixed
(user confirms). Minimap still `nz=0/5600`; DRS temp extraction now writes
`tem0101.TMP`, `OpenFile C:\Temp\\tem0101.TMP -> h=81000055` succeeds, then
`OpenFile MISS map.bmp`. Save screen (in-game Menu > Save, 121 s): Save Game
screen at 123 s, keyboard opens automatically at 126 s, Enter at 145 s with an
empty edit box (`GetWindowTextA -> 0 caractere(s)`), so the game shows
"You must enter a name to save the game." Screenshot shows no cursor on that
dialog: `ecran f: en=0/0 [4b]=0 ptr=1`, i.e. the game hid its own cursor
(`[screen+0x128]=0`) and relies on the Windows arrow while the port marker was
suppressed by `guest_cursor()` (`g_guestPtr=1`).

**Changes (build 0.2.3+1094e932825c)**

* `third_party/winx86/src/runtime/win32_shims_memory.cpp`: real
  `GlobalHandle` (identity: our `GlobalAlloc` returns the block address) and
  `GlobalReAlloc` (alloc new, copy `min(old,new)`, free old). `0x45c640` BMP
  loader calls `GlobalHandle(EBP) -> GlobalUnlock -> GlobalHandle(EBP) ->
  GlobalReAlloc(h, size, 0) -> GlobalLock`; the old 0 stubs made every BMP
  load fail.
* `src/runtime/win32_shims_aoe.cpp`: removed the `GlobalHandle` and
  `GlobalReAlloc` 0 stubs so the real ones win.
* `src/runtime/kernel32_files.cpp`: `_lread`/`_hread` logs
  `io: _lread h=.. off=.. n=.. -> ..` (8 max) for paths containing `save/tem`.
* `third_party/winx86/src/runtime/ddraw_emul.cpp`: exports
  `ddraw_guest_cursor_shown()` = `[screen+0x128] != 0` from the screen probe.
* `src/platform/vita_present.cpp`: `game_cursor_hidden()` /
  `port_arrow_needed()` draw the port marker when `g_guestPtr=1` but the game
  hides its own cursor (dialogs, Save Game screen, message box).

Build 0.2.3+1094e932825c, VPK 8 546 030 B, md5
`37875407ad7c3a6981c927b2b2a783f5`, 0 errors, 0 warnings; strings
`io: _lread h=`, `ddraw_guest_cursor_shown`, `GlobalReAlloc` in the eboot. No
`env.txt` change. Not run on hardware for this entry. The next log must show
`io: _lread h=.. off=0 n=14 -> 14`, `n=40 -> 40`, non-zero `mini` on the
280x140 surface, and the port cursor on the Save Game dialog.

---

### 41.45 Build 0.2.3+710a2cfd05c4: stale name box on Save Game screen

Log 15:45 (`boot_progress.txt`): minimap works (user confirms; `mini=146/405`
at 132 s), BMP loader reads the temp file (`_lread n=14 -> 14`, `n=40 -> 40`),
port cursor shows on the Save Game screen (screenshot `disp_1`, gold arrow at
left). Save still failed. The Save Game screen opened at 97 s with a new edit
child `hwnd=0x04201690` (empty). The keyboard opened automatically at 101 s.
No letter was typed before ENTER at 108 s. `GetWindowTextA h=0x04201690 -> 0
caractere(s)` -> game showed "You must enter a name to save the game."
Screenshot shows a white box with "qq" at the old Campaign player-name
coordinates `(61,125,627x24)`: the Campaign child `0x042010a0` still held
"qq", and `kb_edit_draw` refreshed `liveAt[i]` for EVERY text-holding child
while `g_kb.open`, so the old box came back over the Save screen. The player
saw "qq" in the field and pressed ENTER on an empty save name.

**Changes (build 0.2.3+710a2cfd05c4)**

* `src/platform/vita_present.cpp` (`kb_edit_draw`): slots remember their
  hwnd (`slotH[4]`); a new hwnd resets `liveAt`/`backN`. `liveAt[i]` is
  refreshed only when `g_kb.open` and `h == wx86_child_focus()`, so an old
  dialog's name box is not revived by a new dialog's keyboard.

Build 0.2.3+710a2cfd05c4, VPK 8 546 081 B, md5
`501c6975ba51af84b3d971d4c6e0c72b`, 0 errors, 0 warnings. No `env.txt` change.
Not run on hardware for this entry. The next log must show no box for
`0x042010a0` on the Save Game screen, a box for `0x04201690` once letters are
typed, and a save file in `savegame\*.gam`.

---

### 41.46 Build 0.2.3+1e5f960415a0: bind box to keyboard session, click reopens

Log 16:06 (`boot_progress.txt`): minimap OK (`mini=146/405`). Save still failed
the same way: Save Game opens at 78 s with edit `0x04201690` (empty), keyboard
auto-opens at 78 s, ENTER at 105 s with 0 characters, "You must enter a name"
at 105 s; `edit: boite retiree hwnd=0x042010a0 (duree max 3 s)` at 109 s and
the screenshot still shows the old "qq" box (`disp_1`), while the raw game
image (`src_1`) has no box. The 15:53 build had no log line that identifies
itself, so this log cannot prove which VPK ran.

**Changes (build 0.2.3+1e5f960415a0)**

* `src/platform/vita_present.cpp`: `g_kb_edit_hwnd` set in `kb_open_now()` from
  `wx86_child_focus()`; logs `clavier: champ actif 0x%08x` (8 max).
  `kb_edit_draw` retires and skips any child `h != g_kb_edit_hwnd`; only that
  edit child can become live. Startup logs `present: build %s` to prove the
  installed VPK.
* Click/tap inside the focused edit child rect (`kb_open_for_edit_hit`, game
  pixels) opens the keyboard again and clears the 3 s close guard; logs
  `clavier: ouverture par clic dans le champ`. Wired to `lmb_update()` and
  `touch_tick()` taps.
* `src/runtime/win32_shims_user32_d2.cpp`: `SetFocus` logs focus changes
  (`edit: focus 0x%08x -> 0x%08x (hwnd=0x%08x)`, 16 max).

Build 0.2.3+1e5f960415a0, VPK 8 546 733 B, md5
`530fc296156c2609577dbc6107166c6a`, 0 errors, 0 warnings; strings
`present: build %s`, `clavier: champ actif`, `clavier: ouverture par clic`,
`edit: focus 0x` in the eboot. No `env.txt` change. Not run on hardware for
this entry.

## §41.47 Save writes a file, but Saved Games list stays empty (2026-12-16)

Hardware log (build `0.2.3+1e5f960415a0`): the name flow works. Save Game opened
the edit child `0x04201690`, typed 3 chars, ENTER relayed WM_KEYDOWN 0x0d,
`GetWindowTextA -> 3 caractere(s)`, "Saving game..." shown, and the game opened
`qqq.gam` for write:

* `[106.00s] file W qqq.gam disp=2 -> h=81000057`
* `[107.00s] file C qqq.gam h=81000057 (ouverts=5)` — no write error logged.
* `[121.00s] find: « savegame\*.gam » -> 0 entree(s) AUCUNE` — Saved Games empty.

Cause: `do_create_file`'s write branch (`kernel32_files.cpp`) flattens every
guest write to `g_writeRoot + "/" + basename` (= `ux0:data/AOE/save/qqq.gam`).
`FindFirstFileA` (`tools/rt_boot.cpp`) keeps the guest directory part and
resolves `savegame` under each root: `g_dataRoot/savegame` (= `ux0:data/AOE/SAVEGAME`,
1 entry, no `.gam` match) and `g_writeRoot/savegame` (does not exist). So the
written save is never listed. Reads already fall back to the basename in
`host_path()`, so only the listing misses it.

Fix:
* `tools/rt_boot.cpp` `FindFirstFileA`: when the last component of the guest
  directory is `savegame` (case-insensitive), also scan `g_writeRoot` itself
  with the wildcard, adding names there (dirs vector records the host dir used
  for size/FindNextFileA).
* `src/runtime/kernel32_files.cpp`: diagnostics for next run — `.gam` write
  open logs full guest path and host path (`save: ouverture %s disp=%u -> %s`,
  8 max); WriteFile accumulates bytes per `.gam` handle; CloseHandle flushes
  and logs `save: ferme <host path> ecrit=<bytes> taille=<file size>`.
  `is_gam_path()` helper and `g_gamW` map at file scope.

Build 0.2.3+762a94884784, VPK 8 548 907 B, md5
`d1e9e3fd4ba0f570b51900c07bad7b59`, 0 errors, 0 warnings; strings `save: ouverture`,
`save: ferme` present in eboot. No `env.txt` change. Not run on hardware for
this entry.

## §41.48 Scenario Instructions: one GDI palette table for every handle (2026-12-16)

Hardware log 17:01 (build `0.2.3+762a94884784`): Saved Games now lists the saved
game (user confirms). The copied `boot_progress.txt` is only 110 lines and ends
at `[3.00s] pathcache: sous-dossier « data\graphics.drs »`; it contains no
Scenario Instructions lines, so the palette calls below are static analysis, not
log evidence.

Symptom (screenshots `disp_1`/`shot_1`/`src_1`): after Settings > Scenario
Instructions > OK, the game returns with the same geometry but wrong colours
(blue/yellow dithered terrain and HUD). That is a palette-table fault, not a
redraw fault.

Static analysis (Ghidra, `empires.exe`):

* `FUN_00421980` caches up to 10 named `HPALETTE`s; `FUN_0045c360` loads a
  `.pal`/`.col` table and calls GDI `CreatePalette`.
* `FUN_0045ced0` merges the current system entries (0..9, 246..255) with the
  new palette entries (10..245) and calls `SetPaletteEntries` on that handle.
* `FUN_0052f4d0` / `FUN_0044a660` / `FUN_0052b8f0` select a cached palette for a
  screen and read it with `GetPaletteEntries`.
* `FUN_004ea880` / `FUN_0052b220` call `SelectPalette` + `RealizePalette` on the
  window DC.

The GDI shim kept ONE global 256-entry table for every `HPALETTE`. Creating the
Scenario Instructions palette therefore overwrote the in-game table. When the
dialog closed, the game selected its cached in-game `HPALETTE` again, but
`GetPaletteEntries` returned the dialog table and `RealizePalette` republished
the same global table, so the screen stayed on the dialog palette.

Fix (`third_party/winx86/src/runtime/win32_shims_gdi32.cpp`):

* each `CreatePalette` handle owns its own 256-entry B,G,R,0 table (64 slots,
  dead slots reused by `DeleteObject`);
* `GetPaletteEntries` reads that handle's table; `GetSystemPaletteEntries`
  reads the display table;
* `SelectPalette` records the handle per DC and returns the previous one;
  `RealizePalette` copies the selected handle's table to the display table and
  publishes it to `ddraw_emul.cpp`;
* `SetPaletteEntries` / `AnimatePalette` write the handle's table, and also the
  display table while that handle is the realized one (or the first palette
  before the first realization);
* diagnostics: `gdi: CreatePalette h=...`, `gdi: palette ecrite h=...`,
  `gdi: RealizePalette ... prec=...` (24 max), and
  `[ddraw] palette GDI recue ... e16=... sum=...` on each distinct table (16 max).

Build `0.2.3+ce542b65ba65`, VPK 8,557,457 B, md5
`b924100b3efc87a0a4bd5f7a0f9e8590`, 0 errors, 0 warnings; strings
`gdi: CreatePalette`, `gdi: RealizePalette`, `gdi: palette ecrite h=`,
`palette GDI recue` present in the eboot. No `env.txt` change. Not run on
hardware for this entry. The next log must show the dialog palette handle
created and realized, then the cached in-game handle realized again
(`prec=<dialog handle>`), with the colours restored.

## §41.49 Select Player list: game0.nfo read/write diagnostics (2026-12-16)

Symptom: on the PC, Campaign opens the Select Player screen with the existing
player (`qqq`, screenshot `select.player.PNG`); on the Vita the same click opens
the New Name Dialog every time, so the player must be created again on each
boot. No full current log is available: `boot_progress.txt` is still the
110-line copy truncated at 3.00 s on build `0.2.3+762a94884784`.

Static analysis (Ghidra, `empires.exe`):

* Campaign button handler in `FUN_004b205f` (0x4b2323): calls
  `FUN_004d83f0([app+4], ...)` and checks the returned count. Count > 0 opens
  the Name Selection Screen (`FUN_004b5b40`); count 0 opens the New Name
  Dialog (`FUN_004b64f0`).
* `[app+4]` is the player/campaign list loaded from `game%d.nfo` at startup by
  `FUN_004d7db0` (called from `FUN_004e5fb0`). File layout: magic `1.00`
  (4 bytes, `DAT_0056196c`), selected index (4 bytes), player count (4 bytes),
  then `count` records via `FUN_004d77e0`. A bad magic or open failure leaves
  count 0.
* New Name Dialog OK path (0x4b6802-0x4b683e): reads the edit text, calls
  `FUN_004d82a0([app+4][4], name)` to append the player, then switches to the
  Campaign Selection Screen. The newly added player exists only in memory.
* `FUN_004e6750` (app shutdown) writes the list with `FUN_004d7ff0` using the
  registry `Game File Number` (`game0.nfo`); it runs only when the game exits
  through its own main-menu Exit path. Closing the app from the Vita system UI
  does not run this path. `FindFirstFileA` is used only when `Game File Number`
  is absent; `CreateFileA` reads `game0.nfo` from `g_writeRoot` first.

Diagnostics added (`src/runtime/kernel32_files.cpp`):

* `nfo: lit <file> taille=<n> tete=<4 hex bytes> sel=<n> joueurs=<n>` when an
  existing `game<N>.nfo` is opened for reading (16 lines max);
* `nfo: ecrit <file> octets=<written> taille=<n> tete=... sel=... joueurs=...`
  on write handle close (the point where the game's Exit save lands);
* `g_nfoW` counts bytes written per handle.

Build `0.2.3+894ae8b6ad5f`, VPK 8,559,210 B, md5
`83e8ded640b7e1c246ea15af01d66fd9`, 0 errors, 0 warnings; strings `nfo: lit`,
`nfo: ecrit`, `joueurs=` present in the eboot. No `env.txt` change. Not run on
hardware for this entry. Test: create a player, return to the Main Menu, choose
the game's own Exit, relaunch, then Campaign. The log must show either
`nfo: ecrit ... joueurs=1` followed by `nfo: lit ... joueurs=1`, or no
`nfo: ecrit` line (Exit path not reached). Read the full log after the game
closes, not while it is running.

## §41.50 Rainbow screen transitions and main-menu Exit (2026-12-17)

Run `boot_progress.txt` of 2026-12-17 09:15 (build `0.2.3+894ae8b6ad5f`,
119 s, ends in gameplay with GAME PAUSED; no Exit click in the log).

Rainbow transitions: §41.48 kept one B,G,R,0 table per palette handle, but
`CreatePalette` mirrored only the FIRST palette into the display table
`g_gdiPal`, because EMPIRES never calls `RealizePalette`. The log shows
`gdi: CreatePalette` at 16/25/51/80/109 s and no `gdi: RealizePalette` line;
`ddraw_note_gdi_palette` fired only at 16 s (boot palette e16=e3f7ff).
Each screen change leaves the DDraw palette briefly at 1/256 entries and
`present_surface` falls back to the GDI table (`palette ecran: source=GDI
entrees DDraw=1/256 GDI=255/256` at 51/73/76/79/80/81/90/109/113 s), so the
new screen's pixels were shown with the boot palette -> rainbow.

Fix (`third_party/winx86/src/runtime/win32_shims_gdi32.cpp`): while no palette
is realized, every `CreatePalette` copies its table to `g_gdiPal`, sets
`g_gdiActivePal`, and calls `gdi_publish_palette()`; `SetPaletteEntries`
mirrors when `hpal == g_gdiActivePal`. After the first `RealizePalette` the
old behaviour is unchanged. `D2_PAL_GDICREATE=0` restores the old
first-palette-only mirror.

Main-menu Exit: static path from the menu handler `FUN_0042a77f` ->
`FUN_004e9400` -> `SendMessageA(hwnd, WM_CLOSE)` -> app WndProc
`FUN_004e9880` case 0x10 -> virtual `[app+0xec]` = `0x4ea970` ->
`[app+0x120]` = `0x4937b0` (cleanup, returns 1) -> `DefWindowProcA(hwnd,
WM_CLOSE)`. On Windows `DefWindowProcA(WM_CLOSE)` destroys the window and
sends `WM_DESTROY` (0x2); the app's `WM_DESTROY` handler `[app+0xf0]` =
`0x4ea9b0` calls `PostQuitMessage(0)`. The generic `DefWindowProcA` shim
returned 0 without any message, so no `WM_DESTROY`, no `PostQuitMessage`, and
the game stayed open. The log contains no click on Exit (304,390) and no
`pompe: PostQuitMessage` line; this cause is from static analysis.

Fix (`src/runtime/win32_shims_aoe.cpp`): re-register `DefWindowProcA` (this
unit installs last) so `WM_CLOSE` on the main window synchronously relays
`WM_DESTROY` to `g_wndProc` through `guest_call_stub`; all other messages and
all other windows keep returning 0.

Build `0.2.3+3ade4b943c74`, VPK 8,560,231 B, md5
`9e44601f133b3a2e39ca573ca4c77156`, 0 errors, 0 warnings; strings
`DefWindowProcA(WM_CLOSE)`, `D2_PAL_GDICREATE` present in the eboot. No
`env.txt` change. Not run on hardware for this entry. Test: launch, watch a
screen transition (no rainbow), create a player, return to Main Menu, choose
Exit. The game must close on its own; the log must show
`win: DefWindowProcA(WM_CLOSE) ... -> WM_DESTROY`, then
`pompe: PostQuitMessage(code=0x00000000) -> WM_QUIT`, then `nfo: ecrit
game0.nfo ... joueurs=1` and the clean exit lines. If colours still break
during a transition, set `D2_PAL_GDICREATE=0` in `env.txt` to confirm that
part reverses.

## §41.51 Random Map: tooltip and in-game menu colours (diagnostics, 2026-12-17)

Run `boot_progress.txt` of 2026-12-17 10:21 (build `0.2.3+3ade4b943c74`, 851 s,
Single Player -> Random Map -> Start Game, in-game Menu opened at 831 s, one
screenshot burst at 838 s). Transitions and main-menu Exit are not in this run.
Player report: tooltip colours wrong and in-game Menu wrong in Random Map;
Campaign is fine.

Log facts:
* only three GDI palettes are created in the whole run: 88000100 at 16 s
  (boot, e16=e3f7ff), 88000101 at 25 s (main menu, e16=080800), 88000102 at
  31 s (Single Player, e16=220a01). §41.50 mirrors each one in turn, so the
  display/GDI table stays on 88000102 for the rest of the run;
* in game from 105 s `palette ecran: source=DDraw ... DDraw=255/256 GDI=255/256`
  never changes;
* tooltip at 110 s: `SetTextColor hdc=0x8700031c couleur=000000` (4 shadow
  passes) then `couleur=103373` (main pass); the colour comes from
  `GetPaletteEntries idx=112 -> 733310` inside `FUN_00406890`
  (`[[app+0x48]+8]` HPALETTE, index `[tooltip+0x310]=0x70`);
* in-game Menu text at 831 s: `Quit Game` couleur=00ffff, the other items
  ffffff, black shadow pass; all drawn on DC 0x87000301 (640x480 backbuffer);
* Ghidra static path: `FUN_0052a8c0` is the DirectDraw display wrapper
  (`[app+0x48]`); its +8 is the GDI HPALETTE, +0x24 the IDirectDrawPalette,
  +0x78 the 256-entry table. `FUN_0052b8f0(display, hpal)` sets +8, copies
  GetPaletteEntries(hpal) into +0x78 and pushes it with IDirectDrawPalette::
  SetEntries; `FUN_0052b990` updates +0x78 and the DDraw palette directly.
  `FUN_00421980` caches up to 10 GDI palettes (the CreatePalette caller);
  `FUN_004486c0` sets screen+0x20c to the cached HPALETTE; `FUN_0044a660`
  installs it on the display when it differs.

Cause of the wrong colours is not yet proven: the tooltip colour is read from
a GDI palette handle that may be unknown/zero (shim then answers from the
display table) or a cached palette that differs from the table presented.

Diagnostics added (no behaviour change):
* `win32_shims_gdi32.cpp`: `gdi: GetPaletteEntries h=%08x%s idx=%u -> %06x
  caller=%08x` (`(inconnu)` when the handle is not a shim palette);
* `gdi_text.cpp`: `texte: couleur=%06x -> idx=%d A=... B=... hdc=%08x`
  (16 distinct pairs) - requested colour, chosen index and its entry in both
  mapping tables;
* `ddraw_emul.cpp`: `[ddraw] palette presentee: source=%d 56=%06x 70=%06x
  ff=%06x nz=%d` when the shown palette changes at entries 0x56/0x70/0xff
  (16 max).

Build `0.2.3+4d2d57205546`, VPK 8,561,897 B, md5
`44705afdeca0fd84edd18839378c6734`, 0 errors, 0 warnings; strings
`palette presentee`, `GetPaletteEntries h=`, `texte: couleur=` present in the
eboot. No `env.txt` change. Not run on hardware for this entry.

## §41.52 Random Map: GDI handle collision freed the screen palette (2026-12-17)

Run `boot_progress.txt` of 2026-12-17 12:10 (build `0.2.3+4d2d57205546`,
end in Random Map gameplay, then Campaign in the same session). User report:
Random Map in-game is brown; Campaign is fine.

Log facts (Random Map):
* palette 88000100 created at 16 s (e16=e3f7ff, the interface/UI palette),
  88000101 at 25 s, 88000102 at 35 s (e16=220a01, brown menu palette);
* at 52 s the game enters the map but no `CreatePalette` happens; the
  presented palette stays `56=622602 70=733310` (brown);
* at 63 s the tooltip asks `GetPaletteEntries h=88000100(inconnu) idx=112 ->
  733310` and `texte: couleur=103373 -> idx=112 A=733310`;
* Campaign (191-196 s): `CreatePalette h=88000102 e16=e3f7ff` (same content
  as the 16 s UI palette), then `GetPaletteEntries h=88000102 idx=112 ->
  fefefe`, tooltip `SetTextColor ... fefefe`. Campaign works.

Cause: the 88000100 palette was released by `DeleteObject` while the guest
still held it. Ghidra: `FUN_0045c360` creates palettes (caller
`FUN_00421980`, cache at `0x56d5f8`, refcount release `FUN_00421b10` ->
`DeleteObject`); `FUN_004486c0` stores the current screen palette at
screen+0x20c and reads it with `GetPaletteEntries`; `FUN_0052b8f0(display,
hpal)` sets display+8 and pushes `GetPaletteEntries(hpal)` with entry 0
black / 255 white to the DDraw palette; `FUN_0052a8c0` sets display flags
+0x478/+0x479; the log shows `SetCooperativeLevel(0x11)` + `SetDisplayMode`
so both flags are not 1 and `FUN_0045ced0` (system-entry merge) is skipped.
In this port the GDI shim used overlapping handle ranges: palettes
`0x88000100+slot`, brushes `0x88000080+`, fonts `0x88000021+` (CreateFontA
`0x88000020`), rect regions `0x88000050+`, pens `0x88000040+`. The unbounded
font/region/brush/pen counters reach `0x88000100..` after 128-223 objects;
`DeleteObject` on such a handle calls `gdi_release_pal()` and frees the live
palette. `GetPaletteEntries(88000100)` then takes the unknown-handle
fallback `g_gdiPal` (brown 88000102), so `FUN_0052b8f0` installs the brown
table and every map/UI pixel uses it. In Campaign the game re-creates the
UI palette so the handle is live and the image is correct.

Fix (minimal, revert by restoring the old handle bases):
* `third_party/winx86/src/runtime/win32_shims_gdi32.cpp`: palettes
  `0x88100000+slot`, brushes `0x88200000+`, pens `0x88300000+`,
  CreateFontA `0x88400000`, CreateBitmap `0x88700000+`,
  CreateCompatibleBitmap `0x88780000+`; `DeleteObject` logs
  `gdi: DeleteObject palette h=... caller=...` for a live palette (12 max);
* `src/runtime/win32_shims_aoe.cpp`: CreateFontIndirectA `0x88400001+`,
  CreateRectRgn `0x88500000+`, CreateICA `0x88600000+`.

Build `0.2.3+54a7603f7679`, VPK 8,562,237 B, md5
`b1ef55aa415e4e214afeba5591916bf3`, 0 errors, 0 warnings; string
`gdi: DeleteObject palette h=` present in the eboot. No `env.txt` change.
Not run on hardware for this entry. Expected next Random Map log:
`GetPaletteEntries h=88100000 idx=112 -> fefefe` (no `(inconnu)`), tooltip
`couleur=103373 -> idx=112 A=fefefe`, and no `gdi: DeleteObject palette`
line for 88100000 while the map is open.

## §41.53 Random Map start and quit: guest black-out shown with the GDI mirror (2026-12-17)

Run `boot_progress.txt` of 2026-12-17 13:16 (build `0.2.3+54a7603f7679`,
Random Map start, Menu -> Quit Game -> Yes, Close back to Main Menu; log
ends at 186 s in Main Menu). User report: most Random Map screens are fine
now, but the screen is brown briefly when the map starts and when the game
closes.

Log facts:
* Random Map in game is correct: 58 s `GetPaletteEntries h=88100000 idx=112
  -> fefefe`, `texte: couleur=fefefe -> idx=112 A=fefefe`.
* Map start: at 43 s the guest fades the setup palette (`SetEntries` table
  56=3d1802 70=48200a) and then installs the black-out table (DDraw=1/256,
  index 255 white). From 43 s to 53 s the log shows `palette ecran: source=GDI
  entrees DDraw=1/256 GDI=255/256` and `palette presentee: source=2
  56=622602 70=733310` (the Single Player palette 88100002, the last one
  created at 31 s). At 51 s the first map frame is drawn and blitted
  (`carte 640x480: idx12 ecran=221205 ddraw=000000 | idx146 ...
  ddraw=000000`): the GDI mirror still shows 88100002 (brown) on map pixels
  drawn for the in-game palette 88100000. At 52 s `DeleteObject palette
  h=88100002`; at 53 s DDraw=255/256 with `source=1 56=cf4300 70=fefefe`
  (88100000 installed by the guest through `FUN_0052b8f0`) and the map is
  correct.
* Quit (166 s): `CreatePalette h=88100001` (e16=808080, summary palette) ->
  `source=GDI DDraw=1/256 GDI=255/256`, `source=2 56=312110 70=402a1d`.
  Back to Main Menu (183 s): `CreatePalette h=88100002` (e16=080800, main
  menu palette, same table as 25 s) -> `source=GDI DDraw=1/256 GDI=255/256`.
  In both cases the GDI mirror (new palette) is put on the old frame until
  the guest installs the DDraw palette (166->169 s, 183->185 s).

Cause: `present_surface()` replaced the guest's own black-out table (nz<=1,
`FUN_0052b8f0(display, 0)`, black except index 255 white) with the GDI
mirror whenever its table was complete. That mirror is the last palette
created by `CreatePalette` (§41.50), not the palette of the frame on
screen: at the map start it was still the Single Player palette 88100002
(brown), and at Quit/Close it was the newly created menu palette applied
to the previous frame. A real adapter shows the DDraw table as it is
(black out) until the guest sets the next table; that SetEntries call
re-presents the primary at once through `m_pal_setentries`.

Fix (`third_party/winx86/src/runtime/ddraw_emul.cpp`, `present_surface`):
when the DDraw table has `nz <= 1`, show that table itself (and skip
`pal_hold()` on it, which would fill its 255 holes from the last complete
table; also do not hold a frame in `D2_PAL_SKIP` for `nz <= 1`). A counter
keeps this for the first 8 presents of one black-out; after that the old
GDI fallback applies, so a black-out table that never completes cannot
leave the display black. `D2_PAL_NOPAL=0` restores the old behaviour.
Diagnostic caps raised: `palette presentee` 16 -> 40, `SetEntries` 8 -> 24.
New log line (4 max): `[ddraw] table sans couleur du jeu (nz=%d): affichee
telle quelle 8 image(s) (D2_PAL_NOPAL=0 pour l'ancien repli GDI)`.

Build `0.2.3+0e36d64aef41`, VPK 8,563,150 B, md5
`bb75360e07b5d4d08f91aba1704854d7`, 0 errors, 0 warnings; strings
`D2_PAL_NOPAL`, `table sans couleur` present in the eboot. No `env.txt`
change. Not run on hardware for this entry. Expected next log: at map
start and at Quit/Close `palette ecran: source=DDraw entrees DDraw=1/256`
with `palette presentee: source=1 56=000000 70=000000 ff=ffffff nz=1`
(black out), and no `source=2 56=622602` or `56=312110` in those gaps;
at boot the main menu may show black from 25 s until the guest installs
its palette (29 s). If any brown flash remains, set `D2_PAL_NOPAL=0` in
`env.txt` to confirm the old fallback is the cause.
