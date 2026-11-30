/*
 * ISO C99 §6.4.3, §6.4.4.2, §6.4.6, §6.4.9:
 * - Single-line // comments (and interaction with / and string literals)
 * - Hexadecimal floating-point constants (0x1.fp+3, 0x1p-4f)
 * - Digraphs (<: :> <% %> %: %:%:)
 * - Universal character names (\u00e9) in identifiers & strings
 */
#include "c99_test.h"

%:define PASTE_C99(a, b) a %:%: b

static int caf\u00e9(int x) <%
    int arr<:3:> = <% x, x + 1, x + 2 %>;
    return arr<:0:> + arr<:1:> + arr<:2:>;
%>

int main(void) {
    C99_BEGIN("c64_c99_lex_features", "C99 // comments, hex floats, digraphs, UCNs");

    // Line comment check: 20 //* divided */ + 2 should ignore //* ...
    int v = 20 //* comment to EOL
            + 2;
    C99_CHECK_EQ(v, 22);

    // // inside string literal is NOT a comment
    const char *url = "http://example.com//path";
    C99_CHECK_STR(url, "http://example.com//path");

    // Hexadecimal floating constants (§6.4.4.2)
    double h1 = 0x1.fp+3;      /* (1 + 15/16) * 8 = 15.5 */
    double h2 = 0x1.0p-4;      /* 0.0625 */
    float  h3 = 0x0.8p+2f;     /* 0.5 * 4 = 2.0f */
    double h4 = 0X1.8P+0;      /* 1.5 */
    C99_CHECK_DBL(h1, 15.5, 0.0);
    C99_CHECK_DBL(h2, 0.0625, 0.0);
    C99_CHECK_DBL((double)h3, 2.0, 0.0);
    C99_CHECK_DBL(h4, 1.5, 0.0);

    // Digraphs & token pasting
    int PASTE_C99(dig_, val) = caf\u00e9(10);
    C99_CHECK_EQ(dig_val, 33);

    // UCN in UTF-8 string literal
    const unsigned char *u = (const unsigned char *)"\u00e9";
    C99_CHECK_EQ(u[0], 0xC3);
    C99_CHECK_EQ(u[1], 0xA9);
    C99_CHECK_EQ(u[2], 0x00);

    C99_END();
}
