// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT
//
// Post-semantic3 DMD v2.114.0 AST -> PIR v1.0.0 HIR code generator.
module pir_codegen;

import core.stdc.stdio;
import core.stdc.stdlib;
import core.stdc.string;

import dmd.aggregate;
import dmd.arraytypes;
import dmd.astenums;
import dmd.attrib;
import dmd.ctfeexpr;
import dmd.dclass;
import dmd.declaration;
import dmd.dmodule;
import dmd.dstruct;
import dmd.dsymbol;
import dmd.dsymbolsem : dsymInclude = include, fillVtbl;
import dmd.dtemplate;
import dmd.expression;
import dmd.expressionsem;
import dmd.func;
import dmd.funcsem;
import dmd.globals;
import dmd.id;
import dmd.identifier;
import dmd.init;
import dmd.initsem;
import dmd.location;
import dmd.mtype;
import dmd.statement;
import dmd.tokens;
import dmd.typesem;

import pir_types;
import pir_writer;

struct PirVal
{
    int reg;
    Type type;
    bool isAddr; // true when `reg` holds address of aggregate/lvalue
}

struct LocalBinding
{
    VarDeclaration vd;
    int slotReg;    // stack alloca reg (or -1 if in closure frame)
    int closureOff; // >= 0 if stored in current function's closure frame
    bool isRef;     // true when slot holds a pointer to the actual value
}

struct LabelBinding
{
    Identifier ident;
    int lblId;
    int scopeGen;
    int finallyDepth;
    bool defined;
}

struct ClosureVar
{
    VarDeclaration vd;
    long offset;
    long size;
    int alignBytes;
}

struct ClosureLayout
{
    FuncDeclaration owner;
    ClosureVar* vars;
    size_t len;
    size_t cap;
    long totalSize;
    long parentLinkOff; // offset of parent closure/this ptr (-1 if none)

    void addVar(VarDeclaration vd)
    {
        for (size_t i = 0; i < len; i++)
        {
            if (vars[i].vd is vd)
                return;
        }
        if (len >= cap)
        {
            size_t ncap = cap < 8 ? 8 : cap * 2;
            vars = cast(ClosureVar*)realloc(vars, ncap * ClosureVar.sizeof);
            cap = ncap;
        }
        bool byRef = vd.isRef() || vd.isOut();
        long sz = byRef ? 8 : typeSize(vd.type);
        int al = byRef ? 8 : typeAlign(vd.type);
        if (sz < 1)
            sz = 1;
        if (al < 1)
            al = 1;
        long off = (totalSize + al - 1) & ~(cast(long)al - 1);
        vars[len].vd = vd;
        vars[len].offset = off;
        vars[len].size = sz;
        vars[len].alignBytes = al;
        len += 1;
        totalSize = off + sz;
    }

    long findVar(VarDeclaration vd)
    {
        for (size_t i = 0; i < len; i++)
        {
            if (vars[i].vd is vd)
                return vars[i].offset;
        }
        return -1;
    }
}

struct FuncCtx
{
    FuncDeclaration fd;
    PirBuf entryBuf;
    PirBuf bodyBuf;
    int nextReg;
    int nextLbl;
    bool terminated;

    int retSlotReg;     // %__ret ptr for aggregate return
    bool retByPtr;
    bool retByRef;
    int thisReg;        // %this ptr (object/struct/closure)
    int closureReg;     // current function's allocated closure frame ptr
    ClosureLayout* ownClosure;

    LocalBinding* locals;
    size_t nLocals;
    size_t capLocals;

    LabelBinding* labels;
    size_t nLabels;
    size_t capLabels;

    // Active break/continue/switch/EH stacks
    int[64] breakLbls;
    int[64] contLbls;
    int[64] loopFinallyDepth;
    Identifier[64] loopNames;
    int loopDepth;
    Identifier pendingLabelName;

    int[64] unwindLbls;
    int unwindDepth;

    // Active finally statements for return/break/continue/goto unwinding
    Statement[64] activeFinallies;
    Statement[64] activeFinallyTryBodies;
    int[64] activeFinallyUnwindDepth;
    int finallyDepth;
    int labelScopeGen;
    int nextLabelScopeGen;
    Statement curFinallyBody;

    // Active switch case labels
    CaseStatement* curSwitchCases;
    int* curSwitchCaseLbls;
    size_t curSwitchNumCases;
    int curSwitchDefLbl;
    int curSwitchFinallyDepth;

    // Structured -g debug info state for current procedure
    int curDbgSpId;
    int lastLocFile;
    int lastLocLine;
    int lastLocCol;

    void reset(FuncDeclaration f)
    {
        fd = f;
        entryBuf.reset();
        bodyBuf.reset();
        nextReg = 1;
        nextLbl = 1;
        terminated = false;
        retSlotReg = -1;
        retByPtr = false;
        retByRef = false;
        thisReg = -1;
        closureReg = -1;
        ownClosure = null;
        nLocals = 0;
        nLabels = 0;
        loopDepth = 0;
        unwindDepth = 0;
        finallyDepth = 0;
        labelScopeGen = 0;
        nextLabelScopeGen = 0;
        curFinallyBody = null;
        curSwitchCases = null;
        curSwitchCaseLbls = null;
        curSwitchNumCases = 0;
        curSwitchDefLbl = -1;
        curSwitchFinallyDepth = 0;
        curDbgSpId = -1;
        lastLocFile = -1;
        lastLocLine = -1;
        lastLocCol = -1;
    }

    int freshReg()
    {
        int r = nextReg;
        nextReg += 1;
        return r;
    }

    int freshLbl()
    {
        int l = nextLbl;
        nextLbl += 1;
        return l;
    }

    LabelBinding* findLabelInScope(Identifier id, int gen)
    {
        for (size_t i = 0; i < nLabels; i++)
        {
            if (labels[i].ident is id && labels[i].scopeGen == gen)
                return &labels[i];
        }
        return null;
    }

    int getOrCreateLabelInScope(Identifier id, int gen)
    {
        LabelBinding* ex = findLabelInScope(id, gen);
        if (ex !is null)
            return ex.lblId;
        if (nLabels >= capLabels)
        {
            size_t ncap = capLabels < 16 ? 16 : capLabels * 2;
            labels = cast(LabelBinding*)realloc(labels, ncap * LabelBinding.sizeof);
            capLabels = ncap;
        }
        int lid = freshLbl();
        labels[nLabels].ident = id;
        labels[nLabels].lblId = lid;
        labels[nLabels].scopeGen = gen;
        labels[nLabels].finallyDepth = 0;
        labels[nLabels].defined = false;
        nLabels += 1;
        return lid;
    }

    int getOrCreateLabel(Identifier id)
    {
        return getOrCreateLabelInScope(id, labelScopeGen);
    }

    void bindLocal(VarDeclaration vd, int slotReg, int closureOff, bool isRef)
    {
        for (size_t i = 0; i < nLocals; i++)
        {
            if (locals[i].vd is vd)
            {
                locals[i].slotReg = slotReg;
                locals[i].closureOff = closureOff;
                locals[i].isRef = isRef;
                return;
            }
        }
        if (nLocals >= capLocals)
        {
            size_t ncap = capLocals < 32 ? 32 : capLocals * 2;
            locals = cast(LocalBinding*)realloc(locals, ncap * LocalBinding.sizeof);
            capLocals = ncap;
        }
        locals[nLocals].vd = vd;
        locals[nLocals].slotReg = slotReg;
        locals[nLocals].closureOff = closureOff;
        locals[nLocals].isRef = isRef;
        nLocals += 1;
    }

    LocalBinding* findLocal(VarDeclaration vd)
    {
        for (size_t i = 0; i < nLocals; i++)
        {
            if (locals[i].vd is vd)
                return &locals[i];
        }
        return null;
    }
}

struct PendingInit
{
    VarDeclaration vd;
    char* mangled;
}

struct StructEqHelper
{
    StructDeclaration sd;
    bool isIdent;
    char* sym;
}

struct StaticReloc
{
    long offset;
    char* sym;
}

struct StaticRelocList
{
    StaticReloc* items;
    size_t len;
    size_t cap;

    void add(long off, const(char)* sym)
    {
        for (size_t i = 0; i < len; i++)
        {
            if (items[i].offset == off)
            {
                free(items[i].sym);
                size_t n = strlen(sym);
                items[i].sym = cast(char*)malloc(n + 1);
                memcpy(items[i].sym, sym, n + 1);
                return;
            }
        }
        if (len >= cap)
        {
            size_t ncap = cap < 16 ? 16 : cap * 2;
            items = cast(StaticReloc*)realloc(items, ncap * StaticReloc.sizeof);
            cap = ncap;
        }
        size_t n = strlen(sym);
        char* cp = cast(char*)malloc(n + 1);
        memcpy(cp, sym, n + 1);
        items[len].offset = off;
        items[len].sym = cp;
        len += 1;
    }

    void sortByOffset()
    {
        for (size_t k = 1; k < len; k++)
        {
            StaticReloc cur = items[k];
            size_t j = k;
            while (j > 0 && items[j - 1].offset > cur.offset)
            {
                items[j] = items[j - 1];
                j -= 1;
            }
            items[j] = cur;
        }
    }

    void destroy()
    {
        for (size_t i = 0; i < len; i++)
            free(items[i].sym);
        if (items)
            free(items);
        items = null;
        len = 0;
        cap = 0;
    }
}

struct PirCodegen
{
    PirModule mod;
    TargetAbi abi;
    FuncCtx f;
    bool hadError;

    // Deterministic worklists
    FuncDeclaration* funcQueue;
    size_t funcQueueLen;
    size_t funcQueueCap;
    StrSet funcQueued;

    ClassDeclaration* classQueue;
    size_t classQueueLen;
    size_t classQueueCap;
    StrSet classEmitted;

    VarDeclaration* globalQueue;
    size_t globalQueueLen;
    size_t globalQueueCap;
    StrSet globalEmitted;

    PendingInit* pendingInits;
    size_t pendingInitsLen;
    size_t pendingInitsCap;

    FuncDeclaration* modCtors;
    size_t modCtorsLen;
    size_t modCtorsCap;

    FuncDeclaration* modDtors;
    size_t modDtorsLen;
    size_t modDtorsCap;

    ClosureLayout** closures;
    size_t closuresLen;
    size_t closuresCap;

    StrSet cAggTypes;
    int nextCAggTypeId;

    StructEqHelper* structEqQueue;
    size_t structEqQueueLen;
    size_t structEqQueueCap;
    StrSet structEqEmitted;

    FuncDeclaration dMainFunc;
    bool hasCMain;

    void init(ref TargetInfo tinfo)
    {
        abi.initFromTargetInfo(tinfo);
        mod.init(tinfo.triple.ptr);
        hadError = false;
        nextCAggTypeId = 1;
        dMainFunc = null;
        hasCMain = false;
    }

    const(char)* ensureCAggPirType(Type t)
    {
        Type bt = baseTypeOf(t);
        if (!bt || !isAggValueType(bt))
            return pirScalarType(t);
        if (isSliceType(bt))
            return "@__d_slice";
        if (isDelegateType(bt))
        {
            int dex = cAggTypes.findStr("__d_delegate");
            if (dex >= 0)
                return cAggTypes.items[dex].decl;
            mod.typeBuf.putStr(".type @__d_delegate, struct\n    .field ptr\n    .field ptr\n.endtype\n");
            cAggTypes.addStr("__d_delegate", "@__d_delegate", 0);
            int idx = cAggTypes.findStr("__d_delegate");
            return cAggTypes.items[idx].decl;
        }
        PirBuf keyBuf;
        appendTypeKey(keyBuf, bt);
        int ex = cAggTypes.find(keyBuf.data, keyBuf.len);
        if (ex >= 0)
        {
            keyBuf.destroy();
            return cAggTypes.items[ex].decl;
        }
        int id = nextCAggTypeId;
        nextCAggTypeId += 1;
        char[48] nameBuf;
        snprintf(nameBuf.ptr, nameBuf.length, "@__d_cty_%d", id);
        cAggTypes.add(keyBuf.data, keyBuf.len, nameBuf.ptr, strlen(nameBuf.ptr), id);
        int addedIdx = cAggTypes.find(keyBuf.data, keyBuf.len);
        const(char)* typeSym = cAggTypes.items[addedIdx].decl;

        long sz = typeSize(bt);
        if (sz < 0) sz = 0;
        int al = typeAlign(bt);
        if (al < 1) al = 1;
        int p2 = 1;
        while (p2 < al && p2 < 4096)
            p2 = p2 * 2;
        al = p2;

        PirBuf tb;
        if (auto tsa = bt.isTypeSArray())
        {
            long dim = tsa.dim ? cast(long)tsa.dim.toInteger() : 0;
            if (dim > 0 && tsa.next && !isVoidType(tsa.next) && typeSize(tsa.next) > 0)
            {
                const(char)* elemRef = ensureCAggPirType(tsa.next);
                tb.putStr(".type "); tb.putStr(typeSym);
                tb.putStr(", array, "); tb.putInt(dim);
                tb.putStr(", "); tb.putStr(elemRef);
                tb.putNl();
            }
            else
            {
                tb.putStr(".type "); tb.putStr(typeSym);
                tb.putStr(", layout, size "); tb.putInt(sz);
                tb.putStr(", align "); tb.putInt(cast(long)al);
                tb.putStr("\n.endtype\n");
            }
        }
        else if (isComplexType(bt))
        {
            const(char)* ft = (bt.ty == TY.Tcomplex32) ? "f32" : "f64";
            long fsz = (bt.ty == TY.Tcomplex32) ? 4 : 8;
            tb.putStr(".type "); tb.putStr(typeSym);
            tb.putStr(", layout, size "); tb.putInt(fsz * 2);
            tb.putStr(", align "); tb.putInt(fsz);
            tb.putStr("\n    .at 0, "); tb.putStr(ft);
            tb.putStr("\n    .at "); tb.putInt(fsz); tb.putStr(", "); tb.putStr(ft);
            tb.putStr("\n.endtype\n");
        }
        else if (auto ts = bt.isTypeStruct())
        {
            tb.putStr(".type "); tb.putStr(typeSym);
            tb.putStr(", layout, size "); tb.putInt(sz);
            tb.putStr(", align "); tb.putInt(cast(long)al);
            tb.putNl();
            if (ts.sym)
            {
                for (size_t fi = 0; fi < ts.sym.fields.length; fi++)
                {
                    VarDeclaration fv = ts.sym.fields[fi];
                    if (!fv || !fv.type || isVoidType(fv.type) || isVaListType(fv.type))
                        continue;
                    long foff = cast(long)fv.offset;
                    long fsz = typeSize(fv.type);
                    if (foff < 0 || fsz <= 0 || foff + fsz > sz)
                        continue;
                    const(char)* fref = ensureCAggPirType(fv.type);
                    tb.putStr("    .at "); tb.putInt(foff);
                    tb.putStr(", "); tb.putStr(fref);
                    tb.putNl();
                }
            }
            tb.putStr(".endtype\n");
        }
        else
        {
            tb.putStr(".type "); tb.putStr(typeSym);
            tb.putStr(", layout, size "); tb.putInt(sz);
            tb.putStr(", align "); tb.putInt(cast(long)al);
            tb.putStr("\n.endtype\n");
        }
        mod.typeBuf.putBytes(tb.data, tb.len);
        tb.destroy();
        keyBuf.destroy();
        return typeSym;
    }

    void enableDebug(int optLevel, const(char)* firstFile)
    {
        mod.initDebug(optLevel, firstFile);
    }

    void resetLocTracking()
    {
        f.lastLocFile = -1;
        f.lastLocLine = -1;
        f.lastLocCol = -1;
    }

    void emitLocIfChanged(Loc loc)
    {
        if (!mod.emitDebug || f.curDbgSpId <= 0 || f.terminated)
            return;
        if (loc.linnum == 0)
            return;
        const(char)* fn = loc.filename;
        if (!fn || fn[0] == 0)
            return;
        int fid = mod.internFile(fn);
        int line = cast(int)loc.linnum;
        int col = loc.charnum > 0 ? cast(int)loc.charnum : 1;
        if (fid == f.lastLocFile && line == f.lastLocLine && col == f.lastLocCol)
            return;
        f.bodyBuf.putStr("    .loc ");
        f.bodyBuf.putInt(cast(long)fid);
        f.bodyBuf.putStr(", ");
        f.bodyBuf.putInt(cast(long)line);
        f.bodyBuf.putStr(", ");
        f.bodyBuf.putInt(cast(long)col);
        f.bodyBuf.putStr(", scope !sp");
        f.bodyBuf.putInt(cast(long)f.curDbgSpId);
        f.bodyBuf.putNl();
        f.lastLocFile = fid;
        f.lastLocLine = line;
        f.lastLocCol = col;
    }

    void emitDbgDeclareVar(VarDeclaration vd, int slotReg, int argIdx1Based, bool inEntry)
    {
        if (!mod.emitDebug || f.curDbgSpId <= 0 || vd is null || vd.ident is null || slotReg <= 0)
            return;
        if (!inEntry && f.terminated)
            return;
        const(char)* vname = vd.ident.toChars();
        if (!vname || vname[0] == 0)
            return;
        const(char)* fname = vd.loc.filename;
        if ((!fname || fname[0] == 0) && f.fd)
            fname = f.fd.loc.filename;
        int fid = mod.internFile(fname ? fname : "<unknown>");
        uint line = vd.loc.linnum > 0 ? vd.loc.linnum : (f.fd && f.fd.loc.linnum > 0 ? f.fd.loc.linnum : 1);
        const(char)* tid = dbgTypeIdFor(vd.type);
        if (!tid)
            tid = "!t_ptr";
        int vid = mod.nextDbgId;
        mod.nextDbgId += 1;

        mod.dbgBuf.putStr(".dbg_var !v");
        mod.dbgBuf.putInt(cast(long)vid);
        mod.dbgBuf.putStr(", name=");
        mod.dbgBuf.putPirEscapedStr(vname);
        mod.dbgBuf.putStr(", type=");
        mod.dbgBuf.putStr(tid);
        mod.dbgBuf.putStr(", file=");
        mod.dbgBuf.putInt(cast(long)fid);
        mod.dbgBuf.putStr(", line=");
        mod.dbgBuf.putInt(cast(long)line);
        mod.dbgBuf.putStr(", scope=!sp");
        mod.dbgBuf.putInt(cast(long)f.curDbgSpId);
        if (argIdx1Based > 0)
        {
            mod.dbgBuf.putStr(", arg=");
            mod.dbgBuf.putInt(cast(long)argIdx1Based);
        }
        mod.dbgBuf.putNl();

        if (inEntry)
        {
            f.entryBuf.putStr("    .dbg_declare !v");
            f.entryBuf.putInt(cast(long)vid);
            f.entryBuf.putStr(", ");
            f.entryBuf.putReg(slotReg);
            f.entryBuf.putNl();
        }
        else
        {
            f.bodyBuf.putStr("    .dbg_declare !v");
            f.bodyBuf.putInt(cast(long)vid);
            f.bodyBuf.putStr(", ");
            f.bodyBuf.putReg(slotReg);
            f.bodyBuf.putNl();
        }
    }

    void reportError(Loc loc, const(char)* msg)
    {
        hadError = true;
        if (loc.filename)
            fprintf(stderr, "%s(%u): Error: %s\n", loc.filename, loc.linnum, msg);
        else
            fprintf(stderr, "Error: %s\n", msg);
    }

    // ---------------------------------------------------------------------
    // Closure Layout Cache
    // ---------------------------------------------------------------------

    ClosureLayout* getClosureLayout(FuncDeclaration owner)
    {
        if (!owner)
            return null;
        for (size_t i = 0; i < closuresLen; i++)
        {
            if (closures[i].owner is owner)
                return closures[i];
        }
        ClosureLayout* cl = cast(ClosureLayout*)calloc(1, ClosureLayout.sizeof);
        cl.owner = owner;
        cl.parentLinkOff = -1;
        // Slot 0 = parent context pointer if owner itself has a `this`/parent frame
        if (owner.vthis !is null || owner.isNested())
        {
            cl.parentLinkOff = 0;
            cl.totalSize = 8;
        }
        // Add captured parameters
        if (owner.parameters)
        {
            for (size_t i = 0; i < owner.parameters.length; i++)
            {
                VarDeclaration pv = (*owner.parameters)[i];
                if (pv && pv.nestedrefs.length > 0)
                    cl.addVar(pv);
            }
        }
        if (owner.vthis && owner.vthis.nestedrefs.length > 0)
            cl.addVar(owner.vthis);
        if (owner.vresult && owner.vresult.nestedrefs.length > 0)
            cl.addVar(owner.vresult);
        // Add captured local variables from closureVars
        for (size_t i = 0; i < owner.closureVars.length; i++)
        {
            VarDeclaration cv = owner.closureVars[i];
            if (cv)
                cl.addVar(cv);
        }
        if (closuresLen >= closuresCap)
        {
            size_t ncap = closuresCap < 16 ? 16 : closuresCap * 2;
            closures = cast(ClosureLayout**)realloc(closures, ncap * (ClosureLayout*).sizeof);
            closuresCap = ncap;
        }
        closures[closuresLen] = cl;
        closuresLen += 1;
        return cl;
    }

    bool funcNeedsFrame(FuncDeclaration fd)
    {
        if (!fd)
            return false;
        if (fd.closureVars.length > 0)
            return true;
        if (fd.parameters)
        {
            for (size_t i = 0; i < fd.parameters.length; i++)
            {
                VarDeclaration pv = (*fd.parameters)[i];
                if (pv && pv.nestedrefs.length > 0)
                    return true;
            }
        }
        if (fd.vthis && fd.vthis.nestedrefs.length > 0)
            return true;
        return false;
    }

    // ---------------------------------------------------------------------
    // Worklist Registration (Deterministic!)
    // ---------------------------------------------------------------------

    void enqueueFunc(FuncDeclaration fd)
    {
        if (!fd)
            return;
        char* m = mangleFunc(fd);
        if (funcQueued.contains(m))
        {
            free(m);
            return;
        }
        if (fd.fbody is null)
        {
            emitFuncExtern(fd, m);
            free(m);
            return;
        }
        funcQueued.addStr(m, null, 1);
        mod.markDefined(m);
        if (isDMainFunc(fd))
            dMainFunc = fd;
        else if (isExternCFunc(fd) && strcmp(m, "main") == 0)
            hasCMain = true;
        free(m);

        if (funcQueueLen >= funcQueueCap)
        {
            size_t ncap = funcQueueCap < 64 ? 64 : funcQueueCap * 2;
            funcQueue = cast(FuncDeclaration*)realloc(funcQueue, ncap * FuncDeclaration.sizeof);
            funcQueueCap = ncap;
        }
        funcQueue[funcQueueLen] = fd;
        funcQueueLen += 1;
    }

    void enqueueBaseInterfaces(BaseClass* bc)
    {
        if (!bc)
            return;
        if (bc.sym)
            enqueueClass(bc.sym);
        for (size_t i = 0; i < bc.baseInterfaces.length; i++)
            enqueueBaseInterfaces(&bc.baseInterfaces[i]);
    }

    void enqueueClass(ClassDeclaration cd)
    {
        if (!cd)
            return;
        char* m = mangleClass(cd);
        if (classEmitted.contains(m))
        {
            free(m);
            return;
        }
        classEmitted.addStr(m, null, 1);
        free(m);

        if (Type.typeinfoclass !is null && Type.typeinfoclass !is cd)
            enqueueClass(Type.typeinfoclass);
        if (cd.baseClass)
            enqueueClass(cd.baseClass);
        if (cd.vtblInterfaces)
        {
            for (size_t i = 0; i < cd.vtblInterfaces.length; i++)
                enqueueBaseInterfaces((*cd.vtblInterfaces)[i]);
        }
        for (size_t i = 0; i < cd.interfaces.length; i++)
            enqueueBaseInterfaces(cd.interfaces[i]);

        if (classQueueLen >= classQueueCap)
        {
            size_t ncap = classQueueCap < 32 ? 32 : classQueueCap * 2;
            classQueue = cast(ClassDeclaration*)realloc(classQueue, ncap * ClassDeclaration.sizeof);
            classQueueCap = ncap;
        }
        classQueue[classQueueLen] = cd;
        classQueueLen += 1;
    }

    void enqueueGlobalVar(VarDeclaration vd)
    {
        if (!vd || vd.ident is Id.ctfe)
            return;
        if (vd.storage_class & STC.manifest)
            return;
        if (!vd.isDataseg())
            return;
        char* m = mangleVar(vd);
        if (globalEmitted.contains(m))
        {
            free(m);
            return;
        }
        globalEmitted.addStr(m, null, 1);
        if (vd.storage_class & STC.extern_)
        {
            PirBuf eb;
            eb.putStr(".data extern ");
            eb.putPirSym(m);
            eb.putStr(", ");
            if (isAggValueType(vd.type))
            {
                long sz = typeSize(vd.type);
                if (sz < 1) sz = 1;
                eb.putStr("array(");
                eb.putInt(sz);
                eb.putStr(", i8)");
            }
            else
            {
                eb.putStr(pirScalarType(vd.type));
            }
            mod.addExternGlobal(m, eb.data);
            eb.destroy();
            free(m);
            return;
        }
        mod.markDefined(m);
        free(m);

        if (globalQueueLen >= globalQueueCap)
        {
            size_t ncap = globalQueueCap < 64 ? 64 : globalQueueCap * 2;
            globalQueue = cast(VarDeclaration*)realloc(globalQueue, ncap * VarDeclaration.sizeof);
            globalQueueCap = ncap;
        }
        globalQueue[globalQueueLen] = vd;
        globalQueueLen += 1;
    }

    void collectModule(Module m)
    {
        if (!m || !m.members)
            return;
        collectDsymbols(m.members);
    }

    void collectDsymbols(Dsymbols* syms)
    {
        if (!syms)
            return;
        for (size_t i = 0; i < syms.length; i++)
        {
            collectDsymbol((*syms)[i]);
        }
    }

    void collectDsymbol(Dsymbol s)
    {
        if (!s)
            return;
        if (auto ad = s.isAttribDeclaration())
        {
            Dsymbols* inc = dsymInclude(ad, null);
            collectDsymbols(inc);
            return;
        }
        if (auto ti = s.isTemplateInstance())
        {
            if (ti.members)
                collectDsymbols(ti.members);
            return;
        }
        if (auto cd = s.isClassDeclaration())
        {
            enqueueClass(cd);
            if (cd.members)
                collectDsymbols(cd.members);
            return;
        }
        if (auto sd = s.isStructDeclaration())
        {
            if (sd.members)
                collectDsymbols(sd.members);
            return;
        }
        if (auto fd = s.isFuncDeclaration())
        {
            if (fd.isSharedStaticCtorDeclaration() || fd.isStaticCtorDeclaration())
            {
                enqueueFunc(fd);
                bool dupCtor = false;
                for (size_t ci = 0; ci < modCtorsLen; ci++)
                {
                    if (modCtors[ci] is fd)
                    {
                        dupCtor = true;
                        break;
                    }
                }
                if (!dupCtor)
                {
                    if (modCtorsLen >= modCtorsCap)
                    {
                        size_t ncap = modCtorsCap < 16 ? 16 : modCtorsCap * 2;
                        modCtors = cast(FuncDeclaration*)realloc(modCtors, ncap * FuncDeclaration.sizeof);
                        modCtorsCap = ncap;
                    }
                    modCtors[modCtorsLen] = fd;
                    modCtorsLen += 1;
                }
                return;
            }
            if (fd.isSharedStaticDtorDeclaration() || fd.isStaticDtorDeclaration())
            {
                enqueueFunc(fd);
                bool dupDtor = false;
                for (size_t di = 0; di < modDtorsLen; di++)
                {
                    if (modDtors[di] is fd)
                    {
                        dupDtor = true;
                        break;
                    }
                }
                if (!dupDtor)
                {
                    if (modDtorsLen >= modDtorsCap)
                    {
                        size_t ncap = modDtorsCap < 16 ? 16 : modDtorsCap * 2;
                        modDtors = cast(FuncDeclaration*)realloc(modDtors, ncap * FuncDeclaration.sizeof);
                        modDtorsCap = ncap;
                    }
                    modDtors[modDtorsLen] = fd;
                    modDtorsLen += 1;
                }
                return;
            }
            if (fd.fbody !is null)
                enqueueFunc(fd);
            return;
        }
        if (auto vd = s.isVarDeclaration())
        {
            if (vd.ident !is Id.ctfe && vd.isDataseg() && !(vd.storage_class & STC.manifest))
                enqueueGlobalVar(vd);
            return;
        }
    }

    // ---------------------------------------------------------------------
    // Extern & Runtime Declaration Helpers
    // ---------------------------------------------------------------------

    void ensureRt(const(char)* name, const(char)* decl)
    {
        mod.addExternFunc(name, decl);
    }

    bool funcReturnsByPtr(FuncDeclaration fd)
    {
        if (!fd || !fd.type)
            return false;
        auto tf = fd.type.isTypeFunction();
        if (!tf || !tf.next)
            return false;
        if (tf.isRef)
            return false;
        if (isVaListType(tf.next))
            return false;
        return isAggValueType(tf.next);
    }

    bool funcHasHiddenThis(FuncDeclaration fd)
    {
        if (!fd)
            return false;
        if (fd.isThis() !is null || fd.isNested() || fd.vthis !is null)
            return true;
        return false;
    }

    bool funcUsesCCall(FuncDeclaration fd)
    {
        if (!fd)
            return false;
        if (isExternCFunc(fd))
            return true;
        if (fd.type)
        {
            if (auto tf = fd.type.isTypeFunction())
                if (tf.parameterList.varargs == VarArg.variadic)
                    return true;
        }
        return false;
    }

    void emitFuncSignatureParams(ref PirBuf b, FuncDeclaration fd, bool isDef)
    {
        auto tf = fd.type ? fd.type.isTypeFunction() : null;
        bool isC = isExternCFunc(fd);
        bool useCC = funcUsesCCall(fd);
        bool retPtr = funcReturnsByPtr(fd);
        bool hasThis = funcHasHiddenThis(fd);
        bool first = true;

        if (retPtr)
        {
            if (isC && tf && tf.next)
            {
                b.putStr("%__ret: retbuf(");
                b.putStr(ensureCAggPirType(tf.next));
                b.putStr(") noalias");
            }
            else
            {
                b.putStr("%__ret: ptr noalias");
            }
            first = false;
        }
        if (hasThis)
        {
            if (!first) b.putStr(", ");
            b.putStr("%this: ptr");
            first = false;
        }
        if (tf)
        {
            size_t nparams = tf.parameterList.length;
            for (size_t i = 0; i < nparams; i++)
            {
                if (!first) b.putStr(", ");
                first = false;
                Parameter p = tf.parameterList[i];
                b.putStr("%p");
                b.putInt(cast(long)i);
                b.putStr(": ");
                Type pt = p ? p.type : null;
                if (p && (p.isReference() || (p.storageClass & STC.lazy_)))
                {
                    b.putStr("ptr");
                }
                else if (isC && isVaListType(pt))
                {
                    b.putStr("byval(va_list)");
                }
                else if (isVaListType(pt))
                {
                    b.putStr("ptr");
                }
                else if (isC && isAggValueType(pt))
                {
                    b.putStr("byval(");
                    b.putStr(ensureCAggPirType(pt));
                    b.putStr(") noalias");
                }
                else if (isAggValueType(pt))
                {
                    b.putStr("ptr");
                }
                else
                {
                    const(char)* st = pirScalarType(pt);
                    if (strcmp(st, "void") == 0) st = "i64";
                    b.putStr(st);
                    if (useCC)
                    {
                        const(char)* ext = cAbiExtAttr(pt);
                        if (ext !is null)
                        {
                            b.putChar(' ');
                            b.putStr(ext);
                        }
                    }
                }
            }
            if (tf.parameterList.varargs == VarArg.variadic)
            {
                if (!first) b.putStr(", ");
                b.putStr("...");
            }
        }
    }

    const(char)* funcReturnPirType(FuncDeclaration fd)
    {
        auto tf = fd.type ? fd.type.isTypeFunction() : null;
        if (!tf || !tf.next)
            return "void";
        if (tf.isRef)
            return "ptr";
        if (funcReturnsByPtr(fd))
            return "void";
        if (isExternCFunc(fd) && isAggValueType(tf.next))
            return "ptr";
        return pirScalarType(tf.next);
    }

    const(char)* funcReturnExtAttr(FuncDeclaration fd)
    {
        if (!funcUsesCCall(fd))
            return null;
        auto tf = fd.type ? fd.type.isTypeFunction() : null;
        if (!tf || !tf.next || tf.isRef || funcReturnsByPtr(fd) || isAggValueType(tf.next))
            return null;
        return cAbiExtAttr(tf.next);
    }

    void emitFuncExtern(FuncDeclaration fd, const(char)* mangled)
    {
        if (mod.isDefined(mangled))
            return;
        auto tf = fd.type ? fd.type.isTypeFunction() : null;
        PirBuf b;
        b.putStr(".proc extern ");
        b.putPirSym(mangled);
        b.putStr(" (");
        emitFuncSignatureParams(b, fd, false);
        b.putStr(") : ");
        b.putStr(funcReturnPirType(fd));
        b.putStr(funcUsesCCall(fd) ? ", cc \"c\"" : ", cc \"internal\"");
        const(char)* retExt = funcReturnExtAttr(fd);
        if (retExt !is null)
        {
            b.putStr(", ");
            b.putStr(retExt);
        }
        if (tf && tf.next && baseTypeOf(tf.next).ty == TY.Tnoreturn)
            b.putStr(", noreturn");
        mod.addExternFunc(mangled, b.data);
        b.destroy();
    }

    // ---------------------------------------------------------------------
    // Class / Vtable / Interface / ClassInfo Emission
    // ---------------------------------------------------------------------

    void writeStaticInt(ubyte* buf, size_t bufSz, long off, ulong val, int nBytes)
    {
        if (off < 0 || off + nBytes > cast(long)bufSz)
            return;
        if (abi.isBigEndian)
        {
            for (int i = 0; i < nBytes; i++)
                buf[cast(size_t)(off + nBytes - 1 - i)] = cast(ubyte)((val >> (i * 8)) & 0xFFUL);
        }
        else
        {
            for (int i = 0; i < nBytes; i++)
                buf[cast(size_t)(off + i)] = cast(ubyte)((val >> (i * 8)) & 0xFFUL);
        }
    }

    void fillStaticDefaultBytes(ubyte* buf, size_t bufSz, ref StaticRelocList relocs, long off, Type t)
    {
        if (!t || isVoidType(t) || off < 0)
            return;
        Type bt = baseTypeOf(t);
        if (!bt)
            return;
        if (auto te = t.isTypeEnum())
        {
            if (te.sym && te.sym.defaultval)
            {
                fillStaticExpBytes(buf, bufSz, relocs, off, te.sym.defaultval, t);
                return;
            }
        }
        if (bt.ty == TY.Tchar)
        {
            writeStaticInt(buf, bufSz, off, 0xFFUL, 1);
            return;
        }
        if (bt.ty == TY.Twchar)
        {
            writeStaticInt(buf, bufSz, off, 0xFFFFUL, 2);
            return;
        }
        if (bt.ty == TY.Tdchar)
        {
            writeStaticInt(buf, bufSz, off, 0xFFFFUL, 4);
            return;
        }
        if (isFloatType(bt))
        {
            if (isFloat32Type(bt))
                writeStaticInt(buf, bufSz, off, 0x7fc00000UL, 4);
            else
                writeStaticInt(buf, bufSz, off, 0x7ff8000000000000UL, 8);
            return;
        }
        if (isComplexType(bt))
        {
            if (bt.ty == TY.Tcomplex32)
            {
                writeStaticInt(buf, bufSz, off, 0x7fc00000UL, 4);
                writeStaticInt(buf, bufSz, off + 4, 0x7fc00000UL, 4);
            }
            else
            {
                writeStaticInt(buf, bufSz, off, 0x7ff8000000000000UL, 8);
                writeStaticInt(buf, bufSz, off + 8, 0x7ff8000000000000UL, 8);
            }
            return;
        }
        if (auto tsa = bt.isTypeSArray())
        {
            if (tsa.dim && tsa.next && typeHasNonZeroInit(tsa.next))
            {
                long dim = cast(long)tsa.dim.toInteger();
                long esz = typeSize(tsa.next);
                if (esz > 0)
                {
                    for (long i = 0; i < dim; i++)
                        fillStaticDefaultBytes(buf, bufSz, relocs, off + i * esz, tsa.next);
                }
            }
            return;
        }
        if (auto ts = bt.isTypeStruct())
        {
            if (ts.sym && !ts.sym.zeroInit)
            {
                // First apply explicit field initializers
                for (size_t i = 0; i < ts.sym.fields.length; i++)
                {
                    VarDeclaration fld = ts.sym.fields[i];
                    if (fld && fld._init && !fld._init.isVoidInitializer())
                        fillStaticInitBytes(buf, bufSz, relocs, off + cast(long)fld.offset, fld._init, fld.type);
                }
                // Then apply non-zero type defaults for first sized member at each offset without explicit init
                long lastOff = -1;
                for (size_t i = 0; i < ts.sym.fields.length; i++)
                {
                    VarDeclaration fld = ts.sym.fields[i];
                    if (!fld || typeSize(fld.type) == 0)
                        continue;
                    bool sameOff = (fld.overlapped && cast(long)fld.offset == lastOff);
                    lastOff = cast(long)fld.offset;
                    if (sameOff || fld._init !is null)
                        continue;
                    bool siblingHasInit = false;
                    if (fld.overlapped)
                    {
                        for (size_t j = 0; j < ts.sym.fields.length; j++)
                        {
                            VarDeclaration other = ts.sym.fields[j];
                            if (other && other.offset == fld.offset && other._init && !other._init.isVoidInitializer())
                            {
                                siblingHasInit = true;
                                break;
                            }
                        }
                    }
                    if (!siblingHasInit && typeHasNonZeroInit(fld.type))
                        fillStaticDefaultBytes(buf, bufSz, relocs, off + cast(long)fld.offset, fld.type);
                }
            }
        }
    }

    void fillStaticExpBytes(ubyte* buf, size_t bufSz, ref StaticRelocList relocs, long off, Expression ex, Type dstType)
    {
        if (!ex || !dstType || off < 0)
            return;
        if (auto ce = ex.isCastExp())
        {
            if (ce.e1 && (ce.e1.isIntegerExp() || ce.e1.isRealExp() || ce.e1.isStringExp() || ce.e1.isNullExp()))
            {
                fillStaticExpBytes(buf, bufSz, relocs, off, ce.e1, dstType);
                return;
            }
        }
        if (auto ie = ex.isIntegerExp())
        {
            ulong iv = cast(ulong)ie.getInteger();
            if (isFloatType(dstType))
            {
                if (isFloat32Type(dstType))
                {
                    float fv = cast(float)(cast(long)iv);
                    uint bits = *cast(uint*)&fv;
                    writeStaticInt(buf, bufSz, off, cast(ulong)bits, 4);
                }
                else
                {
                    double dv = cast(double)(cast(long)iv);
                    ulong bits = *cast(ulong*)&dv;
                    writeStaticInt(buf, bufSz, off, bits, 8);
                }
                return;
            }
            int nb = cast(int)typeSize(dstType);
            if (nb == 1 || nb == 2 || nb == 4 || nb == 8)
                writeStaticInt(buf, bufSz, off, iv, nb);
            return;
        }
        if (auto re = ex.isRealExp())
        {
            if (isFloat32Type(dstType))
            {
                float fv = cast(float)re.value;
                uint bits = *cast(uint*)&fv;
                writeStaticInt(buf, bufSz, off, cast(ulong)bits, 4);
            }
            else
            {
                double dv = cast(double)re.value;
                ulong bits = *cast(ulong*)&dv;
                writeStaticInt(buf, bufSz, off, bits, 8);
            }
            return;
        }
        if (auto se = ex.isStringExp())
        {
            const(ubyte)[] raw = se.peekData();
            if (isStaticArrayType(dstType))
            {
                long sz = typeSize(dstType);
                long copySz = cast(long)(se.len * se.sz);
                if (copySz > sz) copySz = sz;
                if (copySz > 0 && off + copySz <= cast(long)bufSz && raw.ptr)
                    memcpy(buf + off, raw.ptr, cast(size_t)copySz);
                return;
            }
            int sid = mod.internString(raw.ptr, se.len, cast(int)se.sz);
            char[48] sname;
            snprintf(sname.ptr, sname.length, "__d_str_%d", sid);
            if (isSliceType(dstType))
            {
                writeStaticInt(buf, bufSz, off, cast(ulong)se.len, 8);
                relocs.add(off + 8, sname.ptr);
            }
            else if (isPointerLikeType(dstType))
            {
                relocs.add(off, sname.ptr);
            }
            return;
        }
        if (auto sle = ex.isStructLiteralExp())
        {
            fillStaticDefaultBytes(buf, bufSz, relocs, off, dstType);
            if (sle.sd && sle.elements)
            {
                for (size_t i = 0; i < sle.elements.length && i < sle.sd.fields.length; i++)
                {
                    Expression el = (*sle.elements)[i];
                    VarDeclaration fld = sle.sd.fields[i];
                    if (el && fld)
                        fillStaticExpBytes(buf, bufSz, relocs, off + cast(long)fld.offset, el, fld.type);
                }
            }
            return;
        }
        if (auto ale = ex.isArrayLiteralExp())
        {
            if (isStaticArrayType(dstType) && ale.elements)
            {
                Type et = elemTypeOf(dstType);
                long esz = typeSize(et);
                if (esz > 0)
                {
                    for (size_t i = 0; i < ale.elements.length; i++)
                    {
                        Expression el = (*ale.elements)[i];
                        if (!el) el = ale.basis;
                        if (el)
                            fillStaticExpBytes(buf, bufSz, relocs, off + cast(long)i * esz, el, et);
                    }
                }
            }
        }
    }

    void fillStaticInitBytes(ubyte* buf, size_t bufSz, ref StaticRelocList relocs, long off, Initializer init, Type dstType)
    {
        if (!init || init.isVoidInitializer() || off < 0)
            return;
        if (auto ei = init.isExpInitializer())
        {
            if (ei.exp)
                fillStaticExpBytes(buf, bufSz, relocs, off, ei.exp, dstType);
            return;
        }
        if (auto si = init.isStructInitializer())
        {
            fillStaticDefaultBytes(buf, bufSz, relocs, off, dstType);
            Type bt = baseTypeOf(dstType);
            StructDeclaration sd = bt && bt.isTypeStruct() ? bt.isTypeStruct().sym : null;
            for (size_t i = 0; i < si.field.length; i++)
            {
                Identifier fid = si.field[i];
                Initializer vi = i < si.value.length ? si.value[i] : null;
                if (sd && vi)
                {
                    VarDeclaration fv = null;
                    if (fid)
                    {
                        for (size_t fi = 0; fi < sd.fields.length; fi++)
                        {
                            if (sd.fields[fi].ident is fid) { fv = sd.fields[fi]; break; }
                        }
                    }
                    else if (i < sd.fields.length)
                        fv = sd.fields[i];
                    if (fv)
                        fillStaticInitBytes(buf, bufSz, relocs, off + cast(long)fv.offset, vi, fv.type);
                }
            }
            return;
        }
        if (auto ai = init.isArrayInitializer())
        {
            if (isStaticArrayType(dstType))
            {
                fillStaticDefaultBytes(buf, bufSz, relocs, off, dstType);
                Type et = elemTypeOf(dstType);
                long esz = typeSize(et);
                if (esz > 0)
                {
                    size_t idx = 0;
                    for (size_t i = 0; i < ai.value.length; i++)
                    {
                        if (i < ai.index.length && ai.index[i] !is null)
                            idx = cast(size_t)ai.index[i].toInteger();
                        if (ai.value[i])
                            fillStaticInitBytes(buf, bufSz, relocs, off + cast(long)idx * esz, ai.value[i], et);
                        idx += 1;
                    }
                }
            }
        }
    }

    void fillStaticClassFields(ubyte* buf, size_t bufSz, ref StaticRelocList relocs, ClassDeclaration cd)
    {
        if (!cd)
            return;
        if (cd.baseClass)
            fillStaticClassFields(buf, bufSz, relocs, cd.baseClass);
        for (size_t i = 0; i < cd.fields.length; i++)
        {
            VarDeclaration fld = cd.fields[i];
            if (!fld)
                continue;
            if (fld._init)
            {
                if (!fld._init.isVoidInitializer())
                    fillStaticInitBytes(buf, bufSz, relocs, cast(long)fld.offset, fld._init, fld.type);
            }
            else if (!fld.overlapped && typeHasNonZeroInit(fld.type))
            {
                fillStaticDefaultBytes(buf, bufSz, relocs, cast(long)fld.offset, fld.type);
            }
        }
    }

    void emitStaticByteSpan(const(ubyte)* buf, long startOff, long endOff)
    {
        if (endOff <= startOff)
            return;
        long pos = startOff;
        while (pos < endOff)
        {
            // Count zero run
            long zStart = pos;
            while (pos < endOff && buf[cast(size_t)pos] == 0)
                pos += 1;
            if (pos > zStart)
            {
                mod.dataBuf.putStr("    .zero ");
                mod.dataBuf.putInt(pos - zStart);
                mod.dataBuf.putNl();
            }
            if (pos >= endOff)
                break;
            // Collect non-zero chunk (stopping at runs of >= 8 zeros)
            long bStart = pos;
            while (pos < endOff)
            {
                if (buf[cast(size_t)pos] == 0)
                {
                    long zp = pos;
                    while (zp < endOff && buf[cast(size_t)zp] == 0 && (zp - pos) < 8)
                        zp += 1;
                    if ((zp - pos) >= 8 || zp == endOff)
                        break;
                    pos = zp;
                }
                else
                {
                    pos += 1;
                }
            }
            if (pos > bStart)
            {
                mod.dataBuf.putStr("    .bytes ");
                mod.dataBuf.putPirEscapedBytes(buf + bStart, cast(size_t)(pos - bStart));
                mod.dataBuf.putNl();
            }
        }
    }

    void emitClassMetadata(ClassDeclaration cd)
    {
        char* cname = mangleClass(cd);
        long sz = cast(long)cd.structsize;
        if (sz < 16)
            sz = 16;

        // Class name string
        const(char)* rawName = cd.ident ? cd.ident.toChars() : "Object";
        size_t rawLen = strlen(rawName);
        mod.dataBuf.putStr(".rodata @__d_cname_");
        mod.dataBuf.putStr(cname);
        mod.dataBuf.putStr(", align 1\n    .bytes ");
        if (rawLen > 0)
        {
            mod.dataBuf.putPirEscapedBytes(cast(const(ubyte)*)rawName, rawLen);
            mod.dataBuf.putStr(", 0\n");
        }
        else
        {
            mod.dataBuf.putStr("0\n");
        }
        mod.dataBuf.putStr(".enddata\n");

        // Primary vtable:
        // - extern(D) classes (vtblOffset == 1): slot 0 = ClassInfo, slots 1.. = virtual methods
        // - extern(C++) classes (vtblOffset == 0): slots 0.. = virtual methods directly
        size_t vlen = cd.vtbl.length;
        int voff = cd.vtblOffset();
        mod.dataBuf.putStr(".rodata @__d_vtbl_");
        mod.dataBuf.putStr(cname);
        mod.dataBuf.putStr(", align 8\n");
        if (voff > 0)
        {
            mod.dataBuf.putStr("    .ptr @__d_ci_");
            mod.dataBuf.putStr(cname);
            mod.dataBuf.putNl();
            for (size_t i = 1; i < vlen; i++)
            {
                mod.dataBuf.putStr("    .ptr ");
                Dsymbol vs = cd.vtbl[i];
                FuncDeclaration vfd = vs ? vs.isFuncDeclaration() : null;
                if (vfd && vfd.fbody !is null)
                {
                    enqueueFunc(vfd);
                    char* vm = mangleFunc(vfd);
                    mod.dataBuf.putPirSym(vm);
                    free(vm);
                }
                else
                {
                    mod.dataBuf.putStr("null");
                }
                mod.dataBuf.putNl();
            }
        }
        else if (vlen == 0)
        {
            mod.dataBuf.putStr("    .ptr null\n");
        }
        else
        {
            for (size_t i = 0; i < vlen; i++)
            {
                mod.dataBuf.putStr("    .ptr ");
                Dsymbol vs = cd.vtbl[i];
                FuncDeclaration vfd = vs ? vs.isFuncDeclaration() : null;
                if (vfd && vfd.fbody !is null)
                {
                    enqueueFunc(vfd);
                    char* vm = mangleFunc(vfd);
                    mod.dataBuf.putPirSym(vm);
                    free(vm);
                }
                else
                {
                    mod.dataBuf.putStr("null");
                }
                mod.dataBuf.putNl();
            }
        }
        mod.dataBuf.putStr(".enddata\n");

        // Collect all interface vptr slots across `cd`'s entire base-class chain!
        bool isIfaceDecl = (cd.isInterfaceDeclaration() !is null);
        BaseClass** allIfaces = null;
        size_t* allIfaceVlens = null;
        size_t nAllIfaces = 0;
        size_t capAllIfaces = 0;

        if (!isIfaceDecl)
        {
            // Collect from cd up through all base classes so derived classes emit
            // their own per-class interface vtables/thunks for inherited interfaces.
            for (ClassDeclaration anc = cd; anc !is null; anc = anc.baseClass)
            {
                if (!anc.vtblInterfaces)
                    continue;
                for (size_t i = 0; i < anc.vtblInterfaces.length; i++)
                {
                    BaseClass* bc = (*anc.vtblInterfaces)[i];
                    if (!bc || !bc.sym)
                        continue;
                    if (nAllIfaces >= capAllIfaces)
                    {
                        size_t ncap = capAllIfaces < 8 ? 8 : capAllIfaces * 2;
                        allIfaces = cast(BaseClass**)realloc(allIfaces, ncap * (BaseClass*).sizeof);
                        allIfaceVlens = cast(size_t*)realloc(allIfaceVlens, ncap * size_t.sizeof);
                        capAllIfaces = ncap;
                    }
                    allIfaces[nAllIfaces] = bc;
                    allIfaceVlens[nAllIfaces] = 1;
                    nAllIfaces += 1;
                }
            }
        }

        // Interface vtables + thunks + PirInterface[] table
        size_t nClassInfoIfaces = 0;
        if (!isIfaceDecl && nAllIfaces > 0)
        {
            for (size_t ii = 0; ii < nAllIfaces; ii++)
            {
                BaseClass* bc = allIfaces[ii];
                enqueueBaseInterfaces(bc);
                // Always fill into a fresh local FuncDeclarations so we never mutate a base class's bc.vtbl!
                FuncDeclarations tmpVtbl;
                if (bc.sym.vtbl.length > 0)
                    fillVtbl(bc, cd, &tmpVtbl, 1);
                char* iname = mangleClass(bc.sym);
                size_t ivlen = tmpVtbl.length;
                if (ivlen < 1) ivlen = 1;
                allIfaceVlens[ii] = ivlen;

                // Emit offset-adjusting thunks for each interface method slot
                for (size_t mi = 1; mi < ivlen; mi++)
                {
                    FuncDeclaration mfd = tmpVtbl[mi];
                    if (mfd && mfd.fbody !is null)
                    {
                        enqueueFunc(mfd);
                        emitInterfaceThunk(cname, ii, mi, bc.offset, mfd);
                    }
                }

                // Interface vtable: slot 0 = @__d_idesc_<cname>_<ii>
                mod.dataBuf.putStr(".rodata @__d_ivtbl_");
                mod.dataBuf.putStr(cname);
                mod.dataBuf.putChar('_');
                mod.dataBuf.putInt(cast(long)ii);
                mod.dataBuf.putStr(", align 8\n    .ptr @__d_idesc_");
                mod.dataBuf.putStr(cname);
                mod.dataBuf.putChar('_');
                mod.dataBuf.putInt(cast(long)ii);
                mod.dataBuf.putNl();
                for (size_t mi = 1; mi < ivlen; mi++)
                {
                    mod.dataBuf.putStr("    .ptr ");
                    FuncDeclaration mfd = tmpVtbl[mi];
                    if (mfd && mfd.fbody !is null)
                    {
                        mod.dataBuf.putStr("@__d_ithunk_");
                        mod.dataBuf.putStr(cname);
                        mod.dataBuf.putChar('_');
                        mod.dataBuf.putInt(cast(long)ii);
                        mod.dataBuf.putChar('_');
                        mod.dataBuf.putInt(cast(long)mi);
                    }
                    else
                    {
                        mod.dataBuf.putStr("null");
                    }
                    mod.dataBuf.putNl();
                }
                mod.dataBuf.putStr(".enddata\n");

                // Individual PirInterface descriptor
                mod.dataBuf.putStr(".rodata @__d_idesc_");
                mod.dataBuf.putStr(cname);
                mod.dataBuf.putChar('_');
                mod.dataBuf.putInt(cast(long)ii);
                mod.dataBuf.putStr(", align 8\n    .ptr @__d_ci_");
                mod.dataBuf.putStr(iname);
                mod.dataBuf.putStr("\n    .i64 ");
                mod.dataBuf.putInt(cast(long)ivlen);
                mod.dataBuf.putStr("\n    .ptr @__d_ivtbl_");
                mod.dataBuf.putStr(cname);
                mod.dataBuf.putChar('_');
                mod.dataBuf.putInt(cast(long)ii);
                mod.dataBuf.putStr("\n    .i64 ");
                mod.dataBuf.putInt(cast(long)bc.offset);
                mod.dataBuf.putStr("\n.enddata\n");
                free(iname);
            }

            // Contiguous flattened PirInterface[] array for PirClassInfo.interfaces:
            // includes every vptr slot AND all single-inheritance base interfaces sharing that offset!
            mod.dataBuf.putStr(".rodata @__d_ifaces_");
            mod.dataBuf.putStr(cname);
            mod.dataBuf.putStr(", align 8\n");
            for (size_t ii = 0; ii < nAllIfaces; ii++)
            {
                BaseClass* bc = allIfaces[ii];
                size_t ivlen = allIfaceVlens[ii];
                BaseClass* curBc = bc;
                int bguard = 0;
                while (curBc !is null && bguard < 32)
                {
                    bguard += 1;
                    if (curBc.sym)
                    {
                        char* iname = mangleClass(curBc.sym);
                        mod.dataBuf.putStr("    .ptr @__d_ci_");
                        mod.dataBuf.putStr(iname);
                        free(iname);
                        mod.dataBuf.putStr("\n    .i64 ");
                        mod.dataBuf.putInt(cast(long)ivlen);
                        mod.dataBuf.putStr("\n    .ptr @__d_ivtbl_");
                        mod.dataBuf.putStr(cname);
                        mod.dataBuf.putChar('_');
                        mod.dataBuf.putInt(cast(long)ii);
                        mod.dataBuf.putStr("\n    .i64 ");
                        mod.dataBuf.putInt(cast(long)bc.offset);
                        mod.dataBuf.putNl();
                        nClassInfoIfaces += 1;
                    }
                    if (curBc.baseInterfaces.length > 0)
                        curBc = &curBc.baseInterfaces[0];
                    else
                        break;
                }
            }
            mod.dataBuf.putStr(".enddata\n");
        }
        else if (isIfaceDecl && cd.interfaces.length > 0)
        {
            // For InterfaceDeclarations, emit direct base interfaces so runtime cast can walk them too.
            mod.dataBuf.putStr(".rodata @__d_ifaces_");
            mod.dataBuf.putStr(cname);
            mod.dataBuf.putStr(", align 8\n");
            for (size_t ii = 0; ii < cd.interfaces.length; ii++)
            {
                BaseClass* bc = cd.interfaces[ii];
                if (!bc || !bc.sym)
                    continue;
                enqueueClass(bc.sym);
                char* iname = mangleClass(bc.sym);
                mod.dataBuf.putStr("    .ptr @__d_ci_");
                mod.dataBuf.putStr(iname);
                free(iname);
                mod.dataBuf.putStr("\n    .i64 0\n    .ptr null\n    .i64 ");
                mod.dataBuf.putInt(ii == 0 ? 0 : cast(long)bc.offset);
                mod.dataBuf.putNl();
                nClassInfoIfaces += 1;
            }
            mod.dataBuf.putStr(".enddata\n");
        }

        // Instance initializer blob @__d_init_<cname>: primary vptr + interface vptrs + field defaults
        ubyte* initBytes = cast(ubyte*)calloc(1, cast(size_t)sz);
        StaticRelocList relocs;
        if (!isIfaceDecl)
            fillStaticClassFields(initBytes, cast(size_t)sz, relocs, cd);
        PirBuf vtblSymBuf;
        vtblSymBuf.putStr("__d_vtbl_");
        vtblSymBuf.putStr(cname);
        relocs.add(0, vtblSymBuf.data);
        vtblSymBuf.destroy();
        for (size_t ii = 0; ii < nAllIfaces; ii++)
        {
            BaseClass* bc = allIfaces[ii];
            if (!bc || bc.offset < 8 || cast(long)bc.offset + 8 > sz)
                continue;
            PirBuf ivSym;
            ivSym.putStr("__d_ivtbl_");
            ivSym.putStr(cname);
            ivSym.putChar('_');
            ivSym.putInt(cast(long)ii);
            relocs.add(cast(long)bc.offset, ivSym.data);
            ivSym.destroy();
        }
        relocs.sortByOffset();

        mod.dataBuf.putStr(".rodata @__d_init_");
        mod.dataBuf.putStr(cname);
        mod.dataBuf.putStr(", align 8\n");
        long cursor = 0;
        for (size_t ri = 0; ri < relocs.len; ri++)
        {
            long roff = relocs.items[ri].offset;
            if (roff < cursor || roff + 8 > sz)
                continue;
            emitStaticByteSpan(initBytes, cursor, roff);
            mod.dataBuf.putStr("    .ptr ");
            mod.dataBuf.putPirSym(relocs.items[ri].sym);
            mod.dataBuf.putNl();
            cursor = roff + 8;
        }
        emitStaticByteSpan(initBytes, cursor, sz);
        mod.dataBuf.putStr(".enddata\n");
        relocs.destroy();
        free(initBytes);
        if (allIfaces) free(allIfaces);
        if (allIfaceVlens) free(allIfaceVlens);

        // ClassInfo matching PirClassInfo in dmd_pir_rt.c & object.TypeInfo_Class
        mod.dataBuf.putStr(".rodata @__d_ci_");
        mod.dataBuf.putStr(cname);
        mod.dataBuf.putStr(", align 8\n    .ptr ");
        if (Type.typeinfoclass !is null)
        {
            char* ticName = mangleClass(Type.typeinfoclass);
            mod.dataBuf.putStr("@__d_vtbl_");
            mod.dataBuf.putStr(ticName);
            free(ticName);
        }
        else
        {
            mod.dataBuf.putStr("null");
        }
        mod.dataBuf.putStr(", null\n    .i64 ");
        mod.dataBuf.putInt(sz);
        mod.dataBuf.putStr("\n    .ptr @__d_init_");
        mod.dataBuf.putStr(cname);
        mod.dataBuf.putStr("\n    .i64 ");
        mod.dataBuf.putInt(cast(long)rawLen);
        mod.dataBuf.putStr("\n    .ptr @__d_cname_");
        mod.dataBuf.putStr(cname);
        mod.dataBuf.putStr("\n    .i64 ");
        mod.dataBuf.putInt(cast(long)vlen);
        mod.dataBuf.putStr("\n    .ptr @__d_vtbl_");
        mod.dataBuf.putStr(cname);
        mod.dataBuf.putStr("\n    .i64 ");
        mod.dataBuf.putInt(cast(long)nClassInfoIfaces);
        if (nClassInfoIfaces > 0)
        {
            mod.dataBuf.putStr("\n    .ptr @__d_ifaces_");
            mod.dataBuf.putStr(cname);
        }
        else
        {
            mod.dataBuf.putStr("\n    .ptr null");
        }
        mod.dataBuf.putStr("\n    .ptr ");
        if (cd.baseClass)
        {
            char* bname = mangleClass(cd.baseClass);
            mod.dataBuf.putStr("@__d_ci_");
            mod.dataBuf.putStr(bname);
            free(bname);
        }
        else
        {
            mod.dataBuf.putStr("null");
        }
        if (Type.typeinfoclass !is null && Type.typeinfoclass.structsize > 88)
        {
            mod.dataBuf.putStr("\n    .zero ");
            mod.dataBuf.putInt(cast(long)Type.typeinfoclass.structsize - 88);
        }
        mod.dataBuf.putStr("\n.enddata\n");
        free(cname);
    }

    void emitInterfaceThunk(const(char)* cname, size_t ifaceIdx, size_t slotIdx, uint offset, FuncDeclaration target)
    {
        auto tf = target.type ? target.type.isTypeFunction() : null;
        bool retPtr = funcReturnsByPtr(target);
        const(char)* retTy = funcReturnPirType(target);
        char* tm = mangleFunc(target);

        mod.funcBuf.putStr(".proc @__d_ithunk_");
        mod.funcBuf.putStr(cname);
        mod.funcBuf.putChar('_');
        mod.funcBuf.putInt(cast(long)ifaceIdx);
        mod.funcBuf.putChar('_');
        mod.funcBuf.putInt(cast(long)slotIdx);
        mod.funcBuf.putStr(" (");
        emitFuncSignatureParams(mod.funcBuf, target, true);
        mod.funcBuf.putStr(") : ");
        mod.funcBuf.putStr(retTy);
        mod.funcBuf.putStr(", cc \"internal\"\nentry:\n");
        mod.funcBuf.putStr("    %adj = ptr_add.i64 %this, ");
        mod.funcBuf.putInt(-cast(long)offset);
        mod.funcBuf.putNl();
        bool isVoid = (strcmp(retTy, "void") == 0);
        if (isVoid)
            mod.funcBuf.putStr("    call ");
        else
            mod.funcBuf.putStr("    %r = call ");
        mod.funcBuf.putPirSym(tm);
        mod.funcBuf.putChar('(');
        bool first = true;
        if (retPtr)
        {
            mod.funcBuf.putStr("%__ret");
            first = false;
        }
        if (!first) mod.funcBuf.putStr(", ");
        mod.funcBuf.putStr("%adj");
        first = false;
        if (tf)
        {
            size_t nparams = tf.parameterList.length;
            for (size_t i = 0; i < nparams; i++)
            {
                mod.funcBuf.putStr(", %p");
                mod.funcBuf.putInt(cast(long)i);
            }
        }
        mod.funcBuf.putStr(")\n");
        if (isVoid)
            mod.funcBuf.putStr("    ret\n.endproc\n\n");
        else
            mod.funcBuf.putStr("    ret %r\n.endproc\n\n");
        free(tm);
    }

    // ---------------------------------------------------------------------
    // Global Variable Emission
    // ---------------------------------------------------------------------

    void emitGlobalVar(VarDeclaration vd)
    {
        char* m = mangleVar(vd);
        long sz = typeSize(vd.type);
        int al = typeAlign(vd.type);
        if (sz < 1) sz = 1;
        if (al < 1) al = 1;

        bool needsRuntimeInit = false;
        mod.dataBuf.putStr(".data ");
        mod.dataBuf.putPirSym(m);
        mod.dataBuf.putStr(", ");
        if (isAggValueType(vd.type))
        {
            mod.dataBuf.putStr("array(");
            mod.dataBuf.putInt(sz);
            mod.dataBuf.putStr(", i8), align ");
            mod.dataBuf.putInt(cast(long)al);
            mod.dataBuf.putStr("\n    .zero\n.enddata\n");
            if (vd._init && !vd._init.isVoidInitializer())
                needsRuntimeInit = true;
            else if (typeHasNonZeroInit(vd.type))
                needsRuntimeInit = true;
        }
        else
        {
            const(char)* st = pirScalarType(vd.type);
            if (strcmp(st, "void") == 0) st = "i64";
            mod.dataBuf.putStr(st);
            mod.dataBuf.putStr(", align ");
            mod.dataBuf.putInt(cast(long)al);
            mod.dataBuf.putNl();
            if (isPointerLikeType(vd.type))
            {
                mod.dataBuf.putStr("    .ptr null\n.enddata\n");
                if (vd._init && !vd._init.isVoidInitializer())
                    needsRuntimeInit = true;
            }
            else if (isFloatType(vd.type))
            {
                double fv = 0.0;
                bool hasConstF = false;
                bool isDefaultNaN = (vd._init is null);
                if (vd._init && !vd._init.isVoidInitializer())
                {
                    if (auto ei = vd._init.isExpInitializer())
                    {
                        if (ei.exp && ei.exp.isRealExp())
                        {
                            fv = cast(double)ei.exp.toReal();
                            hasConstF = true;
                        }
                        else
                            needsRuntimeInit = true;
                    }
                    else
                        needsRuntimeInit = true;
                }
                if (isFloat32Type(vd.type))
                {
                    mod.dataBuf.putStr("    .f32 ");
                    if (hasConstF)
                        mod.dataBuf.putFloat32Bits(cast(float)fv);
                    else if (isDefaultNaN)
                        mod.dataBuf.putStr("f32:0x7fc00000");
                    else
                        mod.dataBuf.putFloat32Bits(0.0f);
                }
                else
                {
                    mod.dataBuf.putStr("    .f64 ");
                    if (hasConstF)
                        mod.dataBuf.putFloat64Bits(fv);
                    else if (isDefaultNaN)
                        mod.dataBuf.putStr("f64:0x7ff8000000000000");
                    else
                        mod.dataBuf.putFloat64Bits(0.0);
                }
                mod.dataBuf.putStr("\n.enddata\n");
            }
            else
            {
                long iv = 0;
                if (vd._init && !vd._init.isVoidInitializer())
                {
                    if (auto ei = vd._init.isExpInitializer())
                    {
                        if (ei.exp && ei.exp.isIntegerExp())
                        {
                            iv = cast(long)ei.exp.toInteger();
                            int bits = intBitWidth(vd.type);
                            if (bits == 8) iv = iv & 0xFFL;
                            else if (bits == 16) iv = iv & 0xFFFFL;
                            else if (bits == 32) iv = cast(long)(cast(int)iv);
                        }
                        else
                        {
                            needsRuntimeInit = true;
                        }
                    }
                    else
                    {
                        needsRuntimeInit = true;
                    }
                }
                else if (vd._init is null)
                {
                    if (auto te = vd.type ? vd.type.isTypeEnum() : null)
                    {
                        if (te.sym && te.sym.defaultval)
                        {
                            if (te.sym.defaultval.isIntegerExp())
                            {
                                iv = cast(long)te.sym.defaultval.toInteger();
                                int bits = intBitWidth(vd.type);
                                if (bits == 8) iv = iv & 0xFFL;
                                else if (bits == 16) iv = iv & 0xFFFFL;
                                else if (bits == 32) iv = cast(long)(cast(int)iv);
                            }
                            else
                                needsRuntimeInit = true;
                        }
                    }
                    else
                    {
                        Type bt = baseTypeOf(vd.type);
                        if (bt)
                        {
                            if (bt.ty == TY.Tchar) iv = 0xFFL;
                            else if (bt.ty == TY.Twchar) iv = 0xFFFFL;
                            else if (bt.ty == TY.Tdchar) iv = 0xFFFFL;
                        }
                    }
                }
                mod.dataBuf.putStr("    .");
                mod.dataBuf.putStr(st);
                mod.dataBuf.putChar(' ');
                mod.dataBuf.putInt(iv);
                mod.dataBuf.putStr("\n.enddata\n");
            }
        }

        if (needsRuntimeInit)
        {
            if (pendingInitsLen >= pendingInitsCap)
            {
                size_t ncap = pendingInitsCap < 32 ? 32 : pendingInitsCap * 2;
                pendingInits = cast(PendingInit*)realloc(pendingInits, ncap * PendingInit.sizeof);
                pendingInitsCap = ncap;
            }
            pendingInits[pendingInitsLen].vd = vd;
            pendingInits[pendingInitsLen].mangled = m;
            pendingInitsLen += 1;
        }
        else
        {
            free(m);
        }
    }

    // ---------------------------------------------------------------------
    // Low-Level PIR Instruction Builders
    // ---------------------------------------------------------------------

    int emitAllocaBytes(long sz, int al)
    {
        if (sz < 1) sz = 1;
        if (al < 1) al = 1;
        int r = f.freshReg();
        f.entryBuf.putStr("    ");
        f.entryBuf.putReg(r);
        f.entryBuf.putStr(" = alloca array(");
        f.entryBuf.putInt(sz);
        f.entryBuf.putStr(", i8), align ");
        f.entryBuf.putInt(cast(long)al);
        f.entryBuf.putNl();
        return r;
    }

    int emitAllocaScalar(Type t)
    {
        const(char)* st = pirScalarType(t);
        if (strcmp(st, "void") == 0) st = "i64";
        int al = typeAlign(t);
        if (al < 1) al = 1;
        int r = f.freshReg();
        f.entryBuf.putStr("    ");
        f.entryBuf.putReg(r);
        f.entryBuf.putStr(" = alloca ");
        f.entryBuf.putStr(st);
        f.entryBuf.putStr(", align ");
        f.entryBuf.putInt(cast(long)al);
        f.entryBuf.putNl();
        return r;
    }

    int emitConstInt(const(char)* sty, long val)
    {
        int r = f.freshReg();
        f.bodyBuf.putStr("    ");
        f.bodyBuf.putReg(r);
        f.bodyBuf.putStr(" = const.");
        f.bodyBuf.putStr(sty);
        f.bodyBuf.putChar(' ');
        f.bodyBuf.putInt(val);
        f.bodyBuf.putNl();
        return r;
    }

    int emitConstFloat(Type t, double val)
    {
        int r = f.freshReg();
        f.bodyBuf.putStr("    ");
        f.bodyBuf.putReg(r);
        if (isFloat32Type(t))
        {
            f.bodyBuf.putStr(" = const.f32 ");
            f.bodyBuf.putFloat32Bits(cast(float)val);
        }
        else
        {
            f.bodyBuf.putStr(" = const.f64 ");
            f.bodyBuf.putFloat64Bits(val);
        }
        f.bodyBuf.putNl();
        return r;
    }

    int emitConstNaN(Type t)
    {
        int r = f.freshReg();
        f.bodyBuf.putStr("    ");
        f.bodyBuf.putReg(r);
        if (isFloat32Type(t))
            f.bodyBuf.putStr(" = const.f32 f32:0x7fc00000\n");
        else
            f.bodyBuf.putStr(" = const.f64 f64:0x7ff8000000000000\n");
        return r;
    }

    int emitConstNull()
    {
        int r = f.freshReg();
        f.bodyBuf.putStr("    ");
        f.bodyBuf.putReg(r);
        f.bodyBuf.putStr(" = const.ptr null\n");
        return r;
    }

    int emitPtrOffset(int baseReg, long delta)
    {
        if (delta == 0)
            return baseReg;
        int r = f.freshReg();
        f.bodyBuf.putStr("    ");
        f.bodyBuf.putReg(r);
        f.bodyBuf.putStr(" = ptr_add.i64 ");
        f.bodyBuf.putReg(baseReg);
        f.bodyBuf.putStr(", ");
        f.bodyBuf.putInt(delta);
        f.bodyBuf.putNl();
        return r;
    }

    int emitPtrOffsetReg(int baseReg, int idxReg, long elemSize)
    {
        int offReg = idxReg;
        if (elemSize != 1)
        {
            int sr = f.freshReg();
            f.bodyBuf.putStr("    ");
            f.bodyBuf.putReg(sr);
            f.bodyBuf.putStr(" = mul.i64 ");
            f.bodyBuf.putReg(idxReg);
            f.bodyBuf.putStr(", ");
            f.bodyBuf.putInt(elemSize);
            f.bodyBuf.putNl();
            offReg = sr;
        }
        int r = f.freshReg();
        f.bodyBuf.putStr("    ");
        f.bodyBuf.putReg(r);
        f.bodyBuf.putStr(" = ptr_add.i64 ");
        f.bodyBuf.putReg(baseReg);
        f.bodyBuf.putStr(", ");
        f.bodyBuf.putReg(offReg);
        f.bodyBuf.putNl();
        return r;
    }

    void emitZeroMem(int addrReg, long sz, int al)
    {
        if (sz <= 0)
            return;
        if (al < 1) al = 1;
        f.bodyBuf.putStr("    memset ");
        f.bodyBuf.putReg(addrReg);
        f.bodyBuf.putStr(", 0, ");
        f.bodyBuf.putInt(sz);
        f.bodyBuf.putStr(", align ");
        f.bodyBuf.putInt(cast(long)al);
        f.bodyBuf.putNl();
    }

    void emitMemcpyConst(int dstReg, int srcReg, long sz, int al)
    {
        if (sz <= 0)
            return;
        if (al < 1) al = 1;
        f.bodyBuf.putStr("    memmove ");
        f.bodyBuf.putReg(dstReg);
        f.bodyBuf.putStr(", ");
        f.bodyBuf.putReg(srcReg);
        f.bodyBuf.putStr(", ");
        f.bodyBuf.putInt(sz);
        f.bodyBuf.putStr(", align ");
        f.bodyBuf.putInt(cast(long)al);
        f.bodyBuf.putNl();
    }

    int emitMakeSlice(int lenReg, int ptrReg)
    {
        int slot = emitAllocaBytes(16, 8);
        f.bodyBuf.putStr("    store.i64 ");
        f.bodyBuf.putReg(lenReg);
        f.bodyBuf.putStr(", ");
        f.bodyBuf.putReg(slot);
        f.bodyBuf.putStr(", align 8\n");
        int ps = emitPtrOffset(slot, 8);
        f.bodyBuf.putStr("    store.ptr ");
        f.bodyBuf.putReg(ptrReg);
        f.bodyBuf.putStr(", ");
        f.bodyBuf.putReg(ps);
        f.bodyBuf.putStr(", align 8\n");
        return slot;
    }

    int emitMakeDelegate(int ctxReg, int fnReg)
    {
        int slot = emitAllocaBytes(16, 8);
        f.bodyBuf.putStr("    store.ptr ");
        f.bodyBuf.putReg(ctxReg);
        f.bodyBuf.putStr(", ");
        f.bodyBuf.putReg(slot);
        f.bodyBuf.putStr(", align 8\n");
        int ps = emitPtrOffset(slot, 8);
        f.bodyBuf.putStr("    store.ptr ");
        f.bodyBuf.putReg(fnReg);
        f.bodyBuf.putStr(", ");
        f.bodyBuf.putReg(ps);
        f.bodyBuf.putStr(", align 8\n");
        return slot;
    }

    PirVal emitLoadFromAddr(int addrReg, Type t)
    {
        PirVal res;
        res.type = t;
        if (f.terminated || isVoidType(t))
        {
            res.reg = -1;
            res.isAddr = false;
            return res;
        }
        if (t && baseTypeOf(t).ty == TY.Tfunction)
        {
            // Dereferencing a function pointer (`(*fp)(...)`) yields the function address itself.
            res.reg = addrReg;
            res.isAddr = false;
            return res;
        }
        if (isAggValueType(t))
        {
            res.reg = addrReg;
            res.isAddr = true;
            return res;
        }
        const(char)* st = pirScalarType(t);
        int al = typeAlign(t);
        if (al < 1) al = 1;
        int r = f.freshReg();
        f.bodyBuf.putStr("    ");
        f.bodyBuf.putReg(r);
        f.bodyBuf.putStr(" = load.");
        f.bodyBuf.putStr(st);
        f.bodyBuf.putChar(' ');
        f.bodyBuf.putReg(addrReg);
        f.bodyBuf.putStr(", align ");
        f.bodyBuf.putInt(cast(long)al);
        f.bodyBuf.putNl();
        res.reg = r;
        res.isAddr = false;
        return res;
    }

    void emitStoreToAddr(int dstAddr, PirVal val, Type dstType)
    {
        if (f.terminated || isVoidType(dstType))
            return;
        if (isVaListType(dstType))
        {
            if (val.isAddr && val.reg > 0 && val.reg != dstAddr)
            {
                f.bodyBuf.putStr("    va_copy ");
                f.bodyBuf.putReg(dstAddr);
                f.bodyBuf.putStr(", ");
                f.bodyBuf.putReg(val.reg);
                f.bodyBuf.putNl();
            }
            return;
        }
        if (isAggValueType(dstType))
        {
            long sz = typeSize(dstType);
            int al = typeAlign(dstType);
            if (isSliceType(dstType) && val.type && isStaticArrayType(val.type))
            {
                auto tsa = baseTypeOf(val.type).isTypeSArray();
                long dim = tsa && tsa.dim ? cast(long)tsa.dim.toInteger() : 0;
                int lr = emitConstInt("i64", dim);
                f.bodyBuf.putStr("    store.i64 ");
                f.bodyBuf.putReg(lr);
                f.bodyBuf.putStr(", ");
                f.bodyBuf.putReg(dstAddr);
                f.bodyBuf.putStr(", align 8\n");
                int ps = emitPtrOffset(dstAddr, 8);
                f.bodyBuf.putStr("    store.ptr ");
                f.bodyBuf.putReg(val.reg);
                f.bodyBuf.putStr(", ");
                f.bodyBuf.putReg(ps);
                f.bodyBuf.putStr(", align 8\n");
                return;
            }
            if (isSliceType(dstType) && val.type && baseTypeOf(val.type).ty == TY.Tnull)
            {
                emitZeroMem(dstAddr, 16, 8);
                return;
            }
            if (isDelegateType(dstType) && val.type && baseTypeOf(val.type).ty == TY.Tnull)
            {
                emitZeroMem(dstAddr, 16, 8);
                return;
            }
            if (isStaticArrayType(dstType) && val.type && !isStaticArrayType(val.type))
            {
                // Broadcast scalar or copy slice into static array
                auto tsa = baseTypeOf(dstType).isTypeSArray();
                long dim = tsa && tsa.dim ? cast(long)tsa.dim.toInteger() : 0;
                Type et = tsa ? tsa.next : null;
                long esz = typeSize(et);
                if (isSliceType(val.type))
                {
                    int ps = emitPtrOffset(val.reg, 8);
                    int sp = f.freshReg();
                    f.bodyBuf.putStr("    ");
                    f.bodyBuf.putReg(sp);
                    f.bodyBuf.putStr(" = load.ptr ");
                    f.bodyBuf.putReg(ps);
                    f.bodyBuf.putStr(", align 8\n");
                    emitMemcpyConst(dstAddr, sp, sz, al);
                }
                else
                {
                    for (long i = 0; i < dim; i++)
                    {
                        int ep = emitPtrOffset(dstAddr, i * esz);
                        emitStoreToAddr(ep, val, et);
                    }
                }
                return;
            }
            if (val.isAddr && val.reg > 0)
            {
                emitMemcpyConst(dstAddr, val.reg, sz, al);
            }
            else
            {
                emitZeroMem(dstAddr, sz, al);
            }
            return;
        }
        int cr = emitCoerce(val, dstType);
        const(char)* st = pirScalarType(dstType);
        int al = typeAlign(dstType);
        if (al < 1) al = 1;
        f.bodyBuf.putStr("    store.");
        f.bodyBuf.putStr(st);
        f.bodyBuf.putChar(' ');
        f.bodyBuf.putReg(cr);
        f.bodyBuf.putStr(", ");
        f.bodyBuf.putReg(dstAddr);
        f.bodyBuf.putStr(", align ");
        f.bodyBuf.putInt(cast(long)al);
        f.bodyBuf.putNl();
    }

    int emitCoerce(PirVal val, Type dstType)
    {
        if (isVoidType(dstType))
            return val.reg;
        if (val.reg <= 0)
        {
            if (isPointerLikeType(dstType) || isAggValueType(dstType))
                return emitConstNull();
            if (isFloatType(dstType))
                return emitConstFloat(dstType, 0.0);
            return emitConstInt(pirScalarType(dstType), 0);
        }
        Type srcType = val.type;
        if (!srcType)
            return val.reg;

        // Static array -> slice coercion (returns slice addr)
        if (isSliceType(dstType) && isStaticArrayType(srcType))
        {
            auto tsa = baseTypeOf(srcType).isTypeSArray();
            long dim = tsa && tsa.dim ? cast(long)tsa.dim.toInteger() : 0;
            int lr = emitConstInt("i64", dim);
            return emitMakeSlice(lr, val.reg);
        }
        if (isSliceType(dstType) && baseTypeOf(srcType).ty == TY.Tnull)
        {
            int slot = emitAllocaBytes(16, 8);
            emitZeroMem(slot, 16, 8);
            return slot;
        }
        if (isDelegateType(dstType) && baseTypeOf(srcType).ty == TY.Tnull)
        {
            int slot = emitAllocaBytes(16, 8);
            emitZeroMem(slot, 16, 8);
            return slot;
        }
        if (isVaListType(dstType))
        {
            if (val.isAddr)
                return val.reg;
            int r = f.freshReg();
            f.entryBuf.putStr("    "); f.entryBuf.putReg(r); f.entryBuf.putStr(" = alloca va_list, align 8\n");
            return r;
        }
        if (isAggValueType(dstType))
        {
            if (val.isAddr)
                return val.reg;
            int slot = emitAllocaBytes(typeSize(dstType), typeAlign(dstType));
            emitZeroMem(slot, typeSize(dstType), typeAlign(dstType));
            return slot;
        }

        // Convert to bool: check != 0 / != null / slice.ptr != null / delegate.funcptr != null
        if (isBoolType(dstType))
        {
            if (isBoolType(srcType))
                return val.reg;
            if (isSliceType(srcType) && val.isAddr)
            {
                int ps = emitPtrOffset(val.reg, 8);
                int pr = f.freshReg();
                f.bodyBuf.putStr("    ");
                f.bodyBuf.putReg(pr);
                f.bodyBuf.putStr(" = load.ptr ");
                f.bodyBuf.putReg(ps);
                f.bodyBuf.putStr(", align 8\n");
                int r = f.freshReg();
                f.bodyBuf.putStr("    ");
                f.bodyBuf.putReg(r);
                f.bodyBuf.putStr(" = cmp_ne.ptr ");
                f.bodyBuf.putReg(pr);
                f.bodyBuf.putStr(", null\n");
                return r;
            }
            if (isDelegateType(srcType) && val.isAddr)
            {
                int ps = emitPtrOffset(val.reg, 8);
                int fp = f.freshReg();
                f.bodyBuf.putStr("    ");
                f.bodyBuf.putReg(fp);
                f.bodyBuf.putStr(" = load.ptr ");
                f.bodyBuf.putReg(ps);
                f.bodyBuf.putStr(", align 8\n");
                int r = f.freshReg();
                f.bodyBuf.putStr("    ");
                f.bodyBuf.putReg(r);
                f.bodyBuf.putStr(" = cmp_ne.ptr ");
                f.bodyBuf.putReg(fp);
                f.bodyBuf.putStr(", null\n");
                return r;
            }
            if (isPointerLikeType(srcType))
            {
                int r = f.freshReg();
                f.bodyBuf.putStr("    ");
                f.bodyBuf.putReg(r);
                f.bodyBuf.putStr(" = cmp_ne.ptr ");
                f.bodyBuf.putReg(val.reg);
                f.bodyBuf.putStr(", null\n");
                return r;
            }
            if (isFloatType(srcType))
            {
                int z = emitConstFloat(srcType, 0.0);
                int r = f.freshReg();
                f.bodyBuf.putStr("    ");
                f.bodyBuf.putReg(r);
                f.bodyBuf.putStr(" = fcmp_une.");
                f.bodyBuf.putStr(pirScalarType(srcType));
                f.bodyBuf.putChar(' ');
                f.bodyBuf.putReg(val.reg);
                f.bodyBuf.putStr(", ");
                f.bodyBuf.putReg(z);
                f.bodyBuf.putNl();
                return r;
            }
            int r = f.freshReg();
            f.bodyBuf.putStr("    ");
            f.bodyBuf.putReg(r);
            f.bodyBuf.putStr(" = cmp_ne.");
            f.bodyBuf.putStr(pirScalarType(srcType));
            f.bodyBuf.putChar(' ');
            f.bodyBuf.putReg(val.reg);
            f.bodyBuf.putStr(", 0\n");
            return r;
        }

        // Slice / StaticArray -> pointer coercion (extracts .ptr)
        if (isPointerLikeType(dstType) && isSliceType(srcType) && val.isAddr)
        {
            int ps = emitPtrOffset(val.reg, 8);
            int r = f.freshReg();
            f.bodyBuf.putStr("    ");
            f.bodyBuf.putReg(r);
            f.bodyBuf.putStr(" = load.ptr ");
            f.bodyBuf.putReg(ps);
            f.bodyBuf.putStr(", align 8\n");
            return r;
        }
        if (isPointerLikeType(dstType) && isStaticArrayType(srcType))
            return val.reg;

        const(char)* sst = pirScalarType(srcType);
        const(char)* dst = pirScalarType(dstType);
        if (strcmp(sst, dst) == 0)
            return val.reg;

        // Pointer <-> Integer
        if (isPointerLikeType(dstType) && isIntLikeType(srcType))
        {
            int r64 = val.reg;
            if (intBitWidth(srcType) < 64)
            {
                r64 = f.freshReg();
                f.bodyBuf.putStr("    ");
                f.bodyBuf.putReg(r64);
                f.bodyBuf.putStr(isSignedIntType(srcType) ? " = sext.i64 " : " = zext.i64 ");
                f.bodyBuf.putReg(val.reg);
                f.bodyBuf.putNl();
            }
            int r = f.freshReg();
            f.bodyBuf.putStr("    ");
            f.bodyBuf.putReg(r);
            f.bodyBuf.putStr(" = inttoptr.ptr ");
            f.bodyBuf.putReg(r64);
            f.bodyBuf.putNl();
            return r;
        }
        if (isIntLikeType(dstType) && isPointerLikeType(srcType))
        {
            int r64 = f.freshReg();
            f.bodyBuf.putStr("    ");
            f.bodyBuf.putReg(r64);
            f.bodyBuf.putStr(" = ptrtoint.i64 ");
            f.bodyBuf.putReg(val.reg);
            f.bodyBuf.putNl();
            if (intBitWidth(dstType) < 64)
            {
                int rt = f.freshReg();
                f.bodyBuf.putStr("    ");
                f.bodyBuf.putReg(rt);
                f.bodyBuf.putStr(" = trunc.");
                f.bodyBuf.putStr(dst);
                f.bodyBuf.putChar(' ');
                f.bodyBuf.putReg(r64);
                f.bodyBuf.putNl();
                return rt;
            }
            return r64;
        }

        // Float <-> Float
        if (isFloatType(dstType) && isFloatType(srcType))
        {
            int r = f.freshReg();
            f.bodyBuf.putStr("    ");
            f.bodyBuf.putReg(r);
            f.bodyBuf.putStr(isFloat32Type(dstType) ? " = fptrunc.f32 " : " = fpext.f64 ");
            f.bodyBuf.putReg(val.reg);
            f.bodyBuf.putNl();
            return r;
        }

        // Int -> Float
        if (isFloatType(dstType) && isIntLikeType(srcType))
        {
            int r = f.freshReg();
            f.bodyBuf.putStr("    ");
            f.bodyBuf.putReg(r);
            f.bodyBuf.putStr(isSignedIntType(srcType) ? " = sitofp." : " = uitofp.");
            f.bodyBuf.putStr(dst);
            f.bodyBuf.putChar(' ');
            f.bodyBuf.putReg(val.reg);
            f.bodyBuf.putNl();
            return r;
        }

        // Float -> Int
        if (isIntLikeType(dstType) && isFloatType(srcType))
        {
            int r = f.freshReg();
            f.bodyBuf.putStr("    ");
            f.bodyBuf.putReg(r);
            f.bodyBuf.putStr(isSignedIntType(dstType) ? " = fptosi." : " = fptoui.");
            f.bodyBuf.putStr(dst);
            f.bodyBuf.putChar(' ');
            f.bodyBuf.putReg(val.reg);
            f.bodyBuf.putNl();
            return r;
        }

        // Int <-> Int width change (native HIR icvt_s/icvt_u)
        if (isIntLikeType(dstType) && isIntLikeType(srcType))
        {
            int r = f.freshReg();
            f.bodyBuf.putStr("    ");
            f.bodyBuf.putReg(r);
            f.bodyBuf.putStr(isSignedIntType(srcType) ? " = icvt_s." : " = icvt_u.");
            f.bodyBuf.putStr(dst);
            f.bodyBuf.putChar(' ');
            f.bodyBuf.putReg(val.reg);
            f.bodyBuf.putNl();
            return r;
        }

        return val.reg;
    }

    // Emit a direct or indirect call, automatically upgrading to `invoke` if inside a `try` block!
    int emitCallOrInvoke(const(char)* calleeSym, int sigId, int fnPtrReg,
                         int* argRegs, size_t nArgs, const(char)* retPirTy)
    {
        return emitCallOrInvokeEx(calleeSym, sigId, fnPtrReg, argRegs, null, nArgs, retPirTy);
    }

    int emitCallOrInvokeEx(const(char)* calleeSym, int sigId, int fnPtrReg,
                           int* argRegs, const(char)** argAnns, size_t nArgs, const(char)* retPirTy)
    {
        bool isVoid = (strcmp(retPirTy, "void") == 0);
        bool useInvoke = (f.unwindDepth > 0);
        int resReg = -1;

        if (useInvoke)
        {
            int okLbl = f.freshLbl();
            int uidx = f.unwindDepth < 64 ? f.unwindDepth - 1 : 63;
            int ehLbl = f.unwindLbls[uidx];
            if (calleeSym !is null)
            {
                f.bodyBuf.putStr("    invoke ");
                f.bodyBuf.putPirSym(calleeSym);
                f.bodyBuf.putChar('(');
            }
            else
            {
                f.bodyBuf.putStr("    invoke_indirect @__sig_");
                f.bodyBuf.putInt(cast(long)sigId);
                f.bodyBuf.putStr(", ");
                f.bodyBuf.putReg(fnPtrReg);
                f.bodyBuf.putChar('(');
            }
            for (size_t i = 0; i < nArgs; i++)
            {
                if (i > 0) f.bodyBuf.putStr(", ");
                f.bodyBuf.putReg(argRegs[i]);
                if (argAnns !is null && argAnns[i] !is null)
                    f.bodyBuf.putStr(argAnns[i]);
            }
            f.bodyBuf.putStr("), then ");
            f.bodyBuf.putLbl(okLbl);
            if (!isVoid)
                f.bodyBuf.putStr("(ret)");
            f.bodyBuf.putStr(", unwind ");
            f.bodyBuf.putLbl(ehLbl);
            f.bodyBuf.putStr("(exn)\n");
            f.bodyBuf.putLbl(okLbl);
            if (isVoid)
            {
                f.bodyBuf.putStr(":\n");
            }
            else
            {
                resReg = f.freshReg();
                f.bodyBuf.putStr(" (");
                f.bodyBuf.putReg(resReg);
                f.bodyBuf.putStr(": ");
                f.bodyBuf.putStr(retPirTy);
                f.bodyBuf.putStr("):\n");
            }
            resetLocTracking();
            return resReg;
        }

        f.bodyBuf.putStr("    ");
        if (!isVoid)
        {
            resReg = f.freshReg();
            f.bodyBuf.putReg(resReg);
            f.bodyBuf.putStr(" = ");
        }
        if (calleeSym !is null)
        {
            f.bodyBuf.putStr("call ");
            f.bodyBuf.putPirSym(calleeSym);
            f.bodyBuf.putChar('(');
        }
        else
        {
            f.bodyBuf.putStr("call_indirect @__sig_");
            f.bodyBuf.putInt(cast(long)sigId);
            f.bodyBuf.putStr(", ");
            f.bodyBuf.putReg(fnPtrReg);
            f.bodyBuf.putChar('(');
        }
        for (size_t i = 0; i < nArgs; i++)
        {
            if (i > 0) f.bodyBuf.putStr(", ");
            f.bodyBuf.putReg(argRegs[i]);
            if (argAnns !is null && argAnns[i] !is null)
                f.bodyBuf.putStr(argAnns[i]);
        }
        f.bodyBuf.putStr(")\n");
        return resReg;
    }

    // ---------------------------------------------------------------------
    // Closure / Outer Variable Address Lookup
    // ---------------------------------------------------------------------

    int emitVarAddr(VarDeclaration vd)
    {
        if (!vd || vd.ident is Id.ctfe)
            return emitConstNull();
        if (vd.isDataseg())
        {
            enqueueGlobalVar(vd);
            char* m = mangleVar(vd);
            int r = f.freshReg();
            f.bodyBuf.putStr("    ");
            f.bodyBuf.putReg(r);
            f.bodyBuf.putStr(" = addr ");
            f.bodyBuf.putPirSym(m);
            f.bodyBuf.putNl();
            free(m);
            return r;
        }
        if (f.fd && vd is f.fd.vthis && f.thisReg > 0)
        {
            // Return pointer to a slot containing `this` if needed
            LocalBinding* lb = f.findLocal(vd);
            if (lb)
            {
                if (lb.closureOff >= 0 && f.closureReg > 0)
                    return emitPtrOffset(f.closureReg, lb.closureOff);
                return lb.slotReg;
            }
            int sl = emitAllocaScalar(Type.tvoidptr);
            f.bodyBuf.putStr("    store.ptr ");
            f.bodyBuf.putReg(f.thisReg);
            f.bodyBuf.putStr(", ");
            f.bodyBuf.putReg(sl);
            f.bodyBuf.putStr(", align 8\n");
            f.bindLocal(vd, sl, -1, false);
            return sl;
        }
        LocalBinding* lb = f.findLocal(vd);
        if (lb)
        {
            int addr = (lb.closureOff >= 0 && f.closureReg > 0)
                       ? emitPtrOffset(f.closureReg, lb.closureOff)
                       : lb.slotReg;
            if (lb.isRef)
            {
                int deref = f.freshReg();
                f.bodyBuf.putStr("    ");
                f.bodyBuf.putReg(deref);
                f.bodyBuf.putStr(" = load.ptr ");
                f.bodyBuf.putReg(addr);
                f.bodyBuf.putStr(", align 8\n");
                return deref;
            }
            return addr;
        }
        // Walk enclosing nested function / nested aggregate closure chain via `%this`!
        Dsymbol parentSym = f.fd ? f.fd.toParent2() : null;
        int framePtr = f.thisReg;
        int guard = 0;
        while (parentSym !is null && framePtr > 0 && guard < 16)
        {
            guard += 1;
            if (auto pfd = parentSym.isFuncDeclaration())
            {
                if (!funcNeedsFrame(pfd))
                {
                    parentSym = pfd.toParent2();
                    continue;
                }
                ClosureLayout* cl = getClosureLayout(pfd);
                long off = cl.findVar(vd);
                if (off >= 0)
                {
                    int addr = emitPtrOffset(framePtr, off);
                    if (vd.isRef() || vd.isOut())
                    {
                        int deref = f.freshReg();
                        f.bodyBuf.putStr("    ");
                        f.bodyBuf.putReg(deref);
                        f.bodyBuf.putStr(" = load.ptr ");
                        f.bodyBuf.putReg(addr);
                        f.bodyBuf.putStr(", align 8\n");
                        return deref;
                    }
                    return addr;
                }
                if (cl.parentLinkOff >= 0)
                {
                    int nextSlot = emitPtrOffset(framePtr, cl.parentLinkOff);
                    int nextPtr = f.freshReg();
                    f.bodyBuf.putStr("    ");
                    f.bodyBuf.putReg(nextPtr);
                    f.bodyBuf.putStr(" = load.ptr ");
                    f.bodyBuf.putReg(nextSlot);
                    f.bodyBuf.putStr(", align 8\n");
                    framePtr = nextPtr;
                    parentSym = pfd.toParent2();
                    continue;
                }
                break;
            }
            if (auto ad = parentSym.isAggregateDeclaration())
            {
                if (ad.vthis !is null)
                {
                    int vthisSlot = emitPtrOffset(framePtr, cast(long)ad.vthis.offset);
                    int nextPtr = f.freshReg();
                    f.bodyBuf.putStr("    ");
                    f.bodyBuf.putReg(nextPtr);
                    f.bodyBuf.putStr(" = load.ptr ");
                    f.bodyBuf.putReg(vthisSlot);
                    f.bodyBuf.putStr(", align 8\n");
                    framePtr = nextPtr;
                    parentSym = ad.toParent2();
                    continue;
                }
                break;
            }
            break;
        }
        // Fallback: lazily allocate local slot
        int sl = isAggValueType(vd.type)
                 ? emitAllocaBytes(typeSize(vd.type), typeAlign(vd.type))
                 : emitAllocaScalar(vd.type);
        f.bindLocal(vd, sl, -1, false);
        return sl;
    }

    int emitContextForParent(Dsymbol targetParent)
    {
        if (!targetParent)
            return emitConstNull();
        if (targetParent is f.fd)
        {
            if (f.closureReg > 0)
                return f.closureReg;
            if (f.thisReg > 0)
                return f.thisReg;
            return emitConstNull();
        }
        // Walk up parent closure / aggregate vthis links to reach `targetParent`
        Dsymbol cur = f.fd ? f.fd.toParent2() : null;
        int ptrReg = f.thisReg;
        int guard = 0;
        while (cur !is null && ptrReg > 0 && guard < 16)
        {
            guard += 1;
            if (cur is targetParent)
                return ptrReg;
            if (auto cfd = cur.isFuncDeclaration())
            {
                if (!funcNeedsFrame(cfd))
                {
                    cur = cfd.toParent2();
                    continue;
                }
                ClosureLayout* cl = getClosureLayout(cfd);
                if (cl.parentLinkOff < 0)
                    break;
                int nextSlot = emitPtrOffset(ptrReg, cl.parentLinkOff);
                int np = f.freshReg();
                f.bodyBuf.putStr("    ");
                f.bodyBuf.putReg(np);
                f.bodyBuf.putStr(" = load.ptr ");
                f.bodyBuf.putReg(nextSlot);
                f.bodyBuf.putStr(", align 8\n");
                ptrReg = np;
                cur = cfd.toParent2();
                continue;
            }
            if (auto ad = cur.isAggregateDeclaration())
            {
                if (ad.vthis !is null)
                {
                    int vthisSlot = emitPtrOffset(ptrReg, cast(long)ad.vthis.offset);
                    int np = f.freshReg();
                    f.bodyBuf.putStr("    ");
                    f.bodyBuf.putReg(np);
                    f.bodyBuf.putStr(" = load.ptr ");
                    f.bodyBuf.putReg(vthisSlot);
                    f.bodyBuf.putStr(", align 8\n");
                    ptrReg = np;
                    cur = ad.toParent2();
                    continue;
                }
                break;
            }
            break;
        }
        return f.thisReg > 0 ? f.thisReg : emitConstNull();
    }

    int emitContextForNested(FuncDeclaration nestedFd)
    {
        if (!nestedFd)
            return emitConstNull();
        return emitContextForParent(nestedFd.toParent2());
    }

    // ---------------------------------------------------------------------
    // Default Struct Initializer Helper
    // ---------------------------------------------------------------------

    bool typeHasNonZeroInit(Type t)
    {
        if (!t)
            return false;
        if (auto te = t.isTypeEnum())
        {
            if (te.sym && te.sym.defaultval)
            {
                if (te.sym.defaultval.isIntegerExp())
                    return te.sym.defaultval.toInteger() != 0;
                return true;
            }
        }
        Type bt = baseTypeOf(t);
        if (!bt)
            return false;
        if (isFloatType(bt) || isComplexType(bt))
            return true;
        if (bt.ty == TY.Tchar || bt.ty == TY.Twchar || bt.ty == TY.Tdchar)
            return true;
        if (auto ts = bt.isTypeStruct())
        {
            if (ts.sym && (!ts.sym.zeroInit || ts.sym.isNested()))
                return true;
            return false;
        }
        if (auto tsa = bt.isTypeSArray())
            return typeHasNonZeroInit(tsa.next);
        return false;
    }

    void emitDefaultInitToAddr(int dstAddr, Type t)
    {
        if (!t || isVoidType(t))
            return;
        long sz = typeSize(t);
        int al = typeAlign(t);
        if (isStructType(t))
        {
            emitZeroMem(dstAddr, sz, al);
            auto ts = baseTypeOf(t).isTypeStruct();
            if (ts && ts.sym)
            {
                if (!ts.sym.zeroInit)
                {
                    // First apply explicit field initializers (handles unions with explicit init cleanly)
                    for (size_t i = 0; i < ts.sym.fields.length; i++)
                    {
                        VarDeclaration fld = ts.sym.fields[i];
                        if (!fld || !fld._init || fld._init.isVoidInitializer())
                            continue;
                        int faddr = emitPtrOffset(dstAddr, cast(long)fld.offset);
                        emitInitializerToAddr(faddr, fld._init, fld.type);
                    }
                    // Then apply non-zero type defaults for first sized member at each offset without explicit init
                    long lastOff = -1;
                    for (size_t i = 0; i < ts.sym.fields.length; i++)
                    {
                        VarDeclaration fld = ts.sym.fields[i];
                        if (!fld || typeSize(fld.type) == 0)
                            continue;
                        bool sameOff = (fld.overlapped && cast(long)fld.offset == lastOff);
                        lastOff = cast(long)fld.offset;
                        if (sameOff || fld._init !is null)
                            continue;
                        bool siblingHasInit = false;
                        if (fld.overlapped)
                        {
                            for (size_t j = 0; j < ts.sym.fields.length; j++)
                            {
                                VarDeclaration other = ts.sym.fields[j];
                                if (other && other.offset == fld.offset && other._init && !other._init.isVoidInitializer())
                                {
                                    siblingHasInit = true;
                                    break;
                                }
                            }
                        }
                        if (!siblingHasInit && typeHasNonZeroInit(fld.type))
                        {
                            int faddr = emitPtrOffset(dstAddr, cast(long)fld.offset);
                            emitDefaultInitToAddr(faddr, fld.type);
                        }
                    }
                }
                if (f.fd !is null && ts.sym.isNested() && ts.sym.vthis !is null)
                {
                    int ctxReg = emitContextForParent(ts.sym.toParent2());
                    int vaddr = emitPtrOffset(dstAddr, cast(long)ts.sym.vthis.offset);
                    f.bodyBuf.putStr("    store.ptr "); f.bodyBuf.putReg(ctxReg);
                    f.bodyBuf.putStr(", "); f.bodyBuf.putReg(vaddr); f.bodyBuf.putStr(", align 8\n");
                }
            }
            return;
        }
        if (isStaticArrayType(t))
        {
            emitZeroMem(dstAddr, sz, al);
            auto tsa = baseTypeOf(t).isTypeSArray();
            if (tsa && tsa.dim && tsa.next && typeHasNonZeroInit(tsa.next))
            {
                long dim = cast(long)tsa.dim.toInteger();
                long esz = typeSize(tsa.next);
                if (esz < 1) esz = 1;
                if (dim <= 16)
                {
                    for (long i = 0; i < dim; i++)
                    {
                        int ea = emitPtrOffset(dstAddr, i * esz);
                        emitDefaultInitToAddr(ea, tsa.next);
                    }
                }
                else
                {
                    int idxSlot = emitAllocaScalar(Type.tsize_t);
                    int z = emitConstInt("i64", 0);
                    f.bodyBuf.putStr("    store.i64 "); f.bodyBuf.putReg(z); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(idxSlot); f.bodyBuf.putStr(", align 8\n");
                    int lHead = f.freshLbl();
                    int lBody = f.freshLbl();
                    int lEnd = f.freshLbl();
                    f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lHead); f.bodyBuf.putNl();
                    f.bodyBuf.putLbl(lHead); f.bodyBuf.putStr(":\n");
                    int iv = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(iv); f.bodyBuf.putStr(" = load.i64 "); f.bodyBuf.putReg(idxSlot); f.bodyBuf.putStr(", align 8\n");
                    int dreg = emitConstInt("i64", dim);
                    int cond = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(cond); f.bodyBuf.putStr(" = cmp_lt_s.i64 "); f.bodyBuf.putReg(iv); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(dreg); f.bodyBuf.putNl();
                    f.bodyBuf.putStr("    br "); f.bodyBuf.putReg(cond); f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lBody); f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lEnd); f.bodyBuf.putNl();
                    f.bodyBuf.putLbl(lBody); f.bodyBuf.putStr(":\n");
                    int ea = emitPtrOffsetReg(dstAddr, iv, esz);
                    emitDefaultInitToAddr(ea, tsa.next);
                    int niv = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(niv); f.bodyBuf.putStr(" = add.i64 "); f.bodyBuf.putReg(iv); f.bodyBuf.putStr(", 1\n");
                    f.bodyBuf.putStr("    store.i64 "); f.bodyBuf.putReg(niv); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(idxSlot); f.bodyBuf.putStr(", align 8\n");
                    f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lHead); f.bodyBuf.putNl();
                    f.bodyBuf.putLbl(lEnd); f.bodyBuf.putStr(":\n");
                }
            }
            return;
        }
        if (auto te = t.isTypeEnum())
        {
            if (te.sym && te.sym.defaultval)
            {
                PirVal dv = emitExpr(te.sym.defaultval);
                emitStoreToAddr(dstAddr, dv, t);
                return;
            }
        }
        if (isComplexType(t))
        {
            Type ft = (baseTypeOf(t).ty == TY.Tcomplex32) ? Type.tfloat32 : Type.tfloat64;
            long fsz = (baseTypeOf(t).ty == TY.Tcomplex32) ? 4 : 8;
            PirVal nv;
            nv.reg = emitConstNaN(ft);
            nv.type = ft;
            nv.isAddr = false;
            emitStoreToAddr(dstAddr, nv, ft);
            emitStoreToAddr(emitPtrOffset(dstAddr, fsz), nv, ft);
            return;
        }
        if (isAggValueType(t))
        {
            emitZeroMem(dstAddr, sz, al);
            return;
        }
        if (isFloatType(t))
        {
            PirVal zv;
            zv.reg = emitConstNaN(t);
            zv.type = t;
            zv.isAddr = false;
            emitStoreToAddr(dstAddr, zv, t);
            return;
        }
        if (isPointerLikeType(t))
        {
            PirVal zv;
            zv.reg = emitConstNull();
            zv.type = t;
            zv.isAddr = false;
            emitStoreToAddr(dstAddr, zv, t);
            return;
        }
        Type bt = baseTypeOf(t);
        long defInt = 0;
        if (bt)
        {
            if (bt.ty == TY.Tchar) defInt = 0xFFL;
            else if (bt.ty == TY.Twchar) defInt = 0xFFFFL;
            else if (bt.ty == TY.Tdchar) defInt = 0xFFFFL;
        }
        PirVal zv;
        zv.reg = emitConstInt(pirScalarType(t), defInt);
        zv.type = t;
        zv.isAddr = false;
        emitStoreToAddr(dstAddr, zv, t);
    }

    void emitInitializerToAddr(int dstAddr, Initializer init, Type dstType)
    {
        if (!init || init.isVoidInitializer())
            return;
        if (auto ei = init.isExpInitializer())
        {
            if (ei.exp)
            {
                // Avoid double-copy for `ConstructExp` / `BlitExp` when `ei.exp` is already an assignment to `dstAddr`
                if (ei.exp.op == EXP.construct || ei.exp.op == EXP.blit)
                {
                    AssignExp ae = cast(AssignExp)ei.exp;
                    if (ae && ae.e1 && ae.e1.isVarExp())
                    {
                        emitExpr(ei.exp);
                        return;
                    }
                }
                PirVal v = emitExpr(ei.exp);
                emitStoreToAddr(dstAddr, v, dstType);
            }
            return;
        }
        if (auto ai = init.isArrayInitializer())
        {
            if (isAArrayType(dstType))
            {
                Expression ie = init.initializerToExpression(dstType);
                if (ie)
                {
                    PirVal v = emitExpr(ie);
                    emitStoreToAddr(dstAddr, v, dstType);
                }
                return;
            }
            Type et = elemTypeOf(dstType);
            long esz = typeSize(et);
            if (esz < 1) esz = 1;
            int elemBase = dstAddr;
            if (isSliceType(dstType) || isPointerLikeType(dstType))
            {
                size_t dim = ai.dim;
                if (dim == 0)
                {
                    size_t idx0 = 0;
                    for (size_t i = 0; i < ai.value.length; i++)
                    {
                        if (i < ai.index.length && ai.index[i] !is null)
                            idx0 = cast(size_t)ai.index[i].toInteger();
                        idx0 += 1;
                        if (idx0 > dim) dim = idx0;
                    }
                }
                int lenReg = emitConstInt("i64", cast(long)dim);
                int ptrReg = -1;
                if (dim > 0)
                {
                    ensureRt("_d_allocmemory", ".proc extern @_d_allocmemory (%sz: i64) : ptr, cc \"c\"");
                    int[1] aargs;
                    aargs[0] = emitConstInt("i64", cast(long)dim * esz);
                    ptrReg = emitCallOrInvoke("_d_allocmemory", 0, -1, aargs.ptr, 1, "ptr");
                }
                else
                {
                    ptrReg = emitConstNull();
                }
                if (isSliceType(dstType))
                {
                    f.bodyBuf.putStr("    store.i64 "); f.bodyBuf.putReg(lenReg);
                    f.bodyBuf.putStr(", "); f.bodyBuf.putReg(dstAddr); f.bodyBuf.putStr(", align 8\n");
                    int pslot = emitPtrOffset(dstAddr, 8);
                    f.bodyBuf.putStr("    store.ptr "); f.bodyBuf.putReg(ptrReg);
                    f.bodyBuf.putStr(", "); f.bodyBuf.putReg(pslot); f.bodyBuf.putStr(", align 8\n");
                }
                else
                {
                    f.bodyBuf.putStr("    store.ptr "); f.bodyBuf.putReg(ptrReg);
                    f.bodyBuf.putStr(", "); f.bodyBuf.putReg(dstAddr); f.bodyBuf.putStr(", align 8\n");
                }
                elemBase = ptrReg;
            }
            else
            {
                long sz = typeSize(dstType);
                int al = typeAlign(dstType);
                emitZeroMem(dstAddr, sz, al);
            }
            size_t idx = 0;
            for (size_t i = 0; i < ai.value.length; i++)
            {
                if (i < ai.index.length && ai.index[i] !is null)
                    idx = cast(size_t)ai.index[i].toInteger();
                Initializer vi = ai.value[i];
                if (vi)
                {
                    int ep = emitPtrOffset(elemBase, cast(long)idx * esz);
                    emitInitializerToAddr(ep, vi, et);
                }
                idx += 1;
            }
            return;
        }
        if (auto si = init.isStructInitializer())
        {
            emitDefaultInitToAddr(dstAddr, dstType);
            Type bt = baseTypeOf(dstType);
            StructDeclaration sd = bt ? (bt.isTypeStruct() ? bt.isTypeStruct().sym : null) : null;
            for (size_t i = 0; i < si.field.length; i++)
            {
                Identifier fid = si.field[i];
                Initializer vi = i < si.value.length ? si.value[i] : null;
                if (sd && vi)
                {
                    VarDeclaration fv = null;
                    if (fid)
                    {
                        for (size_t fi = 0; fi < sd.fields.length; fi++)
                        {
                            if (sd.fields[fi].ident is fid)
                            {
                                fv = sd.fields[fi];
                                break;
                            }
                        }
                    }
                    else if (i < sd.fields.length)
                    {
                        fv = sd.fields[i];
                    }
                    if (fv)
                    {
                        int fp = emitPtrOffset(dstAddr, cast(long)fv.offset);
                        emitInitializerToAddr(fp, vi, fv.type);
                    }
                }
            }
            return;
        }
        // Fallback: convert initializer to expression
        Expression ie = init.initializerToExpression(dstType);
        if (ie)
        {
            PirVal v = emitExpr(ie);
            emitStoreToAddr(dstAddr, v, dstType);
        }
    }

    void emitBoundsFail(Loc loc)
    {
        ensureRt("_d_arraybounds", ".proc extern @_d_arraybounds (%file: byval(@__d_slice), %line: i32 zeroext) : void, cc \"c\", noreturn");
        const(char)* fn = loc.filename ? loc.filename : "<unknown>";
        size_t fnLen = strlen(fn);
        int fid = mod.internCString(fn);
        int fr = f.freshReg();
        f.bodyBuf.putStr("    "); f.bodyBuf.putReg(fr);
        f.bodyBuf.putStr(" = addr @__d_str_"); f.bodyBuf.putInt(cast(long)fid); f.bodyBuf.putNl();
        int fslice = emitMakeSlice(emitConstInt("i64", cast(long)fnLen), fr);
        int[2] bargs;
        bargs[0] = fslice;
        bargs[1] = emitConstInt("i32", cast(long)loc.linnum);
        emitCallOrInvoke("_d_arraybounds", 0, -1, bargs.ptr, 2, "void");
        f.bodyBuf.putStr("    unreachable\n");
    }

    // ---------------------------------------------------------------------
    // LValue Emission
    // ---------------------------------------------------------------------

    int emitLValue(Expression e)
    {
        if (!e)
            return emitConstNull();

        if (auto ve = e.isVarExp())
        {
            if (auto vd = ve.var ? ve.var.isVarDeclaration() : null)
                return emitVarAddr(vd);
            if (auto fd = ve.var ? ve.var.isFuncDeclaration() : null)
            {
                enqueueFunc(fd);
                char* m = mangleFunc(fd);
                int r = f.freshReg();
                f.bodyBuf.putStr("    ");
                f.bodyBuf.putReg(r);
                f.bodyBuf.putStr(" = addr ");
                f.bodyBuf.putPirSym(m);
                f.bodyBuf.putNl();
                free(m);
                return r;
            }
            if (auto sd = ve.var ? ve.var.isSymbolDeclaration() : null)
            {
                if (auto cd = sd.dsym ? sd.dsym.isClassDeclaration() : null)
                {
                    enqueueClass(cd);
                    char* cn = mangleClass(cd);
                    int pr = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(pr);
                    f.bodyBuf.putStr(" = addr @__d_init_"); f.bodyBuf.putStr(cn); f.bodyBuf.putNl();
                    free(cn);
                    return pr;
                }
                if (auto st = sd.dsym ? sd.dsym.isStructDeclaration() : null)
                {
                    long sz = cast(long)st.structsize;
                    if (sz < 1) sz = 1;
                    int al = typeAlign(st.type);
                    if (al < 1) al = 1;
                    int sl = emitAllocaBytes(sz, al);
                    emitDefaultInitToAddr(sl, st.type);
                    return sl;
                }
            }
        }
        if (auto dte = e.isDotTypeExp())
        {
            return emitLValue(dte.e1);
        }
        if (auto dve = e.isDotVarExp())
        {
            VarDeclaration vd = dve.var ? dve.var.isVarDeclaration() : null;
            if (vd && vd.isDataseg())
                return emitVarAddr(vd);
            int baseAddr = 0;
            if (isClassType(dve.e1.type) || isPointerLikeType(dve.e1.type))
            {
                PirVal bv = emitExpr(dve.e1);
                if (f.terminated) return 0;
                baseAddr = bv.reg;
            }
            else
            {
                baseAddr = emitLValue(dve.e1);
                if (f.terminated) return 0;
            }
            long off = vd ? cast(long)vd.offset : 0;
            return emitPtrOffset(baseAddr, off);
        }
        if (auto pe = e.isPtrExp())
        {
            PirVal pv = emitExpr(pe.e1);
            if (f.terminated) return 0;
            return emitCoerce(pv, Type.tvoidptr);
        }
        if (auto ie = e.isIndexExp())
        {
            Type bt = baseTypeOf(ie.e1.type);
            int basePtr = 0;
            int baseLen = -1;
            bool checkBounds = (global.params.useArrayBounds == CHECKENABLE.on) &&
                               (isStaticArrayType(bt) || isSliceType(bt)) &&
                               !ie.indexIsInBounds;

            if (isStaticArrayType(bt))
            {
                basePtr = emitLValue(ie.e1);
                if (f.terminated) return 0;
                auto tsa = bt.isTypeSArray();
                long dim = tsa && tsa.dim ? cast(long)tsa.dim.toInteger() : 0;
                baseLen = emitConstInt("i64", dim);
            }
            else if (isSliceType(bt))
            {
                PirVal sv = emitExpr(ie.e1);
                if (f.terminated) return 0;
                if (ie.lengthVar || checkBounds)
                {
                    baseLen = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(baseLen);
                    f.bodyBuf.putStr(" = load.i64 "); f.bodyBuf.putReg(sv.reg); f.bodyBuf.putStr(", align 8\n");
                }
                int ps = emitPtrOffset(sv.reg, 8);
                basePtr = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(basePtr);
                f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(ps); f.bodyBuf.putStr(", align 8\n");
            }
            else
            {
                PirVal pv = emitExpr(ie.e1);
                if (f.terminated) return 0;
                basePtr = emitCoerce(pv, Type.tvoidptr);
            }

            if (ie.lengthVar && baseLen > 0)
            {
                int lslot = emitAllocaScalar(Type.tsize_t);
                f.bodyBuf.putStr("    store.i64 "); f.bodyBuf.putReg(baseLen);
                f.bodyBuf.putStr(", "); f.bodyBuf.putReg(lslot); f.bodyBuf.putStr(", align 8\n");
                f.bindLocal(ie.lengthVar, lslot, -1, false);
            }

            PirVal idxV = emitExpr(ie.e2);
            if (f.terminated) return 0;
            int idx64 = emitCoerce(idxV, Type.tint64);
            if (checkBounds && baseLen > 0)
            {
                int inb = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(inb);
                f.bodyBuf.putStr(" = cmp_lt_u.i64 "); f.bodyBuf.putReg(idx64);
                f.bodyBuf.putStr(", "); f.bodyBuf.putReg(baseLen); f.bodyBuf.putNl();
                int lOk = f.freshLbl();
                int lFail = f.freshLbl();
                f.bodyBuf.putStr("    br "); f.bodyBuf.putReg(inb);
                f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lOk);
                f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lFail); f.bodyBuf.putNl();
                f.bodyBuf.putLbl(lFail); f.bodyBuf.putStr(":\n");
                emitBoundsFail(ie.loc);
                f.bodyBuf.putLbl(lOk); f.bodyBuf.putStr(":\n");
            }
            long esz = typeSize(ie.type);
            if (esz < 1) esz = 1;
            return emitPtrOffsetReg(basePtr, idx64, esz);
        }
        if (auto ce = e.isCommaExp())
        {
            emitExpr(ce.e1);
            if (f.terminated) return 0;
            return emitLValue(ce.e2);
        }
        if (auto cond = e.isCondExp())
        {
            PirVal cv = emitExpr(cond.econd);
            if (f.terminated) return 0;
            int cb = emitCoerce(cv, Type.tbool);
            int resSlot = emitAllocaScalar(Type.tvoidptr);
            int lT = f.freshLbl();
            int lF = f.freshLbl();
            int lEnd = f.freshLbl();
            f.bodyBuf.putStr("    br ");
            f.bodyBuf.putReg(cb);
            f.bodyBuf.putStr(", ");
            f.bodyBuf.putLbl(lT);
            f.bodyBuf.putStr(", ");
            f.bodyBuf.putLbl(lF);
            f.bodyBuf.putNl();
            f.bodyBuf.putLbl(lT); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            int a1 = emitLValue(cond.e1);
            bool tTerm = f.terminated;
            if (!tTerm)
            {
                f.bodyBuf.putStr("    store.ptr "); f.bodyBuf.putReg(a1); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(resSlot); f.bodyBuf.putStr(", align 8\n");
                f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lEnd); f.bodyBuf.putNl();
            }
            f.bodyBuf.putLbl(lF); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            int a2 = emitLValue(cond.e2);
            bool fTerm = f.terminated;
            if (!fTerm)
            {
                f.bodyBuf.putStr("    store.ptr "); f.bodyBuf.putReg(a2); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(resSlot); f.bodyBuf.putStr(", align 8\n");
                f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lEnd); f.bodyBuf.putNl();
            }
            if (tTerm && fTerm)
            {
                f.terminated = true;
                return 0;
            }
            f.bodyBuf.putLbl(lEnd); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            int r = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r); f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(resSlot); f.bodyBuf.putStr(", align 8\n");
            return r;
        }
        ThisExp te_ = e.isThisExp();
        if (!te_) te_ = e.isSuperExp();
        if (auto te = te_)
        {
            if (te.var && f.fd && te.var !is f.fd.vthis)
            {
                if (auto vd = te.var.isVarDeclaration())
                    return emitVarAddr(vd);
            }
            if (isStructType(e.type) && f.thisReg > 0)
                return f.thisReg;
            if (te.var)
            {
                if (auto vd = te.var.isVarDeclaration())
                    return emitVarAddr(vd);
            }
            if (f.thisReg > 0)
            {
                int sl = emitAllocaScalar(Type.tvoidptr);
                f.bodyBuf.putStr("    store.ptr "); f.bodyBuf.putReg(f.thisReg); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(sl); f.bodyBuf.putStr(", align 8\n");
                return sl;
            }
        }
        if (auto ce = e.isCastExp())
        {
            if (isAggValueType(ce.to) || isStaticArrayType(ce.to))
                return emitLValue(ce.e1);
            // Cast of lvalue (e.g. `cast(void*)x`)
            PirVal v = emitExpr(e);
            if (v.isAddr)
                return v.reg;
            int sl = emitAllocaScalar(e.type);
            emitStoreToAddr(sl, v, e.type);
            return sl;
        }
        if (auto cal = e.isCallExp())
        {
            // Ref-returning function call used as lvalue!
            PirVal v = emitCallExp(cal, true);
            if (v.isAddr)
                return v.reg;
            int sl = isAggValueType(e.type)
                     ? emitAllocaBytes(typeSize(e.type), typeAlign(e.type))
                     : emitAllocaScalar(e.type);
            emitStoreToAddr(sl, v, e.type);
            return sl;
        }

        // Materialize rvalue into a temporary stack slot
        PirVal v = emitExpr(e);
        if (f.terminated) return 0;
        if (v.isAddr && v.reg > 0)
            return v.reg;
        int sl = isAggValueType(e.type)
                 ? emitAllocaBytes(typeSize(e.type), typeAlign(e.type))
                 : emitAllocaScalar(e.type);
        emitStoreToAddr(sl, v, e.type);
        return sl;
    }

    // ---------------------------------------------------------------------
    // Expression Lowering
    // ---------------------------------------------------------------------

    PirVal emitExpr(Expression e)
    {
        PirVal res;
        res.reg = -1;
        res.type = e ? e.type : null;
        res.isAddr = false;
        if (!e)
            return res;

        // Literals
        if (auto ie = e.isIntegerExp())
        {
            const(char)* st = pirScalarType(e.type);
            if (strcmp(st, "void") == 0) st = "i64";
            long iv = cast(long)ie.getInteger();
            if (isPointerLikeType(e.type))
            {
                if (iv == 0)
                {
                    res.reg = emitConstNull();
                }
                else
                {
                    int r = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r); f.bodyBuf.putStr(" = inttoptr.ptr ");
                    f.bodyBuf.putInt(iv); f.bodyBuf.putStr(": i64\n");
                    res.reg = r;
                }
                return res;
            }
            if (isFloatType(e.type))
            {
                res.reg = emitConstFloat(e.type, cast(double)iv);
                return res;
            }
            res.reg = emitConstInt(st, iv);
            return res;
        }
        if (auto re = e.isRealExp())
        {
            res.reg = emitConstFloat(e.type, cast(double)re.value);
            return res;
        }
        if (auto ne = e.isNullExp())
        {
            if (isSliceType(e.type) || isDelegateType(e.type))
            {
                int slot = emitAllocaBytes(16, 8);
                emitZeroMem(slot, 16, 8);
                res.reg = slot;
                res.isAddr = true;
                return res;
            }
            res.reg = emitConstNull();
            return res;
        }
        if (auto se = e.isStringExp())
        {
            const(ubyte)[] raw = se.peekData();
            int sid = mod.internString(raw.ptr, se.len, cast(int)se.sz);
            int pr = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(pr);
            f.bodyBuf.putStr(" = addr @__d_str_"); f.bodyBuf.putInt(cast(long)sid); f.bodyBuf.putNl();
            if (isPointerLikeType(e.type))
            {
                res.reg = pr;
                return res;
            }
            if (isStaticArrayType(e.type))
            {
                long sz = typeSize(e.type);
                int slot = emitAllocaBytes(sz, typeAlign(e.type));
                emitZeroMem(slot, sz, typeAlign(e.type));
                long copySz = cast(long)(se.len * se.sz);
                if (copySz > sz) copySz = sz;
                emitMemcpyConst(slot, pr, copySz, 1);
                res.reg = slot;
                res.isAddr = true;
                return res;
            }
            int lr = emitConstInt("i64", cast(long)se.len);
            res.reg = emitMakeSlice(lr, pr);
            res.isAddr = true;
            return res;
        }
        if (auto ale = e.isArrayLiteralExp())
        {
            size_t n = ale.elements ? ale.elements.length : 0;
            Type et = elemTypeOf(e.type);
            long esz = typeSize(et);
            if (esz < 1) esz = 1;
            if (isStaticArrayType(e.type))
            {
                long totalSz = typeSize(e.type);
                int slot = emitAllocaBytes(totalSz, typeAlign(e.type));
                emitZeroMem(slot, totalSz, typeAlign(e.type));
                for (size_t i = 0; i < n; i++)
                {
                    Expression el = (*ale.elements)[i];
                    if (!el) el = ale.basis;
                    if (el)
                    {
                        PirVal ev = emitExpr(el);
                        int ep = emitPtrOffset(slot, cast(long)i * esz);
                        emitStoreToAddr(ep, ev, et);
                    }
                }
                res.reg = slot;
                res.isAddr = true;
                return res;
            }
            // Heap-allocated dynamic array literal
            ensureRt("_d_allocmemory", ".proc extern @_d_allocmemory (%sz: i64) : ptr, cc \"c\"");
            long allocSz = cast(long)n * esz;
            if (allocSz < 1) allocSz = 1;
            int szReg = emitConstInt("i64", allocSz);
            int[1] aargs;
            aargs[0] = szReg;
            int ptrReg = emitCallOrInvoke("_d_allocmemory", 0, -1, aargs.ptr, 1, "ptr");
            for (size_t i = 0; i < n; i++)
            {
                Expression el = (*ale.elements)[i];
                if (!el) el = ale.basis;
                if (el)
                {
                    PirVal ev = emitExpr(el);
                    int ep = emitPtrOffset(ptrReg, cast(long)i * esz);
                    emitStoreToAddr(ep, ev, et);
                }
            }
            if (isPointerLikeType(e.type))
            {
                res.reg = ptrReg;
                return res;
            }
            int lenReg = emitConstInt("i64", cast(long)n);
            res.reg = emitMakeSlice(lenReg, ptrReg);
            res.isAddr = true;
            return res;
        }
        if (auto sle = e.isStructLiteralExp())
        {
            long sz = typeSize(e.type);
            int al = typeAlign(e.type);
            int slot = emitAllocaBytes(sz, al);
            emitZeroMem(slot, sz, al);
            bool vthisWritten = false;
            if (sle.sd && sle.elements)
            {
                for (size_t i = 0; i < sle.elements.length && i < sle.sd.fields.length; i++)
                {
                    Expression el = (*sle.elements)[i];
                    VarDeclaration fld = sle.sd.fields[i];
                    if (el && fld)
                    {
                        if (fld is sle.sd.vthis && el.isNullExp() !is null)
                            continue;
                        PirVal ev = emitExpr(el);
                        if (f.terminated) return res;
                        int fp = emitPtrOffset(slot, cast(long)fld.offset);
                        emitStoreToAddr(fp, ev, fld.type);
                        if (fld is sle.sd.vthis)
                            vthisWritten = true;
                    }
                }
            }
            if (!vthisWritten && f.fd !is null && sle.sd && sle.sd.isNested() && sle.sd.vthis !is null)
            {
                int ctxReg = emitContextForParent(sle.sd.toParent2());
                int vaddr = emitPtrOffset(slot, cast(long)sle.sd.vthis.offset);
                f.bodyBuf.putStr("    store.ptr "); f.bodyBuf.putReg(ctxReg);
                f.bodyBuf.putStr(", "); f.bodyBuf.putReg(vaddr); f.bodyBuf.putStr(", align 8\n");
            }
            res.reg = slot;
            res.isAddr = true;
            return res;
        }
        if (auto aale = e.isAssocArrayLiteralExp())
        {
            if (aale.lowering !is null)
                return emitExpr(aale.lowering);
            // Direct fallback via _d_aa_new + _d_aa_get
            auto taa = baseTypeOf(e.type).isTypeAArray();
            Type kt = taa ? taa.index : Type.tint32;
            Type vt = taa ? taa.next : Type.tint32;
            long ksz = typeSize(kt);
            long vsz = typeSize(vt);
            int kkind = aaKeyKind(kt);
            ensureRt("_d_aa_new", ".proc extern @_d_aa_new (%ks: i64, %vs: i64, %kk: i32 signext) : ptr, cc \"c\"");
            ensureRt("_d_aa_get", ".proc extern @_d_aa_get (%aa: ptr, %k: ptr, %ks: i64, %vs: i64, %kk: i32 signext) : ptr, cc \"c\"");
            int[3] nargs;
            nargs[0] = emitConstInt("i64", ksz);
            nargs[1] = emitConstInt("i64", vsz);
            nargs[2] = emitConstInt("i32", kkind);
            int aaPtr = emitCallOrInvoke("_d_aa_new", 0, -1, nargs.ptr, 3, "ptr");
            int aaSlot = emitAllocaScalar(Type.tvoidptr);
            f.bodyBuf.putStr("    store.ptr "); f.bodyBuf.putReg(aaPtr); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(aaSlot); f.bodyBuf.putStr(", align 8\n");
            size_t n = aale.keys ? aale.keys.length : 0;
            for (size_t i = 0; i < n; i++)
            {
                PirVal kv = emitExpr((*aale.keys)[i]);
                int kaddr = kv.isAddr ? kv.reg : emitAllocaScalar(kt);
                if (!kv.isAddr) emitStoreToAddr(kaddr, kv, kt);
                int[5] gargs;
                gargs[0] = aaSlot;
                gargs[1] = kaddr;
                gargs[2] = emitConstInt("i64", ksz);
                gargs[3] = emitConstInt("i64", vsz);
                gargs[4] = emitConstInt("i32", kkind);
                int vp = emitCallOrInvoke("_d_aa_get", 0, -1, gargs.ptr, 5, "ptr");
                PirVal vv = emitExpr((*aale.values)[i]);
                emitStoreToAddr(vp, vv, vt);
            }
            int fin = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(fin); f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(aaSlot); f.bodyBuf.putStr(", align 8\n");
            res.reg = fin;
            return res;
        }
        if (auto tie = e.isTypeidExp())
        {
            if (auto ex = isExpression(tie.obj))
            {
                PirVal ov = emitExpr(ex);
                if (f.terminated) return res;
                if (ex.type && isClassType(ex.type))
                {
                    auto tc = baseTypeOf(ex.type).isTypeClass();
                    ClassDeclaration cd = tc ? tc.sym : null;
                    if (cd && cd.isInterfaceDeclaration() !is null)
                    {
                        // Interface reference: vptr -> PirInterface descriptor -> offset -> base obj -> primary vptr -> ClassInfo
                        int ivptr = f.freshReg();
                        f.bodyBuf.putStr("    "); f.bodyBuf.putReg(ivptr);
                        f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(ov.reg); f.bodyBuf.putStr(", align 8\n");
                        int idesc = f.freshReg();
                        f.bodyBuf.putStr("    "); f.bodyBuf.putReg(idesc);
                        f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(ivptr); f.bodyBuf.putStr(", align 8\n");
                        int offPtr = emitPtrOffset(idesc, 24);
                        int offVal = f.freshReg();
                        f.bodyBuf.putStr("    "); f.bodyBuf.putReg(offVal);
                        f.bodyBuf.putStr(" = load.i64 "); f.bodyBuf.putReg(offPtr); f.bodyBuf.putStr(", align 8\n");
                        int negOff = f.freshReg();
                        f.bodyBuf.putStr("    "); f.bodyBuf.putReg(negOff);
                        f.bodyBuf.putStr(" = neg.i64 "); f.bodyBuf.putReg(offVal); f.bodyBuf.putNl();
                        int baseObj = f.freshReg();
                        f.bodyBuf.putStr("    "); f.bodyBuf.putReg(baseObj);
                        f.bodyBuf.putStr(" = ptr_add.i64 "); f.bodyBuf.putReg(ov.reg);
                        f.bodyBuf.putStr(", "); f.bodyBuf.putReg(negOff); f.bodyBuf.putNl();
                        int objVptr = f.freshReg();
                        f.bodyBuf.putStr("    "); f.bodyBuf.putReg(objVptr);
                        f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(baseObj); f.bodyBuf.putStr(", align 8\n");
                        int ciReg = f.freshReg();
                        f.bodyBuf.putStr("    "); f.bodyBuf.putReg(ciReg);
                        f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(objVptr); f.bodyBuf.putStr(", align 8\n");
                        res.reg = ciReg;
                        return res;
                    }
                    if (cd && cd.vtblOffset() > 0)
                    {
                        int vptr = f.freshReg();
                        f.bodyBuf.putStr("    "); f.bodyBuf.putReg(vptr);
                        f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(ov.reg); f.bodyBuf.putStr(", align 8\n");
                        int ciReg = f.freshReg();
                        f.bodyBuf.putStr("    "); f.bodyBuf.putReg(ciReg);
                        f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(vptr); f.bodyBuf.putStr(", align 8\n");
                        res.reg = ciReg;
                        return res;
                    }
                }
            }
            Type tidType = isType(tie.obj);
            if (!tidType)
            {
                if (auto ex = isExpression(tie.obj))
                    tidType = ex.type;
            }
            if (tidType && isClassType(tidType))
            {
                auto tc = baseTypeOf(tidType).isTypeClass();
                if (tc && tc.sym)
                {
                    enqueueClass(tc.sym);
                    char* cn = mangleClass(tc.sym);
                    int r = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
                    f.bodyBuf.putStr(" = addr @__d_ci_"); f.bodyBuf.putStr(cn); f.bodyBuf.putNl();
                    free(cn);
                    res.reg = r;
                    return res;
                }
            }
            res.reg = emitConstNull();
            return res;
        }
        if (auto fe = e.isFuncExp())
        {
            if (fe.fd)
            {
                enqueueFunc(fe.fd);
                char* fm = mangleFunc(fe.fd);
                int fnReg = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(fnReg);
                f.bodyBuf.putStr(" = addr "); f.bodyBuf.putPirSym(fm); f.bodyBuf.putNl();
                free(fm);
                if (isDelegateType(e.type))
                {
                    int ctxReg = fe.fd.isNested() ? emitContextForNested(fe.fd) : emitConstNull();
                    res.reg = emitMakeDelegate(ctxReg, fnReg);
                    res.isAddr = true;
                    return res;
                }
                res.reg = fnReg;
                return res;
            }
            res.reg = emitConstNull();
            return res;
        }
        if (auto dge = e.isDelegateExp())
        {
            int ctxReg = -1;
            bool isNestedFuncDg = false;
            if (dge.func && dge.func.isNested() && !dge.func.isThis())
                isNestedFuncDg = true;
            else if (dge.e1)
            {
                if (auto ve = dge.e1.isVarExp())
                {
                    if (ve.var && ve.var is dge.func)
                        isNestedFuncDg = true;
                }
            }
            if (isNestedFuncDg && dge.func)
            {
                ctxReg = emitContextForNested(dge.func);
            }
            else if (dge.e1)
            {
                if (isClassType(dge.e1.type) || isPointerLikeType(dge.e1.type))
                {
                    PirVal ev = emitExpr(dge.e1);
                    if (f.terminated) return res;
                    ctxReg = ev.reg;
                }
                else
                {
                    ctxReg = emitLValue(dge.e1);
                    if (f.terminated) return res;
                }
            }
            if (ctxReg < 0)
                ctxReg = emitConstNull();
            int fnReg = -1;
            if (dge.func)
            {
                enqueueFunc(dge.func);
                if (dge.func.isVirtual() && dge.func.vtblIndex >= 0 && dge.e1 && isClassType(dge.e1.type) && !dge.e1.isSuperExp())
                {
                    int vt = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(vt);
                    f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(ctxReg); f.bodyBuf.putStr(", align 8\n");
                    int slot = emitPtrOffset(vt, cast(long)dge.func.vtblIndex * 8);
                    fnReg = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(fnReg);
                    f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(slot); f.bodyBuf.putStr(", align 8\n");
                }
                else
                {
                    char* fm = mangleFunc(dge.func);
                    fnReg = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(fnReg);
                    f.bodyBuf.putStr(" = addr "); f.bodyBuf.putPirSym(fm); f.bodyBuf.putNl();
                    free(fm);
                }
            }
            if (fnReg < 0)
                fnReg = emitConstNull();
            res.reg = emitMakeDelegate(ctxReg, fnReg);
            res.isAddr = true;
            return res;
        }
        if (auto soe = e.isSymOffExp())
        {
            int baseAddr = -1;
            if (auto vd = soe.var ? soe.var.isVarDeclaration() : null)
                baseAddr = emitVarAddr(vd);
            else if (auto fd = soe.var ? soe.var.isFuncDeclaration() : null)
            {
                enqueueFunc(fd);
                char* fm = mangleFunc(fd);
                baseAddr = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(baseAddr);
                f.bodyBuf.putStr(" = addr "); f.bodyBuf.putPirSym(fm); f.bodyBuf.putNl();
                free(fm);
            }
            if (baseAddr < 0)
                baseAddr = emitConstNull();
            int ptrReg = emitPtrOffset(baseAddr, cast(long)soe.offset);
            if (e.type && !isPointerLikeType(e.type))
            {
                PirVal pv;
                pv.reg = ptrReg;
                pv.type = Type.tvoidptr;
                pv.isAddr = false;
                res.reg = emitCoerce(pv, e.type);
                return res;
            }
            res.reg = ptrReg;
            return res;
        }
        if (auto cre = e.isClassReferenceExp())
        {
            // Materialize CTFE class literal onto heap using its full inheritance field order
            if (cre.value && cre.value.sd)
            {
                ClassDeclaration origCd = cre.originalClass();
                if (!origCd)
                {
                    auto tc = baseTypeOf(e.type).isTypeClass();
                    if (tc) origCd = tc.sym;
                }
                if (origCd)
                {
                    enqueueClass(origCd);
                    ensureRt("_d_newclass", ".proc extern @_d_newclass (%ci: ptr) : ptr, cc \"c\"");
                    char* cn = mangleClass(origCd);
                    int ciReg = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(ciReg);
                    f.bodyBuf.putStr(" = addr @__d_ci_"); f.bodyBuf.putStr(cn); f.bodyBuf.putNl();
                    free(cn);
                    int[1] nargs;
                    nargs[0] = ciReg;
                    int obj = emitCallOrInvoke("_d_newclass", 0, -1, nargs.ptr, 1, "ptr");
                    if (cre.value.elements)
                    {
                        size_t elemIdx = 0;
                        emitClassRefFields(obj, origCd, cre.value.elements, elemIdx);
                    }
                    res.reg = obj;
                    return res;
                }
            }
            res.reg = emitConstNull();
            return res;
        }

        // Declarations inside expressions (e.g. `CommaExp(DeclarationExp, ...)`)
        if (auto de = e.isDeclarationExp())
        {
            if (de.declaration)
                emitLocalDecl(de.declaration);
            return res;
        }

        // Variables, `this`, fields, indexing, slicing
        if (auto ve = e.isVarExp())
        {
            if (ve.var && ve.var.ident is Id.ctfe)
            {
                res.reg = emitConstInt("i8", 0);
                res.type = Type.tbool;
                return res;
            }
            if (auto fd = ve.var ? ve.var.isFuncDeclaration() : null)
            {
                enqueueFunc(fd);
                char* fm = mangleFunc(fd);
                int r = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
                f.bodyBuf.putStr(" = addr "); f.bodyBuf.putPirSym(fm); f.bodyBuf.putNl();
                free(fm);
                res.reg = r;
                return res;
            }
            if (auto sd = ve.var ? ve.var.isSymbolDeclaration() : null)
            {
                // `__traits(initSymbol, T)` has slice type `const(void)[]`, whereas
                // default-init `VarExp(SymbolDeclaration(S))` has `TypeStruct(S)`!
                if (auto cd = sd.dsym ? sd.dsym.isClassDeclaration() : null)
                {
                    enqueueClass(cd);
                    char* cn = mangleClass(cd);
                    int pr = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(pr);
                    f.bodyBuf.putStr(" = addr @__d_init_"); f.bodyBuf.putStr(cn); f.bodyBuf.putNl();
                    free(cn);
                    if (isSliceType(e.type))
                    {
                        long sz = cast(long)cd.structsize;
                        if (sz < 16) sz = 16;
                        int lr = emitConstInt("i64", sz);
                        res.reg = emitMakeSlice(lr, pr);
                        res.isAddr = true;
                        return res;
                    }
                    res.reg = pr;
                    return res;
                }
                if (auto st = sd.dsym ? sd.dsym.isStructDeclaration() : null)
                {
                    long sz = cast(long)st.structsize;
                    if (sz < 1) sz = 1;
                    int al = typeAlign(st.type);
                    if (al < 1) al = 1;
                    int sl = emitAllocaBytes(sz, al);
                    emitDefaultInitToAddr(sl, st.type);
                    if (isSliceType(e.type))
                    {
                        int lr = emitConstInt("i64", sz);
                        res.reg = emitMakeSlice(lr, sl);
                        res.isAddr = true;
                        return res;
                    }
                    res.reg = sl;
                    res.isAddr = true;
                    return res;
                }
            }
            int addr = emitLValue(e);
            return emitLoadFromAddr(addr, e.type);
        }
        ThisExp te_ = e.isThisExp();
        if (!te_) te_ = e.isSuperExp();
        if (auto te = te_)
        {
            if (te.var && f.fd && te.var !is f.fd.vthis)
            {
                if (auto vd = te.var.isVarDeclaration())
                {
                    int addr = emitVarAddr(vd);
                    if (isStructType(e.type))
                    {
                        res.reg = addr;
                        res.isAddr = true;
                        return res;
                    }
                    return emitLoadFromAddr(addr, e.type);
                }
            }
            if (f.thisReg > 0)
            {
                res.reg = f.thisReg;
                res.isAddr = isStructType(e.type);
                return res;
            }
            if (te.var)
            {
                if (auto vd = te.var.isVarDeclaration())
                {
                    int addr = emitVarAddr(vd);
                    return emitLoadFromAddr(addr, e.type);
                }
            }
            res.reg = emitConstNull();
            return res;
        }
        if (auto dte = e.isDotTypeExp())
        {
            PirVal v = emitExpr(dte.e1);
            v.type = e.type;
            return v;
        }
        if (auto dve = e.isDotVarExp())
        {
            int addr = emitLValue(e);
            if (f.terminated) return res;
            return emitLoadFromAddr(addr, e.type);
        }
        if (auto pe = e.isPtrExp())
        {
            int addr = emitLValue(e);
            if (f.terminated) return res;
            return emitLoadFromAddr(addr, e.type);
        }
        if (auto ie = e.isIndexExp())
        {
            int addr = emitLValue(e);
            if (f.terminated) return res;
            return emitLoadFromAddr(addr, e.type);
        }
        if (auto ae = e.isAddrExp())
        {
            if (auto sle = ae.e1 ? ae.e1.isStructLiteralExp() : null)
            {
                // CTFE `new S(...)` lowers to `&StructLiteralExp`: heap-allocate so it never dangles.
                PirVal sv = emitExpr(sle);
                long sz = typeSize(sle.type);
                if (sz < 1) sz = 1;
                ensureRt("_d_allocmemory", ".proc extern @_d_allocmemory (%sz: i64) : ptr, cc \"c\"");
                int[1] aargs;
                aargs[0] = emitConstInt("i64", sz);
                int hp = emitCallOrInvoke("_d_allocmemory", 0, -1, aargs.ptr, 1, "ptr");
                emitMemcpyConst(hp, sv.reg, sz, typeAlign(sle.type));
                res.reg = hp;
                return res;
            }
            res.reg = emitLValue(ae.e1);
            return res;
        }
        if (auto se = e.isSliceExp())
        {
            Type bt = baseTypeOf(se.e1.type);
            int basePtr = 0;
            int baseLen = -1;
            Type et = elemTypeOf(e.type);
            long esz = typeSize(et);
            if (esz < 1) esz = 1;
            bool isArrLike = isStaticArrayType(bt) || isSliceType(bt);

            if (isStaticArrayType(bt))
            {
                basePtr = emitLValue(se.e1);
                if (f.terminated) return res;
                auto tsa = bt.isTypeSArray();
                long dim = tsa && tsa.dim ? cast(long)tsa.dim.toInteger() : 0;
                baseLen = emitConstInt("i64", dim);
            }
            else if (isSliceType(bt))
            {
                PirVal sv = emitExpr(se.e1);
                if (f.terminated) return res;
                baseLen = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(baseLen);
                f.bodyBuf.putStr(" = load.i64 "); f.bodyBuf.putReg(sv.reg); f.bodyBuf.putStr(", align 8\n");
                int ps = emitPtrOffset(sv.reg, 8);
                basePtr = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(basePtr);
                f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(ps); f.bodyBuf.putStr(", align 8\n");
            }
            else
            {
                PirVal pv = emitExpr(se.e1);
                if (f.terminated) return res;
                basePtr = emitCoerce(pv, Type.tvoidptr);
                baseLen = emitConstInt("i64", 0);
            }

            if (se.lengthVar)
            {
                int lslot = emitAllocaScalar(Type.tsize_t);
                f.bodyBuf.putStr("    store.i64 "); f.bodyBuf.putReg(baseLen);
                f.bodyBuf.putStr(", "); f.bodyBuf.putReg(lslot); f.bodyBuf.putStr(", align 8\n");
                f.bindLocal(se.lengthVar, lslot, -1, false);
            }

            int loReg;
            if (se.lwr)
            {
                PirVal lv = emitExpr(se.lwr);
                if (f.terminated) return res;
                loReg = emitCoerce(lv, Type.tsize_t);
            }
            else
            {
                loReg = emitConstInt("i64", 0);
            }
            int hiReg;
            if (se.upr)
            {
                PirVal uv = emitExpr(se.upr);
                if (f.terminated) return res;
                hiReg = emitCoerce(uv, Type.tsize_t);
            }
            else
            {
                hiReg = baseLen;
            }
            if (global.params.useArrayBounds == CHECKENABLE.on && isArrLike &&
                (se.lwr !is null || se.upr !is null))
            {
                bool checkLoHi = !se.lowerIsLessThanUpper;
                bool checkHiLen = !se.upperIsInBounds;
                if (checkLoHi || checkHiLen)
                {
                    int okReg = -1;
                    if (checkLoHi)
                    {
                        okReg = f.freshReg();
                        f.bodyBuf.putStr("    "); f.bodyBuf.putReg(okReg);
                        f.bodyBuf.putStr(" = cmp_le_u.i64 "); f.bodyBuf.putReg(loReg);
                        f.bodyBuf.putStr(", "); f.bodyBuf.putReg(hiReg); f.bodyBuf.putNl();
                    }
                    if (checkHiLen)
                    {
                        int ok2 = f.freshReg();
                        f.bodyBuf.putStr("    "); f.bodyBuf.putReg(ok2);
                        f.bodyBuf.putStr(" = cmp_le_u.i64 "); f.bodyBuf.putReg(hiReg);
                        f.bodyBuf.putStr(", "); f.bodyBuf.putReg(baseLen); f.bodyBuf.putNl();
                        if (okReg > 0)
                        {
                            int both = f.freshReg();
                            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(both);
                            f.bodyBuf.putStr(" = and.i8 "); f.bodyBuf.putReg(okReg);
                            f.bodyBuf.putStr(", "); f.bodyBuf.putReg(ok2); f.bodyBuf.putNl();
                            okReg = both;
                        }
                        else
                        {
                            okReg = ok2;
                        }
                    }
                    int lOk = f.freshLbl();
                    int lFail = f.freshLbl();
                    f.bodyBuf.putStr("    br "); f.bodyBuf.putReg(okReg);
                    f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lOk);
                    f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lFail); f.bodyBuf.putNl();
                    f.bodyBuf.putLbl(lFail); f.bodyBuf.putStr(":\n");
                    emitBoundsFail(se.loc);
                    f.bodyBuf.putLbl(lOk); f.bodyBuf.putStr(":\n");
                }
            }
            int newLen = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(newLen);
            f.bodyBuf.putStr(" = sub.i64 "); f.bodyBuf.putReg(hiReg); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(loReg); f.bodyBuf.putNl();
            int newPtr = emitPtrOffsetReg(basePtr, loReg, esz);
            res.reg = emitMakeSlice(newLen, newPtr);
            res.isAddr = true;
            return res;
        }
        if (auto ale = e.isArrayLengthExp())
        {
            PirVal sv = emitExpr(ale.e1);
            if (f.terminated) return res;
            int lr = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(lr);
            f.bodyBuf.putStr(" = load.i64 "); f.bodyBuf.putReg(sv.reg); f.bodyBuf.putStr(", align 8\n");
            res.reg = lr;
            return res;
        }
        if (auto dpe = e.isDelegatePtrExp())
        {
            PirVal dv = emitExpr(dpe.e1);
            if (f.terminated) return res;
            int r = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
            f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(dv.reg); f.bodyBuf.putStr(", align 8\n");
            res.reg = r;
            return res;
        }
        if (auto dfp = e.isDelegateFuncptrExp())
        {
            PirVal dv = emitExpr(dfp.e1);
            if (f.terminated) return res;
            int ps = emitPtrOffset(dv.reg, 8);
            int r = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
            f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(ps); f.bodyBuf.putStr(", align 8\n");
            res.reg = r;
            return res;
        }

        // Unary operations
        if (auto ne = e.isNegExp())
        {
            PirVal sv = emitExpr(ne.e1);
            if (f.terminated) return res;
            int sr = emitCoerce(sv, e.type);
            int r = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
            f.bodyBuf.putStr(isFloatType(e.type) ? " = fneg." : " = neg.");
            f.bodyBuf.putStr(pirScalarType(e.type));
            f.bodyBuf.putChar(' '); f.bodyBuf.putReg(sr); f.bodyBuf.putNl();
            res.reg = r;
            return res;
        }
        if (auto ce = e.isComExp())
        {
            PirVal sv = emitExpr(ce.e1);
            if (f.terminated) return res;
            int sr = emitCoerce(sv, e.type);
            int r = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
            f.bodyBuf.putStr(" = not."); f.bodyBuf.putStr(pirScalarType(e.type));
            f.bodyBuf.putChar(' '); f.bodyBuf.putReg(sr); f.bodyBuf.putNl();
            res.reg = r;
            return res;
        }
        if (auto nte = e.isNotExp())
        {
            PirVal sv = emitExpr(nte.e1);
            if (f.terminated) return res;
            int sb = emitCoerce(sv, Type.tbool);
            int r = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
            f.bodyBuf.putStr(" = cmp_eq.i8 "); f.bodyBuf.putReg(sb); f.bodyBuf.putStr(", 0\n");
            res.reg = r;
            return res;
        }
        if (auto uae = e.isUAddExp())
        {
            return emitExpr(uae.e1);
        }

        // Casts (including dynamic class cast & interface cast & slice reinterpret cast!)
        if (auto ce = e.isCastExp())
        {
            if (ce.lowering !is null)
                return emitExpr(ce.lowering);
            PirVal sv = emitExpr(ce.e1);
            if (f.terminated || isVoidType(ce.to))
                return res;
            // Class / Interface dynamic cast
            if (isClassType(ce.to) && ce.e1.type && isClassType(ce.e1.type))
            {
                auto dstCls = baseTypeOf(ce.to).isTypeClass().sym;
                auto srcCls = baseTypeOf(ce.e1.type).isTypeClass().sym;
                if (dstCls !is srcCls && !dstCls.isCPPclass() && !srcCls.isCPPclass())
                {
                    enqueueClass(dstCls);
                    enqueueClass(srcCls);
                    bool srcIsIface = (srcCls.isInterfaceDeclaration() !is null);
                    const(char)* rtFn = srcIsIface ? "_d_interface_cast" : "_d_dynamic_cast";
                    if (srcIsIface)
                        ensureRt("_d_interface_cast", ".proc extern @_d_interface_cast (%obj: ptr, %ci: ptr) : ptr, cc \"c\"");
                    else
                        ensureRt("_d_dynamic_cast", ".proc extern @_d_dynamic_cast (%obj: ptr, %ci: ptr) : ptr, cc \"c\"");
                    char* cn = mangleClass(dstCls);
                    int ciReg = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(ciReg);
                    f.bodyBuf.putStr(" = addr @__d_ci_"); f.bodyBuf.putStr(cn); f.bodyBuf.putNl();
                    free(cn);
                    int[2] cargs;
                    cargs[0] = sv.reg;
                    cargs[1] = ciReg;
                    res.reg = emitCallOrInvoke(rtFn, 0, -1, cargs.ptr, 2, "ptr");
                    return res;
                }
            }
            // Slice reinterpret cast: `cast(U[])s` scales length by `sizeof(T)/sizeof(U)`
            if (isSliceType(ce.to) && ce.e1.type && isSliceType(ce.e1.type) && sv.isAddr)
            {
                long srcEsz = typeSize(elemTypeOf(ce.e1.type));
                long dstEsz = typeSize(elemTypeOf(ce.to));
                if (srcEsz < 1) srcEsz = 1;
                if (dstEsz < 1) dstEsz = 1;
                if (srcEsz == dstEsz)
                {
                    res.reg = sv.reg;
                    res.isAddr = true;
                    return res;
                }
                int olen = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(olen);
                f.bodyBuf.putStr(" = load.i64 "); f.bodyBuf.putReg(sv.reg); f.bodyBuf.putStr(", align 8\n");
                int bytes = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(bytes);
                f.bodyBuf.putStr(" = mul.i64 "); f.bodyBuf.putReg(olen); f.bodyBuf.putStr(", "); f.bodyBuf.putInt(srcEsz); f.bodyBuf.putNl();
                int nlen = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(nlen);
                f.bodyBuf.putStr(" = div_u.i64 "); f.bodyBuf.putReg(bytes); f.bodyBuf.putStr(", "); f.bodyBuf.putInt(dstEsz); f.bodyBuf.putNl();
                int ps = emitPtrOffset(sv.reg, 8);
                int ptrR = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(ptrR);
                f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(ps); f.bodyBuf.putStr(", align 8\n");
                res.reg = emitMakeSlice(nlen, ptrR);
                res.isAddr = true;
                return res;
            }
            if (isAggValueType(ce.to))
            {
                res.reg = emitCoerce(sv, ce.to);
                res.isAddr = true;
                return res;
            }
            res.reg = emitCoerce(sv, ce.to);
            return res;
        }

        // Control-flow expressions: `&&`, `||`, `?:`, `,`
        if (auto le = e.isLogicalExp())
        {
            bool isAnd = (le.op == EXP.andAnd);
            int slot = emitAllocaScalar(Type.tbool);
            PirVal v1 = emitExpr(le.e1);
            if (f.terminated)
                return res;
            int b1 = emitCoerce(v1, Type.tbool);
            f.bodyBuf.putStr("    store.i8 "); f.bodyBuf.putReg(b1); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(slot); f.bodyBuf.putStr(", align 1\n");
            int lRhs = f.freshLbl();
            int lEnd = f.freshLbl();
            f.bodyBuf.putStr("    br "); f.bodyBuf.putReg(b1);
            f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(isAnd ? lRhs : lEnd);
            f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(isAnd ? lEnd : lRhs);
            f.bodyBuf.putNl();
            f.bodyBuf.putLbl(lRhs); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            PirVal v2 = emitExpr(le.e2);
            if (!f.terminated)
            {
                if (!isVoidType(le.e2.type))
                {
                    int b2 = emitCoerce(v2, Type.tbool);
                    f.bodyBuf.putStr("    store.i8 "); f.bodyBuf.putReg(b2); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(slot); f.bodyBuf.putStr(", align 1\n");
                }
                f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lEnd); f.bodyBuf.putNl();
            }
            f.bodyBuf.putLbl(lEnd); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            if (isVoidType(e.type))
                return res;
            int r = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r); f.bodyBuf.putStr(" = load.i8 "); f.bodyBuf.putReg(slot); f.bodyBuf.putStr(", align 1\n");
            res.reg = r;
            return res;
        }
        if (auto cond = e.isCondExp())
        {
            PirVal cv = emitExpr(cond.econd);
            if (f.terminated)
                return res;
            int cb = emitCoerce(cv, Type.tbool);
            bool voidRes = isVoidType(e.type);
            int resSlot = voidRes ? -1
                          : (isAggValueType(e.type)
                             ? emitAllocaBytes(typeSize(e.type), typeAlign(e.type))
                             : emitAllocaScalar(e.type));
            int lT = f.freshLbl();
            int lF = f.freshLbl();
            int lEnd = f.freshLbl();
            f.bodyBuf.putStr("    br "); f.bodyBuf.putReg(cb);
            f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lT);
            f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lF); f.bodyBuf.putNl();

            f.bodyBuf.putLbl(lT); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            PirVal v1 = emitExpr(cond.e1);
            bool tTerm = f.terminated;
            if (!tTerm)
            {
                if (!voidRes) emitStoreToAddr(resSlot, v1, e.type);
                f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lEnd); f.bodyBuf.putNl();
            }

            f.bodyBuf.putLbl(lF); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            PirVal v2 = emitExpr(cond.e2);
            bool fTerm = f.terminated;
            if (!fTerm)
            {
                if (!voidRes) emitStoreToAddr(resSlot, v2, e.type);
                f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lEnd); f.bodyBuf.putNl();
            }

            if (tTerm && fTerm)
            {
                f.terminated = true;
                return res;
            }
            f.bodyBuf.putLbl(lEnd); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            if (voidRes)
                return res;
            return emitLoadFromAddr(resSlot, e.type);
        }
        if (auto com = e.isCommaExp())
        {
            emitExpr(com.e1);
            if (f.terminated)
                return res;
            return emitExpr(com.e2);
        }

        // Assignment, Construct, Blit, Compound Assign, Post `++`/`--`
        if (auto lae = e.isLoweredAssignExp())
        {
            if (lae.lowering !is null)
                return emitExpr(lae.lowering);
        }
        if (e.op == EXP.assign || e.op == EXP.construct || e.op == EXP.blit || e.op == EXP.loweredAssignExp)
        {
            AssignExp ae = cast(AssignExp)e;
            // Reference variable initialization (`ref x = lvalue`, `foreach (ref e; a)`):
            // store `&ae.e2` into the pointer slot of the ref variable.
            if (ae.memset == MemorySet.referenceInit && ae.e1)
            {
                if (auto ve = ae.e1.isVarExp())
                {
                    if (auto rvd = ve.var ? ve.var.isVarDeclaration() : null)
                    {
                        LocalBinding* rlb = f.findLocal(rvd);
                        if (rlb && rlb.isRef)
                        {
                            int rawSlot = (rlb.closureOff >= 0 && f.closureReg > 0)
                                          ? emitPtrOffset(f.closureReg, rlb.closureOff)
                                          : rlb.slotReg;
                            int targetAddr = emitLValue(ae.e2);
                            f.bodyBuf.putStr("    store.ptr ");
                            f.bodyBuf.putReg(targetAddr);
                            f.bodyBuf.putStr(", ");
                            f.bodyBuf.putReg(rawSlot);
                            f.bodyBuf.putStr(", align 8\n");
                            return emitLoadFromAddr(targetAddr, ae.type);
                        }
                    }
                }
            }
            // Array slice copy: `a[] = b[]` or `a[] = val`
            if (isSliceType(ae.e1.type) && ae.e1.isSliceExp() !is null)
            {
                PirVal dstS = emitExpr(ae.e1);
                int dlen = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(dlen);
                f.bodyBuf.putStr(" = load.i64 "); f.bodyBuf.putReg(dstS.reg); f.bodyBuf.putStr(", align 8\n");
                int dps = emitPtrOffset(dstS.reg, 8);
                int dptr = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(dptr);
                f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(dps); f.bodyBuf.putStr(", align 8\n");
                Type et = elemTypeOf(ae.e1.type);
                long esz = typeSize(et);
                if (esz < 1) esz = 1;
                PirVal srcV = emitExpr(ae.e2);
                if (isSliceType(ae.e2.type) || isStaticArrayType(ae.e2.type))
                {
                    int sptr = 0;
                    if (isSliceType(ae.e2.type))
                    {
                        int sps = emitPtrOffset(srcV.reg, 8);
                        sptr = f.freshReg();
                        f.bodyBuf.putStr("    "); f.bodyBuf.putReg(sptr);
                        f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(sps); f.bodyBuf.putStr(", align 8\n");
                    }
                    else
                    {
                        sptr = srcV.reg;
                    }
                    int al = typeAlign(et);
                    if (al < 1) al = 1;
                    int lCopy = f.freshLbl();
                    int lDone = f.freshLbl();
                    int nz = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(nz);
                    f.bodyBuf.putStr(" = cmp_gt_u.i64 "); f.bodyBuf.putReg(dlen); f.bodyBuf.putStr(", 0\n");
                    f.bodyBuf.putStr("    br "); f.bodyBuf.putReg(nz); f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lCopy); f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lDone); f.bodyBuf.putNl();
                    f.bodyBuf.putLbl(lCopy); f.bodyBuf.putStr(":\n");
                    int nb = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(nb);
                    f.bodyBuf.putStr(" = mul.i64 "); f.bodyBuf.putReg(dlen); f.bodyBuf.putStr(", "); f.bodyBuf.putInt(esz); f.bodyBuf.putNl();
                    f.bodyBuf.putStr("    memmove "); f.bodyBuf.putReg(dptr); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(sptr);
                    f.bodyBuf.putStr(", "); f.bodyBuf.putReg(nb); f.bodyBuf.putStr(", align "); f.bodyBuf.putInt(cast(long)al); f.bodyBuf.putNl();
                    f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lDone); f.bodyBuf.putNl();
                    f.bodyBuf.putLbl(lDone); f.bodyBuf.putStr(":\n");
                    return dstS;
                }
                else if (esz == 1 && !isAggValueType(et) && !isFloatType(et) && !isPointerLikeType(et))
                {
                    // Native PIR memset for 1-byte element slice broadcast (`char[]`/`ubyte[]`/`byte[]`/`bool[]`)
                    int bv = emitCoerce(srcV, Type.tuns8);
                    int lFill = f.freshLbl();
                    int lDone = f.freshLbl();
                    int nz = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(nz);
                    f.bodyBuf.putStr(" = cmp_gt_u.i64 "); f.bodyBuf.putReg(dlen); f.bodyBuf.putStr(", 0\n");
                    f.bodyBuf.putStr("    br "); f.bodyBuf.putReg(nz); f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lFill); f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lDone); f.bodyBuf.putNl();
                    f.bodyBuf.putLbl(lFill); f.bodyBuf.putStr(":\n");
                    f.bodyBuf.putStr("    memset "); f.bodyBuf.putReg(dptr); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(bv);
                    f.bodyBuf.putStr(", "); f.bodyBuf.putReg(dlen); f.bodyBuf.putStr(", align 1\n");
                    f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lDone); f.bodyBuf.putNl();
                    f.bodyBuf.putLbl(lDone); f.bodyBuf.putStr(":\n");
                    return dstS;
                }
                else
                {
                    // Element fill loop
                    int iv = emitAllocaScalar(Type.tsize_t);
                    int z0 = emitConstInt("i64", 0);
                    f.bodyBuf.putStr("    store.i64 "); f.bodyBuf.putReg(z0); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(iv); f.bodyBuf.putStr(", align 8\n");
                    int lCond = f.freshLbl();
                    int lBody = f.freshLbl();
                    int lDone = f.freshLbl();
                    f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lCond); f.bodyBuf.putNl();
                    f.bodyBuf.putLbl(lCond); f.bodyBuf.putStr(":\n");
                    int ci = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(ci); f.bodyBuf.putStr(" = load.i64 "); f.bodyBuf.putReg(iv); f.bodyBuf.putStr(", align 8\n");
                    int cmp = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(cmp); f.bodyBuf.putStr(" = cmp_lt_u.i64 "); f.bodyBuf.putReg(ci); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(dlen); f.bodyBuf.putNl();
                    f.bodyBuf.putStr("    br "); f.bodyBuf.putReg(cmp); f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lBody); f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lDone); f.bodyBuf.putNl();
                    f.bodyBuf.putLbl(lBody); f.bodyBuf.putStr(":\n");
                    int ep = emitPtrOffsetReg(dptr, ci, esz);
                    emitStoreToAddr(ep, srcV, et);
                    int ni = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(ni); f.bodyBuf.putStr(" = add.i64 "); f.bodyBuf.putReg(ci); f.bodyBuf.putStr(", 1\n");
                    f.bodyBuf.putStr("    store.i64 "); f.bodyBuf.putReg(ni); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(iv); f.bodyBuf.putStr(", align 8\n");
                    f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lCond); f.bodyBuf.putNl();
                    f.bodyBuf.putLbl(lDone); f.bodyBuf.putStr(":\n");
                    return dstS;
                }
            }
            int lhsAddr = emitLValue(ae.e1);
            if (f.terminated)
                return res;
            PirVal rhsVal = emitExpr(ae.e2);
            if (f.terminated)
                return res;
            emitStoreToAddr(lhsAddr, rhsVal, ae.e1.type);
            return emitLoadFromAddr(lhsAddr, e.type);
        }
        if (e.op == EXP.concatenateAssign || e.op == EXP.concatenateElemAssign || e.op == EXP.concatenateDcharAssign)
        {
            CatAssignExp cae = cast(CatAssignExp)e;
            if (cae.lowering !is null)
                return emitExpr(cae.lowering);
            int lhsAddr = emitLValue(cae.e1);
            if (f.terminated) return res;
            Type et = elemTypeOf(cae.e1.type);
            long esz = typeSize(et);
            if (esz < 1) esz = 1;
            PirVal rv = emitExpr(cae.e2);
            if (f.terminated) return res;
            if (e.op == EXP.concatenateDcharAssign && (esz == 1 || esz == 2))
            {
                int dch = emitCoerce(rv, Type.tdchar);
                if (esz == 1)
                {
                    ensureRt("_d_arrayappendcd", ".proc extern @_d_arrayappendcd (%arr: ptr, %c: i32 zeroext) : ptr, cc \"c\"");
                    int[2] cargs;
                    cargs[0] = lhsAddr;
                    cargs[1] = dch;
                    emitCallOrInvoke("_d_arrayappendcd", 0, -1, cargs.ptr, 2, "ptr");
                }
                else
                {
                    ensureRt("_d_arrayappendwd", ".proc extern @_d_arrayappendwd (%arr: ptr, %c: i32 zeroext) : ptr, cc \"c\"");
                    int[2] cargs;
                    cargs[0] = lhsAddr;
                    cargs[1] = dch;
                    emitCallOrInvoke("_d_arrayappendwd", 0, -1, cargs.ptr, 2, "ptr");
                }
                return emitLoadFromAddr(lhsAddr, e.type);
            }
            ensureRt("_d_arrayappendcTX", ".proc extern @_d_arrayappendcTX (%es: i64, %arr: ptr, %n: i64) : ptr, cc \"c\"");
            if (isSliceType(cae.e2.type))
            {
                int oldLen = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(oldLen);
                f.bodyBuf.putStr(" = load.i64 "); f.bodyBuf.putReg(lhsAddr); f.bodyBuf.putStr(", align 8\n");
                int addLen = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(addLen);
                f.bodyBuf.putStr(" = load.i64 "); f.bodyBuf.putReg(rv.reg); f.bodyBuf.putStr(", align 8\n");
                int[3] aargs;
                aargs[0] = emitConstInt("i64", esz);
                aargs[1] = lhsAddr;
                aargs[2] = addLen;
                int newPtr = emitCallOrInvoke("_d_arrayappendcTX", 0, -1, aargs.ptr, 3, "ptr");
                int sps = emitPtrOffset(rv.reg, 8);
                int srcPtr = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(srcPtr);
                f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(sps); f.bodyBuf.putStr(", align 8\n");
                int dstOff = emitPtrOffsetReg(newPtr, oldLen, esz);
                int nb = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(nb);
                f.bodyBuf.putStr(" = mul.i64 "); f.bodyBuf.putReg(addLen); f.bodyBuf.putStr(", "); f.bodyBuf.putInt(esz); f.bodyBuf.putNl();
                int al = typeAlign(et);
                if (al < 1) al = 1;
                f.bodyBuf.putStr("    memmove "); f.bodyBuf.putReg(dstOff); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(srcPtr);
                f.bodyBuf.putStr(", "); f.bodyBuf.putReg(nb); f.bodyBuf.putStr(", align "); f.bodyBuf.putInt(cast(long)al); f.bodyBuf.putNl();
            }
            else
            {
                int oldLen = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(oldLen);
                f.bodyBuf.putStr(" = load.i64 "); f.bodyBuf.putReg(lhsAddr); f.bodyBuf.putStr(", align 8\n");
                int[3] aargs;
                aargs[0] = emitConstInt("i64", esz);
                aargs[1] = lhsAddr;
                aargs[2] = emitConstInt("i64", 1);
                int newPtr = emitCallOrInvoke("_d_arrayappendcTX", 0, -1, aargs.ptr, 3, "ptr");
                int ep = emitPtrOffsetReg(newPtr, oldLen, esz);
                emitStoreToAddr(ep, rv, et);
            }
            return emitLoadFromAddr(lhsAddr, e.type);
        }
        if (auto ce = e.isCatExp())
        {
            if (ce.lowering !is null)
                return emitExpr(ce.lowering);
            Type et = elemTypeOf(e.type);
            long esz = typeSize(et);
            if (esz < 1) esz = 1;
            int slArr = emitAllocaBytes(32, 8);
            PirVal v1 = emitExpr(ce.e1);
            if (f.terminated) return res;
            PirVal v2 = emitExpr(ce.e2);
            if (f.terminated) return res;
            // Put e1 as slice at slArr+0
            if (isSliceType(ce.e1.type))
                emitMemcpyConst(slArr, v1.reg, 16, 8);
            else if (baseTypeOf(ce.e1.type) && baseTypeOf(ce.e1.type).ty == TY.Tnull)
                emitZeroMem(slArr, 16, 8);
            else if (isStaticArrayType(ce.e1.type))
            {
                auto tsa = baseTypeOf(ce.e1.type).isTypeSArray();
                long dim = tsa && tsa.dim ? cast(long)tsa.dim.toInteger() : 0;
                int s1 = emitMakeSlice(emitConstInt("i64", dim), v1.reg);
                emitMemcpyConst(slArr, s1, 16, 8);
            }
            else
            {
                int tmp1 = emitAllocaBytes(esz, typeAlign(et));
                emitStoreToAddr(tmp1, v1, et);
                int s1 = emitMakeSlice(emitConstInt("i64", 1), tmp1);
                emitMemcpyConst(slArr, s1, 16, 8);
            }
            int sl2 = emitPtrOffset(slArr, 16);
            if (isSliceType(ce.e2.type))
                emitMemcpyConst(sl2, v2.reg, 16, 8);
            else if (baseTypeOf(ce.e2.type) && baseTypeOf(ce.e2.type).ty == TY.Tnull)
                emitZeroMem(sl2, 16, 8);
            else if (isStaticArrayType(ce.e2.type))
            {
                auto tsa = baseTypeOf(ce.e2.type).isTypeSArray();
                long dim = tsa && tsa.dim ? cast(long)tsa.dim.toInteger() : 0;
                int s2 = emitMakeSlice(emitConstInt("i64", dim), v2.reg);
                emitMemcpyConst(sl2, s2, 16, 8);
            }
            else
            {
                int tmp2 = emitAllocaBytes(esz, typeAlign(et));
                emitStoreToAddr(tmp2, v2, et);
                int s2 = emitMakeSlice(emitConstInt("i64", 1), tmp2);
                emitMemcpyConst(sl2, s2, 16, 8);
            }
            int l1 = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(l1); f.bodyBuf.putStr(" = load.i64 "); f.bodyBuf.putReg(slArr); f.bodyBuf.putStr(", align 8\n");
            int l2 = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(l2); f.bodyBuf.putStr(" = load.i64 "); f.bodyBuf.putReg(sl2); f.bodyBuf.putStr(", align 8\n");
            int tot = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(tot); f.bodyBuf.putStr(" = add.i64 "); f.bodyBuf.putReg(l1); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(l2); f.bodyBuf.putNl();
            ensureRt("_d_arraycatnTX", ".proc extern @_d_arraycatnTX (%es: i64, %cnt: i64, %slices: ptr) : ptr, cc \"c\"");
            int[3] cargs;
            cargs[0] = emitConstInt("i64", esz);
            cargs[1] = emitConstInt("i64", 2);
            cargs[2] = slArr;
            int ptrR = emitCallOrInvoke("_d_arraycatnTX", 0, -1, cargs.ptr, 3, "ptr");
            res.reg = emitMakeSlice(tot, ptrR);
            res.isAddr = true;
            return res;
        }
        if (auto bae = e.isBinAssignExp())
        {
            return emitBinAssignExp(bae);
        }
        if (auto pe = e.isPostExp())
        {
            int addr = emitLValue(pe.e1);
            if (f.terminated) return res;
            PirVal oldv = emitLoadFromAddr(addr, pe.e1.type);
            bool isInc = (pe.op == EXP.plusPlus);
            int nr = oldv.reg;
            if (isPointerLikeType(pe.e1.type))
            {
                long esz = typeSize(elemTypeOf(pe.e1.type));
                if (esz < 1) esz = 1;
                nr = emitPtrOffset(oldv.reg, isInc ? esz : -esz);
            }
            else if (isFloatType(pe.e1.type))
            {
                int one = emitConstFloat(pe.e1.type, 1.0);
                nr = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(nr);
                f.bodyBuf.putStr(isInc ? " = fadd." : " = fsub.");
                f.bodyBuf.putStr(pirScalarType(pe.e1.type));
                f.bodyBuf.putChar(' '); f.bodyBuf.putReg(oldv.reg); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(one); f.bodyBuf.putNl();
            }
            else
            {
                int one = emitConstInt(pirScalarType(pe.e1.type), 1);
                nr = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(nr);
                f.bodyBuf.putStr(isInc ? " = add." : " = sub.");
                f.bodyBuf.putStr(pirScalarType(pe.e1.type));
                f.bodyBuf.putChar(' '); f.bodyBuf.putReg(oldv.reg); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(one); f.bodyBuf.putNl();
            }
            PirVal nv;
            nv.reg = nr; nv.type = pe.e1.type; nv.isAddr = false;
            emitStoreToAddr(addr, nv, pe.e1.type);
            return oldv;
        }

        // Calls, New, Assert, Throw, Halt, Remove
        if (auto cal = e.isCallExp())
        {
            return emitCallExp(cal, false);
        }
        if (auto ne = e.isNewExp())
        {
            return emitNewExp(ne);
        }
        if (auto ase = e.isAssertExp())
        {
            PirVal cv = emitExpr(ase.e1);
            if (f.terminated) return res;
            int cb = emitCoerce(cv, Type.tbool);
            int lFail = f.freshLbl();
            int lOk = f.freshLbl();
            f.bodyBuf.putStr("    br "); f.bodyBuf.putReg(cb);
            f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lOk);
            f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lFail); f.bodyBuf.putNl();
            f.bodyBuf.putLbl(lFail); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            const(char)* fn = ase.loc.filename ? ase.loc.filename : "<unknown>";
            int fid = mod.internCString(fn);
            int fr = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(fr);
            f.bodyBuf.putStr(" = addr @__d_str_"); f.bodyBuf.putInt(cast(long)fid); f.bodyBuf.putNl();
            if (ase.msg !is null)
            {
                PirVal mv = emitExpr(ase.msg);
                if (!f.terminated)
                {
                    int msgSlice;
                    if (isSliceType(ase.msg.type))
                        msgSlice = mv.reg;
                    else if (isStaticArrayType(ase.msg.type))
                        msgSlice = emitCoerce(mv, Type.tstring);
                    else
                    {
                        int mp = emitCoerce(mv, Type.tvoidptr);
                        ensureRt("strlen", ".proc extern @strlen (%s: ptr) : i64, cc \"c\"");
                        int[1] sargs;
                        sargs[0] = mp;
                        int mlen = emitCallOrInvoke("strlen", 0, -1, sargs.ptr, 1, "i64");
                        msgSlice = emitMakeSlice(mlen, mp);
                    }
                    int fileSlice = emitMakeSlice(emitConstInt("i64", cast(long)strlen(fn)), fr);
                    ensureRt("_d_assert_msg", ".proc extern @_d_assert_msg (%msg: byval(@__d_slice), %file: byval(@__d_slice), %line: i32 zeroext) : void, cc \"c\", noreturn");
                    int[3] aargs;
                    aargs[0] = msgSlice;
                    aargs[1] = fileSlice;
                    aargs[2] = emitConstInt("i32", cast(long)ase.loc.linnum);
                    emitCallOrInvoke("_d_assert_msg", 0, -1, aargs.ptr, 3, "void");
                    f.bodyBuf.putStr("    unreachable\n");
                }
            }
            else
            {
                ensureRt("_d_assertp", ".proc extern @_d_assertp (%file: ptr, %line: i32 zeroext) : void, cc \"c\", noreturn");
                int[2] aargs;
                aargs[0] = fr;
                aargs[1] = emitConstInt("i32", cast(long)ase.loc.linnum);
                emitCallOrInvoke("_d_assertp", 0, -1, aargs.ptr, 2, "void");
                f.bodyBuf.putStr("    unreachable\n");
            }
            f.bodyBuf.putLbl(lOk); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            return res;
        }
        if (e.isHaltExp() !is null)
        {
            f.bodyBuf.putStr("    trap\n");
            f.terminated = true;
            return res;
        }
        if (auto te = e.isThrowExp())
        {
            PirVal obj = emitExpr(te.e1);
            if (f.terminated) return res;
            ensureRt("_d_throw", ".proc extern @_d_throw (%obj: ptr) : void, cc \"c\"");
            int[1] targs;
            targs[0] = emitCoerce(obj, Type.tvoidptr);
            emitCallOrInvoke("_d_throw", 0, -1, targs.ptr, 1, "void");
            f.bodyBuf.putStr("    unreachable\n");
            f.terminated = true;
            return res;
        }
        if (auto rme = e.isRemoveExp())
        {
            auto taa = baseTypeOf(rme.e1.type).isTypeAArray();
            Type kt = taa ? taa.index : Type.tint32;
            long ksz = typeSize(kt);
            int kkind = aaKeyKind(kt);
            ensureRt("_d_aa_del", ".proc extern @_d_aa_del (%aa: ptr, %k: ptr, %ks: i64, %kk: i32 signext) : i32, cc \"c\", signext");
            PirVal av = emitExpr(rme.e1);
            if (f.terminated) return res;
            PirVal kv = emitExpr(rme.e2);
            if (f.terminated) return res;
            int kaddr = kv.isAddr ? kv.reg : emitAllocaScalar(kt);
            if (!kv.isAddr) emitStoreToAddr(kaddr, kv, kt);
            int[4] dargs;
            dargs[0] = av.reg;
            dargs[1] = kaddr;
            dargs[2] = emitConstInt("i64", ksz);
            dargs[3] = emitConstInt("i32", kkind);
            int dr = emitCallOrInvoke("_d_aa_del", 0, -1, dargs.ptr, 4, "i32");
            int r = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
            f.bodyBuf.putStr(" = cmp_ne.i32 "); f.bodyBuf.putReg(dr); f.bodyBuf.putStr(", 0\n");
            res.reg = r;
            return res;
        }

        // Binary operations (arithmetic, bitwise, shifts, comparisons, equality, identity)
        if (auto be = e.isBinExp())
        {
            return emitBinExp(be);
        }

        // Fallback: valid zero value for non-void expressions
        if (!isVoidType(e.type))
        {
            if (isAggValueType(e.type))
            {
                int slot = emitAllocaBytes(typeSize(e.type), typeAlign(e.type));
                emitZeroMem(slot, typeSize(e.type), typeAlign(e.type));
                res.reg = slot;
                res.isAddr = true;
            }
            else if (isPointerLikeType(e.type))
            {
                res.reg = emitConstNull();
            }
            else if (isFloatType(e.type))
            {
                res.reg = emitConstFloat(e.type, 0.0);
            }
            else
            {
                res.reg = emitConstInt(pirScalarType(e.type), 0);
            }
        }
        return res;
    }

    bool structHasPadding(StructDeclaration sd)
    {
        if (!sd || sd.isUnionDeclaration())
            return false;
        long covered = 0;
        long lastOff = -1;
        for (size_t i = 0; i < sd.fields.length; i++)
        {
            VarDeclaration fld = sd.fields[i];
            if (!fld || !fld.type)
                continue;
            long fsz = typeSize(fld.type);
            if (fsz <= 0)
                continue;
            if (fld.overlapped && cast(long)fld.offset == lastOff)
                continue;
            if (cast(long)fld.offset > covered)
                return true;
            long end = cast(long)fld.offset + fsz;
            if (end > covered)
                covered = end;
            lastOff = cast(long)fld.offset;
        }
        return covered < cast(long)sd.structsize;
    }

    bool typeNeedsElementwiseEq(Type t)
    {
        if (!t)
            return false;
        Type bt = baseTypeOf(t);
        if (!bt)
            return false;
        if (isFloatType(bt) || isComplexType(bt))
            return true;
        if (isSliceType(bt))
            return true;
        if (auto tsa = bt.isTypeSArray())
            return typeNeedsElementwiseEq(tsa.next);
        if (auto ts = bt.isTypeStruct())
        {
            StructDeclaration sd = ts.sym;
            if (!sd || sd.isUnionDeclaration())
                return false;
            if (sd.xeq !is null || !sd.hasIdentityEquals || structHasPadding(sd))
                return true;
            for (size_t i = 0; i < sd.fields.length; i++)
            {
                VarDeclaration fld = sd.fields[i];
                if (fld && !fld.overlapped && typeNeedsElementwiseEq(fld.type))
                    return true;
            }
            return false;
        }
        return false;
    }

    const(char)* enqueueStructEqHelper(StructDeclaration sd, bool isIdent)
    {
        PirBuf sb;
        sb.putStr(isIdent ? "__d_sis_" : "__d_seq_");
        appendDsymbolChain(sb, sd);
        int ex = structEqEmitted.find(sb.data, sb.len);
        if (ex >= 0)
        {
            sb.destroy();
            return structEqEmitted.items[ex].key;
        }
        char* sym = dupBufStr(sb);
        structEqEmitted.addStr(sym, null, 1);
        mod.markDefined(sym);
        if (structEqQueueLen >= structEqQueueCap)
        {
            size_t ncap = structEqQueueCap < 16 ? 16 : structEqQueueCap * 2;
            structEqQueue = cast(StructEqHelper*)realloc(structEqQueue, ncap * StructEqHelper.sizeof);
            structEqQueueCap = ncap;
        }
        structEqQueue[structEqQueueLen].sd = sd;
        structEqQueue[structEqQueueLen].isIdent = isIdent;
        structEqQueue[structEqQueueLen].sym = sym;
        structEqQueueLen += 1;
        return sym;
    }

    void emitStructEqHelper(StructEqHelper h)
    {
        f.reset(null);
        int aReg = f.freshReg();
        f.bodyBuf.putStr("    "); f.bodyBuf.putReg(aReg); f.bodyBuf.putStr(" = copy.ptr %a\n");
        int bReg = f.freshReg();
        f.bodyBuf.putStr("    "); f.bodyBuf.putReg(bReg); f.bodyBuf.putStr(" = copy.ptr %b\n");

        StructDeclaration sd = h.sd;
        if (!sd || sd.fields.length == 0)
        {
            int one = emitConstInt("i8", 1);
            f.bodyBuf.putStr("    ret "); f.bodyBuf.putReg(one); f.bodyBuf.putNl();
        }
        else
        {
            int resSlot = emitAllocaScalar(Type.tbool);
            int z0 = emitConstInt("i8", 0);
            f.bodyBuf.putStr("    store.i8 "); f.bodyBuf.putReg(z0); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(resSlot); f.bodyBuf.putStr(", align 1\n");
            int lDone = f.freshLbl();
            for (size_t i = 0; i < sd.fields.length; i++)
            {
                VarDeclaration fld = sd.fields[i];
                if (!fld || !fld.type || isVoidType(fld.type) || typeSize(fld.type) == 0)
                    continue;
                if (fld is sd.vthis || fld is sd.vthis2)
                    continue;
                int fa1 = emitPtrOffset(aReg, cast(long)fld.offset);
                int fa2 = emitPtrOffset(bReg, cast(long)fld.offset);
                PirVal fv1 = emitLoadFromAddr(fa1, fld.type);
                PirVal fv2 = emitLoadFromAddr(fa2, fld.type);
                int feq = emitValueEq(fv1, fld.type, fv2, fld.type, h.isIdent);
                int lNext = f.freshLbl();
                f.bodyBuf.putStr("    br "); f.bodyBuf.putReg(feq); f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lNext); f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lDone); f.bodyBuf.putNl();
                f.bodyBuf.putLbl(lNext); f.bodyBuf.putStr(":\n");
            }
            int one = emitConstInt("i8", 1);
            f.bodyBuf.putStr("    store.i8 "); f.bodyBuf.putReg(one); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(resSlot); f.bodyBuf.putStr(", align 1\n");
            f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lDone); f.bodyBuf.putNl();
            f.bodyBuf.putLbl(lDone); f.bodyBuf.putStr(":\n");
            int r = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r); f.bodyBuf.putStr(" = load.i8 "); f.bodyBuf.putReg(resSlot); f.bodyBuf.putStr(", align 1\n");
            f.bodyBuf.putStr("    ret "); f.bodyBuf.putReg(r); f.bodyBuf.putNl();
        }

        mod.funcBuf.putStr(".proc ");
        mod.funcBuf.putPirSym(h.sym);
        mod.funcBuf.putStr(" (%a: ptr, %b: ptr) : i8, cc \"internal\"\nentry:\n");
        if (f.entryBuf.len > 0)
            mod.funcBuf.putBytes(f.entryBuf.data, f.entryBuf.len);
        if (f.bodyBuf.len > 0)
            mod.funcBuf.putBytes(f.bodyBuf.data, f.bodyBuf.len);
        mod.funcBuf.putStr(".endproc\n\n");
    }

    // Emits equality/identity check between two already-evaluated values, returning i8 (0 or 1).
    int emitValueEq(PirVal v1, Type lt, PirVal v2, Type rt, bool isIdent)
    {
        // Slice / Static array equality
        if (isSliceType(lt) || isSliceType(rt) || isStaticArrayType(lt) || isStaticArrayType(rt))
        {
            Type st = isSliceType(lt) ? lt : (isSliceType(rt) ? rt : lt);
            int s1 = emitCoerce(v1, isSliceType(lt) ? lt : (isSliceType(rt) ? rt : st));
            int s2 = emitCoerce(v2, isSliceType(rt) ? rt : (isSliceType(lt) ? lt : st));
            if (isStaticArrayType(lt) && !isSliceType(rt))
            {
                auto tsa = baseTypeOf(lt).isTypeSArray();
                long dim = tsa && tsa.dim ? cast(long)tsa.dim.toInteger() : 0;
                s1 = emitMakeSlice(emitConstInt("i64", dim), v1.reg);
            }
            if (isStaticArrayType(rt) && !isSliceType(lt))
            {
                auto tsa = baseTypeOf(rt).isTypeSArray();
                long dim = tsa && tsa.dim ? cast(long)tsa.dim.toInteger() : 0;
                s2 = emitMakeSlice(emitConstInt("i64", dim), v2.reg);
            }
            int l1 = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(l1); f.bodyBuf.putStr(" = load.i64 "); f.bodyBuf.putReg(s1); f.bodyBuf.putStr(", align 8\n");
            int p1s = emitPtrOffset(s1, 8);
            int p1 = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(p1); f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(p1s); f.bodyBuf.putStr(", align 8\n");
            int l2 = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(l2); f.bodyBuf.putStr(" = load.i64 "); f.bodyBuf.putReg(s2); f.bodyBuf.putStr(", align 8\n");
            int p2s = emitPtrOffset(s2, 8);
            int p2 = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(p2); f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(p2s); f.bodyBuf.putStr(", align 8\n");

            if (isIdent && (isSliceType(lt) || isSliceType(rt)))
            {
                int leq = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(leq); f.bodyBuf.putStr(" = cmp_eq.i64 "); f.bodyBuf.putReg(l1); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(l2); f.bodyBuf.putNl();
                int peq = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(peq); f.bodyBuf.putStr(" = cmp_eq.ptr "); f.bodyBuf.putReg(p1); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(p2); f.bodyBuf.putNl();
                int both = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(both); f.bodyBuf.putStr(" = and.i8 "); f.bodyBuf.putReg(leq); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(peq); f.bodyBuf.putNl();
                return both;
            }
            Type et = elemTypeOf(st);
            long esz = typeSize(et);
            if (esz < 1) esz = 1;
            if (!isIdent && typeNeedsElementwiseEq(et))
            {
                int resSlot = emitAllocaScalar(Type.tbool);
                int z0 = emitConstInt("i8", 0);
                f.bodyBuf.putStr("    store.i8 "); f.bodyBuf.putReg(z0); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(resSlot); f.bodyBuf.putStr(", align 1\n");
                int leq = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(leq); f.bodyBuf.putStr(" = cmp_eq.i64 "); f.bodyBuf.putReg(l1); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(l2); f.bodyBuf.putNl();
                int lLoopInit = f.freshLbl();
                int lLoopCond = f.freshLbl();
                int lLoopBody = f.freshLbl();
                int lMatch = f.freshLbl();
                int lDone = f.freshLbl();
                f.bodyBuf.putStr("    br "); f.bodyBuf.putReg(leq); f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lLoopInit); f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lDone); f.bodyBuf.putNl();
                f.bodyBuf.putLbl(lLoopInit); f.bodyBuf.putStr(":\n");
                int idxSlot = emitAllocaScalar(Type.tsize_t);
                int i0 = emitConstInt("i64", 0);
                f.bodyBuf.putStr("    store.i64 "); f.bodyBuf.putReg(i0); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(idxSlot); f.bodyBuf.putStr(", align 8\n");
                f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lLoopCond); f.bodyBuf.putNl();
                f.bodyBuf.putLbl(lLoopCond); f.bodyBuf.putStr(":\n");
                int ci = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(ci); f.bodyBuf.putStr(" = load.i64 "); f.bodyBuf.putReg(idxSlot); f.bodyBuf.putStr(", align 8\n");
                int more = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(more); f.bodyBuf.putStr(" = cmp_lt_u.i64 "); f.bodyBuf.putReg(ci); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(l1); f.bodyBuf.putNl();
                f.bodyBuf.putStr("    br "); f.bodyBuf.putReg(more); f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lLoopBody); f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lMatch); f.bodyBuf.putNl();
                f.bodyBuf.putLbl(lLoopBody); f.bodyBuf.putStr(":\n");
                int ea1 = emitPtrOffsetReg(p1, ci, esz);
                int ea2 = emitPtrOffsetReg(p2, ci, esz);
                PirVal ev1 = emitLoadFromAddr(ea1, et);
                PirVal ev2 = emitLoadFromAddr(ea2, et);
                int eeq = emitValueEq(ev1, et, ev2, et, isIdent);
                int lNext = f.freshLbl();
                f.bodyBuf.putStr("    br "); f.bodyBuf.putReg(eeq); f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lNext); f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lDone); f.bodyBuf.putNl();
                f.bodyBuf.putLbl(lNext); f.bodyBuf.putStr(":\n");
                int ni = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(ni); f.bodyBuf.putStr(" = add.i64 "); f.bodyBuf.putReg(ci); f.bodyBuf.putStr(", 1\n");
                f.bodyBuf.putStr("    store.i64 "); f.bodyBuf.putReg(ni); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(idxSlot); f.bodyBuf.putStr(", align 8\n");
                f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lLoopCond); f.bodyBuf.putNl();
                f.bodyBuf.putLbl(lMatch); f.bodyBuf.putStr(":\n");
                int one = emitConstInt("i8", 1);
                f.bodyBuf.putStr("    store.i8 "); f.bodyBuf.putReg(one); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(resSlot); f.bodyBuf.putStr(", align 1\n");
                f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lDone); f.bodyBuf.putNl();
                f.bodyBuf.putLbl(lDone); f.bodyBuf.putStr(":\n");
                int r = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r); f.bodyBuf.putStr(" = load.i8 "); f.bodyBuf.putReg(resSlot); f.bodyBuf.putStr(", align 1\n");
                return r;
            }
            ensureRt("_d_arrayeq", ".proc extern @_d_arrayeq (%es: i64, %a: ptr, %al: i64, %b: ptr, %bl: i64) : i32, cc \"c\", signext");
            int[5] eqargs;
            eqargs[0] = emitConstInt("i64", esz);
            eqargs[1] = p1; eqargs[2] = l1;
            eqargs[3] = p2; eqargs[4] = l2;
            int eq = emitCallOrInvoke("_d_arrayeq", 0, -1, eqargs.ptr, 5, "i32");
            int r = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
            f.bodyBuf.putStr(" = cmp_ne.i32 "); f.bodyBuf.putReg(eq); f.bodyBuf.putStr(", 0\n");
            return r;
        }

        // Struct equality (field-wise for structs with padding or non-trivial fields!)
        if (isStructType(lt) && isStructType(rt))
        {
            StructDeclaration sd = baseTypeOf(lt).isTypeStruct().sym;
            if (sd && !sd.isUnionDeclaration())
            {
                bool hasOverlapped = false;
                for (size_t i = 0; i < sd.fields.length; i++)
                {
                    if (sd.fields[i] && sd.fields[i].overlapped)
                    {
                        hasOverlapped = true;
                        break;
                    }
                }
                if (!hasOverlapped && (structHasPadding(sd) || (!isIdent && typeNeedsElementwiseEq(lt))))
                {
                    if (sd.fields.length == 0)
                        return emitConstInt("i8", 1);
                    const(char)* hsym = enqueueStructEqHelper(sd, isIdent);
                    int[2] hargs;
                    hargs[0] = v1.reg;
                    hargs[1] = v2.reg;
                    return emitCallOrInvoke(hsym, 0, -1, hargs.ptr, 2, "i8");
                }
            }
        }

        // Complex equality
        if (isComplexType(lt) && isComplexType(rt))
        {
            Type ft = (baseTypeOf(lt).ty == TY.Tcomplex32 && baseTypeOf(rt).ty == TY.Tcomplex32) ? Type.tfloat32 : Type.tfloat64;
            long fsz1 = (baseTypeOf(lt).ty == TY.Tcomplex32) ? 4 : 8;
            long fsz2 = (baseTypeOf(rt).ty == TY.Tcomplex32) ? 4 : 8;
            Type ft1 = (fsz1 == 4) ? Type.tfloat32 : Type.tfloat64;
            Type ft2 = (fsz2 == 4) ? Type.tfloat32 : Type.tfloat64;
            PirVal re1 = emitLoadFromAddr(v1.reg, ft1);
            PirVal re2 = emitLoadFromAddr(v2.reg, ft2);
            PirVal im1 = emitLoadFromAddr(emitPtrOffset(v1.reg, fsz1), ft1);
            PirVal im2 = emitLoadFromAddr(emitPtrOffset(v2.reg, fsz2), ft2);
            int eqRe = emitValueEq(re1, ft, re2, ft, isIdent);
            int eqIm = emitValueEq(im1, ft, im2, ft, isIdent);
            int both = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(both); f.bodyBuf.putStr(" = and.i8 "); f.bodyBuf.putReg(eqRe); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(eqIm); f.bodyBuf.putNl();
            return both;
        }

        // Union / Delegate / other aggregate bytewise equality
        if (isAggValueType(lt) && isAggValueType(rt))
        {
            long sz = typeSize(lt);
            ensureRt("memcmp", ".proc extern @memcmp (%a: ptr, %b: ptr, %n: i64) : i32, cc \"c\", signext");
            int[3] margs;
            margs[0] = v1.reg;
            margs[1] = v2.reg;
            margs[2] = emitConstInt("i64", sz);
            int c = emitCallOrInvoke("memcmp", 0, -1, margs.ptr, 3, "i32");
            int r = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
            f.bodyBuf.putStr(" = cmp_eq.i32 "); f.bodyBuf.putReg(c); f.bodyBuf.putStr(", 0\n");
            return r;
        }

        // Pointer / Class / AA / Null equality
        if (isPointerLikeType(lt) || isPointerLikeType(rt))
        {
            int r1 = emitCoerce(v1, Type.tvoidptr);
            int r2 = emitCoerce(v2, Type.tvoidptr);
            int r = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
            f.bodyBuf.putStr(" = cmp_eq.ptr "); f.bodyBuf.putReg(r1); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(r2); f.bodyBuf.putNl();
            return r;
        }

        // Float equality & identity
        if (isFloatType(lt) || isFloatType(rt))
        {
            Type ct = (isFloat32Type(lt) && isFloat32Type(rt)) ? Type.tfloat32 : Type.tfloat64;
            int r1 = emitCoerce(v1, ct);
            int r2 = emitCoerce(v2, ct);
            if (isIdent)
            {
                const(char)* ity = isFloat32Type(ct) ? "i32" : "i64";
                int b1 = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(b1);
                f.bodyBuf.putStr(" = bitcast."); f.bodyBuf.putStr(ity);
                f.bodyBuf.putChar(' '); f.bodyBuf.putReg(r1); f.bodyBuf.putNl();
                int b2 = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(b2);
                f.bodyBuf.putStr(" = bitcast."); f.bodyBuf.putStr(ity);
                f.bodyBuf.putChar(' '); f.bodyBuf.putReg(r2); f.bodyBuf.putNl();
                int r = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
                f.bodyBuf.putStr(" = cmp_eq."); f.bodyBuf.putStr(ity);
                f.bodyBuf.putChar(' '); f.bodyBuf.putReg(b1); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(b2); f.bodyBuf.putNl();
                return r;
            }
            int r = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
            f.bodyBuf.putStr(" = fcmp_oeq."); f.bodyBuf.putStr(pirScalarType(ct));
            f.bodyBuf.putChar(' '); f.bodyBuf.putReg(r1); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(r2); f.bodyBuf.putNl();
            return r;
        }

        // Integer equality
        Type ct = commonCmpIntType(lt, rt);
        int r1 = emitCoerce(v1, ct);
        int r2 = emitCoerce(v2, ct);
        int r = f.freshReg();
        f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
        f.bodyBuf.putStr(" = cmp_eq."); f.bodyBuf.putStr(pirScalarType(ct));
        f.bodyBuf.putChar(' '); f.bodyBuf.putReg(r1); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(r2); f.bodyBuf.putNl();
        return r;
    }

    PirVal emitBinExp(BinExp be)
    {
        PirVal res;
        res.reg = -1;
        res.type = be.type;
        res.isAddr = false;
        EXP op = be.op;

        // Equality & Identity
        if (op == EXP.equal || op == EXP.notEqual || op == EXP.identity || op == EXP.notIdentity)
        {
            bool isNeg = (op == EXP.notEqual || op == EXP.notIdentity);
            bool isIdent = (op == EXP.identity || op == EXP.notIdentity);
            PirVal v1 = emitExpr(be.e1);
            if (f.terminated) return res;
            PirVal v2 = emitExpr(be.e2);
            if (f.terminated) return res;
            int eq = emitValueEq(v1, be.e1.type, v2, be.e2.type, isIdent);
            if (isNeg)
            {
                int nr = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(nr);
                f.bodyBuf.putStr(" = cmp_eq.i8 "); f.bodyBuf.putReg(eq); f.bodyBuf.putStr(", 0\n");
                res.reg = nr;
            }
            else
            {
                res.reg = eq;
            }
            return res;
        }

        // Ordering comparisons: `<`, `<=`, `>`, `>=`
        if (op == EXP.lessThan || op == EXP.lessOrEqual || op == EXP.greaterThan || op == EXP.greaterOrEqual)
        {
            PirVal v1 = emitExpr(be.e1);
            if (f.terminated) return res;
            PirVal v2 = emitExpr(be.e2);
            if (f.terminated) return res;
            Type lt = be.e1.type;
            Type rt = be.e2.type;

            if ((isSliceType(lt) || isStaticArrayType(lt)) && (isSliceType(rt) || isStaticArrayType(rt)))
            {
                Type et = elemTypeOf(lt);
                long esz = typeSize(et);
                if (esz < 1) esz = 1;
                int cmpKind = 0;
                Type ebt = baseTypeOf(et);
                if (ebt)
                {
                    if (ebt.ty == TY.Tint8) cmpKind = 1;
                    else if (ebt.ty == TY.Tuns16 || ebt.ty == TY.Twchar) cmpKind = 2;
                    else if (ebt.ty == TY.Tint16) cmpKind = 3;
                    else if (ebt.ty == TY.Tuns32 || ebt.ty == TY.Tdchar) cmpKind = 4;
                    else if (ebt.ty == TY.Tint32) cmpKind = 5;
                    else if (ebt.ty == TY.Tuns64) cmpKind = 6;
                    else if (ebt.ty == TY.Tint64) cmpKind = 7;
                    else if (ebt.ty == TY.Tfloat32 || ebt.ty == TY.Timaginary32) cmpKind = 8;
                    else if (ebt.ty == TY.Tfloat64 || ebt.ty == TY.Tfloat80 ||
                             ebt.ty == TY.Timaginary64 || ebt.ty == TY.Timaginary80) cmpKind = 9;
                }
                int l1 = -1;
                int p1 = -1;
                if (isSliceType(lt))
                {
                    l1 = f.freshReg(); f.bodyBuf.putStr("    "); f.bodyBuf.putReg(l1); f.bodyBuf.putStr(" = load.i64 "); f.bodyBuf.putReg(v1.reg); f.bodyBuf.putStr(", align 8\n");
                    p1 = f.freshReg(); f.bodyBuf.putStr("    "); f.bodyBuf.putReg(p1); f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(emitPtrOffset(v1.reg, 8)); f.bodyBuf.putStr(", align 8\n");
                }
                else
                {
                    auto tsa1 = baseTypeOf(lt).isTypeSArray();
                    long dim1 = tsa1 && tsa1.dim ? cast(long)tsa1.dim.toInteger() : 0;
                    l1 = emitConstInt("i64", dim1);
                    p1 = v1.reg;
                }
                int l2 = -1;
                int p2 = -1;
                if (isSliceType(rt))
                {
                    l2 = f.freshReg(); f.bodyBuf.putStr("    "); f.bodyBuf.putReg(l2); f.bodyBuf.putStr(" = load.i64 "); f.bodyBuf.putReg(v2.reg); f.bodyBuf.putStr(", align 8\n");
                    p2 = f.freshReg(); f.bodyBuf.putStr("    "); f.bodyBuf.putReg(p2); f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(emitPtrOffset(v2.reg, 8)); f.bodyBuf.putStr(", align 8\n");
                }
                else
                {
                    auto tsa2 = baseTypeOf(rt).isTypeSArray();
                    long dim2 = tsa2 && tsa2.dim ? cast(long)tsa2.dim.toInteger() : 0;
                    l2 = emitConstInt("i64", dim2);
                    p2 = v2.reg;
                }
                ensureRt("_d_arraycmp_typed", ".proc extern @_d_arraycmp_typed (%kind: i32 signext, %es: i64, %a: ptr, %al: i64, %b: ptr, %bl: i64) : i32, cc \"c\", signext");
                int[6] cargs;
                cargs[0] = emitConstInt("i32", cast(long)cmpKind);
                cargs[1] = emitConstInt("i64", esz);
                cargs[2] = p1; cargs[3] = l1;
                cargs[4] = p2; cargs[5] = l2;
                int c = emitCallOrInvoke("_d_arraycmp_typed", 0, -1, cargs.ptr, 6, "i32");
                // _d_arraycmp_typed returns -1 (lt), 0 (eq), 1 (gt), or 2 (unordered / NaN).
                int r = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
                if (op == EXP.lessThan)
                {
                    f.bodyBuf.putStr(" = cmp_eq.i32 "); f.bodyBuf.putReg(c); f.bodyBuf.putStr(", -1\n");
                }
                else if (op == EXP.lessOrEqual)
                {
                    f.bodyBuf.putStr(" = cmp_le_s.i32 "); f.bodyBuf.putReg(c); f.bodyBuf.putStr(", 0\n");
                }
                else if (op == EXP.greaterThan)
                {
                    f.bodyBuf.putStr(" = cmp_eq.i32 "); f.bodyBuf.putReg(c); f.bodyBuf.putStr(", 1\n");
                }
                else
                {
                    f.bodyBuf.putStr(" = cmp_le_u.i32 "); f.bodyBuf.putReg(c); f.bodyBuf.putStr(", 1\n");
                }
                res.reg = r;
                return res;
            }
            if (isPointerLikeType(lt) || isPointerLikeType(rt))
            {
                int r1 = emitCoerce(v1, Type.tvoidptr);
                int r2 = emitCoerce(v2, Type.tvoidptr);
                const(char)* cc = op == EXP.lessThan ? "cmp_lt_u.ptr " :
                                  op == EXP.lessOrEqual ? "cmp_le_u.ptr " :
                                  op == EXP.greaterThan ? "cmp_gt_u.ptr " : "cmp_ge_u.ptr ";
                int r = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r); f.bodyBuf.putStr(" = "); f.bodyBuf.putStr(cc);
                f.bodyBuf.putReg(r1); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(r2); f.bodyBuf.putNl();
                res.reg = r;
                return res;
            }
            if (isFloatType(lt) || isFloatType(rt))
            {
                Type ct = (isFloat32Type(lt) && isFloat32Type(rt)) ? Type.tfloat32 : Type.tfloat64;
                int r1 = emitCoerce(v1, ct);
                int r2 = emitCoerce(v2, ct);
                const(char)* cc = op == EXP.lessThan ? "fcmp_olt." :
                                  op == EXP.lessOrEqual ? "fcmp_ole." :
                                  op == EXP.greaterThan ? "fcmp_ogt." : "fcmp_oge.";
                int r = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r); f.bodyBuf.putStr(" = "); f.bodyBuf.putStr(cc);
                f.bodyBuf.putStr(pirScalarType(ct));
                f.bodyBuf.putChar(' '); f.bodyBuf.putReg(r1); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(r2); f.bodyBuf.putNl();
                res.reg = r;
                return res;
            }
            Type ct = commonCmpIntType(lt, rt);
            bool uns = isUnsignedIntType(ct);
            int r1 = emitCoerce(v1, ct);
            int r2 = emitCoerce(v2, ct);
            const(char)* cc = op == EXP.lessThan ? (uns ? "cmp_lt_u." : "cmp_lt_s.") :
                              op == EXP.lessOrEqual ? (uns ? "cmp_le_u." : "cmp_le_s.") :
                              op == EXP.greaterThan ? (uns ? "cmp_gt_u." : "cmp_gt_s.") :
                                                      (uns ? "cmp_ge_u." : "cmp_ge_s.");
            int r = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r); f.bodyBuf.putStr(" = "); f.bodyBuf.putStr(cc);
            f.bodyBuf.putStr(pirScalarType(ct));
            f.bodyBuf.putChar(' '); f.bodyBuf.putReg(r1); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(r2); f.bodyBuf.putNl();
            res.reg = r;
            return res;
        }

        // Pointer arithmetic: `ptr + int`, `int + ptr`, `ptr - int`, `ptr - ptr`
        if ((op == EXP.add || op == EXP.min) && isPointerLikeType(be.e1.type))
        {
            PirVal v1 = emitExpr(be.e1);
            if (f.terminated) return res;
            PirVal v2 = emitExpr(be.e2);
            if (f.terminated) return res;
            if (op == EXP.min && isPointerLikeType(be.e2.type))
            {
                int i1 = emitCoerce(v1, Type.tint64);
                int i2 = emitCoerce(v2, Type.tint64);
                int diff = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(diff);
                f.bodyBuf.putStr(" = sub.i64 "); f.bodyBuf.putReg(i1); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(i2); f.bodyBuf.putNl();
                // Note: DMD semantic already wraps `ptr - ptr` in `DivExp(..., stride)`!
                res.reg = diff;
                return res;
            }
            int idx64 = emitCoerce(v2, Type.tint64);
            if (op == EXP.min)
            {
                int neg = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(neg);
                f.bodyBuf.putStr(" = neg.i64 "); f.bodyBuf.putReg(idx64); f.bodyBuf.putNl();
                idx64 = neg;
            }
            // Note: DMD `scaleFactor()` already multiplied `be.e2` by `stride`!
            res.reg = emitPtrOffsetReg(v1.reg, idx64, 1);
            return res;
        }
        if (op == EXP.add && isPointerLikeType(be.e2.type))
        {
            PirVal v1 = emitExpr(be.e1);
            if (f.terminated) return res;
            PirVal v2 = emitExpr(be.e2);
            if (f.terminated) return res;
            int idx64 = emitCoerce(v1, Type.tint64);
            // Note: DMD `scaleFactor()` already multiplied `be.e1` by `stride`!
            res.reg = emitPtrOffsetReg(v2.reg, idx64, 1);
            return res;
        }

        // Standard numeric binary ops
        PirVal v1 = emitExpr(be.e1);
        if (f.terminated) return res;
        PirVal v2 = emitExpr(be.e2);
        if (f.terminated) return res;
        res.reg = emitScalarBinOp(op, be.type, v1, v2);
        return res;
    }

    Type commonCmpIntType(Type lt, Type rt)
    {
        int lb = intBitWidth(lt);
        int rb = intBitWidth(rt);
        int mb = lb > rb ? lb : rb;
        if (mb < 32) mb = 32;
        bool uns = (lb == mb && isUnsignedIntType(lt)) || (rb == mb && isUnsignedIntType(rt));
        if (mb == 64) return uns ? Type.tuns64 : Type.tint64;
        return uns ? Type.tuns32 : Type.tint32;
    }

    int emitScalarBinOp(EXP op, Type resType, PirVal v1, PirVal v2)
    {
        int r1 = emitCoerce(v1, resType);
        int r2 = emitCoerce(v2, resType);
        const(char)* st = pirScalarType(resType);

        if (op == EXP.pow)
        {
            ensureRt("pow", ".proc extern @pow (%x: f64, %y: f64) : f64, cc \"c\"");
            int[2] pargs;
            pargs[0] = emitCoerce(v1, Type.tfloat64);
            pargs[1] = emitCoerce(v2, Type.tfloat64);
            int pr = emitCallOrInvoke("pow", 0, -1, pargs.ptr, 2, "f64");
            PirVal pv; pv.reg = pr; pv.type = Type.tfloat64; pv.isAddr = false;
            return emitCoerce(pv, resType);
        }

        if (isFloatType(resType))
        {
            if (op == EXP.mod)
            {
                ensureRt("fmod", ".proc extern @fmod (%x: f64, %y: f64) : f64, cc \"c\"");
                int[2] fargs;
                fargs[0] = emitCoerce(v1, Type.tfloat64);
                fargs[1] = emitCoerce(v2, Type.tfloat64);
                int fr = emitCallOrInvoke("fmod", 0, -1, fargs.ptr, 2, "f64");
                PirVal fv; fv.reg = fr; fv.type = Type.tfloat64; fv.isAddr = false;
                return emitCoerce(fv, resType);
            }
            const(char)* fop = op == EXP.add ? "fadd." :
                               op == EXP.min ? "fsub." :
                               op == EXP.mul ? "fmul." : "fdiv.";
            int r = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r); f.bodyBuf.putStr(" = "); f.bodyBuf.putStr(fop);
            f.bodyBuf.putStr(st); f.bodyBuf.putChar(' '); f.bodyBuf.putReg(r1); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(r2); f.bodyBuf.putNl();
            return r;
        }

        bool uns = isUnsignedIntType(resType);
        const(char)* iop = op == EXP.add ? "add." :
                           op == EXP.min ? "sub." :
                           op == EXP.mul ? "mul." :
                           op == EXP.div ? (uns ? "div_u." : "div_s.") :
                           op == EXP.mod ? (uns ? "rem_u." : "rem_s.") :
                           op == EXP.and ? "and." :
                           op == EXP.or  ? "or." :
                           op == EXP.xor ? "xor." :
                           op == EXP.leftShift ? "shl." :
                           op == EXP.rightShift ? (uns ? "shr." : "sar.") :
                           op == EXP.unsignedRightShift ? "shr." : "add.";
        int r = f.freshReg();
        f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r); f.bodyBuf.putStr(" = "); f.bodyBuf.putStr(iop);
        f.bodyBuf.putStr(st); f.bodyBuf.putChar(' '); f.bodyBuf.putReg(r1); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(r2);
        f.bodyBuf.putNl();
        return r;
    }

    PirVal emitBinAssignExp(BinAssignExp bae)
    {
        // DMD wraps narrow integer / float LHS of compound assignments in a
        // promoting CastExp (e.g. `cast(int)this.bitFields |= mask`). Unwrap it
        // so we load from and store back to the real lvalue!
        Expression lhsExp = bae.e1;
        Type calcHintTy = bae.e1.type;
        while (lhsExp)
        {
            auto ce = lhsExp.isCastExp();
            if (!ce) break;
            lhsExp = ce.e1;
        }
        Type lhsTy = lhsExp.type;
        int addr = emitLValue(lhsExp);
        if (f.terminated)
        {
            PirVal empty; empty.reg = -1; empty.type = lhsTy; empty.isAddr = false;
            return empty;
        }
        PirVal lhs = emitLoadFromAddr(addr, lhsTy);
        PirVal rhs = emitExpr(bae.e2);
        if (f.terminated)
        {
            PirVal empty; empty.reg = -1; empty.type = lhsTy; empty.isAddr = false;
            return empty;
        }
        EXP baseOp = EXP.add;
        if (bae.op == EXP.addAssign) baseOp = EXP.add;
        else if (bae.op == EXP.minAssign) baseOp = EXP.min;
        else if (bae.op == EXP.mulAssign) baseOp = EXP.mul;
        else if (bae.op == EXP.divAssign) baseOp = EXP.div;
        else if (bae.op == EXP.modAssign) baseOp = EXP.mod;
        else if (bae.op == EXP.powAssign) baseOp = EXP.pow;
        else if (bae.op == EXP.andAssign) baseOp = EXP.and;
        else if (bae.op == EXP.orAssign) baseOp = EXP.or;
        else if (bae.op == EXP.xorAssign) baseOp = EXP.xor;
        else if (bae.op == EXP.leftShiftAssign) baseOp = EXP.leftShift;
        else if (bae.op == EXP.rightShiftAssign) baseOp = EXP.rightShift;
        else if (bae.op == EXP.unsignedRightShiftAssign) baseOp = EXP.unsignedRightShift;

        int nr = 0;
        if ((baseOp == EXP.add || baseOp == EXP.min) && isPointerLikeType(lhsTy))
        {
            int idx64 = emitCoerce(rhs, Type.tint64);
            if (baseOp == EXP.min)
            {
                int neg = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(neg); f.bodyBuf.putStr(" = neg.i64 "); f.bodyBuf.putReg(idx64); f.bodyBuf.putNl();
                idx64 = neg;
            }
            // Note: DMD `scaleFactor()` already multiplied `bae.e2` by `stride`!
            nr = emitPtrOffsetReg(lhs.reg, idx64, 1);
        }
        else if (baseOp == EXP.unsignedRightShift && isIntLikeType(lhsTy))
        {
            // D spec: `lhs >>>= rhs` zero-extends from unsigned `lhsTy` width before shifting!
            int lbits = intBitWidth(lhsTy);
            PirVal ulhs = lhs;
            if (lbits == 8) ulhs.type = Type.tuns8;
            else if (lbits == 16) ulhs.type = Type.tuns16;
            else if (lbits == 32) ulhs.type = Type.tuns32;
            else ulhs.type = Type.tuns64;
            Type calcTy = (lbits == 64) ? Type.tuns64 : Type.tuns32;
            int raw = emitScalarBinOp(baseOp, calcTy, ulhs, rhs);
            PirVal rv; rv.reg = raw; rv.type = calcTy; rv.isAddr = false;
            nr = emitCoerce(rv, lhsTy);
        }
        else
        {
            Type calcTy = calcHintTy;
            if (isFloatType(lhsTy) || isFloatType(calcHintTy) || isFloatType(rhs.type))
            {
                if ((!isFloatType(calcHintTy) || isFloat32Type(calcHintTy)) &&
                    (!isFloatType(lhsTy) || isFloat32Type(lhsTy)) &&
                    (!isFloatType(rhs.type) || isFloat32Type(rhs.type)))
                    calcTy = Type.tfloat32;
                else
                    calcTy = Type.tfloat64;
            }
            else if (intBitWidth(calcTy) < 32)
            {
                calcTy = isUnsignedIntType(calcTy) ? Type.tuns32 : Type.tint32;
            }
            int raw = emitScalarBinOp(baseOp, calcTy, lhs, rhs);
            PirVal rv; rv.reg = raw; rv.type = calcTy; rv.isAddr = false;
            nr = emitCoerce(rv, lhsTy);
        }
        PirVal nv; nv.reg = nr; nv.type = lhsTy; nv.isAddr = false;
        emitStoreToAddr(addr, nv, lhsTy);
        return nv;
    }

    // ---------------------------------------------------------------------
    // Core Library Intrinsics (`core.bitop`, `core.checkedint`, `core.math`)
    // ---------------------------------------------------------------------

    bool isFuncInCoreModule(FuncDeclaration fd, const(char)* modName)
    {
        if (!fd || !fd.ident)
            return false;
        Dsymbol p = fd.toParent();
        if (!p)
            return false;
        Module m = p.isModule();
        if (!m || !m.md || !m.md.id)
            return false;
        if (m.md.packages.length != 1)
            return false;
        const(char)* pkg = m.md.packages[0].toChars();
        const(char)* mid = m.md.id.toChars();
        return pkg !is null && mid !is null && strcmp(pkg, "core") == 0 && strcmp(mid, modName) == 0;
    }

    bool tryEmitCoreIntrinsic(CallExp ce, FuncDeclaration targetFd, ref PirVal outVal)
    {
        if (!targetFd || !targetFd.ident || !ce.arguments)
            return false;
        const(char)* fn = targetFd.ident.toChars();
        size_t nArgs = ce.arguments.length;

        // core.bitop.{bsf, bsr, popcnt, bswap, rol, ror}
        if (isFuncInCoreModule(targetFd, "bitop"))
        {
            if (nArgs == 1 && (strcmp(fn, "bsf") == 0 || strcmp(fn, "bsr") == 0 ||
                               strcmp(fn, "popcnt") == 0 || strcmp(fn, "bswap") == 0))
            {
                Expression a0 = (*ce.arguments)[0];
                if (!a0 || !isIntLikeType(a0.type))
                    return false;
                int bits = intBitWidth(a0.type);
                if (bits != 32 && bits != 64)
                    return false;
                Type opTy = (bits == 64) ? Type.tuns64 : Type.tuns32;
                const(char)* st = (bits == 64) ? "i64" : "i32";
                int xr = emitCoerce(emitExpr(a0), opTy);

                if (strcmp(fn, "popcnt") == 0)
                {
                    int r = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
                    f.bodyBuf.putStr(" = popcnt."); f.bodyBuf.putStr(st);
                    f.bodyBuf.putChar(' '); f.bodyBuf.putReg(xr); f.bodyBuf.putNl();
                    PirVal pv; pv.reg = r; pv.type = opTy; pv.isAddr = false;
                    outVal.reg = emitCoerce(pv, ce.type);
                    return true;
                }
                if (strcmp(fn, "bswap") == 0)
                {
                    int r = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
                    f.bodyBuf.putStr(" = bswap."); f.bodyBuf.putStr(st);
                    f.bodyBuf.putChar(' '); f.bodyBuf.putReg(xr); f.bodyBuf.putNl();
                    PirVal pv; pv.reg = r; pv.type = opTy; pv.isAddr = false;
                    outVal.reg = emitCoerce(pv, ce.type);
                    return true;
                }
                if (strcmp(fn, "bsf") == 0)
                {
                    int c = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(c);
                    f.bodyBuf.putStr(" = ctz."); f.bodyBuf.putStr(st);
                    f.bodyBuf.putChar(' '); f.bodyBuf.putReg(xr); f.bodyBuf.putNl();
                    int is0 = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(is0);
                    f.bodyBuf.putStr(" = cmp_eq."); f.bodyBuf.putStr(st);
                    f.bodyBuf.putChar(' '); f.bodyBuf.putReg(xr); f.bodyBuf.putStr(", 0\n");
                    int r = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
                    f.bodyBuf.putStr(" = select."); f.bodyBuf.putStr(st);
                    f.bodyBuf.putChar(' '); f.bodyBuf.putReg(is0); f.bodyBuf.putStr(", 0, "); f.bodyBuf.putReg(c); f.bodyBuf.putNl();
                    PirVal pv; pv.reg = r; pv.type = opTy; pv.isAddr = false;
                    outVal.reg = emitCoerce(pv, ce.type);
                    return true;
                }
                if (strcmp(fn, "bsr") == 0)
                {
                    int c = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(c);
                    f.bodyBuf.putStr(" = clz."); f.bodyBuf.putStr(st);
                    f.bodyBuf.putChar(' '); f.bodyBuf.putReg(xr); f.bodyBuf.putNl();
                    int idx = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(idx);
                    f.bodyBuf.putStr(" = sub."); f.bodyBuf.putStr(st);
                    f.bodyBuf.putChar(' '); f.bodyBuf.putInt(cast(long)(bits - 1));
                    f.bodyBuf.putStr(", "); f.bodyBuf.putReg(c); f.bodyBuf.putNl();
                    int is0 = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(is0);
                    f.bodyBuf.putStr(" = cmp_eq."); f.bodyBuf.putStr(st);
                    f.bodyBuf.putChar(' '); f.bodyBuf.putReg(xr); f.bodyBuf.putStr(", 0\n");
                    int r = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
                    f.bodyBuf.putStr(" = select."); f.bodyBuf.putStr(st);
                    f.bodyBuf.putChar(' '); f.bodyBuf.putReg(is0); f.bodyBuf.putStr(", 0, "); f.bodyBuf.putReg(idx); f.bodyBuf.putNl();
                    PirVal pv; pv.reg = r; pv.type = opTy; pv.isAddr = false;
                    outVal.reg = emitCoerce(pv, ce.type);
                    return true;
                }
            }
            if (nArgs == 2 && (strcmp(fn, "rol") == 0 || strcmp(fn, "ror") == 0))
            {
                Expression a0 = (*ce.arguments)[0];
                Expression a1 = (*ce.arguments)[1];
                if (!a0 || !a1 || !isIntLikeType(ce.type))
                    return false;
                int bits = intBitWidth(ce.type);
                if (bits != 32 && bits != 64)
                    return false;
                Type opTy = (bits == 64) ? Type.tuns64 : Type.tuns32;
                const(char)* st = (bits == 64) ? "i64" : "i32";
                int vr = emitCoerce(emitExpr(a0), opTy);
                int nr = emitCoerce(emitExpr(a1), opTy);
                int r = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
                f.bodyBuf.putStr(strcmp(fn, "rol") == 0 ? " = rotl." : " = rotr.");
                f.bodyBuf.putStr(st);
                f.bodyBuf.putChar(' '); f.bodyBuf.putReg(vr);
                f.bodyBuf.putStr(", "); f.bodyBuf.putReg(nr); f.bodyBuf.putNl();
                PirVal pv; pv.reg = r; pv.type = opTy; pv.isAddr = false;
                outVal.reg = emitCoerce(pv, ce.type);
                return true;
            }
            return false;
        }

        // core.checkedint.{adds, addu, subs, subu, muls, mulu}
        if (isFuncInCoreModule(targetFd, "checkedint"))
        {
            if (nArgs == 3 && isIntLikeType(ce.type))
            {
                const(char)* ovfOp = null;
                if (strcmp(fn, "adds") == 0) ovfOp = "add_ovf_s.";
                else if (strcmp(fn, "addu") == 0) ovfOp = "add_ovf_u.";
                else if (strcmp(fn, "subs") == 0) ovfOp = "sub_ovf_s.";
                else if (strcmp(fn, "subu") == 0) ovfOp = "sub_ovf_u.";
                else if (strcmp(fn, "muls") == 0) ovfOp = "mul_ovf_s.";
                else if (strcmp(fn, "mulu") == 0) ovfOp = "mul_ovf_u.";
                if (!ovfOp)
                    return false;
                int bits = intBitWidth(ce.type);
                if (bits != 32 && bits != 64)
                    return false;
                auto tf = targetFd.type ? targetFd.type.isTypeFunction() : null;
                if (!tf || tf.parameterList.length < 3 || !tf.parameterList[2].isReference())
                    return false;
                const(char)* st = (bits == 64) ? "i64" : "i32";
                int xr = emitCoerce(emitExpr((*ce.arguments)[0]), ce.type);
                int yr = emitCoerce(emitExpr((*ce.arguments)[1]), ce.type);
                int ovfPtr = emitLValue((*ce.arguments)[2]);
                int resR = f.freshReg();
                int ovfR = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(resR);
                f.bodyBuf.putStr(", "); f.bodyBuf.putReg(ovfR);
                f.bodyBuf.putStr(" = "); f.bodyBuf.putStr(ovfOp); f.bodyBuf.putStr(st);
                f.bodyBuf.putChar(' '); f.bodyBuf.putReg(xr);
                f.bodyBuf.putStr(", "); f.bodyBuf.putReg(yr); f.bodyBuf.putNl();
                // Sticky overflow flag: overflow |= ovfR
                int oldOvf = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(oldOvf);
                f.bodyBuf.putStr(" = load.i8 "); f.bodyBuf.putReg(ovfPtr); f.bodyBuf.putStr(", align 1\n");
                int newOvf = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(newOvf);
                f.bodyBuf.putStr(" = or.i8 "); f.bodyBuf.putReg(oldOvf);
                f.bodyBuf.putStr(", "); f.bodyBuf.putReg(ovfR); f.bodyBuf.putNl();
                f.bodyBuf.putStr("    store.i8 "); f.bodyBuf.putReg(newOvf);
                f.bodyBuf.putStr(", "); f.bodyBuf.putReg(ovfPtr); f.bodyBuf.putStr(", align 1\n");
                outVal.reg = resR;
                return true;
            }
            return false;
        }

        // core.math.{sqrt, fabs}
        if (isFuncInCoreModule(targetFd, "math"))
        {
            if (nArgs == 1 && isFloatType(ce.type))
            {
                const(char)* mop = null;
                if (strcmp(fn, "sqrt") == 0) mop = "fsqrt.";
                else if (strcmp(fn, "fabs") == 0) mop = "fabs.";
                if (!mop)
                    return false;
                const(char)* st = pirScalarType(ce.type);
                int xr = emitCoerce(emitExpr((*ce.arguments)[0]), ce.type);
                int r = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
                f.bodyBuf.putStr(" = "); f.bodyBuf.putStr(mop); f.bodyBuf.putStr(st);
                f.bodyBuf.putChar(' '); f.bodyBuf.putReg(xr); f.bodyBuf.putNl();
                outVal.reg = r;
                return true;
            }
            return false;
        }

        return false;
    }

    bool isFuncInCoreStdarg(FuncDeclaration fd)
    {
        if (!fd)
            return false;
        Dsymbol p = fd.toParent();
        int guard = 0;
        while (p !is null && guard < 16)
        {
            guard += 1;
            if (auto ti = p.isTemplateInstance())
            {
                p = ti.tempdecl ? ti.tempdecl.toParent() : ti.toParent();
                continue;
            }
            break;
        }
        Module m = p ? p.isModule() : null;
        if (!m || !m.md || !m.md.id)
            return false;
        if (m.md.packages.length != 2)
            return false;
        const(char)* p0 = m.md.packages[0].toChars();
        const(char)* p1 = m.md.packages[1].toChars();
        const(char)* mid = m.md.id.toChars();
        return p0 !is null && p1 !is null && mid !is null &&
               strcmp(p0, "core") == 0 && strcmp(p1, "stdc") == 0 && strcmp(mid, "stdarg") == 0;
    }

    // ---------------------------------------------------------------------
    // Calls (`CallExp`) & Heap Allocation (`NewExp`)
    // ---------------------------------------------------------------------

    PirVal emitCallExp(CallExp ce, bool wantLValue)
    {
        PirVal res;
        res.reg = -1;
        res.type = ce.type;
        res.isAddr = false;

        // Special handling for C varargs intrinsics (`core.stdc.stdarg.{va_start,va_end,va_copy,va_arg}`)
        if (ce.f && ce.f.ident && isFuncInCoreStdarg(ce.f))
        {
            const(char)* fn = ce.f.ident.toChars();
            if (strcmp(fn, "va_start") == 0 && ce.arguments && ce.arguments.length >= 1)
            {
                int ap = emitLValue((*ce.arguments)[0]);
                f.bodyBuf.putStr("    va_start "); f.bodyBuf.putReg(ap); f.bodyBuf.putNl();
                return res;
            }
            if (strcmp(fn, "va_end") == 0 && ce.arguments && ce.arguments.length >= 1)
            {
                int ap = emitLValue((*ce.arguments)[0]);
                f.bodyBuf.putStr("    va_end "); f.bodyBuf.putReg(ap); f.bodyBuf.putNl();
                return res;
            }
            if (strcmp(fn, "va_copy") == 0 && ce.arguments && ce.arguments.length >= 2)
            {
                int dst = emitLValue((*ce.arguments)[0]);
                int src = emitLValue((*ce.arguments)[1]);
                f.bodyBuf.putStr("    va_copy "); f.bodyBuf.putReg(dst);
                f.bodyBuf.putStr(", "); f.bodyBuf.putReg(src); f.bodyBuf.putNl();
                return res;
            }
            if (strcmp(fn, "va_arg") == 0 && ce.arguments && ce.arguments.length >= 1)
            {
                int ap = emitLValue((*ce.arguments)[0]);
                if (ce.arguments.length >= 2 && baseTypeOf(ce.type).ty == TY.Tvoid)
                {
                    Expression outArg = (*ce.arguments)[1];
                    Type vt = outArg.type;
                    int dst = emitLValue(outArg);
                    if (isAggValueType(vt))
                    {
                        const(char)* cty = ensureCAggPirType(vt);
                        f.bodyBuf.putStr("    va_arg_buf "); f.bodyBuf.putStr(cty);
                        f.bodyBuf.putStr(", "); f.bodyBuf.putReg(dst);
                        f.bodyBuf.putStr(", "); f.bodyBuf.putReg(ap); f.bodyBuf.putNl();
                    }
                    else
                    {
                        const(char)* st = pirScalarType(vt);
                        int r = f.freshReg();
                        f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
                        f.bodyBuf.putStr(" = va_arg."); f.bodyBuf.putStr(st);
                        f.bodyBuf.putChar(' '); f.bodyBuf.putReg(ap); f.bodyBuf.putNl();
                        PirVal pv;
                        pv.reg = r;
                        pv.type = vt;
                        pv.isAddr = false;
                        emitStoreToAddr(dst, pv, vt);
                    }
                    return res;
                }
                if (isAggValueType(ce.type))
                {
                    int slot = emitAllocaBytes(typeSize(ce.type), typeAlign(ce.type));
                    const(char)* cty = ensureCAggPirType(ce.type);
                    f.bodyBuf.putStr("    va_arg_buf "); f.bodyBuf.putStr(cty);
                    f.bodyBuf.putStr(", "); f.bodyBuf.putReg(slot);
                    f.bodyBuf.putStr(", "); f.bodyBuf.putReg(ap); f.bodyBuf.putNl();
                    res.reg = slot;
                    res.isAddr = true;
                    return res;
                }
                const(char)* st = pirScalarType(ce.type);
                int r = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
                f.bodyBuf.putStr(" = va_arg."); f.bodyBuf.putStr(st);
                f.bodyBuf.putChar(' '); f.bodyBuf.putReg(ap); f.bodyBuf.putNl();
                res.reg = r;
                res.isAddr = false;
                return res;
            }
        }

        // Determine target function, receiver, and calling convention
        FuncDeclaration targetFd = ce.f;
        Expression recvExp = null;
        bool isMethod = false;
        bool isVirtualCall = false;
        bool isIndirect = false;
        bool isDelegateCall = false;

        if (auto dve = ce.e1.isDotVarExp())
        {
            if (auto dfd = dve.var ? dve.var.isFuncDeclaration() : null)
                targetFd = dfd;
            else
                isIndirect = true;
            recvExp = dve.e1;
            if (targetFd && funcHasHiddenThis(targetFd))
                isMethod = true;
        }
        else if (auto ve = ce.e1.isVarExp())
        {
            if (auto vfd = ve.var ? ve.var.isFuncDeclaration() : null)
                targetFd = vfd;
            else
                isIndirect = true;
        }
        else if (auto fe = ce.e1.isFuncExp())
        {
            if (fe.fd)
                targetFd = fe.fd;
            else
                isIndirect = true;
        }
        else
        {
            isIndirect = true;
        }

        if (!isIndirect && targetFd)
        {
            if (targetFd.isVirtual() && targetFd.vtblIndex >= 0 && !ce.directcall &&
                recvExp !is null && isClassType(recvExp.type) && recvExp.isSuperExp() is null)
            {
                isVirtualCall = true;
            }
            if (targetFd.isThis() !is null || targetFd.isNested())
                isMethod = true;
        }
        if (isIndirect && ce.e1.type && isDelegateType(ce.e1.type))
            isDelegateCall = true;

        // Direct calls to core.bitop / core.checkedint / core.math -> native PIR instructions
        if (!isIndirect && !isVirtualCall && targetFd !is null)
        {
            if (tryEmitCoreIntrinsic(ce, targetFd, res))
                return res;
        }

        TypeFunction tf = null;
        if (targetFd && targetFd.type)
            tf = targetFd.type.isTypeFunction();
        else if (ce.e1.type)
        {
            Type bt = baseTypeOf(ce.e1.type);
            if (bt.ty == TY.Tpointer || bt.ty == TY.Tdelegate)
                bt = baseTypeOf(bt.nextOf());
            if (bt)
                tf = bt.isTypeFunction();
        }

        bool isC = targetFd ? isExternCFunc(targetFd) : (tf !is null && tf.linkage == LINK.c);
        bool retByRef = (tf !is null && tf.isRef);
        bool retByPtr = (!retByRef && !isVaListType(ce.type) && isAggValueType(ce.type));
        int retSlot = -1;
        if (retByPtr)
            retSlot = emitAllocaBytes(typeSize(ce.type), typeAlign(ce.type));

        size_t nCallArgs = ce.arguments ? ce.arguments.length : 0;
        size_t capArgs = nCallArgs + 4;
        int[64] stackArgRegs;
        const(char)*[64] stackArgAnns;
        int* argRegs = stackArgRegs.ptr;
        const(char)** argAnns = stackArgAnns.ptr;
        bool heapArgs = false;
        if (capArgs > 64)
        {
            argRegs = cast(int*)malloc(capArgs * int.sizeof);
            argAnns = cast(const(char)**)calloc(capArgs, (const(char)*).sizeof);
            heapArgs = true;
        }
        else
        {
            for (size_t ai = 0; ai < capArgs; ai++)
                stackArgAnns[ai] = null;
        }
        size_t nArgRegs = 0;
        char*[16] allocAnns;
        size_t nAllocAnns = 0;

        if (retByPtr)
        {
            argRegs[nArgRegs] = retSlot;
            argAnns[nArgRegs] = null;
            nArgRegs += 1;
        }

        int fnPtrReg = -1;
        int ctxReg = -1;

        if (isDelegateCall)
        {
            PirVal dv = emitExpr(ce.e1);
            if (f.terminated)
            {
                if (heapArgs) { free(argRegs); free(argAnns); }
                return res;
            }
            ctxReg = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(ctxReg);
            f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(dv.reg); f.bodyBuf.putStr(", align 8\n");
            int fps = emitPtrOffset(dv.reg, 8);
            fnPtrReg = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(fnPtrReg);
            f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(fps); f.bodyBuf.putStr(", align 8\n");
        }
        else if (isIndirect)
        {
            PirVal fpv = emitExpr(ce.e1);
            if (f.terminated)
            {
                if (heapArgs) { free(argRegs); free(argAnns); }
                return res;
            }
            fnPtrReg = emitCoerce(fpv, Type.tvoidptr);
        }
        else if (isMethod && targetFd)
        {
            if (targetFd.isNested())
            {
                ctxReg = emitContextForNested(targetFd);
            }
            else if (recvExp !is null)
            {
                if (isClassType(recvExp.type) || isPointerLikeType(recvExp.type))
                {
                    PirVal rv = emitExpr(recvExp);
                    if (f.terminated)
                    {
                        if (heapArgs) { free(argRegs); free(argAnns); }
                        return res;
                    }
                    ctxReg = rv.reg;
                }
                else
                {
                    ctxReg = emitLValue(recvExp);
                    if (f.terminated)
                    {
                        if (heapArgs) { free(argRegs); free(argAnns); }
                        return res;
                    }
                }
            }
            else
            {
                ctxReg = f.thisReg > 0 ? f.thisReg : emitConstNull();
            }
            argRegs[nArgRegs] = ctxReg;
            nArgRegs += 1;
        }

        // For delegate calls: pass ctx as first param only if ctx != null (or always in D delegate ABI!)
        // In our D ABI, ALL delegates (both methods and nested lambdas) expect `%this: ptr` when `isNested` or method;
        // for non-nested lambdas converted to delegate, we also check if `ctx != null` via simple unified convention:
        // EVERY delegate-typed `FuncLiteralDeclaration` takes `%this: ptr` (unused if non-capturing)!
        if (isDelegateCall)
        {
            argRegs[nArgRegs] = ctxReg;
            nArgRegs += 1;
        }

        // Evaluate arguments
        size_t nFormals = tf ? tf.parameterList.length : 0;
        bool isVarArgCall = (tf !is null && tf.parameterList.varargs == VarArg.variadic);
        for (size_t i = 0; i < nCallArgs; i++)
        {
            Expression arg = (*ce.arguments)[i];
            Parameter formal = (tf && i < nFormals) ? tf.parameterList[i] : null;
            if (formal && formal.isReference())
            {
                int lvr = emitLValue(arg);
                if (f.terminated)
                {
                    for (size_t ai = 0; ai < nAllocAnns; ai++) free(allocAnns[ai]);
                    if (heapArgs) { free(argRegs); free(argAnns); }
                    return res;
                }
                argRegs[nArgRegs] = lvr;
                argAnns[nArgRegs] = null;
                nArgRegs += 1;
                continue;
            }
            PirVal av = emitExpr(arg);
            if (f.terminated)
            {
                for (size_t ai = 0; ai < nAllocAnns; ai++) free(allocAnns[ai]);
                if (heapArgs) { free(argRegs); free(argAnns); }
                return res;
            }
            Type pt = formal ? formal.type : arg.type;
            if (isVaListType(pt))
            {
                int srcAddr = emitCoerce(av, pt);
                argRegs[nArgRegs] = srcAddr;
                if (isC && isVarArgCall && !formal)
                    argAnns[nArgRegs] = ": byval(va_list)";
                else
                    argAnns[nArgRegs] = null;
            }
            else if (isAggValueType(pt))
            {
                int srcAddr = emitCoerce(av, pt);
                // Copy into a fresh temp so callee mutations to by-value struct don't alias caller
                long sz = typeSize(pt);
                int al = typeAlign(pt);
                int tmp = emitAllocaBytes(sz, al);
                emitMemcpyConst(tmp, srcAddr, sz, al);
                argRegs[nArgRegs] = tmp;
                if (isC && isVarArgCall && !formal)
                {
                    const(char)* cty = ensureCAggPirType(pt);
                    PirBuf ab;
                    ab.putStr(": byval(");
                    ab.putStr(cty);
                    ab.putChar(')');
                    char* ann = dupBufStr(ab);
                    argAnns[nArgRegs] = ann;
                    if (nAllocAnns < 16)
                    {
                        allocAnns[nAllocAnns] = ann;
                        nAllocAnns += 1;
                    }
                }
                else
                {
                    argAnns[nArgRegs] = null;
                }
            }
            else
            {
                // C varargs default promotions: float -> double, sub-int -> int
                if (isC && !formal)
                {
                    if (isFloat32Type(pt)) pt = Type.tfloat64;
                    else if (isIntLikeType(pt) && intBitWidth(pt) < 32)
                        pt = isSignedIntType(pt) ? Type.tint32 : Type.tuns32;
                }
                argRegs[nArgRegs] = emitCoerce(av, pt);
                argAnns[nArgRegs] = null;
            }
            nArgRegs += 1;
        }

        const(char)* retPirTy = pirScalarType(ce.type);
        if (retByRef)
            retPirTy = "ptr";
        else if (retByPtr)
            retPirTy = "void";

        int rawRet = -1;
        if (isIndirect || isVirtualCall)
        {
            if (isVirtualCall)
            {
                int vt = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(vt);
                f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(ctxReg); f.bodyBuf.putStr(", align 8\n");
                int slot = emitPtrOffset(vt, cast(long)targetFd.vtblIndex * 8);
                fnPtrReg = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(fnPtrReg);
                f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(slot); f.bodyBuf.putStr(", align 8\n");
            }
            // Build PIR signature for indirect call
            PirBuf sb;
            sb.putChar('(');
            bool firstP = true;
            if (retByPtr)
            {
                if (isC)
                {
                    sb.putStr("retbuf(");
                    sb.putStr(ensureCAggPirType(ce.type));
                    sb.putStr(") noalias");
                }
                else
                {
                    sb.putStr("ptr noalias");
                }
                firstP = false;
            }
            if (isVirtualCall || isDelegateCall)
            {
                if (!firstP) sb.putStr(", ");
                sb.putStr("ptr");
                firstP = false;
            }
            bool isVarArg = (tf !is null && tf.parameterList.varargs == VarArg.variadic);
            bool useCC = isC || isVarArg;
            size_t nSigArgs = isVarArg ? nFormals : nCallArgs;
            for (size_t i = 0; i < nSigArgs; i++)
            {
                if (!firstP) sb.putStr(", ");
                firstP = false;
                Parameter formal = (tf && i < nFormals) ? tf.parameterList[i] : null;
                Type pt = formal ? formal.type : (*ce.arguments)[i].type;
                if (formal && (formal.isReference() || (formal.storageClass & STC.lazy_)))
                    sb.putStr("ptr");
                else if (isC && isVaListType(pt))
                    sb.putStr("byval(va_list)");
                else if (isVaListType(pt))
                    sb.putStr("ptr");
                else if (isC && isAggValueType(pt))
                {
                    sb.putStr("byval(");
                    sb.putStr(ensureCAggPirType(pt));
                    sb.putStr(") noalias");
                }
                else if (isAggValueType(pt))
                    sb.putStr("ptr");
                else
                {
                    if (useCC && !formal)
                    {
                        if (isFloat32Type(pt)) pt = Type.tfloat64;
                        else if (isIntLikeType(pt) && intBitWidth(pt) < 32)
                            pt = isSignedIntType(pt) ? Type.tint32 : Type.tuns32;
                    }
                    sb.putStr(pirScalarType(pt));
                    if (useCC)
                    {
                        const(char)* pext = cAbiExtAttr(pt);
                        if (pext !is null)
                        {
                            sb.putChar(' ');
                            sb.putStr(pext);
                        }
                    }
                }
            }
            if (isVarArg)
            {
                if (!firstP) sb.putStr(", ");
                sb.putStr("...");
            }
            sb.putStr(") : ");
            sb.putStr(retPirTy);
            sb.putStr(useCC ? ", cc \"c\"" : ", cc \"internal\"");
            if (useCC && !retByRef && !retByPtr && !isAggValueType(ce.type))
            {
                const(char)* rext = cAbiExtAttr(ce.type);
                if (rext !is null)
                {
                    sb.putStr(", ");
                    sb.putStr(rext);
                }
            }
            int sigId = mod.internSig(sb.data);
            sb.destroy();
            rawRet = emitCallOrInvokeEx(null, sigId, fnPtrReg, argRegs, argAnns, nArgRegs, retPirTy);
        }
        else if (targetFd)
        {
            enqueueFunc(targetFd);
            char* m = mangleFunc(targetFd);
            rawRet = emitCallOrInvokeEx(m, 0, -1, argRegs, argAnns, nArgRegs, retPirTy);
            free(m);
        }

        for (size_t ai = 0; ai < nAllocAnns; ai++)
            free(allocAnns[ai]);
        if (heapArgs)
        {
            free(argRegs);
            free(argAnns);
        }

        if (retByPtr)
        {
            res.reg = retSlot;
            res.isAddr = true;
            return res;
        }
        if (retByRef)
        {
            if (wantLValue || isAggValueType(ce.type))
            {
                res.reg = rawRet;
                res.isAddr = true;
                return res;
            }
            return emitLoadFromAddr(rawRet, ce.type);
        }
        res.reg = rawRet;
        res.isAddr = false;
        return res;
    }

    PirVal emitNewExp(NewExp ne)
    {
        PirVal res;
        res.reg = -1;
        res.type = ne.type;
        res.isAddr = false;

        Type nt = baseTypeOf(ne.newtype);
        // Class allocation: `new Class(args...)`
        if (isClassType(nt))
        {
            auto tc = nt.isTypeClass();
            ClassDeclaration cd = tc ? tc.sym : null;
            if (!cd)
            {
                res.reg = emitConstNull();
                return res;
            }
            enqueueClass(cd);
            ensureRt("_d_newclass", ".proc extern @_d_newclass (%ci: ptr) : ptr, cc \"c\"");
            char* cn = mangleClass(cd);
            int ciReg = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(ciReg);
            f.bodyBuf.putStr(" = addr @__d_ci_"); f.bodyBuf.putStr(cn); f.bodyBuf.putNl();
            free(cn);
            int[1] nargs;
            nargs[0] = ciReg;
            int obj = emitCallOrInvoke("_d_newclass", 0, -1, nargs.ptr, 1, "ptr");

            // Initialize non-zero default fields of class & base classes
            emitClassFieldDefaults(obj, cd);
            if (f.fd !is null && cd.isNested() && cd.vthis !is null)
            {
                int ctxReg = emitContextForParent(cd.toParent2());
                int vaddr = emitPtrOffset(obj, cast(long)cd.vthis.offset);
                f.bodyBuf.putStr("    store.ptr "); f.bodyBuf.putReg(ctxReg);
                f.bodyBuf.putStr(", "); f.bodyBuf.putReg(vaddr); f.bodyBuf.putStr(", align 8\n");
            }

            // Call constructor if present
            if (ne.member)
            {
                enqueueFunc(ne.member);
                int[64] cargs;
                size_t nc = 0;
                cargs[nc] = obj;
                nc += 1;
                auto tf = ne.member.type ? ne.member.type.isTypeFunction() : null;
                size_t nArgs = ne.arguments ? ne.arguments.length : 0;
                size_t nFormals = tf ? tf.parameterList.length : 0;
                for (size_t i = 0; i < nArgs && nc < 64; i++)
                {
                    Expression arg = (*ne.arguments)[i];
                    Parameter formal = (tf && i < nFormals) ? tf.parameterList[i] : null;
                    if (formal && formal.isReference())
                    {
                        cargs[nc] = emitLValue(arg);
                    }
                    else
                    {
                        PirVal av = emitExpr(arg);
                        Type pt = formal ? formal.type : arg.type;
                        if (isAggValueType(pt))
                        {
                            int sa = emitCoerce(av, pt);
                            int tmp = emitAllocaBytes(typeSize(pt), typeAlign(pt));
                            emitMemcpyConst(tmp, sa, typeSize(pt), typeAlign(pt));
                            cargs[nc] = tmp;
                        }
                        else
                        {
                            cargs[nc] = emitCoerce(av, pt);
                        }
                    }
                    nc += 1;
                }
                char* cm = mangleFunc(ne.member);
                const(char)* cret = funcReturnPirType(ne.member);
                int cr = emitCallOrInvoke(cm, 0, -1, cargs.ptr, nc, cret);
                free(cm);
                if (strcmp(cret, "ptr") == 0 && cr > 0)
                    obj = cr;
            }
            res.reg = obj;
            return res;
        }

        // Associative array allocation: `new V[K]`
        if (isAArrayType(nt))
        {
            auto taa = nt.isTypeAArray();
            long ksz = (taa && taa.index) ? typeSize(taa.index) : 8;
            long vsz = (taa && taa.next) ? typeSize(taa.next) : 8;
            if (ksz < 1) ksz = 1;
            if (vsz < 1) vsz = 1;
            int kk = (taa && taa.index) ? aaKeyKind(taa.index) : 0;
            ensureRt("_d_aa_new", ".proc extern @_d_aa_new (%ks: i64, %vs: i64, %kk: i32 signext) : ptr, cc \"c\"");
            int[3] aargs;
            aargs[0] = emitConstInt("i64", ksz);
            aargs[1] = emitConstInt("i64", vsz);
            aargs[2] = emitConstInt("i32", kk);
            res.reg = emitCallOrInvoke("_d_aa_new", 0, -1, aargs.ptr, 3, "ptr");
            return res;
        }

        // Dynamic array allocation: `new T[](n)`
        if (isSliceType(nt))
        {
            Type et = elemTypeOf(nt);
            long esz = typeSize(et);
            if (esz < 1) esz = 1;
            int lenReg;
            if (ne.arguments && ne.arguments.length >= 1)
            {
                PirVal lv = emitExpr((*ne.arguments)[0]);
                if (f.terminated) return res;
                lenReg = emitCoerce(lv, Type.tsize_t);
            }
            else
            {
                lenReg = emitConstInt("i64", 0);
            }
            int bytes = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(bytes);
            f.bodyBuf.putStr(" = mul.i64 "); f.bodyBuf.putReg(lenReg); f.bodyBuf.putStr(", "); f.bodyBuf.putInt(esz); f.bodyBuf.putNl();
            ensureRt("_d_allocmemory", ".proc extern @_d_allocmemory (%sz: i64) : ptr, cc \"c\"");
            int[1] aargs;
            aargs[0] = bytes;
            int ptrR = emitCallOrInvoke("_d_allocmemory", 0, -1, aargs.ptr, 1, "ptr");
            if (typeHasNonZeroInit(et))
            {
                int idxSlot = emitAllocaScalar(Type.tsize_t);
                int z0 = emitConstInt("i64", 0);
                f.bodyBuf.putStr("    store.i64 "); f.bodyBuf.putReg(z0); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(idxSlot); f.bodyBuf.putStr(", align 8\n");
                int lCond = f.freshLbl();
                int lBody = f.freshLbl();
                int lDone = f.freshLbl();
                f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lCond); f.bodyBuf.putNl();
                f.bodyBuf.putLbl(lCond); f.bodyBuf.putStr(":\n");
                int ci = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(ci); f.bodyBuf.putStr(" = load.i64 "); f.bodyBuf.putReg(idxSlot); f.bodyBuf.putStr(", align 8\n");
                int more = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(more); f.bodyBuf.putStr(" = cmp_lt_u.i64 "); f.bodyBuf.putReg(ci); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(lenReg); f.bodyBuf.putNl();
                f.bodyBuf.putStr("    br "); f.bodyBuf.putReg(more); f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lBody); f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lDone); f.bodyBuf.putNl();
                f.bodyBuf.putLbl(lBody); f.bodyBuf.putStr(":\n");
                int ea = emitPtrOffsetReg(ptrR, ci, esz);
                emitDefaultInitToAddr(ea, et);
                int ni = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(ni); f.bodyBuf.putStr(" = add.i64 "); f.bodyBuf.putReg(ci); f.bodyBuf.putStr(", 1\n");
                f.bodyBuf.putStr("    store.i64 "); f.bodyBuf.putReg(ni); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(idxSlot); f.bodyBuf.putStr(", align 8\n");
                f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lCond); f.bodyBuf.putNl();
                f.bodyBuf.putLbl(lDone); f.bodyBuf.putStr(":\n");
            }
            res.reg = emitMakeSlice(lenReg, ptrR);
            res.isAddr = true;
            return res;
        }

        // Struct / scalar heap allocation: `new S(args...)` or `new int(5)`
        long sz = typeSize(nt);
        if (sz < 1) sz = 1;
        ensureRt("_d_allocmemory", ".proc extern @_d_allocmemory (%sz: i64) : ptr, cc \"c\"");
        int[1] aargs;
        aargs[0] = emitConstInt("i64", sz);
        int ptrR = emitCallOrInvoke("_d_allocmemory", 0, -1, aargs.ptr, 1, "ptr");
        emitDefaultInitToAddr(ptrR, nt);
        if (ne.member)
        {
            enqueueFunc(ne.member);
            int[64] cargs;
            size_t nc = 0;
            cargs[nc] = ptrR;
            nc += 1;
            auto tf = ne.member.type ? ne.member.type.isTypeFunction() : null;
            size_t nArgs = ne.arguments ? ne.arguments.length : 0;
            size_t nFormals = tf ? tf.parameterList.length : 0;
            for (size_t i = 0; i < nArgs && nc < 64; i++)
            {
                Expression arg = (*ne.arguments)[i];
                Parameter formal = (tf && i < nFormals) ? tf.parameterList[i] : null;
                if (formal && formal.isReference())
                    cargs[nc] = emitLValue(arg);
                else
                {
                    PirVal av = emitExpr(arg);
                    Type pt = formal ? formal.type : arg.type;
                    cargs[nc] = emitCoerce(av, pt);
                }
                nc += 1;
            }
            char* cm = mangleFunc(ne.member);
            emitCallOrInvoke(cm, 0, -1, cargs.ptr, nc, funcReturnPirType(ne.member));
            free(cm);
        }
        else if (ne.arguments && ne.arguments.length > 0)
        {
            if (isStructType(nt))
            {
                auto sd = nt.isTypeStruct().sym;
                for (size_t i = 0; i < ne.arguments.length && sd && i < sd.fields.length; i++)
                {
                    PirVal av = emitExpr((*ne.arguments)[i]);
                    int fp = emitPtrOffset(ptrR, cast(long)sd.fields[i].offset);
                    emitStoreToAddr(fp, av, sd.fields[i].type);
                }
            }
            else
            {
                PirVal av = emitExpr((*ne.arguments)[0]);
                emitStoreToAddr(ptrR, av, nt);
            }
        }
        res.reg = ptrR;
        return res;
    }

    void emitClassRefFields(int obj, ClassDeclaration cd, Expressions* elements, ref size_t idx)
    {
        if (!cd)
            return;
        if (cd.baseClass)
            emitClassRefFields(obj, cd.baseClass, elements, idx);
        for (size_t i = 0; i < cd.fields.length; i++)
        {
            if (idx < elements.length)
            {
                Expression el = (*elements)[idx];
                VarDeclaration fld = cd.fields[i];
                if (el && fld)
                {
                    PirVal ev = emitExpr(el);
                    int fp = emitPtrOffset(obj, cast(long)fld.offset);
                    emitStoreToAddr(fp, ev, fld.type);
                }
            }
            idx += 1;
        }
    }

    void emitClassFieldDefaults(int objReg, ClassDeclaration cd)
    {
        if (!cd)
            return;
        if (cd.baseClass)
            emitClassFieldDefaults(objReg, cd.baseClass);
        for (size_t i = 0; i < cd.fields.length; i++)
        {
            VarDeclaration fld = cd.fields[i];
            if (!fld)
                continue;
            if (fld._init)
            {
                if (fld._init.isVoidInitializer())
                    continue;
                int fp = emitPtrOffset(objReg, cast(long)fld.offset);
                emitInitializerToAddr(fp, fld._init, fld.type);
            }
            else if (!fld.overlapped && typeHasNonZeroInit(fld.type))
            {
                int fp = emitPtrOffset(objReg, cast(long)fld.offset);
                emitDefaultInitToAddr(fp, fld.type);
            }
        }
    }

    // ---------------------------------------------------------------------
    // Local Declaration & Statement Lowering
    // ---------------------------------------------------------------------

    void emitLocalDecl(Dsymbol ds)
    {
        if (!ds)
            return;
        if (auto fd = ds.isFuncDeclaration())
        {
            enqueueFunc(fd);
            return;
        }
        if (auto cd = ds.isClassDeclaration())
        {
            enqueueClass(cd);
            if (cd.members) collectDsymbols(cd.members);
            return;
        }
        if (auto sd = ds.isStructDeclaration())
        {
            if (sd.members) collectDsymbols(sd.members);
            return;
        }
        if (auto vd = ds.isVarDeclaration())
        {
            if (vd.storage_class & STC.manifest)
                return;
            if (vd.isDataseg())
            {
                enqueueGlobalVar(vd);
                return;
            }
            bool isRefLocal = vd.isRef() || vd.isOut();
            int addr = -1;
            int closureOff = -1;
            if (f.ownClosure !is null)
            {
                long off = f.ownClosure.findVar(vd);
                if (off >= 0)
                    closureOff = cast(int)off;
            }
            if (closureOff >= 0 && f.closureReg > 0)
            {
                addr = emitPtrOffset(f.closureReg, closureOff);
                f.bindLocal(vd, -1, closureOff, isRefLocal);
            }
            else if (isRefLocal)
            {
                addr = emitAllocaScalar(Type.tvoidptr);
                f.bindLocal(vd, addr, -1, true);
            }
            else if (isVaListType(vd.type))
            {
                int r = f.freshReg();
                f.entryBuf.putStr("    "); f.entryBuf.putReg(r); f.entryBuf.putStr(" = alloca va_list, align 8\n");
                addr = r;
                f.bindLocal(vd, r, -1, false);
                emitDbgDeclareVar(vd, addr, 0, true);
                return;
            }
            else if (isAggValueType(vd.type))
            {
                addr = emitAllocaBytes(typeSize(vd.type), typeAlign(vd.type));
                f.bindLocal(vd, addr, -1, false);
            }
            else
            {
                addr = emitAllocaScalar(vd.type);
                f.bindLocal(vd, addr, -1, false);
            }
            emitDbgDeclareVar(vd, addr, 0, closureOff < 0);

            if (isRefLocal)
            {
                if (vd._init && !vd._init.isVoidInitializer())
                {
                    if (auto ei = vd._init.isExpInitializer())
                    {
                        if (ei.exp)
                        {
                            Expression targetExp = ei.exp;
                            if (ei.exp.op == EXP.construct || ei.exp.op == EXP.blit)
                            {
                                AssignExp ae = cast(AssignExp)ei.exp;
                                if (ae && ae.e1 && ae.e1.isVarExp())
                                    targetExp = ae.e2;
                            }
                            int targetAddr = emitLValue(targetExp);
                            f.bodyBuf.putStr("    store.ptr ");
                            f.bodyBuf.putReg(targetAddr);
                            f.bodyBuf.putStr(", ");
                            f.bodyBuf.putReg(addr);
                            f.bodyBuf.putStr(", align 8\n");
                        }
                    }
                }
                else
                {
                    int nreg = emitConstNull();
                    f.bodyBuf.putStr("    store.ptr ");
                    f.bodyBuf.putReg(nreg);
                    f.bodyBuf.putStr(", ");
                    f.bodyBuf.putReg(addr);
                    f.bodyBuf.putStr(", align 8\n");
                }
                return;
            }

            if (vd._init is null)
                emitDefaultInitToAddr(addr, vd.type);
            else if (!vd._init.isVoidInitializer())
                emitInitializerToAddr(addr, vd._init, vd.type);
            return;
        }
        if (auto tup = ds.isTupleDeclaration())
        {
            if (tup.objects)
            {
                for (size_t i = 0; i < tup.objects.length; i++)
                {
                    if (auto sub = isDsymbol((*tup.objects)[i]))
                        emitLocalDecl(sub);
                }
            }
        }
    }

    bool stmtContainsLabel(Statement s, Identifier targetId)
    {
        if (!s || !targetId)
            return false;
        if (auto ls = s.isLabelStatement())
        {
            if (ls.ident is targetId)
                return true;
            return stmtContainsLabel(ls.statement, targetId);
        }
        if (auto cs = s.isCompoundStatement())
        {
            for (size_t i = 0; i < cs.statements.length; i++)
                if (stmtContainsLabel(cs.statements[i], targetId))
                    return true;
            return false;
        }
        if (auto cds = s.isCompoundDeclarationStatement())
        {
            for (size_t i = 0; i < cds.statements.length; i++)
                if (stmtContainsLabel(cds.statements[i], targetId))
                    return true;
            return false;
        }
        if (auto uls = s.isUnrolledLoopStatement())
        {
            for (size_t i = 0; i < uls.statements.length; i++)
                if (stmtContainsLabel(uls.statements[i], targetId))
                    return true;
            return false;
        }
        if (auto ss = s.isScopeStatement())
            return stmtContainsLabel(ss.statement, targetId);
        if (auto ifs = s.isIfStatement())
            return stmtContainsLabel(ifs.ifbody, targetId) || stmtContainsLabel(ifs.elsebody, targetId);
        if (auto ws = s.isWhileStatement())
            return stmtContainsLabel(ws._body, targetId);
        if (auto ds = s.isDoStatement())
            return stmtContainsLabel(ds._body, targetId);
        if (auto fs = s.isForStatement())
            return stmtContainsLabel(fs._init, targetId) || stmtContainsLabel(fs._body, targetId);
        if (auto sw = s.isSwitchStatement())
            return stmtContainsLabel(sw._body, targetId);
        if (auto cs2 = s.isCaseStatement())
            return stmtContainsLabel(cs2.statement, targetId);
        if (auto ds2 = s.isDefaultStatement())
            return stmtContainsLabel(ds2.statement, targetId);
        if (auto tcs = s.isTryCatchStatement())
        {
            if (stmtContainsLabel(tcs._body, targetId))
                return true;
            if (tcs.catches)
            {
                for (size_t i = 0; i < tcs.catches.length; i++)
                    if ((*tcs.catches)[i] && stmtContainsLabel((*tcs.catches)[i].handler, targetId))
                        return true;
            }
            return false;
        }
        if (auto tfs = s.isTryFinallyStatement())
            return stmtContainsLabel(tfs._body, targetId) || stmtContainsLabel(tfs.finalbody, targetId);
        if (auto ws2 = s.isWithStatement())
            return stmtContainsLabel(ws2._body, targetId);
        if (auto ps = s.isPragmaStatement())
            return stmtContainsLabel(ps._body, targetId);
        if (auto ps2 = s.isPeelStatement())
            return stmtContainsLabel(ps2.s, targetId);
        if (auto fw = s.isForwardingStatement())
            return stmtContainsLabel(fw.statement, targetId);
        if (auto db = s.isDebugStatement())
            return stmtContainsLabel(db.statement, targetId);
        return false;
    }

    void emitScopedFinallyBody(Statement fin)
    {
        if (!fin)
            return;
        int prevGen = f.labelScopeGen;
        Statement prevFinBody = f.curFinallyBody;
        f.nextLabelScopeGen += 1;
        f.labelScopeGen = f.nextLabelScopeGen;
        f.curFinallyBody = fin;
        emitStmt(fin);
        f.labelScopeGen = prevGen;
        f.curFinallyBody = prevFinBody;
    }

    void runActiveFinallies(int downTo)
    {
        int start = f.finallyDepth < 64 ? f.finallyDepth - 1 : 63;
        for (int i = start; i >= downTo; i--)
        {
            Statement fin = f.activeFinallies[i];
            if (fin)
            {
                int savedFinDepth = f.finallyDepth;
                int savedUnwindDepth = f.unwindDepth;
                f.finallyDepth = i;
                f.unwindDepth = f.activeFinallyUnwindDepth[i];
                emitScopedFinallyBody(fin);
                f.finallyDepth = savedFinDepth;
                f.unwindDepth = savedUnwindDepth;
                if (f.terminated)
                    return;
            }
        }
    }

    bool stmtHasLabels(Statement s)
    {
        if (!s)
            return false;
        if (s.isLabelStatement() !is null || s.isCaseStatement() !is null || s.isDefaultStatement() !is null)
            return true;
        if (auto cs = s.isCompoundStatement())
        {
            for (size_t i = 0; i < cs.statements.length; i++)
                if (stmtHasLabels(cs.statements[i]))
                    return true;
            return false;
        }
        if (auto cds = s.isCompoundDeclarationStatement())
        {
            for (size_t i = 0; i < cds.statements.length; i++)
                if (stmtHasLabels(cds.statements[i]))
                    return true;
            return false;
        }
        if (auto uls = s.isUnrolledLoopStatement())
        {
            for (size_t i = 0; i < uls.statements.length; i++)
                if (stmtHasLabels(uls.statements[i]))
                    return true;
            return false;
        }
        if (auto ss = s.isScopeStatement())
            return stmtHasLabels(ss.statement);
        if (auto ps2 = s.isPeelStatement())
            return stmtHasLabels(ps2.s);
        if (auto fw = s.isForwardingStatement())
            return stmtHasLabels(fw.statement);
        if (auto db = s.isDebugStatement())
            return stmtHasLabels(db.statement);
        if (auto ws = s.isWithStatement())
            return stmtHasLabels(ws._body);
        if (auto ps = s.isPragmaStatement())
            return stmtHasLabels(ps._body);
        if (auto ifs = s.isIfStatement())
            return stmtHasLabels(ifs.ifbody) || stmtHasLabels(ifs.elsebody);
        if (auto ws = s.isWhileStatement())
            return stmtHasLabels(ws._body);
        if (auto ds = s.isDoStatement())
            return stmtHasLabels(ds._body);
        if (auto fs = s.isForStatement())
            return stmtHasLabels(fs._init) || stmtHasLabels(fs._body);
        if (auto sw = s.isSwitchStatement())
            return stmtHasLabels(sw._body);
        if (auto tcs = s.isTryCatchStatement())
        {
            if (stmtHasLabels(tcs._body))
                return true;
            if (tcs.catches)
            {
                for (size_t i = 0; i < tcs.catches.length; i++)
                    if ((*tcs.catches)[i] && stmtHasLabels((*tcs.catches)[i].handler))
                        return true;
            }
            return false;
        }
        if (auto tfs = s.isTryFinallyStatement())
            return stmtHasLabels(tfs._body) || stmtHasLabels(tfs.finalbody);
        return false;
    }

    void emitStmt(Statement s)
    {
        if (!s)
            return;

        // Clean diagnostic rejecting inline `asm` in user code!
        if (s.isAsmStatement() !is null || s.isInlineAsmStatement() !is null ||
            s.isGccAsmStatement() !is null || s.isCompoundAsmStatement() !is null)
        {
            reportError(s.loc, "inline `asm` statements are not supported by dmd-pir (portable PIR backend)");
            return;
        }

        // Control-flow containers & jump targets must be walked even after a terminator
        // (e.g. switch body starts terminated before first `case:`, or labels follow `return;`/`break;`).
        if (auto cs = s.isCompoundStatement())
        {
            for (size_t i = 0; i < cs.statements.length; i++)
                emitStmt(cs.statements[i]);
            return;
        }
        if (auto cds = s.isCompoundDeclarationStatement())
        {
            for (size_t i = 0; i < cds.statements.length; i++)
                emitStmt(cds.statements[i]);
            return;
        }
        if (auto ps2 = s.isPeelStatement())
        {
            emitStmt(ps2.s);
            return;
        }
        if (auto fw = s.isForwardingStatement())
        {
            emitStmt(fw.statement);
            return;
        }
        if (auto db = s.isDebugStatement())
        {
            emitStmt(db.statement);
            return;
        }
        if (auto uls = s.isUnrolledLoopStatement())
        {
            Identifier myLbl = f.pendingLabelName;
            f.pendingLabelName = null;
            if (uls.statements.length > 0)
            {
                int lEnd = f.freshLbl();
                int lStep = f.freshLbl();
                if (f.loopDepth < 64)
                {
                    f.breakLbls[f.loopDepth] = lEnd;
                    f.contLbls[f.loopDepth] = lStep;
                    f.loopFinallyDepth[f.loopDepth] = f.finallyDepth;
                    f.loopNames[f.loopDepth] = myLbl;
                }
                f.loopDepth += 1;
                for (size_t i = 0; i < uls.statements.length; i++)
                {
                    int lNext = f.freshLbl();
                    if (f.loopDepth > 0 && f.loopDepth <= 64)
                        f.contLbls[f.loopDepth - 1] = lNext;
                    emitStmt(uls.statements[i]);
                    if (!f.terminated)
                    {
                        f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lNext); f.bodyBuf.putNl();
                    }
                    f.bodyBuf.putLbl(lNext); f.bodyBuf.putStr(":\n");
                    f.terminated = false;
                }
                f.loopDepth -= 1;
                if (!f.terminated)
                {
                    f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lEnd); f.bodyBuf.putNl();
                }
                f.bodyBuf.putLbl(lEnd); f.bodyBuf.putStr(":\n");
                f.terminated = false;
            }
            return;
        }
        if (auto ss = s.isScopeStatement())
        {
            emitStmt(ss.statement);
            return;
        }
        if (auto ws = s.isWithStatement())
        {
            if (!f.terminated)
            {
                if (ws.wthis)
                    emitLocalDecl(ws.wthis);
                else if (ws.exp)
                    emitExpr(ws.exp);
            }
            emitStmt(ws._body);
            return;
        }
        if (auto ps = s.isPragmaStatement())
        {
            emitStmt(ps._body);
            return;
        }
        if (auto cs = s.isCaseStatement())
        {
            int lbl = findSwitchCaseLbl(cs);
            if (lbl > 0)
            {
                if (!f.terminated)
                {
                    f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lbl); f.bodyBuf.putNl();
                }
                f.bodyBuf.putLbl(lbl); f.bodyBuf.putStr(":\n");
                f.terminated = false;
                resetLocTracking();
            }
            emitStmt(cs.statement);
            return;
        }
        if (auto ds = s.isDefaultStatement())
        {
            if (f.curSwitchDefLbl > 0)
            {
                if (!f.terminated)
                {
                    f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(f.curSwitchDefLbl); f.bodyBuf.putNl();
                }
                f.bodyBuf.putLbl(f.curSwitchDefLbl); f.bodyBuf.putStr(":\n");
                f.terminated = false;
                resetLocTracking();
            }
            emitStmt(ds.statement);
            return;
        }
        if (auto ls = s.isLabelStatement())
        {
            int lid = f.getOrCreateLabel(ls.ident);
            LabelBinding* lb = f.findLabelInScope(ls.ident, f.labelScopeGen);
            if (lb !is null)
            {
                lb.finallyDepth = f.finallyDepth;
                lb.defined = true;
            }
            if (!f.terminated)
            {
                f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lid); f.bodyBuf.putNl();
            }
            f.bodyBuf.putLbl(lid); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            resetLocTracking();
            if (ls.statement)
            {
                f.pendingLabelName = ls.ident;
                emitStmt(ls.statement);
                f.pendingLabelName = null;
            }
            return;
        }

        if (f.terminated)
        {
            if (!stmtHasLabels(s))
                return;
            int lDead = f.freshLbl();
            f.bodyBuf.putLbl(lDead); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            resetLocTracking();
        }
        emitLocIfChanged(s.loc);
        if (auto es = s.isExpStatement())
        {
            if (es.exp)
                emitExpr(es.exp);
            return;
        }
        if (auto des = s.isDtorExpStatement())
        {
            if (des.exp)
                emitExpr(des.exp);
            return;
        }
        if (auto rs = s.isReturnStatement())
        {
            PirVal rv;
            rv.reg = -1;
            rv.type = null;
            rv.isAddr = false;
            auto tf = f.fd.type ? f.fd.type.isTypeFunction() : null;
            Type retTy = tf ? tf.next : null;

            if (rs.exp)
            {
                if (f.retByRef)
                {
                    rv.reg = emitLValue(rs.exp);
                    if (f.terminated) return;
                    rv.type = Type.tvoidptr;
                    rv.isAddr = true;
                }
                else
                {
                    rv = emitExpr(rs.exp);
                    if (f.terminated) return;
                }
            }
            bool isCMainFunc = f.fd !is null && isExternCFunc(f.fd) && f.fd.ident !is null &&
                               strcmp(f.fd.ident.toChars(), "main") == 0;

            // Run active `finally` / `scope(exit)` blocks BEFORE returning!
            if (f.finallyDepth > 0)
            {
                int savedRetSlot = -1;
                if (rs.exp && !f.retByPtr && !isVoidType(retTy))
                {
                    savedRetSlot = f.retByRef ? emitAllocaScalar(Type.tvoidptr) : emitAllocaScalar(retTy);
                    if (f.retByRef)
                    {
                        f.bodyBuf.putStr("    store.ptr "); f.bodyBuf.putReg(rv.reg);
                        f.bodyBuf.putStr(", "); f.bodyBuf.putReg(savedRetSlot); f.bodyBuf.putStr(", align 8\n");
                    }
                    else
                    {
                        emitStoreToAddr(savedRetSlot, rv, retTy);
                    }
                }
                else if (rs.exp && f.retByPtr && f.retSlotReg > 0)
                {
                    emitStoreToAddr(f.retSlotReg, rv, retTy);
                }
                runActiveFinallies(0);
                if (f.terminated)
                    return;
                if (isCMainFunc)
                    f.bodyBuf.putStr("    call @__d_module_fini()\n");
                if (savedRetSlot > 0)
                {
                    if (f.retByRef)
                    {
                        int r = f.freshReg();
                        f.bodyBuf.putStr("    "); f.bodyBuf.putReg(r);
                        f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(savedRetSlot); f.bodyBuf.putStr(", align 8\n");
                        f.bodyBuf.putStr("    ret "); f.bodyBuf.putReg(r); f.bodyBuf.putNl();
                    }
                    else
                    {
                        PirVal lv = emitLoadFromAddr(savedRetSlot, retTy);
                        f.bodyBuf.putStr("    ret "); f.bodyBuf.putReg(lv.reg); f.bodyBuf.putNl();
                    }
                    f.terminated = true;
                    return;
                }
                if (f.retByPtr || isVoidType(retTy))
                {
                    f.bodyBuf.putStr("    ret\n");
                    f.terminated = true;
                    return;
                }
            }

            if (f.retByPtr)
            {
                if (rs.exp && f.retSlotReg > 0)
                    emitStoreToAddr(f.retSlotReg, rv, retTy);
                if (isCMainFunc)
                    f.bodyBuf.putStr("    call @__d_module_fini()\n");
                f.bodyBuf.putStr("    ret\n");
            }
            else if (f.retByRef)
            {
                int r = rv.reg > 0 ? rv.reg : emitConstNull();
                if (isCMainFunc)
                    f.bodyBuf.putStr("    call @__d_module_fini()\n");
                f.bodyBuf.putStr("    ret "); f.bodyBuf.putReg(r); f.bodyBuf.putNl();
            }
            else if (isVoidType(retTy))
            {
                if (isCMainFunc)
                    f.bodyBuf.putStr("    call @__d_module_fini()\n");
                f.bodyBuf.putStr("    ret\n");
            }
            else
            {
                int r = rs.exp ? emitCoerce(rv, retTy) : emitConstInt(pirScalarType(retTy), 0);
                if (isCMainFunc)
                    f.bodyBuf.putStr("    call @__d_module_fini()\n");
                f.bodyBuf.putStr("    ret "); f.bodyBuf.putReg(r); f.bodyBuf.putNl();
            }
            f.terminated = true;
            return;
        }
        if (auto ifs = s.isIfStatement())
        {
            PirVal cv = emitExpr(ifs.condition);
            if (f.terminated) return;
            int cb = emitCoerce(cv, Type.tbool);
            int lThen = f.freshLbl();
            int lElse = ifs.elsebody ? f.freshLbl() : -1;
            int lEnd = f.freshLbl();
            f.bodyBuf.putStr("    br "); f.bodyBuf.putReg(cb);
            f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lThen);
            f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lElse > 0 ? lElse : lEnd); f.bodyBuf.putNl();

            f.bodyBuf.putLbl(lThen); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            resetLocTracking();
            emitStmt(ifs.ifbody);
            bool thenTerm = f.terminated;
            if (!thenTerm)
            {
                f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lEnd); f.bodyBuf.putNl();
            }

            bool elseTerm = false;
            if (ifs.elsebody)
            {
                f.bodyBuf.putLbl(lElse); f.bodyBuf.putStr(":\n");
                f.terminated = false;
                resetLocTracking();
                emitStmt(ifs.elsebody);
                elseTerm = f.terminated;
                if (!elseTerm)
                {
                    f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lEnd); f.bodyBuf.putNl();
                }
            }

            if (thenTerm && elseTerm)
            {
                f.terminated = true;
            }
            else
            {
                f.bodyBuf.putLbl(lEnd); f.bodyBuf.putStr(":\n");
                f.terminated = false;
                resetLocTracking();
            }
            return;
        }
        if (auto ws = s.isWhileStatement())
        {
            Identifier myLbl = f.pendingLabelName;
            f.pendingLabelName = null;
            int lCond = f.freshLbl();
            int lBody = f.freshLbl();
            int lEnd = f.freshLbl();
            f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lCond); f.bodyBuf.putNl();
            f.bodyBuf.putLbl(lCond); f.bodyBuf.putStr(":\n");
            PirVal cv = emitExpr(ws.condition);
            if (!f.terminated)
            {
                int cb = emitCoerce(cv, Type.tbool);
                f.bodyBuf.putStr("    br "); f.bodyBuf.putReg(cb);
                f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lBody);
                f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lEnd); f.bodyBuf.putNl();
            }

            if (f.loopDepth < 64)
            {
                f.breakLbls[f.loopDepth] = lEnd;
                f.contLbls[f.loopDepth] = lCond;
                f.loopFinallyDepth[f.loopDepth] = f.finallyDepth;
                f.loopNames[f.loopDepth] = myLbl;
            }
            f.loopDepth += 1;

            f.bodyBuf.putLbl(lBody); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            resetLocTracking();
            emitStmt(ws._body);
            if (!f.terminated)
            {
                f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lCond); f.bodyBuf.putNl();
            }

            f.loopDepth -= 1;
            f.bodyBuf.putLbl(lEnd); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            resetLocTracking();
            return;
        }
        if (auto ds = s.isDoStatement())
        {
            Identifier myLbl = f.pendingLabelName;
            f.pendingLabelName = null;
            int lBody = f.freshLbl();
            int lCond = f.freshLbl();
            int lEnd = f.freshLbl();
            f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lBody); f.bodyBuf.putNl();

            if (f.loopDepth < 64)
            {
                f.breakLbls[f.loopDepth] = lEnd;
                f.contLbls[f.loopDepth] = lCond;
                f.loopFinallyDepth[f.loopDepth] = f.finallyDepth;
                f.loopNames[f.loopDepth] = myLbl;
            }
            f.loopDepth += 1;

            f.bodyBuf.putLbl(lBody); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            resetLocTracking();
            emitStmt(ds._body);
            if (!f.terminated)
            {
                f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lCond); f.bodyBuf.putNl();
            }

            f.loopDepth -= 1;
            f.bodyBuf.putLbl(lCond); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            resetLocTracking();
            PirVal cv = emitExpr(ds.condition);
            if (!f.terminated)
            {
                int cb = emitCoerce(cv, Type.tbool);
                f.bodyBuf.putStr("    br "); f.bodyBuf.putReg(cb);
                f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lBody);
                f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lEnd); f.bodyBuf.putNl();
            }

            f.bodyBuf.putLbl(lEnd); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            resetLocTracking();
            return;
        }
        if (auto fs = s.isForStatement())
        {
            Identifier myLbl = f.pendingLabelName;
            f.pendingLabelName = null;
            if (fs._init)
                emitStmt(fs._init);
            int lCond = f.freshLbl();
            int lBody = f.freshLbl();
            int lInc = f.freshLbl();
            int lEnd = f.freshLbl();
            f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lCond); f.bodyBuf.putNl();

            f.bodyBuf.putLbl(lCond); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            if (fs.condition)
            {
                PirVal cv = emitExpr(fs.condition);
                if (!f.terminated)
                {
                    int cb = emitCoerce(cv, Type.tbool);
                    f.bodyBuf.putStr("    br "); f.bodyBuf.putReg(cb);
                    f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lBody);
                    f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lEnd); f.bodyBuf.putNl();
                }
            }
            else
            {
                f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lBody); f.bodyBuf.putNl();
            }

            if (f.loopDepth < 64)
            {
                f.breakLbls[f.loopDepth] = lEnd;
                f.contLbls[f.loopDepth] = lInc;
                f.loopFinallyDepth[f.loopDepth] = f.finallyDepth;
                f.loopNames[f.loopDepth] = myLbl;
            }
            f.loopDepth += 1;

            f.bodyBuf.putLbl(lBody); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            resetLocTracking();
            emitStmt(fs._body);
            if (!f.terminated)
            {
                f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lInc); f.bodyBuf.putNl();
            }

            f.loopDepth -= 1;
            f.bodyBuf.putLbl(lInc); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            resetLocTracking();
            if (fs.increment)
                emitExpr(fs.increment);
            if (!f.terminated)
            {
                f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lCond); f.bodyBuf.putNl();
            }

            f.bodyBuf.putLbl(lEnd); f.bodyBuf.putStr(":\n");
            f.terminated = false;
            resetLocTracking();
            return;
        }
        if (auto sw = s.isSwitchStatement())
        {
            emitSwitchStmt(sw);
            return;
        }
        if (auto gcs = s.isGotoCaseStatement())
        {
            if (gcs.cs)
            {
                int lbl = findSwitchCaseLbl(gcs.cs);
                if (lbl > 0)
                {
                    if (f.finallyDepth > f.curSwitchFinallyDepth)
                        runActiveFinallies(f.curSwitchFinallyDepth);
                    if (!f.terminated)
                    {
                        f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lbl); f.bodyBuf.putNl();
                        f.terminated = true;
                    }
                }
            }
            return;
        }
        if (s.isGotoDefaultStatement() !is null)
        {
            if (f.curSwitchDefLbl > 0)
            {
                if (f.finallyDepth > f.curSwitchFinallyDepth)
                    runActiveFinallies(f.curSwitchFinallyDepth);
                if (!f.terminated)
                {
                    f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(f.curSwitchDefLbl); f.bodyBuf.putNl();
                    f.terminated = true;
                }
            }
            return;
        }
        if (auto bs = s.isBreakStatement())
        {
            int targetIdx = -1;
            int maxLoop = f.loopDepth < 64 ? f.loopDepth : 64;
            if (bs.ident)
            {
                for (int i = maxLoop - 1; i >= 0; i--)
                {
                    if (f.loopNames[i] is bs.ident)
                    {
                        targetIdx = i;
                        break;
                    }
                }
            }
            if (targetIdx < 0 && maxLoop > 0)
                targetIdx = maxLoop - 1;
            if (targetIdx >= 0 && f.breakLbls[targetIdx] > 0)
            {
                int target = f.breakLbls[targetIdx];
                int finTarget = f.loopFinallyDepth[targetIdx];
                if (f.finallyDepth > finTarget)
                    runActiveFinallies(finTarget);
                if (!f.terminated)
                {
                    f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(target); f.bodyBuf.putNl();
                    f.terminated = true;
                }
            }
            return;
        }
        if (auto cs = s.isContinueStatement())
        {
            int targetIdx = -1;
            int maxLoop = f.loopDepth < 64 ? f.loopDepth : 64;
            if (cs.ident)
            {
                for (int i = maxLoop - 1; i >= 0; i--)
                {
                    if (f.loopNames[i] is cs.ident && f.contLbls[i] > 0)
                    {
                        targetIdx = i;
                        break;
                    }
                }
            }
            if (targetIdx < 0)
            {
                for (int i = maxLoop - 1; i >= 0; i--)
                {
                    if (f.contLbls[i] > 0)
                    {
                        targetIdx = i;
                        break;
                    }
                }
            }
            if (targetIdx >= 0 && f.contLbls[targetIdx] > 0)
            {
                int target = f.contLbls[targetIdx];
                int finTarget = f.loopFinallyDepth[targetIdx];
                if (f.finallyDepth > finTarget)
                    runActiveFinallies(finTarget);
                if (!f.terminated)
                {
                    f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(target); f.bodyBuf.putNl();
                    f.terminated = true;
                }
            }
            return;
        }
        if (auto gs = s.isGotoStatement())
        {
            int targetGen = 0;
            if (f.labelScopeGen != 0 && f.curFinallyBody !is null && stmtContainsLabel(f.curFinallyBody, gs.ident))
                targetGen = f.labelScopeGen;
            int lid = f.getOrCreateLabelInScope(gs.ident, targetGen);
            if (f.finallyDepth > 0 && targetGen == 0)
            {
                LabelBinding* lb = f.findLabelInScope(gs.ident, targetGen);
                int finTarget = f.finallyDepth;
                if (lb !is null && lb.defined)
                {
                    finTarget = lb.finallyDepth;
                }
                else
                {
                    finTarget = 0;
                    int fiStart = f.finallyDepth < 64 ? f.finallyDepth - 1 : 63;
                    for (int fi = fiStart; fi >= 0; fi--)
                    {
                        if (stmtContainsLabel(f.activeFinallyTryBodies[fi], gs.ident))
                        {
                            finTarget = fi + 1;
                            break;
                        }
                    }
                }
                if (f.finallyDepth > finTarget)
                    runActiveFinallies(finTarget);
            }
            if (!f.terminated)
            {
                f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lid); f.bodyBuf.putNl();
                f.terminated = true;
            }
            return;
        }
        if (auto ts = s.isThrowStatement())
        {
            PirVal obj = emitExpr(ts.exp);
            if (f.terminated) return;
            ensureRt("_d_throw", ".proc extern @_d_throw (%obj: ptr) : void, cc \"c\"");
            int[1] targs;
            targs[0] = emitCoerce(obj, Type.tvoidptr);
            emitCallOrInvoke("_d_throw", 0, -1, targs.ptr, 1, "void");
            f.bodyBuf.putStr("    unreachable\n");
            f.terminated = true;
            return;
        }
        if (auto tcs = s.isTryCatchStatement())
        {
            emitTryCatchStmt(tcs);
            return;
        }
        if (auto tfs = s.isTryFinallyStatement())
        {
            emitTryFinallyStmt(tfs);
            return;
        }
        if (auto sds = s.isSwitchErrorStatement())
        {
            ensureRt("_d_assertp", ".proc extern @_d_assertp (%file: ptr, %line: i32 zeroext) : void, cc \"c\", noreturn");
            const(char)* fn = sds.loc.filename ? sds.loc.filename : "<switch>";
            int fid = mod.internCString(fn);
            int fr = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(fr);
            f.bodyBuf.putStr(" = addr @__d_str_"); f.bodyBuf.putInt(cast(long)fid); f.bodyBuf.putNl();
            int[2] aargs;
            aargs[0] = fr;
            aargs[1] = emitConstInt("i32", cast(long)sds.loc.linnum);
            emitCallOrInvoke("_d_assertp", 0, -1, aargs.ptr, 2, "void");
            f.bodyBuf.putStr("    unreachable\n");
            f.terminated = true;
            return;
        }
    }

    int findSwitchCaseLbl(CaseStatement cs)
    {
        for (size_t i = 0; i < f.curSwitchNumCases; i++)
        {
            if (f.curSwitchCases[i] is cs)
                return f.curSwitchCaseLbls[i];
        }
        return -1;
    }

    int findSwitchCaseIdx(CaseStatement cs, CaseStatement* cArr, size_t nc)
    {
        for (size_t i = 0; i < nc; i++)
        {
            if (cArr[i] is cs)
                return cast(int)i;
        }
        return -1;
    }

    bool isEmptySwitchStmt(Statement s)
    {
        if (!s)
            return true;
        if (auto es = s.isExpStatement())
            return es.exp is null;
        if (auto ss = s.isScopeStatement())
            return isEmptySwitchStmt(ss.statement);
        if (auto cs = s.isCompoundStatement())
        {
            for (size_t i = 0; i < cs.statements.length; i++)
            {
                if (!isEmptySwitchStmt(cs.statements[i]))
                    return false;
            }
            return true;
        }
        return false;
    }

    CaseStatement firstCaseInStmt(Statement s)
    {
        if (!s)
            return null;
        if (auto cs = s.isCaseStatement())
            return cs;
        if (auto ss = s.isScopeStatement())
            return firstCaseInStmt(ss.statement);
        if (auto comp = s.isCompoundStatement())
        {
            for (size_t i = 0; i < comp.statements.length; i++)
            {
                Statement sub = comp.statements[i];
                if (isEmptySwitchStmt(sub))
                    continue;
                return firstCaseInStmt(sub);
            }
        }
        return null;
    }

    void collectSwitchFallthroughs(Statement s, CaseStatement* cArr, int* fallIdx, size_t nc)
    {
        if (!s)
            return;
        if (auto cs = s.isCaseStatement())
        {
            CaseStatement nxt = firstCaseInStmt(cs.statement);
            if (nxt !is null)
            {
                int ci = findSwitchCaseIdx(cs, cArr, nc);
                int ni = findSwitchCaseIdx(nxt, cArr, nc);
                if (ci >= 0 && ni >= 0 && ci != ni)
                    fallIdx[ci] = ni;
            }
            collectSwitchFallthroughs(cs.statement, cArr, fallIdx, nc);
            return;
        }
        if (auto ss = s.isScopeStatement())
        {
            collectSwitchFallthroughs(ss.statement, cArr, fallIdx, nc);
            return;
        }
        if (auto comp = s.isCompoundStatement())
        {
            size_t n = comp.statements.length;
            for (size_t i = 0; i < n; i++)
            {
                Statement cur = comp.statements[i];
                if (auto cs = cur ? cur.isCaseStatement() : null)
                {
                    if (isEmptySwitchStmt(cs.statement))
                    {
                        for (size_t j = i + 1; j < n; j++)
                        {
                            Statement nx = comp.statements[j];
                            if (isEmptySwitchStmt(nx))
                                continue;
                            CaseStatement nxt = firstCaseInStmt(nx);
                            if (nxt !is null)
                            {
                                int ci = findSwitchCaseIdx(cs, cArr, nc);
                                int ni = findSwitchCaseIdx(nxt, cArr, nc);
                                if (ci >= 0 && ni >= 0 && ci != ni)
                                    fallIdx[ci] = ni;
                            }
                            break;
                        }
                    }
                }
                collectSwitchFallthroughs(cur, cArr, fallIdx, nc);
            }
        }
    }

    void emitSwitchStmt(SwitchStatement sw)
    {
        Identifier myLbl = f.pendingLabelName;
        f.pendingLabelName = null;
        PirVal cv = emitExpr(sw.condition);
        if (f.terminated) return;
        Type condTy = sw.condition ? sw.condition.type : Type.tint64;

        size_t nc = sw.cases ? sw.cases.length : 0;
        CaseStatement* cArr = nc > 0 ? cast(CaseStatement*)malloc(nc * CaseStatement.sizeof) : null;
        int* lArr = nc > 0 ? cast(int*)malloc(nc * int.sizeof) : null;
        for (size_t i = 0; i < nc; i++)
        {
            cArr[i] = (*sw.cases)[i];
            lArr[i] = f.freshLbl();
        }
        int lEnd = f.freshLbl();
        int lDef = sw.sdefault ? f.freshLbl() : lEnd;

        // Check eligibility for native PIR `switch.<I>` with `.case` / `.range_s` / `.range_u`
        bool canUseNativeSwitch = isIntLikeType(condTy) && !sw.hasVars;
        if (canUseNativeSwitch)
        {
            for (size_t i = 0; i < nc; i++)
            {
                if (!cArr[i] || !cArr[i].exp || cArr[i].exp.isIntegerExp() is null)
                {
                    canUseNativeSwitch = false;
                    break;
                }
            }
        }

        if (canUseNativeSwitch)
        {
            const(char)* swScalar = pirScalarType(condTy);
            int swBits = intBitWidth(condTy);
            bool isUns = isUnsignedIntType(condTy);
            int cReg = emitCoerce(cv, condTy);

            // Detect empty-case fallthrough chains (from CaseRangeStatement or stacked cases)
            int* fallIdx = nc > 0 ? cast(int*)malloc(nc * int.sizeof) : null;
            int* effLbl = nc > 0 ? cast(int*)malloc(nc * int.sizeof) : null;
            ulong* uVals = nc > 0 ? cast(ulong*)malloc(nc * ulong.sizeof) : null;
            long* sVals = nc > 0 ? cast(long*)malloc(nc * long.sizeof) : null;
            int* armLbls = nc > 0 ? cast(int*)malloc(nc * int.sizeof) : null;

            for (size_t i = 0; i < nc; i++)
            {
                fallIdx[i] = -1;
                effLbl[i] = lArr[i];
            }
            if (nc > 1)
            {
                collectSwitchFallthroughs(sw._body, cArr, fallIdx, nc);
                for (size_t i = 0; i < nc; i++)
                {
                    int cur = cast(int)i;
                    int hops = 0;
                    while (fallIdx[cur] >= 0 && hops < cast(int)nc)
                    {
                        cur = fallIdx[cur];
                        hops += 1;
                    }
                    effLbl[i] = lArr[cur];
                }
            }

            // Normalize case constants to target switch width and sort for range coalescing
            for (size_t i = 0; i < nc; i++)
            {
                ulong uv = cast(ulong)cArr[i].exp.isIntegerExp().getInteger();
                if (isUns)
                {
                    if (swBits == 8) uv = uv & 0xFFUL;
                    else if (swBits == 16) uv = uv & 0xFFFFUL;
                    else if (swBits == 32) uv = uv & 0xFFFFFFFFUL;
                    uVals[i] = uv;
                    sVals[i] = cast(long)uv;
                }
                else
                {
                    long sv = cast(long)uv;
                    if (swBits == 8)
                    {
                        sv = sv & 0xFFL;
                        if (sv >= 128L) sv -= 256L;
                    }
                    else if (swBits == 16)
                    {
                        sv = sv & 0xFFFFL;
                        if (sv >= 32768L) sv -= 65536L;
                    }
                    else if (swBits == 32)
                    {
                        sv = sv & 0xFFFFFFFFL;
                        if (sv >= 2147483648L) sv -= 4294967296L;
                    }
                    sVals[i] = sv;
                    uVals[i] = uv;
                }
                armLbls[i] = effLbl[i];
            }

            // Deterministic insertion sort by case value
            for (size_t i = 1; i < nc; i++)
            {
                ulong ku = uVals[i];
                long ks = sVals[i];
                int kl = armLbls[i];
                size_t j = i;
                while (j > 0)
                {
                    bool greater = isUns ? (uVals[j - 1] > ku) : (sVals[j - 1] > ks);
                    if (!greater)
                        break;
                    uVals[j] = uVals[j - 1];
                    sVals[j] = sVals[j - 1];
                    armLbls[j] = armLbls[j - 1];
                    j -= 1;
                }
                uVals[j] = ku;
                sVals[j] = ks;
                armLbls[j] = kl;
            }

            // Emit native PIR `switch.<I>` with `.case` and `.range_s`/`.range_u`
            f.bodyBuf.putStr("    switch.");
            f.bodyBuf.putStr(swScalar);
            f.bodyBuf.putChar(' ');
            f.bodyBuf.putReg(cReg);
            f.bodyBuf.putStr(", ");
            f.bodyBuf.putLbl(lDef);
            f.bodyBuf.putNl();

            size_t idx = 0;
            while (idx < nc)
            {
                int tgt = armLbls[idx];
                size_t endIdx = idx;
                while (endIdx + 1 < nc)
                {
                    bool isDup = isUns ? (uVals[endIdx + 1] == uVals[endIdx]) : (sVals[endIdx + 1] == sVals[endIdx]);
                    if (isDup)
                    {
                        endIdx += 1;
                        continue;
                    }
                    if (armLbls[endIdx + 1] != tgt)
                        break;
                    bool contig = false;
                    if (isUns)
                        contig = (uVals[endIdx] < 0xFFFFFFFFFFFFFFFFUL && uVals[endIdx + 1] == uVals[endIdx] + 1UL);
                    else
                        contig = (sVals[endIdx] < 0x7FFFFFFFFFFFFFFFL && sVals[endIdx + 1] == sVals[endIdx] + 1L);
                    if (!contig)
                        break;
                    endIdx += 1;
                }
                bool isRange = isUns ? (uVals[endIdx] > uVals[idx]) : (sVals[endIdx] > sVals[idx]);
                if (isRange)
                {
                    if (isUns)
                    {
                        f.bodyBuf.putStr("        .range_u ");
                        f.bodyBuf.putUInt(uVals[idx]);
                        f.bodyBuf.putStr(", ");
                        f.bodyBuf.putUInt(uVals[endIdx]);
                    }
                    else
                    {
                        f.bodyBuf.putStr("        .range_s ");
                        f.bodyBuf.putInt(sVals[idx]);
                        f.bodyBuf.putStr(", ");
                        f.bodyBuf.putInt(sVals[endIdx]);
                    }
                    f.bodyBuf.putStr(", ");
                    f.bodyBuf.putLbl(tgt);
                    f.bodyBuf.putNl();
                }
                else
                {
                    f.bodyBuf.putStr("        .case ");
                    if (isUns)
                        f.bodyBuf.putUInt(uVals[idx]);
                    else
                        f.bodyBuf.putInt(sVals[idx]);
                    f.bodyBuf.putStr(", ");
                    f.bodyBuf.putLbl(tgt);
                    f.bodyBuf.putNl();
                }
                idx = endIdx + 1;
                // Skip any duplicate values immediately following
                while (idx < nc)
                {
                    bool isDup = isUns ? (uVals[idx] == uVals[endIdx]) : (sVals[idx] == sVals[endIdx]);
                    if (!isDup)
                        break;
                    idx += 1;
                }
            }
            f.bodyBuf.putStr("    .endswitch\n");

            if (fallIdx) free(fallIdx);
            if (effLbl) free(effLbl);
            if (uVals) free(uVals);
            if (sVals) free(sVals);
            if (armLbls) free(armLbls);
        }
        else if (isSliceType(condTy))
        {
            // String / slice switch fallback using `_d_arrayeq`
            long esz = typeSize(elemTypeOf(condTy));
            if (esz < 1) esz = 1;
            int clen = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(clen);
            f.bodyBuf.putStr(" = load.i64 "); f.bodyBuf.putReg(cv.reg); f.bodyBuf.putStr(", align 8\n");
            int cps = emitPtrOffset(cv.reg, 8);
            int cptr = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(cptr);
            f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(cps); f.bodyBuf.putStr(", align 8\n");
            ensureRt("_d_arrayeq", ".proc extern @_d_arrayeq (%es: i64, %a: ptr, %al: i64, %b: ptr, %bl: i64) : i32, cc \"c\", signext");
            for (size_t i = 0; i < nc; i++)
            {
                int lNext = f.freshLbl();
                PirVal kv = emitExpr(cArr[i].exp);
                int ks = emitCoerce(kv, condTy);
                int klen = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(klen);
                f.bodyBuf.putStr(" = load.i64 "); f.bodyBuf.putReg(ks); f.bodyBuf.putStr(", align 8\n");
                int kps = emitPtrOffset(ks, 8);
                int kptr = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(kptr);
                f.bodyBuf.putStr(" = load.ptr "); f.bodyBuf.putReg(kps); f.bodyBuf.putStr(", align 8\n");
                int[5] eqargs;
                eqargs[0] = emitConstInt("i64", esz);
                eqargs[1] = cptr; eqargs[2] = clen;
                eqargs[3] = kptr; eqargs[4] = klen;
                int eq32 = emitCallOrInvoke("_d_arrayeq", 0, -1, eqargs.ptr, 5, "i32");
                int eq = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(eq);
                f.bodyBuf.putStr(" = cmp_ne.i32 "); f.bodyBuf.putReg(eq32); f.bodyBuf.putStr(", 0\n");
                f.bodyBuf.putStr("    br "); f.bodyBuf.putReg(eq);
                f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lArr[i]);
                f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lNext); f.bodyBuf.putNl();
                f.bodyBuf.putLbl(lNext); f.bodyBuf.putStr(":\n");
            }
            f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lDef); f.bodyBuf.putNl();
        }
        else
        {
            // Dynamic / non-constant case expression compare chain fallback
            Type swCmpTy = isUnsignedIntType(sw.condition.type) ? Type.tuns64 : Type.tint64;
            int c64 = emitCoerce(cv, swCmpTy);
            for (size_t i = 0; i < nc; i++)
            {
                int lNext = f.freshLbl();
                PirVal kv = emitExpr(cArr[i].exp);
                int k64 = emitCoerce(kv, swCmpTy);
                int eq = f.freshReg();
                f.bodyBuf.putStr("    "); f.bodyBuf.putReg(eq);
                f.bodyBuf.putStr(" = cmp_eq.i64 "); f.bodyBuf.putReg(c64); f.bodyBuf.putStr(", "); f.bodyBuf.putReg(k64); f.bodyBuf.putNl();
                f.bodyBuf.putStr("    br "); f.bodyBuf.putReg(eq);
                f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lArr[i]);
                f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lNext); f.bodyBuf.putNl();
                f.bodyBuf.putLbl(lNext); f.bodyBuf.putStr(":\n");
            }
            f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lDef); f.bodyBuf.putNl();
        }

        // Save outer switch state
        CaseStatement* prevCases = f.curSwitchCases;
        int* prevLbls = f.curSwitchCaseLbls;
        size_t prevNum = f.curSwitchNumCases;
        int prevDef = f.curSwitchDefLbl;
        int prevSwFin = f.curSwitchFinallyDepth;

        f.curSwitchCases = cArr;
        f.curSwitchCaseLbls = lArr;
        f.curSwitchNumCases = nc;
        f.curSwitchDefLbl = lDef;
        f.curSwitchFinallyDepth = f.finallyDepth;

        if (f.loopDepth < 64)
        {
            f.breakLbls[f.loopDepth] = lEnd;
            f.contLbls[f.loopDepth] = -1;
            f.loopFinallyDepth[f.loopDepth] = f.finallyDepth;
            f.loopNames[f.loopDepth] = myLbl;
        }
        f.loopDepth += 1;

        f.terminated = true; // body starts at first case/default label
        emitStmt(sw._body);
        if (!f.terminated)
        {
            f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lEnd); f.bodyBuf.putNl();
        }

        f.loopDepth -= 1;
        f.curSwitchCases = prevCases;
        f.curSwitchCaseLbls = prevLbls;
        f.curSwitchNumCases = prevNum;
        f.curSwitchDefLbl = prevDef;
        f.curSwitchFinallyDepth = prevSwFin;

        if (cArr) free(cArr);
        if (lArr) free(lArr);

        f.bodyBuf.putLbl(lEnd); f.bodyBuf.putStr(":\n");
        f.terminated = false;
        resetLocTracking();
    }

    void emitTryCatchStmt(TryCatchStatement tcs)
    {
        int lCatch = f.freshLbl();
        int lEnd = f.freshLbl();

        // Emit try body with `lCatch` on the unwind stack
        if (f.unwindDepth < 64)
            f.unwindLbls[f.unwindDepth] = lCatch;
        f.unwindDepth += 1;
        emitStmt(tcs._body);
        f.unwindDepth -= 1;
        if (!f.terminated)
        {
            f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lEnd); f.bodyBuf.putNl();
        }

        // Unwind landing pad
        int exnReg = f.freshReg();
        f.bodyBuf.putLbl(lCatch);
        f.bodyBuf.putStr(" ("); f.bodyBuf.putReg(exnReg); f.bodyBuf.putStr(": ptr):\n");
        f.terminated = false;
        resetLocTracking();

        if (tcs.catches)
        {
            for (size_t i = 0; i < tcs.catches.length; i++)
            {
                Catch c = (*tcs.catches)[i];
                if (!c)
                    continue;
                int lMatch = f.freshLbl();
                int lNext = f.freshLbl();
                int castReg = exnReg;

                if (c.type && isClassType(c.type))
                {
                    ClassDeclaration cd = baseTypeOf(c.type).isTypeClass().sym;
                    enqueueClass(cd);
                    ensureRt("_d_dynamic_cast", ".proc extern @_d_dynamic_cast (%obj: ptr, %ci: ptr) : ptr, cc \"c\"");
                    char* cn = mangleClass(cd);
                    int ciReg = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(ciReg);
                    f.bodyBuf.putStr(" = addr @__d_ci_"); f.bodyBuf.putStr(cn); f.bodyBuf.putNl();
                    free(cn);
                    int[2] cargs;
                    cargs[0] = exnReg;
                    cargs[1] = ciReg;
                    castReg = emitCallOrInvoke("_d_dynamic_cast", 0, -1, cargs.ptr, 2, "ptr");
                    int ok = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(ok);
                    f.bodyBuf.putStr(" = cmp_ne.ptr "); f.bodyBuf.putReg(castReg); f.bodyBuf.putStr(", null\n");
                    f.bodyBuf.putStr("    br "); f.bodyBuf.putReg(ok);
                    f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lMatch);
                    f.bodyBuf.putStr(", "); f.bodyBuf.putLbl(lNext); f.bodyBuf.putNl();
                }
                else
                {
                    f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lMatch); f.bodyBuf.putNl();
                }

                f.bodyBuf.putLbl(lMatch); f.bodyBuf.putStr(":\n");
                f.terminated = false;
                if (c.var)
                {
                    int coff = (f.ownClosure !is null) ? cast(int)f.ownClosure.findVar(c.var) : -1;
                    if (coff >= 0 && f.closureReg > 0)
                    {
                        int vslot = emitPtrOffset(f.closureReg, coff);
                        f.bodyBuf.putStr("    store.ptr "); f.bodyBuf.putReg(castReg);
                        f.bodyBuf.putStr(", "); f.bodyBuf.putReg(vslot); f.bodyBuf.putStr(", align 8\n");
                        f.bindLocal(c.var, -1, coff, false);
                        emitDbgDeclareVar(c.var, vslot, 0, false);
                    }
                    else
                    {
                        int vslot = emitAllocaScalar(Type.tvoidptr);
                        f.bodyBuf.putStr("    store.ptr "); f.bodyBuf.putReg(castReg);
                        f.bodyBuf.putStr(", "); f.bodyBuf.putReg(vslot); f.bodyBuf.putStr(", align 8\n");
                        f.bindLocal(c.var, vslot, -1, false);
                        emitDbgDeclareVar(c.var, vslot, 0, true);
                    }
                }
                emitStmt(c.handler);
                if (!f.terminated)
                {
                    f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lEnd); f.bodyBuf.putNl();
                }

                f.bodyBuf.putLbl(lNext); f.bodyBuf.putStr(":\n");
                f.terminated = false;
            }
        }

        // No catch matched -> re-propagate exception!
        if (f.unwindDepth > 0)
        {
            int uidx = f.unwindDepth < 64 ? f.unwindDepth - 1 : 63;
            f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(f.unwindLbls[uidx]);
            f.bodyBuf.putChar('('); f.bodyBuf.putReg(exnReg); f.bodyBuf.putStr(")\n");
        }
        else
        {
            f.bodyBuf.putStr("    resume "); f.bodyBuf.putReg(exnReg); f.bodyBuf.putNl();
        }

        f.bodyBuf.putLbl(lEnd); f.bodyBuf.putStr(":\n");
        f.terminated = false;
    }

    void emitTryFinallyStmt(TryFinallyStatement tfs)
    {
        int lUnwind = f.freshLbl();
        int lNormal = f.freshLbl();
        int lEnd = f.freshLbl();

        // Register finally on both unwind stack (for exceptions) and activeFinallies (for returns/break/continue/goto)
        int outerUnwindDepth = f.unwindDepth;
        if (f.unwindDepth < 64)
            f.unwindLbls[f.unwindDepth] = lUnwind;
        f.unwindDepth += 1;
        if (f.finallyDepth < 64)
        {
            f.activeFinallies[f.finallyDepth] = tfs.finalbody;
            f.activeFinallyTryBodies[f.finallyDepth] = tfs._body;
            f.activeFinallyUnwindDepth[f.finallyDepth] = outerUnwindDepth;
        }
        f.finallyDepth += 1;

        emitStmt(tfs._body);

        f.finallyDepth -= 1;
        f.unwindDepth -= 1;

        if (!f.terminated)
        {
            f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lNormal); f.bodyBuf.putNl();
        }

        // Normal fallthrough path -> run finally then continue
        f.bodyBuf.putLbl(lNormal); f.bodyBuf.putStr(":\n");
        f.terminated = false;
        resetLocTracking();
        emitScopedFinallyBody(tfs.finalbody);
        if (!f.terminated)
        {
            f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(lEnd); f.bodyBuf.putNl();
        }

        // Exception unwind path -> run finally then resume!
        int exnReg = f.freshReg();
        f.bodyBuf.putLbl(lUnwind);
        f.bodyBuf.putStr(" ("); f.bodyBuf.putReg(exnReg); f.bodyBuf.putStr(": ptr):\n");
        f.terminated = false;
        resetLocTracking();
        emitScopedFinallyBody(tfs.finalbody);
        if (!f.terminated)
        {
            if (f.unwindDepth > 0)
            {
                int uidx = f.unwindDepth < 64 ? f.unwindDepth - 1 : 63;
                f.bodyBuf.putStr("    jmp "); f.bodyBuf.putLbl(f.unwindLbls[uidx]);
                f.bodyBuf.putChar('('); f.bodyBuf.putReg(exnReg); f.bodyBuf.putStr(")\n");
            }
            else
            {
                f.bodyBuf.putStr("    resume "); f.bodyBuf.putReg(exnReg); f.bodyBuf.putNl();
            }
        }

        f.bodyBuf.putLbl(lEnd); f.bodyBuf.putStr(":\n");
        f.terminated = false;
    }

    // ---------------------------------------------------------------------
    // Function Emission
    // ---------------------------------------------------------------------

    void emitFunc(FuncDeclaration fd)
    {
        if (!fd || !fd.fbody)
            return;

        char* mangled = mangleFunc(fd);
        auto tf = fd.type ? fd.type.isTypeFunction() : null;
        bool isC = isExternCFunc(fd);
        bool retPtr = funcReturnsByPtr(fd);
        bool retRef = (tf !is null && tf.isRef);
        bool hasThis = funcHasHiddenThis(fd);
        const(char)* retPirTy = funcReturnPirType(fd);

        f.reset(fd);
        f.retByPtr = retPtr;
        f.retByRef = retRef;

        // Emit structured `-g` debug records for this procedure (`.dbg_proc_type` + `.dbg_proc`)
        if (mod.emitDebug)
        {
            const(char)* fname = fd.loc.filename ? fd.loc.filename : "<unknown>";
            int fid = mod.internFile(fname);
            uint line = fd.loc.linnum > 0 ? fd.loc.linnum : 1;
            const(char)* srcName = fd.ident ? fd.ident.toChars() : mangled;
            int ftId = mod.nextDbgId;
            mod.nextDbgId += 1;
            int spId = mod.nextDbgId;
            mod.nextDbgId += 1;

            mod.dbgBuf.putStr(".dbg_proc_type !ft");
            mod.dbgBuf.putInt(cast(long)ftId);
            mod.dbgBuf.putStr(", ret=");
            const(char)* retDbg = (tf && tf.next && !isVoidType(tf.next)) ? dbgTypeIdFor(tf.next) : null;
            mod.dbgBuf.putStr(retDbg ? retDbg : "void");
            mod.dbgBuf.putStr(", params=(");
            if (tf)
            {
                size_t nfp = tf.parameterList.length;
                for (size_t i = 0; i < nfp; i++)
                {
                    if (i > 0) mod.dbgBuf.putStr(", ");
                    Parameter fp = tf.parameterList[i];
                    const(char)* ptDbg = (fp && fp.type) ? dbgTypeIdFor(fp.type) : null;
                    mod.dbgBuf.putStr(ptDbg ? ptDbg : "!t_i64");
                }
            }
            mod.dbgBuf.putStr(")\n");

            mod.dbgBuf.putStr(".dbg_proc !sp");
            mod.dbgBuf.putInt(cast(long)spId);
            mod.dbgBuf.putStr(", name=");
            mod.dbgBuf.putPirEscapedStr(srcName);
            mod.dbgBuf.putStr(", link=");
            mod.dbgBuf.putPirEscapedStr(mangled);
            mod.dbgBuf.putStr(", file=");
            mod.dbgBuf.putInt(cast(long)fid);
            mod.dbgBuf.putStr(", line=");
            mod.dbgBuf.putInt(cast(long)line);
            mod.dbgBuf.putStr(", type=!ft");
            mod.dbgBuf.putInt(cast(long)ftId);
            mod.dbgBuf.putStr(", scope=!cu0\n");

            f.curDbgSpId = spId;
            emitLocIfChanged(fd.loc);
        }

        // Bind `%__ret` and `%this` into virtual regs via native `copy.ptr`
        if (retPtr)
        {
            int rr = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(rr);
            f.bodyBuf.putStr(" = copy.ptr %__ret\n");
            f.retSlotReg = rr;
        }
        if (hasThis)
        {
            int tr = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(tr);
            f.bodyBuf.putStr(" = copy.ptr %this\n");
            f.thisReg = tr;
        }

        // If this is extern(C) main, initialize globals/module ctors first!
        if (isC && strcmp(mangled, "main") == 0)
        {
            f.bodyBuf.putStr("    call @__d_module_init()\n");
        }

        // Allocate closure frame if any local/param is captured by nested functions
        if (funcNeedsFrame(fd))
        {
            ClosureLayout* cl = getClosureLayout(fd);
            f.ownClosure = cl;
            long csz = cl.totalSize < 8 ? 8 : cl.totalSize;
            if (fd.needsClosure())
            {
                ensureRt("_d_allocmemory", ".proc extern @_d_allocmemory (%sz: i64) : ptr, cc \"c\"");
                int[1] aargs;
                aargs[0] = emitConstInt("i64", csz);
                f.closureReg = emitCallOrInvoke("_d_allocmemory", 0, -1, aargs.ptr, 1, "ptr");
            }
            else
            {
                f.closureReg = emitAllocaBytes(csz, 8);
                emitZeroMem(f.closureReg, csz, 8);
            }
            if (cl.parentLinkOff >= 0 && f.thisReg > 0)
            {
                int ps = emitPtrOffset(f.closureReg, cl.parentLinkOff);
                f.bodyBuf.putStr("    store.ptr "); f.bodyBuf.putReg(f.thisReg);
                f.bodyBuf.putStr(", "); f.bodyBuf.putReg(ps); f.bodyBuf.putStr(", align 8\n");
            }
            if (fd.vthis && fd.vthis.nestedrefs.length > 0 && f.thisReg > 0)
            {
                long off = cl.findVar(fd.vthis);
                if (off >= 0)
                {
                    int vs = emitPtrOffset(f.closureReg, off);
                    f.bodyBuf.putStr("    store.ptr "); f.bodyBuf.putReg(f.thisReg);
                    f.bodyBuf.putStr(", "); f.bodyBuf.putReg(vs); f.bodyBuf.putStr(", align 8\n");
                    f.bindLocal(fd.vthis, -1, cast(int)off, false);
                }
            }
        }

        // Bind formal parameters into local stack slots (or closure slots if captured)
        if (fd.parameters && tf)
        {
            size_t nparams = fd.parameters.length;
            size_t nformals = tf.parameterList.length;
            for (size_t i = 0; i < nparams; i++)
            {
                VarDeclaration pv = (*fd.parameters)[i];
                if (!pv)
                    continue;
                Parameter fp = i < nformals ? tf.parameterList[i] : null;
                bool isRef = pv.isRef() || pv.isOut() || (fp !is null && fp.isReference());
                bool isLazy = ((pv.storage_class & STC.lazy_) != 0) || (fp !is null && (fp.storageClass & STC.lazy_) != 0);
                int coff = (f.ownClosure !is null) ? cast(int)f.ownClosure.findVar(pv) : -1;

                if (isRef)
                {
                    int dst = (coff >= 0) ? emitPtrOffset(f.closureReg, coff) : emitAllocaScalar(Type.tvoidptr);
                    f.bodyBuf.putStr("    store.ptr %p"); f.bodyBuf.putInt(cast(long)i);
                    f.bodyBuf.putStr(", "); f.bodyBuf.putReg(dst); f.bodyBuf.putStr(", align 8\n");
                    f.bindLocal(pv, coff >= 0 ? -1 : dst, coff, true);
                    emitDbgDeclareVar(pv, dst, cast(int)(i + 1), coff < 0);
                }
                else if (isVaListType(pv.type))
                {
                    int src = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(src);
                    f.bodyBuf.putStr(" = copy.ptr %p"); f.bodyBuf.putInt(cast(long)i); f.bodyBuf.putNl();
                    f.bindLocal(pv, src, -1, false);
                    emitDbgDeclareVar(pv, src, cast(int)(i + 1), false);
                }
                else if (isLazy || isAggValueType(pv.type))
                {
                    long sz = isLazy ? 16 : typeSize(pv.type);
                    int al = isLazy ? 8 : typeAlign(pv.type);
                    int dst = (coff >= 0) ? emitPtrOffset(f.closureReg, coff) : emitAllocaBytes(sz, al);
                    int src = f.freshReg();
                    f.bodyBuf.putStr("    "); f.bodyBuf.putReg(src);
                    f.bodyBuf.putStr(" = copy.ptr %p"); f.bodyBuf.putInt(cast(long)i); f.bodyBuf.putNl();
                    emitMemcpyConst(dst, src, sz, al);
                    f.bindLocal(pv, coff >= 0 ? -1 : dst, coff, false);
                    emitDbgDeclareVar(pv, dst, cast(int)(i + 1), coff < 0);
                }
                else
                {
                    const(char)* st = pirScalarType(pv.type);
                    if (strcmp(st, "void") == 0) st = "i64";
                    int al = typeAlign(pv.type);
                    if (al < 1) al = 1;
                    int dst = (coff >= 0) ? emitPtrOffset(f.closureReg, coff) : emitAllocaScalar(pv.type);
                    f.bodyBuf.putStr("    store."); f.bodyBuf.putStr(st);
                    f.bodyBuf.putStr(" %p"); f.bodyBuf.putInt(cast(long)i);
                    f.bodyBuf.putStr(", "); f.bodyBuf.putReg(dst);
                    f.bodyBuf.putStr(", align "); f.bodyBuf.putInt(cast(long)al); f.bodyBuf.putNl();
                    f.bindLocal(pv, coff >= 0 ? -1 : dst, coff, false);
                    emitDbgDeclareVar(pv, dst, cast(int)(i + 1), coff < 0);
                }
            }
        }

        // Bind `vresult` if present
        if (fd.vresult)
            emitLocalDecl(fd.vresult);

        // Emit body statements
        emitStmt(fd.fbody);

        // Ensure function ends with a valid terminator
        if (!f.terminated)
        {
            if (isC && strcmp(mangled, "main") == 0)
                f.bodyBuf.putStr("    call @__d_module_fini()\n");
            if (strcmp(retPirTy, "void") == 0)
            {
                f.bodyBuf.putStr("    ret\n");
            }
            else if (strcmp(retPirTy, "ptr") == 0)
            {
                int z = emitConstNull();
                f.bodyBuf.putStr("    ret "); f.bodyBuf.putReg(z); f.bodyBuf.putNl();
            }
            else if (strcmp(retPirTy, "f32") == 0 || strcmp(retPirTy, "f64") == 0)
            {
                int z = emitConstFloat(tf ? tf.next : Type.tfloat64, 0.0);
                f.bodyBuf.putStr("    ret "); f.bodyBuf.putReg(z); f.bodyBuf.putNl();
            }
            else
            {
                int z = emitConstInt(retPirTy, 0);
                f.bodyBuf.putStr("    ret "); f.bodyBuf.putReg(z); f.bodyBuf.putNl();
            }
        }

        // Assemble final function text into `mod.funcBuf`
        bool useCC = funcUsesCCall(fd);
        bool isExportC = isUnmangledExternC(fd);
        if (isExportC)
            mod.funcBuf.putStr(".proc export ");
        else
            mod.funcBuf.putStr(".proc ");
        mod.funcBuf.putPirSym(mangled);
        mod.funcBuf.putStr(" (");
        emitFuncSignatureParams(mod.funcBuf, fd, true);
        mod.funcBuf.putStr(") : ");
        mod.funcBuf.putStr(retPirTy);
        mod.funcBuf.putStr(useCC ? ", cc \"c\"" : ", cc \"internal\"");
        const(char)* retExt = funcReturnExtAttr(fd);
        if (retExt !is null)
        {
            mod.funcBuf.putStr(", ");
            mod.funcBuf.putStr(retExt);
        }
        if (tf && tf.next && baseTypeOf(tf.next).ty == TY.Tnoreturn)
            mod.funcBuf.putStr(", noreturn");
        if (f.curDbgSpId > 0)
        {
            mod.funcBuf.putStr(", !dbg !sp");
            mod.funcBuf.putInt(cast(long)f.curDbgSpId);
        }
        mod.funcBuf.putStr("\nentry:\n");
        if (f.entryBuf.len > 0)
            mod.funcBuf.putBytes(f.entryBuf.data, f.entryBuf.len);
        if (f.bodyBuf.len > 0)
            mod.funcBuf.putBytes(f.bodyBuf.data, f.bodyBuf.len);
        mod.funcBuf.putStr(".endproc\n\n");
        free(mangled);
    }

    // ---------------------------------------------------------------------
    // Module Init (`@__d_module_init`) and C `main` Wrapper
    // ---------------------------------------------------------------------

    void emitModuleInit()
    {
        mod.markDefined("__d_module_init");
        f.reset(null);

        // Initialize all globals requiring runtime initialization
        for (size_t i = 0; i < pendingInitsLen; i++)
        {
            VarDeclaration vd = pendingInits[i].vd;
            int ga = f.freshReg();
            f.bodyBuf.putStr("    "); f.bodyBuf.putReg(ga);
            f.bodyBuf.putStr(" = addr "); f.bodyBuf.putPirSym(pendingInits[i].mangled); f.bodyBuf.putNl();
            if (vd._init && !vd._init.isVoidInitializer())
                emitInitializerToAddr(ga, vd._init, vd.type);
            else
                emitDefaultInitToAddr(ga, vd.type);
        }

        // Run all `shared static this()` and `static this()` constructors
        for (size_t i = 0; i < modCtorsLen; i++)
        {
            char* cm = mangleFunc(modCtors[i]);
            f.bodyBuf.putStr("    call "); f.bodyBuf.putPirSym(cm); f.bodyBuf.putStr("()\n");
            free(cm);
        }

        f.bodyBuf.putStr("    ret\n");

        mod.funcBuf.putStr(".proc @__d_module_init () : void, cc \"internal\"\nentry:\n");
        if (f.entryBuf.len > 0)
            mod.funcBuf.putBytes(f.entryBuf.data, f.entryBuf.len);
        if (f.bodyBuf.len > 0)
            mod.funcBuf.putBytes(f.bodyBuf.data, f.bodyBuf.len);
        mod.funcBuf.putStr(".endproc\n\n");

        // Emit @__d_module_fini running `static ~this()` / `shared static ~this()` in reverse order
        mod.markDefined("__d_module_fini");
        mod.funcBuf.putStr(".proc @__d_module_fini () : void, cc \"internal\"\nentry:\n");
        for (size_t i = modDtorsLen; i > 0; i--)
        {
            char* dm = mangleFunc(modDtors[i - 1]);
            mod.funcBuf.putStr("    call ");
            mod.funcBuf.putPirSym(dm);
            mod.funcBuf.putStr("()\n");
            free(dm);
        }
        mod.funcBuf.putStr("    ret\n.endproc\n\n");
    }

    void emitMainWrapper()
    {
        if (hasCMain || dMainFunc is null)
            return;
        mod.markDefined("main");
        auto tf = dMainFunc.type ? dMainFunc.type.isTypeFunction() : null;
        bool takesArgs = (tf !is null && tf.parameterList.length >= 1);
        bool returnsInt = (tf !is null && tf.next !is null && !isVoidType(tf.next));

        mod.funcBuf.putStr(".proc export @main (%argc: i32 signext, %argv: ptr) : i32, cc \"c\", signext\nentry:\n");
        mod.funcBuf.putStr("    call @__d_module_init()\n");
        if (takesArgs)
        {
            // Build `string[] args` slice of length argc
            ensureRt("_d_allocmemory", ".proc extern @_d_allocmemory (%sz: i64) : ptr, cc \"c\"");
            ensureRt("strlen", ".proc extern @strlen (%s: ptr) : i64, cc \"c\"");
            mod.funcBuf.putStr("    %args_slot = alloca array(16, i8), align 8\n");
            mod.funcBuf.putStr("    %idx_slot = alloca i64, align 8\n");
            mod.funcBuf.putStr("    %argc64 = sext.i64 %argc\n");
            mod.funcBuf.putStr("    %bytes = mul.i64 %argc64, 16\n");
            mod.funcBuf.putStr("    %arr = call @_d_allocmemory(%bytes)\n");
            mod.funcBuf.putStr("    store.i64 0, %idx_slot, align 8\n");
            mod.funcBuf.putStr("    jmp loop\n");
            mod.funcBuf.putStr("loop:\n");
            mod.funcBuf.putStr("    %i = load.i64 %idx_slot, align 8\n");
            mod.funcBuf.putStr("    %cond = cmp_lt_s.i64 %i, %argc64\n");
            mod.funcBuf.putStr("    br %cond, body, done\n");
            mod.funcBuf.putStr("body:\n");
            mod.funcBuf.putStr("    %off8 = mul.i64 %i, 8\n");
            mod.funcBuf.putStr("    %ap = ptr_add.i64 %argv, %off8\n");
            mod.funcBuf.putStr("    %s = load.ptr %ap, align 8\n");
            mod.funcBuf.putStr("    %slen = call @strlen(%s)\n");
            mod.funcBuf.putStr("    %off16 = mul.i64 %i, 16\n");
            mod.funcBuf.putStr("    %dst = ptr_add.i64 %arr, %off16\n");
            mod.funcBuf.putStr("    store.i64 %slen, %dst, align 8\n");
            mod.funcBuf.putStr("    %dstp = ptr_add.i64 %dst, 8\n");
            mod.funcBuf.putStr("    store.ptr %s, %dstp, align 8\n");
            mod.funcBuf.putStr("    %ni = add.i64 %i, 1\n");
            mod.funcBuf.putStr("    store.i64 %ni, %idx_slot, align 8\n");
            mod.funcBuf.putStr("    jmp loop\n");
            mod.funcBuf.putStr("done:\n");
            mod.funcBuf.putStr("    store.i64 %argc64, %args_slot, align 8\n");
            mod.funcBuf.putStr("    %asp = ptr_add.i64 %args_slot, 8\n");
            mod.funcBuf.putStr("    store.ptr %arr, %asp, align 8\n");
            if (returnsInt)
            {
                mod.funcBuf.putStr("    %rc = call @_Dmain(%args_slot)\n");
                mod.funcBuf.putStr("    call @__d_module_fini()\n");
                mod.funcBuf.putStr("    ret %rc\n");
            }
            else
            {
                mod.funcBuf.putStr("    call @_Dmain(%args_slot)\n");
                mod.funcBuf.putStr("    call @__d_module_fini()\n");
                mod.funcBuf.putStr("    ret 0\n");
            }
        }
        else
        {
            if (returnsInt)
            {
                mod.funcBuf.putStr("    %rc = call @_Dmain()\n");
                mod.funcBuf.putStr("    call @__d_module_fini()\n");
                mod.funcBuf.putStr("    ret %rc\n");
            }
            else
            {
                mod.funcBuf.putStr("    call @_Dmain()\n");
                mod.funcBuf.putStr("    call @__d_module_fini()\n");
                mod.funcBuf.putStr("    ret 0\n");
            }
        }
        mod.funcBuf.putStr(".endproc\n\n");
    }

    // ---------------------------------------------------------------------
    // Main Entry Point for Codegen
    // ---------------------------------------------------------------------

    bool generate(Module* mods, size_t nMods)
    {
        // Pass 1: collect all top-level declarations across compiled modules
        for (size_t i = 0; i < nMods; i++)
        {
            collectModule(mods[i]);
        }

        // Pass 2: drain worklists (emitting functions/classes/globals can transitively enqueue more!)
        size_t fi = 0;
        size_t ci = 0;
        size_t gi = 0;
        size_t ei = 0;
        while (fi < funcQueueLen || ci < classQueueLen || gi < globalQueueLen || ei < structEqQueueLen)
        {
            while (ci < classQueueLen)
            {
                emitClassMetadata(classQueue[ci]);
                ci += 1;
            }
            while (gi < globalQueueLen)
            {
                emitGlobalVar(globalQueue[gi]);
                gi += 1;
            }
            while (fi < funcQueueLen)
            {
                emitFunc(funcQueue[fi]);
                fi += 1;
                if (hadError)
                    return false;
            }
            while (ei < structEqQueueLen)
            {
                emitStructEqHelper(structEqQueue[ei]);
                ei += 1;
            }
        }

        // Emit module initialization & C `main` wrapper
        emitModuleInit();
        emitMainWrapper();

        // Drain any newly enqueued classes/globals/functions/helpers from module init
        while (ci < classQueueLen || gi < globalQueueLen || fi < funcQueueLen || ei < structEqQueueLen)
        {
            while (ci < classQueueLen)
            {
                emitClassMetadata(classQueue[ci]);
                ci += 1;
            }
            while (gi < globalQueueLen)
            {
                emitGlobalVar(globalQueue[gi]);
                gi += 1;
            }
            while (fi < funcQueueLen)
            {
                emitFunc(funcQueue[fi]);
                fi += 1;
                if (hadError)
                    return false;
            }
            while (ei < structEqQueueLen)
            {
                emitStructEqHelper(structEqQueue[ei]);
                ei += 1;
            }
        }

        return !hadError;
    }
}
