MODULE Test06;
  FROM InOut IMPORT WriteString, WriteInt, WriteLn;
  FROM Storage IMPORT ALLOCATE, DEALLOCATE;
  FROM SYSTEM IMPORT ADDRESS, ADR, VAL, TSIZE, ASH, LSH, MSK;

  TYPE
    NodePtr = POINTER TO Node;
    Node = RECORD
             val: INTEGER;
             next: NodePtr;
           END;

  VAR
    head, cur, prev, nxt: NodePtr;
    i, sum: INTEGER;
    p: ADDRESS;
BEGIN
  head := NIL;
  FOR i := 1 TO 5 DO
    ALLOCATE(cur, TSIZE(Node));
    cur^.val := i * 10;
    cur^.next := head;
    head := cur;
  END;

  (* Reverse linked list *)
  prev := NIL;
  cur := head;
  WHILE cur # NIL DO
    nxt := cur^.next;
    cur^.next := prev;
    prev := cur;
    cur := nxt;
  END;
  head := prev;

  sum := 0;
  cur := head;
  WriteString("list=");
  WHILE cur # NIL DO
    WriteInt(cur^.val, 0);
    sum := sum + cur^.val;
    nxt := cur^.next;
    IF nxt # NIL THEN WriteString(",") END;
    DEALLOCATE(cur, TSIZE(Node));
    cur := nxt;
  END;
  WriteString(" sum="); WriteInt(sum, 0); WriteLn;

  i := 5;
  p := ADR(i);
  IF p # NIL THEN WriteString("adr=ok ") END;
  WriteString("ash="); WriteInt(ASH(3, 4), 0);
  WriteString(" lsh="); WriteInt(LSH(64, -3), 0);
  WriteString(" msk="); WriteInt(MSK(255, 4), 0); WriteLn;
END Test06.
