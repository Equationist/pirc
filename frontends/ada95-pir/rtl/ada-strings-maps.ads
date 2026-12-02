-- ISO/IEC 8652:1995 A.4.2
package Ada.Strings.Maps is
   pragma Preelaborate (Ada.Strings.Maps);

   type Character_Set is private;

   Null_Set : constant Character_Set;

   type Character_Range is record
      Low  : Character;
      High : Character;
   end record;

   type Character_Ranges is array (Positive range <>) of Character_Range;

   function To_Set    (Ranges : in Character_Ranges) return Character_Set;
   function To_Set    (Span   : in Character_Range)  return Character_Set;
   function To_Ranges (Set    : in Character_Set)    return Character_Ranges;

   function "="   (Left, Right : in Character_Set) return Boolean;
   function "not" (Right : in Character_Set)       return Character_Set;
   function "and" (Left, Right : in Character_Set) return Character_Set;
   function "or"  (Left, Right : in Character_Set) return Character_Set;
   function "xor" (Left, Right : in Character_Set) return Character_Set;
   function "-"   (Left, Right : in Character_Set) return Character_Set;

   function Is_In
     (Element : in Character;
      Set     : in Character_Set) return Boolean;

   function Is_Subset
     (Elements : in Character_Set;
      Set      : in Character_Set) return Boolean;

   function "<="
     (Left  : in Character_Set;
      Right : in Character_Set) return Boolean
     renames Is_Subset;

   subtype Character_Sequence is String;

   function To_Set      (Sequence  : in Character_Sequence) return Character_Set;
   function To_Set      (Singleton : in Character)          return Character_Set;
   function To_Sequence (Set       : in Character_Set)      return Character_Sequence;

   type Character_Mapping is private;

   function Value
     (Map     : in Character_Mapping;
      Element : in Character) return Character;

   Identity : constant Character_Mapping;

   function To_Mapping
     (From, To : in Character_Sequence) return Character_Mapping;

   function To_Domain (Map : in Character_Mapping) return Character_Sequence;
   function To_Range  (Map : in Character_Mapping) return Character_Sequence;

   type Character_Mapping_Function is
     access function (From : in Character) return Character;

private
   type Character_Set is array (Character) of Boolean;
   Null_Set : constant Character_Set := (others => False);

   type Character_Mapping is array (Character) of Character;
   Identity : constant Character_Mapping :=
     (Character'Val (0), Character'Val (1), Character'Val (2), Character'Val (3), Character'Val (4), Character'Val (5), Character'Val (6), Character'Val (7),
      Character'Val (8), Character'Val (9), Character'Val (10), Character'Val (11), Character'Val (12), Character'Val (13), Character'Val (14), Character'Val (15),
      Character'Val (16), Character'Val (17), Character'Val (18), Character'Val (19), Character'Val (20), Character'Val (21), Character'Val (22), Character'Val (23),
      Character'Val (24), Character'Val (25), Character'Val (26), Character'Val (27), Character'Val (28), Character'Val (29), Character'Val (30), Character'Val (31),
      Character'Val (32), Character'Val (33), Character'Val (34), Character'Val (35), Character'Val (36), Character'Val (37), Character'Val (38), Character'Val (39),
      Character'Val (40), Character'Val (41), Character'Val (42), Character'Val (43), Character'Val (44), Character'Val (45), Character'Val (46), Character'Val (47),
      Character'Val (48), Character'Val (49), Character'Val (50), Character'Val (51), Character'Val (52), Character'Val (53), Character'Val (54), Character'Val (55),
      Character'Val (56), Character'Val (57), Character'Val (58), Character'Val (59), Character'Val (60), Character'Val (61), Character'Val (62), Character'Val (63),
      Character'Val (64), Character'Val (65), Character'Val (66), Character'Val (67), Character'Val (68), Character'Val (69), Character'Val (70), Character'Val (71),
      Character'Val (72), Character'Val (73), Character'Val (74), Character'Val (75), Character'Val (76), Character'Val (77), Character'Val (78), Character'Val (79),
      Character'Val (80), Character'Val (81), Character'Val (82), Character'Val (83), Character'Val (84), Character'Val (85), Character'Val (86), Character'Val (87),
      Character'Val (88), Character'Val (89), Character'Val (90), Character'Val (91), Character'Val (92), Character'Val (93), Character'Val (94), Character'Val (95),
      Character'Val (96), Character'Val (97), Character'Val (98), Character'Val (99), Character'Val (100), Character'Val (101), Character'Val (102), Character'Val (103),
      Character'Val (104), Character'Val (105), Character'Val (106), Character'Val (107), Character'Val (108), Character'Val (109), Character'Val (110), Character'Val (111),
      Character'Val (112), Character'Val (113), Character'Val (114), Character'Val (115), Character'Val (116), Character'Val (117), Character'Val (118), Character'Val (119),
      Character'Val (120), Character'Val (121), Character'Val (122), Character'Val (123), Character'Val (124), Character'Val (125), Character'Val (126), Character'Val (127),
      Character'Val (128), Character'Val (129), Character'Val (130), Character'Val (131), Character'Val (132), Character'Val (133), Character'Val (134), Character'Val (135),
      Character'Val (136), Character'Val (137), Character'Val (138), Character'Val (139), Character'Val (140), Character'Val (141), Character'Val (142), Character'Val (143),
      Character'Val (144), Character'Val (145), Character'Val (146), Character'Val (147), Character'Val (148), Character'Val (149), Character'Val (150), Character'Val (151),
      Character'Val (152), Character'Val (153), Character'Val (154), Character'Val (155), Character'Val (156), Character'Val (157), Character'Val (158), Character'Val (159),
      Character'Val (160), Character'Val (161), Character'Val (162), Character'Val (163), Character'Val (164), Character'Val (165), Character'Val (166), Character'Val (167),
      Character'Val (168), Character'Val (169), Character'Val (170), Character'Val (171), Character'Val (172), Character'Val (173), Character'Val (174), Character'Val (175),
      Character'Val (176), Character'Val (177), Character'Val (178), Character'Val (179), Character'Val (180), Character'Val (181), Character'Val (182), Character'Val (183),
      Character'Val (184), Character'Val (185), Character'Val (186), Character'Val (187), Character'Val (188), Character'Val (189), Character'Val (190), Character'Val (191),
      Character'Val (192), Character'Val (193), Character'Val (194), Character'Val (195), Character'Val (196), Character'Val (197), Character'Val (198), Character'Val (199),
      Character'Val (200), Character'Val (201), Character'Val (202), Character'Val (203), Character'Val (204), Character'Val (205), Character'Val (206), Character'Val (207),
      Character'Val (208), Character'Val (209), Character'Val (210), Character'Val (211), Character'Val (212), Character'Val (213), Character'Val (214), Character'Val (215),
      Character'Val (216), Character'Val (217), Character'Val (218), Character'Val (219), Character'Val (220), Character'Val (221), Character'Val (222), Character'Val (223),
      Character'Val (224), Character'Val (225), Character'Val (226), Character'Val (227), Character'Val (228), Character'Val (229), Character'Val (230), Character'Val (231),
      Character'Val (232), Character'Val (233), Character'Val (234), Character'Val (235), Character'Val (236), Character'Val (237), Character'Val (238), Character'Val (239),
      Character'Val (240), Character'Val (241), Character'Val (242), Character'Val (243), Character'Val (244), Character'Val (245), Character'Val (246), Character'Val (247),
      Character'Val (248), Character'Val (249), Character'Val (250), Character'Val (251), Character'Val (252), Character'Val (253), Character'Val (254), Character'Val (255));
end Ada.Strings.Maps;
