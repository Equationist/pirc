MODULE Main15;
  IMPORT X := SepA, SepB, SepC, SepNoPollute,
         ModNameThirtyCharactersLong123, Out;

  VAR
    s: ARRAY 16 OF CHAR;
    t: X.T1;
    u: SepB.U;
    c: SepC.T3;
    box: SepB.Box2;
    r30: ModNameThirtyCharactersLong123.Rec;

BEGIN
  (* 1. Exported string CONST: assign, compare, print *)
  s := X.Msg;
  ASSERT(X.Msg = "hello");
  ASSERT(s = X.Msg);
  Out.String("msg="); Out.String(X.Msg); Out.Ln;

  (* 2. Module aliasing IMPORT X := SepA, SepB: t := u.t *)
  SepB.MakeU(19, u);
  t := u.t;
  ASSERT(t.x = 19);
  Out.String("alias="); Out.Int(t.x, 0); Out.Ln;

  (* 3. Hidden transitive re-import does not pollute topScope *)
  ASSERT(SepNoPollute.Run() = 77);
  Out.String("nopollute=ok"); Out.Ln;

  (* 4. Re-exported type alias across 4 modules: SepA -> SepB -> SepC -> Main15 *)
  c := t;
  SepC.Bump(c);
  t := c;
  ASSERT(t.x = 20);
  Out.String("chain4="); Out.Int(t.x, 0); Out.Ln;

  (* 5. Re-exported opaque/anonymous pointer-to-record preserves origin TD *)
  NEW(box.h); box.h.id := 5; box.h.tag := 6;
  NEW(box.oh); box.oh.id := 7;
  ASSERT(box.h^ IS X.Base);
  ASSERT(box.oh^ IS X.Base);
  ASSERT(SepB.CheckBox(box));
  Out.String("anon_td=ok"); Out.Ln;

  (* 6. Anonymous VAR p*, q*: POINTER TO RECORD ... END *)
  ASSERT((X.p = X.q) & (X.p.k = 55) & (X.q.k = 55));
  X.p.k := 55;
  Out.String("anon_var="); Out.Int(X.q.k, 0); Out.Ln;

  (* 7. 30-char module name .smb round-trip *)
  r30.v := ModNameThirtyCharactersLong123.Tag;
  ASSERT(ModNameThirtyCharactersLong123.Add(r30, 12) = 42);
  Out.String("mod30="); Out.Int(r30.v, 0); Out.Ln
END Main15.
