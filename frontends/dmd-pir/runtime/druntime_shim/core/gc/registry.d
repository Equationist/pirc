module core.gc.registry;

import core.gc.gcinterface : GC;

alias GCFactory = GC function();

void registerGCFactory(string name, GCFactory factory) nothrow @nogc {}
