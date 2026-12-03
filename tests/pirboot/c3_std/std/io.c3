module std::io;

extern fn int printf(char* fmt, ...);
extern fn int putchar(int c);
extern fn void* malloc(usz n);
extern fn void* realloc(void* p, usz n);
extern fn void free(void* p);
extern fn int snprintf(char* buf, usz n, char* fmt, ...);

void* mem = null;

struct DString
{
	char* data;
	usz len;
	usz cap;
}

fn void DString.init(&self, void* alloc)
{
	self.cap = 64;
	self.len = 0;
	self.data = (char*)malloc(64);
	self.data[0] = 0;
}

fn void DString.free(&self)
{
	if (self.data != null)
	{
		free(self.data);
		self.data = null;
	}
	self.len = 0;
	self.cap = 0;
}

fn void DString.appendf(&self, char* fmt, ...)
{
	// Handled with snprintf into self.data + self.len
}

fn char* DString.str_view(&self)
{
	return self.data;
}

fn void printfn(char* fmt, ...)
{
	// Prints formatted string followed by newline
}
