/* C99 §6.8.5p3: for-init decl may only have auto or register */
void f(void) { for (static int i = 0; i < 3; i++) {} }
