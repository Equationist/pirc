' Test 14 (negative): Inline ASM inside normal procedure must be cleanly rejected

dim as integer x = 1
asm
    nop
end asm
print x
