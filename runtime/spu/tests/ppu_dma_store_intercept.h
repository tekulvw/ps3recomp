/* Test-only: pause the real versioned copy after one atomic word publication. */
#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <string.h>
void fixture_after_store(void*,size_t);
#define __atomic_store_n(p,v,o) do { __auto_type _p=(p); __auto_type _v=(v); \
    __atomic_store_n(_p,_v,(o));fixture_after_store((void*)_p,sizeof(*_p)); } while(0)
