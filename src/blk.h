// BrainixKernel — blk.h
// virtio-blk: чтение/запись секторов по 512 байт.
// Устройство 0 (основной диск BKFS) теперь обслуживается EL0-драйвером blkd
// через общий blkd_ring_t; устройство 1 (медиа) пока не драйвится blkd.
#ifndef BRAINIX_BLK_H
#define BRAINIX_BLK_H

#include <stdint.h>
#include <blkd_proto.h>

#define BLK_MAX_DEV 2

// Инициализация устройства 0: находит virtio-blk, назначает/разбирает его BAR
// и заполняет write-once blkd_ctrl_t (g_blkd_ctrl), который EL0-драйвер blkd
// читает через SYS_BLK_CTRL_GET. Вызывается один раз на загрузке, до создания
// blkd. Устройство не драйвится ядром: blkd делает это целиком из EL0.
int  blk_init(uint64_t ecam_base);

// Операции с указанным устройством. Устройство 0 идёт через blkd-канал;
// устройство 1 (медиа) не обслуживается и сообщает "нет устройства".
int      blk_read_sector_n (int dev, uint64_t sector, void *buf);
int      blk_write_sector_n(int dev, uint64_t sector, const void *buf);
uint64_t blk_capacity_n(int dev);

// ---- Обратная совместимость (работает с устройством 0) ----
int      blk_read_sector (uint64_t sector, void *buf);
int      blk_write_sector(uint64_t sector, const void *buf);
uint64_t blk_capacity(void);

// ---- Kernel-side EL0 driver wiring (см. blk.c) ----
// blkd_ring_register / blkd_ring_clear attach/detach the request/response
// channel blkd registered (SYS_BLK_RING_REGISTER) / that died. blkd_ready
// reports whether a live ring is attached (the deferred blkboot task waits on
// it before mounting BKFS).
void     blkd_ring_register(uint64_t ring_pa, uint64_t capacity, uint64_t owner_id);
uint64_t blk_owner_id(void);
int      blk_peek_req(uint64_t *out);
void     blkd_ring_clear(void);
int      blkd_ready(void);

// Supervisor crash test: arm blkd to self-fault on its next loop iteration
// (crash_req=1 on the registered ring). Returns 1 if armed, 0 if no ring.
int      blkd_crash_test(void);

// The write-once blkd device control block (BAR physical base + virtio region
// offsets), filled by blk_init and copied to blkd by SYS_BLK_CTRL_GET.
extern blkd_ctrl_t g_blkd_ctrl;

#endif
