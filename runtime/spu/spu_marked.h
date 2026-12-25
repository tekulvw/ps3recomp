#pragma once
#include <stdint.h>
#if PS3RECOMP_MARKED_STATS
#ifdef __cplusplus
extern "C" {
#endif
void marked_main_begin(uint32_t (*resolve)(void*));
void marked_finish(void);
void marked_hit(uint32_t ea, unsigned size, int store, void* caller);
void marked_spu_use(uint32_t ea, unsigned size);
int marked_read(uint32_t ea, const void* src, void* dst, unsigned size, void* caller);
#ifdef __cplusplus
}
#endif
#define MARKED_STORE(ea,n) marked_hit(ea,n,1,__builtin_return_address(0))
#else
#define MARKED_STORE(ea,n) ((void)0)
#endif
