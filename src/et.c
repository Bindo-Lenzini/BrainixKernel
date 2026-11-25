#include "et.h"
#include "ips_hook.h"
// #include "arp.h" 
// #include "ip.h"  
#include <string.h>

static ips_inspect_fn global_ips_hook = NULL;

void ips_register_hook(ips_inspect_fn hook) {
    global_ips_hook = hook;
}

void et_receive_packet(uint8_t *packet, size_t len) {
    if (len < ETH_HLEN) return; 

    struct eth_hdr *eth = (struct eth_hdr *)packet;

    // 1. ПРОВЕРКА IPS (Инлайн-перехват)
    if (global_ips_hook != NULL) {
        if (global_ips_hook(packet, len) == IPS_DROP) {
            return; // Пакет уничтожен IPS
        }
    }

    // 2. Маршрутизация по протоколам
    uint16_t type = (eth->ethertype >> 8) | (eth->ethertype << 8); 

    if (type == ETH_P_ARP) {
        // arp_receive(packet + ETH_HLEN, len - ETH_HLEN);
    } else if (type == ETH_P_IP) {
        // ip_receive(packet + ETH_HLEN, len - ETH_HLEN, eth->src_mac);
    }
}
