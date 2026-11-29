/* Missing-API runtime RED; a real implementation overrides these weak symbols. */
#include "../spu_atomic_record.h"
#include <string.h>
__attribute__((weak)) int ps3_spu_atomic_record_configure(uint32_t ea, const uint32_t* ids, uint32_t n)
{ (void)ea; (void)ids; (void)n; return -1; }
__attribute__((weak)) int ps3_spu_atomic_record_snapshot(ps3_spu_atomic_record_snapshot_data* out)
{ if (out) memset(out, 0, sizeof(*out)); return -1; }
