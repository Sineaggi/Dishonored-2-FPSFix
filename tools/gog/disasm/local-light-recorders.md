# Local-light static shadow recorders: callers and reachability (static, FPS-fix thread)

## Steam 0x2A2490 / GOG 0x322440
- Steam 0x2A2490: direct callers call 0x32D26F in 0x32CEA0; lea refs none; data refs none; from shadow job 0x32D4B0: 0x32D4B0 -> 0x32D6E0 -> 0x32D940 -> 0x32CEA0 -> 0x2A2490
- GOG 0x322440: direct callers call 0x3C2F6A in 0x3C2AF0; lea refs none; data refs none; from shadow job 0x3C7090: 0x3C7090 -> 0x3C4D40 -> 0x3C4110 -> 0x3C2AF0 -> 0x322440

## Steam 0x2A3080 / GOG 0x323440
- Steam 0x2A3080: direct callers call 0x32D242 in 0x32CEA0; lea refs none; data refs none; from shadow job 0x32D4B0: 0x32D4B0 -> 0x32D6E0 -> 0x32D940 -> 0x32CEA0 -> 0x2A3080
- GOG 0x323440: direct callers call 0x3C2F42 in 0x3C2AF0; lea refs none; data refs none; from shadow job 0x3C7090: 0x3C7090 -> 0x3C4D40 -> 0x3C4110 -> 0x3C2AF0 -> 0x323440

## Steam 0x2A4850 / GOG 0x321440
- Steam 0x2A4850: direct callers call 0x32D29C in 0x32CEA0; lea refs none; data refs none; from shadow job 0x32D4B0: 0x32D4B0 -> 0x32D6E0 -> 0x32D940 -> 0x32CEA0 -> 0x2A4850
- GOG 0x321440: direct callers call 0x3C2F92 in 0x3C2AF0; lea refs none; data refs none; from shadow job 0x3C7090: 0x3C7090 -> 0x3C4D40 -> 0x3C4110 -> 0x3C2AF0 -> 0x321440

## Steam 0x2A3C70 / GOG 0x324440 (sun, for comparison)
- Steam 0x2A3C70: direct callers call 0x32C5FE in 0x32C2A0; lea refs none; data refs none; from shadow job 0x32D4B0: 0x32D4B0 -> 0x32EE50 -> 0x32C2A0 -> 0x2A3C70
- GOG 0x324440: direct callers call 0x3C353E in 0x3C31B0; lea refs none; data refs none; from shadow job 0x3C7090: 0x3C7090 -> 0x3C3560 -> 0x3C31B0 -> 0x324440

