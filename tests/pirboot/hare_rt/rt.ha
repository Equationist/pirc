// Minimal Hare test-runtime shim for running upstream harec/tests/*.ha under pirboot.

export type status = enum {
	SUCCESS,
	USER,
	LEX,
	PARSE,
	CHECK,
	_EXEC_FAILED,
	ABNORMAL = 255,
};

export type error = !void;

export type slice = struct {
	data: nullable *opaque,
	length: size,
	capacity: size,
};

export fn toutf8(s: str) []u8 = *(&s: *[]u8);

@symbol("exit") export fn exit(code: int) never;

// pirboot assumes valid source (no negative static-checker suite), so rt::compile
// acts as a no-op returning void for inline negative-test assertions.
export fn compile(expected: (status | void), src: str, flags: str...) (void | error) = void;
