// BrainixKernel — bkos.h
//
// The BKOS userland SDK (Roadmap 2.0 item 5).
//
// One include for the stable kernel ABI, the POSIX-shaped structures, the
// capability/service protocols and the zero-copy IPC ring layout. A BKOS
// program is a freestanding AArch64 static binary: it links against
// user/crt0.S and the small libc in user/libc.c, not against a hosted libc.
//
// The ABI table is frozen in <brainix_abi.h> and guarded by
// scripts/check-abi.sh; see docs/ABI.md and docs/USERLAND.md.
#ifndef BKOS_H
#define BKOS_H

#define BKOS_VERSION_MAJOR 0
#define BKOS_VERSION_MINOR 1
#define BKOS_VERSION_PATCH 0
#define BKOS_VERSION \
    ((BKOS_VERSION_MAJOR << 16) | BKOS_VERSION_MINOR)

#include <stdint.h>
#include <stddef.h>

// Stable ABI: syscall numbers, version, errno-return markers.
#include <brainix_abi.h>

// POSIX-shaped structures and constants shared with the kernel.
#include <posix_abi.h>

// Telemetry and read-only introspection (SYS_SYSINFO/PROCINFO/CAPINFO).
#include <sysinfo_abi.h>

// Framebuffer damage/geometry for the compositor (SYS_FB_INFO).
#include <fb_abi.h>

// Zero-copy IPC ring layout and helpers.
#include <ipc_ring_proto.h>

// Service wire protocols (userspace clients and servers).
#include <vfs_protocol.h>
#include <netd_proto.h>
#include <blkd_proto.h>
#include <inputd_proto.h>
#include <gpud_proto.h>

// Display stack: DRM-style atomic modesetting, DMA buffers, Wayland-style
// compositor protocol.
#include <kms.h>
#include <kms_proto.h>
#include <dmabuf.h>
#include <wl.h>
#include <wl_compositor.h>

#endif // BKOS_H
