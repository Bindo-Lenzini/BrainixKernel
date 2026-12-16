#include "vfs.h"
#include "user.h"
#include "libc.h"

long vfs_file_read(int fd, void *buffer, unsigned long length) {
    if (!buffer && length != 0) return -1;
    if (length == 0) return 0;
    if (length > VFS_IO_DATA_MAX) length = VFS_IO_DATA_MAX;

    vfs_io_request_t request = {
        .magic = VFS_IO_MAGIC,
        .operation = VFS_OP_READ,
        .length = (uint32_t)length,
    };
    if (ipc_send_wait(fd, &request, VFS_IO_HEADER_SIZE) !=
        VFS_IO_HEADER_SIZE) return -1;

    vfs_io_reply_t reply;
    long received = ipc_recv_wait(fd, &reply, sizeof(reply));
    if (received < VFS_IO_HEADER_SIZE || reply.magic != VFS_IO_MAGIC ||
        reply.length > VFS_IO_DATA_MAX ||
        (uint32_t)received != VFS_IO_HEADER_SIZE + reply.length ||
        reply.result < 0 || (uint32_t)reply.result != reply.length) {
        return -1;
    }
    for (uint32_t i = 0; i < reply.length; i++)
        ((uint8_t *)buffer)[i] = reply.data[i];
    return reply.result;
}

long vfs_file_write(int fd, const void *buffer, unsigned long length) {
    if (!buffer && length != 0) return -1;
    if (length == 0) return 0;
    if (length > VFS_IO_DATA_MAX) length = VFS_IO_DATA_MAX;

    vfs_io_request_t request = {
        .magic = VFS_IO_MAGIC,
        .operation = VFS_OP_WRITE,
        .length = (uint32_t)length,
    };
    for (uint32_t i = 0; i < request.length; i++)
        request.data[i] = ((const uint8_t *)buffer)[i];
    if (ipc_send_wait(fd, &request, VFS_IO_HEADER_SIZE + request.length) !=
        (long)(VFS_IO_HEADER_SIZE + request.length)) return -1;

    vfs_io_reply_t reply;
    long received = ipc_recv_wait(fd, &reply, sizeof(reply));
    if (received != VFS_IO_HEADER_SIZE || reply.magic != VFS_IO_MAGIC ||
        reply.length != 0 || reply.result < 0) {
        return -1;
    }
    return reply.result;
}

long vfs_file_lseek(int fd, int64_t offset, int whence, int64_t *out_offset) {
    if (!out_offset) return -POSIX_EINVAL;
    vfs_io_request_t request;
    memset(&request, 0, sizeof(request));
    request.magic = VFS_IO_MAGIC;
    request.operation = VFS_OP_SEEK;
    request.length = sizeof(vfs_seek_request_data_t);
    vfs_seek_request_data_t payload = {
        .offset = offset,
        .whence = (int32_t)whence,
        .reserved = 0,
    };
    memcpy(request.data, &payload, sizeof(payload));
    long sent = ipc_send_wait(fd, &request,
                              VFS_IO_HEADER_SIZE + sizeof(payload));
    if (sent != (long)(VFS_IO_HEADER_SIZE + sizeof(payload)))
        return -POSIX_EIO;

    vfs_io_reply_t reply;
    long received = ipc_recv_wait(fd, &reply, sizeof(reply));
    if (received < VFS_IO_HEADER_SIZE || reply.magic != VFS_IO_MAGIC ||
        (uint32_t)received != VFS_IO_HEADER_SIZE + reply.length)
        return -POSIX_EIO;
    if (reply.result < 0 && reply.length == 0)
        return reply.result;
    if (reply.result != 0 || reply.length != sizeof(int64_t))
        return -POSIX_EIO;
    int64_t value = 0;
    memcpy(&value, reply.data, sizeof(value));
    *out_offset = value;
    return 0;
}

long vfs_file_fstat(int fd, posix_stat_t *st) {
    if (!st) return -POSIX_EFAULT;
    vfs_io_request_t request;
    memset(&request, 0, sizeof(request));
    request.magic = VFS_IO_MAGIC;
    request.operation = VFS_OP_FSTAT;
    request.length = 0;
    if (ipc_send_wait(fd, &request, VFS_IO_HEADER_SIZE) !=
        (long)VFS_IO_HEADER_SIZE)
        return -POSIX_EIO;

    vfs_io_reply_t reply;
    long received = ipc_recv_wait(fd, &reply, sizeof(reply));
    if (received < VFS_IO_HEADER_SIZE || reply.magic != VFS_IO_MAGIC ||
        (uint32_t)received != VFS_IO_HEADER_SIZE + reply.length ||
        reply.length > VFS_IO_DATA_MAX)
        return -POSIX_EIO;
    if (reply.result < 0 && reply.length == 0)
        return reply.result;
    if (reply.result != 0 || reply.length != sizeof(posix_stat_t))
        return -POSIX_EIO;
    memcpy(st, reply.data, sizeof(posix_stat_t));
    return 0;
}

long vfs_file_ftruncate(int fd, int64_t length) {
    vfs_io_request_t request;
    memset(&request, 0, sizeof(request));
    request.magic = VFS_IO_MAGIC;
    request.operation = VFS_OP_FTRUNCATE;
    request.length = sizeof(vfs_truncate_request_data_t);
    vfs_truncate_request_data_t payload = { .length = length };
    memcpy(request.data, &payload, sizeof(payload));
    long sent = ipc_send_wait(fd, &request,
                              VFS_IO_HEADER_SIZE + sizeof(payload));
    if (sent != (long)(VFS_IO_HEADER_SIZE + sizeof(payload)))
        return -POSIX_EIO;

    vfs_io_reply_t reply;
    long received = ipc_recv_wait(fd, &reply, sizeof(reply));
    if (received != (long)VFS_IO_HEADER_SIZE || reply.magic != VFS_IO_MAGIC ||
        reply.length != 0)
        return -POSIX_EIO;
    return reply.result < 0 ? reply.result : 0;
}

long vfs_file_fsync(int fd) {
    vfs_io_request_t request;
    memset(&request, 0, sizeof(request));
    request.magic = VFS_IO_MAGIC;
    request.operation = VFS_OP_FSYNC;
    request.length = 0;
    if (ipc_send_wait(fd, &request, VFS_IO_HEADER_SIZE) !=
        (long)VFS_IO_HEADER_SIZE)
        return -POSIX_EIO;

    vfs_io_reply_t reply;
    long received = ipc_recv_wait(fd, &reply, sizeof(reply));
    if (received != (long)VFS_IO_HEADER_SIZE || reply.magic != VFS_IO_MAGIC ||
        reply.length != 0)
        return -POSIX_EIO;
    return reply.result < 0 ? reply.result : 0;
}

long read(int fd, void *buffer, unsigned long length) {
    long rights = vfs_fd_control(fd, 0);
    if (rights >= 0) {
        if (!(rights & FD_RIGHT_READ)) return -1;
        return vfs_file_read(fd, buffer, length);
    }
    return read_backend(fd, buffer, length);
}

long write(int fd, const void *buffer, unsigned long length) {
    long rights = vfs_fd_control(fd, 0);
    if (rights >= 0) {
        if (!(rights & FD_RIGHT_WRITE)) return -1;
        return vfs_file_write(fd, buffer, length);
    }
    return write_backend(fd, buffer, length);
}
