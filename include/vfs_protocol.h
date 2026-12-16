#ifndef BRAINIX_VFS_PROTOCOL_H
#define BRAINIX_VFS_PROTOCOL_H

#include <stdint.h>
#include <posix_abi.h>

#define VFS_IO_MAGIC 0x314F4956u
#define VFS_IO_DATA_MAX 240u
#define VFS_IO_HEADER_SIZE 12u
#define VFS_FD_REGISTER 0x100

#define VFS_OP_READ  1u
#define VFS_OP_WRITE 2u
#define VFS_OP_SEEK  3u
#define VFS_OP_FSTAT 4u
#define VFS_OP_FTRUNCATE 5u
#define VFS_OP_FSYNC 6u

typedef struct {
    uint32_t magic;
    uint32_t operation;
    uint32_t length;
    uint8_t data[VFS_IO_DATA_MAX];
} vfs_io_request_t;

typedef struct {
    uint32_t magic;
    int32_t result;
    uint32_t length;
    uint8_t data[VFS_IO_DATA_MAX];
} vfs_io_reply_t;

// Payload of VFS_OP_SEEK (in vfs_io_request_t.data, request.length = 16).
typedef struct {
    int64_t offset;
    int32_t whence;
    uint32_t reserved;
} vfs_seek_request_data_t;

// Payload of VFS_OP_FTRUNCATE (in vfs_io_request_t.data, request.length = 8).
typedef struct {
    int64_t length;
} vfs_truncate_request_data_t;

#endif
