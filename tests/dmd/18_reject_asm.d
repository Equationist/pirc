module t18_reject_asm;

// Test 18: Negative test verifying inline `asm` is rejected with a clean diagnostic
void main() {
    asm {
        nop;
    }
}
