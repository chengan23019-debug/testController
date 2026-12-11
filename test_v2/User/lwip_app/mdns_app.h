/*!
    \file    mdns_app.h
    \brief   Lightweight mDNS (RFC 6762) / DNS-SD (RFC 6763) Querier & Responder for LwIP 1.3.1
*/

#ifndef __MDNS_APP_H
#define __MDNS_APP_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Target Host Computer mDNS Service & Hostname */
#define MDNS_HOST_SERVICE_TYPE   "_dyno-host._tcp.local."
#define MDNS_HOST_HOSTNAME       "dyno-host.local."

/* Local MCU mDNS Hostname Prefix (becomes dyno-node-<station_id>.local.) */
#define MDNS_NODE_HOST_PREFIX    "dyno-node-"

/* mDNS Query Retry Interval when disconnected (ms) */
#define MDNS_QUERY_INTERVAL_MS   3000U

void mdns_app_init(void);
void mdns_app_poll(void);
void mdns_app_trigger_query(void);
bool mdns_app_has_discovered_host(void);

#ifdef __cplusplus
}
#endif

#endif /* __MDNS_APP_H */
