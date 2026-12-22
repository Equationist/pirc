; OPT_LEVEL: -O3
; EXPECT_LIR_CONTAINS: __pir_crc256_8_n_7
; EXPECT_RET: 0
; Verifies MSP430 CRC-8 uses compact 256-byte lookup table at -O3 instead of
; expensive non-barrel-shifter GF(2) multi-bit shift-XOR chains.

.target "msp430-unknown-elf"

.rodata @msg, align 1
    .bytes "123456789"
.enddata

.proc @crc8_buf (%p: ptr, %n: i16) : i8, cc "c", noinline
entry:
    jmp outer(0, 0)
outer (%i: i16, %crc: i8):
    %ok = cmp_lt_s.i16 %i, %n
    br %ok, byte_in, done(%crc)
byte_in:
    %ep = ptr_add.i16 %p, %i [inbounds]
    %b  = load.i8 %ep, align 1
    %x  = xor.i8 %crc, %b
    jmp bit_lp(0, %x)
bit_lp (%bit: i16, %c: i8):
    %msb = and.i8 %c, 128
    %sh  = shl.i8 %c, 1
    %nz  = cmp_ne.i8 %msb, 0
    %px  = xor.i8 %sh, 7
    %cn  = select.i8 %nz, %px, %sh
    %bn  = add.i16 %bit, 1
    %bc  = cmp_lt_s.i16 %bn, 8
    br %bc, bit_lp(%bn, %cn), next_byte(%cn)
next_byte (%c_out: i8):
    %in = add.i16 %i, 1
    jmp outer(%in, %c_out)
done (%res: i8):
    ret %res
.endproc

.proc export @main () : i32, cc "c"
entry:
    %c = call @crc8_buf(@msg, 9)
    ; Standard CRC-8/SMBUS("123456789") == 0xF4 (244)
    %ok = cmp_eq.i8 %c, 244
    %r  = select.i32 %ok, 0, 1
    ret %r
.endproc
