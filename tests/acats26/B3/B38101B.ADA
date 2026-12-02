-- B38101B.ADA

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
-- CHECK THAT IF AN INCOMPLETE TYPE DECLARATION APPEARS IN THE
-- DECLARATIVE PART OF A TASK BODY, THE CORRESPONDING COMPLETE
-- DECLARATION MUST APPEAR IN THE SAME DECLARATION PART, EXCLUDING
-- ANY NESTED DECLARATIVE PARTS OR PACKAGE SPECIFICATIONS.
 
-- ASL 7/17/81
-- SPS 10/26/82

PROCEDURE B38101B IS
 
     TASK TSK;
 
     TASK BODY TSK IS
          TYPE T;
          TYPE U;
          PACKAGE PACK IS
               TYPE T IS (X);
          END PACK;
          PROCEDURE PROC IS                   -- ERROR: T,U INCOMPLETE.
               TYPE U IS (X);
          BEGIN
               NULL;
          END PROC;
     BEGIN
          NULL;
     END TSK;
 
BEGIN
     NULL;
END B38101B;
