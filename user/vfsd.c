#include "vfs.h"
#include "libc.h"

static void sleep_ms(unsigned ms) {
    posix_timespec_t ts;
    ts.tv_sec = (posix_time_t)(ms / 1000u);
    ts.tv_nsec = (int64_t)(ms % 1000u) * 1000000LL;
    (void)nanosleep(&ts, 0);
}


#define VFS_MAX_OPEN_FILES 6

typedef struct {
    int endpoint;
    int file_fd;
} vfs_open_file_t;

static vfs_open_file_t open_files[VFS_MAX_OPEN_FILES];

static void close_open_file(vfs_open_file_t *file) {
    close_backend(file->endpoint);
    close_backend(file->file_fd);
    file->endpoint = -1;
    file->file_fd = -1;
}

static int send_open_reply(int endpoint, int status) {
    vfs_reply_t reply = {.status = status};
    return ipc_send_wait(endpoint, &reply, sizeof(reply)) ==
        (long)sizeof(reply);
}

static int valid_open_request(const vfs_open_request_t *request,
                              long length) {
    if (length != (long)sizeof(*request) ||
        request->magic != VFS_REQUEST_MAGIC || request->path[0] == 0) {
        return 0;
    }
    for (unsigned int i = 0; i < VFS_PATH_MAX; i++) {
        if (request->path[i] == 0) return 1;
    }
    return 0;
}

static int handle_open_request(void) {
    vfs_open_request_t request;
    int endpoint = -1;
    unsigned int rights = 0;
    long received = ipc_recv_endpoint(VFS_SERVER_FD, &request,
                                      sizeof(request), &endpoint, &rights);
    if (received <= 0 || endpoint < 0) return 0;

    if (!valid_open_request(&request, received) ||
        rights != (IPC_RIGHT_SEND | IPC_RIGHT_RECEIVE)) {
        send_open_reply(endpoint, -1);
        close_backend(endpoint);
        return 1;
    }

    int slot = -1;
    for (int i = 0; i < VFS_MAX_OPEN_FILES; i++) {
        if (open_files[i].endpoint < 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        send_open_reply(endpoint, -1);
        close_backend(endpoint);
        return 1;
    }

    int file_fd = open_backend(request.path, request.flags);
    if (file_fd < 0) {
        send_open_reply(endpoint, -1);
        close_backend(endpoint);
        return 1;
    }

    unsigned int file_rights =
        FD_RIGHT_READ | FD_RIGHT_WRITE | FD_RIGHT_DELEGATE;
    if ((request.flags & (O_WRONLY | O_RDWR)) == O_WRONLY) {
        file_rights = FD_RIGHT_WRITE | FD_RIGHT_DELEGATE;
    } else if ((request.flags & (O_WRONLY | O_RDWR)) == O_RDONLY) {
        file_rights = FD_RIGHT_READ | FD_RIGHT_DELEGATE;
    }
    if (fd_restrict(file_fd, file_rights) < 0 ||
        vfs_fd_control(endpoint, VFS_FD_REGISTER | (int)file_rights) !=
            (long)file_rights ||
        !send_open_reply(endpoint, 0)) {
        close_backend(file_fd);
        close_backend(endpoint);
        return 1;
    }

    open_files[slot].endpoint = endpoint;
    open_files[slot].file_fd = file_fd;
    return 1;
}

static int handle_file_request(vfs_open_file_t *file) {
    vfs_io_request_t request;
    long received = ipc_recv(file->endpoint, &request, sizeof(request));
    if (received == IPC_EAGAIN) return 0;
    if (received == 0) {
        close_open_file(file);
        return 1;
    }

    vfs_io_reply_t reply = {
        .magic = VFS_IO_MAGIC,
        .result = -1,
        .length = 0,
    };
    if (received < VFS_IO_HEADER_SIZE || request.magic != VFS_IO_MAGIC ||
        request.length > VFS_IO_DATA_MAX) {
        if (ipc_send_wait(file->endpoint, &reply, VFS_IO_HEADER_SIZE) < 0)
            close_open_file(file);
        return 1;
    }

    if (request.operation == VFS_OP_READ &&
        received == VFS_IO_HEADER_SIZE) {
        int result = (int)read_backend(file->file_fd, reply.data,
                                       request.length);
        if (result >= 0) {
            reply.result = result;
            reply.length = (uint32_t)result;
        }
    } else if (request.operation == VFS_OP_WRITE &&
               (uint32_t)received ==
                   VFS_IO_HEADER_SIZE + request.length) {
        reply.result = (int32_t)write_backend(file->file_fd, request.data,
                                              request.length);
    } else if (request.operation == VFS_OP_SEEK &&
               request.length == sizeof(vfs_seek_request_data_t) &&
               (uint32_t)received ==
                   VFS_IO_HEADER_SIZE + request.length) {
        vfs_seek_request_data_t seek;
        memcpy(&seek, request.data, sizeof(seek));
        long result = __bk_lseek(file->file_fd, (long)seek.offset,
                                 (int)seek.whence);
        if (result < 0) {
            reply.result = (int32_t)result;
        } else {
            int64_t new_offset = (int64_t)result;
            reply.result = 0;
            reply.length = sizeof(new_offset);
            memcpy(reply.data, &new_offset, sizeof(new_offset));
        }
    } else if (request.operation == VFS_OP_FSTAT &&
               request.length == 0 &&
               (uint32_t)received == VFS_IO_HEADER_SIZE) {
        posix_stat_t st;
        long result = __bk_fstat(file->file_fd, &st);
        if (result < 0) {
            reply.result = (int32_t)result;
        } else {
            reply.result = 0;
            reply.length = sizeof(st);
            memcpy(reply.data, &st, sizeof(st));
        }
    } else if (request.operation == VFS_OP_FTRUNCATE &&
               request.length == sizeof(vfs_truncate_request_data_t) &&
               (uint32_t)received ==
                   VFS_IO_HEADER_SIZE + request.length) {
        vfs_truncate_request_data_t trunc;
        memcpy(&trunc, request.data, sizeof(trunc));
        long result = __bk_ftruncate(file->file_fd, trunc.length);
        reply.result = result < 0 ? (int32_t)result : 0;
    } else if (request.operation == VFS_OP_FSYNC && request.length == 0 &&
               (uint32_t)received == VFS_IO_HEADER_SIZE) {
        long result = __bk_fsync(file->file_fd);
        reply.result = result < 0 ? (int32_t)result : 0;
    }

    long reply_size = VFS_IO_HEADER_SIZE + reply.length;
    if (ipc_send_wait(file->endpoint, &reply, (unsigned long)reply_size) < 0)
        close_open_file(file);
    return 1;
}

int main(void) {
    for (int i = 0; i < VFS_MAX_OPEN_FILES; i++) {
        open_files[i].endpoint = -1;
        open_files[i].file_fd = -1;
    }

    for (;;) {
        int did_work = handle_open_request();
        for (int i = 0; i < VFS_MAX_OPEN_FILES; i++)
            if (open_files[i].endpoint >= 0)
                did_work |= handle_file_request(&open_files[i]);
        if (did_work) yield();
        else          sleep_ms(1);
    }
}
