// BrainixKernel — bkfs.h
// Простая файловая система на секторах virtio-blk.
// Версия 3: 13 прямых + 1 косвенный блок = до 72 KB на файл.
#ifndef BRAINIX_BKFS_H
#define BRAINIX_BKFS_H

#include <stdint.h>
#include "cred.h"

#define BKFS_OK       0
#define BKFS_ENOENT  -1
#define BKFS_ENOSPC  -2
#define BKFS_EEXIST  -3
#define BKFS_EIO     -4
#define BKFS_EINVAL  -5
#define BKFS_EBUSY   -6

#define BKFS_MAX_ID  CRED_MAX_ID
#define BKFS_DEFAULT_MODE 0644u

// Open flags (совпадают с флагами user-программ).
#define BKFS_O_RDONLY  0x00
#define BKFS_O_WRONLY  0x01
#define BKFS_O_RDWR    0x02
#define BKFS_O_CREAT   0x40
#define BKFS_O_TRUNC   0x80

// Максимум файла: 13 direct + 128 indirect = 141 блок × 512 = 72192 байт.
#define BKFS_MAX_FILE_SIZE 72192u

// Returns 1 when mounted, 0 only for an all-zero supported disk, and -1 on
// I/O, corruption, or format errors.
int  bkfs_init(void);
int  bkfs_format(void);
int  bkfs_is_ready(void);

// High-level API (файл целиком).
int  bkfs_create(const char *name);
int  bkfs_create_for(const char *name, const struct cred *cred, uint32_t mode);
int  bkfs_write (const char *name, const void *data, uint32_t len);
int  bkfs_read  (const char *name, void *buf, uint32_t max);
int  bkfs_delete(const char *name);
int  bkfs_write_for(const char *name, const void *data, uint32_t len,
                    const struct cred *cred);
int  bkfs_read_for(const char *name, void *buf, uint32_t max,
                   const struct cred *cred);
int  bkfs_delete_for(const char *name, const struct cred *cred);
int  bkfs_chmod_for(const char *name, uint32_t mode, const struct cred *cred);
int  bkfs_chmod_inode_for(int inode, uint32_t mode, const struct cred *cred);
int  bkfs_chown_inode_for(int inode, uint32_t uid, uint32_t gid,
                          const struct cred *cred);
int  bkfs_rename_for(const char *old_name, const char *new_name,
                     const struct cred *cred);
int  bkfs_chown_for(const char *name, uint32_t uid, uint32_t gid,
                    const struct cred *cred);
int  bkfs_format_for(const struct cred *cred);
int  bkfs_list(int idx, char *name_out, uint32_t name_max, uint32_t *size_out);
int  bkfs_list_for(int idx, char *name_out, uint32_t name_max,
                   uint32_t *size_out, const struct cred *cred);
// Like bkfs_list_for(), but also reports the inode number and permission bits
// (getdents64). `inode_out`/`mode_out` may be NULL.
int  bkfs_list_entry_for(int idx, char *name_out, uint32_t name_max,
                         uint32_t *size_out, int *inode_out, uint32_t *mode_out,
                         const struct cred *cred);

// Low-level API (для syscalls).
int  bkfs_open(const char *name);
// The retained variants pin the inode until bkfs_inode_release().
int  bkfs_open_retain(const char *name);
int  bkfs_open_or_create_retain(const char *name, int create,
                                const struct cred *cred, uint32_t mode);
int  bkfs_get_metadata(int inode, uint32_t *uid, uint32_t *gid,
                       uint32_t *mode);
int  bkfs_size(int inode);
// Capacity report for statfs(2); every out pointer may be NULL.
int  bkfs_statfs(uint64_t *total_blocks, uint64_t *free_blocks,
                 uint64_t *total_inodes, uint64_t *free_inodes,
                 uint32_t *block_size);
int  bkfs_inode_retain(int inode);
void bkfs_inode_release(int inode);
int  bkfs_truncate(int inode);
int  bkfs_truncate_for(int inode, const struct cred *cred);
// Truncate/extend to an exact length; the new range of an extension reads as
// zeros. `_for` requires write access to the inode.
int  bkfs_truncate_to(int inode, uint32_t length);
int  bkfs_truncate_to_for(int inode, uint32_t length,
                          const struct cred *cred);
int  bkfs_read_at(int inode, uint32_t offset, void *buf, uint32_t len);
int  bkfs_write_at(int inode, uint32_t offset, const void *buf, uint32_t len);
int  bkfs_write_at_for(int inode, uint32_t offset, const void *buf,
                       uint32_t len, const struct cred *cred);

#endif
