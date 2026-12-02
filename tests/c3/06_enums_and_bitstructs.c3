module test06;

extern fn int printf(char* fmt, ...);

enum Color : int (char* name, int rgb)
{
	RED   { "red",   0xFF0000 },
	GREEN { "green", 0x00FF00 },
	BLUE  { "blue",  0x0000FF },
}

bitstruct Flags : uint
{
	bool active  : 0;
	uint mode    : 1..3;
	int delta    : 4..11;
	uint payload : 16..31;
}

bitstruct Packet : char[4] @bigendian
{
	uint version : 0..3;
	uint kind    : 4..11;
	uint port    : 16..31;
}

fn int main()
{
	Color c = Color.GREEN;
	Flags fl = { .active = true, .mode = 5, .delta = -42, .payload = 0xBEEF };
	fl.mode = 6;

	Packet pkt;
	pkt.version = 4;
	pkt.kind = 0xAB;
	pkt.port = 8080;

	printf("enum: %d %s %x %s\n", (int)c, c.name, c.rgb, Color.BLUE.name);
	printf("flags: %d %u %d %x\n", fl.active ? 1 : 0, fl.mode, fl.delta, fl.payload);
	printf("pkt: %u %x %u\n", pkt.version, pkt.kind, pkt.port);
	return 0;
}
