# Moving the mods to the GOG exe (2026-12-03)

GOG install: `M:\GOG Galaxy\Games\Dishonored 2\Dishonored2.exe`, SHA-256 C3150F9F...0293, PE timestamp 0x5C050611.
It is the build FPS-fix was originally written for (`kGogLayout`). Same 1.77.9.0 source as Steam, separate link:
object layouts match, code/data addresses do not, and codegen differs (inlining, register allocation), so
there is no fixed delta and many byte signatures change too. No DRM wrapper on either.

Tooling and method: `../../gogmap/README.md`. Per-build header for mods: `../gen/d2_addresses.h` (spec `../gen/README.md`). Outputs:
- `../symbols_gog.csv` - GOG RVA for every address row of symbols.csv (`how` says how it was derived;
  `-` rows say why not). symbols.csv itself is untouched.
- `../../gogmap/steam_to_gog.csv` - the full map (80k functions plus voted globals).
- `../../gogmap/mod_changes.tsv` - every runtime-used address of every mod, with GOG RVA, method, use and meaning.
- `../../gogmap/maprva.py <steam rva>...` - translate anything else.

## Per-mod status (runtime-used address uses mapped / total, after the hand pass)

| Mod | Mapped | Still open |
| --- | --- | --- |
| FPS-fix (Steam-only features) | 26/27 | 0x100840 idCVar ctor (inlined in GOG) |
| Luma rt-reflections | 9/9 | - (sortWater 0x2501400, sortBoatVolume 0x2501360, parm table 0x3592718, renderSortParms copy 0x3BA7628) |
| Luma framework-rtao | 5/5 | - |
| CvarOverrides | 20/23 | 0x8A8830 GetLocalPlayer (inlined), 0xE3CE0 (Run range end) |
| AOMenu, ViewRange | 8/8, 2/2 | - |
| NoToolCheck | 5/5 | - (branches inverted, see below) |
| MantleCamera | 2/3 | 0x7F01E0 does not exist (inlined, see below) |
| CoopMulti | 11/13 | 0x8A8830, 0x8A8BA0 (player getters, inlined) |
| SplitRender | 28/33 | task-count patch sites 0x350311/0x350317/0x3508B8/0x3508BE and the 0x312004 call-sequence check: redesign (see below) |
| D2Tracy / frameprof | 18/21, 90/103 | sort template family 0x335360..0x33A810 (siblings score alike), 0x2C5D50 render job runner, 0x158570 job wait, 0x31C777 range check |
| Co-op probes | 76/104 | probes only |
| D2TestIsolation | no exe addresses | |

## GOG behaves differently (renaming the address is not enough)
- **Inlining.** GOG inlines several small functions that Steam calls:
  - GetLocalPlayer 0x8A8830 / 0x8A8BA0. Mods should compute it from gameLocal + 0x3130B0 the way the callers do.
  - The idCVar constructor 0x100840. Its statics are filled in place.
  - The mantle pitch scale 0x7F01E0.
  - Render-pass task creation 0x2C2960, which is set up in place in 0x3E32B0.
  - Render parm lookup 0x3105B0.
- **MantleCamera.**
  - KeepViewPitch: the jne is at 0x9DA748 (bytes 75 6C).
  - FullPitchRange: there is no call to redirect. Hook the 5-byte `mov edx,6` at 0x9DA7B1 and do the copy there: [rcx+251C0] = [rcx+251A4], with rcx = [rsi+310].
- **NoToolCheck.** GOG inverts both exits to `jne` toward the error path, at 0x40C887 (75 2B) and 0x40C899 (75 51). The patch becomes 90 90 instead of je->jmp.
- **SplitRender.**
  - The FORWARD_WORLD and SORT tasks are created in place. The task function goes to [task+0xD8], index ebp to +0xF8, and count r15d (shared, 1) to +0xFC:
    - FORWARD_WORLD: lea 0x3A3AC0 at 0x3E48FD, count store at 0x3E4911.
    - SORT: lea 0x3D1710 at 0x3E3C87, count store at 0x3E3C9B.
  - There is no `lea r8d,[r9-1]` to patch, so splitting needs a different mechanism.
  - The record functions take 3 arguments in GOG (no r9 mode):
    - worldOpaque 0x315D10
    - wind 0x316720
    - decal 0x3191E0
    - listX 0x319BF0
  - Return addresses are 0x3A26CC, 0x3A26E5, 0x3A2725 and 0x3A2780.
  - The Opaque hook's `mode != 0` test must go, because it reads garbage there.
- **Debug names.** The GOG exe has no ARK_RENDERPASS_* task-name strings.
- **Game pointer.** FPS-fix's GOG gamePointerRva 0x288D608 is a field near idCommonLocal (0x288BC60 + 0x19A8). The Steam `game` global 0x39A5290 maps to GOG 0x2710D68. Both appear to reach idGameLocal.

Every mod already byte-checks before patching (except Luma's sort reads, CoopMulti's 6 unchecked
calls/reads, frameprof phases cvars and helper's 0x25B2458 write), so on the GOG exe today they log and
disable themselves rather than corrupt anything. FPS-fix selects its layout by SHA-256 and already runs.

## Proposal: resolve addresses per exe, not by fudge
1. One shared generated header (for example `re-corpus/gen/d2_addresses.h`) built from symbols.csv +
   symbols_gog.csv: a `D2Build` enum chosen at startup by SHA-256 (or PE timestamp + SizeOfImage), and
   one named entry per address with both builds' RVA and the expected bytes read from each exe by the
   generator. Mods switch from literals to names; unknown build -> feature disabled, as now.
2. Names, not numbers, where the engine offers them: cvars by name (walk the static cvar list or
   cvarSystem->Find), vtables by RTTI class name, strings by content. These need no per-build table at all.
3. Byte signatures stay as the safety check, but come from the generator per build instead of being
   hand-typed (rip displacements and registers differ between builds).
4. FPS-fix keeps its own `GameBuildLayout` tables (owned by the FPS-fix thread); fill the missing GOG fields
   from mod_changes.tsv rows with mod = HighFPSFix.
