module test17;

extern fn int printf(char* fmt, ...);

bitstruct WideLE : char[16]
{
	uint tag     : 0..3;
	uint128 body : 4..103;
	uint tail    : 104..127;
}

bitstruct WideBE : char[16] @bigendian
{
	uint hdr     : 0..7;
	uint128 val  : 8..103;
	uint ftr     : 104..127;
}

bitstruct WideU128 : uint128
{
	ulong lo_part : 0..59;
	uint128 hi_part : 60..127;
}

// 100-bit value with non-zero bits across the 64-bit boundary:
// hi = 0x123456789 (33 bits), lo = 0xFEDCBA9876543210
WideLE g_le = {
	.tag = 0xA,
	.body = ((uint128)0x123456789uL << 64) | (uint128)0xFEDCBA9876543210uL,
	.tail = 0x55AA33,
};

// 96-bit big-endian value with non-zero bits across the 64-bit boundary:
// hi = 0x89ABCDEF (32 bits), lo = 0x0123456789ABCDEF
WideBE g_be = {
	.hdr = 0x7E,
	.val = ((uint128)0x89ABCDEFuL << 64) | (uint128)0x0123456789ABCDEFuL,
	.ftr = 0xCAFE01,
};

WideU128 g_u128_fields = {
	.lo_part = 0x0ABCDE0123456789uL,
	.hi_part = ((uint128)0xFuL << 64) | (uint128)0x1122334455667788uL,
};

WideU128 g_u128_raw = (WideU128)(((uint128)0xDEADBEEFCAFEBABEuL << 64) | (uint128)0x0102030405060708uL);

fn int main()
{
	ulong le_lo = (ulong)g_le.body;
	ulong le_hi = (ulong)(g_le.body >> 64);
	printf("le: %x %llx %llx %x\n", g_le.tag, le_hi, le_lo, g_le.tail);

	ulong be_lo = (ulong)g_be.val;
	ulong be_hi = (ulong)(g_be.val >> 64);
	printf("be: %x %llx %llx %x\n", g_be.hdr, be_hi, be_lo, g_be.ftr);

	ulong f_hi_lo = (ulong)g_u128_fields.hi_part;
	ulong f_hi_hi = (ulong)(g_u128_fields.hi_part >> 64);
	printf("u128f: %llx %llx %llx\n", g_u128_fields.lo_part, f_hi_hi, f_hi_lo);

	uint128 raw_v = (uint128)g_u128_raw;
	printf("u128r: %llx %llx\n", (ulong)(raw_v >> 64), (ulong)raw_v);
	return 0;
}
