// CHECK-NOT: @pure_read
// CHECK: unreachable
target "aarch64-apple-darwin"

extern func @pure_read(%p: ptr) -> i32 cc "c" readonly nounwind
extern func @fatal() -> void cc "c" noreturn

export func @test_attrs(%p: ptr, %flag: i8) -> i32 cc "c" {
.entry:
    %dead = call @pure_read(%p)
    br %flag, .die, .ok
.die:
    call @fatal()
    ret 99
.ok:
    ret 42
}
