# Shadow caster draw paths, Steam vs GOG (static, gogmap/shadow_trees.py)

## Direct callers of the shadow draw
### Steam 0x2BB550
- call at 0x308327 in function 0x307530 (GOG twin: 0x396200)
- call at 0x319B52 in function 0x319900 (GOG twin: 0x3AC830)
- call at 0x329079 in function 0x328C60 (GOG twin: 0x3CACE0)
- call at 0x3294B7 in function 0x329120 (GOG twin: 0x3CA3B0)

### GOG 0x3392A0
- call at 0x397714 in function 0x396200 (Steam twin: 0x307530)
- call at 0x3ACC0F in function 0x3AC830 (Steam twin: 0x319900)
- call at 0x3CA854 in function 0x3CA3B0 (Steam twin: 0x329120)
- call at 0x3CB203 in function 0x3CACE0 (Steam twin: 0x328C60)

## GOG 0x396200 (calls 0x3392A0 at 0x397714)
Steam twin by the matcher: 0x307530

## Paths from the Steam shadow job 0x32D4B0 to functions calling the shadow draw (direct calls, depth <= 5)
- 0x32D4B0 -> 0x32EE50 -> 0x32C2A0 -> 0x328C60  (calls the draw)
- 0x32D4B0 -> 0x32EE50 -> 0x32C2A0 -> 0x329120  (calls the draw)
  direct callees of the job: 0x2C5C60, 0x342640, 0x32EE50, 0x32D6E0; indirect calls: 0

## Paths from the GOG shadow job 0x3C7090 to functions calling the shadow draw (direct calls, depth <= 5)
- 0x3C7090 -> 0x3C3560 -> 0x3C31B0 -> 0x3CACE0  (calls the draw)
- 0x3C7090 -> 0x3C3560 -> 0x3C31B0 -> 0x3CA3B0  (calls the draw)
  direct callees of the job: 0x3DC2A0, 0x3C3560, 0x3C4D40; indirect calls: 0

## Are GOG 0x3CACE0 / 0x3CA3B0 reachable from the GOG shadow job?
- GOG 0x3CACE0: REACHABLE by direct calls from 0x3C7090; direct callers: 0x3C33C4(in 0x3C31B0), 0x3C33EC(in 0x3C31B0)
- GOG 0x3CA3B0: REACHABLE by direct calls from 0x3C7090; direct callers: 0x3C3000(in 0x3C2AF0), 0x3C317B(in 0x3C2AF0), 0x3C343C(in 0x3C31B0), 0x3C345A(in 0x3C31B0)
- GOG 0x396200: not reachable by direct calls from 0x3C7090; direct callers: 0x39B2F0(in 0x39AE30)
- Steam 0x328C60: REACHABLE by direct calls from 0x32D4B0; direct callers: 0x32C45E(in 0x32C2A0), 0x32C494(in 0x32C2A0)
- Steam 0x329120: REACHABLE by direct calls from 0x32D4B0; direct callers: 0x32C4F4(in 0x32C2A0), 0x32C523(in 0x32C2A0), 0x32D326(in 0x32CEA0), 0x32D489(in 0x32CEA0)

## Matcher twins of the intermediate functions (all paired both ways)
- Steam 0x32EE50 <-> GOG 0x3C3560 (job -> caster dispatch), Steam 0x32C2A0 <-> GOG 0x3C31B0 (calls both caster loops),
  Steam 0x32CEA0 <-> GOG 0x3C2AF0 (second caller of the 0x329120 / 0x3CA3B0 loop), Steam 0x307530 <-> GOG 0x396200.

## Reading
- Both builds draw shadow casters through the same tree: job -> 0x32EE50/0x3C3560 -> 0x32C2A0/0x3C31B0 -> the two caster
  loops (0x328C60/0x3CACE0, 0x329120/0x3CA3B0; the latter also from 0x32CEA0/0x3C2AF0). Both GOG loops are reachable from
  0x3C7090 by direct calls, so the GOG caster hooks (0x3CB203, 0x3CA854) sit on the right path.
- GOG 0x396200 = Steam 0x307530, the 4th caller of the shadow draw on BOTH builds; it is not under the shadow job on
  either build (GOG caller 0x39B2F0 in 0x39AE30). Steam does not hook it either, so it does not explain GOG's 0.
- The 4 callers of the shadow draw pair 1:1 (0x307530/0x396200, 0x319900/0x3AC830, 0x328C60/0x3CACE0,
  0x329120/0x3CA3B0), which supports GOG 0x3392A0 = Steam 0x2BB550 (the matcher's weak "cand").
- Likely cause of 0 tagged casters on GOG: the call-site argument setup differs. Steam 0x329079:
  `mov r9,[r8+78h]; mov rdx,r15; mov byte [rsp+28h],0; mov [rsp+20h],rax; call 0x2BB550` then `mov rdx,[rbx+rsi+18h];
  mov rcx,r14`. GOG 0x3CB203: `mov ecx,[rdx+78h]; mov rcx,[rbp+30h]; lea rax,[rsp+34h]; mov r8,r10; mov rdx,r15;
  mov byte [rsp+28h],0; mov [rsp+20h],rax; call 0x3392A0` then `mov r9,[rsi+r14+18h]; xor r8d,r8d`. A hook that reads the
  caster/model from a Steam register or from the post-call instructions gets the wrong value on GOG. Compare the full
  listings 0x328C60/0x3CACE0 and 0x329120/0x3CA3B0 in tools/gog/disasm.
