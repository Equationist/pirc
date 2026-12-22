; OPT_LEVEL: -O3
; EXPECT_LIR_CONTAINS: switch.i32
; EXPECT_RET: 42
; Phase 7A: Generalized interpreter switch tail-duplication (with SSA repair for
; live-out bytecode fetch values and shared join blocks) + shared jump-table dedup.

.rodata @bytecode, align 4
    ; Bytecode format: low 4 bits = opcode (0..7), upper bits = payload (val << 4)
    ; 0: ADD payload        (acc += payload)
    ; 1: SUB payload        (acc -= payload)
    ; 2: MUL2 + payload     (acc = acc * 2 + payload)
    ; 3: XOR payload        (acc ^= payload)
    ; 4: ADD_JOIN payload   (goes through shared join block with live-out %inst)
    ; 5: SUB_JOIN payload   (goes through shared join block with live-out %inst)
    ; 6: SKIP_NEXT          (pc += 1 extra word, uses live-out %next_pc)
    ; 7: HALT               (return acc)
    .i32 160    ; op=0, payload=10 -> acc = 10
    .i32 82     ; op=2, payload=5  -> acc = 25
    .i32 68     ; op=4, payload=4  -> join: acc = 25 + 4 = 29
    .i32 53     ; op=5, payload=3  -> join: acc = 29 - 3 = 26
    .i32 6      ; op=6 (skip next)
    .i32 9999   ; skipped!
    .i32 195    ; op=3, payload=12 -> acc = 26 ^ 12 = 22
    .i32 320    ; op=0, payload=20 -> acc = 42
    .i32 7      ; op=7 (HALT) -> return 42
.enddata

; Interpreter loop with bytecode fetch + live-out (%inst, %next_pc) used in cases
; and across a shared join block.
.proc @vm_exec (%code: ptr) : i32, cc "c", noinline
entry:
    jmp dispatch(%code, 0)
dispatch (%pc: ptr, %acc: i32):
    %next_pc = ptr_add.i64 %pc, 4 [inbounds]
    %inst    = load.i32 %pc, align 4
    %op      = and.i32 %inst, 15
    switch.i32 %op, op_halt
        .case 0, op_add
        .case 1, op_sub
        .case 2, op_mul2
        .case 3, op_xor
        .case 4, op_add_join
        .case 5, op_sub_join
        .case 6, op_skip
        .case 7, op_halt
    .endswitch
op_add:
    %p0 = shr.i32 %inst, 4
    %a0 = add.i32 %acc, %p0
    jmp dispatch(%next_pc, %a0)
op_sub:
    %p1 = shr.i32 %inst, 4
    %a1 = sub.i32 %acc, %p1
    jmp dispatch(%next_pc, %a1)
op_mul2:
    %p2 = shr.i32 %inst, 4
    %m2 = shl.i32 %acc, 1
    %a2 = add.i32 %m2, %p2
    jmp dispatch(%next_pc, %a2)
op_xor:
    %p3 = shr.i32 %inst, 4
    %a3 = xor.i32 %acc, %p3
    jmp dispatch(%next_pc, %a3)
op_add_join:
    jmp shared_join(1)
op_sub_join:
    jmp shared_join(-1)
shared_join (%sign: i32):
    %pj = shr.i32 %inst, 4
    %dj = mul.i32 %pj, %sign
    %aj = add.i32 %acc, %dj
    jmp dispatch(%next_pc, %aj)
op_skip:
    %skip_pc = ptr_add.i64 %next_pc, 4 [inbounds]
    jmp dispatch(%skip_pc, %acc)
op_halt:
    ret %acc
.endproc

; Zero-live-out FSM loop reading state from memory (all duplicated switches
; share a single deduplicated jump table on out-of-line backends).
.proc @fsm_run (%st: ptr, %acc: ptr, %n: i32) : i32, cc "c", noinline
entry:
    store.i32 0, %st, align 4
    store.i32 0, %acc, align 4
    jmp loop_hdr
loop_hdr:
    %s = load.i32 %st, align 4
    switch.i32 %s, done
        .case 0, s0
        .case 1, s1
        .case 2, s2
        .case 3, s3
        .case 4, s4
        .case 5, s5
        .case 6, done
    .endswitch
s0:
    %v0 = load.i32 %acc, align 4
    %u0 = add.i32 %v0, 1
    store.i32 %u0, %acc, align 4
    store.i32 1, %st, align 4
    jmp loop_hdr
s1:
    %v1 = load.i32 %acc, align 4
    %u1 = add.i32 %v1, 2
    store.i32 %u1, %acc, align 4
    store.i32 2, %st, align 4
    jmp loop_hdr
s2:
    %v2 = load.i32 %acc, align 4
    %u2 = add.i32 %v2, 3
    store.i32 %u2, %acc, align 4
    store.i32 3, %st, align 4
    jmp loop_hdr
s3:
    %v3 = load.i32 %acc, align 4
    %u3 = add.i32 %v3, 4
    store.i32 %u3, %acc, align 4
    store.i32 4, %st, align 4
    jmp loop_hdr
s4:
    %v4 = load.i32 %acc, align 4
    %u4 = add.i32 %v4, 5
    store.i32 %u4, %acc, align 4
    store.i32 5, %st, align 4
    jmp loop_hdr
s5:
    %v5 = load.i32 %acc, align 4
    %u5 = sub.i32 %v5, %n
    store.i32 %u5, %acc, align 4
    store.i32 6, %st, align 4
    jmp loop_hdr
done:
    %r = load.i32 %acc, align 4
    ret %r
.endproc

.rodata @next_state_tbl, align 4
    .i32 1, 2, 3, 4, 5, 6, 6, 6
.enddata

; Dynamic zero-live-out FSM: IR tail-duplication clones the switch into all 6 backedges
; (7 switch sites in LIR), and backend jump-table deduplication emits ONLY ONE shared
; jump table in .rodata/.text on every out-of-line architecture.
.proc @fsm_dynamic (%tbl: ptr, %st: ptr, %acc: ptr) : i32, cc "c", noinline
entry:
    store.i32 0, %acc, align 4
    jmp loop_hdr
loop_hdr:
    %s = load.i32 %st, align 4
    switch.i32 %s, done
        .case 0, s0
        .case 1, s1
        .case 2, s2
        .case 3, s3
        .case 4, s4
        .case 5, s5
        .case 6, done
    .endswitch
s0:
    %v0 = load.i32 %acc, align 4
    %u0 = add.i32 %v0, 1
    store.i32 %u0, %acc, align 4
    %n0 = load.i32 %tbl, align 4
    store.i32 %n0, %st, align 4
    jmp loop_hdr
s1:
    %v1 = load.i32 %acc, align 4
    %u1 = add.i32 %v1, 2
    store.i32 %u1, %acc, align 4
    %p1 = ptr_add.i64 %tbl, 4 [inbounds]
    %n1 = load.i32 %p1, align 4
    store.i32 %n1, %st, align 4
    jmp loop_hdr
s2:
    %v2 = load.i32 %acc, align 4
    %u2 = add.i32 %v2, 3
    store.i32 %u2, %acc, align 4
    %p2 = ptr_add.i64 %tbl, 8 [inbounds]
    %n2 = load.i32 %p2, align 4
    store.i32 %n2, %st, align 4
    jmp loop_hdr
s3:
    %v3 = load.i32 %acc, align 4
    %u3 = add.i32 %v3, 4
    store.i32 %u3, %acc, align 4
    %p3 = ptr_add.i64 %tbl, 12 [inbounds]
    %n3 = load.i32 %p3, align 4
    store.i32 %n3, %st, align 4
    jmp loop_hdr
s4:
    %v4 = load.i32 %acc, align 4
    %u4 = add.i32 %v4, 5
    store.i32 %u4, %acc, align 4
    %p4 = ptr_add.i64 %tbl, 16 [inbounds]
    %n4 = load.i32 %p4, align 4
    store.i32 %n4, %st, align 4
    jmp loop_hdr
s5:
    %v5 = load.i32 %acc, align 4
    %u5 = sub.i32 %v5, 15
    store.i32 %u5, %acc, align 4
    %p5 = ptr_add.i64 %tbl, 20 [inbounds]
    %n5 = load.i32 %p5, align 4
    store.i32 %n5, %st, align 4
    jmp loop_hdr
done:
    %r = load.i32 %acc, align 4
    ret %r
.endproc

.proc export @main () : i32, cc "c"
entry:
    %bc  = addr @bytecode
    %tbl = addr @next_state_tbl
    %st  = alloca.ptr 4, align 4
    %acc = alloca.ptr 4, align 4
    %r1  = call @vm_exec(%bc)
    %r2  = call @fsm_run(%st, %acc, 15)
    store.i32 0, %st, align 4
    %r3  = call @fsm_dynamic(%tbl, %st, %acc)
    ; r1 = 42, r2 = 0, r3 = (1+2+3+4+5) - 15 = 0 -> 42
    %s12 = add.i32 %r1, %r2
    %ans = add.i32 %s12, %r3
    ret %ans
.endproc
