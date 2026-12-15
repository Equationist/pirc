.target "x86_64-unknown-linux-gnu"

.type @Header, packed
    .field i8
    .field i32
    .field i16
.endtype
.type @Payload, union
    .field i64
    .field f64
.endtype
.type @Packet, struct
    .field @Header
    .field @Payload
    .field array(16, i8)
.endtype

.proc export @packet_touch (%p: ptr noalias, %idx: i64, %mmio: ptr) : i64
entry:
    %tmp = alloca @Packet, align 8
    memcpy %tmp, %p, 32, align 8
    %pay_ptr = field_ptr @Packet, %tmp, 1
    %u64_ptr = field_ptr @Payload, %pay_ptr, 0
    %v = load.i64 %u64_ptr, align 8
    %arr_ptr = field_ptr @Packet, %tmp, 2
    %elem = elem_ptr array(16, i8), %arr_ptr, %idx
    store.i8 90, %elem, align 1
    memset %arr_ptr, 0, 16, align 1
    memmove %p, %tmp, 32, align 8
    %hw = load.i32 %mmio, align 4 [volatile]
    store.i32 %hw, %mmio, align 4 [volatile]
    ret %v
.endproc
