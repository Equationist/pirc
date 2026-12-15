module t12_exceptions_scope;

// Test 12: Exceptions, try/catch/finally/throw, custom Exception hierarchy, scope(exit/failure/success)
import core.stdc.stdio : printf;

class AppException : Exception {
    int code;
    this(string msg, int c) {
        super(msg);
        code = c;
    }
}

int g_trace = 0;

void testScope(bool shouldThrow) {
    scope(exit)    g_trace = g_trace * 10 + 1;
    scope(success) g_trace = g_trace * 10 + 2;
    scope(failure) g_trace = g_trace * 10 + 3;
    if (shouldThrow)
        throw new AppException("boom", 42);
}

int main() {
    g_trace = 0;
    testScope(false);
    int okTrace = g_trace;

    g_trace = 0;
    int caughtCode = 0;
    int finRan = 0;
    try {
        testScope(true);
    } catch (AppException e) {
        caughtCode = e.code;
    } catch (Exception e) {
        caughtCode = -1;
    } finally {
        finRan = 1;
    }

    int baseCaught = 0;
    try {
        throw new AppException("sub", 77);
    } catch (Exception e) {
        auto ae = cast(AppException)e;
        baseCaught = ae ? ae.code : -1;
    }

    printf("ok=%d fail=%d code=%d fin=%d base=%d\n",
           okTrace, g_trace, caughtCode, finRan, baseCaught);
    return 0;
}
