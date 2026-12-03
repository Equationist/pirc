module std::collections::list <Type>;

extern fn void* malloc(usz n);
extern fn void* realloc(void* p, usz n);
extern fn void free(void* p);

struct List
{
	usz size;
	usz capacity;
	Type* entries;
}

fn void List.init(&self, void* alloc)
{
	self.size = 0;
	self.capacity = 8;
	self.entries = (Type*)malloc(8 * Type::size);
}

fn void List.free(&self)
{
	if (self.entries != null)
	{
		free(self.entries);
		self.entries = null;
	}
	self.size = 0;
	self.capacity = 0;
}

fn void List.push(&self, Type val)
{
	if (self.size >= self.capacity)
	{
		usz ncap = self.capacity == 0 ? 8 : self.capacity * 2;
		self.entries = (Type*)realloc(self.entries, ncap * Type::size);
		self.capacity = ncap;
	}
	self.entries[self.size] = val;
	self.size++;
}

fn usz List.len(&self)
{
	return self.size;
}
