/*
 * ISO C99 §5.2.4.1: Minimum translation limits:
 * - 127 members in a single structure / union / enum
 * - 127 parameters in a function definition
 * - 127 parameters in a macro definition
 * - 4095 characters in a string literal
 */
#define M10(p) int m_##p##_0, m_##p##_1, m_##p##_2, m_##p##_3, m_##p##_4, \
                   m_##p##_5, m_##p##_6, m_##p##_7, m_##p##_8, m_##p##_9;

struct BigStruct {
    M10(0) M10(1) M10(2) M10(3) M10(4) M10(5)
    M10(6) M10(7) M10(8) M10(9) M10(10) M10(11)
    int m_120, m_121, m_122, m_123, m_124, m_125, m_126;
};

#define E10(p) E_##p##_0, E_##p##_1, E_##p##_2, E_##p##_3, E_##p##_4, \
               E_##p##_5, E_##p##_6, E_##p##_7, E_##p##_8, E_##p##_9,

enum BigEnum {
    E10(0) E10(1) E10(2) E10(3) E10(4) E10(5)
    E10(6) E10(7) E10(8) E10(9) E10(10) E10(11)
    E_120, E_121, E_122, E_123, E_124, E_125, E_126,
};

#define S64 "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
#define S512 S64 S64 S64 S64 S64 S64 S64 S64
const char big_str[4096] = S512 S512 S512 S512 S512 S512 S512 S64 S64 S64 S64 S64 S64 S64
                           "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcde";

int use_big(struct BigStruct *s) {
    return s->m_126 + (int)E_126 + (int)big_str[4094];
}
