# Age of Empires II - The Age of Kings on PS Vita

This tree is the **Age of Empires II - The Age of Kings** port on the D2Vita
Win32/x86 runtime. It launches the Age of Kings `EMPIRES2.EXE` through the
existing PE loader, import bridge, dynarec and Win32 shims. It is derived from
the Age of Empires - Gold Edition port (`AOE.RISE.ROME`), which stays unchanged.

## Factory defaults

| Item | Value |
|---|---|
| Guest executable | `ux0:data/AOE2/EMPIRES2.EXE` |
| Data / save / log root | `ux0:data/AOE2/` |
| VPK | `build-vita/aoe2.aok.vpk` |
| Version / build ID prefix | `1.0.0` (`1.0.0+<12 hex>`; app version `01.00`) |
| Title ID | `AOE200001` (9 characters: `XXXX#####`) |
| App name | `Age of Empires II - The Age of Kings` |
| LiveArea assets | `sce_sys/icon0.png`, `sce_sys/livearea/contents/bg.png`, `startup.png` |

`D2_RUNEXE` still overrides the executable. `D2_*` flag names are legacy and stay
compatible with `env.txt`.

## Confirmed game edition and executable

Source files: the user's 1999 CD at `C:\Users\Herbert\Desktop\AOE2`
(`GAME\EMPIRES2.EXE`, `GAME\LANGUAGE.DLL`, `GAME\DATA\EMPIRES2.DAT`,
`SYSTEM\FONTS\`). The cabinet `GAME\EMPIRES2.CAB` (Microsoft Cabinet, LZX,
534 files, 92,134,104 bytes) was extracted with Windows `expand.exe` to
`C:\Users\Herbert\Desktop\AOE2_INSTALLED` (outside this repository).

Static facts from `GAME\EMPIRES2.EXE` (PE header and string scan):

- Size 2,560,000 bytes, dated 22 Sep 1999; PE32, machine 0x14c (x86).
- Image base `0x00400000`; entry point RVA `0x00020081`; 7 sections.
- DllCharacteristics `0x0000`: the relocation-stripped flag is **not** set
  (unlike the Gold Edition `EMPIRESX.EXE`).
- Version resource: `InternalName` `EMPIRES2`, `OriginalFilename`
  `EMPIRES2.EXE`, `ProductVersion` `2.0`, `LegalCopyright`
  "Copyright © Microsoft Corp. 1999".
- Strings: `Age of Empires II`, registry key
  `Software\Microsoft\Microsoft Games\Age of Empires\2.0`,
  `language.dll`, archives `gamedata.drs`, `interfac.drs`, `terrain.drs`,
  `graphics.drs`, `sounds.drs`, MIDI pattern `%smusic%d.mid` and stream names
  `stream\music%d.mp3` / `stream\music%d.wav`.

## Expected `ux0:data/AOE2/` layout

The game data is not in the repository. Use files from a legitimate Age of
Empires II: The Age of Kings install; the runtime resolves names
case-insensitively. Layout observed from the extracted cabinet and the CD:

```
ux0:data/AOE2/
  EMPIRES2.EXE      Age of Kings executable (launched by default)
  language.dll      game strings/resources (loaded with LoadLibraryA)
  EMPIRES2.DAT      from GAME\DATA\EMPIRES2.DAT
  DATA/             gamedata.drs, graphics.drs, interfac.drs, sounds.drs,
                    terrain.drs, empires2.dat, list.cr, BLKEDGE.DAT,
                    TILEEDGE.DAT, FilterMaps.dat, LoQMaps.dat,
                    PatternMasks.dat, STemplet.dat, blendomatic.dat,
                    lightMaps.dat, shadow.col, view_icm.dat, Load/
  Sound/            scenario/ and terrain/ MP3 folders (from the cabinet);
                    stream/ (CD: BRITISH.MP3, TOWN.MP3, ...)
  AVI/              AGE2.AVI, ESLOGO.AVI, MSLOGO.AVI (stubbed by default)
  SYSTEM/FONTS/     ARIALN.TTF, GEORGIA.TTF, ... (from the CD)
  AI/, Campaign/, History/, Learn/, SaveGame/, Scenario/, Taunt/
  env.txt, controls.txt, registry.txt, save/
```

The runtime still reads `languagex.dll` when the guest loads it; the base
Age of Kings copy has only `language.dll`.

## Music format (MP3, no MIDI)

Age of Empires II has no MIDI music. The CD `GAME\SOUND\STREAM\` folder and
the cabinet `Sound\` folder hold MP3 files (`BRITISH.MP3`, `TOWN.MP3`,
`CREDITS.MP3`, `Sound\scenario\*.mp3`, `Sound\CAMPAIGN\*.MP3`). EXE strings:
`stream\music%d.mp3`, `stream\lost.mp3`, `stream\won1.mp3`,
`stream\won2.mp3`. Files seen in the sample headers: MPEG1/2 Layer III,
44.1 kHz or 22.05 kHz, mono or stereo, 112 to 320 kbps.

`src/runtime/midi_player.cpp` handles `.mp3` elements passed through
`MCI_OPEN`: `open()` checks the file and registers the host path (limit
32 MB); the bytes are read, the duration scanned from frame headers and the
stream decoded frame by frame with minimp3 (`src/runtime/minimp3.h`, CC0) on
the audio thread (`mp3_service_pending`, called from `mix()`), resampled
linearly to the mixer rate and added like the synthesizer. Reading on the
audio thread, not inside `MCI_OPEN`/`MCI_PLAY`, is what keeps the game from
freezing while a track loads. `MCI_PLAY`, `MCI_SEEK`, `MCI_PAUSE`,
`MCI_RESUME`, `MCI_STOP`, `MCI_STATUS` and `MCI_CLOSE` work on the same state
as MIDI. Host check: minimp3 decoded 5 real files (BRITISH, TOWN, scenario b1a
mono, CAMPAIGN C1S1, CREDITS) and the scanned duration matched the decoded
duration (4.26 s, 105.32 s, 6.71 s, 92.00 s, 217.57 s).

## In-game CD music path (EMPIRES2.EXE 2.0)

The 2.0 music manager picks a backend at startup: CD audio (type 1, the
default), MIDI (type 2) or `Sound/stream` files (types 3/4). It keeps CD
audio only when `MCI_STATUS(NUMBER_OF_TRACKS)` answers at least 2 (check at
0x41e448). On that path the guest opens the device without a file, asks for
the track count, then plays a RANGE with one `MCI_PLAY` whose `MCI_FROM` /
`MCI_TO` low bytes are TMSF track numbers: track 1 is the data track, music
is tracks 2..N, `MCI_TO` is the track after the last one, and the CD device
chains the tracks by itself and sends ONE `MM_MCINOTIFY` at the end of the
range (the guest restarts the playlist if its loop flag at +0x240 is set).

`src/runtime/win32_shims_aoe.cpp` (build 31, 2026-12-22) answers that with
user files: `ux0:data/AOE2/music/music<T-1>.mp3` (or `.mid`) is CD track T.
`cd_scan_tracks()` counts consecutive files `music1..musicK` (up to 98) and
returns K+2 tracks; with no file it returns 0 and the guest falls back to
its stream path exactly as before. The extra track is virtual: the guest's
normal music start (Blank Screen, `0x5b9eae`) calls `Play(2, N-1)` and the
volume-change path (`0x448e96`) calls `Play(2, N)`, so with N = K+1 the first
range stopped one file early (2 files: `piste 2..2`, music1 repeated
forever, build 34 log at 63 s and 272 s). With N = K+2, 2..N-1 is
2..K+1 = music1..musicK. `cd_open_track()` refuses K+2 and the range ends
with the normal notify. `MCI_STATUS` item 3 returns the count, item 2
returns TMSF packed position while CD is active, `MCI_PLAY` opens the first
track and arms the notify, and `aoe_mci_poll()` (called from the message
pump) opens the next track on each natural end until the range ends, then
posts `MM_MCINOTIFY` (0x3B9, wParam 1).

Hardware log 2026-12-22 (build 31): `musique: dossier music/ : 1 fichier(s)
-> 2 piste(s) CD`, `MCI_STATUS item=0x3 -> 0x2`, `MCI_PLAY CD piste 2..2 ->
music1`, then `musique: etat ... music1.mp3 t=.../203.1 s mp3=1 joue=1` at
real speed for the whole match (76.8 s logged). That run also showed the
open reading the 8.8 MB file inside `mciSendCommandA` (a 6 s freeze); build
32 moved the read to the audio thread. Build 34 log (2026-12-22): MP3 loaded
on the audio thread with no freeze (`en attente` 63 s, `charge` 68 s), 3
music tracks reported, `MM_MCINOTIFY` sent at 272 s and the guest restarted
`Play(2, 2)`; the range was one track, so music1 repeated. Build 35 reports
K+2 tracks so the guest range covers every file. Track change (range > 1
track) is still untested.

## Port changes relative to the Gold Edition tree

Mechanical identity rename (approved before editing): `AOE200001` title ID,
`Age of Empires II - The Age of Kings` app name, `aoe2.aok.vpk`, data root
`ux0:data/AOE2/` (and `C:\AOE2\` guest paths), `EMPIRES2.EXE`, registry key
`Software\Microsoft\Microsoft Games\Age of Empires\2.0`, MIDI CD fallback
`C:\AOE2\midi\music<N>.mid`, `C:\AOE2\sound\music<N>.mid`,
`C:\AOE2\music<N>.mid`.

Gold-specific static analysis notes (addresses such as `FUN_0041f900`,
`DAT_00585e88`, `.text` size, `IMM32.dll!ImmNotifyIME`) are kept from the Gold
port and have **not** been re-verified against `EMPIRES2.EXE` yet. Runtime
adaptations not yet done: AVI codec (`AGE2.AVI` / `ESLOGO.AVI` / `MSLOGO.AVI`),
DRS loading and UI/cursor behaviour in `EMPIRES2.EXE`. MP3 music playback is
implemented and was seen working on hardware (2026-12-22, see "In-game CD
music path").

JIT pool, 2026-12-22: the kernel caps the WHOLE VM domain of a process at
16 MiB, not each block: a 16 MiB `sceKernelAllocMemBlockForVM` succeeds and
every later request fails with 0x80024B0B down to 1 MiB, even with 38 MiB of
free user memory. `mman_vita.c` now takes the next segment from kubridge
when it is loaded (`kuKernelMemReserve` + `kuKernelMemCommit` RWX, cache
flush through `kuKernelFlushCaches`); without kubridge the pool stays at
16 MiB and `dynablock.c` recycles old blocks when it fills. Not yet seen on
hardware. Build 33 crashed at the first kubridge call (console error
`C2-12828-1`, log stops at 23 s, no refusal line): the presence test took
the address of the weak stub, which is always non-zero, so the call ran on
a console without the plugin. Build 34 asks the system with
`_vshKernelSearchModuleByName("kubridge")` and logs each kubridge step.

## Verification status

- Static: PE header and string scan of `EMPIRES2.EXE`; cabinet listing and
  extraction of `EMPIRES2.CAB` (534 files, exit code 0).
- Build: `TARGET=vita bash third_party/winx86/build.sh` then
  `bash tools/build_rt_boot_vpk.sh` (use `D2VPK_REBUILD=1` after changing only
  `sce_sys/` images).
- Hardware boot, data layout, registry behaviour, cursor and scroll on a real
  Vita have **not** been verified here; only the user runs the VPK. Static
  findings and build checks are kept separate from hardware logs.
- Hardware log 2026-12-22 (build 31, `boot_progress.txt`): boot, cracktro,
  menus, a skirmish match, save and Restart, game sound and in-game music
  from `ux0:data/AOE2/music/music1.mp3` all ran; no crash and no out-of-arena
  write (`arenefail` stayed 0; one read at `c70001c1` returns zeros).
  Restart at 128 s filled the 16 MiB JIT pool and triggered block eviction
  plus a 3.5 s frame gap.
- Builds 32/33 (run, failed): MP3 read moved to the audio thread (build 32);
  JIT segment 2 through kubridge RWX, `env.txt` duplicate-key skip,
  out-of-arena log names the guest caller (build 33). Build 33 run: log stops
  at 23 s on `file MISS player1.hki` with console error `C2-12828-1`. MVPs
  worked: 3 CD tracks scanned, `OPEN.MP3` stream started, menu drawn.
- Build 34 (run): real kubridge presence test
  (`_vshKernelSearchModuleByName`), kubridge step logging
  (`JIT: kubridge reserve/commit`), no kernel free of a kubridge uid.
  Kubridge is genuinely absent on this Vita; build 34 runs without it.
- Build 35 (run): kubridge notice text changed to Age of Empires II (no
  D2Vita link); CD track count reported as K+2 so the game's Play(2, N-1)
  range covers every file. Log 2026-12-22 17:59: `4 piste(s) CD`,
  `MCI_PLAY CD piste 2..3`, `piste CD 2 terminee -> piste CD 3 (music2)` at
  285 s, music2 loaded on the audio thread at 288 s. Music chain works.

## Performance review (build 35 log, 2026-12-22 17:59)

In match (175-200 s), 10 s window `natif: total=3930026us`:
`IDS_Blt 1.30 s (33%)`, `PeekMessageA 1.28 s (32%)`,
`DispatchMessageA 0.48 s (12%)`, `TextOutA 0.27 s`, then BltFast 0.13 s,
IDS_Lock 0.12 s, GetClipper 0.08 s, LoadStringA 0.06 s. Core 0 (all guest
threads) is 86-98% busy, so the shim bodies are ~45% of the core-0 time;
the rest is translated guest code. Frame cadence 42-49 ms (21-24 fps).
Core 2 (present thread + watchdog) is 47-56% busy; core 1 (audio) 6%.
JIT: pool 16/16 MB, 29 eviction waves, 50.4 MB of ARM emitted for ~21 MB of
distinct code (20,091 blocks) -> re-translation; hitches up to ~230 ms at
the waves in this log. A 32 MiB pool needs kubridge on the device.
Present: 480 KB DIB copy (`d2vita_present`, async path, D2_PRESENTZC=0) and
the 960x544 scale; the 480 KB copy runs inside the pump (present happens in
d2vita_input_tick).

Build 36 (not yet run): keyed blits use typed loops (8/16/32 bpp) instead
of two runtime-length memcpy per pixel (`D2_BLITKEY=0` reverts); a
full-width, unpadded unkeyed blit is one memcpy/memmove of the whole block
(EMPIRES hands its 800x600 work surface to the primary ~63 times/s); the
AoE diagnostic probe runs at tick rate instead of on every 16 ms pump gate;
the D2 pad-snapshot probe stops once the guest is identified as AoE; and
`d2vita_input_tick` measures itself: `input(10s): ticks=.. total=..us
(moy ..) present=..us (.. presents) sonde=..us reste=..us` every 10 s.

## The Conquerors expansion: start note (2026-12-22)

Expansion files from the user: `C:\Users\Herbert\Desktop\AOE2_VITA_DATA\CONQUERORS\`
(`AGE2_X1\`, `DATA\`, `AVI\`, `SOUND\`, `Scenario\`, `Campaign\`, `Random\`,
`History\`, `Taunt\`, `Support\`, `LANGUA_1.DLL`, `DRVMGT.DLL`, `MCP.DLL`,
`STPENUX.DLL`, `EBUEULAX.DLL`).

Static facts on `CONQUERORS\AGE2_X1\AGE2_X1.EXE` (PE header, imports, strings):

- 341,279 bytes, PE32, image base `0x400000`, entry RVA `0x00019FE0`, 7
  sections (`.txt`, `.text`, `.txt2`, `.rdata`, `.data`, `.rsrc`, `.reloc`).
- Imports only KERNEL32, USER32, ADVAPI32, VERSION (about 100 names, no GDI,
  no DDRAW, no WINMM). Version resource: "Age of Empires II Expansion",
  FileVersion 00.07.22.0627. It contains the string `SafeDisc`.
- This is the **SafeDisc 1.x loader**, not the game. The real game is
  `AGE2_X1.ICD` (2,695,213 bytes; PE32, image base `0x400000`, entry RVA
  `0x00216AE1`, sections `.text` 2,254,669 / `THIS_COD` 47,481 / `.rdata`
  218,229 / `.data` 1,216,680 ...). Its `.text` and `.data` are encrypted
  (entropy 7.99 bits/byte, zero `55 8B EC` prologues, import table encrypted),
  so it cannot be loaded or disassembled as is. The SafeDisc runtime files
  sit next to it (`CLCD16.DLL`, `CLCD32.DLL`, `CLOKSPL.EXE`, `DRVMGT.DLL`,
  `MCP.DLL`, `DPLAYERX.DLL`, `00000409.016/.256`, `SECDRV.SYS`).
- The official 1.0c patch also ships a loader of this size (344,863 bytes)
  plus the ICD; a plain `AGE2_X1.EXE` of about 2.6-3.7 MB (as in NoCD or
  Collector's Edition installs) is the unprotected game. The port needs that
  unprotected `AGE2_X1.EXE` before any Conquerors target address can be found.
- Expansion data in `CONQUERORS\DATA`: `gamedata_x1.drs`, `graphics.drs`
  (86 MB), `interfac.drs` (54 MB), `sounds_x1.drs` (12 MB), `Terrain.drs`,
  `GAMEDATA.DRS`, `EMPIRE_1.DAT`, `blendomatic.dat`, `list.crx`, `shadow.col`,
  `view_icm.dat` (the real install merges these into the base `DATA\`).

### Conquerors: unprotected exe received (2026-12-22)

`CONQUERORS\AGE2_X1\AGE2_X1.EXE` is now 2,695,213 bytes = the real Conquerors
1.0 game (the decrypted ICD; the old 341,279-byte SafeDisc loader is in
`AGE2_X1\old`). PE32, image base `0x400000`, entry `0x00216AE1`, 7 sections
(`.text` 2,254,669, `this_cod`, `.rdata`, `.data`, `this_dat`, `inf32dat`,
`.rsrc`), same engine layout as `EMPIRES2.EXE`. Imports: 13 DLLs, 255 names,
same set as the base game (USER32 76, GDI32 28, WINMM 12, DDRAW 1, DSOUND 1,
DPLAYX 3, ole32 4, WSOCK32 4, IMM32 7, MSVFW32 2, VERSION 3, ADVAPI32 4).
Only KERNEL32 differs from `EMPIRES2.EXE`: +CreateDirectoryA,
GetDiskFreeSpaceA, GetFileAttributesA, GetFileSize, GetVersionExA, HeapFree,
HeapReAlloc, HeapSize, SetCurrentDirectoryA; -VirtualLock, -VirtualQuery.
All of these shims already exist in the runtime.

Strings that drive the card layout: `language_x1.dll` (the CD's
`CONQUERORS\LANGUA_1.DLL`, "Age of Empires II Expansion Language File"),
`language.dll` (base), data files `data\graphics.drs`, `data\gamedata_x1.drs`,
`data\sounds_x1.drs`, `data\empires2_x1.dat` (the CD's `EMPIRE_1.DAT`),
`data\gamedata.drs`, `data\interfac.drs`, `data\terrain.drs`,
`data\sounds.drs`; registry `Software\Microsoft\Microsoft Games\Age of
Empires II: The Conquerors Expansion\1.0` (and `...\1.0\EULA`);
music `stream\music%d.mp3` plus per-civ `stream\<civ>.mp3` (aztecs, huns,
mayans, koreans, spanish, ...).

Build 37 changes (launch only, not yet run on hardware):

- `src/platform/d2_boot_config.cpp`: default guest without env.txt is now
  `ux0:data/AOE2/AGE2_X1.EXE`, then `ux0:data/AOE2/AGE2_X1/AGE2_X1.EXE`,
  then `ux0:data/AOE2/EMPIRES2.EXE`. `D2_RUNEXE=...` in env.txt still wins
  (set it to `ux0:data/AOE2/EMPIRES2.EXE` to force the base game).
- `tools/rt_boot.cpp`: when the guest exe sits in a folder named `age2_x1`,
  the data root becomes the parent folder (the PC install layout);
  `GetModuleFileNameA(NULL)` still reports the exe's own path.

Card layout for the expansion (put on `ux0:data/AOE2/`):

```
AGE2_X1.EXE                 (or AGE2_X1/AGE2_X1.EXE)
language_x1.dll             CONQUERORS\LANGUA_1.DLL
DATA\  merge CONQUERORS\DATA\* over the base DATA:
       graphics.drs, interfac.drs, Terrain.drs, GAMEDATA.DRS (overwrite)
       gamedata_x1.drs, sounds_x1.drs, blendomatic.dat, list.crx,
       shadow.col, view_icm.dat (new)
       EMPIRE_1.DAT -> rename to empires2_x1.dat
CAMPAIGN\, Scenario\, SOUND\, AVI\AGE2_X1.AVI\, Random\, History\, Taunt\
       merge CONQUERORS\* (keep the base files too)
```

Build 38 (package identity): the shipped VPK is now `build-vita/aoe2.conq.vpk`
with title ID `AOE200002` and app name "Age of Empires II - The Conquerors",
so it installs beside the base game (`aoe2.aok.vpk`, `AOE200001`). Defaults
live in `tools/build_rt_boot_vpk.sh` (`TITLE`, `APPNAME`, `VPKOUT`); the base
package is `TITLE=AOE200001 APPNAME="Age of Empires II - The Age of Kings"
VPKOUT=aoe2.aok.vpk`. `tools/build_vita.sh` prints the md5 of
`${VPKOUT:-aoe2.conq.vpk}`. The crash-report evidence check accepts both
title IDs (`kD2VitaTitleId`, `kD2VitaTitleIdConq` in `cr_evidence.h`).

### Build 42: base-game fallback root (2026-12-22)

`pc_base_root()` in `src/runtime/path_cache.cpp`: when the data root is
`ux0:data/AOE2/CONQUERORS`, the base root is its parent `ux0:data/AOE2`.
`host_path()` tries it after the Conquerors data root and the write folder
(sub-folder paths such as `data\sounds.drs` resolve to `AOE2/DATA/...`), the
bare-name media fallback scans its sub-folders, and `FindFirstFileA` scans it
last (log suffix `[base]`). The first real boot then found `empires2.exe`
(`find: « empires2.exe » -> 1 entree(s) (racines) [base]`) and reached the
main menu.

### Build 43: Conquerors CD check removed in memory (2026-12-22)

Ghidra + objdump on `CONQUERORS\AGE2_X1\AGE2_X1.EXE`: the method at VA
`0x004201F0` (RVA `0x201F0`) is the CD check. With the single-player branch
it queries registry value `CDPath`, requires `GetDriveTypeA` == 5 (CD-ROM),
then `GetVolumeInformationA` with a volume-label comparison. When it returns 0,
the Single Player branch at `0x004FAAEE` shows message id 2008 ("You must
insert the Age of Empires II: Conquerors Expansion CD..."). Bytes at RVA
`0x20277`: `a1 74 33 68 00 85 c0 74 10 5e b8 01 00 00 00` (flag test; the
`je 0x420290` falls through to `mov eax,1; ... ret 4`). `tools/rt_boot.cpp`
patches the two bytes at RVA `0x2027E` (`74 10` -> `90 90`) in the in-memory
copy before `add_module`, signature-checked so other exes are not touched.
Log line: `conquerors: controle CD retire ...`. The file on the card is not
changed. `GetVolumeInformationA` in `kernel32_fsinfo.cpp` has off-by-one
argument indices (pre-existing, documented there); it did not matter because
the CD check no longer runs.

Build 43 hardware test (2026-12-22): the log shows `conquerors: controle CD
retire`; Single Player, Campaign menu and Standard Game all open without the
CD dialog. Each start attempt fails with `file MISS data\empires2_x1.dat`,
then "The scenario could not be loaded." / "An error occurred while trying
to start the game." Cause: data file name. The Conquerors CD ships
`CONQUERORS\DATA\EMPIRE_1.DAT`; the exe reads `data\empires2_x1.dat`.
Fix: on the card rename `ux0:data/AOE2/CONQUERORS/DATA/EMPIRE_1.DAT` to
`empires2_x1.dat` (also done in the Windows mirror
`AOE2_VITA_DATA/CONQUERORS/DATA/`). No code change needed.

### Build 44: Conquerors heap size and boot-log panel retire (2026-12-23)

Two fixes after the build 43 log with `empires2_x1.dat` renamed (Standard
Game / campaign start):

1. **Heap out of memory -> exit to LiveArea.** `AGE2_X1.EXE` uses `HeapAlloc`
   (the Age of Kings guest did not). The compact heap was 8 MiB
   (`0x00020000..0x00820000`) with the exe image
   (`0x00400000..0x007a4000`) reserved out of it, so only ~4.3 MiB was
   usable. Starting a scenario hit `ALLOC FAIL region=heap req=648 KB
   used=4456 KB largest-free=0 KB`, then the guest called through the null
   results (`[badcall] cible=00000000..`), jumped to `0x000745` and runexe
   returned 0xc0000005. `apply_compact_layout()` in `tools/rt_boot.cpp` now
   gives 24 MiB of heap (24576 Kio) when `D2_RUNEXE` names `AGE2_X1`:
   `HEAP_SIZE=0x01800000`, `VA2_BASE=HEAP_BASE+HEAP_SIZE`, so VA2 shrinks
   to 32.875 MiB (VA 160 + 32.875 = 192.875 MiB; 162 MB was live at the
   menu). The Age of Kings exe keeps the old layout byte for byte.

2. **On-screen log panel stayed over the main menu.** It retired only after
   90 presented frames (`g_bl_frames < 90`), on the start-text line, on
   music, or on the AoE2 menu state. The game presented 6 blank frames by
   29 s and then only a few on menu redraws, the copyright line is not the
   AoK one, music is missing and the AoE2 state probe uses EMPIRES2 offsets.
   `do_scale_and_flip()` in `src/platform/vita_present.cpp` now retires the
   panel (auto mode only) on the first presented frame that is not blank,
   the same sample the DDraw log prints as `non-nuls`. Select still re-shows
   it.

Build 44 VPK `build-vita/aoe2.conq.vpk`, 8,790,943 B, md5
`4cf4252f110c411ce75929fbf0908a43`; `rc=0`. Not yet tested on hardware.

### Build 45: music resolved from ux0:data/AOE2/music/ (2026-12-23)

The guest asks for `C:\AOE2\music\music1.mid` (CD-audio backend scan in
`win32_shims_aoe.cpp`, `cd_scan_tracks`). `host_path()` tried the path under
the data root (`CONQUERORS/AOE2/music/...`) and the base root
(`AOE2/AOE2/music/...`) and missed, because the leading-component drop
checked only the data root's folder name (`CONQUERORS`), not the base
root's (`AOE2`). It then fell back to the bare name at the root and missed
(`file MISS music1.mid`). `src/runtime/path_cache.cpp` now also tries the
path without its first component when that component equals the base
root's own folder name: `C:\AOE2\music\music1.mid` resolves to
`ux0:data/AOE2/music/music1.mid`. The tracks must be in
`ux0:data/AOE2/music/` as `music1.mid`, `music2.mid`, ... (mp3 or midi,
contiguous from 1). No music file is in the Windows mirror yet.

Build 45 VPK `build-vita/aoe2.conq.vpk`, 8,792,168 B, md5
`f7de053afac5cf91d9dabd61fa973722`; `rc=0`. Not yet tested on hardware.

### Build 46: crash and `<empty>` diagnostics (2026-12-23)

Build 45 log: music now works (`pathcache: sous-dossier C:\AOE2\music\music1.mp3
-> ux0:data/AOE2/music/music1.mp3`, `musique: MCI_PLAY CD piste 2..3 ->
music1`), boot log panel retires at 33 s, heap at 6/23 MB, menu, campaign
menu and scenario intro all work. Then the guest asks for one 1.8 GB heap
block: `ALLOC FAIL region=heap req=1884160 KB` and the process dies (Vita
error C2-12828). The old `ALLOC FAIL site:` line scans the stack and lists
stale code addresses too, so it cannot name the caller.

Changes (diagnostics only, no behaviour change):
- `tools/rt_boot.cpp` `alloc_fail_site()`: adds an EBP frame walk of the
  failing thread; the `ALLOC FAIL site:` line now ends with `| ebp: ...`,
  the real return-address chain.
- `tools/rt_boot.cpp` TextOutA log line: adds `src=` (guest string pointer)
  and `ra=` (guest return address of the call). At 32 s the menu draws the
  literal text `<empty>` at x=758 y=5; this text is not in AGE2_X1.EXE or
  the language DLLs, so the next log shows its caller and source module.
  No fix for `<empty>` yet.

Build 46 VPK `build-vita/aoe2.conq.vpk`, 8,793,202 B, md5
`1316d8ee9d9a075fb0c225a3ccd23607`; `rc=0`. Not yet tested on hardware.

### Build 47: hide `<empty>`, crash register dump (2026-12-23)

Build 46 log (new): the guest still asks for 1,884,160 KB from the heap
(1.8 GB) and dies. The EBP frame walk added in build 46 printed nothing on
that refusal (`ALLOC FAIL site:` line has no `| ebp:` part), so the caller is
still unknown. Static look at the stack-scan addresses: `Game+0x12c47f` is in
`FUN_0052c460` (builds a "Dynamically_GeneratedSLP" block:
`malloc(param_2[4] + param_2[1]*8 + 0x40)`), reached from `Game+0x89806` in
`FUN_00489730` (SLP cache load from a DRS object), and `FUN_004def10` (the
"Game Screen" loader: `btngame.shp`, `ico_misc.shp`, `mcursors.shp`, ... the
in-game interface) is the code that runs at this point. The Conquerors DRS
SLP headers in `CONQUERORS/DATA/interfac.drs` parse normally (frame counts
1..176), so the bad size likely comes from a wrong SLP header pointer, not
from the data files. Not proven yet.

`<empty>`: the `ra=` added in build 46 is `Game+0xb6b77` (and `Game+0xb6ba0`
for the shadow), inside `FUN_004b6770`, the generic panel-button draw. That
routine draws the text pointer stored in the panel object
(`param_1[0x69]` / `param_1[0x69 + tab]`). The string lives in the guest
string table at `0x044208e0` (VA block of the Conquerors string table, near
"Single Player" at `0x04424870`); the literal `<empty>` is not in the EXE or
the language DLLs on disk, so the placeholder comes from guest memory. The
top-right panel is an unused label.

Changes:
- `tools/rt_boot.cpp` TextOutA shim: skip the text when it is exactly
  `<empty>` (log the first 4 skips with x/y).
- `tools/rt_boot.cpp` `alloc_fail_site()`: after the frame walk, append
  `| regs eip=... esp=... ebp=... eax..edi` and `| stk:` (top 32 guest stack
  words) and `| ebpraw:` (raw EBP chain pairs, stack range only) to the
  `ALLOC FAIL site:` line. Next refusal log names the failing call and the
  arguments.

Build 47 VPK `build-vita/aoe2.conq.vpk`, 8,793,770 B, md5
`3b139a8364792fdce929219af431e948`; `rc=0`. Not yet tested on hardware.

### Build 48: root cause of the 1.8 GB malloc — OPEN_ALWAYS data files (2026-12-23)

Build 47 log (`boot_progress.txt`, 154 s):
- `<empty>` skip works: `texte: '<empty>' ignore (x=759 y=4)` twice.
- Crash registers: `eax=0e600000 ebx=04442750 ecx=edx... esi=73000040 edi=002928b0`,
  stack `0052c47f ... 00489806 ... 00533ad1`. `edi` is the view object; the
  chain is `FUN_005f18c0` -> `FUN_00489730` (SLP cache, `type = [shape+4] = 0`)
  -> `FUN_0052c460(desc)` with `desc = view[0x3ac]`.
- `FUN_0052c460` reads `desc[1]` (frames) and `desc[4]` (size). The values
  `frames = 0x0e600000` (= `MAIN_STACK_TOP`) and `size = 0` are the TEB at
  guest address 0 (`MAIN_TIB=0`): `TEB+4 = StackBase`. So `desc == NULL`.
- `view[0x3ac..0x3ec]` are the 17 SLP "stemplet" descriptors, zeroed in
  `FUN_005eadb0` and loaded from `DATA\STEMPLET.DAT` by `FUN_005eb2d0`
  (after `DATA\VIEW_ICM.DAT`). They stay zero when the view loader bails out.
- Why: the guest opens RGE data files with `GENERIC_READ|GENERIC_WRITE`,
  `OPEN_ALWAYS` (disp=4). The port's `wantWrite` branch created EMPTY files in
  the save root (`file W TILEEDGE.DAT disp=4`, `file W VIEW_ICM.DAT disp=4`,
  `file W shadow.col disp=4`) instead of opening the shipped data copy, so
  `VIEW_ICM.DAT` read 0 bytes and the 17 stems never loaded.

Changes:
- `src/runtime/kernel32_files.cpp` CreateFileA/W: for disp=3 and disp=4, look
  up the shipped data copy FIRST (`host_data_path`) and open it read-only;
  only when no shipped file exists use/create the file in the save root
  (save/map files still created there).
- `src/runtime/path_cache.{h,cpp}`: new `host_data_path(guest, out)` resolves
  under the data root and base root only (case-insensitive, same rules as
  `host_path` for subdirectories, leading root-name drop, and bare names,
  plus the data/ media subdirs).

Build 48 VPK `build-vita/aoe2.conq.vpk`, 8,796,203 B, md5
`93d95128a5736609702ed3aa967311e7`; `rc=0`. Not yet tested on hardware.

### Build 49: on-screen keyboard opens on Age of Kings campaign screen (2026-12-23)

Build 48 log (`boot_progress.txt`, 454 s, no crash):
- The 1.8 GB `ALLOC FAIL` is gone. `VIEW_ICM.DAT`, `STEMPLET.DAT`,
  `FilterMaps.dat`, `LightMaps.dat`, `PatternMasks.dat` open `ok(ro)` from the
  data folders; Attila 1 starts. `<empty>` is skipped. Music plays.
- New defect: on the Age of Kings campaign screen, a click at 375,80 opens the
  keyboard. At 306 s the Single Player name dialog made an `edit` child
  `0x04201c70` (game rect 105,71 598x21); it was focused and never hidden or
  destroyed in the port's model. At 398 s the port still drew that old name box
  on the campaign screen (`edit: boite dessinee hwnd=0x04201c70`) and
  `kb_open_for_edit_hit()` matched the click inside its old rect
  (`clavier: ouverture par clic dans le champ`). The guest's DestroyWindow was
  the generic no-op shim; a child hidden with ShowWindow(SW_HIDE) also stayed
  live.

Changes:
- `src/runtime/win32_shims_user32_d2.cpp`: `g_childHidden` set (hides child
  from `wx86_child_rect`/`wx86_child_box`); ShowWindow on a system-class child
  records SW_HIDE (clears `g_childFocus`, logs `edit: enfant masque`) or show
  (clears the flag); new `wx86_child_destroy(h)` erases the child from
  `g_childProc`, `g_childRect`, `g_childHidden`, `g_edit`, its `g_winLong`
  slots and clears `g_childFocus`, logs `edit: enfant detruit`.
- `src/runtime/win32_shims_aoe.cpp` (installed last): DestroyWindow calls
  `wx86_child_destroy`.

Build 49 VPK `build-vita/aoe2.conq.vpk`, 8,798,448 B, md5
`2d05f063ddd97305906f11df67db6c08`; `rc=0`. Not yet tested on hardware.

### Build 50: Conquerors cracktro, Xmas theme and new LiveArea assets (2026-12-23)

Changes:
- `src/platform/cracktro_vita.cpp`: game name is now "Age of Empires 2: The
  Conquerors". The rainbow border is unchanged. Added a Christmas theme:
  falling snow, pixel Christmas trees, gold/red/green palette, a
  "MERRY CHRISTMAS!" line, and a Christmas greeting on the last page.
- `src/platform/cracktro_music.cpp`: the built-in track plays the
  "Jingle Bells" melody (public domain) on a bell-like sine voice over the
  same C - Am - F - G arpeggio/bass/drum backing, with sleigh bells on every
  eighth note. Same 125 BPM, 8-bar loop, 44100 Hz stereo BGM port.
- `sce_sys/icon0.png`, `sce_sys/livearea/contents/bg.png`,
  `sce_sys/livearea/contents/startup.png`: new bubble icon, background and
  startup splash. They use the Conquerors cover art with a Christmas snow
  theme and the title "Age of Empires II - The Conquerors".
  `sce_sys/livearea/contents/template.xml`: content-rev bumped to 2.

Build 50 VPK `build-vita/aoe2.conq.vpk` first had md5
`b06ccae8ba5a3a0a29a1eb1b04c9f8d3`; `rc=0`. The VPK holds the new LiveArea
images (md5 checked against disk). Not yet tested on hardware.

### Build 50 fix: VPK install error 0x8010113D (2026-12-23)

The first build 50 VPK failed to install on hardware with error 0x8010113D.
Cause: the new `icon0.png`, `bg.png` and `startup.png` were saved as RGBA
(color type 6). The Vita firmware requires 8-bit indexed palette PNGs
(bit depth 8, color type 3, no alpha) for LiveArea images.

Fix:
- Added `tools/png_to_vita_palette.py` (pure Python, no Pillow): decodes the
  PNG, flattens alpha on the dark background, quantizes to 256 colors with
  median cut and Bayer dithering, and writes an 8-bit palette PNG.
- Converted the three images in `sce_sys/` with that script. New md5:
  `icon0.png` `062517d0a9b30b5551ea7a7b068d0522` (12,306 B),
  `bg.png` `c2e2cf5742b025b0af9a185119dc9895` (99,078 B),
  `startup.png` `d4df11ae3fa815ed10a77682374cf701` (17,191 B).
- Repacked the VPK with `vita-pack-vpk` (same inputs and order as
  `tools/build_rt_boot_vpk.sh`; `eboot.bin` unchanged). Checked the PNGs
  inside the VPK: all three are bit depth 8, color type 3, with PLTE and no
  tRNS; md5 matches disk.

New VPK `build-vita/aoe2.conq.vpk`, 8,718,172 B, md5
`8283d89f0a2df65808ed526ddaf42c29`. Not yet tested on hardware.
