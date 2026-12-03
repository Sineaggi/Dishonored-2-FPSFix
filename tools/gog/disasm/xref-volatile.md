# GOG callers of the hooked functions: volatile registers read after the call

Static scan of the GOG exe (gogmap/xref_volatile.py). For each direct `call rel32` / `jmp rel32` to the function, the
caller is walked from the return address (fall-through and both arms of conditional branches, up to a call/ret/jmp
out, 60 instructions per path) and every read of a volatile register (rcx rdx r8 r9 r10 r11 xmm1-5) before a write
is listed. rax is the return value and is not checked; xmm0 reads are listed as "xmm0(ret?)" (float return).
A listed read means the caller relies on the callee leaving that register unchanged (or reads a value the callee
returns there): a hook that clobbers it would break the caller.

## 0x3C7090 shadow job: 2 direct caller(s)
- jmp at 0x3C72B2 (return 0x3C72B7) in function 0x3C72B0: TAIL JMP (callee returns straight to our caller's caller)
- jmp at 0x3C72C2 (return 0x3C72C7) in function 0x3C72C0: TAIL JMP (callee returns straight to our caller's caller)

## 0x3E56C0 per-view parm setup: 2 direct caller(s)
- call at 0x3458C1 (return 0x3458C6) in function 0x3458A0: ok
- call at 0x3E734F (return 0x3E7354) in function 0x3E6C60: ok

## 0x3D9930 Build_MV_MVP: 2 direct caller(s)
- call at 0x3AC0F9 (return 0x3AC0FE) in function 0x3AC080: ok
- call at 0x3B0646 (return 0x3B064B) in function 0x3AFB40: ok

## 0x3AC830 ModelSurfaceDraw: 37 direct caller(s)
- call at 0x3871EA (return 0x3871EF) in function 0x386E50: ok
- call at 0x387FA1 (return 0x387FA6) in function 0x387DD0: ok
- call at 0x388251 (return 0x388256) in function 0x388020: ok
- call at 0x38916D (return 0x389172) in function 0x3882D0: ok
- call at 0x3898F5 (return 0x3898FA) in function 0x389670: ok
- call at 0x39148A (return 0x39148F) in function 0x390580: ok
- call at 0x395B9C (return 0x395BA1) in function 0x3958A0: ok
- call at 0x3A2C16 (return 0x3A2C1B) in function 0x3A20B0: ok
- call at 0x3A2E09 (return 0x3A2E0E) in function 0x3A20B0: ok
- call at 0x3A2FFD (return 0x3A3002) in function 0x3A20B0: ok
- call at 0x3A32C6 (return 0x3A32CB) in function 0x3A20B0: ok
- call at 0x3A35F6 (return 0x3A35FB) in function 0x3A20B0: ok
- call at 0x3A387A (return 0x3A387F) in function 0x3A20B0: ok
- call at 0x3A3A6B (return 0x3A3A70) in function 0x3A20B0: ok
- call at 0x3B3126 (return 0x3B312B) in function 0x3B2C60: ok
- call at 0x3B331D (return 0x3B3322) in function 0x3B2C60: ok
- call at 0x3B370B (return 0x3B3710) in function 0x3B3400: ok
- call at 0x3B3CA8 (return 0x3B3CAD) in function 0x3B3400: ok
- call at 0x3B3D38 (return 0x3B3D3D) in function 0x3B3400: ok
- call at 0x3B478D (return 0x3B4792) in function 0x3B4400: ok
- call at 0x3B4B65 (return 0x3B4B6A) in function 0x3B47E0: ok
- call at 0x3B4C5F (return 0x3B4C64) in function 0x3B47E0: ok
- call at 0x3B5261 (return 0x3B5266) in function 0x3B47E0: ok
- call at 0x3B63BC (return 0x3B63C1) in function 0x3B58E0: ok
- call at 0x3B644C (return 0x3B6451) in function 0x3B58E0: ok
- call at 0x3B6573 (return 0x3B6578) in function 0x3B58E0: ok
- call at 0x3B6695 (return 0x3B669A) in function 0x3B58E0: ok
- call at 0x3B6A12 (return 0x3B6A17) in function 0x3B58E0: ok
- call at 0x3B7612 (return 0x3B7617) in function 0x3B58E0: ok
- call at 0x3B78FC (return 0x3B7901) in function 0x3B58E0: ok
- call at 0x3B84E3 (return 0x3B84E8) in function 0x3B79B0: ok
- call at 0x3B8863 (return 0x3B8868) in function 0x3B79B0: ok
- call at 0x3B8B2C (return 0x3B8B31) in function 0x3B79B0: ok
- call at 0x3B8F5E (return 0x3B8F63) in function 0x3B79B0: ok
- call at 0x3B972A (return 0x3B972F) in function 0x3B8FD0: ok
- call at 0x3BA354 (return 0x3BA359) in function 0x3B8FD0: ok
- call at 0x3BAEC7 (return 0x3BAECC) in function 0x3BA3B0: ok

## 0x393270 pass task SSAO: 0 direct caller(s)

## 0x3C8240 pass task SCREENSHADOWS: 0 direct caller(s)

## 0x38FFB0 pass task RENDER_WATER: 0 direct caller(s)

## 0x3392A0 shadow draw (0x2BB550 candidate): 4 direct caller(s)
- call at 0x397714 (return 0x397719) in function 0x396200: RELIES ON xmm4
    - xmm4 read at 0x3979BE: `movss xmm4, xmm11`
- call at 0x3ACC0F (return 0x3ACC14) in function 0x3AC830: ok
- call at 0x3CA854 (return 0x3CA859) in function 0x3CA3B0: ok
- call at 0x3CB203 (return 0x3CB208) in function 0x3CACE0: ok

Total call sites with a volatile read after the call: 1

## Notes
- The single flagged site (0x397714 in 0x396200, calling 0x3392A0) is a **false positive**: the "read" is
  `movss xmm4, xmm11` at 0x3979BE, a register-to-register movss that writes the low float of xmm4 and keeps its upper
  bits, which capstone reports as a read of xmm4. Nothing reads xmm4's old value. No caller of any hooked function relies
  on rcx/rdx/r8-r11 or xmm1-5 surviving the call.
- 0x3C7090 (shadow job) is reached only through two 5-byte tail-jump thunks (0x3C72B0, 0x3C72C0), so it returns straight
  to the thunks' callers; no caller code runs between the hook's return and the thunk caller.
- Pass tasks 0x393270 / 0x3C8240 / 0x38FFB0 have no direct callers: each is referenced once by a `lea` in the task setup
  (0x3E4377, 0x3E47C8, 0x3E4B3D) and called through the task's function pointer, like Steam.
- **0x3D9930 Build_MV_MVP callers (complete)**: call 0x3AC0F9 (return **0x3AC0FE**) in 0x3AC080 and call 0x3B0646 (return
  **0x3B064B**) in 0x3AFB40. No other direct call, no tail jmp, no `lea`/qword reference to 0x3D9930 anywhere. Steam has the
  same two (0x319C2E in 0x319BB0, 0x31B7CB in 0x31AD30). GOG 0x3AC080 has one caller (0x3EDCA6 in 0x3EDAF0 = Steam 0x351630's
  twin) and no indirect references, so there is no separate mode-1 clone that calls Build_MV_MVP.
