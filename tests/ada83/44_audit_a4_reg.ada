-- Regression test for Track Fix_A4_ada (Ada 83 frontend audit fixes):
--  1. Float range-check elision must NOT elide explicit constrained float subtypes
--     (including 4-ULP-narrow f64 bounds, inherited subtypes/derived types, and Inf/NaN).

with TEXT_IO; use TEXT_IO;

procedure TEST_AUDIT_A4_REG is
   FAILURES : NATURAL := 0;

   subtype NARROW_F64 is LONG_FLOAT range -1.797693134862315E+308 .. 1.797693134862315E+308;
   subtype NARROW_SUB is NARROW_F64;
   type NARROW_DER is new NARROW_F64;

   subtype FINITE_F32 is FLOAT range FLOAT'FIRST .. FLOAT'LAST;
   subtype FINITE_F32_SUB is FINITE_F32;

   LF_MAX : LONG_FLOAT;
   ZERO_F : FLOAT;
   ONE_F  : FLOAT;
   CAUGHT : BOOLEAN;

   procedure CHECK (COND : BOOLEAN; NAME : STRING) is
   begin
      if not COND then
         PUT_LINE ("FAIL: " & NAME);
         FAILURES := FAILURES + 1;
      end if;
   end CHECK;

   function ID_LF (X : LONG_FLOAT) return LONG_FLOAT is
   begin
      return X;
   end ID_LF;

   function ID_F (X : FLOAT) return FLOAT is
   begin
      return X;
   end ID_F;
begin
   LF_MAX := ID_LF (LONG_FLOAT'LAST);
   ZERO_F := ID_F (0.0);
   ONE_F  := ID_F (1.0);
   -- 1. Narrow_F64 (4 ULPs below Long_Float'Last)
   CAUGHT := FALSE;
   begin
      declare
         X : NARROW_F64 := LF_MAX;
      begin
         if X = 0.0 then null; end if;
      end;
   exception
      when CONSTRAINT_ERROR => CAUGHT := TRUE;
   end;
   CHECK (CAUGHT, "Ada83_Narrow_F64_4ULP");

   -- 2. Inherited subtype of Narrow_F64
   CAUGHT := FALSE;
   begin
      declare
         X : NARROW_SUB := LF_MAX;
      begin
         if X = 0.0 then null; end if;
      end;
   exception
      when CONSTRAINT_ERROR => CAUGHT := TRUE;
   end;
   CHECK (CAUGHT, "Ada83_Narrow_Sub_4ULP");

   -- 3. Derived type from Narrow_F64
   CAUGHT := FALSE;
   begin
      declare
         X : NARROW_DER := NARROW_DER (LF_MAX);
      begin
         if X = 0.0 then null; end if;
      end;
   exception
      when CONSTRAINT_ERROR => CAUGHT := TRUE;
   end;
   CHECK (CAUGHT, "Ada83_Narrow_Der_4ULP");

   -- 4. Explicit Finite_F32 rejects +Inf
   CAUGHT := FALSE;
   begin
      declare
         INF_V : constant FLOAT := ONE_F / ZERO_F;
         X     : FINITE_F32 := INF_V;
      begin
         if X = 0.0 then null; end if;
      end;
   exception
      when CONSTRAINT_ERROR => CAUGHT := TRUE;
   end;
   CHECK (CAUGHT, "Ada83_Finite_F32_Inf");

   -- 5. Inherited subtype Finite_F32_Sub rejects NaN
   CAUGHT := FALSE;
   begin
      declare
         NAN_V : constant FLOAT := ZERO_F / ZERO_F;
         X     : FINITE_F32_SUB := NAN_V;
      begin
         if X = 0.0 then null; end if;
      end;
   exception
      when CONSTRAINT_ERROR => CAUGHT := TRUE;
   end;
   CHECK (CAUGHT, "Ada83_Finite_F32_Sub_NaN");

   -- 6. Unconstrained Float / Long_Float still works cleanly
   declare
      U1 : FLOAT := ID_F (1.5) + ID_F (2.5);
      U2 : LONG_FLOAT := ID_LF (1.0E+300) + ID_LF (2.0E+300);
   begin
      CHECK (U1 = 4.0 and then U2 > 2.9E+300, "Ada83_Unconstrained_Float_OK");
   end;

   if FAILURES = 0 then
      PUT_LINE ("PASS: 44_audit_a4_reg");
   else
      PUT_LINE ("FAILURES:" & NATURAL'IMAGE (FAILURES));
   end if;
end TEST_AUDIT_A4_REG;
