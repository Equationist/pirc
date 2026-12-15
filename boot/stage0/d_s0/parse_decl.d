// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT
//
// Stage-0 D -> PIR v1.0.0 HIR bootstrap compiler (d_s0): D2 declarations,
// attributes, templates, conditional compilation, and statements parser.
module d_s0_parse_decl;

import d_s0_common;
import d_s0_lex;
import d_s0_ast;
import d_s0_parse_expr;

// =========================================================================
// Function / Parameter / Template-Parameter Helpers
// =========================================================================

int parseFuncAttrs(ref Parser p) {
    int flags = 0;
    while (!p.failed) {
        int k = pPeek(p);
        if (k == TokKind.TK_PURE)          { flags |= AttrFlags.AF_PURE; pNext(p); }
        else if (k == TokKind.TK_NOTHROW)  { flags |= AttrFlags.AF_NOTHROW; pNext(p); }
        else if (k == TokKind.TK_CONST)    { flags |= AttrFlags.AF_CONST; pNext(p); }
        else if (k == TokKind.TK_IMMUTABLE){ flags |= AttrFlags.AF_IMMUTABLE; pNext(p); }
        else if (k == TokKind.TK_SHARED)   { flags |= AttrFlags.AF_SHARED; pNext(p); }
        else if (k == TokKind.TK_INOUT)    { flags |= AttrFlags.AF_INOUT; pNext(p); }
        else if (k == TokKind.TK_SCOPE)    { flags |= AttrFlags.AF_SCOPE; pNext(p); }
        else if (k == TokKind.TK_REF)      { flags |= AttrFlags.AF_REF; pNext(p); }
        else if (k == TokKind.TK_RETURN)   { pNext(p); }
        else if (k == TokKind.TK_FINAL)    { flags |= AttrFlags.AF_FINAL; pNext(p); }
        else if (k == TokKind.TK_OVERRIDE) { flags |= AttrFlags.AF_OVERRIDE; pNext(p); }
        else if (k == TokKind.TK_AT) {
            pNext(p);
            if (pPeek(p) == TokKind.TK_LPAREN) {
                pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
            } else if (pPeek(p) == TokKind.TK_IDENT) {
                pNext(p);
                if (pPeek(p) == TokKind.TK_BANG) {
                    pNext(p);
                    if (pPeek(p) == TokKind.TK_LPAREN) pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
                    else pNext(p);
                }
                if (pPeek(p) == TokKind.TK_LPAREN) pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
            }
        } else {
            break;
        }
    }
    return flags;
}

void parseParamList(ref Parser p, ref KidBuf outParams, ref int outFlags) {
    pExpect(p, TokKind.TK_LPAREN, "expected '(' for parameter list");
    while (pPeek(p) != TokKind.TK_RPAREN && pPeek(p) != TokKind.TK_EOF && !p.failed) {
        if (pMatch(p, TokKind.TK_DOTDOTDOT)) {
            outFlags |= AttrFlags.AF_VARIADIC;
            break;
        }
        int line = pLine(p);
        int pflags = 0;
        // Parameter storage classes
        while (!p.failed) {
            int k = pPeek(p);
            if (k == TokKind.TK_REF)            { pflags |= AttrFlags.AF_REF; pNext(p); }
            else if (k == TokKind.TK_OUT)       { pflags |= AttrFlags.AF_OUT; pNext(p); }
            else if (k == TokKind.TK_IN)        { pflags |= AttrFlags.AF_CONST; pNext(p); }
            else if (k == TokKind.TK_LAZY)      { pflags |= AttrFlags.AF_LAZY; pNext(p); }
            else if (k == TokKind.TK_SCOPE)     { pflags |= AttrFlags.AF_SCOPE; pNext(p); }
            else if (k == TokKind.TK_RETURN)    { pNext(p); }
            else if (k == TokKind.TK_AUTO)      { pflags |= AttrFlags.AF_AUTO; pNext(p); }
            else if (k == TokKind.TK_FINAL)     { pNext(p); }
            else if (k == TokKind.TK_CONST && pPeekAt(p, 1) != TokKind.TK_LPAREN) { pflags |= AttrFlags.AF_CONST; pNext(p); }
            else if (k == TokKind.TK_IMMUTABLE && pPeekAt(p, 1) != TokKind.TK_LPAREN) { pflags |= AttrFlags.AF_IMMUTABLE; pNext(p); }
            else if (k == TokKind.TK_SHARED && pPeekAt(p, 1) != TokKind.TK_LPAREN) { pflags |= AttrFlags.AF_SHARED; pNext(p); }
            else if (k == TokKind.TK_INOUT && pPeekAt(p, 1) != TokKind.TK_LPAREN) { pflags |= AttrFlags.AF_INOUT; pNext(p); }
            else if (k == TokKind.TK_AT) {
                pNext(p);
                if (pPeek(p) == TokKind.TK_LPAREN) pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
                else if (pPeek(p) == TokKind.TK_IDENT) {
                    pNext(p);
                    if (pPeek(p) == TokKind.TK_LPAREN) pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
                }
            } else {
                break;
            }
        }
        // Check for untyped lambda param: `(x, y) => ...` or `(ref x)`
        int prm = newNode(NodeKind.NK_PARAM, line);
        g_nodes[prm].flags = pflags;
        if (pPeek(p) == TokKind.TK_IDENT &&
            (pPeekAt(p, 1) == TokKind.TK_COMMA || pPeekAt(p, 1) == TokKind.TK_RPAREN ||
             pPeekAt(p, 1) == TokKind.TK_ASSIGN || pPeekAt(p, 1) == TokKind.TK_DOTDOTDOT)) {
            // Could be unnamed type param `void foo(Foo)` OR untyped lambda param `(x) => ...`
            // Store as BOTH name and type-ident so sema distinguishes!
            Token t = pNext(p);
            int ty = newNode(NodeKind.NK_TY_IDENT, t.line);
            g_nodes[ty].name = t.strOff;
            g_nodes[prm].a = ty;
            g_nodes[prm].name = t.strOff;
            g_nodes[prm].op = 1; // ambiguous single-ident param
        } else {
            int ty = parseType(p);
            g_nodes[prm].a = ty;
            if (pPeek(p) == TokKind.TK_IDENT) {
                g_nodes[prm].name = pNext(p).strOff;
            }
        }
        if (pMatch(p, TokKind.TK_ASSIGN)) {
            bool savedNC = p.inNoComma;
            p.inNoComma = true;
            g_nodes[prm].b = parseAssignExpr(p);
            p.inNoComma = savedNC;
        }
        if (pMatch(p, TokKind.TK_DOTDOTDOT)) {
            g_nodes[prm].flags |= AttrFlags.AF_VARIADIC;
        }
        kbPush(outParams, prm);
        if (!pMatch(p, TokKind.TK_COMMA)) break;
    }
    pExpect(p, TokKind.TK_RPAREN, "expected ')' after parameter list");
}

void parseTParamList(ref Parser p, ref KidBuf outTParams) {
    pExpect(p, TokKind.TK_LPAREN, "expected '(' for template parameter list");
    while (pPeek(p) != TokKind.TK_RPAREN && pPeek(p) != TokKind.TK_EOF && !p.failed) {
        int line = pLine(p);
        int tp = newNode(NodeKind.NK_TPARAM, line);
        if (pMatch(p, TokKind.TK_ALIAS)) {
            g_nodes[tp].flags |= 1; // alias param
            // Optional typed alias param: `alias int x` or `alias x`
            if (pPeek(p) == TokKind.TK_IDENT &&
                (pPeekAt(p, 1) == TokKind.TK_COMMA || pPeekAt(p, 1) == TokKind.TK_RPAREN ||
                 pPeekAt(p, 1) == TokKind.TK_COLON || pPeekAt(p, 1) == TokKind.TK_ASSIGN)) {
                g_nodes[tp].name = pNext(p).strOff;
            } else {
                g_nodes[tp].a = parseType(p);
                if (pPeek(p) == TokKind.TK_IDENT) g_nodes[tp].name = pNext(p).strOff;
            }
            if (pMatch(p, TokKind.TK_COLON)) g_nodes[tp].c = parseOneTemplateArg(p);
            if (pMatch(p, TokKind.TK_ASSIGN)) g_nodes[tp].b = parseOneTemplateArg(p);
        } else if (pMatch(p, TokKind.TK_THIS)) {
            g_nodes[tp].flags |= 4; // template this param
            if (pPeek(p) == TokKind.TK_IDENT) g_nodes[tp].name = pNext(p).strOff;
        } else {
            // Either TypeParam `T [: Spec] [= Def]` or TupleParam `T...` or ValueParam `Type name [: Val] [= Def]`
            if (pPeek(p) == TokKind.TK_IDENT &&
                (pPeekAt(p, 1) == TokKind.TK_COMMA || pPeekAt(p, 1) == TokKind.TK_RPAREN ||
                 pPeekAt(p, 1) == TokKind.TK_COLON || pPeekAt(p, 1) == TokKind.TK_ASSIGN ||
                 pPeekAt(p, 1) == TokKind.TK_DOTDOTDOT)) {
                g_nodes[tp].name = pNext(p).strOff;
                if (pMatch(p, TokKind.TK_DOTDOTDOT)) {
                    g_nodes[tp].flags |= 2; // tuple param
                } else {
                    if (pMatch(p, TokKind.TK_COLON)) g_nodes[tp].c = parseType(p);
                    if (pMatch(p, TokKind.TK_ASSIGN)) g_nodes[tp].b = parseType(p);
                }
            } else {
                // Value parameter: Type name [: spec] [= default]
                g_nodes[tp].flags |= 8; // value param
                g_nodes[tp].a = parseType(p);
                if (pPeek(p) == TokKind.TK_IDENT) g_nodes[tp].name = pNext(p).strOff;
                if (pMatch(p, TokKind.TK_COLON)) {
                    bool savedNC = p.inNoComma; p.inNoComma = true;
                    g_nodes[tp].c = parseAssignExpr(p);
                    p.inNoComma = savedNC;
                }
                if (pMatch(p, TokKind.TK_ASSIGN)) {
                    bool savedNC = p.inNoComma; p.inNoComma = true;
                    g_nodes[tp].b = parseAssignExpr(p);
                    p.inNoComma = savedNC;
                }
            }
        }
        kbPush(outTParams, tp);
        if (!pMatch(p, TokKind.TK_COMMA)) break;
    }
    pExpect(p, TokKind.TK_RPAREN, "expected ')' after template parameter list");
}

void parseFuncContractsAndBody(ref Parser p, int fnNode) {
    // Parse optional `in { ... }`, `in (expr)`, `out [(id)] { ... }`, `out (id; expr)`, `do` / `body`
    while (!p.failed) {
        int k = pPeek(p);
        if (k == TokKind.TK_IN) {
            pNext(p);
            if (pPeek(p) == TokKind.TK_LPAREN) {
                pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
            } else if (pPeek(p) == TokKind.TK_LBRACE) {
                pSkipBalanced(p, TokKind.TK_LBRACE, TokKind.TK_RBRACE);
            }
        } else if (k == TokKind.TK_OUT) {
            pNext(p);
            if (pPeek(p) == TokKind.TK_LPAREN) {
                pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
            }
            if (pPeek(p) == TokKind.TK_LBRACE) {
                pSkipBalanced(p, TokKind.TK_LBRACE, TokKind.TK_RBRACE);
            }
        } else {
            break;
        }
    }
    if (pPeek(p) == TokKind.TK_DO) {
        pNext(p);
    } else if (pPeek(p) == TokKind.TK_IDENT && spEqStr(pCur(p).strOff, "body")) {
        pNext(p);
    }

    if (pPeek(p) == TokKind.TK_LBRACE) {
        int b = parseBlock(p);
        g_nodes[fnNode].b = b;
    } else if (pMatch(p, TokKind.TK_ARROW)) {
        int line = pLine(p);
        int e = parseExpr(p);
        pExpect(p, TokKind.TK_SEMI, "expected ';' after shortened function body");
        int ret = newNode(NodeKind.NK_RETURN, line);
        g_nodes[ret].a = e;
        int blk = newNode(NodeKind.NK_BLOCK, line);
        KidBuf kb;
        kbInit(kb);
        kbPush(kb, ret);
        kbCommit(kb, blk);
        g_nodes[fnNode].b = blk;
    } else {
        pExpect(p, TokKind.TK_SEMI, "expected ';' or '{' for function body");
    }
}

// =========================================================================
// Qualified Name Helper (foo.bar.baz)
// =========================================================================

int parseQualNameStr(ref Parser p) {
    StrBuf sb;
    sbInit(sb);
    if (pPeek(p) == TokKind.TK_IDENT) {
        sbStr(sb, spAt(pNext(p).strOff));
    }
    while (pPeek(p) == TokKind.TK_DOT && pPeekAt(p, 1) == TokKind.TK_IDENT) {
        pNext(p);
        sbChar(sb, '.');
        sbStr(sb, spAt(pNext(p).strOff));
    }
    int r = spInternN(sb.data, sb.len);
    free(sb.data);
    return r;
}

// =========================================================================
// Import Declaration Parser
// =========================================================================

int parseImportDecl(ref Parser p, int flags) {
    int line = pLine(p);
    pExpect(p, TokKind.TK_IMPORT, "expected 'import'");
    int imp = newNode(NodeKind.NK_IMPORT, line);
    g_nodes[imp].flags = flags;
    KidBuf kb;
    kbInit(kb);

    while (!p.failed) {
        int item = newNode(NodeKind.NK_IMPORT_BIND, pLine(p));
        // Could be `alias = mod.name` or `mod.name`
        if (pPeek(p) == TokKind.TK_IDENT && pPeekAt(p, 1) == TokKind.TK_ASSIGN) {
            g_nodes[item].name2 = pNext(p).strOff; // local alias name
            pNext(p); // '='
            g_nodes[item].name = parseQualNameStr(p);
        } else {
            g_nodes[item].name = parseQualNameStr(p);
        }
        // Selective imports: `: sym1, local = sym2`
        if (pMatch(p, TokKind.TK_COLON)) {
            g_nodes[item].flags = 1; // selective
            KidBuf binds;
            kbInit(binds);
            while (!p.failed) {
                int b = newNode(NodeKind.NK_IMPORT_BIND, pLine(p));
                if (pPeek(p) == TokKind.TK_IDENT && pPeekAt(p, 1) == TokKind.TK_ASSIGN) {
                    g_nodes[b].name2 = pNext(p).strOff; // local alias
                    pNext(p);
                    g_nodes[b].name = parseQualNameStr(p); // target (possibly dotted e.g. GC.BlkInfo)
                } else if (pPeek(p) == TokKind.TK_IDENT) {
                    int nm = pNext(p).strOff;
                    g_nodes[b].name = nm;
                    g_nodes[b].name2 = nm;
                } else {
                    break;
                }
                kbPush(binds, b);
                if (!pMatch(p, TokKind.TK_COMMA)) break;
            }
            kbCommit(binds, item);
            kbPush(kb, item);
            break; // selective import extends to ';'
        }
        kbPush(kb, item);
        if (!pMatch(p, TokKind.TK_COMMA)) break;
    }
    pExpect(p, TokKind.TK_SEMI, "expected ';' after import");
    kbCommit(kb, imp);
    return imp;
}

// =========================================================================
// Conditional Compilation: version / debug / static if / static foreach
// =========================================================================

int parseCondBody(ref Parser p, bool isStmtCtx, int inheritedFlags) {
    if (pPeek(p) == TokKind.TK_LBRACE) {
        if (isStmtCtx) return parseBlock(p);
        pNext(p);
        int blk = newNode(NodeKind.NK_ATTR_BLK, pLine(p));
        g_nodes[blk].flags = inheritedFlags;
        KidBuf kb;
        kbInit(kb);
        parseDeclList(p, TokKind.TK_RBRACE, inheritedFlags, kb);
        pExpect(p, TokKind.TK_RBRACE, "expected '}'");
        kbCommit(kb, blk);
        return blk;
    }
    if (isStmtCtx) return parseStmt(p);
    return parseDeclItem(p, inheritedFlags);
}

int parseVersionDeclOrStmt(ref Parser p, bool isStmtCtx, int inheritedFlags) {
    int line = pLine(p);
    pExpect(p, TokKind.TK_VERSION, "expected 'version'");
    if (pMatch(p, TokKind.TK_ASSIGN)) {
        // version = Ident; or version = Int;
        int va = newNode(NodeKind.NK_VERSION_ASSIGN, line);
        if (pPeek(p) == TokKind.TK_IDENT) g_nodes[va].name = pNext(p).strOff;
        else if (pPeek(p) == TokKind.TK_INT) g_nodes[va].ival = pNext(p).ival;
        pExpect(p, TokKind.TK_SEMI, "expected ';' after version assignment");
        return va;
    }
    pExpect(p, TokKind.TK_LPAREN, "expected '(' after version");
    int vb = newNode(NodeKind.NK_VERSION_BLK, line);
    if (pPeek(p) == TokKind.TK_IDENT || pPeek(p) == TokKind.TK_UNITTEST || pPeek(p) == TokKind.TK_ASSERT) {
        g_nodes[vb].name = pNext(p).strOff;
    } else if (pPeek(p) == TokKind.TK_INT) {
        g_nodes[vb].ival = pNext(p).ival;
        g_nodes[vb].flags = 1;
    } else {
        pError(p, "expected version identifier");
    }
    pExpect(p, TokKind.TK_RPAREN, "expected ')' after version condition");
    if (!isStmtCtx && pMatch(p, TokKind.TK_COLON)) {
        g_nodes[vb].op = 1; // colon-scoped to remainder of enclosing decl list!
        return vb;
    }
    g_nodes[vb].a = parseCondBody(p, isStmtCtx, inheritedFlags);
    if (pMatch(p, TokKind.TK_ELSE)) {
        g_nodes[vb].b = parseCondBody(p, isStmtCtx, inheritedFlags);
    }
    return vb;
}

int parseDebugDeclOrStmt(ref Parser p, bool isStmtCtx, int inheritedFlags) {
    int line = pLine(p);
    pExpect(p, TokKind.TK_DEBUG, "expected 'debug'");
    if (pMatch(p, TokKind.TK_ASSIGN)) {
        if (pPeek(p) == TokKind.TK_IDENT || pPeek(p) == TokKind.TK_INT) pNext(p);
        pExpect(p, TokKind.TK_SEMI, "expected ';' after debug assignment");
        return newNode(NodeKind.NK_EMPTY, line);
    }
    int db = newNode(NodeKind.NK_DEBUG_BLK, line);
    if (pMatch(p, TokKind.TK_LPAREN)) {
        if (pPeek(p) == TokKind.TK_IDENT) g_nodes[db].name = pNext(p).strOff;
        else if (pPeek(p) == TokKind.TK_INT) g_nodes[db].ival = pNext(p).ival;
        pExpect(p, TokKind.TK_RPAREN, "expected ')' after debug condition");
    }
    if (!isStmtCtx && pMatch(p, TokKind.TK_COLON)) {
        g_nodes[db].op = 1;
        return db;
    }
    g_nodes[db].a = parseCondBody(p, isStmtCtx, inheritedFlags);
    if (pMatch(p, TokKind.TK_ELSE)) {
        g_nodes[db].b = parseCondBody(p, isStmtCtx, inheritedFlags);
    }
    return db;
}

int parseStaticIfDeclOrStmt(ref Parser p, bool isStmtCtx, int inheritedFlags) {
    int line = pLine(p);
    pExpect(p, TokKind.TK_IF, "expected 'if'");
    pExpect(p, TokKind.TK_LPAREN, "expected '(' after static if");
    int si = newNode(NodeKind.NK_STATIC_IF, line);
    g_nodes[si].a = parseExpr(p);
    pExpect(p, TokKind.TK_RPAREN, "expected ')' after static if condition");
    if (!isStmtCtx && pMatch(p, TokKind.TK_COLON)) {
        g_nodes[si].op = 1; // colon-scoped!
        return si;
    }
    g_nodes[si].b = parseCondBody(p, isStmtCtx, inheritedFlags);
    if (pMatch(p, TokKind.TK_ELSE)) {
        g_nodes[si].c = parseCondBody(p, isStmtCtx, inheritedFlags);
    }
    return si;
}

// =========================================================================
// Aggregate (struct / union / class / interface) & Enum & Alias & Template
// =========================================================================

int parseAggregateDecl(ref Parser p, int kind, int flags) {
    int line = pLine(p);
    pNext(p); // struct / union / class / interface
    int agg = newNode(kind, line);
    g_nodes[agg].flags = flags;
    if (pPeek(p) == TokKind.TK_IDENT) {
        g_nodes[agg].name = pNext(p).strOff;
    }
    // Optional template parameters: struct Array(T)
    if (pPeek(p) == TokKind.TK_LPAREN) {
        int tpWrap = newNode(NodeKind.NK_TEMPLATE, line);
        KidBuf tps;
        kbInit(tps);
        parseTParamList(p, tps);
        kbCommit(tps, tpWrap);
        g_nodes[agg].d = tpWrap;
    }
    // Optional template constraint before ':' or '{'
    if (pMatch(p, TokKind.TK_IF)) {
        pExpect(p, TokKind.TK_LPAREN, "expected '(' in template constraint");
        g_nodes[agg].c = parseExpr(p);
        pExpect(p, TokKind.TK_RPAREN, "expected ')' in template constraint");
    }
    // Optional base classes / interfaces: `: Base, Iface1, Iface2`
    if ((kind == NodeKind.NK_CLASS || kind == NodeKind.NK_INTERFACE) && pMatch(p, TokKind.TK_COLON)) {
        int basesNode = newNode(NodeKind.NK_ATTR_BLK, pLine(p));
        KidBuf bkb;
        kbInit(bkb);
        while (!p.failed) {
            // Optional protection qualifier on base
            if (pPeek(p) == TokKind.TK_PUBLIC || pPeek(p) == TokKind.TK_PRIVATE ||
                pPeek(p) == TokKind.TK_PROTECTED || pPeek(p) == TokKind.TK_PACKAGE) {
                pNext(p);
            }
            kbPush(bkb, parseType(p));
            if (!pMatch(p, TokKind.TK_COMMA)) break;
        }
        kbCommit(bkb, basesNode);
        g_nodes[agg].a = basesNode;
    }
    // Optional template constraint after base list
    if (pMatch(p, TokKind.TK_IF)) {
        pExpect(p, TokKind.TK_LPAREN, "expected '(' in template constraint");
        g_nodes[agg].c = parseExpr(p);
        pExpect(p, TokKind.TK_RPAREN, "expected ')' in template constraint");
    }
    if (pMatch(p, TokKind.TK_SEMI)) {
        g_nodes[agg].op = 1; // opaque forward declaration
        return agg;
    }
    pExpect(p, TokKind.TK_LBRACE, "expected '{' in aggregate body");
    KidBuf members;
    kbInit(members);
    // Linkage flags (extern C/C++) inherit into class/struct members; static/const/etc. do NOT!
    int memberInherit = flags & (AttrFlags.AF_EXTERN_C | AttrFlags.AF_EXTERN_CPP | AttrFlags.AF_EXTERN_D);
    parseDeclList(p, TokKind.TK_RBRACE, memberInherit, members);
    pExpect(p, TokKind.TK_RBRACE, "expected '}' after aggregate body");
    kbCommit(members, agg);
    return agg;
}

int parseEnumDecl(ref Parser p, int flags) {
    int line = pLine(p);
    pExpect(p, TokKind.TK_ENUM, "expected 'enum'");

    // Case 1: Named or anonymous enum with '{ ... }':
    //   enum Foo [: Base] { ... }
    //   enum [: Base] { ... }
    // Case 2: Manifest constant(s):
    //   enum X = 1, Y = 2;
    //   enum int X = 1;
    //   enum string toString(T i) = ...;
    //   enum bool foo(T) = ...;
    if (pPeek(p) == TokKind.TK_LBRACE || pPeek(p) == TokKind.TK_COLON ||
        (pPeek(p) == TokKind.TK_IDENT &&
         (pPeekAt(p, 1) == TokKind.TK_LBRACE || pPeekAt(p, 1) == TokKind.TK_COLON || pPeekAt(p, 1) == TokKind.TK_SEMI))) {
        int en = newNode(NodeKind.NK_ENUM, line);
        g_nodes[en].flags = flags;
        if (pPeek(p) == TokKind.TK_IDENT) g_nodes[en].name = pNext(p).strOff;
        if (pMatch(p, TokKind.TK_COLON)) g_nodes[en].a = parseType(p);
        if (pMatch(p, TokKind.TK_SEMI)) {
            g_nodes[en].op = 1; // opaque enum
            return en;
        }
        pExpect(p, TokKind.TK_LBRACE, "expected '{' in enum");
        KidBuf mems;
        kbInit(mems);
        bool savedNC = p.inNoComma;
        p.inNoComma = true;
        while (pPeek(p) != TokKind.TK_RBRACE && pPeek(p) != TokKind.TK_EOF && !p.failed) {
            // Optional attributes/deprecated/@UDA on enum member
            while (pPeek(p) == TokKind.TK_DEPRECATED || pPeek(p) == TokKind.TK_AT) {
                if (pPeek(p) == TokKind.TK_DEPRECATED) {
                    pNext(p);
                    if (pPeek(p) == TokKind.TK_LPAREN) pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
                } else {
                    pNext(p);
                    if (pPeek(p) == TokKind.TK_LPAREN) pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
                    else if (pPeek(p) == TokKind.TK_IDENT) {
                        pNext(p);
                        if (pPeek(p) == TokKind.TK_LPAREN) pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
                    }
                }
            }
            if (pPeek(p) == TokKind.TK_RBRACE) break;
            int m = newNode(NodeKind.NK_ENUM_MEM, pLine(p));
            // Optional explicit type before member name: `string x = "a"`
            if (pPeek(p) == TokKind.TK_IDENT &&
                (pPeekAt(p, 1) == TokKind.TK_COMMA || pPeekAt(p, 1) == TokKind.TK_RBRACE || pPeekAt(p, 1) == TokKind.TK_ASSIGN)) {
                g_nodes[m].name = pNext(p).strOff;
            } else {
                g_nodes[m].a = parseType(p);
                if (pPeek(p) == TokKind.TK_IDENT) g_nodes[m].name = pNext(p).strOff;
            }
            if (pMatch(p, TokKind.TK_ASSIGN)) {
                g_nodes[m].b = parseAssignExpr(p);
            }
            kbPush(mems, m);
            if (!pMatch(p, TokKind.TK_COMMA)) break;
        }
        p.inNoComma = savedNC;
        pExpect(p, TokKind.TK_RBRACE, "expected '}' after enum");
        kbCommit(mems, en);
        return en;
    }

    // Manifest constant(s) (possibly typed, possibly eponymous template `enum string foo(T i) = ...;`)
    int ty = 0;
    if (!(pPeek(p) == TokKind.TK_IDENT && (pPeekAt(p, 1) == TokKind.TK_ASSIGN || pPeekAt(p, 1) == TokKind.TK_LPAREN))) {
        ty = parseType(p);
    }
    int blk = newNode(NodeKind.NK_ATTR_BLK, line);
    KidBuf kb;
    kbInit(kb);
    while (!p.failed) {
        int v = newNode(NodeKind.NK_VAR, pLine(p));
        g_nodes[v].flags = flags | AttrFlags.AF_ENUM;
        g_nodes[v].a = ty;
        if (pPeek(p) == TokKind.TK_IDENT) g_nodes[v].name = pNext(p).strOff;
        if (pPeek(p) == TokKind.TK_LPAREN) {
            int tpWrap = newNode(NodeKind.NK_TEMPLATE, pLine(p));
            KidBuf tps;
            kbInit(tps);
            parseTParamList(p, tps);
            kbCommit(tps, tpWrap);
            g_nodes[v].d = tpWrap;
        }
        if (pMatch(p, TokKind.TK_IF)) {
            pExpect(p, TokKind.TK_LPAREN, "expected '(' in constraint");
            g_nodes[v].c = parseExpr(p);
            pExpect(p, TokKind.TK_RPAREN, "expected ')' in constraint");
        }
        if (pMatch(p, TokKind.TK_ASSIGN)) {
            g_nodes[v].b = parseInitializer(p);
        }
        kbPush(kb, v);
        if (!pMatch(p, TokKind.TK_COMMA)) break;
    }
    pExpect(p, TokKind.TK_SEMI, "expected ';' after enum declaration");
    if (kb.len == 1) {
        int single = kb.data[0];
        free(kb.data);
        return single;
    }
    kbCommit(kb, blk);
    return blk;
}

int parseAliasDecl(ref Parser p, int flags) {
    int line = pLine(p);
    pExpect(p, TokKind.TK_ALIAS, "expected 'alias'");

    // Case 1: `alias ident this;`
    if (pPeek(p) == TokKind.TK_IDENT && pPeekAt(p, 1) == TokKind.TK_THIS && pPeekAt(p, 2) == TokKind.TK_SEMI) {
        int at = newNode(NodeKind.NK_ALIAS_THIS, line);
        g_nodes[at].name = pNext(p).strOff;
        pNext(p); // this
        pNext(p); // ;
        return at;
    }
    // Case 2: `alias this = ident;`
    if (pPeek(p) == TokKind.TK_THIS && pPeekAt(p, 1) == TokKind.TK_ASSIGN) {
        pNext(p); // this
        pNext(p); // =
        int at = newNode(NodeKind.NK_ALIAS_THIS, line);
        if (pPeek(p) == TokKind.TK_IDENT) g_nodes[at].name = pNext(p).strOff;
        pExpect(p, TokKind.TK_SEMI, "expected ';' after alias this");
        return at;
    }

    // Case 3: Modern D2 `alias Name [(TParams)] = Target [, Name2 = Target2];`
    bool isModern = false;
    if (pPeek(p) == TokKind.TK_IDENT) {
        if (pPeekAt(p, 1) == TokKind.TK_ASSIGN) {
            isModern = true;
        } else if (pPeekAt(p, 1) == TokKind.TK_LPAREN) {
            // Check if matching ')' is followed by '='
            int i = p.pos + 2;
            int depth = 1;
            while (i < p.len && depth > 0) {
                if (p.toks[i].kind == TokKind.TK_LPAREN) depth += 1;
                else if (p.toks[i].kind == TokKind.TK_RPAREN) depth -= 1;
                i += 1;
            }
            if (i < p.len && p.toks[i].kind == TokKind.TK_ASSIGN) isModern = true;
        }
    }

    if (isModern) {
        int blk = newNode(NodeKind.NK_ATTR_BLK, line);
        KidBuf kb;
        kbInit(kb);
        while (!p.failed) {
            int al = newNode(NodeKind.NK_ALIAS, pLine(p));
            g_nodes[al].flags = flags;
            g_nodes[al].name = pNext(p).strOff;
            if (pPeek(p) == TokKind.TK_LPAREN) {
                int tpWrap = newNode(NodeKind.NK_TEMPLATE, pLine(p));
                KidBuf tps;
                kbInit(tps);
                parseTParamList(p, tps);
                kbCommit(tps, tpWrap);
                g_nodes[al].d = tpWrap;
            }
            pExpect(p, TokKind.TK_ASSIGN, "expected '=' in alias");
            // Optional storage class on alias target (e.g., `alias fp = extern(C) int function(...)`)
            if (pPeek(p) == TokKind.TK_EXTERN) {
                pNext(p);
                if (pPeek(p) == TokKind.TK_LPAREN) pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
                g_nodes[al].flags |= AttrFlags.AF_EXTERN_C;
            }
            // Target can be a type OR an expression/symbol (like `Base.visit` or `a.b!T`)
            int savedPos = p.pos;
            bool savedSpec = p.speculative;
            p.speculative = true;
            p.failed = false;
            int ty = parseType(p);
            if (!p.failed) parseFuncAttrs(p);
            bool tyOk = (!p.failed && (pPeek(p) == TokKind.TK_SEMI || pPeek(p) == TokKind.TK_COMMA));
            p.speculative = savedSpec;
            p.failed = false;
            if (tyOk) {
                g_nodes[al].a = ty;
            } else {
                p.pos = savedPos;
                bool savedNC = p.inNoComma; p.inNoComma = true;
                g_nodes[al].b = parseAssignExpr(p);
                p.inNoComma = savedNC;
            }
            kbPush(kb, al);
            if (!pMatch(p, TokKind.TK_COMMA)) break;
        }
        pExpect(p, TokKind.TK_SEMI, "expected ';' after alias");
        if (kb.len == 1) {
            int single = kb.data[0];
            free(kb.data);
            return single;
        }
        kbCommit(kb, blk);
        return blk;
    }

    // Case 4: Legacy D1/D2 `alias OldType NewName;` or `alias extern(C) int function(...) NewName;`
    int al = newNode(NodeKind.NK_ALIAS, line);
    g_nodes[al].flags = flags;
    if (pPeek(p) == TokKind.TK_EXTERN) {
        pNext(p);
        if (pPeek(p) == TokKind.TK_LPAREN) pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
        g_nodes[al].flags |= AttrFlags.AF_EXTERN_C;
    }
    g_nodes[al].a = parseType(p);
    if (pPeek(p) == TokKind.TK_IDENT) g_nodes[al].name = pNext(p).strOff;
    pExpect(p, TokKind.TK_SEMI, "expected ';' after alias");
    return al;
}

int parseTemplateDecl(ref Parser p, int flags) {
    int line = pLine(p);
    pExpect(p, TokKind.TK_TEMPLATE, "expected 'template'");
    int tmpl = newNode(NodeKind.NK_TEMPLATE, line);
    g_nodes[tmpl].flags = flags;
    if (pPeek(p) == TokKind.TK_IDENT) g_nodes[tmpl].name = pNext(p).strOff;
    int tpWrap = newNode(NodeKind.NK_ATTR_BLK, line);
    KidBuf tps;
    kbInit(tps);
    parseTParamList(p, tps);
    kbCommit(tps, tpWrap);
    g_nodes[tmpl].d = tpWrap;
    if (pMatch(p, TokKind.TK_IF)) {
        pExpect(p, TokKind.TK_LPAREN, "expected '(' in template constraint");
        g_nodes[tmpl].c = parseExpr(p);
        pExpect(p, TokKind.TK_RPAREN, "expected ')' in template constraint");
    }
    pExpect(p, TokKind.TK_LBRACE, "expected '{' in template body");
    KidBuf members;
    kbInit(members);
    parseDeclList(p, TokKind.TK_RBRACE, flags & (AttrFlags.AF_EXTERN_C | AttrFlags.AF_EXTERN_CPP | AttrFlags.AF_EXTERN_D), members);
    pExpect(p, TokKind.TK_RBRACE, "expected '}' after template body");
    kbCommit(members, tmpl);
    return tmpl;
}

// =========================================================================
// Attribute Parsing & Declaration Dispatcher
// =========================================================================

bool isDeclAttrStart(ref Parser p) {
    int k = pPeek(p);
    if (k == TokKind.TK_EXTERN || k == TokKind.TK_ALIGN || k == TokKind.TK_PRAGMA ||
        k == TokKind.TK_DEPRECATED || k == TokKind.TK_PRIVATE || k == TokKind.TK_PUBLIC ||
        k == TokKind.TK_PROTECTED || k == TokKind.TK_PACKAGE || k == TokKind.TK_EXPORT ||
        k == TokKind.TK_FINAL || k == TokKind.TK_OVERRIDE || k == TokKind.TK_ABSTRACT ||
        k == TokKind.TK_NOTHROW || k == TokKind.TK_PURE || k == TokKind.TK_GSHARED ||
        k == TokKind.TK_SYNCHRONIZED || k == TokKind.TK_REF || k == TokKind.TK_SCOPE ||
        k == TokKind.TK_AT) {
        return true;
    }
    if (k == TokKind.TK_STATIC) {
        int k2 = pPeekAt(p, 1);
        if (k2 == TokKind.TK_IF || k2 == TokKind.TK_ASSERT || k2 == TokKind.TK_FOREACH || k2 == TokKind.TK_IMPORT) {
            return false;
        }
        return true;
    }
    if (isTypeQualTok(k) && pPeekAt(p, 1) != TokKind.TK_LPAREN) {
        return true;
    }
    return false;
}

int parseOneAttr(ref Parser p, ref int mangleSym) {
    int k = pPeek(p);
    if (k == TokKind.TK_STATIC)        { pNext(p); return AttrFlags.AF_STATIC; }
    if (k == TokKind.TK_PRIVATE)       { pNext(p); return AttrFlags.AF_PRIVATE; }
    if (k == TokKind.TK_PUBLIC)        { pNext(p); return AttrFlags.AF_PUBLIC; }
    if (k == TokKind.TK_PROTECTED)     { pNext(p); return AttrFlags.AF_PROTECTED; }
    if (k == TokKind.TK_EXPORT)        { pNext(p); return AttrFlags.AF_EXPORT; }
    if (k == TokKind.TK_FINAL)         { pNext(p); return AttrFlags.AF_FINAL; }
    if (k == TokKind.TK_OVERRIDE)      { pNext(p); return AttrFlags.AF_OVERRIDE; }
    if (k == TokKind.TK_ABSTRACT)      { pNext(p); return AttrFlags.AF_ABSTRACT; }
    if (k == TokKind.TK_NOTHROW)       { pNext(p); return AttrFlags.AF_NOTHROW; }
    if (k == TokKind.TK_PURE)          { pNext(p); return AttrFlags.AF_PURE; }
    if (k == TokKind.TK_GSHARED)       { pNext(p); return AttrFlags.AF_GSHARED; }
    if (k == TokKind.TK_SYNCHRONIZED)  { pNext(p); return AttrFlags.AF_SYNCH; }
    if (k == TokKind.TK_REF)           { pNext(p); return AttrFlags.AF_REF; }
    if (k == TokKind.TK_SCOPE)         { pNext(p); return AttrFlags.AF_SCOPE; }
    if (k == TokKind.TK_CONST)         { pNext(p); return AttrFlags.AF_CONST; }
    if (k == TokKind.TK_IMMUTABLE)     { pNext(p); return AttrFlags.AF_IMMUTABLE; }
    if (k == TokKind.TK_SHARED)        { pNext(p); return AttrFlags.AF_SHARED; }
    if (k == TokKind.TK_INOUT)         { pNext(p); return AttrFlags.AF_INOUT; }
    if (k == TokKind.TK_PACKAGE) {
        pNext(p);
        if (pPeek(p) == TokKind.TK_LPAREN) pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
        return AttrFlags.AF_PACKAGE;
    }
    if (k == TokKind.TK_ALIGN) {
        pNext(p);
        if (pPeek(p) == TokKind.TK_LPAREN) pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
        return 0;
    }
    if (k == TokKind.TK_DEPRECATED) {
        pNext(p);
        if (pPeek(p) == TokKind.TK_LPAREN) pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
        return 0;
    }
    if (k == TokKind.TK_AT) {
        pNext(p);
        if (pPeek(p) == TokKind.TK_LPAREN) {
            pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
        } else if (pPeek(p) == TokKind.TK_IDENT) {
            pNext(p);
            if (pPeek(p) == TokKind.TK_BANG) {
                pNext(p);
                if (pPeek(p) == TokKind.TK_LPAREN) pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
                else pNext(p);
            }
            if (pPeek(p) == TokKind.TK_LPAREN) pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
        }
        return 0;
    }
    if (k == TokKind.TK_EXTERN) {
        pNext(p);
        if (pMatch(p, TokKind.TK_LPAREN)) {
            int lk = 0;
            if (pPeek(p) == TokKind.TK_IDENT) {
                Token lt = pNext(p);
                if (spEqStr(lt.strOff, "C")) {
                    if (pMatch(p, TokKind.TK_PLUSPLUS)) {
                        lk = AttrFlags.AF_EXTERN_CPP;
                        // Skip optional C++ namespace/struct/class args after comma
                        if (pMatch(p, TokKind.TK_COMMA)) {
                            int depth = 1;
                            while (pPeek(p) != TokKind.TK_EOF && depth > 0) {
                                int tk = pPeek(p);
                                if (tk == TokKind.TK_LPAREN) depth += 1;
                                else if (tk == TokKind.TK_RPAREN) {
                                    depth -= 1;
                                    if (depth == 0) break;
                                }
                                pNext(p);
                            }
                        }
                    } else {
                        lk = AttrFlags.AF_EXTERN_C;
                    }
                } else if (spEqStr(lt.strOff, "D")) {
                    lk = AttrFlags.AF_EXTERN_D;
                } else {
                    lk = AttrFlags.AF_EXTERN_C;
                    // Handle Objective-C (ident '-' ident) or Windows/System
                    while (pPeek(p) != TokKind.TK_RPAREN && pPeek(p) != TokKind.TK_EOF) pNext(p);
                }
            }
            pExpect(p, TokKind.TK_RPAREN, "expected ')' after extern(...)");
            return lk;
        }
        return AttrFlags.AF_EXTERN_VAR;
    }
    if (k == TokKind.TK_PRAGMA) {
        pNext(p);
        if (pMatch(p, TokKind.TK_LPAREN)) {
            if (pPeek(p) == TokKind.TK_IDENT && spEqStr(pCur(p).strOff, "mangle")) {
                pNext(p);
                if (pMatch(p, TokKind.TK_COMMA) && pPeek(p) == TokKind.TK_STR) {
                    mangleSym = pNext(p).strOff;
                }
            }
            int depth = 1;
            while (pPeek(p) != TokKind.TK_EOF && depth > 0) {
                int tk = pPeek(p);
                if (tk == TokKind.TK_LPAREN) depth += 1;
                else if (tk == TokKind.TK_RPAREN) depth -= 1;
                pNext(p);
            }
        }
        return 0;
    }
    return 0;
}

int parseFuncOrVarDecl(ref Parser p, int flags, int mangleSym) {
    int line = pLine(p);

    // Special case: constructor `this(...)` / `this(T...)(...)` / postblit `this(this)`
    if (pPeek(p) == TokKind.TK_THIS && pPeekAt(p, 1) == TokKind.TK_LPAREN) {
        pNext(p); // this
        if (pPeekAt(p, 1) == TokKind.TK_THIS && pPeekAt(p, 2) == TokKind.TK_RPAREN) {
            pNext(p); pNext(p); pNext(p);
            int pb = newNode(NodeKind.NK_POSTBLIT, line);
            g_nodes[pb].flags = flags | parseFuncAttrs(p);
            parseFuncContractsAndBody(p, pb);
            return pb;
        }
        int ct = newNode(NodeKind.NK_CTOR, line);
        g_nodes[ct].flags = flags;
        g_nodes[ct].name = spIntern("__ctor");
        // Check if template ctor: `this(T...)(params)`
        KidBuf ps1;
        kbInit(ps1);
        int pflags = 0;
        // Peek whether there is a second '(' right after the first '(...)'
        int i = p.pos + 1;
        int depth = 1;
        while (i < p.len && depth > 0) {
            if (p.toks[i].kind == TokKind.TK_LPAREN) depth += 1;
            else if (p.toks[i].kind == TokKind.TK_RPAREN) depth -= 1;
            i += 1;
        }
        if (i < p.len && p.toks[i].kind == TokKind.TK_LPAREN) {
            int tpWrap = newNode(NodeKind.NK_TEMPLATE, line);
            KidBuf tps;
            kbInit(tps);
            parseTParamList(p, tps);
            kbCommit(tps, tpWrap);
            g_nodes[ct].d = tpWrap;
        }
        parseParamList(p, ps1, pflags);
        g_nodes[ct].flags |= pflags | parseFuncAttrs(p);
        if (pMatch(p, TokKind.TK_IF)) {
            pExpect(p, TokKind.TK_LPAREN, "expected '(' in constraint");
            g_nodes[ct].c = parseExpr(p);
            pExpect(p, TokKind.TK_RPAREN, "expected ')' in constraint");
        }
        kbCommit(ps1, ct);
        parseFuncContractsAndBody(p, ct);
        return ct;
    }

    // Special case: destructor `~this()`
    if (pPeek(p) == TokKind.TK_TILDE && pPeekAt(p, 1) == TokKind.TK_THIS) {
        pNext(p); pNext(p);
        int dt = newNode(NodeKind.NK_DTOR, line);
        g_nodes[dt].flags = flags;
        g_nodes[dt].name = spIntern("__dtor");
        pExpect(p, TokKind.TK_LPAREN, "expected '(' after ~this");
        pExpect(p, TokKind.TK_RPAREN, "expected ')' after ~this");
        g_nodes[dt].flags |= parseFuncAttrs(p);
        parseFuncContractsAndBody(p, dt);
        return dt;
    }

    // Determine whether return type is omitted (inferred via storage class like `auto foo()`, `const x = 1`, `static x = 1`, `ref foo()`)
    int ty = 0;
    bool hasStorageQual = (flags & (AttrFlags.AF_AUTO | AttrFlags.AF_CONST | AttrFlags.AF_IMMUTABLE |
                                    AttrFlags.AF_STATIC | AttrFlags.AF_SHARED | AttrFlags.AF_INOUT |
                                    AttrFlags.AF_REF | AttrFlags.AF_GSHARED | AttrFlags.AF_SCOPE |
                                    AttrFlags.AF_ENUM | AttrFlags.AF_PRIVATE | AttrFlags.AF_PUBLIC |
                                    AttrFlags.AF_PURE | AttrFlags.AF_NOTHROW)) != 0;

    bool omittedType = false;
    if (pPeek(p) == TokKind.TK_AUTO) {
        pNext(p);
        flags |= AttrFlags.AF_AUTO;
        if (pMatch(p, TokKind.TK_REF)) flags |= AttrFlags.AF_REF;
        ty = newNode(NodeKind.NK_TY_AUTO, line);
        omittedType = true;
    } else if (hasStorageQual && pPeek(p) == TokKind.TK_IDENT &&
               (pPeekAt(p, 1) == TokKind.TK_ASSIGN || pPeekAt(p, 1) == TokKind.TK_LPAREN)) {
        ty = newNode(NodeKind.NK_TY_AUTO, line);
        omittedType = true;
    } else {
        ty = parseType(p);
        if (p.failed) return 0;
    }

    if (pPeek(p) != TokKind.TK_IDENT) {
        pError(p, "expected declaration identifier");
        return 0;
    }
    Token nameTok = pNext(p);

    // Function declaration (possibly templated): `Ret name(TParams)(Params)` or `Ret name(Params)`
    if (pPeek(p) == TokKind.TK_LPAREN) {
        int fn = newNode(NodeKind.NK_FUNC, line);
        g_nodes[fn].name = nameTok.strOff;
        g_nodes[fn].name2 = mangleSym;
        g_nodes[fn].flags = flags;
        g_nodes[fn].a = ty;

        // Check if followed by a second '(' -> template function!
        int i = p.pos + 1;
        int depth = 1;
        while (i < p.len && depth > 0) {
            if (p.toks[i].kind == TokKind.TK_LPAREN) depth += 1;
            else if (p.toks[i].kind == TokKind.TK_RPAREN) depth -= 1;
            i += 1;
        }
        if (i < p.len && p.toks[i].kind == TokKind.TK_LPAREN) {
            int tpWrap = newNode(NodeKind.NK_TEMPLATE, line);
            KidBuf tps;
            kbInit(tps);
            parseTParamList(p, tps);
            kbCommit(tps, tpWrap);
            g_nodes[fn].d = tpWrap;
        }

        KidBuf ps;
        kbInit(ps);
        int pflags = 0;
        parseParamList(p, ps, pflags);
        g_nodes[fn].flags |= pflags | parseFuncAttrs(p);
        if (pMatch(p, TokKind.TK_IF)) {
            pExpect(p, TokKind.TK_LPAREN, "expected '(' in template constraint");
            g_nodes[fn].c = parseExpr(p);
            pExpect(p, TokKind.TK_RPAREN, "expected ')' in template constraint");
        }
        // Allow post-constraint attributes too
        g_nodes[fn].flags |= parseFuncAttrs(p);
        kbCommit(ps, fn);
        parseFuncContractsAndBody(p, fn);
        return fn;
    }

    // Variable / field declaration (possibly comma-separated: `int a = 1, b = 2;`)
    int blk = newNode(NodeKind.NK_ATTR_BLK, line);
    KidBuf kb;
    kbInit(kb);

    int v0 = newNode(NodeKind.NK_VAR, line);
    g_nodes[v0].name = nameTok.strOff;
    g_nodes[v0].name2 = mangleSym;
    g_nodes[v0].flags = flags;
    g_nodes[v0].a = ty;
    if (pMatch(p, TokKind.TK_ASSIGN)) {
        g_nodes[v0].b = parseInitializer(p);
    }
    kbPush(kb, v0);

    while (pMatch(p, TokKind.TK_COMMA)) {
        if (pPeek(p) != TokKind.TK_IDENT) break;
        Token nt = pNext(p);
        int vn = newNode(NodeKind.NK_VAR, nt.line);
        g_nodes[vn].name = nt.strOff;
        g_nodes[vn].flags = flags;
        g_nodes[vn].a = cloneNode(ty);
        if (pMatch(p, TokKind.TK_ASSIGN)) {
            g_nodes[vn].b = parseInitializer(p);
        }
        kbPush(kb, vn);
    }
    pExpect(p, TokKind.TK_SEMI, "expected ';' after variable declaration");
    if (kb.len == 1) {
        int single = kb.data[0];
        free(kb.data);
        return single;
    }
    kbCommit(kb, blk);
    return blk;
}

int parseDeclItem(ref Parser p, int inheritedFlags) {
    int line = pLine(p);
    if (pMatch(p, TokKind.TK_SEMI)) return newNode(NodeKind.NK_EMPTY, line);

    int flags = inheritedFlags;
    int mangleSym = 0;

    // Collect leading attributes (preserving linkage override properly)
    bool sawAttr = false;
    while (isDeclAttrStart(p)) {
        sawAttr = true;
        int af = parseOneAttr(p, mangleSym);
        if ((af & (AttrFlags.AF_EXTERN_C | AttrFlags.AF_EXTERN_CPP | AttrFlags.AF_EXTERN_D)) != 0) {
            flags &= ~(AttrFlags.AF_EXTERN_C | AttrFlags.AF_EXTERN_CPP | AttrFlags.AF_EXTERN_D);
        }
        if ((af & (AttrFlags.AF_PRIVATE | AttrFlags.AF_PUBLIC | AttrFlags.AF_PROTECTED | AttrFlags.AF_PACKAGE)) != 0) {
            flags &= ~(AttrFlags.AF_PRIVATE | AttrFlags.AF_PUBLIC | AttrFlags.AF_PROTECTED | AttrFlags.AF_PACKAGE);
        }
        if ((af & (AttrFlags.AF_EXTERN_C | AttrFlags.AF_EXTERN_CPP | AttrFlags.AF_EXTERN_D)) != 0) {
            flags &= ~(AttrFlags.AF_EXTERN_C | AttrFlags.AF_EXTERN_CPP | AttrFlags.AF_EXTERN_D);
        }
        flags |= af;
        // Attribute followed by ':' (colon-scoped attribute for rest of scope)
        if (pPeek(p) == TokKind.TK_COLON) {
            pNext(p);
            int ab = newNode(NodeKind.NK_ATTR_BLK, line);
            g_nodes[ab].flags = flags;
            g_nodes[ab].op = 1; // colon-scoped!
            return ab;
        }
        // Attribute followed by '{ ... }' (attribute block)
        if (pPeek(p) == TokKind.TK_LBRACE) {
            pNext(p);
            int ab = newNode(NodeKind.NK_ATTR_BLK, line);
            g_nodes[ab].flags = flags;
            KidBuf kb;
            kbInit(kb);
            parseDeclList(p, TokKind.TK_RBRACE, flags, kb);
            pExpect(p, TokKind.TK_RBRACE, "expected '}' after attribute block");
            kbCommit(kb, ab);
            return ab;
        }
        // Standalone `pragma(...);`
        if (pPeek(p) == TokKind.TK_SEMI) {
            pNext(p);
            return newNode(NodeKind.NK_EMPTY, line);
        }
    }

    int k = pPeek(p);

    if (k == TokKind.TK_IMPORT) {
        return parseImportDecl(p, flags);
    }
    if (k == TokKind.TK_STATIC && pPeekAt(p, 1) == TokKind.TK_IMPORT) {
        pNext(p);
        return parseImportDecl(p, flags | AttrFlags.AF_STATIC);
    }
    if (k == TokKind.TK_STATIC && pPeekAt(p, 1) == TokKind.TK_IF) {
        pNext(p);
        return parseStaticIfDeclOrStmt(p, false, flags);
    }
    if (k == TokKind.TK_STATIC && pPeekAt(p, 1) == TokKind.TK_ASSERT) {
        pNext(p); pNext(p);
        int sa = newNode(NodeKind.NK_STATIC_ASSERT, line);
        pExpect(p, TokKind.TK_LPAREN, "expected '(' after static assert");
        bool savedNC = p.inNoComma; p.inNoComma = true;
        g_nodes[sa].a = parseAssignExpr(p);
        if (pMatch(p, TokKind.TK_COMMA)) {
            if (pPeek(p) != TokKind.TK_RPAREN) g_nodes[sa].b = parseAssignExpr(p);
        }
        p.inNoComma = savedNC;
        pExpect(p, TokKind.TK_RPAREN, "expected ')' after static assert");
        pExpect(p, TokKind.TK_SEMI, "expected ';' after static assert");
        return sa;
    }
    if (k == TokKind.TK_STATIC && (pPeekAt(p, 1) == TokKind.TK_FOREACH || pPeekAt(p, 1) == TokKind.TK_FOREACH_REV)) {
        pNext(p);
        return parseForeachStmt(p, true, flags);
    }
    if (k == TokKind.TK_VERSION) {
        return parseVersionDeclOrStmt(p, false, flags);
    }
    if (k == TokKind.TK_DEBUG) {
        return parseDebugDeclOrStmt(p, false, flags);
    }
    if (k == TokKind.TK_UNITTEST) {
        pNext(p);
        if (pPeek(p) == TokKind.TK_LBRACE) pSkipBalanced(p, TokKind.TK_LBRACE, TokKind.TK_RBRACE);
        return newNode(NodeKind.NK_UNITTEST, line);
    }
    if (k == TokKind.TK_INVARIANT) {
        pNext(p);
        if (pPeek(p) == TokKind.TK_LPAREN) {
            pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
            if (pMatch(p, TokKind.TK_SEMI)) return newNode(NodeKind.NK_INVARIANT, line);
        }
        if (pPeek(p) == TokKind.TK_LBRACE) pSkipBalanced(p, TokKind.TK_LBRACE, TokKind.TK_RBRACE);
        return newNode(NodeKind.NK_INVARIANT, line);
    }
    if (k == TokKind.TK_STRUCT)    return parseAggregateDecl(p, NodeKind.NK_STRUCT, flags);
    if (k == TokKind.TK_UNION)     return parseAggregateDecl(p, NodeKind.NK_UNION, flags);
    if (k == TokKind.TK_CLASS)     return parseAggregateDecl(p, NodeKind.NK_CLASS, flags);
    if (k == TokKind.TK_INTERFACE) return parseAggregateDecl(p, NodeKind.NK_INTERFACE, flags);
    if (k == TokKind.TK_ENUM)      return parseEnumDecl(p, flags);
    if (k == TokKind.TK_ALIAS)     return parseAliasDecl(p, flags);
    if (k == TokKind.TK_TEMPLATE)  return parseTemplateDecl(p, flags);

    if (k == TokKind.TK_MIXIN) {
        if (pPeekAt(p, 1) == TokKind.TK_TEMPLATE) {
            pNext(p);
            return parseTemplateDecl(p, flags | AttrFlags.AF_MIXIN_TMPL);
        }
        if (pPeekAt(p, 1) == TokKind.TK_LPAREN) {
            int mx = parseMixinExpr(p);
            pExpect(p, TokKind.TK_SEMI, "expected ';' after mixin(...)");
            int md = newNode(NodeKind.NK_MIXIN_DECL, line);
            g_nodes[md].a = mx;
            g_nodes[md].flags = flags;
            g_nodes[md].op = 1; // string mixin!
            return md;
        }
        // Template mixin: `mixin Foo!(args) [ident];`
        pNext(p); // mixin
        int md = newNode(NodeKind.NK_MIXIN_DECL, line);
        g_nodes[md].flags = flags;
        g_nodes[md].op = 2; // template mixin!
        g_nodes[md].a = parseBasicType(p);
        if (pPeek(p) == TokKind.TK_IDENT) g_nodes[md].name = pNext(p).strOff;
        pExpect(p, TokKind.TK_SEMI, "expected ';' after template mixin");
        return md;
    }

    return parseFuncOrVarDecl(p, flags, mangleSym);
}

void parseDeclList(ref Parser p, int stopTok, int inheritedFlags, ref KidBuf outKb) {
    int curFlags = inheritedFlags;
    while (pPeek(p) != stopTok && pPeek(p) != TokKind.TK_EOF && !p.failed) {
        int d = parseDeclItem(p, curFlags);
        if (d <= 0) continue;
        // Handle colon-scoped attribute (`private:`, `public:`, `extern(C++):`, `nothrow:`)
        if (g_nodes[d].kind == NodeKind.NK_ATTR_BLK && g_nodes[d].op == 1) {
            curFlags = g_nodes[d].flags;
            continue;
        }
        // Handle colon-scoped `version(X):`, `debug:`, `static if(cond):` -> wraps ALL remaining decls!
        if ((g_nodes[d].kind == NodeKind.NK_VERSION_BLK ||
             g_nodes[d].kind == NodeKind.NK_DEBUG_BLK ||
             g_nodes[d].kind == NodeKind.NK_STATIC_IF) && g_nodes[d].op == 1) {
            int rem = newNode(NodeKind.NK_ATTR_BLK, pLine(p));
            KidBuf remKb;
            kbInit(remKb);
            parseDeclList(p, stopTok, curFlags, remKb);
            kbCommit(remKb, rem);
            if (g_nodes[d].kind == NodeKind.NK_STATIC_IF) g_nodes[d].b = rem;
            else g_nodes[d].a = rem;
            kbPush(outKb, d);
            break;
        }
        kbPush(outKb, d);
    }
}

int parseModule(ref Parser p) {
    int mod = newNode(NodeKind.NK_MODULE, 1);
    g_nodes[mod].name2 = spIntern(p.filename);
    // Optional module attributes + `module foo.bar;`
    if (pPeek(p) == TokKind.TK_DEPRECATED) {
        pNext(p);
        if (pPeek(p) == TokKind.TK_LPAREN) pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
    }
    if (pMatch(p, TokKind.TK_MODULE)) {
        g_nodes[mod].name = parseQualNameStr(p);
        pExpect(p, TokKind.TK_SEMI, "expected ';' after module declaration");
    }
    KidBuf decls;
    kbInit(decls);
    parseDeclList(p, TokKind.TK_EOF, 0, decls);
    kbCommit(decls, mod);
    return mod;
}

// =========================================================================
// Statement Parser
// =========================================================================

int parseBlock(ref Parser p) {
    int line = pLine(p);
    pExpect(p, TokKind.TK_LBRACE, "expected '{'");
    int blk = newNode(NodeKind.NK_BLOCK, line);
    KidBuf stmts;
    kbInit(stmts);
    while (pPeek(p) != TokKind.TK_RBRACE && pPeek(p) != TokKind.TK_EOF && !p.failed) {
        int s = parseStmt(p);
        if (s > 0) kbPush(stmts, s);
    }
    pExpect(p, TokKind.TK_RBRACE, "expected '}'");
    kbCommit(stmts, blk);
    return blk;
}

int parseForeachStmt(ref Parser p, bool isStatic, int inheritedFlags) {
    int line = pLine(p);
    bool isRev = (pPeek(p) == TokKind.TK_FOREACH_REV);
    pNext(p); // foreach / foreach_reverse
    pExpect(p, TokKind.TK_LPAREN, "expected '(' after foreach");
    int fe = newNode(isStatic ? NodeKind.NK_STATIC_FOREACH : NodeKind.NK_FOREACH, line);
    if (isRev) g_nodes[fe].flags |= AttrFlags.AF_FOREACH_REV;

    KidBuf vars;
    kbInit(vars);
    while (pPeek(p) != TokKind.TK_SEMI && pPeek(p) != TokKind.TK_EOF && !p.failed) {
        int v = newNode(NodeKind.NK_PARAM, pLine(p));
        int vflags = 0;
        while (!p.failed) {
            int k = pPeek(p);
            if (k == TokKind.TK_REF) { vflags |= AttrFlags.AF_REF; pNext(p); }
            else if (k == TokKind.TK_ALIAS) { vflags |= 1; pNext(p); }
            else if (k == TokKind.TK_ENUM) { vflags |= AttrFlags.AF_ENUM; pNext(p); }
            else if (k == TokKind.TK_SCOPE) { vflags |= AttrFlags.AF_SCOPE; pNext(p); }
            else if (k == TokKind.TK_CONST && pPeekAt(p, 1) != TokKind.TK_LPAREN) { vflags |= AttrFlags.AF_CONST; pNext(p); }
            else if (k == TokKind.TK_IMMUTABLE && pPeekAt(p, 1) != TokKind.TK_LPAREN) { vflags |= AttrFlags.AF_IMMUTABLE; pNext(p); }
            else if (k == TokKind.TK_AUTO) { vflags |= AttrFlags.AF_AUTO; pNext(p); }
            else break;
        }
        g_nodes[v].flags = vflags;
        if (pPeek(p) == TokKind.TK_IDENT && (pPeekAt(p, 1) == TokKind.TK_COMMA || pPeekAt(p, 1) == TokKind.TK_SEMI)) {
            g_nodes[v].name = pNext(p).strOff;
            g_nodes[v].a = newNode(NodeKind.NK_TY_AUTO, pLine(p));
        } else {
            g_nodes[v].a = parseType(p);
            if (pPeek(p) == TokKind.TK_IDENT) g_nodes[v].name = pNext(p).strOff;
        }
        kbPush(vars, v);
        if (!pMatch(p, TokKind.TK_COMMA)) break;
    }
    pExpect(p, TokKind.TK_SEMI, "expected ';' in foreach");
    int lo = parseExpr(p);
    g_nodes[fe].a = lo;
    if (pMatch(p, TokKind.TK_DOTDOT)) {
        g_nodes[fe].c = parseExpr(p); // range foreach lo .. hi
        g_nodes[fe].op = 1;
    }
    pExpect(p, TokKind.TK_RPAREN, "expected ')' after foreach");
    kbCommit(vars, fe);
    if (isStatic) {
        g_nodes[fe].b = parseCondBody(p, false, inheritedFlags);
    } else {
        g_nodes[fe].b = parseStmt(p);
    }
    return fe;
}

bool looksLikeLocalDecl(ref Parser p) {
    int k = pPeek(p);
    if (k == TokKind.TK_AUTO || k == TokKind.TK_ENUM || k == TokKind.TK_ALIAS ||
        k == TokKind.TK_STRUCT || k == TokKind.TK_UNION || k == TokKind.TK_CLASS ||
        k == TokKind.TK_INTERFACE || k == TokKind.TK_TEMPLATE || k == TokKind.TK_IMPORT ||
        k == TokKind.TK_EXTERN || k == TokKind.TK_STATIC || k == TokKind.TK_FINAL ||
        k == TokKind.TK_GSHARED || k == TokKind.TK_PRAGMA || k == TokKind.TK_DEPRECATED ||
        k == TokKind.TK_PRIVATE || k == TokKind.TK_PUBLIC || k == TokKind.TK_PROTECTED ||
        k == TokKind.TK_NOTHROW || k == TokKind.TK_PURE || k == TokKind.TK_AT ||
        k == TokKind.TK_ALIGN) {
        return true;
    }
    if (k == TokKind.TK_SCOPE && pPeekAt(p, 1) != TokKind.TK_LPAREN) {
        return true;
    }
    if (k == TokKind.TK_CONST || k == TokKind.TK_IMMUTABLE || k == TokKind.TK_SHARED || k == TokKind.TK_INOUT) {
        // Could be `const x = 1;`, `const int x = 1;`, or `const(char)* p = ...;`
        // NOT `const(char).sizeof;`!
        int savedPos = p.pos;
        bool savedSpec = p.speculative;
        p.speculative = true;
        p.failed = false;
        if (pPeekAt(p, 1) == TokKind.TK_LPAREN) {
            int t = parseType(p);
            bool ok = (!p.failed && t > 0 && pPeek(p) == TokKind.TK_IDENT);
            p.pos = savedPos; p.speculative = savedSpec; p.failed = false;
            return ok;
        }
        p.pos = savedPos; p.speculative = savedSpec; p.failed = false;
        return true;
    }
    if (isPrimTypeTok(k)) {
        // `int x = 1;` vs `int.max;`
        int savedPos = p.pos;
        bool savedSpec = p.speculative;
        p.speculative = true;
        p.failed = false;
        int t = parseType(p);
        bool ok = (!p.failed && t > 0 && pPeek(p) == TokKind.TK_IDENT);
        p.pos = savedPos; p.speculative = savedSpec; p.failed = false;
        return ok;
    }
    if (k == TokKind.TK_IDENT || k == TokKind.TK_DOT || k == TokKind.TK_TYPEOF || k == TokKind.TK_VECTOR) {
        // Speculatively try parsing a Type followed immediately by an IDENT (variable/func name)!
        int savedPos = p.pos;
        bool savedSpec = p.speculative;
        p.speculative = true;
        p.failed = false;
        int t = parseType(p);
        bool ok = false;
        if (!p.failed && t > 0 && pPeek(p) == TokKind.TK_IDENT) {
            int afterId = pPeekAt(p, 1);
            if (afterId == TokKind.TK_SEMI || afterId == TokKind.TK_ASSIGN ||
                afterId == TokKind.TK_COMMA || afterId == TokKind.TK_LPAREN) {
                ok = true;
            }
        }
        p.pos = savedPos;
        p.speculative = savedSpec;
        p.failed = false;
        return ok;
    }
    return false;
}

int parseStmt(ref Parser p) {
    int line = pLine(p);
    int k = pPeek(p);

    if (k == TokKind.TK_SEMI) { pNext(p); return newNode(NodeKind.NK_EMPTY, line); }
    if (k == TokKind.TK_LBRACE) return parseBlock(p);

    // Label statement: `Lfoo: stmt` (must check before decl/expr!)
    if (k == TokKind.TK_IDENT && pPeekAt(p, 1) == TokKind.TK_COLON) {
        Token lbl = pNext(p);
        pNext(p); // ':'
        int ln = newNode(NodeKind.NK_LABEL, lbl.line);
        g_nodes[ln].name = lbl.strOff;
        if (pPeek(p) != TokKind.TK_RBRACE && pPeek(p) != TokKind.TK_EOF) {
            g_nodes[ln].a = parseStmt(p);
        }
        return ln;
    }

    if (k == TokKind.TK_IF) {
        pNext(p);
        pExpect(p, TokKind.TK_LPAREN, "expected '(' after if");
        int n = newNode(NodeKind.NK_IF, line);
        // Check `if (auto x = expr)` or `if (Type x = expr)`
        if (looksLikeLocalDecl(p)) {
            int v = newNode(NodeKind.NK_VAR, pLine(p));
            int vflags = 0;
            while (pPeek(p) == TokKind.TK_AUTO || pPeek(p) == TokKind.TK_SCOPE ||
                   (isTypeQualTok(pPeek(p)) && pPeekAt(p, 1) != TokKind.TK_LPAREN)) {
                int qk = pNext(p).kind;
                if (qk == TokKind.TK_AUTO) vflags |= AttrFlags.AF_AUTO;
                else if (qk == TokKind.TK_CONST) vflags |= AttrFlags.AF_CONST;
                else if (qk == TokKind.TK_IMMUTABLE) vflags |= AttrFlags.AF_IMMUTABLE;
                else if (qk == TokKind.TK_SCOPE) vflags |= AttrFlags.AF_SCOPE;
            }
            if (pPeek(p) == TokKind.TK_IDENT && pPeekAt(p, 1) == TokKind.TK_ASSIGN) {
                g_nodes[v].a = newNode(NodeKind.NK_TY_AUTO, pLine(p));
                g_nodes[v].name = pNext(p).strOff;
            } else {
                g_nodes[v].a = parseType(p);
                if (pPeek(p) == TokKind.TK_IDENT) g_nodes[v].name = pNext(p).strOff;
            }
            g_nodes[v].flags = vflags;
            pExpect(p, TokKind.TK_ASSIGN, "expected '=' in if-declaration");
            g_nodes[v].b = parseExpr(p);
            g_nodes[n].a = v;
        } else {
            g_nodes[n].a = parseExpr(p);
        }
        pExpect(p, TokKind.TK_RPAREN, "expected ')' after if condition");
        g_nodes[n].b = parseStmt(p);
        if (pMatch(p, TokKind.TK_ELSE)) {
            g_nodes[n].c = parseStmt(p);
        }
        return n;
    }

    if (k == TokKind.TK_WHILE) {
        pNext(p);
        pExpect(p, TokKind.TK_LPAREN, "expected '(' after while");
        int n = newNode(NodeKind.NK_WHILE, line);
        if (looksLikeLocalDecl(p)) {
            int v = newNode(NodeKind.NK_VAR, pLine(p));
            if (pMatch(p, TokKind.TK_AUTO)) {
                g_nodes[v].a = newNode(NodeKind.NK_TY_AUTO, pLine(p));
            } else {
                g_nodes[v].a = parseType(p);
            }
            if (pPeek(p) == TokKind.TK_IDENT) g_nodes[v].name = pNext(p).strOff;
            pExpect(p, TokKind.TK_ASSIGN, "expected '=' in while-declaration");
            g_nodes[v].b = parseExpr(p);
            g_nodes[n].a = v;
        } else {
            g_nodes[n].a = parseExpr(p);
        }
        pExpect(p, TokKind.TK_RPAREN, "expected ')' after while condition");
        g_nodes[n].b = parseStmt(p);
        return n;
    }

    if (k == TokKind.TK_DO) {
        pNext(p);
        int n = newNode(NodeKind.NK_DO_WHILE, line);
        g_nodes[n].b = parseStmt(p);
        pExpect(p, TokKind.TK_WHILE, "expected 'while' after do body");
        pExpect(p, TokKind.TK_LPAREN, "expected '(' after while");
        g_nodes[n].a = parseExpr(p);
        pExpect(p, TokKind.TK_RPAREN, "expected ')' after do-while condition");
        pMatch(p, TokKind.TK_SEMI);
        return n;
    }

    if (k == TokKind.TK_FOR) {
        pNext(p);
        pExpect(p, TokKind.TK_LPAREN, "expected '(' after for");
        int n = newNode(NodeKind.NK_FOR, line);
        if (pMatch(p, TokKind.TK_SEMI)) {
            g_nodes[n].a = 0;
        } else {
            g_nodes[n].a = parseStmt(p); // consumes trailing ';'
        }
        if (pPeek(p) != TokKind.TK_SEMI) {
            g_nodes[n].b = parseExpr(p);
        }
        pExpect(p, TokKind.TK_SEMI, "expected ';' after for condition");
        if (pPeek(p) != TokKind.TK_RPAREN) {
            g_nodes[n].c = parseExpr(p);
        }
        pExpect(p, TokKind.TK_RPAREN, "expected ')' after for");
        g_nodes[n].d = parseStmt(p);
        return n;
    }

    if (k == TokKind.TK_FOREACH || k == TokKind.TK_FOREACH_REV) {
        return parseForeachStmt(p, false, 0);
    }

    if (k == TokKind.TK_SWITCH || (k == TokKind.TK_FINAL && pPeekAt(p, 1) == TokKind.TK_SWITCH)) {
        int sw = newNode(NodeKind.NK_SWITCH, line);
        if (k == TokKind.TK_FINAL) { g_nodes[sw].flags = 1; pNext(p); }
        pNext(p); // switch
        pExpect(p, TokKind.TK_LPAREN, "expected '(' after switch");
        g_nodes[sw].a = parseExpr(p);
        pExpect(p, TokKind.TK_RPAREN, "expected ')' after switch");
        g_nodes[sw].b = parseStmt(p);
        return sw;
    }

    if (k == TokKind.TK_CASE) {
        pNext(p);
        bool savedNC = p.inNoComma; p.inNoComma = true;
        int first = parseAssignExpr(p);
        if (pPeek(p) == TokKind.TK_COLON && pPeekAt(p, 1) == TokKind.TK_DOTDOT && pPeekAt(p, 2) == TokKind.TK_CASE) {
            // Case range: `case lo: .. case hi:`
            pNext(p); pNext(p); pNext(p);
            int hi = parseAssignExpr(p);
            p.inNoComma = savedNC;
            pExpect(p, TokKind.TK_COLON, "expected ':' after case range");
            int cr = newNode(NodeKind.NK_CASE_RANGE, line);
            g_nodes[cr].a = first;
            g_nodes[cr].b = hi;
            return cr;
        }
        int cs = newNode(NodeKind.NK_CASE, line);
        KidBuf vals;
        kbInit(vals);
        kbPush(vals, first);
        while (pMatch(p, TokKind.TK_COMMA)) {
            if (pPeek(p) == TokKind.TK_COLON) break;
            kbPush(vals, parseAssignExpr(p));
        }
        p.inNoComma = savedNC;
        pExpect(p, TokKind.TK_COLON, "expected ':' after case");
        kbCommit(vals, cs);
        if (pPeek(p) != TokKind.TK_CASE && pPeek(p) != TokKind.TK_DEFAULT &&
            pPeek(p) != TokKind.TK_RBRACE && pPeek(p) != TokKind.TK_EOF) {
            g_nodes[cs].a = parseStmt(p);
        }
        return cs;
    }

    if (k == TokKind.TK_DEFAULT) {
        pNext(p);
        pExpect(p, TokKind.TK_COLON, "expected ':' after default");
        int df = newNode(NodeKind.NK_DEFAULT, line);
        if (pPeek(p) != TokKind.TK_CASE && pPeek(p) != TokKind.TK_DEFAULT &&
            pPeek(p) != TokKind.TK_RBRACE && pPeek(p) != TokKind.TK_EOF) {
            g_nodes[df].a = parseStmt(p);
        }
        return df;
    }

    if (k == TokKind.TK_BREAK) {
        pNext(p);
        int n = newNode(NodeKind.NK_BREAK, line);
        if (pPeek(p) == TokKind.TK_IDENT) g_nodes[n].name = pNext(p).strOff;
        pExpect(p, TokKind.TK_SEMI, "expected ';' after break");
        return n;
    }

    if (k == TokKind.TK_CONTINUE) {
        pNext(p);
        int n = newNode(NodeKind.NK_CONTINUE, line);
        if (pPeek(p) == TokKind.TK_IDENT) g_nodes[n].name = pNext(p).strOff;
        pExpect(p, TokKind.TK_SEMI, "expected ';' after continue");
        return n;
    }

    if (k == TokKind.TK_RETURN) {
        pNext(p);
        int n = newNode(NodeKind.NK_RETURN, line);
        if (pPeek(p) != TokKind.TK_SEMI) {
            g_nodes[n].a = parseExpr(p);
        }
        pExpect(p, TokKind.TK_SEMI, "expected ';' after return");
        return n;
    }

    if (k == TokKind.TK_GOTO) {
        pNext(p);
        int n = newNode(NodeKind.NK_GOTO, line);
        if (pMatch(p, TokKind.TK_DEFAULT)) {
            g_nodes[n].op = 1; // goto default
        } else if (pMatch(p, TokKind.TK_CASE)) {
            g_nodes[n].op = 2; // goto case [expr]
            if (pPeek(p) != TokKind.TK_SEMI) g_nodes[n].a = parseExpr(p);
        } else if (pPeek(p) == TokKind.TK_IDENT) {
            g_nodes[n].name = pNext(p).strOff;
        }
        pExpect(p, TokKind.TK_SEMI, "expected ';' after goto");
        return n;
    }

    if (k == TokKind.TK_WITH) {
        pNext(p);
        pExpect(p, TokKind.TK_LPAREN, "expected '(' after with");
        int n = newNode(NodeKind.NK_WITH, line);
        g_nodes[n].a = parseOneTemplateArg(p); // expr or type (e.g. `with (TOK)`)
        pExpect(p, TokKind.TK_RPAREN, "expected ')' after with");
        g_nodes[n].b = parseStmt(p);
        return n;
    }

    if (k == TokKind.TK_SCOPE && pPeekAt(p, 1) == TokKind.TK_LPAREN) {
        pNext(p); pNext(p);
        int sg = newNode(NodeKind.NK_SCOPE_GUARD, line);
        if (pPeek(p) == TokKind.TK_IDENT) {
            Token t = pNext(p);
            if (spEqStr(t.strOff, "exit")) g_nodes[sg].flags = 0;
            else if (spEqStr(t.strOff, "success")) g_nodes[sg].flags = 1;
            else if (spEqStr(t.strOff, "failure")) g_nodes[sg].flags = 2;
        }
        pExpect(p, TokKind.TK_RPAREN, "expected ')' after scope(...)");
        g_nodes[sg].a = parseStmt(p);
        return sg;
    }

    if (k == TokKind.TK_TRY) {
        pNext(p);
        int n = newNode(NodeKind.NK_TRY, line);
        g_nodes[n].a = parseStmt(p);
        KidBuf catches;
        kbInit(catches);
        while (pPeek(p) == TokKind.TK_CATCH) {
            int cl = pLine(p);
            pNext(p);
            int ct = newNode(NodeKind.NK_CATCH, cl);
            if (pMatch(p, TokKind.TK_LPAREN)) {
                g_nodes[ct].a = parseType(p);
                if (pPeek(p) == TokKind.TK_IDENT) g_nodes[ct].name = pNext(p).strOff;
                pExpect(p, TokKind.TK_RPAREN, "expected ')' after catch");
            }
            g_nodes[ct].b = parseStmt(p);
            kbPush(catches, ct);
        }
        kbCommit(catches, n);
        if (pMatch(p, TokKind.TK_FINALLY)) {
            g_nodes[n].b = parseStmt(p);
        }
        return n;
    }

    if (k == TokKind.TK_THROW) {
        pNext(p);
        int n = newNode(NodeKind.NK_THROW, line);
        g_nodes[n].a = parseExpr(p);
        pExpect(p, TokKind.TK_SEMI, "expected ';' after throw");
        return n;
    }

    if (k == TokKind.TK_SYNCHRONIZED) {
        pNext(p);
        int n = newNode(NodeKind.NK_SYNCHRONIZED, line);
        if (pMatch(p, TokKind.TK_LPAREN)) {
            g_nodes[n].a = parseExpr(p);
            pExpect(p, TokKind.TK_RPAREN, "expected ')' after synchronized");
        }
        g_nodes[n].b = parseStmt(p);
        return n;
    }

    if (k == TokKind.TK_ASM) {
        pNext(p);
        parseFuncAttrs(p);
        if (pPeek(p) == TokKind.TK_LBRACE) pSkipBalanced(p, TokKind.TK_LBRACE, TokKind.TK_RBRACE);
        return newNode(NodeKind.NK_ASM, line);
    }

    if (k == TokKind.TK_VERSION) return parseVersionDeclOrStmt(p, true, 0);
    if (k == TokKind.TK_DEBUG)   return parseDebugDeclOrStmt(p, true, 0);

    if (k == TokKind.TK_STATIC) {
        int k2 = pPeekAt(p, 1);
        if (k2 == TokKind.TK_IF) {
            pNext(p);
            return parseStaticIfDeclOrStmt(p, true, 0);
        }
        if (k2 == TokKind.TK_ASSERT) {
            pNext(p); pNext(p);
            int sa = newNode(NodeKind.NK_STATIC_ASSERT, line);
            pExpect(p, TokKind.TK_LPAREN, "expected '(' after static assert");
            bool savedNC = p.inNoComma; p.inNoComma = true;
            g_nodes[sa].a = parseAssignExpr(p);
            if (pMatch(p, TokKind.TK_COMMA)) {
                if (pPeek(p) != TokKind.TK_RPAREN) g_nodes[sa].b = parseAssignExpr(p);
            }
            p.inNoComma = savedNC;
            pExpect(p, TokKind.TK_RPAREN, "expected ')' after static assert");
            pExpect(p, TokKind.TK_SEMI, "expected ';' after static assert");
            return sa;
        }
        if (k2 == TokKind.TK_FOREACH || k2 == TokKind.TK_FOREACH_REV) {
            pNext(p);
            return parseForeachStmt(p, true, 0);
        }
    }

    if (k == TokKind.TK_MIXIN) {
        if (pPeekAt(p, 1) == TokKind.TK_LPAREN) {
            // Could be mixin statement `mixin(str);` OR mixin expression `mixin("a") = 1;`
            int savedPos = p.pos;
            int mx = parseMixinExpr(p);
            if (pMatch(p, TokKind.TK_SEMI)) {
                int md = newNode(NodeKind.NK_MIXIN_DECL, line);
                g_nodes[md].a = mx;
                g_nodes[md].op = 1;
                return md;
            }
            p.pos = savedPos;
        } else {
            return parseDeclItem(p, 0);
        }
    }

    if (k == TokKind.TK_PRAGMA) {
        pNext(p);
        if (pPeek(p) == TokKind.TK_LPAREN) pSkipBalanced(p, TokKind.TK_LPAREN, TokKind.TK_RPAREN);
        if (pMatch(p, TokKind.TK_SEMI)) return newNode(NodeKind.NK_EMPTY, line);
        return parseStmt(p);
    }

    // Local declaration statement
    if (looksLikeLocalDecl(p)) {
        int decl = parseDeclItem(p, 0);
        int ds = newNode(NodeKind.NK_DECL_STMT, line);
        g_nodes[ds].a = decl;
        return ds;
    }

    // Expression statement
    int e = parseExpr(p);
    pExpect(p, TokKind.TK_SEMI, "expected ';' after expression");
    int es = newNode(NodeKind.NK_EXPR_STMT, line);
    g_nodes[es].a = e;
    return es;
}
