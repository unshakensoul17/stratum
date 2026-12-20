#include <linux/limits.h>
#undef SIZE_MAX
#define SIZE_MAX (~0UL)
#undef INT_MAX
#define INT_MAX 0x7FFFFFFF
#ifndef CHAR_BIT
#define CHAR_BIT 8
#endif
