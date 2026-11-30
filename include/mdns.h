#ifndef MARKEE_MDNS_H
#define MARKEE_MDNS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MARKEE_MDNS_SERVICE_TYPE "_markee._tcp.local."
#define MARKEE_MDNS_MAX_RESULTS  32

typedef struct MarkeeMdnsAdvertiser MarkeeMdnsAdvertiser;

typedef struct {
    char name[64];       /* Service instance name, e.g. "markee-deskbox" */
    char host[128];      /* Target hostname, e.g. "deskbox.local" */
    char ip[64];         /* Resolved IPv4 address, e.g. "192.168.1.42" */
    uint16_t port;       /* Service TCP port */
    int width;           /* Matrix width from TXT (0 if absent) */
    int height;          /* Matrix height from TXT (0 if absent) */
    bool auth_required;  /* true if TXT has auth=1 */
} MarkeeMdnsService;

typedef struct {
    const char *instance_name; /* NULL/"" -> "markee-<hostname>" */
    const char *bind_host;     /* HTTP server bind host (e.g. "0.0.0.0", "192.168.1.5") */
    uint16_t port;             /* Bound HTTP TCP port */
    int width;                 /* Matrix width */
    int height;                /* Matrix height */
    bool auth_required;        /* Whether --token is set */
} MarkeeMdnsConfig;

/* Start a background mDNS/DNS-SD responder advertising _markee._tcp.local.
 * Returns NULL if multicast socket setup fails. */
MarkeeMdnsAdvertiser *mdns_advertiser_start(const MarkeeMdnsConfig *cfg);

/* Return the effective instance name being advertised. */
const char *mdns_advertiser_name(const MarkeeMdnsAdvertiser *adv);

/* Send TTL=0 goodbye packets, stop the background thread, and free resources. */
void mdns_advertiser_stop(MarkeeMdnsAdvertiser *adv);

/* Browse the local network for _markee._tcp.local. displays for up to timeout_ms
 * milliseconds (e.g. 1200). Writes up to max_results deduplicated entries into
 * out_services and returns the count found. */
size_t mdns_discover(MarkeeMdnsService *out_services, size_t max_results, int timeout_ms);

/* Pure wire-format helpers (also exercised by unit tests and ASan/UBSan). */
size_t mdns_build_query_packet(uint8_t *buf, size_t cap, uint16_t txid,
                               const char *qname, uint16_t qtype, bool unicast_resp);

size_t mdns_build_response_packet(uint8_t *buf, size_t cap, uint16_t txid,
                                  const char *instance_name, const char *host_local,
                                  const uint32_t *ipv4_addrs, size_t ipv4_count,
                                  uint16_t port, int width, int height,
                                  bool auth_required, uint32_t ttl,
                                  bool include_services_ptr);

bool mdns_parse_response_packet(const uint8_t *pkt, size_t len,
                                const char *expected_service_type,
                                MarkeeMdnsService *out_svc);

#endif /* MARKEE_MDNS_H */
