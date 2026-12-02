#ifndef FILE_UTILS_H
#define FILE_UTILS_H

/* Return 0 on success, -1 with errno on failure. copy_file writes to a sibling
 * temporary file and atomically replaces dst on success; copy_dir may be partial.
 * Sources and destinations must be regular files/directories, not symlinks. */
int copy_file(const char *src, const char *dst);
int copy_dir(const char *src, const char *dst);

/* Refuse a symlink root; remove child symlinks without following them. */
int remove_dir(const char *path);

#endif
