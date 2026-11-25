#ifndef IPS_HOOK_H
#define IPS_HOOK_H

#include <stdint.h>
#include <stddef.h>

typedef enum {
    IPS_ACCEPT = 0,
    IPS_DROP = 1
} ips_verdict_t;

typedef ips_verdict_t (*ips_inspect_fn)(const uint8_t *packet, size_t len);

void ips_register_hook(ips_inspect_fn hook);

#endif // IPS_HOOK_H
