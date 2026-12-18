module main_mod;

import core.stdc.stdio : printf;
import dep;

__gshared int mainCtorCount = 0;

static this()
{
    mainCtorCount += 1;
    printf("ctor:main:%d:dep=%d\n", mainCtorCount, depCtorCount);
}

static ~this()
{
    printf("dtor:main\n");
}

int main()
{
    printf("run:dep=%d:main=%d\n", depCtorCount, mainCtorCount);
    return 0;
}
