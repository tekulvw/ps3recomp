/* Header-only C++ client, including the thread-creation failure path. */
#include <cassert>
#include <cstdio>
#ifdef _WIN32
#include <windows.h>
#ifdef TEST_NO_WRITER
#define CreateThread(...) NULL
#endif
#else
#include <pthread.h>
#ifdef TEST_NO_WRITER
#define pthread_create(...) 1
#endif
#endif
#include "ps3emu/ps3_ftrace.h"

int main()
{
    assert(PS3_FT_ON());
    auto& s = g_ps3_ft;
    ps3_ft_name(1, "worker");
    ps3_ft_lane_name(0, "lane");
    ps3_ft_usleep(1, 2, s.end - 2, s.end - 1);
    ps3_ft_usleep(1, 2, s.end - 1, s.end + 1);
    assert(!PS3_FT_ON());
    ps3_ft_span(PS3_FT_DRAIN, 0, 0, 0, s.end + 2, s.end + 3);
#ifdef TEST_NO_WRITER
    assert(!fopen(s.path, "r"));
#endif
}
