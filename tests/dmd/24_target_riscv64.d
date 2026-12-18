// Test 24: Cross-target riscv64 must set RISCV64 and NEVER X86_64.
module target_riscv64;

version (RISCV64)
{
    enum int ARCH_TAG = 64;
}
else
{
    static assert(false, "RISCV64 version not defined for riscv64 target");
}

version (X86_64)
{
    static assert(false, "X86_64 must NOT be defined for riscv64 target");
}

int main()
{
    return ARCH_TAG;
}
