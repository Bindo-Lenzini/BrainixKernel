#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>

#include "bkfs.h"
#include "blk.h"
#include "cred.h"

#define TEST_SECTORS 128
#define TEST_MAGIC 0x53464B42u
#define TEST_BLOCK_SIZE 512u
#define TEST_INODE_COUNT 256u
#define TEST_DATA_START 65u

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t version;
    uint32_t block_size;
    uint32_t total_blocks;
    uint32_t inode_count;
    uint32_t inode_start;
    uint32_t data_start;
    uint8_t reserved[512 - 7 * 4];
} test_super_t;

typedef struct __attribute__((packed)) {
    uint8_t type;
    char name[59];
    uint32_t size;
    uint32_t blocks[15];
    uint8_t pad[4];
} test_inode_v2_t;

static uint8_t disk[TEST_SECTORS][TEST_BLOCK_SIZE];
static uint8_t disk_before[TEST_SECTORS][TEST_BLOCK_SIZE];
static int fail_write_sector = -1;
static int fail_read_sector = -1;
static int failures;
static struct cred stress_cred;
static volatile uint32_t stress_ready;
static volatile uint32_t stress_start;
static volatile int stress_failed;

typedef struct {
    uint32_t worker_id;
} bkfs_worker_arg_t;

typedef struct {
    struct cred *result;
} cred_ui_worker_arg_t;

static volatile uint32_t cred_ui_ready;
static volatile uint32_t cred_ui_start;
int blk_read_sector(uint64_t sector, void *buf) {
    if (sector >= TEST_SECTORS) return 0;
    if ((int)sector == fail_read_sector) return 0;
    memcpy(buf, disk[sector], TEST_BLOCK_SIZE);
    return 1;
}

int blk_write_sector(uint64_t sector, const void *buf) {
    if (sector >= TEST_SECTORS) return 0;
    if ((int)sector == fail_write_sector) {
        fail_write_sector = -1;
        fail_read_sector = -1;
        return 0;
    }
    memcpy(disk[sector], buf, TEST_BLOCK_SIZE);
    return 1;
}

uint64_t blk_capacity(void) { return TEST_SECTORS; }

void *kmalloc(size_t size) {
    (void)size;
    return NULL;
}

void kfree(void *ptr) { (void)ptr; }

static void check(int condition, const char *name) {
    if (condition) {
        printf("PASS: %s\n", name);
    } else {
        printf("FAIL: %s\n", name);
        failures++;
    }
}

static void reset_disk(void) {
    memset(disk, 0, sizeof(disk));
    fail_write_sector = -1;
}

static void create_v2_image(void) {
    test_super_t super;
    memset(&super, 0, sizeof(super));
    super.magic = TEST_MAGIC;
    super.version = 2;
    super.block_size = TEST_BLOCK_SIZE;
    super.total_blocks = TEST_SECTORS;
    super.inode_count = TEST_INODE_COUNT;
    super.inode_start = 1;
    super.data_start = TEST_DATA_START;
    memcpy(disk[0], &super, sizeof(super));

    test_inode_v2_t *inode = (test_inode_v2_t *)disk[1];
    inode[0].type = 1;
    memcpy(inode[0].name, "legacy", sizeof("legacy"));
    inode[0].size = 4;
    inode[0].blocks[0] = TEST_DATA_START;
    memcpy(disk[TEST_DATA_START], "data", 4);
}

static void create_v3_image(void) {
    test_super_t super;
    memset(&super, 0, sizeof(super));
    super.magic = TEST_MAGIC;
    super.version = 3;
    super.block_size = TEST_BLOCK_SIZE;
    super.total_blocks = TEST_SECTORS;
    super.inode_count = TEST_INODE_COUNT;
    super.inode_start = 1;
    super.data_start = TEST_DATA_START;
    memcpy(disk[0], &super, sizeof(super));

    struct __attribute__((packed)) {
        uint8_t type;
        char name[59];
        uint32_t size;
        uint32_t blocks[14];
        uint16_t uid, gid, mode, metadata_magic;
    } *inode = (void *)disk[1];
    inode[0].type = 1;
    memcpy(inode[0].name, "pointer-check", sizeof("pointer-check"));
    inode[0].size = 1;
    inode[0].uid = 0;
    inode[0].gid = 0;
    inode[0].mode = 0644;
    inode[0].metadata_magic = 0xB35A;
}

static int rejected_without_disk_write(void) {
    memcpy(disk_before, disk, sizeof(disk));
    return bkfs_init() == -1 && memcmp(disk, disk_before, sizeof(disk)) == 0;
}

static void *cred_ui_concurrent_worker(void *argument) {
    cred_ui_worker_arg_t *worker = (cred_ui_worker_arg_t *)argument;
    __atomic_add_fetch(&cred_ui_ready, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&cred_ui_start, __ATOMIC_ACQUIRE)) {
    }
    worker->result = cred_ui();
    return 0;
}

static void *bkfs_concurrent_worker(void *argument) {
    const bkfs_worker_arg_t *worker = (const bkfs_worker_arg_t *)argument;
    __atomic_add_fetch(&stress_ready, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&stress_start, __ATOMIC_ACQUIRE)) {
    }

    for (uint32_t i = 0; i < 4; i++) {
        char name[32];
        uint8_t expected[4] = {
            (uint8_t)worker->worker_id, (uint8_t)i, 0xA5, 0x5A,
        };
        uint8_t actual[sizeof(expected)] = {0};
        int name_length = snprintf(name, sizeof(name), "smp-%u-%u",
                                   worker->worker_id, i);
        if (name_length <= 0 || (size_t)name_length >= sizeof(name) ||
            bkfs_create_for(name, &stress_cred, 0600) != BKFS_OK) {
            __atomic_store_n(&stress_failed, 1, __ATOMIC_RELAXED);
            continue;
        }

        int wrote = bkfs_write_for(name, expected, sizeof(expected),
                                   &stress_cred);
        int read = wrote == (int)sizeof(expected)
            ? bkfs_read_for(name, actual, sizeof(actual), &stress_cred) : -1;
        if (read != (int)sizeof(expected) ||
            memcmp(actual, expected, sizeof(expected)) != 0) {
            __atomic_store_n(&stress_failed, 1, __ATOMIC_RELAXED);
        }
        if (bkfs_delete_for(name, &stress_cred) != BKFS_OK) {
            __atomic_store_n(&stress_failed, 1, __ATOMIC_RELAXED);
        }
    }
    return 0;
}

int main(void) {
    reset_disk();
    check(bkfs_init() == 0, "blank disk identified as unformatted");
    check(bkfs_format() == BKFS_OK, "new v3 filesystem formatted");

    pthread_t cred_threads[4];
    cred_ui_worker_arg_t cred_arguments[4] = {0};
    uint32_t cred_threads_created = 0;
    for (; cred_threads_created < 4; cred_threads_created++) {
        if (pthread_create(&cred_threads[cred_threads_created], 0,
                           cred_ui_concurrent_worker,
                           &cred_arguments[cred_threads_created]) != 0) {
            break;
        }
    }
    while (__atomic_load_n(&cred_ui_ready, __ATOMIC_ACQUIRE) <
           cred_threads_created) {
    }
    __atomic_store_n(&cred_ui_start, 1, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < cred_threads_created; i++) {
        pthread_join(cred_threads[i], 0);
    }
    int cred_ui_valid = cred_threads_created == 4;
    for (uint32_t i = 0; i < cred_threads_created; i++) {
        cred_ui_valid &= cred_arguments[i].result == cred_arguments[0].result;
    }
    cred_ui_valid = cred_ui_valid && cred_arguments[0].result &&
                    cred_arguments[0].result->euid == DEFAULT_UID &&
                    cred_arguments[0].result->egid == DEFAULT_GID &&
                    cred_arguments[0].result->cap_effective == 0 &&
                    cred_arguments[0].result->cap_permitted == 0;
    check(cred_ui_valid,
          "concurrent UI credential access observes one initialized identity");

    reset_disk();
    disk[100][0] = 0xA5;
    check(rejected_without_disk_write() && disk[100][0] == 0xA5,
          "zero superblock with existing disk data is not treated as blank");

    reset_disk();
    fail_read_sector = 17;
    check(bkfs_init() == -1, "read error during blank-disk scan fails closed");
    fail_read_sector = -1;

    reset_disk();
    create_v3_image();
    ((uint32_t *)(void *)(disk[1] + 64))[0] = UINT32_MAX;
    check(rejected_without_disk_write(),
          "out-of-range direct block pointer is rejected without writes");

    reset_disk();
    create_v3_image();
    ((uint32_t *)(void *)(disk[1] + 64))[0] = 1;
    check(rejected_without_disk_write(),
          "metadata-sector file pointer is rejected without writes");

    reset_disk();
    create_v3_image();
    ((uint32_t *)(void *)(disk[1] + 64))[13] = TEST_SECTORS;
    check(rejected_without_disk_write(),
          "out-of-range indirect table pointer is rejected without writes");

    reset_disk();
    create_v3_image();
    ((uint32_t *)(void *)(disk[1] + 64))[13] = TEST_DATA_START;
    ((uint32_t *)(void *)disk[TEST_DATA_START])[0] = UINT32_MAX;
    check(rejected_without_disk_write(),
          "out-of-range indirect data pointer is rejected without writes");

    reset_disk();
    create_v3_image();
    ((uint32_t *)(void *)(disk[1] + 64))[0] = TEST_DATA_START;
    uint8_t *second_inode = disk[1] + 128;
    second_inode[0] = 1;
    memcpy(second_inode + 1, "duplicate-pointer", sizeof("duplicate-pointer"));
    ((uint32_t *)(void *)second_inode)[16] = TEST_DATA_START;
    ((uint16_t *)(void *)(second_inode + 120))[3] = 0xB35A;
    check(rejected_without_disk_write(),
          "duplicate file block ownership is rejected without writes");

    reset_disk();
    check(bkfs_init() == 0 && bkfs_format() == BKFS_OK,
          "fresh disk formatted after corruption tests");

    int inode = -1;
    check(bkfs_create_for("owned", cred_ui(), 0640) == BKFS_OK,
          "create stores owner, group, and mode");
    inode = bkfs_open("owned");
    uint32_t uid = 0, gid = 0, mode = 0;
    check(inode >= 0 &&
          bkfs_get_metadata(inode, &uid, &gid, &mode) == BKFS_OK &&
          uid == 1000 && gid == 1000 && mode == 0640,
          "metadata reads back from disk");
    struct cred invalid_id;
    cred_init_unprivileged(&invalid_id);
    invalid_id.euid = 65536;
    check(bkfs_create_for("bad-id", &invalid_id, 0644) == BKFS_EINVAL,
          "IDs outside the on-disk range are rejected");

    struct cred owner, other, group_member, root;
    cred_init_unprivileged(&owner);
    owner.supplementary_group_count = 1;
    owner.supplementary_groups[0] = 3000;
    cred_init_unprivileged(&other);
    cred_init_unprivileged(&group_member);
    cred_init_root(&root);
    other.euid = other.uid = 2000;
    other.egid = other.gid = 2000;
    group_member.euid = group_member.uid = 2000;
    group_member.egid = group_member.gid = 1000;
    group_member.supplementary_group_count = 1;
    group_member.supplementary_groups[0] = 3000;
    check(cred_may_access(&owner, 0640, 1000, 1000, CRED_R | CRED_W) &&
          !cred_may_access(&owner, 0640, 1000, 1000, CRED_X),
          "owner access uses owner mode bits");
    check(cred_may_access(&group_member, 0640, 1000, 1000, CRED_R) &&
          !cred_may_access(&group_member, 0640, 1000, 1000, CRED_W),
          "group access uses group mode bits");
    check(cred_is_group_member(&group_member, 3000) &&
          !cred_is_group_member(&other, 3000) &&
          cred_may_access(&group_member, 0060, 1000, 3000, CRED_R),
          "supplementary group membership is recognized");
    gid_t permitted_groups[] = {3000, 4000};
    gid_t duplicate_groups[] = {3000, 3000};
    check(cred_set_supplementary_groups(&root, permitted_groups, 2) &&
          cred_is_group_member(&root, 4000) &&
          !cred_set_supplementary_groups(&other, permitted_groups, 2) &&
          !cred_set_supplementary_groups(&root, duplicate_groups, 2) &&
          !cred_set_supplementary_groups(&root, permitted_groups,
                                         CRED_MAX_GROUPS + 1),
          "setgroups requires capability and validates its complete input");
    check(!cred_may_access(&other, 0640, 1000, 1000, CRED_R) &&
          cred_may_access(&root, 0000, 1000, 1000, CRED_R | CRED_W) &&
          !cred_may_access(&root, 0000, 1000, 1000, CRED_X),
          "other and capability-based root access are enforced");
    check(cred_may_access(&owner, 0750, 1000, 1000, CRED_X) &&
          !cred_may_access(&other, 0750, 1000, 1000, CRED_X),
          "execute permission follows mode bits");

    check(bkfs_chmod_for("owned", 0750, &owner) == BKFS_OK &&
          bkfs_chmod_for("owned", 0777, &other) == BKFS_EINVAL &&
          bkfs_chmod_for("owned", 010000, &owner) == BKFS_EINVAL,
          "chmod is limited to owner or CAP_FOWNER");
    check(bkfs_chown_for("owned", 2000, UINT32_MAX, &owner) == BKFS_EINVAL &&
          bkfs_chown_for("owned", UINT32_MAX, 3000, &owner) == BKFS_OK,
          "unprivileged chown only selects member groups");
    char protected_buf[4];
    check(bkfs_write_for("owned", "x", 1, &other) == BKFS_EINVAL &&
          bkfs_read_for("owned", protected_buf, sizeof(protected_buf), &other) ==
              BKFS_EINVAL,
          "protected read and write helpers enforce permissions");
    check(bkfs_chmod_for("owned", 06750, &owner) == BKFS_OK &&
          bkfs_write_at_for(inode, 0, "x", 1, &owner) == 1 &&
          bkfs_get_metadata(inode, 0, 0, &mode) == BKFS_OK &&
          (mode & 06000u) == 0 &&
          bkfs_chmod_for("owned", 06750, &root) == BKFS_OK &&
          bkfs_truncate_for(inode, &owner) == BKFS_OK &&
          bkfs_get_metadata(inode, 0, 0, &mode) == BKFS_OK &&
          (mode & 06000u) == 0,
          "unprivileged writes and truncation clear set-ID mode bits");
    // Truncate to an exact length: shrinking frees blocks and zeroes the
    // tail of the last block, growing zero-fills the new range.
    uint8_t resize_payload[10] = {'A','B','C','D','E','F','G','H','I','J'};
    uint8_t resize_read[10];
    memset(resize_read, 0x7f, sizeof(resize_read));
    int resize_inode = -1;
    check(bkfs_create_for("resize-me", &owner, 0600) == BKFS_OK &&
          (resize_inode = bkfs_open("resize-me")) >= 0 &&
          bkfs_write_at_for(resize_inode, 0, resize_payload,
                            sizeof(resize_payload), &owner) ==
              (int)sizeof(resize_payload) &&
          bkfs_truncate_to_for(resize_inode, 4, &owner) == BKFS_OK &&
          bkfs_size(resize_inode) == 4 &&
          bkfs_read_at(resize_inode, 0, resize_read, 4) == 4 &&
          memcmp(resize_read, "ABCD", 4) == 0 &&
          bkfs_truncate_to_for(resize_inode, 8, &owner) == BKFS_OK &&
          bkfs_size(resize_inode) == 8 &&
          bkfs_read_at(resize_inode, 0, resize_read, 8) == 8 &&
          memcmp(resize_read, "ABCD", 4) == 0 &&
          resize_read[4] == 0 && resize_read[5] == 0 &&
          resize_read[6] == 0 && resize_read[7] == 0,
          "truncate_to shrinks and grows files with zero-filled growth");
    check(bkfs_truncate_to_for(resize_inode, BKFS_MAX_FILE_SIZE + 1, &owner) ==
              BKFS_EINVAL &&
          bkfs_truncate_to_for(resize_inode, 2, &other) == BKFS_EINVAL &&
          bkfs_truncate_to_for(resize_inode, 0, &owner) == BKFS_OK &&
          bkfs_size(resize_inode) == 0 &&
          bkfs_delete_for("resize-me", &owner) == BKFS_OK,
          "truncate_to rejects oversized lengths and non-owners");
    // Rename rewrites the inode name in place and replaces an existing
    // target, while still requiring ownership of both entries.
    int rename_a = -1;
    check(bkfs_create_for("ren-a", &owner, 0600) == BKFS_OK &&
          (rename_a = bkfs_open("ren-a")) >= 0 &&
          bkfs_write_at_for(rename_a, 0, "abc", 3, &owner) == 3 &&
          bkfs_rename_for("ren-a", "ren-b", &owner) == BKFS_OK &&
          bkfs_open("ren-a") == BKFS_ENOENT &&
          bkfs_size(bkfs_open("ren-b")) == 3,
          "rename moves a file to a fresh name");
    uint8_t rename_buf[4] = {0};
    check(bkfs_create_for("ren-c", &owner, 0600) == BKFS_OK &&
          bkfs_write_for("ren-c", "z", 1, &owner) == 1 &&
          bkfs_rename_for("ren-b", "ren-c", &owner) == BKFS_OK &&
          bkfs_open("ren-b") == BKFS_ENOENT &&
          bkfs_size(bkfs_open("ren-c")) == 3 &&
          bkfs_read_at(bkfs_open("ren-c"), 0, rename_buf, 3) == 3 &&
          memcmp(rename_buf, "abc", 3) == 0,
          "rename replaces an existing target");
    check(bkfs_rename_for("ren-c", "ren-c", &owner) == BKFS_OK &&
          bkfs_rename_for("ren-c", "ren-d", &other) == BKFS_EINVAL &&
          bkfs_rename_for("ren-missing", "ren-e", &owner) == BKFS_ENOENT &&
          bkfs_delete_for("ren-c", &owner) == BKFS_OK,
          "rename validates the source, target ownership and self-rename");
    // statfs reporting: the inode count is fixed and the free-block counter
    // follows the data a file occupies.
    uint64_t fs_total_blocks = 0, fs_free_blocks = 0;
    uint64_t fs_total_inodes = 0, fs_free_inodes = 0, fs_free_after = 0;
    uint32_t fs_block_size = 0;
    uint8_t space_hog[1024];
    memset(space_hog, 0x5a, sizeof(space_hog));
    check(bkfs_create_for("space-hog", &owner, 0600) == BKFS_OK &&
          bkfs_write_for("space-hog", space_hog, sizeof(space_hog), &owner) ==
              (int)sizeof(space_hog) &&
          bkfs_statfs(&fs_total_blocks, &fs_free_blocks, &fs_total_inodes,
                      &fs_free_inodes, &fs_block_size) == BKFS_OK &&
          fs_block_size == 512 && fs_total_blocks > 0 &&
          fs_total_inodes == TEST_INODE_COUNT &&
          fs_free_inodes > 0 && fs_free_inodes < fs_total_inodes &&
          fs_free_blocks + 2 <= fs_total_blocks,
          "statfs reports BKFS capacity and inode usage");
    check(bkfs_statfs(0, &fs_free_after, 0, 0, 0) == BKFS_OK &&
          fs_free_after == fs_free_blocks &&
          bkfs_delete_for("space-hog", &owner) == BKFS_OK &&
          bkfs_statfs(0, &fs_free_after, 0, 0, 0) == BKFS_OK &&
          fs_free_after == fs_free_blocks + 2,
          "statfs free blocks follow file allocation and release");

    int held_inode = -1;
    check(bkfs_create_for("delete-me", &owner, 0600) == BKFS_OK &&
          (held_inode = bkfs_open_or_create_retain(
               "delete-me", 0, &owner, 0600)) >= 0 &&
          bkfs_inode_retain(held_inode) == BKFS_OK &&
          bkfs_delete_for("delete-me", &other) == BKFS_EINVAL &&
          bkfs_delete_for("delete-me", &owner) == BKFS_EBUSY &&
          bkfs_format() == BKFS_EBUSY,
          "atomic open-retain pins inode against delete and format");
    bkfs_inode_release(held_inode);
    check(bkfs_delete_for("delete-me", &owner) == BKFS_EBUSY,
          "inode remains pinned until every reference is released");
    bkfs_inode_release(held_inode);
    check(bkfs_delete_for("delete-me", &owner) == BKFS_OK,
          "delete helper enforces owner policy");
    held_inode = bkfs_open_or_create_retain("atomic-create", 1, &owner, 0600);
    check(held_inode >= 0 &&
          bkfs_delete_for("atomic-create", &owner) == BKFS_EBUSY,
          "create-open-retain publishes a pinned inode atomically");
    bkfs_inode_release(held_inode);
    check(bkfs_delete_for("atomic-create", &owner) == BKFS_OK,
          "created inode can be deleted after releasing its pin");
    held_inode = -1;
    check(bkfs_create_for("atomic-open", &owner, 0600) == BKFS_OK &&
          (held_inode = bkfs_open_retain("atomic-open")) >= 0 &&
          bkfs_delete_for("atomic-open", &owner) == BKFS_EBUSY,
          "open-retain prevents delete before callers use the inode");
    bkfs_inode_release(held_inode);
    check(bkfs_delete_for("atomic-open", &owner) == BKFS_OK,
          "opened inode can be deleted after its pin is released");
    check(bkfs_create_for("group-file", &root, 0640) == BKFS_OK &&
          bkfs_write_for("group-file", "g", 1, &root) == 1 &&
          bkfs_chown_for("group-file", UINT32_MAX, 3000, &root) == BKFS_OK &&
          bkfs_read_for("group-file", protected_buf, sizeof(protected_buf),
                        &group_member) == 1 &&
          protected_buf[0] == 'g' &&
          bkfs_write_for("group-file", "x", 1, &group_member) == BKFS_EINVAL,
          "supplementary group grants only the configured access bits");
    check(bkfs_format_for(cred_ui()) == BKFS_EINVAL,
          "unprivileged UI cannot format BKFS");
    check(bkfs_create_for("private", &root, 0600) == BKFS_OK &&
          bkfs_read("private", protected_buf, sizeof(protected_buf)) ==
              BKFS_EINVAL &&
          bkfs_delete("private") == BKFS_EINVAL,
          "legacy high-level APIs use the unprivileged UI credential");
    int private_visible = 0;
    char listed_name[64];
    for (int i = 0;
         bkfs_list(i, listed_name, sizeof(listed_name), 0);
         i++) {
        if (strcmp(listed_name, "private") == 0) private_visible = 1;
    }
    check(!private_visible, "UI listing omits files without read access");

    check(bkfs_init() == 1, "v3 metadata survives remount");
    inode = bkfs_open("owned");
    check(inode >= 0 && bkfs_size(inode) == 0,
          "inode remains readable after remount");
    uid = gid = mode = 0;
    check(inode >= 0 &&
          bkfs_get_metadata(inode, &uid, &gid, &mode) == BKFS_OK &&
          uid == 1000 && gid == 3000 && mode == 0750,
          "chmod and chown metadata persist after remount");

    reset_disk();
    create_v2_image();
    ((test_inode_v2_t *)(void *)disk[1])[0].blocks[0] = TEST_SECTORS;
    check(rejected_without_disk_write() &&
          ((test_super_t *)disk[0])->version == 2,
          "malformed v2 block pointer is rejected before migration writes");

    reset_disk();
    create_v2_image();
    fail_write_sector = 5;
    check(bkfs_init() == -1, "interrupted migration fails closed");
    check(((test_super_t *)disk[0])->version == 0x80000003u,
          "interrupted migration leaves resumable marker");
    check(bkfs_init() == 1, "interrupted v2 migration resumes");
    inode = bkfs_open("legacy");
    uid = gid = mode = 0;
    check(inode >= 0 &&
          bkfs_get_metadata(inode, &uid, &gid, &mode) == BKFS_OK &&
          uid == 0 && gid == 0 && mode == 0644,
          "v2 files migrate as root-owned mode 0644");
    char legacy_data[4];
    check(inode >= 0 && bkfs_read_at(inode, 0, legacy_data, 4) == 4 &&
          memcmp(legacy_data, "data", 4) == 0,
          "v2 migration preserves file contents");
    check(((test_super_t *)disk[0])->version == 3,
          "migration commits v3 version after inode conversion");

    reset_disk();
    test_super_t future;
    memset(&future, 0, sizeof(future));
    future.magic = TEST_MAGIC;
    future.version = 99;
    future.block_size = TEST_BLOCK_SIZE;
    future.total_blocks = TEST_SECTORS;
    future.inode_count = TEST_INODE_COUNT;
    future.inode_start = 1;
    future.data_start = TEST_DATA_START;
    memcpy(disk[0], &future, sizeof(future));
    check(bkfs_init() == -1 &&
          ((test_super_t *)disk[0])->version == 99 &&
          !bkfs_is_ready(),
          "unsupported version is rejected without modifying disk");

    reset_disk();
    fail_read_sector = 0;
    check(bkfs_init() == -1, "disk read failure is not treated as blank media");

    reset_disk();
    disk[0][0] = 0x55;
    check(bkfs_init() == -1 && disk[0][0] == 0x55,
          "nonempty foreign disk is not treated as unformatted");

    reset_disk();
    fail_read_sector = -1;
    int formatted = bkfs_init() == 0 && bkfs_format() == BKFS_OK;
    check(formatted, "fresh filesystem prepared for concurrent I/O test");
    if (formatted) {
        cred_init_unprivileged(&stress_cred);
        pthread_t threads[4];
        bkfs_worker_arg_t arguments[4];
        uint32_t created = 0;
        for (; created < 4; created++) {
            arguments[created].worker_id = created;
            if (pthread_create(&threads[created], 0, bkfs_concurrent_worker,
                               &arguments[created]) != 0) {
                __atomic_store_n(&stress_failed, 1, __ATOMIC_RELAXED);
                break;
            }
        }
        while (__atomic_load_n(&stress_ready, __ATOMIC_ACQUIRE) < created) {
        }
        __atomic_store_n(&stress_start, 1, __ATOMIC_RELEASE);
        for (uint32_t i = 0; i < created; i++) {
            pthread_join(threads[i], 0);
        }
        check(created == 4 &&
              !__atomic_load_n(&stress_failed, __ATOMIC_RELAXED),
              "concurrent BKFS create/write/read/delete transactions stay isolated");
    }

    return failures == 0 ? 0 : 1;
}
