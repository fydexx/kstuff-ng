#include "r0gdb.h"
#include "offsets.h"

struct offset_table offsets;
extern uint64_t kdata_base;

#define KDATA_OFFSET(x) offsets.x = kdata_base + x;
#define ABSOLUTE_OFFSET(x) offsets.x = x;
#define OPTIONAL_KDATA_OFFSET(x) offsets.x = x ? kdata_base + x : 0;
#define DEF(x, y) enum { x = (y) + 0 * sizeof(offsets.x) };

#define START_FW(fw) void set_offsets_ ## fw(void) {
#define END_FW() }

#define UNSUPPORTED_CR0_CHAIN_OFFSETS() \
    DEF(cr0_load, 0) \
    DEF(cr0_clear_store, 0) \
    DEF(cr0_write_ret, 0) \
    DEF(store_rax_rdi, 0)

#include "offsets/13_60.h"

#undef UNSUPPORTED_CR0_CHAIN_OFFSETS

void* dlsym(void*, const char*);

int set_offsets(void)
{
    uint32_t ver = r0gdb_get_fw_version() >> 16;
    switch(ver)
    {
#ifndef NO_BUILTIN_OFFSETS
    case 0x1360: set_offsets_1360(); break;
#endif
    default: return -1;
    }

    /* Reject any table containing an unsupported zero-delta sentinel. */
#undef KDATA_OFFSET
#undef ABSOLUTE_OFFSET
#undef OPTIONAL_KDATA_OFFSET
#define KDATA_OFFSET(x) if(offsets.x == kdata_base) return -1;
#define ABSOLUTE_OFFSET(x) if(!offsets.x) return -1;
#define OPTIONAL_KDATA_OFFSET(x)
#include "offsets/offset_list.txt"
#undef KDATA_OFFSET
#undef ABSOLUTE_OFFSET
#undef OPTIONAL_KDATA_OFFSET

    return 0;
}
