// CHECK: call @pure_read
// CHECK: add.i32
// CHECK: unreachable
target "aarch64-apple-darwin"

extern func @pure_read(%p: ptr) -> i32 cc "c" readonly nounwind
extern func @fatal() -> void cc "c" noreturn

export func @test_attrs(%p: ptr, %flag: i8) -> i32 cc "c" {
.entry:
    %a = load.i32 %p, align 4
    %dead = call @pure_read(%p)
    %b = load.i32 %p, align 4
    %sum = add.i32 %a, %b
    br %flag, .die, .ok
.die:
    call @fatal()
    ret 99
.ok:
    ret %sum
}
