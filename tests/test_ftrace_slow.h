/* Force-include only in the test build. Interpose at the actual file open
 * so the same test can run against the former synchronous implementation. */
#include <stdio.h>
FILE* test_trace_open(const char*, const char*);
#define fopen test_trace_open
#include "ps3emu/ps3_ftrace.h"
#undef fopen
