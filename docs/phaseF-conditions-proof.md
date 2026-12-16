# Phase F — JSON conditions on Fallout 4 OG and AE

Scope: `1.10.163` (OG) and `1.11.191`, `1.11.221`, `1.11.240` (AE); static x64 analysis, not an in-game test. All addresses are RVAs, in `.191 / .221 / .240` order unless otherwise specified. Address Library IDs label locations; the machine code below establishes what each location does. The CommonLibF4 fork headers state the layout being tested, not the AE result.

Existing evidence, not redone: [Phase C](phaseC-ae-id-audit.md) for DSD's DataHandler singleton 4796135 and form lookup 2193092; [Phase D](phaseD-dialogue-options.md) for the player singleton 2698073; [Phase E](phaseE-namerefresh-proof.md) for the cell reference array, cell spin lock, worldspace cells and `TESObjectREFR` base object `+0xE0`.

| # / Fact | Fork assumption | AE .191 | AE .221 | AE .240 | Evidence | Verdict |
|---|---|---|---|---|---|---|
| 1. `TESCondition::IsTrue(action, target)` | `1275731/2211989` | `0x768AE0` | `0x768B10` | `0x768E20` | §1 | PROVEN |
| 2. Script function table | `SCRIPT_FUNCTION[819]`, ID 75173 (OG and AE) | `0x2EDF200` | `0x2EDF120` | `0x2EEA120` | §2 | PROVEN (OG `0x36F6DD0` too) |
| 3. Condition item layout and dispatch | `TESConditionItem` size `0x38`; function word `+0x18`; params `+0x20/+0x28`; flags `+0x30`; object `+0x31`; run-on handle `+0x10` | same | same | same | §3 | PROVEN |
| 4. Form by editor ID | fork reads the editor-ID map with its lock | `2193093` | `2193093` | `2193093` | §4 | PROVEN |
| 5. Reference handle | `ObjectRefHandle(ref)` `901626/2188676` | same bytes | same bytes | same bytes | §5 | PROVEN |
| 6. `TESObjectREFR::loadedData` | `+0xF0` | `+0xF0` | `+0xF0` | `+0xF0` | §6 | PROVEN |
| 7. `TESObjectCELL::loadedData` | `+0xD0`, `LOADED_CELL_DATA` with `encounterZone +0x1F0` | `+0xD0` | `+0xD0` | `+0xD0` | §7 | PROVEN |

## 1. TESCondition::IsTrue

The function loads the list head from `[rcx]` and calls the item evaluator (ID 2212009, `0x769DA0 / 0x769DD0 / 0x76A0E0`) for each item. Its first 16 bytes are the same in the three executables: `48 8b c4 53 57 48 81 ec c8 00 00 00 48 8b 19 0f`. DSD checks these bytes (`AeHookBytes::kConditionIsTrue`) before the first call; on a mismatch every entry with conditions stays off and one error line is logged.

## 2. Script function table

ID 75173 resolves into `.data` in all four executables. Each of the 819 entries is `0x50` bytes: name `+0x00`, output `+0x10`, parameter count `+0x22`, parameters `+0x28`, condition function `+0x40`. In all four executables:

- `output == 0x1000 + index` holds for 819 of 819 entries.
- 479 entries have a condition function.
- Entry 0 is `GetWantBlocking` (`0x1000`), entry 1 `GetDistance`, entry 59 `GetStageDone` (2 parameters), entry 72 `GetIsID` (`0x1048`, 1 parameter of type 21 = object).
- Entry 818 is the end marker (`ADD NEW FUNCTIONS BEFORE THIS ONE!!!`, `0x1332`) with no condition function.

`SCRIPT_PARAMETER` is `0x10` bytes: name `+0`, type `+8` (int32), optional `+0xC`. DSD checks entries 0, 72 and 818 at run time before it compiles any condition.

## 3. Condition item layout and dispatch

In the item evaluator (ID 2212009):

- `lea r13, [rsi + 0x18]` then `movzx eax, word ptr [r13]` reads the function word.
- The dispatch is `mov r10, qword ptr [rdx + rcx*8 + table+0x40]` (`0x2EDF240 / 0x2EDF160 / 0x2EEA160`): the function word is the table **index** (the address scales it by `0x50`), not the `0x1000` output code.
- `mov rbx, qword ptr [rsi + 0x20]` and `mov rsi, qword ptr [rsi + 0x28]` read the two parameters.
- `movsx ecx, byte ptr [rsi + 0x30]` reads the flag byte (bit 0 OR, bits 5-7 comparison).
- `movzx r8d, byte ptr [rcx + 0x31]` reads the subject (`CONDITIONITEMOBJECT`).

This matches the fork's `TESConditionItem` (next `+0`, data `+8`). The `TESCondition` and `TESConditionItem` destructors are trivial, so DSD allocates the items once per load and never frees them.

## 4. Form by editor ID

Engine function 2193093, `TESForm*(const BSFixedString&)`, reads the editor-ID form map (ID 4796466) under its lock (ID 4796477) and hashes with 2267895. DSD checks its first `0x40` bytes (`AeHookBytes::kFormByEditorID`, relocated operands masked) before use; on OG it uses the fork's `GetFormByEditorID`.

## 5. Reference handle

`ObjectRefHandle(TESObjectREFR*)` (ID 2188676, `rcx` = output handle, `rdx` = reference): the fork and the AE-specific CommonLibF4 agree, and the first `0x40` bytes are the same in the three executables (`AeHookBytes::kGetRefHandle`). DSD creates a handle only for a condition whose subject is a named reference.

## 6. TESObjectREFR::loadedData

The `TESObjectREFR` vtable (RTTI `.?AVTESObjectREFR@@`, `0x249CBC8 / 0x249CBC8 / 0x24A4C28`) slot `0x8C` (`Get3D`, `0x50D990 / 0x50D9A0 / 0x50DCC0`) reads `[rcx+0xF0]` and then `[rax+8]` (the 3D pointer of the loaded data). The periodic name scan treats a reference as loaded when this pointer is not null.

## 7. TESObjectCELL::loadedData

`TESObjectCELL::GetEncounterZone` (fork `RelocationID(1414637, 2200242)`; `0x4C9130 / 0x4C9140 / 0x4C9460`) starts with the same 19 bytes in the three executables: `mov rax, [rcx+0xD0]`; `test rax, rax`; `je`; `mov rax, [rax+0x1F0]`; `ret`. This matches the fork: `loadedData` at `+0xD0` points to `LOADED_CELL_DATA`, whose `encounterZone` is at `+0x1F0`, and the pointer is null when the cell has no loaded data. DSD checks these bytes (`AeHookBytes::kCellGetEncounterZone`); on a mismatch the periodic name scan walks every in-memory cell instead of skipping the cells without loaded data.
