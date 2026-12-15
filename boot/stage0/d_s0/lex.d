// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT
//
// Stage-0 D -> PIR v1.0.0 HIR bootstrap compiler (d_s0): complete D2 lexer.
module d_s0_lex;

import d_s0_common;

bool isAlphaCh(ubyte c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80;
}

bool isDigitCh(ubyte c) {
    return c >= '0' && c <= '9';
}

bool isHexCh(ubyte c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

int hexVal(ubyte c) {
    if (c >= '0' && c <= '9') return cast(int)(c - '0');
    if (c >= 'a' && c <= 'f') return cast(int)(c - 'a') + 10;
    if (c >= 'A' && c <= 'F') return cast(int)(c - 'A') + 10;
    return 0;
}

bool isAlnumCh(ubyte c) {
    return isAlphaCh(c) || isDigitCh(c);
}

int classifyKeyword(const(char)* s, long n) {
    if (n < 2 || n > 20) return TokKind.TK_IDENT;
    ubyte c0 = cast(ubyte)s[0];
    switch (c0) {
        case '_':
            if (n == 9  && memcmp(s, "__gshared", 9) == 0) return TokKind.TK_GSHARED;
            if (n == 8  && memcmp(s, "__traits", 8) == 0) return TokKind.TK_TRAITS;
            if (n == 8  && memcmp(s, "__vector", 8) == 0) return TokKind.TK_VECTOR;
            if (n == 12 && memcmp(s, "__parameters", 12) == 0) return TokKind.TK_PARAMETERS;
            if (n == 8  && memcmp(s, "__FILE__", 8) == 0) return TokKind.TK_FILE_TOK;
            if (n == 18 && memcmp(s, "__FILE_FULL_PATH__", 18) == 0) return TokKind.TK_FILE_FULL_TOK;
            if (n == 10 && memcmp(s, "__MODULE__", 10) == 0) return TokKind.TK_MODULE_TOK;
            if (n == 8  && memcmp(s, "__LINE__", 8) == 0) return TokKind.TK_LINE_TOK;
            if (n == 12 && memcmp(s, "__FUNCTION__", 12) == 0) return TokKind.TK_FUNC_TOK;
            if (n == 19 && memcmp(s, "__PRETTY_FUNCTION__", 19) == 0) return TokKind.TK_PRETTY_FUNC_TOK;
            if (n == 11 && memcmp(s, "__VERSION__", 11) == 0) return TokKind.TK_VERSION_TOK;
            if (n == 8  && memcmp(s, "__DATE__", 8) == 0) return TokKind.TK_DATE_TOK;
            if (n == 8  && memcmp(s, "__TIME__", 8) == 0) return TokKind.TK_TIME_TOK;
            if (n == 13 && memcmp(s, "__TIMESTAMP__", 13) == 0) return TokKind.TK_TIMESTAMP_TOK;
            if (n == 10 && memcmp(s, "__VENDOR__", 10) == 0) return TokKind.TK_VENDOR_TOK;
            if (n == 7  && memcmp(s, "__EOF__", 7) == 0) return TokKind.TK_EOF;
            break;
        case 'a':
            if (n == 8 && memcmp(s, "abstract", 8) == 0) return TokKind.TK_ABSTRACT;
            if (n == 5 && memcmp(s, "alias", 5) == 0) return TokKind.TK_ALIAS;
            if (n == 5 && memcmp(s, "align", 5) == 0) return TokKind.TK_ALIGN;
            if (n == 3 && memcmp(s, "asm", 3) == 0) return TokKind.TK_ASM;
            if (n == 6 && memcmp(s, "assert", 6) == 0) return TokKind.TK_ASSERT;
            if (n == 4 && memcmp(s, "auto", 4) == 0) return TokKind.TK_AUTO;
            break;
        case 'b':
            if (n == 4 && memcmp(s, "bool", 4) == 0) return TokKind.TK_BOOL;
            if (n == 5 && memcmp(s, "break", 5) == 0) return TokKind.TK_BREAK;
            if (n == 4 && memcmp(s, "byte", 4) == 0) return TokKind.TK_BYTE;
            break;
        case 'c':
            if (n == 4 && memcmp(s, "case", 4) == 0) return TokKind.TK_CASE;
            if (n == 4 && memcmp(s, "cast", 4) == 0) return TokKind.TK_CAST;
            if (n == 5 && memcmp(s, "catch", 5) == 0) return TokKind.TK_CATCH;
            if (n == 4 && memcmp(s, "char", 4) == 0) return TokKind.TK_CHAR_KW;
            if (n == 5 && memcmp(s, "class", 5) == 0) return TokKind.TK_CLASS;
            if (n == 5 && memcmp(s, "const", 5) == 0) return TokKind.TK_CONST;
            if (n == 8 && memcmp(s, "continue", 8) == 0) return TokKind.TK_CONTINUE;
            break;
        case 'd':
            if (n == 5  && memcmp(s, "dchar", 5) == 0) return TokKind.TK_DCHAR;
            if (n == 5  && memcmp(s, "debug", 5) == 0) return TokKind.TK_DEBUG;
            if (n == 7  && memcmp(s, "default", 7) == 0) return TokKind.TK_DEFAULT;
            if (n == 8  && memcmp(s, "delegate", 8) == 0) return TokKind.TK_DELEGATE;
            if (n == 6  && memcmp(s, "delete", 6) == 0) return TokKind.TK_DELETE;
            if (n == 10 && memcmp(s, "deprecated", 10) == 0) return TokKind.TK_DEPRECATED;
            if (n == 2  && memcmp(s, "do", 2) == 0) return TokKind.TK_DO;
            if (n == 6  && memcmp(s, "double", 6) == 0) return TokKind.TK_DOUBLE;
            break;
        case 'e':
            if (n == 4 && memcmp(s, "else", 4) == 0) return TokKind.TK_ELSE;
            if (n == 4 && memcmp(s, "enum", 4) == 0) return TokKind.TK_ENUM;
            if (n == 6 && memcmp(s, "export", 6) == 0) return TokKind.TK_EXPORT;
            if (n == 6 && memcmp(s, "extern", 6) == 0) return TokKind.TK_EXTERN;
            break;
        case 'f':
            if (n == 5  && memcmp(s, "false", 5) == 0) return TokKind.TK_FALSE;
            if (n == 5  && memcmp(s, "final", 5) == 0) return TokKind.TK_FINAL;
            if (n == 7  && memcmp(s, "finally", 7) == 0) return TokKind.TK_FINALLY;
            if (n == 5  && memcmp(s, "float", 5) == 0) return TokKind.TK_FLOAT_KW;
            if (n == 3  && memcmp(s, "for", 3) == 0) return TokKind.TK_FOR;
            if (n == 7  && memcmp(s, "foreach", 7) == 0) return TokKind.TK_FOREACH;
            if (n == 15 && memcmp(s, "foreach_reverse", 15) == 0) return TokKind.TK_FOREACH_REV;
            if (n == 8  && memcmp(s, "function", 8) == 0) return TokKind.TK_FUNCTION;
            break;
        case 'g':
            if (n == 4 && memcmp(s, "goto", 4) == 0) return TokKind.TK_GOTO;
            break;
        case 'i':
            if (n == 2 && memcmp(s, "if", 2) == 0) return TokKind.TK_IF;
            if (n == 9 && memcmp(s, "immutable", 9) == 0) return TokKind.TK_IMMUTABLE;
            if (n == 6 && memcmp(s, "import", 6) == 0) return TokKind.TK_IMPORT;
            if (n == 2 && memcmp(s, "in", 2) == 0) return TokKind.TK_IN;
            if (n == 5 && memcmp(s, "inout", 5) == 0) return TokKind.TK_INOUT;
            if (n == 3 && memcmp(s, "int", 3) == 0) return TokKind.TK_INT_KW;
            if (n == 9 && memcmp(s, "interface", 9) == 0) return TokKind.TK_INTERFACE;
            if (n == 9 && memcmp(s, "invariant", 9) == 0) return TokKind.TK_INVARIANT;
            if (n == 2 && memcmp(s, "is", 2) == 0) return TokKind.TK_IS;
            break;
        case 'l':
            if (n == 4 && memcmp(s, "lazy", 4) == 0) return TokKind.TK_LAZY;
            if (n == 4 && memcmp(s, "long", 4) == 0) return TokKind.TK_LONG;
            break;
        case 'm':
            if (n == 5 && memcmp(s, "macro", 5) == 0) return TokKind.TK_MACRO;
            if (n == 5 && memcmp(s, "mixin", 5) == 0) return TokKind.TK_MIXIN;
            if (n == 6 && memcmp(s, "module", 6) == 0) return TokKind.TK_MODULE;
            break;
        case 'n':
            if (n == 3 && memcmp(s, "new", 3) == 0) return TokKind.TK_NEW;
            if (n == 7 && memcmp(s, "nothrow", 7) == 0) return TokKind.TK_NOTHROW;
            if (n == 4 && memcmp(s, "null", 4) == 0) return TokKind.TK_NULL;
            break;
        case 'o':
            if (n == 3 && memcmp(s, "out", 3) == 0) return TokKind.TK_OUT;
            if (n == 8 && memcmp(s, "override", 8) == 0) return TokKind.TK_OVERRIDE;
            break;
        case 'p':
            if (n == 7 && memcmp(s, "package", 7) == 0) return TokKind.TK_PACKAGE;
            if (n == 6 && memcmp(s, "pragma", 6) == 0) return TokKind.TK_PRAGMA;
            if (n == 7 && memcmp(s, "private", 7) == 0) return TokKind.TK_PRIVATE;
            if (n == 9 && memcmp(s, "protected", 9) == 0) return TokKind.TK_PROTECTED;
            if (n == 6 && memcmp(s, "public", 6) == 0) return TokKind.TK_PUBLIC;
            if (n == 4 && memcmp(s, "pure", 4) == 0) return TokKind.TK_PURE;
            break;
        case 'r':
            if (n == 4 && memcmp(s, "real", 4) == 0) return TokKind.TK_REAL;
            if (n == 3 && memcmp(s, "ref", 3) == 0) return TokKind.TK_REF;
            if (n == 6 && memcmp(s, "return", 6) == 0) return TokKind.TK_RETURN;
            break;
        case 's':
            if (n == 5  && memcmp(s, "scope", 5) == 0) return TokKind.TK_SCOPE;
            if (n == 6  && memcmp(s, "shared", 6) == 0) return TokKind.TK_SHARED;
            if (n == 5  && memcmp(s, "short", 5) == 0) return TokKind.TK_SHORT;
            if (n == 6  && memcmp(s, "static", 6) == 0) return TokKind.TK_STATIC;
            if (n == 6  && memcmp(s, "struct", 6) == 0) return TokKind.TK_STRUCT;
            if (n == 5  && memcmp(s, "super", 5) == 0) return TokKind.TK_SUPER;
            if (n == 6  && memcmp(s, "switch", 6) == 0) return TokKind.TK_SWITCH;
            if (n == 12 && memcmp(s, "synchronized", 12) == 0) return TokKind.TK_SYNCHRONIZED;
            break;
        case 't':
            if (n == 8 && memcmp(s, "template", 8) == 0) return TokKind.TK_TEMPLATE;
            if (n == 4 && memcmp(s, "this", 4) == 0) return TokKind.TK_THIS;
            if (n == 5 && memcmp(s, "throw", 5) == 0) return TokKind.TK_THROW;
            if (n == 4 && memcmp(s, "true", 4) == 0) return TokKind.TK_TRUE;
            if (n == 3 && memcmp(s, "try", 3) == 0) return TokKind.TK_TRY;
            if (n == 6 && memcmp(s, "typeid", 6) == 0) return TokKind.TK_TYPEID;
            if (n == 6 && memcmp(s, "typeof", 6) == 0) return TokKind.TK_TYPEOF;
            break;
        case 'u':
            if (n == 5 && memcmp(s, "ubyte", 5) == 0) return TokKind.TK_UBYTE;
            if (n == 4 && memcmp(s, "uint", 4) == 0) return TokKind.TK_UINT;
            if (n == 5 && memcmp(s, "ulong", 5) == 0) return TokKind.TK_ULONG;
            if (n == 5 && memcmp(s, "union", 5) == 0) return TokKind.TK_UNION;
            if (n == 8 && memcmp(s, "unittest", 8) == 0) return TokKind.TK_UNITTEST;
            if (n == 6 && memcmp(s, "ushort", 6) == 0) return TokKind.TK_USHORT;
            break;
        case 'v':
            if (n == 7 && memcmp(s, "version", 7) == 0) return TokKind.TK_VERSION;
            if (n == 4 && memcmp(s, "void", 4) == 0) return TokKind.TK_VOID;
            break;
        case 'w':
            if (n == 5 && memcmp(s, "wchar", 5) == 0) return TokKind.TK_WCHAR;
            if (n == 5 && memcmp(s, "while", 5) == 0) return TokKind.TK_WHILE;
            if (n == 4 && memcmp(s, "with", 4) == 0) return TokKind.TK_WITH;
            break;
        default:
            break;
    }
    return TokKind.TK_IDENT;
}

void sbAppendUtf8(ref StrBuf sb, uint cp) {
    if (cp <= 0x7Fu) {
        sbChar(sb, cast(ubyte)cp);
    } else if (cp <= 0x7FFu) {
        sbChar(sb, cast(ubyte)(0xC0u | (cp >>> 6)));
        sbChar(sb, cast(ubyte)(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        sbChar(sb, cast(ubyte)(0xE0u | (cp >>> 12)));
        sbChar(sb, cast(ubyte)(0x80u | ((cp >>> 6) & 0x3Fu)));
        sbChar(sb, cast(ubyte)(0x80u | (cp & 0x3Fu)));
    } else {
        sbChar(sb, cast(ubyte)(0xF0u | (cp >>> 18)));
        sbChar(sb, cast(ubyte)(0x80u | ((cp >>> 12) & 0x3Fu)));
        sbChar(sb, cast(ubyte)(0x80u | ((cp >>> 6) & 0x3Fu)));
        sbChar(sb, cast(ubyte)(0x80u | (cp & 0x3Fu)));
    }
}

uint lexEscape(const(char)* src, long slen, ref long pos) {
    if (pos >= slen) return 0;
    ubyte c = cast(ubyte)src[pos];
    pos += 1;
    switch (c) {
        case 'n':  return 10;
        case 'r':  return 13;
        case 't':  return 9;
        case 'a':  return 7;
        case 'b':  return 8;
        case 'f':  return 12;
        case 'v':  return 11;
        case '\\': return 92;
        case '\'': return 39;
        case '"':  return 34;
        case '?':  return 63;
        case 'x': {
            uint v = 0;
            for (int k = 0; k < 2 && pos < slen && isHexCh(cast(ubyte)src[pos]); k++) {
                v = (v << 4) | cast(uint)hexVal(cast(ubyte)src[pos]);
                pos += 1;
            }
            return v;
        }
        case 'u': {
            uint v = 0;
            for (int k = 0; k < 4 && pos < slen && isHexCh(cast(ubyte)src[pos]); k++) {
                v = (v << 4) | cast(uint)hexVal(cast(ubyte)src[pos]);
                pos += 1;
            }
            return v;
        }
        case 'U': {
            uint v = 0;
            for (int k = 0; k < 8 && pos < slen && isHexCh(cast(ubyte)src[pos]); k++) {
                v = (v << 4) | cast(uint)hexVal(cast(ubyte)src[pos]);
                pos += 1;
            }
            return v;
        }
        case '0', '1', '2', '3', '4', '5', '6', '7': {
            uint v = cast(uint)(c - '0');
            for (int k = 0; k < 2 && pos < slen; k++) {
                ubyte d = cast(ubyte)src[pos];
                if (d >= '0' && d <= '7') {
                    v = (v << 3) | cast(uint)(d - '0');
                    pos += 1;
                } else {
                    break;
                }
            }
            return v;
        }
        case '&': {
            // Named HTML entity escape \&name;
            long start = pos;
            while (pos < slen && src[pos] != ';') pos += 1;
            long elen = pos - start;
            if (pos < slen && src[pos] == ';') pos += 1;
            if (elen == 3 && memcmp(src + start, "amp", 3) == 0) return '&';
            if (elen == 2 && memcmp(src + start, "lt", 2) == 0) return '<';
            if (elen == 2 && memcmp(src + start, "gt", 2) == 0) return '>';
            if (elen == 4 && memcmp(src + start, "quot", 4) == 0) return '"';
            if (elen == 4 && memcmp(src + start, "nbsp", 4) == 0) return 0xA0;
            return '?';
        }
        default:
            return cast(uint)c;
    }
}

void lexStringSuffix(const(char)* src, long slen, ref long pos, ref int flags) {
    if (pos >= slen) return;
    ubyte c = cast(ubyte)src[pos];
    if (c == 'c') { pos += 1; }
    else if (c == 'w') { flags |= 16; pos += 1; }
    else if (c == 'd') { flags |= 32; pos += 1; }
}

void lexSource(const(char)* filename, const(char)* src, long slen, ref TokList tl) {
    long pos = 0;
    int line = 1;
    StrBuf sb;
    sbInit(sb);

    // UTF-8 BOM
    if (slen >= 3 && cast(ubyte)src[0] == 0xEF && cast(ubyte)src[1] == 0xBB && cast(ubyte)src[2] == 0xBF) {
        pos = 3;
    }
    // Shebang #!
    if (pos + 1 < slen && src[pos] == '#' && src[pos + 1] == '!') {
        while (pos < slen && src[pos] != '\n') pos += 1;
    }

    while (pos < slen) {
        ubyte c = cast(ubyte)src[pos];

        // Whitespace
        if (c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f') {
            pos += 1;
            continue;
        }
        if (c == '\n') {
            line += 1;
            pos += 1;
            continue;
        }
        // Comments
        if (c == '/' && pos + 1 < slen) {
            ubyte c2 = cast(ubyte)src[pos + 1];
            if (c2 == '/') {
                pos += 2;
                while (pos < slen && src[pos] != '\n') pos += 1;
                continue;
            }
            if (c2 == '*') {
                pos += 2;
                while (pos + 1 < slen && !(src[pos] == '*' && src[pos + 1] == '/')) {
                    if (src[pos] == '\n') line += 1;
                    pos += 1;
                }
                if (pos + 1 < slen) pos += 2;
                continue;
            }
            if (c2 == '+') {
                pos += 2;
                int depth = 1;
                while (pos + 1 < slen && depth > 0) {
                    if (src[pos] == '/' && src[pos + 1] == '+') {
                        depth += 1;
                        pos += 2;
                    } else if (src[pos] == '+' && src[pos + 1] == '/') {
                        depth -= 1;
                        pos += 2;
                    } else {
                        if (src[pos] == '\n') line += 1;
                        pos += 1;
                    }
                }
                continue;
            }
        }
        // #line / # special token sequence
        if (c == '#') {
            while (pos < slen && src[pos] != '\n') pos += 1;
            continue;
        }

        int tokLine = line;
        Token tok;
        tok.kind = TokKind.TK_EOF;
        tok.strOff = 0;
        tok.strLen = 0;
        tok.line = tokLine;
        tok.ival = 0;
        tok.fval = 0.0;
        tok.flags = 0;

        // Raw WYSIWYG r"..."
        if (c == 'r' && pos + 1 < slen && src[pos + 1] == '"') {
            pos += 2;
            sbReset(sb);
            while (pos < slen && src[pos] != '"') {
                if (src[pos] == '\n') line += 1;
                sbChar(sb, cast(ubyte)src[pos]);
                pos += 1;
            }
            if (pos < slen) pos += 1;
            lexStringSuffix(src, slen, pos, tok.flags);
            tok.kind = TokKind.TK_STR;
            tok.strOff = spAddRawN(sb.data, sb.len);
            tok.strLen = cast(int)sb.len;
            tlPush(tl, tok);
            continue;
        }

        // Hex string x"..."
        if (c == 'x' && pos + 1 < slen && src[pos + 1] == '"') {
            pos += 2;
            sbReset(sb);
            int hi = -1;
            while (pos < slen && src[pos] != '"') {
                ubyte ch = cast(ubyte)src[pos];
                if (ch == '\n') line += 1;
                if (isHexCh(ch)) {
                    if (hi < 0) {
                        hi = hexVal(ch);
                    } else {
                        sbChar(sb, cast(ubyte)((hi << 4) | hexVal(ch)));
                        hi = -1;
                    }
                }
                pos += 1;
            }
            if (pos < slen) pos += 1;
            lexStringSuffix(src, slen, pos, tok.flags);
            tok.kind = TokKind.TK_STR;
            tok.strOff = spAddRawN(sb.data, sb.len);
            tok.strLen = cast(int)sb.len;
            tlPush(tl, tok);
            continue;
        }

        // Token string q{ ... }
        if (c == 'q' && pos + 1 < slen && src[pos + 1] == '{') {
            pos += 2;
            sbReset(sb);
            int depth = 1;
            while (pos < slen && depth > 0) {
                ubyte ch = cast(ubyte)src[pos];
                if (ch == '\n') line += 1;
                // Skip nested strings/comments inside q{...} while preserving text
                if (ch == '/' && pos + 1 < slen && src[pos + 1] == '/') {
                    while (pos < slen && src[pos] != '\n') {
                        sbChar(sb, cast(ubyte)src[pos]);
                        pos += 1;
                    }
                    continue;
                }
                if (ch == '/' && pos + 1 < slen && src[pos + 1] == '*') {
                    sbChar(sb, '/'); sbChar(sb, '*'); pos += 2;
                    while (pos + 1 < slen && !(src[pos] == '*' && src[pos + 1] == '/')) {
                        if (src[pos] == '\n') line += 1;
                        sbChar(sb, cast(ubyte)src[pos]);
                        pos += 1;
                    }
                    if (pos + 1 < slen) { sbChar(sb, '*'); sbChar(sb, '/'); pos += 2; }
                    continue;
                }
                if (ch == '/' && pos + 1 < slen && src[pos + 1] == '+') {
                    sbChar(sb, '/'); sbChar(sb, '+'); pos += 2;
                    int cd = 1;
                    while (pos + 1 < slen && cd > 0) {
                        if (src[pos] == '/' && src[pos + 1] == '+') {
                            cd += 1; sbChar(sb, '/'); sbChar(sb, '+'); pos += 2;
                        } else if (src[pos] == '+' && src[pos + 1] == '/') {
                            cd -= 1; sbChar(sb, '+'); sbChar(sb, '/'); pos += 2;
                        } else {
                            if (src[pos] == '\n') line += 1;
                            sbChar(sb, cast(ubyte)src[pos]);
                            pos += 1;
                        }
                    }
                    continue;
                }
                if (ch == '"') {
                    sbChar(sb, '"'); pos += 1;
                    while (pos < slen && src[pos] != '"') {
                        if (src[pos] == '\\' && pos + 1 < slen) {
                            sbChar(sb, cast(ubyte)src[pos]);
                            sbChar(sb, cast(ubyte)src[pos + 1]);
                            pos += 2;
                        } else {
                            if (src[pos] == '\n') line += 1;
                            sbChar(sb, cast(ubyte)src[pos]);
                            pos += 1;
                        }
                    }
                    if (pos < slen) { sbChar(sb, '"'); pos += 1; }
                    continue;
                }
                if (ch == '`') {
                    sbChar(sb, '`'); pos += 1;
                    while (pos < slen && src[pos] != '`') {
                        if (src[pos] == '\n') line += 1;
                        sbChar(sb, cast(ubyte)src[pos]);
                        pos += 1;
                    }
                    if (pos < slen) { sbChar(sb, '`'); pos += 1; }
                    continue;
                }
                if (ch == '\'') {
                    sbChar(sb, '\''); pos += 1;
                    while (pos < slen && src[pos] != '\'') {
                        if (src[pos] == '\\' && pos + 1 < slen) {
                            sbChar(sb, cast(ubyte)src[pos]);
                            sbChar(sb, cast(ubyte)src[pos + 1]);
                            pos += 2;
                        } else {
                            sbChar(sb, cast(ubyte)src[pos]);
                            pos += 1;
                        }
                    }
                    if (pos < slen) { sbChar(sb, '\''); pos += 1; }
                    continue;
                }
                if (ch == '{') {
                    depth += 1;
                    sbChar(sb, '{');
                    pos += 1;
                } else if (ch == '}') {
                    depth -= 1;
                    if (depth > 0) sbChar(sb, '}');
                    pos += 1;
                } else {
                    sbChar(sb, ch);
                    pos += 1;
                }
            }
            tok.flags = 64;
            lexStringSuffix(src, slen, pos, tok.flags);
            tok.kind = TokKind.TK_STR;
            tok.strOff = spAddRawN(sb.data, sb.len);
            tok.strLen = cast(int)sb.len;
            tlPush(tl, tok);
            continue;
        }

        // Delimited string q"..."
        if (c == 'q' && pos + 1 < slen && src[pos + 1] == '"') {
            pos += 2;
            sbReset(sb);
            if (pos < slen) {
                ubyte openCh = cast(ubyte)src[pos];
                ubyte closeCh = 0;
                if (openCh == '[') closeCh = ']';
                else if (openCh == '(') closeCh = ')';
                else if (openCh == '<') closeCh = '>';
                else if (openCh == '{') closeCh = '}';
                if (closeCh != 0) {
                    pos += 1;
                    int depth = 1;
                    while (pos < slen && depth > 0) {
                        ubyte ch = cast(ubyte)src[pos];
                        if (ch == '\n') line += 1;
                        if (ch == openCh) {
                            depth += 1; sbChar(sb, ch); pos += 1;
                        } else if (ch == closeCh) {
                            depth -= 1;
                            if (depth > 0) sbChar(sb, ch);
                            pos += 1;
                        } else {
                            sbChar(sb, ch); pos += 1;
                        }
                    }
                    if (pos < slen && src[pos] == '"') pos += 1;
                } else if (isAlphaCh(openCh)) {
                    // Identifier delimiter terminated by newline
                    long dStart = pos;
                    while (pos < slen && src[pos] != '\n' && src[pos] != '\r') pos += 1;
                    long dLen = pos - dStart;
                    if (pos < slen && src[pos] == '\r') pos += 1;
                    if (pos < slen && src[pos] == '\n') { line += 1; pos += 1; }
                    while (pos < slen) {
                        if (pos + dLen + 1 <= slen &&
                            memcmp(src + pos, src + dStart, cast(size_t)dLen) == 0 &&
                            src[pos + dLen] == '"') {
                            pos += dLen + 1;
                            break;
                        }
                        if (src[pos] == '\n') line += 1;
                        sbChar(sb, cast(ubyte)src[pos]);
                        pos += 1;
                    }
                } else {
                    // Single non-nesting char delimiter
                    pos += 1;
                    while (pos < slen) {
                        if (cast(ubyte)src[pos] == openCh && pos + 1 < slen && src[pos + 1] == '"') {
                            pos += 2;
                            break;
                        }
                        if (src[pos] == '\n') line += 1;
                        sbChar(sb, cast(ubyte)src[pos]);
                        pos += 1;
                    }
                }
            }
            lexStringSuffix(src, slen, pos, tok.flags);
            tok.kind = TokKind.TK_STR;
            tok.strOff = spAddRawN(sb.data, sb.len);
            tok.strLen = cast(int)sb.len;
            tlPush(tl, tok);
            continue;
        }

        // Backtick raw string `...`
        if (c == '`') {
            pos += 1;
            sbReset(sb);
            while (pos < slen && src[pos] != '`') {
                if (src[pos] == '\n') line += 1;
                sbChar(sb, cast(ubyte)src[pos]);
                pos += 1;
            }
            if (pos < slen) pos += 1;
            lexStringSuffix(src, slen, pos, tok.flags);
            tok.kind = TokKind.TK_STR;
            tok.strOff = spAddRawN(sb.data, sb.len);
            tok.strLen = cast(int)sb.len;
            tlPush(tl, tok);
            continue;
        }

        // Double-quoted string "..."
        if (c == '"') {
            pos += 1;
            sbReset(sb);
            while (pos < slen && src[pos] != '"') {
                if (src[pos] == '\\' && pos + 1 < slen) {
                    pos += 1;
                    ubyte escCh = cast(ubyte)src[pos];
                    uint cp = lexEscape(src, slen, pos);
                    if (escCh == 'x' || (escCh >= '0' && escCh <= '7')) {
                        sbChar(sb, cast(ubyte)(cp & 0xFFu));
                    } else {
                        sbAppendUtf8(sb, cp);
                    }
                } else {
                    if (src[pos] == '\n') line += 1;
                    sbChar(sb, cast(ubyte)src[pos]);
                    pos += 1;
                }
            }
            if (pos < slen) pos += 1;
            lexStringSuffix(src, slen, pos, tok.flags);
            tok.kind = TokKind.TK_STR;
            tok.strOff = spAddRawN(sb.data, sb.len);
            tok.strLen = cast(int)sb.len;
            tlPush(tl, tok);
            continue;
        }

        // Character literal '...'
        if (c == '\'') {
            pos += 1;
            uint cp = 0;
            if (pos < slen) {
                if (src[pos] == '\\') {
                    pos += 1;
                    cp = lexEscape(src, slen, pos);
                } else {
                    ubyte b0 = cast(ubyte)src[pos];
                    pos += 1;
                    if (b0 < 0x80) {
                        cp = cast(uint)b0;
                    } else if ((b0 & 0xE0) == 0xC0 && pos < slen) {
                        cp = ((cast(uint)(b0 & 0x1F)) << 6) | cast(uint)(cast(ubyte)src[pos] & 0x3F);
                        pos += 1;
                    } else if ((b0 & 0xF0) == 0xE0 && pos + 1 < slen) {
                        cp = ((cast(uint)(b0 & 0x0F)) << 12) |
                             ((cast(uint)(cast(ubyte)src[pos] & 0x3F)) << 6) |
                             cast(uint)(cast(ubyte)src[pos + 1] & 0x3F);
                        pos += 2;
                    } else if ((b0 & 0xF8) == 0xF0 && pos + 2 < slen) {
                        cp = ((cast(uint)(b0 & 0x07)) << 18) |
                             ((cast(uint)(cast(ubyte)src[pos] & 0x3F)) << 12) |
                             ((cast(uint)(cast(ubyte)src[pos + 1] & 0x3F)) << 6) |
                             cast(uint)(cast(ubyte)src[pos + 2] & 0x3F);
                        pos += 3;
                    }
                }
            }
            if (pos < slen && src[pos] == '\'') pos += 1;
            tok.kind = TokKind.TK_CHAR;
            tok.ival = cast(ulong)cp;
            tlPush(tl, tok);
            continue;
        }

        // Identifier or keyword
        if (isAlphaCh(c)) {
            long start = pos;
            pos += 1;
            while (pos < slen && isAlnumCh(cast(ubyte)src[pos])) pos += 1;
            long n = pos - start;
            int kw = classifyKeyword(src + start, n);
            if (kw == TokKind.TK_EOF) {
                break; // __EOF__ stops lexing immediately
            }
            tok.kind = kw;
            tok.strOff = spInternN(src + start, n);
            tok.strLen = cast(int)n;
            tlPush(tl, tok);
            continue;
        }

        // Numeric literal (int or float, dec/hex/bin)
        if (isDigitCh(c) || (c == '.' && pos + 1 < slen && isDigitCh(cast(ubyte)src[pos + 1]))) {
            long start = pos;
            bool isFloat = false;
            bool isHex = false;
            bool isBin = false;
            if (c == '0' && pos + 1 < slen && (src[pos + 1] == 'x' || src[pos + 1] == 'X')) {
                isHex = true;
                pos += 2;
                while (pos < slen && (isHexCh(cast(ubyte)src[pos]) || src[pos] == '_')) pos += 1;
                if (pos < slen && src[pos] == '.' && !(pos + 1 < slen && src[pos + 1] == '.')) {
                    if (pos + 1 < slen && (isHexCh(cast(ubyte)src[pos + 1]) || src[pos + 1] == 'p' || src[pos + 1] == 'P')) {
                        isFloat = true;
                        pos += 1;
                        while (pos < slen && (isHexCh(cast(ubyte)src[pos]) || src[pos] == '_')) pos += 1;
                    }
                }
                if (pos < slen && (src[pos] == 'p' || src[pos] == 'P')) {
                    isFloat = true;
                    pos += 1;
                    if (pos < slen && (src[pos] == '+' || src[pos] == '-')) pos += 1;
                    while (pos < slen && (isDigitCh(cast(ubyte)src[pos]) || src[pos] == '_')) pos += 1;
                }
            } else if (c == '0' && pos + 1 < slen && (src[pos + 1] == 'b' || src[pos + 1] == 'B')) {
                isBin = true;
                pos += 2;
                while (pos < slen && (src[pos] == '0' || src[pos] == '1' || src[pos] == '_')) pos += 1;
            } else {
                while (pos < slen && (isDigitCh(cast(ubyte)src[pos]) || src[pos] == '_')) pos += 1;
                if (pos < slen && src[pos] == '.' && !(pos + 1 < slen && src[pos + 1] == '.')) {
                    // Only treat '.' as decimal point if NOT followed by identifier (e.g. 1.stringof, 0.init)
                    if (pos + 1 >= slen || !isAlphaCh(cast(ubyte)src[pos + 1])) {
                        isFloat = true;
                        pos += 1;
                        while (pos < slen && (isDigitCh(cast(ubyte)src[pos]) || src[pos] == '_')) pos += 1;
                    }
                }
                if (pos < slen && (src[pos] == 'e' || src[pos] == 'E')) {
                    isFloat = true;
                    pos += 1;
                    if (pos < slen && (src[pos] == '+' || src[pos] == '-')) pos += 1;
                    while (pos < slen && (isDigitCh(cast(ubyte)src[pos]) || src[pos] == '_')) pos += 1;
                }
            }

            long numEnd = pos;
            int flags = 0;
            // Suffixes
            while (pos < slen) {
                ubyte sc = cast(ubyte)src[pos];
                if (!isFloat && (sc == 'u' || sc == 'U')) { flags |= 1; pos += 1; }
                else if (sc == 'L') { flags |= 2; pos += 1; }
                else if (sc == 'f' || sc == 'F') { isFloat = true; flags |= 4; pos += 1; }
                else if (sc == 'i') { isFloat = true; flags |= 8; pos += 1; }
                else break;
            }

            // Strip underscores into clean buffer
            sbReset(sb);
            for (long k = start; k < numEnd; k++) {
                if (src[k] != '_') sbChar(sb, cast(ubyte)src[k]);
            }

            tok.flags = flags;
            if (isFloat) {
                tok.kind = TokKind.TK_FLOAT;
                tok.fval = strtod(sb.data, null);
                tok.strOff = spInternN(sb.data, sb.len);
            } else {
                tok.kind = TokKind.TK_INT;
                ulong v = 0;
                if (isHex) {
                    for (long k = 2; k < sb.len; k++) {
                        v = (v << 4) | cast(ulong)hexVal(cast(ubyte)sb.data[k]);
                    }
                } else if (isBin) {
                    for (long k = 2; k < sb.len; k++) {
                        v = (v << 1) | cast(ulong)(sb.data[k] - '0');
                    }
                } else {
                    for (long k = 0; k < sb.len; k++) {
                        v = v * 10u + cast(ulong)(sb.data[k] - '0');
                    }
                }
                tok.ival = v;
                tok.strOff = spInternN(sb.data, sb.len);
            }
            tlPush(tl, tok);
            continue;
        }

        // Operators and punctuators
        ubyte next1 = (pos + 1 < slen) ? cast(ubyte)src[pos + 1] : 0;
        ubyte next2 = (pos + 2 < slen) ? cast(ubyte)src[pos + 2] : 0;
        ubyte next3 = (pos + 3 < slen) ? cast(ubyte)src[pos + 3] : 0;

        // !is and !in (do not split !is(...) into TK_NOTIS + '('!)
        if (c == '!' && next1 == 'i' && next2 == 's' && !isAlnumCh(next3) && next3 != '(') {
            tok.kind = TokKind.TK_NOTIS; pos += 3; tlPush(tl, tok); continue;
        }
        if (c == '!' && next1 == 'i' && next2 == 'n' && !isAlnumCh(next3) && next3 != '(') {
            tok.kind = TokKind.TK_NOTIN; pos += 3; tlPush(tl, tok); continue;
        }

        switch (c) {
            case '(': tok.kind = TokKind.TK_LPAREN; pos += 1; break;
            case ')': tok.kind = TokKind.TK_RPAREN; pos += 1; break;
            case '[': tok.kind = TokKind.TK_LBRACK; pos += 1; break;
            case ']': tok.kind = TokKind.TK_RBRACK; pos += 1; break;
            case '{': tok.kind = TokKind.TK_LBRACE; pos += 1; break;
            case '}': tok.kind = TokKind.TK_RBRACE; pos += 1; break;
            case ';': tok.kind = TokKind.TK_SEMI;   pos += 1; break;
            case ',': tok.kind = TokKind.TK_COMMA;  pos += 1; break;
            case ':': tok.kind = TokKind.TK_COLON;  pos += 1; break;
            case '?': tok.kind = TokKind.TK_QMARK;  pos += 1; break;
            case '@': tok.kind = TokKind.TK_AT;     pos += 1; break;
            case '$': tok.kind = TokKind.TK_DOLLAR; pos += 1; break;
            case '.':
                if (next1 == '.' && next2 == '.') { tok.kind = TokKind.TK_DOTDOTDOT; pos += 3; }
                else if (next1 == '.')            { tok.kind = TokKind.TK_DOTDOT; pos += 2; }
                else                              { tok.kind = TokKind.TK_DOT; pos += 1; }
                break;
            case '+':
                if (next1 == '+')      { tok.kind = TokKind.TK_PLUSPLUS; pos += 2; }
                else if (next1 == '=') { tok.kind = TokKind.TK_PLUSEQ; pos += 2; }
                else                   { tok.kind = TokKind.TK_PLUS; pos += 1; }
                break;
            case '-':
                if (next1 == '-')      { tok.kind = TokKind.TK_MINUSMINUS; pos += 2; }
                else if (next1 == '=') { tok.kind = TokKind.TK_MINUSEQ; pos += 2; }
                else                   { tok.kind = TokKind.TK_MINUS; pos += 1; }
                break;
            case '*':
                if (next1 == '=') { tok.kind = TokKind.TK_STAREQ; pos += 2; }
                else              { tok.kind = TokKind.TK_STAR; pos += 1; }
                break;
            case '/':
                if (next1 == '=') { tok.kind = TokKind.TK_SLASHEQ; pos += 2; }
                else              { tok.kind = TokKind.TK_SLASH; pos += 1; }
                break;
            case '%':
                if (next1 == '=') { tok.kind = TokKind.TK_PERCENTEQ; pos += 2; }
                else              { tok.kind = TokKind.TK_PERCENT; pos += 1; }
                break;
            case '&':
                if (next1 == '&')      { tok.kind = TokKind.TK_ANDAND; pos += 2; }
                else if (next1 == '=') { tok.kind = TokKind.TK_AMPEQ; pos += 2; }
                else                   { tok.kind = TokKind.TK_AMP; pos += 1; }
                break;
            case '|':
                if (next1 == '|')      { tok.kind = TokKind.TK_OROR; pos += 2; }
                else if (next1 == '=') { tok.kind = TokKind.TK_PIPEEQ; pos += 2; }
                else                   { tok.kind = TokKind.TK_PIPE; pos += 1; }
                break;
            case '^':
                if (next1 == '^' && next2 == '=') { tok.kind = TokKind.TK_POWEQ; pos += 3; }
                else if (next1 == '^')            { tok.kind = TokKind.TK_POW; pos += 2; }
                else if (next1 == '=')            { tok.kind = TokKind.TK_CARETEQ; pos += 2; }
                else                              { tok.kind = TokKind.TK_CARET; pos += 1; }
                break;
            case '~':
                if (next1 == '=') { tok.kind = TokKind.TK_TILDEEQ; pos += 2; }
                else              { tok.kind = TokKind.TK_TILDE; pos += 1; }
                break;
            case '!':
                if (next1 == '=') { tok.kind = TokKind.TK_NEQ; pos += 2; }
                else              { tok.kind = TokKind.TK_BANG; pos += 1; }
                break;
            case '=':
                if (next1 == '=')      { tok.kind = TokKind.TK_EQEQ; pos += 2; }
                else if (next1 == '>') { tok.kind = TokKind.TK_ARROW; pos += 2; }
                else                   { tok.kind = TokKind.TK_ASSIGN; pos += 1; }
                break;
            case '<':
                if (next1 == '<' && next2 == '=') { tok.kind = TokKind.TK_SHLEQ; pos += 3; }
                else if (next1 == '<')            { tok.kind = TokKind.TK_SHL; pos += 2; }
                else if (next1 == '=')            { tok.kind = TokKind.TK_LE; pos += 2; }
                else                              { tok.kind = TokKind.TK_LT; pos += 1; }
                break;
            case '>':
                if (next1 == '>' && next2 == '>' && next3 == '=') { tok.kind = TokKind.TK_USHREQ; pos += 4; }
                else if (next1 == '>' && next2 == '>')            { tok.kind = TokKind.TK_USHR; pos += 3; }
                else if (next1 == '>' && next2 == '=')            { tok.kind = TokKind.TK_SHREQ; pos += 3; }
                else if (next1 == '>')                            { tok.kind = TokKind.TK_SHR; pos += 2; }
                else if (next1 == '=')                            { tok.kind = TokKind.TK_GE; pos += 2; }
                else                                              { tok.kind = TokKind.TK_GT; pos += 1; }
                break;
            default:
                fatalFileLine(filename, tokLine, "unexpected character in lexer");
                pos += 1;
                break;
        }
        tlPush(tl, tok);
    }

    Token eofTok;
    eofTok.kind = TokKind.TK_EOF;
    eofTok.strOff = 0;
    eofTok.strLen = 0;
    eofTok.line = line;
    eofTok.ival = 0;
    eofTok.fval = 0.0;
    eofTok.flags = 0;
    tlPush(tl, eofTok);
    free(sb.data);
}
