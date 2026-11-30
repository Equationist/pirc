/* C99 §6.10.3p4: Variadic macro must receive at least as many args as fixed params + 1 */
#define F(a, ...) (a)
int x = F(1);
