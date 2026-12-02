-- B58002C.ADA

--                             Grant of Unlimited Rights
--
--     Under contracts F33600-87-D-0337, F33600-84-D-0280, MDA903-79-C-0687,
--     F08630-91-C-0015, and DCA100-97-D-0025, the U.S. Government obtained 
--     unlimited rights in the software and documentation contained herein.
--     Unlimited rights are defined in DFAR 252.227-7013(a)(19).  By making 
--     this public release, the Government intends to confer upon all 
--     recipients unlimited rights  equal to those held by the Government.  
--     These rights include rights to use, duplicate, release or disclose the 
--     released technical data and computer software in whole or in part, in 
--     any manner and for any purpose whatsoever, and to have or permit others 
--     to do so.
--
--                                    DISCLAIMER
--
--     ALL MATERIALS OR INFORMATION HEREIN RELEASED, MADE AVAILABLE OR
--     DISCLOSED ARE AS IS.  THE GOVERNMENT MAKES NO EXPRESS OR IMPLIED 
--     WARRANTY AS TO ANY MATTER WHATSOEVER, INCLUDING THE CONDITIONS OF THE
--     SOFTWARE, DOCUMENTATION OR OTHER INFORMATION RELEASED, MADE AVAILABLE 
--     OR DISCLOSED, OR THE OWNERSHIP, MERCHANTABILITY, OR FITNESS FOR A
--     PARTICULAR PURPOSE OF SAID MATERIAL.
--*
-- CHECK THAT A RENTURN STATEMENT IN AN ACCEPT STATEMENT MUST NOT
-- CONTAIN A RETURN EXPRESSION.

-- SPS 3/7/83
-- JBG 8/21/83

PROCEDURE B58002C IS

     TASK T IS
          ENTRY E1 (I : IN OUT INTEGER);
     END T;

     TASK BODY T IS
          I1 : INTEGER := 5;
     BEGIN
          ACCEPT E1 (I : IN OUT INTEGER) DO
               RETURN (I1);      -- ERROR: EXPRESSION IN ACCEPT RETURN.
          END E1;
     END T;

BEGIN
     NULL;
END B58002C;
