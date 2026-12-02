-- ISO/IEC 8652:1995 A.3.3 (essential subset + all ASCII control/graphic names)
package Ada.Characters.Latin_1 is
   pragma Pure (Ada.Characters.Latin_1);

   NUL : constant Character := Character'Val (0);
   SOH : constant Character := Character'Val (1);
   STX : constant Character := Character'Val (2);
   ETX : constant Character := Character'Val (3);
   EOT : constant Character := Character'Val (4);
   ENQ : constant Character := Character'Val (5);
   ACK : constant Character := Character'Val (6);
   BEL : constant Character := Character'Val (7);
   BS  : constant Character := Character'Val (8);
   HT  : constant Character := Character'Val (9);
   LF  : constant Character := Character'Val (10);
   VT  : constant Character := Character'Val (11);
   FF  : constant Character := Character'Val (12);
   CR  : constant Character := Character'Val (13);
   SO  : constant Character := Character'Val (14);
   SI  : constant Character := Character'Val (15);
   ESC : constant Character := Character'Val (27);
   Space : constant Character := ' ';
   DEL : constant Character := Character'Val (127);
   NBSP : constant Character := Character'Val (160);
end Ada.Characters.Latin_1;
