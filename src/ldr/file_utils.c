#include "file_utils.h"

#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define COPY_BUFFER_SIZE 0x800000

static int normalize_directory_path(const char *path, char out[PATH_MAX]) {
    if (!path || !*path) { errno = EINVAL; return -1; }
    size_t length = strlen(path);
    while (length > 1 && path[length - 1] == '/') --length;
    if (length >= PATH_MAX) { errno = ENAMETOOLONG; return -1; }
    memcpy(out, path, length);
    out[length] = '\0';
    return 0;
}

static int close_directory(DIR *dir, int result) {
    int saved_errno = errno;
    if (closedir(dir) != 0 && result == 0) return -1;
    if (result != 0) errno = saved_errno;
    return result;
}

static DIR *open_directory_at(int parent, const char *path) {
    int fd = openat(parent, path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd < 0) return NULL;
    DIR *dir = fdopendir(fd);
    if (!dir) {
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
    }
    return dir;
}

static int open_temp_sibling(const char *dst, char tmp_path[PATH_MAX]) {
    static unsigned int counter;
    pid_t pid = getpid();
    const char *slash = strrchr(dst, '/');
    size_t dir_len = 0;
    const char *dir_prefix = "";
    const char *sep = "";
    if (slash) {
        if (slash == dst) {
            dir_prefix = "/";
            dir_len = 1;
        } else {
            dir_prefix = dst;
            dir_len = (size_t)(slash - dst);
            sep = "/";
        }
    }
    for (unsigned int attempt = 0; attempt < 256; ++attempt) {
        unsigned int seq = ++counter;
        int n = snprintf(tmp_path, PATH_MAX, "%.*s%s.kstuff.tmp.%ld.%u",
                         (int)dir_len, dir_prefix, sep, (long)pid, seq);
        if (n < 0 || (size_t)n >= PATH_MAX) {
            errno = ENAMETOOLONG;
            return -1;
        }
        int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_NONBLOCK, 0600);
        if (fd >= 0) return fd;
        if (errno != EEXIST) return -1;
    }
    errno = EEXIST;
    return -1;
}

int copy_file(const char *src, const char *dst) {
    int result = -1, fd_out = -1;
    char *buffer = NULL;
    char tmp_path[PATH_MAX];
    int has_tmp = 0;
    struct stat source, target;
    mode_t final_mode;
    int fd_in = open(src, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd_in < 0) return -1;
    if (fstat(fd_in, &source) != 0) goto out;
    if (!S_ISREG(source.st_mode) || source.st_size < 0) {
        errno = EINVAL;
        goto out;
    }
    if (lstat(dst, &target) == 0) {
        if (!S_ISREG(target.st_mode) ||
            (source.st_dev == target.st_dev && source.st_ino == target.st_ino)) {
            errno = EINVAL;
            goto out;
        }
        final_mode = target.st_mode & 0777;
    } else if (errno == ENOENT) {
        final_mode = (source.st_mode & 0777) | 0600;
    } else {
        goto out;
    }
    buffer = malloc(COPY_BUFFER_SIZE);
    if (!buffer) goto out;
    fd_out = open_temp_sibling(dst, tmp_path);
    if (fd_out < 0) goto out;
    has_tmp = 1;

    /* Synchronous I/O keeps ownership of the buffer local, including errors. */
    off_t remaining = source.st_size;
    while (remaining > 0) {
        size_t chunk = remaining < COPY_BUFFER_SIZE
                     ? (size_t)remaining : COPY_BUFFER_SIZE;
        ssize_t count;
        do { count = read(fd_in, buffer, chunk); }
        while (count < 0 && errno == EINTR);
        if (count < 0) goto out;
        if (count == 0) { errno = EIO; goto out; }
        size_t written = 0;
        while (written < (size_t)count) {
            ssize_t n = write(fd_out, buffer + written, (size_t)count - written);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) goto out;
            if (n == 0) { errno = EIO; goto out; }
            written += (size_t)n;
        }
        remaining -= count;
    }
    if (fchmod(fd_out, final_mode) != 0) goto out;
    if (close(fd_out) != 0) {
        fd_out = -1;
        goto out;
    }
    fd_out = -1;
    if (rename(tmp_path, dst) != 0) goto out;
    has_tmp = 0;
    result = 0;
out:;
    int saved_errno = errno;
    free(buffer);
    close(fd_in);
    if (fd_out >= 0) close(fd_out);
    if (has_tmp) unlink(tmp_path);
    if (result != 0) errno = saved_errno;
    return result;
}

static int join_path(char *out, size_t size, const char *dir, const char *name) {
    int n = snprintf(out, size, "%s/%s", dir, name);
    if (n < 0) return -1;
    if ((size_t)n >= size) { errno = ENAMETOOLONG; return -1; }
    return 0;
}

static int copy_directory(const char *src, const char *dst) {
    DIR *dir = open_directory_at(AT_FDCWD, src);
    if (!dir) return -1;
    int result = -1;
    struct stat target;
    if (mkdir(dst, 0755) != 0 && errno != EEXIST) goto out;
    if (lstat(dst, &target) != 0) goto out;
    if (!S_ISDIR(target.st_mode)) { errno = ENOTDIR; goto out; }
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) { result = errno ? -1 : 0; break; }
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        char source_path[PATH_MAX], target_path[PATH_MAX];
        struct stat st;
        if (join_path(source_path, sizeof(source_path), src, entry->d_name) != 0 ||
            join_path(target_path, sizeof(target_path), dst, entry->d_name) != 0 ||
            fstatat(dirfd(dir), entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
            break;
        if (S_ISDIR(st.st_mode)) {
            if (copy_directory(source_path, target_path) != 0) break;
        } else if (S_ISREG(st.st_mode)) {
            if (copy_file(source_path, target_path) != 0) break;
        } else {
            errno = ENOTSUP;
            break;
        }
    }
out:
    return close_directory(dir, result);
}

static int is_same_or_child_path(const char *parent, const char *candidate) {
    size_t length = strlen(parent);
    return !strncmp(parent, candidate, length) &&
           (parent[length - 1] == '/' || candidate[length] == '/' ||
            candidate[length] == '\0');
}

static int resolve_target_path_before_mkdir(const char *target_input,
                                            char resolved[PATH_MAX]) {
    struct stat st;
    if (lstat(target_input, &st) == 0) {
        if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return -1; }
        return realpath(target_input, resolved) ? 0 : -1;
    }
    if (errno != ENOENT) return -1;

    char parent_input[PATH_MAX], parent_real[PATH_MAX];
    const char *slash = strrchr(target_input, '/');
    const char *leaf;
    if (!slash) {
        strcpy(parent_input, ".");
        leaf = target_input;
    } else if (slash == target_input) {
        strcpy(parent_input, "/");
        leaf = slash + 1;
    } else {
        size_t parent_len = (size_t)(slash - target_input);
        if (parent_len >= sizeof(parent_input)) {
            errno = ENAMETOOLONG;
            return -1;
        }
        memcpy(parent_input, target_input, parent_len);
        parent_input[parent_len] = '\0';
        leaf = slash + 1;
    }
    if (!realpath(parent_input, parent_real)) return -1;
    if (!*leaf) {
        if (strlen(parent_real) >= PATH_MAX) { errno = ENAMETOOLONG; return -1; }
        strcpy(resolved, parent_real);
        return 0;
    }
    return join_path(resolved, PATH_MAX, parent_real, leaf);
}

int copy_dir(const char *src, const char *dst) {
    char source_input[PATH_MAX], target_input[PATH_MAX];
    char source_path[PATH_MAX], target_path[PATH_MAX];
    struct stat st;
    if (normalize_directory_path(src, source_input) != 0 ||
        normalize_directory_path(dst, target_input) != 0) return -1;
    if (lstat(source_input, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return -1; }
    if (!realpath(source_input, source_path)) return -1;
    if (resolve_target_path_before_mkdir(target_input, target_path) != 0) return -1;
    if (is_same_or_child_path(source_path, target_path)) {
        errno = EINVAL;
        return -1;
    }
    if (mkdir(target_input, 0755) != 0 && errno != EEXIST) return -1;
    if (lstat(target_input, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return -1; }
    if (!realpath(target_input, target_path)) return -1;
    if (is_same_or_child_path(source_path, target_path)) {
        errno = EINVAL;
        return -1;
    }
    return copy_directory(source_path, target_path);
}

static int remove_directory_at(int parent, const char *name) {
    DIR *dir = open_directory_at(parent, name);
    if (!dir) return -1;
    int result = -1;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) { result = errno ? -1 : 0; break; }
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        struct stat st;
        if (fstatat(dirfd(dir), entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
            break;
        if (S_ISDIR(st.st_mode)) {
            if (remove_directory_at(dirfd(dir), entry->d_name) != 0) break;
        } else if (unlinkat(dirfd(dir), entry->d_name, 0) != 0) {
            break;
        }
    }
    if (close_directory(dir, result) != 0) return -1;
    return unlinkat(parent, name, AT_REMOVEDIR);
}

int remove_dir(const char *path) {
    char root[PATH_MAX];
    if (normalize_directory_path(path, root) != 0) return -1;
    const char *leaf = strrchr(root, '/');
    leaf = leaf ? leaf + 1 : root;
    if (!*leaf || !strcmp(leaf, ".") || !strcmp(leaf, "..")) {
        errno = EINVAL;
        return -1;
    }
    return remove_directory_at(AT_FDCWD, root);
}
