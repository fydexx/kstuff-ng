#include <string.h>
#include "utils.h"
#include "syscall_fixes.h"

extern char mprotect_fix_start[];
extern char mprotect_fix_end[];

static uint64_t dbgregs_for_syscall_fix[6] = {
    (uint64_t)mprotect_fix_start, (uint64_t)aslr_fix_start, 0, 0,
    0, 0x405,
};

/* application_on_exec_switched_vmspace copies appinfo bit 0x100 to vm_map
 * bit 0x4. Wire /app0/eboot.bin and /app0/eboot2.bin before removing execve hooks. */
static void fix_app_wire_flag(uint64_t* regs)
{
    /* 13.60 offsets from application_on_exec_switched_vmspace and _exec_self_imgact. */
    const uint64_t proc_appinfo_offset = 0x578;
    const uint64_t wire_flag_offset = 0x140;

    uint64_t td, proc, imgp, imgp_proc, path_ptr, appinfo;
    uint16_t flags;
    char path[sizeof("/app0/eboot.bin")];
    imgp = regs[RBX];

    if(!imgp)
        return;
    if(copy_current_thread_from_pcpu_cached(&td) || !td
    || copy_u64_from_kernel(&proc, td + td_proc) || !proc
    || copy_u64_from_kernel(&imgp_proc, imgp) || imgp_proc != proc
    || copy_u64_from_kernel(&path_ptr, imgp + 0x78) || !path_ptr
    || copy_from_kernel(path, path_ptr, sizeof(path)))
        return;

    if(memcmp(path, "/app0/eboot.bin", sizeof(path)))
    {
        char terminator;
        /* The longer name needs one more byte; do not read past the shorter
         * name's terminator, which can be at the end of a mapped page. */
        if(memcmp(path, "/app0/eboot2.bin", sizeof(path))
        || copy_from_kernel(&terminator, path_ptr + sizeof(path), 1)
        || terminator)
            return;
    }

    if(copy_u64_from_kernel(&appinfo, proc + proc_appinfo_offset) || !appinfo
    || copy_u16_from_kernel(&flags, appinfo + wire_flag_offset))
        return;
    if(!(flags & 0x100))
        (void)copy_u16_to_kernel(appinfo + wire_flag_offset, flags | 0x100);
}

void handle_syscall_fix(uint64_t* regs)
{
    start_syscall_with_dbgregs(regs, dbgregs_for_syscall_fix);
}

int try_handle_syscall_fix_trap(uint64_t* regs)
{
    if(regs[RIP] == (uint64_t)mprotect_fix_start)
        regs[RIP] = (uint64_t)mprotect_fix_end;
    else if (regs[RIP] == (uint64_t) aslr_fix_start)
    {
        fix_app_wire_flag(regs);
        regs[RIP] = (uint64_t) aslr_fix_end;
    }
    else
        return 0;
    return 1;
}
