#include <sys/uio.h>
#include <sys/param.h>
#include <sys/mount.h>
#include <string.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <limits.h>
#include <sys/ioctl.h>

#include "mount_helpers.h"
#include "utils.h"
#include "types.h"

int remount_system_ex(void) {
    struct iovec iov[] = {
        IOVEC_ENTRY("from"),      IOVEC_ENTRY("/dev/ssd0.system_ex"),
        IOVEC_ENTRY("fspath"),    IOVEC_ENTRY("/system_ex"),
        IOVEC_ENTRY("fstype"),    IOVEC_ENTRY("exfatfs"),
        IOVEC_ENTRY("large"),     IOVEC_ENTRY("yes"),
        IOVEC_ENTRY("timezone"),  IOVEC_ENTRY("static"),
        IOVEC_ENTRY("async"),     IOVEC_ENTRY(NULL),
        IOVEC_ENTRY("ignoreacl"), IOVEC_ENTRY(NULL),
    };
    return nmount(iov, IOVEC_SIZE(iov), MNT_UPDATE);
}

int mount_nullfs(const char* src, const char* dst) {
    struct iovec iov[] = {
        IOVEC_ENTRY("fstype"), IOVEC_ENTRY("nullfs"),
        IOVEC_ENTRY("from"),   IOVEC_ENTRY(src),
        IOVEC_ENTRY("fspath"), IOVEC_ENTRY(dst),
    };
    return nmount(iov, IOVEC_SIZE(iov), 0);
}

int is_mounted(const char* path) {
    return is_mounted_as(path, "nullfs");
}

int is_mounted_as(const char* path, const char* fstype) {
    struct statfs sfs;
    if (statfs(path, &sfs) != 0) return 0;
    return strcmp(sfs.f_mntonname, path) == 0 &&
           strcmp(sfs.f_fstypename, fstype) == 0;
}

int build_image_mount_point(const char* file_path, const char* base, char* out) {
    const char* name = strrchr(file_path, '/');
    name = name ? name + 1 : file_path;
    const char* dot = strrchr(name, '.');
    size_t length = dot ? (size_t)(dot - name) : strlen(name);
    if (length == 0 || length > 255) {
        errno = length == 0 ? EINVAL : ENAMETOOLONG;
        return -1;
    }
    uint64_t hash = UINT64_C(14695981039346656037);
    for (const unsigned char* p = (const unsigned char*)file_path; *p; p++)
        hash = (hash ^ *p) * UINT64_C(1099511628211);
    /* statfs stores the complete mount path in an 88-byte buffer on PS5. */
    size_t base_length = strlen(base);
    size_t mount_path_size = sizeof(((struct statfs*)0)->f_mntonname);
    if (base_length + 19U >= mount_path_size) {
        errno = ENAMETOOLONG;
        return -1;
    }
    size_t name_limit = mount_path_size - base_length - 19U;
    if (length > name_limit)
        length = name_limit;
    int written = snprintf(out, MAX_PATH, "%s/%.*s-%016llx", base, (int)length,
                           name, (unsigned long long)hash);
    if (written < 0 || written >= MAX_PATH) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

struct pending_detach_entry {
    int active;
    int lvd;
    int32_t unit;
    char path[MAX_PATH];
};

static struct pending_detach_entry* g_pending_detaches;
static size_t g_pending_detach_cap;

static int detach_backing_device(int lvd, int32_t unit) {
    int fd = open(lvd ? "/dev/lvdctl" : "/dev/mdctl", O_RDWR);
    if (fd < 0) return -1;
    int result;
    if (lvd) {
        lvd_ioctl_detach_t request = {0};
        request.device_id = unit;
        result = ioctl(fd, SCE_LVD_IOC_DETACH, &request);
    } else {
        struct md_ioctl request = {0};
        request.md_version = MDIOVERSION;
        request.md_unit = (unsigned)unit;
        result = ioctl(fd, (unsigned long)MDIOCDETACH, &request);
    }
    int error = errno;
    close(fd);
    errno = error;
    return result;
}

static struct pending_detach_entry* find_pending_detach(const char* path) {
    for (size_t i = 0; i < g_pending_detach_cap; ++i) {
        if (g_pending_detaches[i].active && strcmp(g_pending_detaches[i].path, path) == 0)
            return &g_pending_detaches[i];
    }
    return NULL;
}

static struct pending_detach_entry* reserve_pending_detach_slot(const char* path) {
    if (strlen(path) >= MAX_PATH) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    struct pending_detach_entry* slot = find_pending_detach(path);
    if (slot) return slot;
    for (size_t i = 0; i < g_pending_detach_cap; ++i) {
        if (!g_pending_detaches[i].active)
            return &g_pending_detaches[i];
    }
    size_t new_cap = g_pending_detach_cap ? g_pending_detach_cap * 2 : 16;
    if (new_cap < g_pending_detach_cap ||
        new_cap > SIZE_MAX / sizeof(*g_pending_detaches)) {
        errno = ENOMEM;
        return NULL;
    }
    struct pending_detach_entry* grown =
        realloc(g_pending_detaches, new_cap * sizeof(*g_pending_detaches));
    if (!grown) return NULL;
    memset(grown + g_pending_detach_cap, 0,
           (new_cap - g_pending_detach_cap) * sizeof(*grown));
    g_pending_detaches = grown;
    slot = &g_pending_detaches[g_pending_detach_cap];
    g_pending_detach_cap = new_cap;
    return slot;
}

int unmount_image(const char* path, const char* fstype) {
    struct statfs sfs;
    if (statfs(path, &sfs) != 0) return -1;
    if (strcmp(sfs.f_mntonname, path) != 0) {
        struct pending_detach_entry* pending = find_pending_detach(path);
        if (!pending) return 0;
        if (detach_backing_device(pending->lvd, pending->unit) != 0)
            return -1;
        pending->active = 0;
        return 0;
    }
    if (strcmp(sfs.f_fstypename, fstype) != 0) {
        errno = EINVAL;
        return -1;
    }

    int lvd = strncmp(sfs.f_mntfromname, "/dev/lvd", 8) == 0;
    int md = strncmp(sfs.f_mntfromname, "/dev/md", 7) == 0;
    long unit = -1;
    if (lvd || md) {
        const char* number = sfs.f_mntfromname + (lvd ? 8 : 7);
        char* end;
        errno = 0;
        unit = strtol(number, &end, 10);
        if (*number < '0' || *number > '9' || *end || errno ||
            unit < 0 || unit > INT_MAX) {
            errno = EINVAL;
            return -1;
        }
    }
    int fd = -1;
    struct pending_detach_entry* detach_slot = NULL;
    if (lvd || md) {
        detach_slot = reserve_pending_detach_slot(path);
        if (!detach_slot) return -1;
        fd = open(lvd ? "/dev/lvdctl" : "/dev/mdctl", O_RDWR);
        if (fd < 0) return -1;
    }
    if (unmount(path, MNT_FORCE) != 0) {
        int error = errno;
        if (fd >= 0) close(fd);
        errno = error;
        return -1;
    }
    if (fd < 0) return 0;
    int result;
    if (lvd) {
        lvd_ioctl_detach_t request = {0};
        request.device_id = (int32_t)unit;
        result = ioctl(fd, SCE_LVD_IOC_DETACH, &request);
    } else {
        struct md_ioctl request = {0};
        request.md_version = MDIOVERSION;
        request.md_unit = (unsigned)unit;
        result = ioctl(fd, (unsigned long)MDIOCDETACH, &request);
    }
    int error = errno;
    close(fd);
    if (result != 0) {
        detach_slot->active = 1;
        detach_slot->lvd = lvd;
        detach_slot->unit = (int32_t)unit;
        strcpy(detach_slot->path, path);
    } else {
        detach_slot->active = 0;
    }
    errno = error;
    return result;
}
