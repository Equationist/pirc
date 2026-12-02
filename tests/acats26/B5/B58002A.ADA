-- B58002A.ADA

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
-- CHECK THAT A RETURN STATEMENT IN A FUNCTION MUST HAVE AN EXPRESSION
--   AND THAT A RETURN STMT IN A PROCEDURE MUST NOT HAVE AN EXPRESSION.

-- DCB 2/11/80
-- JRK 11/3/80
-- SPS 11/3/82

PROCEDURE B58002A IS

     I2, I3 : INTEGER;

     FUNCTION FNC1 RETURN INTEGER IS

          I1 : INTEGER;

          PROCEDURE PRC1 (I1 : OUT INTEGER) IS
          BEGIN
               I1 := 5;
               RETURN (I1 + 4);  -- ERROR: EXPRESSION IN PROC RETURN.
          END PRC1;

     BEGIN
          I1 := 5;
          PRC1(I3);
          RETURN;                -- ERROR: MISSING EXPRESSION.
     END FNC1;

BEGIN
     I2 := FNC1;
END B58002A;
