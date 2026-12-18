module dep;

import core.stdc.stdio : printf;

__gshared int depCtorCount = 0;

static this()
{
    depCtorCount += 1;
    printf("ctor:dep:%d\n", depCtorCount);
}

static ~this()
{
    printf("dtor:dep\n");
}
