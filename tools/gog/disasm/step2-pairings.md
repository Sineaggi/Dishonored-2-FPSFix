# GOG port step 2: TLS getter and recorder pairings (static)

## GOG 0x325460 (Steam twin 0x2AB040): yes, a TLS read with the index at 0x357B940
- `mov ecx, dword ptr [rip+0x32564CB]` at 0x32546F loads the index from **0x357B940**, then `call [0x1C442D8]` = **TlsGetValue**.
- If null: allocates a 0x10-entry list (0x20010 tag) and stores it with `call [0x1C446D8]` = **TlsSetValue** (same index, 0x325508).
- Steam 0x2AB040 is the same getter but takes the index by pointer (`mov ecx,[rcx]`, rcx = &index, TlsGetValue via 0x1A7E2F8);
  GOG specializes it to the one global. So kSteamShadowIdListTlsRva 0x32D14E0 -> GOG 0x357B940 is right, and the list is
  per-thread (TlsGetValue), as on Steam.

## Static recorders (unmapped by the matcher), paired by the field offsets only they use
| Steam | GOG | evidence |
|---|---|---|
| 0x29A270 depthAlphaLit | 0x31D070 | only pair using +0x220 (also 0x49/0x4B constants) |
| 0x29C600 depthAlphaLit | 0x31DB60 | only pair using +0x230 |
| 0x29E7B0 alphaLit | 0x317230 | only pair using +0x2F0 |
| 0x29F070 alphaLit | 0x317D20 | the remaining one; shares 0x20/0x2C/0x34 |
Medium confidence: whole-function instruction similarity is 0.32-0.43 for all of them (GOG inlines more), so check the
draw-call tail (`call [rax+0A0h]`, then the null test of the model register) in each listing before hooking.

## Shadow static local recorders, paired by the light-list offset they read (view +0x250/+0x260/+0x270)
The three functions are byte-for-byte the same shape on each build except one load:
| Steam | list offset | GOG |
|---|---|---|
| 0x2A2490 | `mov rsi,[r13+0x260]` | **0x322440** (`mov rsi,[rax+0x260]`) |
| 0x2A3080 | `mov rsi,[r13+0x270]` | **0x323440** (`mov rsi,[rax+0x270]`) |
| 0x2A4850 | `mov rsi,[r13+0x250]` | **0x321440** (`mov rsi,[rax+0x250]`) |
High confidence (the only differing instruction in each group, same offsets on both builds).
