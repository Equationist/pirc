// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT
//
// DMD Type -> PIR v1.0.0 ABI/type mapping and deterministic symbol mangling.
module pir_types;

import core.stdc.stdio;
import core.stdc.stdlib;
import core.stdc.string;

import dmd.astenums;
import dmd.declaration;
import dmd.dclass;
import dmd.dmodule;
import dmd.dstruct;
import dmd.dsymbol;
import dmd.dtemplate;
import dmd.expression;
import dmd.expressionsem : toInteger;
import dmd.func;
import dmd.identifier;
import dmd.mtype;
import dmd.typesem;

import pir_writer;

struct TargetInfo
{
    char[128] triple;
    char[32] arch;
    char[32] os;
    char[32] pal;
    char[128] rtPal;
    int ptrBytes;
    bool isBigEndian;
}

struct TargetAbi
{
    const(char)* triple;
    int ptrSize;
    bool isDarwin;
    bool isArm64;
    bool isX86_64;
    bool isRiscv64;
    bool isBigEndian;

    void initFromTargetInfo(ref TargetInfo info)
    {
        triple = info.triple.ptr;
        ptrSize = info.ptrBytes > 0 ? info.ptrBytes : 8;
        isDarwin = (strcmp(info.os.ptr, "macos") == 0);
        isArm64 = (strcmp(info.arch.ptr, "aarch64") == 0);
        isX86_64 = (strcmp(info.arch.ptr, "x86_64") == 0);
        isRiscv64 = (strcmp(info.arch.ptr, "riscv64") == 0);
        isBigEndian = info.isBigEndian;
    }
}

Type baseTypeOf(Type t)
{
    if (!t)
        return null;
    Type bt = t.toBasetype();
    return bt ? bt : t;
}

bool isVoidType(Type t)
{
    Type bt = baseTypeOf(t);
    if (!bt)
        return true;
    return bt.ty == TY.Tvoid || bt.ty == TY.Tnoreturn || bt.ty == TY.Terror;
}

bool isBoolType(Type t)
{
    Type bt = baseTypeOf(t);
    return bt !is null && bt.ty == TY.Tbool;
}

bool isFloatType(Type t)
{
    Type bt = baseTypeOf(t);
    if (!bt)
        return false;
    return bt.ty == TY.Tfloat32 || bt.ty == TY.Tfloat64 || bt.ty == TY.Tfloat80 ||
           bt.ty == TY.Timaginary32 || bt.ty == TY.Timaginary64 || bt.ty == TY.Timaginary80;
}

bool isFloat32Type(Type t)
{
    Type bt = baseTypeOf(t);
    if (!bt)
        return false;
    return bt.ty == TY.Tfloat32 || bt.ty == TY.Timaginary32;
}

bool isSignedIntType(Type t)
{
    Type bt = baseTypeOf(t);
    if (!bt)
        return true;
    return bt.ty == TY.Tint8 || bt.ty == TY.Tint16 || bt.ty == TY.Tint32 || bt.ty == TY.Tint64;
}

bool isUnsignedIntType(Type t)
{
    Type bt = baseTypeOf(t);
    if (!bt)
        return false;
    return bt.ty == TY.Tbool || bt.ty == TY.Tuns8 || bt.ty == TY.Tuns16 ||
           bt.ty == TY.Tuns32 || bt.ty == TY.Tuns64 ||
           bt.ty == TY.Tchar || bt.ty == TY.Twchar || bt.ty == TY.Tdchar;
}

bool isIntLikeType(Type t)
{
    return isSignedIntType(t) || isUnsignedIntType(t);
}

bool isPointerLikeType(Type t)
{
    Type bt = baseTypeOf(t);
    if (!bt)
        return false;
    return bt.ty == TY.Tpointer || bt.ty == TY.Tclass || bt.ty == TY.Taarray ||
           bt.ty == TY.Tnull || bt.ty == TY.Tfunction || bt.ty == TY.Treference;
}

bool isSliceType(Type t)
{
    Type bt = baseTypeOf(t);
    return bt !is null && bt.ty == TY.Tarray;
}

int aaKeyKind(Type kt)
{
    if (kt is null)
        return 0;
    if (isSliceType(kt))
    {
        long esz = typeSize(elemTypeOf(kt));
        if (esz < 1) esz = 1;
        return cast(int)esz;
    }
    if (isFloatType(kt))
        return isFloat32Type(kt) ? -4 : -8;
    return 0;
}

bool isStaticArrayType(Type t)
{
    Type bt = baseTypeOf(t);
    return bt !is null && bt.ty == TY.Tsarray;
}

bool isStructType(Type t)
{
    Type bt = baseTypeOf(t);
    return bt !is null && bt.ty == TY.Tstruct;
}

bool isClassType(Type t)
{
    Type bt = baseTypeOf(t);
    return bt !is null && bt.ty == TY.Tclass;
}

bool isDelegateType(Type t)
{
    Type bt = baseTypeOf(t);
    return bt !is null && bt.ty == TY.Tdelegate;
}

bool isAArrayType(Type t)
{
    Type bt = baseTypeOf(t);
    return bt !is null && bt.ty == TY.Taarray;
}

bool isComplexType(Type t)
{
    Type bt = baseTypeOf(t);
    if (!bt)
        return false;
    return bt.ty == TY.Tcomplex32 || bt.ty == TY.Tcomplex64 || bt.ty == TY.Tcomplex80;
}

bool isAggValueType(Type t)
{
    Type bt = baseTypeOf(t);
    if (!bt)
        return false;
    return bt.ty == TY.Tstruct || bt.ty == TY.Tarray || bt.ty == TY.Tsarray ||
           bt.ty == TY.Tdelegate || bt.ty == TY.Tvector || isComplexType(bt);
}

bool isVaListType(Type t)
{
    Type bt = baseTypeOf(t);
    if (!bt)
        return false;
    if (auto ts = bt.isTypeStruct())
    {
        if (ts.sym && ts.sym.ident)
        {
            const(char)* n = ts.sym.ident.toChars();
            if (n && (strcmp(n, "__va_list_tag") == 0 || strcmp(n, "va_list") == 0))
                return true;
        }
    }
    return false;
}

long typeSize(Type t)
{
    if (!t)
        return 8;
    Type bt = baseTypeOf(t);
    if (!bt)
        return 8;
    if (bt.ty == TY.Tvoid || bt.ty == TY.Tnoreturn || bt.ty == TY.Terror)
        return 0;
    if (bt.ty == TY.Tarray || bt.ty == TY.Tdelegate)
        return 16;
    if (bt.ty == TY.Tpointer || bt.ty == TY.Tclass || bt.ty == TY.Taarray ||
        bt.ty == TY.Tnull || bt.ty == TY.Tfunction || bt.ty == TY.Treference)
        return 8;
    if (bt.ty == TY.Tbool || bt.ty == TY.Tint8 || bt.ty == TY.Tuns8 || bt.ty == TY.Tchar)
        return 1;
    if (bt.ty == TY.Tint16 || bt.ty == TY.Tuns16 || bt.ty == TY.Twchar)
        return 2;
    if (bt.ty == TY.Tint32 || bt.ty == TY.Tuns32 || bt.ty == TY.Tdchar || bt.ty == TY.Tfloat32 || bt.ty == TY.Timaginary32)
        return 4;
    if (bt.ty == TY.Tint64 || bt.ty == TY.Tuns64 || bt.ty == TY.Tfloat64 || bt.ty == TY.Tfloat80 ||
        bt.ty == TY.Timaginary64 || bt.ty == TY.Timaginary80)
        return 8;
    if (bt.ty == TY.Tcomplex32)
        return 8;
    if (bt.ty == TY.Tcomplex64 || bt.ty == TY.Tcomplex80)
        return 16;
    if (auto tsa = bt.isTypeSArray())
    {
        long dim = tsa.dim ? cast(long)tsa.dim.toInteger() : 0;
        long esz = typeSize(tsa.next);
        return dim * esz;
    }
    if (auto ts = bt.isTypeStruct())
    {
        if (ts.sym)
        {
            if (ts.sym.structsize > 0)
                return cast(long)ts.sym.structsize;
            return 0;
        }
    }
    ulong s = bt.size();
    if (s == SIZE_INVALID)
        return 8;
    return cast(long)s;
}

int typeAlign(Type t)
{
    if (!t)
        return 8;
    Type bt = baseTypeOf(t);
    if (!bt)
        return 8;
    if (bt.ty == TY.Tvoid || bt.ty == TY.Tnoreturn || bt.ty == TY.Terror)
        return 1;
    if (bt.ty == TY.Tarray || bt.ty == TY.Tdelegate || bt.ty == TY.Tpointer ||
        bt.ty == TY.Tclass || bt.ty == TY.Taarray || bt.ty == TY.Tnull || bt.ty == TY.Tfunction)
        return 8;
    if (bt.ty == TY.Tbool || bt.ty == TY.Tint8 || bt.ty == TY.Tuns8 || bt.ty == TY.Tchar)
        return 1;
    if (bt.ty == TY.Tint16 || bt.ty == TY.Tuns16 || bt.ty == TY.Twchar)
        return 2;
    if (bt.ty == TY.Tint32 || bt.ty == TY.Tuns32 || bt.ty == TY.Tdchar || bt.ty == TY.Tfloat32 || bt.ty == TY.Timaginary32)
        return 4;
    if (bt.ty == TY.Tint64 || bt.ty == TY.Tuns64 || bt.ty == TY.Tfloat64 || bt.ty == TY.Tfloat80 ||
        bt.ty == TY.Timaginary64 || bt.ty == TY.Timaginary80 || bt.ty == TY.Tcomplex64 || bt.ty == TY.Tcomplex80)
        return 8;
    if (bt.ty == TY.Tcomplex32)
        return 4;
    if (auto tsa = bt.isTypeSArray())
        return typeAlign(tsa.next);
    if (auto ts = bt.isTypeStruct())
    {
        if (ts.sym)
        {
            uint a = ts.sym.alignsize;
            if (a == 0 || a == 1234)
                a = 8;
            if (!ts.sym.alignment.isDefault() && !ts.sym.alignment.isUnknown())
            {
                uint ua = ts.sym.alignment.get();
                if (ts.sym.alignment.isPack())
                {
                    if (ua > 0 && ua < a)
                        a = ua;
                }
                else if (ua > 0)
                {
                    a = ua;
                }
            }
            if (a < 1) a = 1;
            if (a > 4096) a = 4096;
            uint p2 = 1;
            while (p2 < a && p2 < 4096)
                p2 = p2 * 2;
            return cast(int)p2;
        }
    }
    return 8;
}

const(char)* pirScalarType(Type t)
{
    if (!t)
        return "void";
    Type bt = baseTypeOf(t);
    if (!bt)
        return "void";
    if (bt.ty == TY.Tvoid || bt.ty == TY.Tnoreturn || bt.ty == TY.Terror)
        return "void";
    if (isPointerLikeType(bt) || isAggValueType(bt))
        return "ptr";
    if (bt.ty == TY.Tbool || bt.ty == TY.Tint8 || bt.ty == TY.Tuns8 || bt.ty == TY.Tchar)
        return "i8";
    if (bt.ty == TY.Tint16 || bt.ty == TY.Tuns16 || bt.ty == TY.Twchar)
        return "i16";
    if (bt.ty == TY.Tint32 || bt.ty == TY.Tuns32 || bt.ty == TY.Tdchar)
        return "i32";
    if (bt.ty == TY.Tint64 || bt.ty == TY.Tuns64)
        return "i64";
    if (bt.ty == TY.Tfloat32 || bt.ty == TY.Timaginary32)
        return "f32";
    if (bt.ty == TY.Tfloat64 || bt.ty == TY.Tfloat80 || bt.ty == TY.Timaginary64 || bt.ty == TY.Timaginary80)
        return "f64";
    return "i64";
}

int intBitWidth(Type t)
{
    Type bt = baseTypeOf(t);
    if (!bt)
        return 64;
    if (bt.ty == TY.Tbool || bt.ty == TY.Tint8 || bt.ty == TY.Tuns8 || bt.ty == TY.Tchar)
        return 8;
    if (bt.ty == TY.Tint16 || bt.ty == TY.Tuns16 || bt.ty == TY.Twchar)
        return 16;
    if (bt.ty == TY.Tint32 || bt.ty == TY.Tuns32 || bt.ty == TY.Tdchar)
        return 32;
    return 64;
}

// Target-agnostic C-ABI signext/zeroext attribute for i8/i16/i32 scalars where signedness is known.
const(char)* cAbiExtAttr(Type t)
{
    if (!t)
        return null;
    Type bt = baseTypeOf(t);
    if (!bt)
        return null;
    if (bt.ty == TY.Tint8 || bt.ty == TY.Tint16 || bt.ty == TY.Tint32)
        return "signext";
    if (bt.ty == TY.Tbool || bt.ty == TY.Tuns8 || bt.ty == TY.Tuns16 || bt.ty == TY.Tuns32 ||
        bt.ty == TY.Tchar || bt.ty == TY.Twchar || bt.ty == TY.Tdchar)
        return "zeroext";
    return null;
}

// Map DMD Type to canonical PIR v1.0.0 `.dbg_base` metadata handle (or null for void).
const(char)* dbgTypeIdFor(Type t)
{
    if (!t)
        return null;
    Type bt = baseTypeOf(t);
    if (!bt)
        return null;
    if (bt.ty == TY.Tvoid || bt.ty == TY.Tnoreturn || bt.ty == TY.Terror)
        return null;
    if (bt.ty == TY.Tbool) return "!t_bool";
    if (bt.ty == TY.Tint8) return "!t_i8";
    if (bt.ty == TY.Tuns8) return "!t_u8";
    if (bt.ty == TY.Tchar) return "!t_char";
    if (bt.ty == TY.Tint16) return "!t_i16";
    if (bt.ty == TY.Tuns16) return "!t_u16";
    if (bt.ty == TY.Twchar) return "!t_wchar";
    if (bt.ty == TY.Tint32) return "!t_i32";
    if (bt.ty == TY.Tuns32) return "!t_u32";
    if (bt.ty == TY.Tdchar) return "!t_dchar";
    if (bt.ty == TY.Tint64) return "!t_i64";
    if (bt.ty == TY.Tuns64) return "!t_u64";
    if (bt.ty == TY.Tfloat32 || bt.ty == TY.Timaginary32) return "!t_f32";
    if (bt.ty == TY.Tfloat64 || bt.ty == TY.Tfloat80 ||
        bt.ty == TY.Timaginary64 || bt.ty == TY.Timaginary80)
        return "!t_f64";
    return "!t_ptr";
}

Type elemTypeOf(Type t)
{
    Type bt = baseTypeOf(t);
    if (!bt)
        return null;
    return bt.nextOf();
}

// =========================================================================
// Deterministic Symbol Mangling (zero pointer-address dependence!)
// =========================================================================

void appendSanitized(ref PirBuf b, const(char)* s)
{
    if (!s)
        return;
    for (size_t i = 0; s[i] != 0; i++)
    {
        char c = s[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_';
        if (ok)
            b.putChar(c);
        else
            b.putChar('_');
    }
}

void appendTypeKey(ref PirBuf b, Type t)
{
    if (!t)
    {
        b.putChar('v');
        return;
    }
    if (t.mod & MODFlags.shared_) b.putChar('O');
    if (t.mod & MODFlags.const_) b.putChar('x');
    if (t.mod & MODFlags.immutable_) b.putChar('y');
    if (t.mod & MODFlags.wild) b.putChar('N');
    if (auto te = t.isTypeEnum())
    {
        b.putChar('E');
        if (te.sym)
            appendDsymbolChain(b, te.sym);
        return;
    }
    Type bt = baseTypeOf(t);
    if (!bt)
    {
        b.putChar('v');
        return;
    }
    if (bt.ty == TY.Tvoid) { b.putChar('v'); return; }
    if (bt.ty == TY.Tnoreturn) { b.putStr("nr"); return; }
    if (bt.ty == TY.Tbool) { b.putChar('b'); return; }
    if (bt.ty == TY.Tint8) { b.putStr("i8"); return; }
    if (bt.ty == TY.Tuns8) { b.putStr("u8"); return; }
    if (bt.ty == TY.Tchar) { b.putChar('c'); return; }
    if (bt.ty == TY.Tint16) { b.putStr("i16"); return; }
    if (bt.ty == TY.Tuns16) { b.putStr("u16"); return; }
    if (bt.ty == TY.Twchar) { b.putChar('w'); return; }
    if (bt.ty == TY.Tint32) { b.putStr("i32"); return; }
    if (bt.ty == TY.Tuns32) { b.putStr("u32"); return; }
    if (bt.ty == TY.Tdchar) { b.putChar('d'); return; }
    if (bt.ty == TY.Tint64) { b.putStr("i64"); return; }
    if (bt.ty == TY.Tuns64) { b.putStr("u64"); return; }
    if (bt.ty == TY.Tfloat32) { b.putStr("f32"); return; }
    if (bt.ty == TY.Tfloat64) { b.putStr("f64"); return; }
    if (bt.ty == TY.Tfloat80) { b.putStr("f80"); return; }
    if (bt.ty == TY.Tpointer)
    {
        b.putChar('P');
        appendTypeKey(b, bt.nextOf());
        return;
    }
    if (bt.ty == TY.Tarray)
    {
        b.putChar('A');
        appendTypeKey(b, bt.nextOf());
        return;
    }
    if (auto tsa = bt.isTypeSArray())
    {
        b.putChar('G');
        long dim = tsa.dim ? cast(long)tsa.dim.toInteger() : 0;
        b.putInt(dim);
        b.putChar('_');
        appendTypeKey(b, tsa.next);
        return;
    }
    if (auto taa = bt.isTypeAArray())
    {
        b.putChar('H');
        appendTypeKey(b, taa.index);
        b.putChar('_');
        appendTypeKey(b, taa.next);
        return;
    }
    if (auto ts = bt.isTypeStruct())
    {
        b.putChar('S');
        if (ts.sym)
            appendDsymbolChain(b, ts.sym);
        return;
    }
    if (auto tc = bt.isTypeClass())
    {
        b.putChar('C');
        if (tc.sym)
            appendDsymbolChain(b, tc.sym);
        return;
    }
    if (bt.ty == TY.Tdelegate)
    {
        b.putStr("Dg");
        if (auto tf = bt.nextOf() ? bt.nextOf().isTypeFunction() : null)
        {
            appendTypeKey(b, tf.next);
            for (size_t i = 0; i < tf.parameterList.length; i++)
            {
                b.putChar('_');
                Parameter p = tf.parameterList[i];
                if (p && p.isReference())
                    b.putChar('R');
                appendTypeKey(b, p ? p.type : null);
            }
        }
        return;
    }
    if (bt.ty == TY.Tfunction)
    {
        b.putStr("Fn");
        if (auto tf = bt.isTypeFunction())
        {
            appendTypeKey(b, tf.next);
            for (size_t i = 0; i < tf.parameterList.length; i++)
            {
                b.putChar('_');
                Parameter p = tf.parameterList[i];
                if (p && p.isReference())
                    b.putChar('R');
                appendTypeKey(b, p ? p.type : null);
            }
        }
        return;
    }
    b.putChar('X');
}

void appendTemplateExprArg(ref PirBuf b, Expression ex)
{
    if (!ex)
    {
        b.putChar('N');
        return;
    }
    if (auto ie = ex.isIntegerExp())
    {
        long iv = cast(long)ie.toInteger();
        if (iv < 0)
        {
            b.putChar('N');
            b.putUInt(cast(ulong)(-(iv + 1)) + 1);
        }
        else
            b.putInt(iv);
        return;
    }
    if (auto re = ex.isRealExp())
    {
        double dv = cast(double)re.value;
        ulong bits = *cast(ulong*)&dv;
        char[24] tmp;
        int n = snprintf(tmp.ptr, tmp.length, "R%016llx", bits);
        if (n > 0)
            b.putBytes(tmp.ptr, cast(size_t)n);
        return;
    }
    if (ex.isNullExp() !is null)
    {
        b.putStr("Null");
        return;
    }
    if (auto se = ex.isStringExp())
    {
        b.putChar('S');
        b.putUInt(cast(ulong)se.len);
        b.putChar('_');
        for (size_t si = 0; si < se.len; si++)
        {
            uint ch = cast(uint)se.getIndex(si);
            if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9'))
            {
                b.putChar(cast(char)ch);
            }
            else
            {
                b.putChar('x');
                uint hi = (ch >> 4) & 0xF;
                uint lo = ch & 0xF;
                b.putChar(cast(char)(hi < 10 ? ('0' + hi) : ('A' + hi - 10)));
                b.putChar(cast(char)(lo < 10 ? ('0' + lo) : ('A' + lo - 10)));
            }
        }
        return;
    }
    if (auto ale = ex.isArrayLiteralExp())
    {
        size_t n = ale.elements ? ale.elements.length : 0;
        b.putChar('A');
        b.putUInt(cast(ulong)n);
        for (size_t i = 0; i < n; i++)
        {
            b.putChar('_');
            Expression el = (*ale.elements)[i];
            if (!el) el = ale.basis;
            appendTemplateExprArg(b, el);
        }
        b.putChar('Z');
        return;
    }
    if (auto sle = ex.isStructLiteralExp())
    {
        b.putChar('U');
        if (sle.sd && sle.sd.ident)
            appendSanitized(b, sle.sd.ident.toChars());
        size_t n = sle.elements ? sle.elements.length : 0;
        b.putChar('_');
        b.putUInt(cast(ulong)n);
        for (size_t i = 0; i < n; i++)
        {
            b.putChar('_');
            appendTemplateExprArg(b, (*sle.elements)[i]);
        }
        b.putChar('Z');
        return;
    }
    if (auto ve = ex.isVarExp())
    {
        b.putChar('V');
        if (ve.var)
            appendDsymbolChain(b, ve.var);
        return;
    }
    if (auto soe = ex.isSymOffExp())
    {
        b.putChar('V');
        if (soe.var)
            appendDsymbolChain(b, soe.var);
        if (soe.offset != 0)
        {
            b.putChar('_');
            b.putUInt(cast(ulong)soe.offset);
        }
        return;
    }
    b.putChar('E');
}

void appendDsymbolChain(ref PirBuf b, Dsymbol sym)
{
    if (!sym)
        return;
    Dsymbol[32] chain;
    int depth = 0;
    Dsymbol cur = sym;
    while (cur !is null && depth < 32)
    {
        chain[depth] = cur;
        depth += 1;
        cur = cur.toParent();
    }
    for (int i = depth - 1; i >= 0; i--)
    {
        Dsymbol s = chain[i];
        if (i < depth - 1)
            b.putChar('_');
        if (auto ti = s.isTemplateInstance())
        {
            if (ti.name)
                appendSanitized(b, ti.name.toChars());
            if (ti.tiargs)
            {
                for (size_t ai = 0; ai < ti.tiargs.length; ai++)
                {
                    b.putStr("_T");
                    auto o = (*ti.tiargs)[ai];
                    if (auto ty = isType(o))
                        appendTypeKey(b, ty);
                    else if (auto ds = isDsymbol(o))
                    {
                        if (ds.ident)
                            appendSanitized(b, ds.ident.toChars());
                    }
                    else if (auto ex = isExpression(o))
                    {
                        appendTemplateExprArg(b, ex);
                    }
                    else
                        b.putChar('O');
                }
            }
        }
        else if (s.ident)
        {
            appendSanitized(b, s.ident.toChars());
        }
        else
        {
            b.putStr("anon");
        }
        // Disambiguate nested functions/locals inside overloaded functions or sibling scopes.
        if (auto pfd = s.isFuncDeclaration())
        {
            if (i > 0 || (pfd.toParent() && pfd.toParent().isFuncDeclaration()))
            {
                b.putStr("_L");
                b.putInt(cast(long)pfd.loc.linnum);
                if (pfd.loc.charnum > 0)
                {
                    b.putChar('_');
                    b.putInt(cast(long)pfd.loc.charnum);
                }
            }
        }
        else if (auto pvd = s.isVarDeclaration())
        {
            if (pvd.toParent() && pvd.toParent().isFuncDeclaration())
            {
                b.putStr("_L");
                b.putInt(cast(long)pvd.loc.linnum);
                if (pvd.loc.charnum > 0)
                {
                    b.putChar('_');
                    b.putInt(cast(long)pvd.loc.charnum);
                }
            }
        }
    }
}

char* dupBufStr(ref PirBuf b)
{
    char* p = cast(char*)malloc(b.len + 1);
    if (b.len > 0)
        memcpy(p, b.data, b.len);
    p[b.len] = 0;
    b.destroy();
    return p;
}

bool isExternCFunc(FuncDeclaration fd)
{
    if (!fd)
        return false;
    if (fd._linkage == LINK.c)
        return true;
    if (fd.type)
    {
        if (auto tf = fd.type.isTypeFunction())
        {
            if (tf.linkage == LINK.c)
                return true;
        }
    }
    return false;
}

bool isDMainFunc(FuncDeclaration fd)
{
    if (!fd || !fd.ident)
        return false;
    if (isExternCFunc(fd))
        return false;
    if (strcmp(fd.ident.toChars(), "main") != 0)
        return false;
    Dsymbol p = fd.toParent();
    return p !is null && p.isModule() !is null;
}

bool isUnmangledExternC(FuncDeclaration fd)
{
    if (!fd || !isExternCFunc(fd) || !fd.ident)
        return false;
    if (fd.isNested() || fd.isThis())
        return false;
    Dsymbol p = fd.toParent();
    if (!p)
        return true;
    return p.isModule() !is null || p.isNspace() !is null || p.isFuncDeclaration() !is null;
}

char* mangleFunc(FuncDeclaration fd)
{
    PirBuf b;
    if (!fd)
    {
        b.putStr("_D_null");
        return dupBufStr(b);
    }
    if (fd.mangleOverride.length > 0)
    {
        b.putSlice(fd.mangleOverride);
        return dupBufStr(b);
    }
    if (isUnmangledExternC(fd))
    {
        b.putStr(fd.ident.toChars());
        return dupBufStr(b);
    }
    if (isDMainFunc(fd))
    {
        b.putStr("_Dmain");
        return dupBufStr(b);
    }
    b.putStr("_D_");
    appendDsymbolChain(b, fd);
    // Disambiguate overloads deterministically by parameter types
    if (fd.type)
    {
        if (auto tf = fd.type.isTypeFunction())
        {
            size_t nparams = tf.parameterList.length;
            b.putStr("__");
            for (size_t i = 0; i < nparams; i++)
            {
                if (i > 0)
                    b.putChar('_');
                Parameter p = tf.parameterList[i];
                if (p && p.isReference())
                    b.putChar('R');
                appendTypeKey(b, p ? p.type : null);
            }
            if (tf.parameterList.varargs == VarArg.variadic)
                b.putStr("_V");
            if (tf.mod != 0)
            {
                b.putStr("_M");
                b.putInt(cast(long)tf.mod);
            }
        }
    }
    return dupBufStr(b);
}

char* mangleVar(VarDeclaration vd)
{
    PirBuf b;
    if (!vd)
    {
        b.putStr("_D_vnull");
        return dupBufStr(b);
    }
    if (vd.mangleOverride.length > 0)
    {
        b.putSlice(vd.mangleOverride);
        return dupBufStr(b);
    }
    if (vd._linkage == LINK.c && vd.ident)
    {
        b.putStr(vd.ident.toChars());
        return dupBufStr(b);
    }
    b.putStr("_D_g_");
    appendDsymbolChain(b, vd);
    return dupBufStr(b);
}

char* mangleClass(ClassDeclaration cd)
{
    PirBuf b;
    b.putStr("_D_cls_");
    appendDsymbolChain(b, cd);
    return dupBufStr(b);
}
