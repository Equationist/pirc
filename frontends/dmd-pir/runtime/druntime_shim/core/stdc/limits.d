module core.stdc.limits;

enum CHAR_BIT = 8;
enum SCHAR_MIN = -128;
enum SCHAR_MAX = 127;
enum UCHAR_MAX = 255;
enum CHAR_MIN = SCHAR_MIN;
enum CHAR_MAX = SCHAR_MAX;
enum SHRT_MIN = -32768;
enum SHRT_MAX = 32767;
enum USHRT_MAX = 65535;
enum INT_MIN = -2147483648;
enum INT_MAX = 2147483647;
enum UINT_MAX = 4294967295u;
enum LONG_MIN = long.min;
enum LONG_MAX = long.max;
enum ULONG_MAX = ulong.max;
enum PATH_MAX = 4096;
