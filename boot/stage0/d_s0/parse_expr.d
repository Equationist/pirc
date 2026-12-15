// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT
//
// Stage-0 D -> PIR v1.0.0 HIR bootstrap compiler (d_s0): D2 parser state,
// type parser, template argument parser, and Pratt expression parser.
module d_s0_parse_expr;

import d_s0_common;
import d_s0_lex;
import d_s0_ast;

struct Parser {
    const(char)* filename;
    Token* toks;
    int    len;
    int    pos;
    bool   inNoComma;
    bool   speculative;
    bool   failed;
}

void pInit(ref Parser p, const(char)* filename, ref TokList tl) {
    p.filename = filename;
    p.toks = tl.data;
    p.len = tl.len;
    p.pos = 0;
    p.inNoComma = false;
    p.speculative = false;
    p.failed = false;
}

int pPeek(ref Parser p) {
    if (p.pos >= p.len) return TokKind.TK_EOF;
    return p.toks[p.pos].kind;
}

int pPeekAt(ref Parser p, int delta) {
    int idx = p.pos + delta;
    if (idx < 0 || idx >= p.len) return TokKind.TK_EOF;
    return p.toks[idx].kind;
}

int pLine(ref Parser p) {
    if (p.pos >= p.len) return p.len > 0 ? p.toks[p.len - 1].line : 1;
    return p.toks[p.pos].line;
}

Token pCur(ref Parser p) {
    if (p.pos >= p.len) return p.toks[p.len - 1];
    return p.toks[p.pos];
}

Token pNext(ref Parser p) {
    Token t = pCur(p);
    if (p.pos < p.len - 1) p.pos += 1;
    return t;
}

bool pMatch(ref Parser p, int kind) {
    if (pPeek(p) == kind) {
        pNext(p);
        return true;
    }
    return false;
}

void pError(ref Parser p, const(char)* msg) {
    if (p.speculative) {
        p.failed = true;
        return;
    }
    Token t = pCur(p);
    fatalFileLineSym(p.filename, t.line, msg, spAt(t.strOff));
}

bool pExpect(ref Parser p, int kind, const(char)* msg) {
    if (pPeek(p) == kind) {
        pNext(p);
        return true;
    }
    pError(p, msg);
    return false;
}

void pSkipBalanced(ref Parser p, int openK, int closeK) {
    if (pPeek(p) != openK) return;
    pNext(p);
    int depth = 1;
    while (pPeek(p) != TokKind.TK_EOF && depth > 0) {
        int k = pPeek(p);
        if (k == openK) depth += 1;
        else if (k == closeK) depth -= 1;
        pNext(p);
    }
}

bool isPrimTypeTok(int k) {
    switch (k) {
        case TK_VOID, TK_BOOL, TK_BYTE, TK_UBYTE, TK_SHORT, TK_USHORT,
             TK_INT_KW, TK_UINT, TK_LONG, TK_ULONG,
             TK_FLOAT_KW, TK_DOUBLE, TK_REAL,
             TK_CHAR_KW, TK_WCHAR, TK_DCHAR:
            return true;
        default:
            return false;
    }
}

bool isTypeQualTok(int k) {
    return k == TokKind.TK_CONST || k == TokKind.TK_IMMUTABLE ||
           k == TokKind.TK_SHARED || k == TokKind.TK_INOUT;
}

// Forward declarations (in parse_decl.d)
int parseStmt(ref Parser p);
int parseBlock(ref Parser p);
int parseDeclItem(ref Parser p, int inheritedFlags);
void parseDeclList(ref Parser p, int stopTok, int inheritedFlags, ref KidBuf outKb);
int parseFuncAttrs(ref Parser p);
void parseParamList(ref Parser p, ref KidBuf outParams, ref int outFlags);
void parseTParamList(ref Parser p, ref KidBuf outTParams);

// =========================================================================
// Type Parser
// =========================================================================

int parseType(ref Parser p) {
    int base = parseBasicType(p);
    if (p.failed) return 0;
    return parseTypeSuffixes(p, base);
}

int parseBasicType(ref Parser p) {
    int line = pLine(p);
    int k = pPeek(p);

    // Qualified type: const(T) / immutable(T) / shared(T) / inout(T)
    // or bare: const T / immutable T / shared T / inout T
    if (k == TokKind.TK_EXTERN) {
        pNext(p);
        if (pPeek(p) == TokKind.TK_LPAREN) pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
        return parseType(p);
    }
    if (isTypeQualTok(k)) {
        pNext(p);
        int qnode = newNode(NodeKind.NK_TY_QUAL, line);
        g_nodes[qnode].op = k;
        if (pMatch(p, TokKind.TK_LPAREN)) {
            int inner = parseType(p);
            pExpect(p, TokKind.TK_RPAREN, "expected ')' after qualified type");
            g_nodes[qnode].a = inner;
            return qnode;
        }
        int inner = parseType(p);
        g_nodes[qnode].a = inner;
        return qnode;
    }

    if (isPrimTypeTok(k)) {
        pNext(p);
        int n = newNode(NodeKind.NK_TY_PRIM, line);
        g_nodes[n].op = k;
        return n;
    }

    if (k == TokKind.TK_AUTO) {
        pNext(p);
        return newNode(NodeKind.NK_TY_AUTO, line);
    }

    if (k == TokKind.TK_TYPEOF) {
        pNext(p);
        pExpect(p, TokKind.TK_LPAREN, "expected '(' after typeof");
        int n = newNode(NodeKind.NK_TY_TYPEOF, line);
        if (pMatch(p, TokKind.TK_RETURN)) {
            g_nodes[n].flags = 1; // typeof(return)
        } else {
            g_nodes[n].a = parseExpr(p);
        }
        pExpect(p, TokKind.TK_RPAREN, "expected ')' after typeof");
        return parseTypeDotChain(p, n);
    }

    if (k == TokKind.TK_TRAITS) {
        int tr = parseTraitsExpr(p);
        int n = newNode(NodeKind.NK_TY_TRAITS, line);
        g_nodes[n].a = tr;
        return parseTypeDotChain(p, n);
    }

    if (k == TokKind.TK_VECTOR) {
        pNext(p);
        pExpect(p, TokKind.TK_LPAREN, "expected '(' after __vector");
        int inner = parseType(p);
        pExpect(p, TokKind.TK_RPAREN, "expected ')' after __vector");
        int n = newNode(NodeKind.NK_TY_VECTOR, line);
        g_nodes[n].a = inner;
        return n;
    }

    if (k == TokKind.TK_MIXIN) {
        int mx = parseMixinExpr(p);
        int n = newNode(NodeKind.NK_TY_IDENT, line);
        g_nodes[n].a = mx;
        g_nodes[n].flags = 2; // mixin type
        return parseTypeDotChain(p, n);
    }

    // Identifier / .Identifier chain (with optional !(...) template args)
    bool globalRoot = false;
    if (k == TokKind.TK_DOT) {
        globalRoot = true;
        pNext(p);
    }
    if (pPeek(p) != TokKind.TK_IDENT) {
        pError(p, "expected type");
        return 0;
    }
    Token id = pNext(p);
    int node = newNode(NodeKind.NK_TY_IDENT, id.line);
    g_nodes[node].name = id.strOff;
    if (globalRoot) g_nodes[node].flags = 1;
    if (pPeek(p) == TokKind.TK_BANG && pPeekAt(p, 1) != TokKind.TK_IS && pPeekAt(p, 1) != TokKind.TK_IN) {
        node = parseTemplateInst(p, node);
    }
    return parseTypeDotChain(p, node);
}

int parseTypeDotChain(ref Parser p, int cur) {
    while (pPeek(p) == TokKind.TK_DOT && pPeekAt(p, 1) == TokKind.TK_IDENT) {
        pNext(p); // '.'
        Token id = pNext(p);
        int dot = newNode(NodeKind.NK_DOT, id.line);
        g_nodes[dot].a = cur;
        g_nodes[dot].name = id.strOff;
        cur = dot;
        if (pPeek(p) == TokKind.TK_BANG && pPeekAt(p, 1) != TokKind.TK_IS && pPeekAt(p, 1) != TokKind.TK_IN) {
            cur = parseTemplateInst(p, cur);
        }
    }
    return cur;
}

int parseTypeSuffixes(ref Parser p, int ty) {
    while (!p.failed) {
        int line = pLine(p);
        int k = pPeek(p);
        if (k == TokKind.TK_STAR) {
            pNext(p);
            int n = newNode(NodeKind.NK_TY_PTR, line);
            g_nodes[n].a = ty;
            ty = n;
        } else if (k == TokKind.TK_LBRACK) {
            pNext(p);
            if (pMatch(p, TokKind.TK_RBRACK)) {
                int n = newNode(NodeKind.NK_TY_SLICE, line);
                g_nodes[n].a = ty;
                ty = n;
            } else {
                // Could be T[expr] (static array) or V[K] (assoc array)
                // Try parsing as type if followed by ']' and looks like a pure type,
                // otherwise parse as expression.
                int savedPos = p.pos;
                bool savedSpec = p.speculative;
                p.speculative = true;
                p.failed = false;
                int keyTy = parseType(p);
                bool isPureType = (!p.failed && pPeek(p) == TokKind.TK_RBRACK);
                p.speculative = savedSpec;
                p.failed = false;
                if (isPureType && keyTy > 0 &&
                    (g_nodes[keyTy].kind == NodeKind.NK_TY_PRIM ||
                     g_nodes[keyTy].kind == NodeKind.NK_TY_QUAL ||
                     g_nodes[keyTy].kind == NodeKind.NK_TY_PTR ||
                     g_nodes[keyTy].kind == NodeKind.NK_TY_SLICE ||
                     g_nodes[keyTy].kind == NodeKind.NK_TY_SARRAY ||
                     g_nodes[keyTy].kind == NodeKind.NK_TY_FUNC ||
                     g_nodes[keyTy].kind == NodeKind.NK_TY_DELEGATE)) {
                    pNext(p); // ']'
                    int n = newNode(NodeKind.NK_TY_AARRAY, line);
                    g_nodes[n].a = ty;
                    g_nodes[n].b = keyTy;
                    ty = n;
                } else {
                    p.pos = savedPos;
                    int dimExpr = parseExpr(p);
                    pExpect(p, TokKind.TK_RBRACK, "expected ']' in array type");
                    int n = newNode(NodeKind.NK_TY_SARRAY, line);
                    g_nodes[n].a = ty;
                    g_nodes[n].b = dimExpr;
                    ty = n;
                }
            }
        } else if (k == TokKind.TK_FUNCTION || k == TokKind.TK_DELEGATE) {
            pNext(p);
            int n = newNode(k == TokKind.TK_FUNCTION ? NodeKind.NK_TY_FUNC : NodeKind.NK_TY_DELEGATE, line);
            g_nodes[n].a = ty;
            KidBuf ps;
            kbInit(ps);
            int pflags = 0;
            parseParamList(p, ps, pflags);
            pflags |= parseFuncAttrs(p);
            g_nodes[n].flags = pflags;
            kbCommit(ps, n);
            ty = n;
        } else {
            break;
        }
    }
    return ty;
}

// =========================================================================
// Template Argument List: !(arg1, arg2, ...) or !singleArg
// =========================================================================

int parseOneTemplateArg(ref Parser p) {
    // A template argument can be a type OR an assign-expression!
    // Speculatively try parsing a type that ends cleanly at ',' or ')'!
    int savedPos = p.pos;
    bool savedSpec = p.speculative;
    p.speculative = true;
    p.failed = false;
    int ty = parseType(p);
    bool tyOk = (!p.failed && (pPeek(p) == TokKind.TK_COMMA || pPeek(p) == TokKind.TK_RPAREN));
    p.speculative = savedSpec;
    p.failed = false;

    if (tyOk && ty > 0) {
        // If it's a bare identifier (NK_TY_IDENT), keep as NK_IDENT_EXPR so sema can resolve
        // whether it's a type, variable, function, or alias; if it's clearly a type (prim/ptr/slice/qual/func/etc.),
        // wrap as NK_TYPE_EXPR!
        int tk = g_nodes[ty].kind;
        if (tk == NodeKind.NK_TY_PRIM || tk == NodeKind.NK_TY_QUAL ||
            tk == NodeKind.NK_TY_PTR || tk == NodeKind.NK_TY_SLICE ||
            tk == NodeKind.NK_TY_SARRAY || tk == NodeKind.NK_TY_AARRAY ||
            tk == NodeKind.NK_TY_FUNC || tk == NodeKind.NK_TY_DELEGATE ||
            tk == NodeKind.NK_TY_TYPEOF || tk == NodeKind.NK_TY_VECTOR) {
            int te = newNode(NodeKind.NK_TYPE_EXPR, g_nodes[ty].line);
            g_nodes[te].a = ty;
            return te;
        }
    }

    p.pos = savedPos;
    return parseAssignExpr(p);
}

int parseTemplateInst(ref Parser p, int callee) {
    int line = pLine(p);
    pExpect(p, TokKind.TK_BANG, "expected '!'");
    int inst = newNode(NodeKind.NK_TMPL_INST, line);
    g_nodes[inst].a = callee;
    KidBuf args;
    kbInit(args);
    if (pMatch(p, TokKind.TK_LPAREN)) {
        if (pPeek(p) != TokKind.TK_RPAREN) {
            while (!p.failed) {
                int arg = parseOneTemplateArg(p);
                kbPush(args, arg);
                if (!pMatch(p, TokKind.TK_COMMA)) break;
                if (pPeek(p) == TokKind.TK_RPAREN) break;
            }
        }
        pExpect(p, TokKind.TK_RPAREN, "expected ')' after template arguments");
    } else {
        // Single-token template argument: !Foo, !int, !42, !"str", !true, !null, !this, !super
        int k = pPeek(p);
        if (isPrimTypeTok(k)) {
            Token t = pNext(p);
            int ty = newNode(NodeKind.NK_TY_PRIM, t.line);
            g_nodes[ty].op = k;
            int te = newNode(NodeKind.NK_TYPE_EXPR, t.line);
            g_nodes[te].a = ty;
            kbPush(args, te);
        } else if (k == TokKind.TK_IDENT) {
            Token t = pNext(p);
            int id = newNode(NodeKind.NK_IDENT_EXPR, t.line);
            g_nodes[id].name = t.strOff;
            kbPush(args, id);
        } else if (k == TokKind.TK_INT) {
            Token t = pNext(p);
            int lit = newNode(NodeKind.NK_INT_LIT, t.line);
            g_nodes[lit].ival = t.ival;
            g_nodes[lit].flags = t.flags;
            kbPush(args, lit);
        } else if (k == TokKind.TK_FLOAT) {
            Token t = pNext(p);
            int lit = newNode(NodeKind.NK_FLOAT_LIT, t.line);
            g_nodes[lit].fval = t.fval;
            g_nodes[lit].flags = t.flags;
            kbPush(args, lit);
        } else if (k == TokKind.TK_STR) {
            Token t = pNext(p);
            int lit = newNode(NodeKind.NK_STR_LIT, t.line);
            g_nodes[lit].name = t.strOff;
            g_nodes[lit].ival = cast(ulong)t.strLen;
            g_nodes[lit].flags = t.flags;
            kbPush(args, lit);
        } else if (k == TokKind.TK_CHAR) {
            Token t = pNext(p);
            int lit = newNode(NodeKind.NK_CHAR_LIT, t.line);
            g_nodes[lit].ival = t.ival;
            kbPush(args, lit);
        } else if (k == TokKind.TK_TRUE || k == TokKind.TK_FALSE) {
            Token t = pNext(p);
            int lit = newNode(NodeKind.NK_BOOL_LIT, t.line);
            g_nodes[lit].ival = (k == TokKind.TK_TRUE) ? 1u : 0u;
            kbPush(args, lit);
        } else if (k == TokKind.TK_NULL) {
            Token t = pNext(p);
            kbPush(args, newNode(NodeKind.NK_NULL_LIT, t.line));
        } else if (k == TokKind.TK_THIS) {
            Token t = pNext(p);
            kbPush(args, newNode(NodeKind.NK_THIS_EXPR, t.line));
        } else if (k == TokKind.TK_SUPER) {
            Token t = pNext(p);
            kbPush(args, newNode(NodeKind.NK_SUPER_EXPR, t.line));
        } else if (k >= TokKind.TK_FILE_TOK && k <= TokKind.TK_VENDOR_TOK) {
            Token t = pNext(p);
            int sp = newNode(NodeKind.NK_SPECIAL_TOK, t.line);
            g_nodes[sp].op = k;
            kbPush(args, sp);
        } else {
            pError(p, "expected template argument after '!'");
        }
    }
    kbCommit(args, inst);
    return inst;
}

// =========================================================================
// Expression Parser (Full D2 Precedence)
// =========================================================================

int parseExpr(ref Parser p) {
    int lhs = parseAssignExpr(p);
    if (p.inNoComma || p.failed) return lhs;
    if (pPeek(p) != TokKind.TK_COMMA) return lhs;
    int line = pLine(p);
    int comma = newNode(NodeKind.NK_COMMA_EXPR, line);
    KidBuf kb;
    kbInit(kb);
    kbPush(kb, lhs);
    while (pMatch(p, TokKind.TK_COMMA)) {
        kbPush(kb, parseAssignExpr(p));
    }
    kbCommit(kb, comma);
    return comma;
}

bool isAssignOp(int k) {
    return k == TokKind.TK_ASSIGN ||
           (k >= TokKind.TK_PLUSEQ && k <= TokKind.TK_POWEQ);
}

int parseAssignExpr(ref Parser p) {
    int lhs = parseCondExpr(p);
    if (p.failed) return lhs;
    int k = pPeek(p);
    if (isAssignOp(k)) {
        int line = pLine(p);
        pNext(p);
        int rhs = parseAssignExpr(p);
        int n = newNode(NodeKind.NK_ASSIGN, line);
        g_nodes[n].op = k;
        g_nodes[n].a = lhs;
        g_nodes[n].b = rhs;
        return n;
    }
    return lhs;
}

int parseCondExpr(ref Parser p) {
    int cond = parseBinExpr(p, 1);
    if (p.failed) return cond;
    if (pMatch(p, TokKind.TK_QMARK)) {
        int line = pLine(p);
        bool savedNC = p.inNoComma;
        p.inNoComma = false;
        int tExpr = parseExpr(p);
        p.inNoComma = savedNC;
        pExpect(p, TokKind.TK_COLON, "expected ':' in ternary expression");
        int fExpr = parseCondExpr(p);
        int n = newNode(NodeKind.NK_TERNARY, line);
        g_nodes[n].a = cond;
        g_nodes[n].b = tExpr;
        g_nodes[n].c = fExpr;
        return n;
    }
    return cond;
}

int binOpPrec(int k) {
    switch (k) {
        case TK_OROR:                                         return 1;
        case TK_ANDAND:                                       return 2;
        case TK_PIPE:                                         return 3;
        case TK_CARET:                                        return 4;
        case TK_AMP:                                          return 5;
        case TK_EQEQ, TK_NEQ, TK_IS, TK_NOTIS,
             TK_IN, TK_NOTIN, TK_LT, TK_LE, TK_GT, TK_GE:     return 6;
        case TK_SHL, TK_SHR, TK_USHR:                         return 7;
        case TK_PLUS, TK_MINUS, TK_TILDE:                     return 8;
        case TK_STAR, TK_SLASH, TK_PERCENT:                   return 9;
        case TK_POW:                                          return 10;
        default:                                              return 0;
    }
}

int parseBinExpr(ref Parser p, int minPrec) {
    int lhs = parseUnaryExpr(p);
    if (p.failed) return lhs;
    while (!p.failed) {
        int k = pPeek(p);
        // Handle "! is" / "! in" with whitespace
        bool twoTokNot = false;
        if (k == TokKind.TK_BANG && pPeekAt(p, 1) == TokKind.TK_IS) {
            k = TokKind.TK_NOTIS;
            twoTokNot = true;
        } else if (k == TokKind.TK_BANG && pPeekAt(p, 1) == TokKind.TK_IN) {
            k = TokKind.TK_NOTIN;
            twoTokNot = true;
        }
        int prec = binOpPrec(k);
        if (prec < minPrec) break;
        int line = pLine(p);
        if (twoTokNot) { pNext(p); pNext(p); }
        else pNext(p);
        int nextMin = (k == TokKind.TK_POW) ? prec : prec + 1;
        int rhs = parseBinExpr(p, nextMin);
        int n = newNode(NodeKind.NK_BINARY, line);
        g_nodes[n].op = k;
        g_nodes[n].a = lhs;
        g_nodes[n].b = rhs;
        lhs = n;
    }
    return lhs;
}

int parseUnaryExpr(ref Parser p) {
    int line = pLine(p);
    int k = pPeek(p);

    if (k == TokKind.TK_AMP || k == TokKind.TK_STAR ||
        k == TokKind.TK_PLUS || k == TokKind.TK_MINUS ||
        k == TokKind.TK_TILDE || k == TokKind.TK_BANG ||
        k == TokKind.TK_PLUSPLUS || k == TokKind.TK_MINUSMINUS) {
        pNext(p);
        int sub = parseUnaryExpr(p);
        int n = newNode(NodeKind.NK_UNARY, line);
        g_nodes[n].op = k;
        g_nodes[n].a = sub;
        return n;
    }

    if (k == TokKind.TK_CAST) {
        pNext(p);
        pExpect(p, TokKind.TK_LPAREN, "expected '(' after cast");
        int n = newNode(NodeKind.NK_CAST, line);
        if (pMatch(p, TokKind.TK_RPAREN)) {
            // cast() expr (strip const/immutable/shared)
            g_nodes[n].a = 0;
        } else if (isTypeQualTok(pPeek(p)) && pPeekAt(p, 1) == TokKind.TK_RPAREN) {
            // cast(const) / cast(immutable) / cast(shared) / cast(inout)
            int qk = pNext(p).kind;
            pNext(p);
            g_nodes[n].op = qk;
            g_nodes[n].a = 0;
        } else {
            g_nodes[n].a = parseType(p);
            pExpect(p, TokKind.TK_RPAREN, "expected ')' after cast type");
        }
        g_nodes[n].b = parseUnaryExpr(p);
        return n;
    }

    if (k == TokKind.TK_DELETE) {
        pNext(p);
        int n = newNode(NodeKind.NK_DELETE_EXPR, line);
        g_nodes[n].a = parseUnaryExpr(p);
        return n;
    }

    return parsePostfixExpr(p);
}

int parseNewExpr(ref Parser p) {
    int line = pLine(p);
    pExpect(p, TokKind.TK_NEW, "expected 'new'");
    int n = newNode(NodeKind.NK_NEW, line);
    // Optional allocator args: new (args) Type(...)
    // (Skip if followed by type)
    if (pPeek(p) == TokKind.TK_CLASS) {
        // Anonymous class: new class (args) Base { ... }
        pNext(p);
        if (pPeek(p) == TokKind.TK_LPAREN) pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
        while (pPeek(p) != TokKind.TK_LBRACE && pPeek(p) != TokKind.TK_EOF) pNext(p);
        if (pPeek(p) == TokKind.TK_LBRACE) pSkipBalanced(p, TokKind.TK_LBRACE, TokKind.TK_RBRACE);
        return n;
    }
    int ty = parseBasicType(p);
    // Handle pointer/array suffixes on `new`: `new int[n]`, `new Foo*[n]`, `new Foo(a, b)`
    while (!p.failed) {
        if (pPeek(p) == TokKind.TK_STAR) {
            pNext(p);
            int pt = newNode(NodeKind.NK_TY_PTR, pLine(p));
            g_nodes[pt].a = ty;
            ty = pt;
        } else if (pPeek(p) == TokKind.TK_LBRACK) {
            pNext(p);
            if (pMatch(p, TokKind.TK_RBRACK)) {
                int sl = newNode(NodeKind.NK_TY_SLICE, pLine(p));
                g_nodes[sl].a = ty;
                ty = sl;
            } else {
                int dim = parseExpr(p);
                pExpect(p, TokKind.TK_RBRACK, "expected ']' in new array");
                if (pPeek(p) == TokKind.TK_LBRACK || pPeek(p) == TokKind.TK_STAR) {
                    int sa = newNode(NodeKind.NK_TY_SARRAY, pLine(p));
                    g_nodes[sa].a = ty;
                    g_nodes[sa].b = dim;
                    ty = sa;
                } else {
                    // Dynamic array allocation: new T[dim]
                    g_nodes[n].b = dim;
                    g_nodes[n].flags = 1; // new array
                    break;
                }
            }
        } else {
            break;
        }
    }
    g_nodes[n].a = ty;
    if (pPeek(p) == TokKind.TK_LPAREN) {
        KidBuf args;
        kbInit(args);
        parseArgList(p, args);
        kbCommit(args, n);
    }
    return n;
}

void parseArgList(ref Parser p, ref KidBuf args) {
    pExpect(p, TokKind.TK_LPAREN, "expected '('");
    if (pPeek(p) != TokKind.TK_RPAREN) {
        bool savedNC = p.inNoComma;
        p.inNoComma = true;
        while (!p.failed) {
            // Check named argument: ident ':' expr (not ternary!)
            if (pPeek(p) == TokKind.TK_IDENT && pPeekAt(p, 1) == TokKind.TK_COLON) {
                Token nm = pNext(p);
                pNext(p); // ':'
                int val = parseAssignExpr(p);
                int na = newNode(NodeKind.NK_NAMED_ARG, nm.line);
                g_nodes[na].name = nm.strOff;
                g_nodes[na].a = val;
                kbPush(args, na);
            } else {
                kbPush(args, parseAssignExpr(p));
            }
            if (!pMatch(p, TokKind.TK_COMMA)) break;
            if (pPeek(p) == TokKind.TK_RPAREN) break;
        }
        p.inNoComma = savedNC;
    }
    pExpect(p, TokKind.TK_RPAREN, "expected ')'");
}

int parsePostfixExpr(ref Parser p) {
    int expr = parsePrimaryExpr(p);
    if (p.failed) return expr;

    while (!p.failed) {
        int line = pLine(p);
        int k = pPeek(p);
        if (k == TokKind.TK_LPAREN) {
            int call = newNode(NodeKind.NK_CALL, line);
            g_nodes[call].a = expr;
            KidBuf args;
            kbInit(args);
            parseArgList(p, args);
            kbCommit(args, call);
            expr = call;
        } else if (k == TokKind.TK_LBRACK) {
            pNext(p);
            if (pMatch(p, TokKind.TK_RBRACK)) {
                // Full slice expr[]
                int sl = newNode(NodeKind.NK_SLICE, line);
                g_nodes[sl].a = expr;
                g_nodes[sl].b = 0;
                g_nodes[sl].c = 0;
                expr = sl;
            } else {
                int first = parseAssignExpr(p);
                if (pMatch(p, TokKind.TK_DOTDOT)) {
                    int upr = parseAssignExpr(p);
                    pExpect(p, TokKind.TK_RBRACK, "expected ']' after slice");
                    int sl = newNode(NodeKind.NK_SLICE, line);
                    g_nodes[sl].a = expr;
                    g_nodes[sl].b = first;
                    g_nodes[sl].c = upr;
                    expr = sl;
                } else {
                    int idx = newNode(NodeKind.NK_INDEX, line);
                    g_nodes[idx].a = expr;
                    g_nodes[idx].b = first;
                    if (pPeek(p) == TokKind.TK_COMMA) {
                        KidBuf extra;
                        kbInit(extra);
                        kbPush(extra, first);
                        while (pMatch(p, TokKind.TK_COMMA)) {
                            if (pPeek(p) == TokKind.TK_RBRACK) break;
                            kbPush(extra, parseAssignExpr(p));
                        }
                        kbCommit(extra, idx);
                    }
                    pExpect(p, TokKind.TK_RBRACK, "expected ']' after index");
                    expr = idx;
                }
            }
        } else if (k == TokKind.TK_DOT) {
            pNext(p);
            if (pPeek(p) == TokKind.TK_NEW) {
                int ne = parseNewExpr(p);
                int dot = newNode(NodeKind.NK_DOT, line);
                g_nodes[dot].a = expr;
                g_nodes[dot].b = ne;
                expr = dot;
            } else {
                Token mem = pNext(p);
                int dot = newNode(NodeKind.NK_DOT, mem.line);
                g_nodes[dot].a = expr;
                g_nodes[dot].name = mem.strOff;
                expr = dot;
            }
        } else if (k == TokKind.TK_BANG && pPeekAt(p, 1) != TokKind.TK_IS && pPeekAt(p, 1) != TokKind.TK_IN) {
            expr = parseTemplateInst(p, expr);
        } else if (k == TokKind.TK_PLUSPLUS || k == TokKind.TK_MINUSMINUS) {
            pNext(p);
            int u = newNode(NodeKind.NK_UNARY, line);
            g_nodes[u].op = k;
            g_nodes[u].flags = 1; // postfix!
            g_nodes[u].a = expr;
            expr = u;
        } else {
            break;
        }
    }
    return expr;
}

// =========================================================================
// Lambda / Function Literal Helper
// =========================================================================

bool looksLikeLambda(ref Parser p) {
    // Check:
    //   ident => ...
    //   ( ... ) [attrs] => ...
    //   ( ... ) [attrs] { ... }
    //   { ... }  (delegate literal, ONLY when in expression context)
    int k = pPeek(p);
    if (k == TokKind.TK_IDENT && pPeekAt(p, 1) == TokKind.TK_ARROW) return true;
    if (k == TokKind.TK_LPAREN) {
        int i = p.pos + 1;
        int depth = 1;
        while (i < p.len && depth > 0) {
            int tk = p.toks[i].kind;
            if (tk == TokKind.TK_LPAREN) depth += 1;
            else if (tk == TokKind.TK_RPAREN) depth -= 1;
            i += 1;
        }
        if (depth != 0) return false;
        // Skip optional function attributes after ')'
        while (i < p.len) {
            int tk = p.toks[i].kind;
            if (tk == TokKind.TK_PURE || tk == TokKind.TK_NOTHROW ||
                tk == TokKind.TK_CONST || tk == TokKind.TK_IMMUTABLE ||
                tk == TokKind.TK_SHARED || tk == TokKind.TK_INOUT ||
                tk == TokKind.TK_SCOPE || tk == TokKind.TK_REF ||
                tk == TokKind.TK_RETURN) {
                i += 1;
            } else if (tk == TokKind.TK_AT) {
                i += 2;
            } else {
                break;
            }
        }
        if (i < p.len && (p.toks[i].kind == TokKind.TK_ARROW || p.toks[i].kind == TokKind.TK_LBRACE)) {
            return true;
        }
    }
    return false;
}

int parseLambdaExpr(ref Parser p, int kindFlag) {
    // kindFlag: 0=inferred/delegate, 1=function, 2=delegate
    int line = pLine(p);
    int lam = newNode(NodeKind.NK_LAMBDA, line);
    g_nodes[lam].flags = kindFlag;

    // Optional return type for `function Ret(...)` / `delegate Ret(...)`
    if (kindFlag != 0 && pPeek(p) != TokKind.TK_LPAREN && pPeek(p) != TokKind.TK_LBRACE) {
        if (pMatch(p, TokKind.TK_REF)) g_nodes[lam].flags |= AttrFlags.AF_REF;
        g_nodes[lam].a = parseType(p);
    }

    KidBuf params;
    kbInit(params);
    if (pPeek(p) == TokKind.TK_IDENT && pPeekAt(p, 1) == TokKind.TK_ARROW) {
        Token id = pNext(p);
        int prm = newNode(NodeKind.NK_PARAM, id.line);
        g_nodes[prm].name = id.strOff;
        g_nodes[prm].a = newNode(NodeKind.NK_TY_AUTO, id.line);
        kbPush(params, prm);
    } else if (pPeek(p) == TokKind.TK_LPAREN) {
        int pflags = 0;
        parseParamList(p, params, pflags);
        g_nodes[lam].flags |= pflags;
    }
    kbCommit(params, lam);

    g_nodes[lam].flags |= parseFuncAttrs(p);

    if (pMatch(p, TokKind.TK_ARROW)) {
        int bodyExpr = parseAssignExpr(p);
        int ret = newNode(NodeKind.NK_RETURN, line);
        g_nodes[ret].a = bodyExpr;
        int blk = newNode(NodeKind.NK_BLOCK, line);
        KidBuf bkb;
        kbInit(bkb);
        kbPush(bkb, ret);
        kbCommit(bkb, blk);
        g_nodes[lam].b = blk;
    } else if (pPeek(p) == TokKind.TK_LBRACE) {
        g_nodes[lam].b = parseBlock(p);
    } else {
        pError(p, "expected '=>' or '{' in lambda expression");
    }
    return lam;
}

// =========================================================================
// is(...), __traits(...), typeid(...), import(...), mixin(...), assert(...)
// =========================================================================

int parseIsExpr(ref Parser p) {
    int line = pLine(p);
    pExpect(p, TokKind.TK_IS, "expected 'is'");
    pExpect(p, TokKind.TK_LPAREN, "expected '(' after is");
    int n = newNode(NodeKind.NK_IS_EXPR, line);

    g_nodes[n].a = parseType(p);
    // Optional alias identifier: is(T Ident ...)
    if (pPeek(p) == TokKind.TK_IDENT) {
        Token nm = pNext(p);
        g_nodes[n].name = nm.strOff;
    }
    // Optional : Spec or == Spec
    if (pPeek(p) == TokKind.TK_COLON || pPeek(p) == TokKind.TK_EQEQ) {
        g_nodes[n].op = pNext(p).kind;
        int sk = pPeek(p);
        // Spec keywords: struct, union, class, interface, enum, function, delegate, super, return, __parameters, const, immutable, shared, inout, module, package
        if (sk == TokKind.TK_STRUCT || sk == TokKind.TK_UNION || sk == TokKind.TK_CLASS ||
            sk == TokKind.TK_INTERFACE || sk == TokKind.TK_ENUM || sk == TokKind.TK_FUNCTION ||
            sk == TokKind.TK_DELEGATE || sk == TokKind.TK_SUPER || sk == TokKind.TK_RETURN ||
            sk == TokKind.TK_PARAMETERS || sk == TokKind.TK_MODULE || sk == TokKind.TK_PACKAGE ||
            (isTypeQualTok(sk) && (pPeekAt(p, 1) == TokKind.TK_RPAREN || pPeekAt(p, 1) == TokKind.TK_COMMA))) {
            pNext(p);
            g_nodes[n].flags = sk;
        } else {
            g_nodes[n].b = parseType(p);
        }
        // Optional template parameter list after ',' inside is(T == U[], U)
        if (pMatch(p, TokKind.TK_COMMA)) {
            KidBuf tps;
            kbInit(tps);
            while (pPeek(p) != TokKind.TK_RPAREN && pPeek(p) != TokKind.TK_EOF && !p.failed) {
                int tp = newNode(NodeKind.NK_TPARAM, pLine(p));
                if (pMatch(p, TokKind.TK_ALIAS)) g_nodes[tp].flags |= 1;
                if (pPeek(p) == TokKind.TK_IDENT) {
                    g_nodes[tp].name = pNext(p).strOff;
                    if (pMatch(p, TokKind.TK_DOTDOTDOT)) g_nodes[tp].flags |= 2;
                    if (pMatch(p, TokKind.TK_COLON)) g_nodes[tp].a = parseType(p);
                    if (pMatch(p, TokKind.TK_ASSIGN)) g_nodes[tp].b = parseOneTemplateArg(p);
                } else {
                    // Value template parameter e.g. `size_t N`
                    g_nodes[tp].a = parseType(p);
                    if (pPeek(p) == TokKind.TK_IDENT) g_nodes[tp].name = pNext(p).strOff;
                }
                kbPush(tps, tp);
                if (!pMatch(p, TokKind.TK_COMMA)) break;
            }
            kbCommit(tps, n);
        }
    }
    pExpect(p, TokKind.TK_RPAREN, "expected ')' after is(...)");
    return n;
}

int parseTraitsExpr(ref Parser p) {
    int line = pLine(p);
    pExpect(p, TokKind.TK_TRAITS, "expected '__traits'");
    pExpect(p, TokKind.TK_LPAREN, "expected '(' after __traits");
    int n = newNode(NodeKind.NK_TRAITS_EXPR, line);
    if (pPeek(p) == TokKind.TK_IDENT) {
        g_nodes[n].name = pNext(p).strOff;
    } else {
        pError(p, "expected trait identifier");
    }
    KidBuf args;
    kbInit(args);
    while (pMatch(p, TokKind.TK_COMMA)) {
        if (pPeek(p) == TokKind.TK_RPAREN) break;
        kbPush(args, parseOneTemplateArg(p));
    }
    pExpect(p, TokKind.TK_RPAREN, "expected ')' after __traits");
    kbCommit(args, n);
    return n;
}

int parseMixinExpr(ref Parser p) {
    int line = pLine(p);
    pExpect(p, TokKind.TK_MIXIN, "expected 'mixin'");
    pExpect(p, TokKind.TK_LPAREN, "expected '(' after mixin");
    int n = newNode(NodeKind.NK_MIXIN_EXPR, line);
    KidBuf args;
    kbInit(args);
    bool savedNC = p.inNoComma;
    p.inNoComma = true;
    while (pPeek(p) != TokKind.TK_RPAREN && pPeek(p) != TokKind.TK_EOF && !p.failed) {
        kbPush(args, parseAssignExpr(p));
        if (!pMatch(p, TokKind.TK_COMMA)) break;
    }
    p.inNoComma = savedNC;
    pExpect(p, TokKind.TK_RPAREN, "expected ')' after mixin(...)");
    if (args.len > 0) g_nodes[n].a = args.data[0];
    kbCommit(args, n);
    return n;
}

// =========================================================================
// Primary Expression Parser
// =========================================================================

int parsePrimaryExpr(ref Parser p) {
    int line = pLine(p);
    int k = pPeek(p);

    if (k == TokKind.TK_INT) {
        Token t = pNext(p);
        int n = newNode(NodeKind.NK_INT_LIT, t.line);
        g_nodes[n].ival = t.ival;
        g_nodes[n].flags = t.flags;
        g_nodes[n].name = t.strOff;
        return n;
    }
    if (k == TokKind.TK_FLOAT) {
        Token t = pNext(p);
        int n = newNode(NodeKind.NK_FLOAT_LIT, t.line);
        g_nodes[n].fval = t.fval;
        g_nodes[n].flags = t.flags;
        g_nodes[n].name = t.strOff;
        return n;
    }
    if (k == TokKind.TK_CHAR) {
        Token t = pNext(p);
        int n = newNode(NodeKind.NK_CHAR_LIT, t.line);
        g_nodes[n].ival = t.ival;
        return n;
    }
    if (k == TokKind.TK_STR) {
        Token t = pNext(p);
        int n = newNode(NodeKind.NK_STR_LIT, t.line);
        g_nodes[n].name = t.strOff;
        g_nodes[n].ival = cast(ulong)t.strLen;
        g_nodes[n].flags = t.flags;
        return n;
    }
    if (k == TokKind.TK_TRUE || k == TokKind.TK_FALSE) {
        pNext(p);
        int n = newNode(NodeKind.NK_BOOL_LIT, line);
        g_nodes[n].ival = (k == TokKind.TK_TRUE) ? 1u : 0u;
        return n;
    }
    if (k == TokKind.TK_NULL) {
        pNext(p);
        return newNode(NodeKind.NK_NULL_LIT, line);
    }
    if (k == TokKind.TK_THIS) {
        pNext(p);
        return newNode(NodeKind.NK_THIS_EXPR, line);
    }
    if (k == TokKind.TK_SUPER) {
        pNext(p);
        return newNode(NodeKind.NK_SUPER_EXPR, line);
    }
    if (k == TokKind.TK_DOLLAR) {
        pNext(p);
        return newNode(NodeKind.NK_DOLLAR_EXPR, line);
    }
    if (k >= TokKind.TK_FILE_TOK && k <= TokKind.TK_VENDOR_TOK) {
        Token t = pNext(p);
        int n = newNode(NodeKind.NK_SPECIAL_TOK, t.line);
        g_nodes[n].op = k;
        return n;
    }

    // Lambda: ident => expr, (params) => expr, (params) { ... }, function ..., delegate ..., { ... }
    if (k == TokKind.TK_FUNCTION) {
        pNext(p);
        return parseLambdaExpr(p, 1);
    }
    if (k == TokKind.TK_DELEGATE) {
        pNext(p);
        return parseLambdaExpr(p, 2);
    }
    if (k == TokKind.TK_LBRACE) {
        return parseLambdaExpr(p, 0);
    }
    if (looksLikeLambda(p)) {
        return parseLambdaExpr(p, 0);
    }

    // Global scope lookup: .ident
    if (k == TokKind.TK_DOT && pPeekAt(p, 1) == TokKind.TK_IDENT) {
        pNext(p);
        Token t = pNext(p);
        int n = newNode(NodeKind.NK_IDENT_EXPR, t.line);
        g_nodes[n].name = t.strOff;
        g_nodes[n].flags = 1; // leading '.'
        return n;
    }

    if (k == TokKind.TK_IDENT) {
        Token t = pNext(p);
        int n = newNode(NodeKind.NK_IDENT_EXPR, t.line);
        g_nodes[n].name = t.strOff;
        return n;
    }

    // Parenthesized expression or (Type).prop
    if (k == TokKind.TK_LPAREN) {
        // Check (Type).prop pattern (e.g., (const(char)*).sizeof or (int*).init)
        int savedPos = p.pos;
        bool savedSpec = p.speculative;
        p.speculative = true;
        p.failed = false;
        pNext(p); // '('
        int maybeTy = parseType(p);
        bool isTypeDot = (!p.failed && pPeek(p) == TokKind.TK_RPAREN && pPeekAt(p, 1) == TokKind.TK_DOT);
        p.speculative = savedSpec;
        p.failed = false;
        if (isTypeDot && maybeTy > 0 &&
            (g_nodes[maybeTy].kind == NodeKind.NK_TY_PRIM ||
             g_nodes[maybeTy].kind == NodeKind.NK_TY_QUAL ||
             g_nodes[maybeTy].kind == NodeKind.NK_TY_PTR ||
             g_nodes[maybeTy].kind == NodeKind.NK_TY_SLICE ||
             g_nodes[maybeTy].kind == NodeKind.NK_TY_SARRAY ||
             g_nodes[maybeTy].kind == NodeKind.NK_TY_FUNC ||
             g_nodes[maybeTy].kind == NodeKind.NK_TY_DELEGATE ||
             g_nodes[maybeTy].kind == NodeKind.NK_TY_TYPEOF)) {
            pNext(p); // ')'
            int te = newNode(NodeKind.NK_TYPE_EXPR, line);
            g_nodes[te].a = maybeTy;
            return te;
        }
        p.pos = savedPos;
        pNext(p); // '('
        bool savedNC = p.inNoComma;
        p.inNoComma = false;
        int e = parseExpr(p);
        p.inNoComma = savedNC;
        pExpect(p, TokKind.TK_RPAREN, "expected ')'");
        return e;
    }

    if (k == TokKind.TK_NEW) {
        return parseNewExpr(p);
    }

    // Array / Associative Array Literal: [e1, e2, ...] or [k1: v1, k2: v2]
    if (k == TokKind.TK_LBRACK) {
        pNext(p);
        int arr = newNode(NodeKind.NK_ARRAY_LIT, line);
        KidBuf elems;
        kbInit(elems);
        bool savedNC = p.inNoComma;
        p.inNoComma = true;
        while (pPeek(p) != TokKind.TK_RBRACK && pPeek(p) != TokKind.TK_EOF && !p.failed) {
            int el = parseInitializer(p);
            if (pMatch(p, TokKind.TK_COLON)) {
                int val = parseInitializer(p);
                int kv = newNode(NodeKind.NK_KEY_VAL, pLine(p));
                g_nodes[kv].a = el;
                g_nodes[kv].b = val;
                g_nodes[arr].flags = 1; // associative / keyed array literal
                kbPush(elems, kv);
            } else {
                kbPush(elems, el);
            }
            if (!pMatch(p, TokKind.TK_COMMA)) break;
        }
        p.inNoComma = savedNC;
        pExpect(p, TokKind.TK_RBRACK, "expected ']'");
        kbCommit(elems, arr);
        return arr;
    }

    if (k == TokKind.TK_IS) {
        return parseIsExpr(p);
    }

    if (k == TokKind.TK_TRAITS) {
        return parseTraitsExpr(p);
    }

    if (k == TokKind.TK_TYPEID) {
        pNext(p);
        pExpect(p, TokKind.TK_LPAREN, "expected '(' after typeid");
        int n = newNode(NodeKind.NK_TYPEID_EXPR, line);
        g_nodes[n].a = parseOneTemplateArg(p);
        pExpect(p, TokKind.TK_RPAREN, "expected ')' after typeid");
        return n;
    }

    if (k == TokKind.TK_IMPORT) {
        pNext(p);
        pExpect(p, TokKind.TK_LPAREN, "expected '(' after import");
        int n = newNode(NodeKind.NK_IMPORT_EXPR, line);
        bool savedNC = p.inNoComma;
        p.inNoComma = true;
        g_nodes[n].a = parseAssignExpr(p);
        p.inNoComma = savedNC;
        pExpect(p, TokKind.TK_RPAREN, "expected ')' after import(...)");
        return n;
    }

    if (k == TokKind.TK_MIXIN) {
        return parseMixinExpr(p);
    }

    if (k == TokKind.TK_ASSERT) {
        pNext(p);
        pExpect(p, TokKind.TK_LPAREN, "expected '(' after assert");
        int n = newNode(NodeKind.NK_ASSERT_EXPR, line);
        bool savedNC = p.inNoComma;
        p.inNoComma = true;
        g_nodes[n].a = parseAssignExpr(p);
        if (pMatch(p, TokKind.TK_COMMA)) {
            if (pPeek(p) != TokKind.TK_RPAREN) {
                g_nodes[n].b = parseAssignExpr(p);
            }
        }
        p.inNoComma = savedNC;
        pExpect(p, TokKind.TK_RPAREN, "expected ')' after assert");
        return n;
    }

    // Type-as-primary: int.max, char.sizeof, typeof(x).stringof, const(char).sizeof, __vector(int[4]).init
    if (isPrimTypeTok(k) || isTypeQualTok(k) || k == TokKind.TK_TYPEOF || k == TokKind.TK_VECTOR) {
        int ty = parseBasicType(p);
        int te = newNode(NodeKind.NK_TYPE_EXPR, line);
        g_nodes[te].a = ty;
        return te;
    }

    pError(p, "unexpected token in expression");
    return 0;
}

// =========================================================================
// Initializer Parser (handles `void`, `{ field: val }`, and assign-expr)
// =========================================================================

int parseInitializer(ref Parser p) {
    int line = pLine(p);
    if (pPeek(p) == TokKind.TK_VOID) {
        pNext(p);
        return newNode(NodeKind.NK_VOID_INIT, line);
    }
    if (pPeek(p) == TokKind.TK_LBRACE) {
        // Struct initializer: { a: 1, b: 2 } or { 1, 2 }
        pNext(p);
        int sl = newNode(NodeKind.NK_STRUCT_LIT, line);
        KidBuf kb;
        kbInit(kb);
        bool savedNC = p.inNoComma;
        p.inNoComma = true;
        while (pPeek(p) != TokKind.TK_RBRACE && pPeek(p) != TokKind.TK_EOF && !p.failed) {
            if (pPeek(p) == TokKind.TK_IDENT && pPeekAt(p, 1) == TokKind.TK_COLON) {
                Token nm = pNext(p);
                pNext(p); // ':'
                int val = parseInitializer(p);
                int na = newNode(NodeKind.NK_NAMED_ARG, nm.line);
                g_nodes[na].name = nm.strOff;
                g_nodes[na].a = val;
                kbPush(kb, na);
            } else {
                kbPush(kb, parseInitializer(p));
            }
            if (!pMatch(p, TokKind.TK_COMMA)) break;
        }
        p.inNoComma = savedNC;
        pExpect(p, TokKind.TK_RBRACE, "expected '}' in struct initializer");
        kbCommit(kb, sl);
        return sl;
    }
    bool savedNC = p.inNoComma;
    p.inNoComma = true;
    int e = parseAssignExpr(p);
    p.inNoComma = savedNC;
    return e;
}
