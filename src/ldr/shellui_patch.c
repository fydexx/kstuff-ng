#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/event.h>
#include <sys/user.h>
#include <ps5/klog.h>
#include <ps5/kernel.h>
#include <ps5/mdbg.h>

#include "utils.h"

enum { PID_LOOKUP_ERROR = -2, PID_NOT_FOUND = -1 };
#define SHELLUI_EVENT_RETRY_CHECKS 5

#define LOG_PUTS(s)   \
    {                 \
        puts(s);      \
        klog_puts(s); \
    }

#define LOG_PRINTF(s, ...)               \
    {                                    \
        fprintf(stdout, s, __VA_ARGS__); \
        klog_printf(s, __VA_ARGS__);     \
    }

#define LOG_PERROR(s)                                         \
    {                                                         \
        fprintf(stderr, "%s:%d:%s: %s\n", __FILE__, __LINE__, \
                s, strerror(errno));                          \
        klog_printf("%s:%d:%s: %s\n", __FILE__, __LINE__,     \
                    s, strerror(errno));                      \
    }

/* ---------- Hook machinery (from old code) ---------- */

#define DECLARE_HOOK(return_type, name, arguments) \
    extern char __start_##name[];                  \
    extern char __stop_##name[];                   \
    __attribute__((used, noinline, section(#name))) static return_type name##_func arguments

#define HOOK_START(name) __start_##name
#define HOOK_SIZE(name) ((size_t)((uintptr_t)__stop_##name - (uintptr_t)__start_##name))

#define SHELLUI_PAGE_SIZE 0x4000ull
#define KEKCALL_REMOTE_SYSCALL 0x500000027ull
#define HOOK_SYSCALL_ADDRESS_PLACEHOLDER 0x4141696941416969ull

static bool if_exists(const char *path) {
    struct stat buffer;
    return stat(path, &buffer) == 0;
}

static bool sceKernelIsTestKit(void) {
    return if_exists("/system/priv/lib/libSceDeci5Ttyp.sprx");
}

static bool sceKernelIsDevKit(void) {
    return if_exists("/system/priv/lib/libSceDeci5Dtracep.sprx");
}

static unsigned long vmspace_pmap(unsigned long vmspace_kaddr) {
    return (kernel_get_fw_version() >> 16) == 0x1360U
        ? vmspace_kaddr + 0x2E8
        : 0;
}

static unsigned long kernel_get_proc_cr3(int pid, unsigned long *optional_out_kernel_dmap_base) {
    unsigned long proc = kernel_get_proc(pid);
    if (proc == 0) {
        return 0;
    }

    unsigned long vmspace = kernel_getlong(proc + KERNEL_OFFSET_PROC_P_VMSPACE);
    if (vmspace == 0) {
        return 0;
    }

    unsigned long pmap = vmspace_pmap(vmspace);
    if (pmap == 0) {
        return 0;
    }
    unsigned long data[2];
    if (kernel_copyout(pmap + 32, data, sizeof(data))) {
        return 0;
    }

    unsigned long pm_pml4 = data[0];
    unsigned long pm_cr3 = data[1];

    if (optional_out_kernel_dmap_base) {
        *optional_out_kernel_dmap_base = pm_pml4 - pm_cr3;
    }
    return pm_cr3;
}

// from ps5-kstuff/main.c
static uint64_t virt2phys(uintptr_t addr, uint64_t *phys_limit, uint64_t dmap, uint64_t pml) {
    pml &= PG_FRAME;

    for (int i = 39; i >= 12; i -= 9) {
        unsigned long index = (addr >> i) & ((1ull << 9) - 1);
        unsigned long entry_offset = index * sizeof(unsigned long);
        pml = kernel_getlong(dmap + pml + entry_offset);

        if (!(pml & X86_PG_V)) {
            return -1;
        }
        if ((pml & X86_PG_PS) || i == 12) {
            pml &= (1ull << 52) - (1ull << i);
            pml |= addr & ((1ull << i) - 1);
            if (phys_limit) {
                *phys_limit = (pml | ((1ull << i) - 1)) + 1;
            }
            return pml;
        }
        pml &= PG_FRAME;
    }

    __builtin_unreachable();
}

static int phys_copyin(uint64_t vaddr, const void *src, uint64_t sz, uint64_t dmap, uint64_t pml) {
    const char *p_src = src;
    uint64_t phys, phys_end;
    while (sz) {
        phys = virt2phys(vaddr, &phys_end, dmap, pml);
        if (phys == (uint64_t)-1)
            return -1;
        size_t chk = phys_end - phys;
        if (sz < chk)
            chk = sz;
        if (kernel_copyin(p_src, dmap + phys, chk))
            return -1;
        vaddr += chk;
        p_src += chk;
        sz -= chk;
    }
    return 0;
}

static uint64_t kstuff_remote_syscall(int pid, int nr,
                                      uint64_t a0, uint64_t a1, uint64_t a2,
                                      uint64_t a3, uint64_t a4, uint64_t a5) {
    uint64_t args[6] = {a0, a1, a2, a3, a4, a5};
    return __syscall(KEKCALL_REMOTE_SYSCALL, pid, nr, args);
}

/* More robust userland_copyin (handles non-writable pages) */
static int userland_copyin(pid_t pid, const void *buf, intptr_t addr, size_t len) {
    struct {
        uint64_t addr;
        int prot_before;
        bool changed;
    } pages[2] = {{0}};

    if (!buf || !len || len > SHELLUI_PAGE_SIZE ||
        (uint64_t)addr + len - 1 < (uint64_t)addr)
        return -1;

    uint64_t first = (uint64_t)addr & ~(SHELLUI_PAGE_SIZE - 1);
    uint64_t last  = ((uint64_t)addr + len - 1) & ~(SHELLUI_PAGE_SIZE - 1);
    size_t count = 1 + (last != first);
    int res = -1;

    for (size_t i = 0; i < count; i++) {
        pages[i].addr = first + i * SHELLUI_PAGE_SIZE;
        pages[i].prot_before = -1;
        for (int retry = 0; retry < 5; retry++) {
            pages[i].prot_before = kernel_get_vmem_protection(
                pid, pages[i].addr, SHELLUI_PAGE_SIZE);
            if (pages[i].prot_before >= 0)
                break;
        }
        if (pages[i].prot_before < 0) {
            LOG_PERROR("userland_copyin: kernel_get_vmem_protection");
            goto restore;
        }
        if (!(pages[i].prot_before & PROT_WRITE)) {
            if (kstuff_remote_syscall(pid, SYS_mprotect, pages[i].addr,
                                       SHELLUI_PAGE_SIZE,
                                       pages[i].prot_before | PROT_WRITE,
                                       0, 0, 0)) {
                LOG_PERROR("userland_copyin: mprotect");
                goto restore;
            }
            pages[i].changed = true;
        }
        if (kstuff_remote_syscall(pid, SYS_mlock, pages[i].addr,
                                   SHELLUI_PAGE_SIZE, 0, 0, 0, 0)) {
            LOG_PERROR("userland_copyin: mlock");
            goto restore;
        }
    }

    unsigned long dmap;
    unsigned long cr3 = kernel_get_proc_cr3(pid, &dmap);
    if (!cr3) {
        LOG_PUTS("userland_copyin: kernel_get_proc_cr3 failed");
    } else if (phys_copyin(addr, buf, len, dmap, cr3)) {
        LOG_PUTS("userland_copyin: phys_copyin failed");
    } else {
        res = 0;
    }

restore:
    for (size_t i = count; i > 0; i--) {
        if (!pages[i - 1].changed)
            continue;
        if (kstuff_remote_syscall(pid, SYS_mprotect, pages[i - 1].addr,
                                   SHELLUI_PAGE_SIZE,
                                   pages[i - 1].prot_before, 0, 0, 0)) {
            LOG_PERROR("userland_copyin: mprotect restore failed");
            res = -1;
        }
    }
    return res;
}

static int replace_function(int pid, uint32_t handle, const char *nid,
                            const void *hook_func, size_t hook_func_size,
                            bool needs_syscall) {
    static const uint8_t getpid_syscall_stub[] = {
        0x48, 0xc7, 0xc0, 0x14, 0x00, 0x00, 0x00, // mov rax, 20
        0x49, 0x89, 0xca, 0x0f, 0x05, 0x72, 0x01, 0xc3
    };

    LOG_PRINTF("replace_function: resolving %s pid=%d\n", nid, pid);
    uint64_t function_address = kernel_dynlib_resolve(pid, handle, nid);
    if (function_address < 0x10000 ||
        function_address >= 0x0000800000000000ull) {
        LOG_PRINTF("replace_function: kernel_dynlib_resolve(handle=0x%x, %s) failed\n",
                   handle, nid);
        return -1;
    }
    LOG_PRINTF("replace_function: %s resolved to 0x%lx\n", nid, function_address);

    if (!hook_func_size || hook_func_size > SHELLUI_PAGE_SIZE) {
        LOG_PRINTF("replace_function: invalid hook size for %s\n", nid);
        return -1;
    }

    static uint8_t hook_buf[SHELLUI_PAGE_SIZE];
    static uint8_t existing_buf[SHELLUI_PAGE_SIZE];
    uint8_t *hook_func_copy = hook_buf;
    memcpy(hook_func_copy, hook_func, hook_func_size);

    size_t placeholders = 0;
    for (size_t i = 0; i + sizeof(uint64_t) <= hook_func_size; i++) {
        uint64_t word;
        memcpy(&word, hook_func_copy + i, sizeof(word));
        if (word == HOOK_SYSCALL_ADDRESS_PLACEHOLDER)
            placeholders++;
    }
    if (placeholders != (size_t)needs_syscall) {
        LOG_PRINTF("replace_function: syscall placeholder mismatch for %s\n", nid);
        return -1;
    }

    if (needs_syscall) {
        uint64_t getpid = kernel_dynlib_resolve(pid, 0x2001, "HoLVWNanBBc");
        uint8_t stub[sizeof(getpid_syscall_stub)];
        if (getpid < 0x10000 || getpid >= 0x0000800000000000ull) {
            LOG_PUTS("replace_function: kernel_dynlib_resolve(getpid) failed");
            return -1;
        }
        if (mdbg_copyout(pid, getpid, stub, sizeof(stub)) ||
            memcmp(stub, getpid_syscall_stub, sizeof(stub))) {
            LOG_PUTS("replace_function: libkernel syscall stub mismatch");
            return -1;
        }
        uint64_t remote_syscall_gadget_address = getpid + 10;
        for (size_t i = 0; i + sizeof(uint64_t) <= hook_func_size; i++) {
            uint64_t word;
            memcpy(&word, hook_func_copy + i, sizeof(word));
            if (word == HOOK_SYSCALL_ADDRESS_PLACEHOLDER)
                memcpy(hook_func_copy + i, &remote_syscall_gadget_address,
                       sizeof(remote_syscall_gadget_address));
        }
    }

    uint8_t entry[12];
    if (mdbg_copyout(pid, function_address, entry, sizeof(entry))) {
        LOG_PRINTF("replace_function: cannot read entry for %s\n", nid);
        return -1;
    }
    if (entry[0] == 0x48 && entry[1] == 0xb8 &&
        entry[10] == 0xff && entry[11] == 0xe0) {
        uint64_t existing;
        memcpy(&existing, entry + 2, sizeof(existing));
        uint8_t *existing_code = existing_buf;
        int same = existing_code &&
            existing >= 0x10000 && existing < 0x0000800000000000ull &&
            !mdbg_copyout(pid, existing, existing_code, hook_func_size) &&
            !memcmp(existing_code, hook_func_copy, hook_func_size);
        if (same)
            return 0;
        LOG_PRINTF("replace_function: unknown existing detour for %s\n", nid);
        return -1;
    }

    if (hook_func_size <= 16) {
        int result = userland_copyin(pid, hook_func_copy, function_address,
                                     hook_func_size);
        if (result)
            LOG_PUTS("replace_function: userland_copyin failed");
        return result;
    }

    uint64_t remote_func_addr = kstuff_remote_syscall(pid, SYS_mmap, 0,
        hook_func_size,
        PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, (uint64_t)-1, 0);
    if (remote_func_addr < 0x10000 ||
        remote_func_addr >= 0x0000800000000000ull) {
        LOG_PERROR("replace_function: kstuff_remote_syscall(mmap) failed");
        return -1;
    }
    if (userland_copyin(pid, hook_func_copy, remote_func_addr, hook_func_size)) {
        LOG_PUTS("replace_function: userland_copyin failed");
        kstuff_remote_syscall(pid, SYS_munmap, remote_func_addr,
                              hook_func_size, 0, 0, 0, 0);
        return -1;
    }
    if (kstuff_remote_syscall(pid, SYS_mprotect,
            remote_func_addr & ~(SHELLUI_PAGE_SIZE - 1), SHELLUI_PAGE_SIZE,
            PROT_READ | PROT_EXEC, 0, 0, 0)) {
        LOG_PERROR("replace_function: kstuff_remote_syscall(mprotect) failed");
        kstuff_remote_syscall(pid, SYS_munmap, remote_func_addr,
                              hook_func_size, 0, 0, 0, 0);
        return -1;
    }

    uint8_t jump[] = {
        0x48, 0xB8,                     // mov rax, imm64
        0, 0, 0, 0, 0, 0, 0, 0,
        0xFF, 0xE0                      // jmp rax
    };
    memcpy(jump + 2, &remote_func_addr, sizeof(remote_func_addr));

    if (userland_copyin(pid, jump, function_address, sizeof(jump))) {
        LOG_PUTS("replace_function: userland_copyin(jump) failed");
        return -1;
    }
    return 0;
}

__attribute__((always_inline)) static inline off_t
__syscall_for_hook(uint64_t number, uint64_t a1, uint64_t a2, uint64_t a3,
                   uint64_t a4, uint64_t a5, uint64_t a6) {
    off_t result;
    __asm__ volatile(
        "movq %[number], %%rax\n\t"
        "movq %[arg1], %%rdi\n\t"
        "movq %[arg2], %%rsi\n\t"
        "movq %[arg3], %%rdx\n\t"
        "movq %[arg4], %%r10\n\t"
        "movq %[arg5], %%r8\n\t"
        "movq %[arg6], %%r9\n\t"
        "movabsq %[gadget], %%r11\n\t"
        "call *%%r11\n\t"
        : "=&a"(result)
        : [number] "r"(number),
          [arg1] "r"(a1),
          [arg2] "r"(a2),
          [arg3] "r"(a3),
          [arg4] "r"(a4),
          [arg5] "r"(a5),
          [arg6] "r"(a6),
          [gadget] "i"(HOOK_SYSCALL_ADDRESS_PLACEHOLDER)
        : "rcx", "rdi", "rsi", "rdx", "r8", "r9", "r10", "r11", "cc", "memory");
    return result;
}

/* ---------- The three hooks ---------- */

DECLARE_HOOK(int, libkernel_ioctl_hook, (int fd, unsigned long request, void *argp)) {
    int res = __syscall_for_hook(SYS_ioctl, fd, request, (uint64_t)argp, 0, 0, 0);
    if (res == 0 && request == 0x40144401 && argp) {
        uint8_t *end_timestamp = (uint8_t *)argp + 4;
        for (int i = 0; i < 4; i++)
            end_timestamp[i] = 0xff;
    }
    return res;
}

DECLARE_HOOK(int, libkernel___sys_netgetiflist_hook, (void *ifListArray, int n, uint64_t unk)) {
    int res = __syscall_for_hook(0x7d, (uint64_t)ifListArray, n, unk, 0, 0, 0);
    if (res > 0 && res <= n && ifListArray) {
        for (int i = 0; i < res; i++) {
            uint8_t *mac_addr = (uint8_t *)ifListArray + (size_t)i * 480 + 80;
            for (int j = 0; j < 6; j++)
                mac_addr[j] = 0x69;
        }
    }
    return res;
}

DECLARE_HOOK(int, libkernel_sceKernelGetHwSerialNumber_hook, (char *serial)) {
    // Fake serial (adjust as needed)
    serial[0]  = 'K';
    serial[1]  = '1';
    serial[2]  = '0';
    serial[3]  = '0';
    serial[4]  = '0';
    serial[5]  = '0';
    serial[6]  = '0';
    serial[7]  = 'D';
    serial[8]  = 'Y';
    serial[9]  = '0';
    serial[10] = '0';
    serial[11] = '0';
    serial[12] = '0';
    serial[13] = '0';
    serial[14] = '0';
    serial[15] = '0';
    serial[16] = '0';
    serial[17] = '\0';
    return 0;
}

/* ---------- Trophy patch (unchanged logic, kept simple) ---------- */

static int patch_shellui(int pid) {
    // make Sce.Vsh.Np.TrophyAccessor.Utils::IsOnlineModeAvailable always return false
    uint32_t libSceNpTrophy_handle = -1;
    for (int i = 0; i < 60; i++) {
        if (kernel_dynlib_handle(pid, "libSceNpTrophy.sprx", &libSceNpTrophy_handle) == 0)
            break;
        usleep(500000);
    }
    if (libSceNpTrophy_handle == (uint32_t)-1) {
        LOG_PUTS("Failed to get libSceNpTrophy handle, patch_shellui failed");
        return -1;
    }

    uint64_t sceNpTrophySystemIsServerAvailable_offset =
        kernel_dynlib_resolve(pid, libSceNpTrophy_handle, "-qjm2fFE64M");
    if (sceNpTrophySystemIsServerAvailable_offset == 0) {
        LOG_PUTS("kernel_dynlib_resolve(sceNpTrophySystemIsServerAvailable) failed");
        return -1;
    }

    uint32_t libSceNpTrophy2_handle = -1;
    for (int i = 0; i < 60; i++) {
        if (kernel_dynlib_handle(pid, "libSceNpTrophy2.sprx", &libSceNpTrophy2_handle) == 0)
            break;
        usleep(500000);
    }
    if (libSceNpTrophy2_handle == (uint32_t)-1) {
        LOG_PUTS("Failed to get libSceNpTrophy2 handle, patch_shellui failed");
        return -1;
    }

    uint64_t sceNpTrophy2SystemIsServerAvailable_offset =
        kernel_dynlib_resolve(pid, libSceNpTrophy2_handle, "7xSkVM0yhV0");
    if (sceNpTrophy2SystemIsServerAvailable_offset == 0) {
        LOG_PUTS("kernel_dynlib_resolve(sceNpTrophy2SystemIsServerAvailable) failed");
        return -1;
    }

    const uint8_t fake_sceNpTrophySystemIsServerAvailable[] = {
        0xC6, 0x07, 0x00,   // mov byte ptr [rdi], 0
        0x31, 0xC0,         // xor eax, eax
        0xC3                // ret
    };

    if (userland_copyin(pid, fake_sceNpTrophySystemIsServerAvailable,
                        sceNpTrophySystemIsServerAvailable_offset,
                        sizeof(fake_sceNpTrophySystemIsServerAvailable))) {
        LOG_PUTS("Failed to patch sceNpTrophySystemIsServerAvailable");
        return -1;
    }
    if (userland_copyin(pid, fake_sceNpTrophySystemIsServerAvailable,
                        sceNpTrophy2SystemIsServerAvailable_offset,
                        sizeof(fake_sceNpTrophySystemIsServerAvailable))) {
        LOG_PUTS("Failed to patch sceNpTrophy2SystemIsServerAvailable");
        return -1;
    }

    /* ---------- Kit-only device-info / expiration hooks ---------- */
    int is_kit = (sceKernelIsTestKit() || sceKernelIsDevKit());

    if (is_kit &&
        !if_exists("/data/.kstuff_disable_shellui_device_info_redact_patch")) {

        if (replace_function(pid, 0x2001, "X86Q0qQJ1m0",
                             HOOK_START(libkernel___sys_netgetiflist_hook),
                             HOOK_SIZE(libkernel___sys_netgetiflist_hook), true)) {
            LOG_PUTS("replace_function(__sys_netgetiflist) failed");
            return -1;
        }
        LOG_PUTS("Successfully hooked libkernel __sys_netgetiflist");

        if (replace_function(pid, 0x2001, "PgGve9EvhPE",
                             HOOK_START(libkernel_sceKernelGetHwSerialNumber_hook),
                             HOOK_SIZE(libkernel_sceKernelGetHwSerialNumber_hook), false)) {
            LOG_PUTS("replace_function(sceKernelGetHwSerialNumber) failed");
            return -1;
        }
        LOG_PUTS("Successfully hooked libkernel sceKernelGetHwSerialNumber");
    }

    if (is_kit &&
        !if_exists("/data/.kstuff_disable_shellui_kit_expiration_patch")) {

        if (replace_function(pid, 0x2001, "PfccT7qURYE",
                             HOOK_START(libkernel_ioctl_hook),
                             HOOK_SIZE(libkernel_ioctl_hook), true)) {
            LOG_PUTS("replace_function(ioctl) failed");
            return -1;
        }
        LOG_PUTS("Successfully hooked libkernel ioctl");
    }

    if (is_kit) {
        LOG_PUTS("Successfully patched SceShellUI (testkit/devkit)");
    } else {
        LOG_PUTS("Successfully patched SceShellUI trophy IsServerAvailable");
    }
    return 0;
}

/* ---------- find_pid (new version kept) ---------- */

static pid_t find_pid(const char *name) {
    int mib[4] = {1, 14, 8, 0};
    pid_t mypid = getpid();
    pid_t pid = PID_NOT_FOUND;
    size_t buf_size;
    uint8_t *buf;

    if (sysctl(mib, 4, 0, &buf_size, 0, 0)) {
        LOG_PERROR("sysctl");
        return PID_LOOKUP_ERROR;
    }

    if (!(buf = malloc(buf_size))) {
        LOG_PERROR("malloc");
        return PID_LOOKUP_ERROR;
    }

    if (sysctl(mib, 4, buf, &buf_size, 0, 0)) {
        LOG_PERROR("sysctl");
        free(buf);
        return PID_LOOKUP_ERROR;
    }

    const size_t name_len = strlen(name);
    for (size_t offset = 0; offset < buf_size;) {
        int entry_size;
        if (buf_size - offset < sizeof(entry_size)) {
            pid = PID_LOOKUP_ERROR;
            break;
        }
        memcpy(&entry_size, buf + offset, sizeof(entry_size));
        if (entry_size < 447 + TDNAMLEN + 1 ||
            (size_t)entry_size > buf_size - offset) {
            pid = PID_LOOKUP_ERROR;
            break;
        }

        uint8_t *entry = buf + offset;
        pid_t entry_pid;
        memcpy(&entry_pid, entry + 72, sizeof(entry_pid));
        const char *entry_name = (const char *)entry + 447;
        if (name_len < TDNAMLEN + 1 &&
            strnlen(entry_name, TDNAMLEN + 1) == name_len &&
            memcmp(name, entry_name, name_len) == 0 &&
            entry_pid != mypid) {
            pid = entry_pid;
        }
        offset += (size_t)entry_size;
    }

    free(buf);
    return pid;
}

typedef struct app_info {
    uint32_t app_id;
    uint64_t unknown1;
    char title_id[14];
    char unknown2[0x3c];
} app_info_t;

int sceKernelGetAppInfo(pid_t pid, app_info_t *info);

static bool patch_new_shellui(pid_t pid, pid_t *patched_pid) {
    if (pid <= 0 || pid == *patched_pid) {
        return true;
    }

    LOG_PRINTF("Patching shellui instance (pid %d)...\n", pid);
    if (patch_shellui(pid) != 0) {
        return false;
    }

    *patched_pid = pid;
    return true;
}

static void *shellui_patch_thread(void *arg) {
    pid_t patched_pid = -1;
    pid_t syscore_pid = -1;
    int retry_checks = 0;
    bool retry_until_patched = false;
    int kq = -1;

    while (1) {
        if (kq < 0) {
            kq = kqueue();
            if (kq < 0) {
                LOG_PERROR("kqueue");
                sleep(1);
                continue;
            }
        }

        if (syscore_pid < 0) {
            syscore_pid = find_pid("SceSysCore.elf");
            if (syscore_pid < 0) {
                pid_t shellui_pid = find_pid("SceShellUI");
                if (shellui_pid > 0) {
                    retry_until_patched = !patch_new_shellui(shellui_pid, &patched_pid);
                    retry_checks = 0;
                }
                sleep(1);
                continue;
            }

            struct kevent kev;
            EV_SET(&kev, syscore_pid, EVFILT_PROC, EV_ADD | EV_ENABLE | EV_CLEAR,
                   NOTE_FORK | NOTE_EXEC | NOTE_TRACK | NOTE_EXIT, 0, NULL);
            if (kevent(kq, &kev, 1, NULL, 0, NULL) < 0) {
                LOG_PERROR("kevent register SceSysCore");
                close(kq);
                kq = -1;
                syscore_pid = -1;
                sleep(1);
                continue;
            }

            pid_t shellui_pid = find_pid("SceShellUI");
            if (shellui_pid > 0) {
                retry_until_patched = !patch_new_shellui(shellui_pid, &patched_pid);
                retry_checks = 0;
            } else if (shellui_pid == PID_LOOKUP_ERROR) {
                retry_until_patched = true;
                retry_checks = 0;
            }
        }

        struct kevent event;
        struct timespec timeout = {1, 0};
        int nev = kevent(kq, NULL, 0, &event, 1,
                         (retry_until_patched || retry_checks > 0) ? &timeout : NULL);
        if (nev < 0) {
            if (errno == EINTR)
                continue;
            LOG_PERROR("kevent wait for SceShellUI");
            close(kq);
            kq = -1;
            syscore_pid = -1;
            sleep(1);
            continue;
        }

        if (nev == 0) {
            pid_t shellui_pid = find_pid("SceShellUI");
            if (shellui_pid == PID_LOOKUP_ERROR) {
                retry_until_patched = true;
                retry_checks = 0;
            } else if (shellui_pid > 0 && shellui_pid != patched_pid) {
                retry_until_patched = !patch_new_shellui(shellui_pid, &patched_pid);
                retry_checks = 0;
            } else {
                if (shellui_pid > 0 && shellui_pid == patched_pid)
                    retry_until_patched = false;
                if (retry_checks > 0)
                    --retry_checks;
            }
            continue;
        }

        if (event.flags & EV_ERROR) {
            errno = (int)event.data;
            LOG_PERROR("SceSysCore process watch failed");
            close(kq);
            kq = -1;
            syscore_pid = -1;
            sleep(1);
            continue;
        }

        if (event.ident == (uintptr_t)syscore_pid && (event.fflags & NOTE_EXIT)) {
            close(kq);
            kq = -1;
            syscore_pid = -1;
            patched_pid = -1;
            retry_checks = 0;
            retry_until_patched = false;
            continue;
        }

        if (event.fflags & NOTE_TRACKERR) {
            LOG_PUTS("Failed to track a SceSysCore child; re-registering");
            close(kq);
            kq = -1;
            syscore_pid = -1;
            continue;
        }

        if (!(event.fflags & NOTE_EXEC))
            continue;

        pid_t new_pid = event.ident;
        app_info_t appinfo;
        if (sceKernelGetAppInfo(new_pid, &appinfo)) {
            LOG_PERROR("sceKernelGetAppInfo");
            retry_checks = SHELLUI_EVENT_RETRY_CHECKS;
            retry_until_patched = false;
            continue;
        }
        if (strncmp(appinfo.title_id, "NPXS40087", sizeof(appinfo.title_id)) == 0) {
            retry_until_patched = !patch_new_shellui(new_pid, &patched_pid);
            retry_checks = 0;
        } else if (appinfo.title_id[0] == '\0') {
            retry_checks = SHELLUI_EVENT_RETRY_CHECKS;
            retry_until_patched = false;
        }
    }

    __builtin_unreachable();
}

int start_shellui_patch_thread() {
    pthread_t thread;
    int ret = pthread_create(&thread, NULL, shellui_patch_thread, NULL);
    if (ret != 0) {
        errno = ret;
        LOG_PERROR("pthread_create");
        return -1;
    }

    pthread_detach(thread);
    return 0;
}
