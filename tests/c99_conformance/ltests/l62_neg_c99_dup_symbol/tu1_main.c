/* C99-EXPECT: fail-link */
/* ISO C99 §6.9p5: Duplicate external definition across two TUs must fail link */
int dup_c99_sym = 1;

int main(void) {
    return dup_c99_sym;
}
