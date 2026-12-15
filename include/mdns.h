#ifndef MARKEE_MDNS_H
#define MARKEE_MDNS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MARKEE_MDNS_SERVICE_TYPE "_markee._tcp.local."
#define MARKEE_MDNS_MAX_RESULTS  32
#define MARKEE_MDNS_SETTLE_MS    150  /* Wait for a missing A record after an early match */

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

/* Returns true if svc is the display the caller wants. */
typedef bool (*MarkeeMdnsMatchFn)(const MarkeeMdnsService *svc, void *ctx);

/* Like mdns_discover, but stops early once a display that match accepts (NULL =
 * any display) is found: at once when its IPv4 address is known, or after a short
 * settle window (MARKEE_MDNS_SETTLE_MS) when only its hostname is known yet.
 * Waits the full timeout_ms only when no matching display answers.
 * Returns the count found; the first match is at out_services[*match_index]
 * (*match_index is set to SIZE_MAX when there is no match). */
size_t mdns_discover_until(MarkeeMdnsService *out_services, size_t max_results, int timeout_ms,
                           MarkeeMdnsMatchFn match, void *match_ctx, size_t *match_index);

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

/* One IPv4 address of a local network interface. addr and netmask are in
 * network byte order. A multi-address interface has one entry per address. */
typedef struct {
    char name[32];
    uint32_t addr;
    uint32_t netmask;
    bool loopback;
    bool multicast;
} MarkeeMdnsIfAddr;

/* Pure address-selection helpers (RFC 6762 §6.2: a response sent on an
 * interface carries only that interface's addresses). */

/* Write the addresses to advertise on interface `iface` into out: all of its
 * IPv4 addresses, or only bind_ip when bind_ip is non-zero (an explicit
 * --host). Returns 0 when the interface has none of them. */
size_t mdns_iface_advert_addrs(const MarkeeMdnsIfAddr *ifs, size_t n, const char *iface,
                               uint32_t bind_ip, uint32_t *out, size_t max_out);

/* Name of the interface whose subnet contains peer (network byte order),
 * preferring the longest prefix, or NULL when no subnet contains it. */
const char *mdns_iface_for_peer(const MarkeeMdnsIfAddr *ifs, size_t n, uint32_t peer);

#endif /* MARKEE_MDNS_H */
